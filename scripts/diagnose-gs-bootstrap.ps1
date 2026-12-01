[CmdletBinding(DefaultParameterSetName='Existing')]
param(
    [Parameter(Mandatory=$true,ParameterSetName='Existing')][string]$RunDirectory,
    [Parameter(Mandatory=$true,ParameterSetName='Execute')][string]$AuthorizationRecord,
    [Parameter(ParameterSetName='Execute')][ValidateSet('Custom','Reference')][string]$Mode='Custom'
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
Push-Location $root
try {
    if ($PSCmdlet.ParameterSetName -eq 'Execute') {
        # All authorization/hash/nonpatching checks remain in the existing launcher.
        $output=& (Join-Path $PSScriptRoot 'run-sony-experiment.ps1') -Mode $Mode `
            -AuthorizationRecord $AuthorizationRecord -LoaderPath 'build/phase11/loader/loader.bin' `
            -TimeoutSeconds 30 -BootstrapTrace
        $launchExit=$LASTEXITCODE
        $output | Write-Output
        if ($launchExit -ne 0) { throw 'Authorized experiment failed; inspect its report' }
        $reportLine=$output | Where-Object { $_ -like 'REPORT=*' } | Select-Object -Last 1
        if (!$reportLine) { throw 'Launcher returned no report path' }
        $RunDirectory=Split-Path $reportLine.Substring(7) -Parent
    }
    & python (Join-Path $PSScriptRoot 'diagnose-gs-bootstrap.py') (Resolve-Path -LiteralPath $RunDirectory).Path
    if ($LASTEXITCODE -ne 0) { throw 'Bootstrap evidence verification failed' }
} finally { Pop-Location }
