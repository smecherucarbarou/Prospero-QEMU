param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase8.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Preserved Phase 8 regressions failed' }
    python scripts/test-privilege.py --qemu $Qemu --label final
    if ($LASTEXITCODE -ne 0) { throw 'CPL3 architectural expectations failed' }
    python scripts/test-privilege.py --qemu $Qemu --label single --single
    if ($LASTEXITCODE -ne 0) { throw 'Single-thread TCG context-switch expectations failed' }
} finally { Pop-Location }
