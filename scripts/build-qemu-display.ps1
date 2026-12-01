param([int]$Jobs=2,[string]$MsysRoot = $(if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }))
$ErrorActionPreference='Stop'
$env:JOBS=[string]$Jobs
$script=Join-Path $PSScriptRoot 'build-qemu-display.sh'
& (Join-Path $MsysRoot 'usr\bin\bash.exe') $script.Replace('\','/')
if($LASTEXITCODE -ne 0){throw "Display QEMU build failed ($LASTEXITCODE)"}
