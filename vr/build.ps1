# Builds the VR viewer (tcvr.dll) with this folder's own compiler.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$cc = Get-ChildItem -Path (Join-Path $root 'toolchain\*\bin\x86_64-w64-mingw32-clang.exe') | Select-Object -First 1 -ExpandProperty FullName
if (-not $cc) { throw "No compiler in $root\toolchain. Run 'Set up Time Crisis VR.cmd' first." }
$inc = Join-Path $root 'psxrecomp\runtime\include'
$src = Join-Path $root 'psxrecomp\runtime\src\frame_gen.c'
& $cc -std=gnu11 -O2 -Wall -shared -static "-I$inc" (Join-Path $PSScriptRoot 'tcvr.c') $src -o (Join-Path $PSScriptRoot 'tcvr.dll') -lopengl32 -lgdi32 -luser32 -lwinmm
if ($LASTEXITCODE -ne 0) { throw "tcvr.dll did not build." }
"Built $(Join-Path $PSScriptRoot 'tcvr.dll')"
