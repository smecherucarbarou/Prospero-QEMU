[CmdletBinding()]
param(
    [string]$InputPath = (Join-Path $PSScriptRoot '..\firmware\1060\PS5UPDATE1.PUP.dec')
)
$ErrorActionPreference = 'Stop'
$projectRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$requiredInput = [IO.Path]::GetFullPath((Join-Path $projectRoot 'firmware\1060\PS5UPDATE1.PUP.dec'))
$resolvedInput = (Resolve-Path -LiteralPath $InputPath).ProviderPath
if ($resolvedInput -ne $requiredInput) { throw 'Use the exact user-confirmed Phase 15 input.' }
$firmwareItem = Get-Item -LiteralPath $resolvedInput
if ($firmwareItem.PSIsContainer -or $firmwareItem.Length -ne 1319685213) { throw 'Unexpected input type or size.' }
$firmwareHash = (Get-FileHash -LiteralPath $resolvedInput -Algorithm SHA256).Hash.ToLowerInvariant()
if ($firmwareHash -ne '6577ca57b3dcc74c9531e653cdb5934ecd1dd4cb1de79583683b77506087cf87') {
    throw 'Input SHA-256 differs from the inspected primary file.'
}
Write-Host "Primary input: $resolvedInput"
Write-Host "SHA-256: $firmwareHash"
& python (Join-Path $PSScriptRoot 'analyze-firmware-1060.py') --input $resolvedInput `
    --output-root (Join-Path $projectRoot 'research\firmware-1060') `
    --report (Join-Path $projectRoot 'evidence\phase15\firmware-components.json')
if ($LASTEXITCODE -ne 0) { throw "Static analysis reported an error: $LASTEXITCODE. Review the JSON; no boot was attempted." }
Write-Host 'Component extraction completed. Read boot_blockers and decision in the JSON before considering execution.'
