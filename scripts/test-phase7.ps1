param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase6.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Preserved OS/hardware/graphics regressions failed' }
    python scripts/test-msr-canonical.py --qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Architectural MSR validation failed' }
} finally { Pop-Location }
