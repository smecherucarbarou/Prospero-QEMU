param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase9.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Preserved Phase 9 regressions failed' }
    python scripts/test-boot-integration.py --qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Boot integration expectations failed' }
} finally { Pop-Location }
