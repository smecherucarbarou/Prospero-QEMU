param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase7.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Preserved Phase 7 regressions failed' }
    python scripts/test-smp.py --qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'SMP architectural expectations failed' }
} finally { Pop-Location }
