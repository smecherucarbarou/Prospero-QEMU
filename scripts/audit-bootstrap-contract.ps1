[CmdletBinding()]
param([switch]$RequireAuthenticReady)
$ErrorActionPreference='Stop'
$arguments=@((Join-Path $PSScriptRoot 'audit-bootstrap-contract.py'))
if ($RequireAuthenticReady) { $arguments+='--require-authentic-ready' }
& python @arguments
exit $LASTEXITCODE
