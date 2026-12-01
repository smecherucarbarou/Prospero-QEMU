[CmdletBinding()]
param(
    [ValidateSet('Reference','Custom')][string]$Mode='Custom',
    [Parameter(Mandatory=$true)][string]$AuthorizationRecord,
    [string]$QemuPath,
    [string]$KernelPath,
    [string]$LoaderPath,
    [ValidateRange(1,30)][int]$TimeoutSeconds=10,
    [switch]$InspectOnly,
    [switch]$BootstrapTrace
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
$arguments=@((Join-Path $PSScriptRoot 'sony-experiment.py'),'--mode',$Mode,
             '--authorization',(Resolve-Path -LiteralPath $AuthorizationRecord).Path,
             '--timeout',[string]$TimeoutSeconds)
foreach($pair in @(@('--qemu',$QemuPath),@('--kernel',$KernelPath),@('--loader',$LoaderPath))) {
    if($pair[1]) {
        $arguments+=@($pair[0],(Resolve-Path -LiteralPath $pair[1]).Path)
    }
}
if($InspectOnly){$arguments+='--inspect-only'}
if($BootstrapTrace){$arguments+='--bootstrap-trace'}
Push-Location $root
try {
    & python @arguments
    $experimentExit=$LASTEXITCODE
} finally { Pop-Location }
exit $experimentExit
