param([string]$Qemu = 'build/qemu/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    # Only independently authored guest images are built/launched by this driver.
    & ./scripts/test-phase3.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Synthetic regression suites failed' }
    python scripts/test-gpu-queue.py
    if ($LASTEXITCODE -ne 0) { throw 'GPU submission tests failed' }
    python scripts/test-gpu-texture.py
    if ($LASTEXITCODE -ne 0) { throw 'GPU texture tests failed' }
    python scripts/audit-controller-capture.py
    if ($LASTEXITCODE -ne 0) { throw 'Saved controller evidence audit failed' }
} finally { Pop-Location }
