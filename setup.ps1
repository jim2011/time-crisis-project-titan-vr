# Builds Time Crisis: Project Titan with its VR version, from your own disc and BIOS.
#   Double-click "Set up Time Crisis VR.cmd", or:
#   powershell -ExecutionPolicy Bypass -File setup.ps1 -Disc "D:\my disc.cue" -Bios "D:\SCPH1001.BIN"
# It can be run again: finished steps are quick.
param([string]$Disc, [string]$Bios, [int]$Jobs = [Math]::Max(1, [Environment]::ProcessorCount - 2), [switch]$NoShortcut)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$biosHash = '71AF94D1E47A68C11E8FDB9F8368040601514A42A5A399CDA48C7D3BFF1E99D3'
$cli = Join-Path $root 'psxrecomp\psxrecomp_cli.py'
$utf8 = New-Object System.Text.UTF8Encoding $false

function Select-File([string]$title, [string]$filter) {
    Add-Type -AssemblyName System.Windows.Forms
    $ask = New-Object System.Windows.Forms.OpenFileDialog
    $ask.Title = $title; $ask.Filter = $filter
    if ($ask.ShowDialog((New-Object System.Windows.Forms.Form -Property @{ TopMost = $true })) -ne 'OK') { throw 'Nothing was chosen, so setup stopped.' }
    $ask.FileName
}
function Invoke-Python([string]$what, [string[]]$with) {
    Write-Host "`n== $what" -ForegroundColor Cyan
    & py -3 @with
    if ($LASTEXITCODE -ne 0) { throw "$what did not work. See the messages above." }
}

if ($root.Length -gt 60) { throw "The path of this folder is too long for the compiler. Move it somewhere shorter, such as C:\Games\tc-vr." }
if (-not (Get-Command py -ErrorAction SilentlyContinue)) { throw 'Install Python 3.10 or newer (64-bit) from python.org, then try again.' }
& py -3 -c 'import sys; sys.exit(not (sys.version_info >= (3, 10) and sys.maxsize > 2**32))'
if ($LASTEXITCODE -ne 0) { throw 'Install Python 3.10 or newer (64-bit) from python.org, then try again.' }
if (Get-Process -Name 'time_crisis_project_titan' -ErrorAction SilentlyContinue) { throw 'Close the game first.' }

if (-not $Disc) { $Disc = Select-File 'Choose your Time Crisis: Project Titan (USA) disc image' 'Disc image (*.cue;*.chd)|*.cue;*.chd' }
if (-not $Bios) { $Bios = Select-File 'Choose your PlayStation BIOS, SCPH-1001 (USA)' 'BIOS (*.bin;*.rom)|*.bin;*.rom|All files|*.*' }
$Disc = (Resolve-Path -LiteralPath $Disc).ProviderPath
$Bios = (Resolve-Path -LiteralPath $Bios).ProviderPath
if ((Get-FileHash -Algorithm SHA256 -LiteralPath $Bios).Hash -ne $biosHash) { throw "$Bios is not the SCPH-1001 (USA) BIOS." }

$env:PYTHONDONTWRITEBYTECODE = '1'
$env:CMAKE_BUILD_PARALLEL_LEVEL = "$Jobs"
$env:PSX_LIBWEBP_SOURCE_DIR = Join-Path $root 'offline-deps\libwebp'
& py -3 -c 'import importlib.util as u, sys; sys.exit(u.find_spec(\"openvr\") is None)'
if ($LASTEXITCODE -ne 0) { Invoke-Python 'Installing the openvr package for Python' @('-m', 'pip', 'install', 'openvr==2.18.401') }
Invoke-Python 'Getting the compiler (a large download, only the first time)' @($cli, 'ensure-toolchain', '--project-root', $root)
Invoke-Python 'Checking your disc and turning the game into source code' @($cli, 'generate', '--project-root', $root,
    '--config', (Join-Path $root 'game.toml'), '--disc', $Disc, '--bios', $Bios)

Write-Host "`n== Building the VR view and the game (several minutes)" -ForegroundColor Cyan
& (Join-Path $root 'vr\build.ps1')
& (Join-Path $root 'rebuild.ps1') -Jobs $Jobs

# Where the game finds them. The prepared copy of the disc is used when there is one.
$out = Join-Path $root 'build-dev'
$cue = Join-Path $root 'disc\Time Crisis - Project Titan (USA).cue'
if (Test-Path -LiteralPath $cue) { $Disc = $cue }
[IO.File]::WriteAllText((Join-Path $out 'bios.cfg'), "$(Join-Path $root 'psxrecomp\bios\SCPH1001.BIN')`n", $utf8)
[IO.File]::WriteAllText((Join-Path $out 'disc.cfg'), "$Disc`n", $utf8)

if (-not $NoShortcut) {
    $link = (New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path ([Environment]::GetFolderPath('Desktop')) 'Time Crisis Project Titan VR.lnk'))
    $link.TargetPath = Join-Path $root 'Play Time Crisis VR.cmd'
    $link.WorkingDirectory = $root
    $link.IconLocation = (Join-Path $out 'time_crisis_project_titan.exe') + ',0'
    $link.Save()
}
Write-Host "`nDone. Start SteamVR, then open 'Play Time Crisis VR.cmd' or the desktop shortcut." -ForegroundColor Green
