param([string]$Qemu = '', [switch]$UnitOnly)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$previousQemu = $env:PS5LAB_QEMU
Push-Location $root
try {
    if (!$UnitOnly) {
        if (!$Qemu) { $Qemu = Join-Path $root 'build\qemu\qemu-system-x86_64.exe' }
        if (!(Test-Path -LiteralPath $Qemu)) { throw 'Build the custom QEMU first, or pass -UnitOnly' }
        $env:PS5LAB_QEMU = $Qemu
    } else {
        $env:PS5LAB_QEMU = ''
    }
    python -m unittest discover -s tests -v
    if ($LASTEXITCODE -ne 0) { throw 'Automated tests failed' }
    if (!$UnitOnly) {
        foreach ($mode in @('baseline', 'titania', 'negative-control', 'ioapic', 'ioapic-negative-control')) {
            python scripts/lab.py $mode --qemu $Qemu
            if ($LASTEXITCODE -ne 0) { throw "$mode failed" }
        }
    }
} finally {
    if ($null -eq $previousQemu) { Remove-Item Env:PS5LAB_QEMU -ErrorAction SilentlyContinue }
    else { $env:PS5LAB_QEMU = $previousQemu }
    Pop-Location
}
