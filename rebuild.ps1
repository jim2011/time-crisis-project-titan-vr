# Repeatable rebuild of the game with the VR changes. Never prunes, so later runs only recompile what changed.
#   .\rebuild.ps1               normal game            -> build-dev
#   .\rebuild.ps1 -Diagnostic   debug-server build     -> build-diag  (build-dev is left alone)
#   .\rebuild.ps1 -Clean        delete that build folder's compiler output first
# Run setup.ps1 once before this.
param([switch]$Diagnostic, [switch]$Clean, [int]$Jobs = 12)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$name = if ($Diagnostic) { 'build-diag' } else { 'build-dev' }
$out  = Join-Path $root $name
$tc   = Get-ChildItem -LiteralPath (Join-Path $root 'toolchain') -Directory -ErrorAction SilentlyContinue |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'python\python.exe') } | Select-Object -First 1 -ExpandProperty FullName
if (-not $tc) { throw "No compiler in $root\toolchain. Run 'Set up Time Crisis VR.cmd' first." }
$cdrom = Join-Path $root 'psxrecomp\runtime\src\cdrom.c'

# A repeated CD Play must not restart the track. Refuse to build without it.
if (-not (Select-String -LiteralPath $cdrom -SimpleMatch 'requested_track == 0 && cdda_playing && !setloc_pending' -Quiet)) {
    throw "The repeated-Play fix is missing from $cdrom. Not building."
}
if (Get-Process -Name 'time_crisis_project_titan' -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -like "$out\*" }) {
    throw "The game is running from $name. Close it, then rebuild."
}

if ($Clean -and (Test-Path -LiteralPath $out)) {
    # Compiler output only; settings, mods and caches in the folder stay.
    foreach ($n in 'CMakeFiles','CMakeCache.txt','build.ninja','.ninja_deps','.ninja_log','_deps') {
        $p = Join-Path $out $n
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
}

# Use only this copy's compiler and never modify, replace or download one.
$env:RETCOMM_TOOLCHAIN_DIR = $tc
$env:PSXRECOMP_TOOLCHAIN_DIR = $tc
$env:PSXRECOMP_TOOLCHAIN_READONLY = '1'
$env:CMAKE_BUILD_PARALLEL_LEVEL = "$Jobs"
$env:PSX_LIBWEBP_SOURCE_DIR = (Join-Path $root 'offline-deps\libwebp')
$env:PYTHONDONTWRITEBYTECODE = '1'

$cli = @((Join-Path $root 'psxrecomp\psxrecomp_cli.py'), 'rebuild',
    '--project-root', $root, '--config', (Join-Path $root 'game.toml'),
    '--build-dir', (Join-Path $root 'build-dev'), '--target', 'psx-runtime',
    '--exe-basename', 'time_crisis_project_titan', '--no-pgo', '--no-toolchain-download')
if ($Diagnostic) { $cli += '--diagnostic-only', '--diagnostic-dir', $out }

$start = Get-Date
& (Join-Path $tc 'python\python.exe') @cli
if ($LASTEXITCODE -ne 0) { throw "Build failed (exit $LASTEXITCODE). See the messages above." }

$exe = Join-Path $out 'time_crisis_project_titan.exe'
"Built $exe in {0:n0} s" -f ((Get-Date) - $start).TotalSeconds
(Get-FileHash -Algorithm SHA256 -LiteralPath $exe).Hash
