param([int]$Jobs = 2, [string]$MsysRoot = $(if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }))
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$env:JOBS = [string]$Jobs
$script = Join-Path $root 'scripts\build-qemu.sh'
& (Join-Path $MsysRoot 'usr\bin\bash.exe') $script.Replace('\', '/')
if ($LASTEXITCODE -ne 0) { throw "QEMU build failed ($LASTEXITCODE)" }
