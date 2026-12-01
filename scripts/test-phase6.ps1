param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase5.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Preserved regressions failed' }
    python scripts/real-os.py --qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Real OS boot/storage/scheduling validation failed' }
} finally { Pop-Location }
