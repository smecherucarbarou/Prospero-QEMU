param([string]$Qemu='build/qemu-display/qemu-system-x86_64.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    & ./scripts/test-phase4.ps1 -Qemu $Qemu
    if($LASTEXITCODE -ne 0){throw 'Preserved synthetic/native regressions failed'}
    python scripts/build-framebuffer-verifier.py
    if($LASTEXITCODE -ne 0){throw 'Framebuffer Vulkan consumer build failed'}
    python scripts/test-graphics.py --qemu $Qemu
    if($LASTEXITCODE -ne 0){throw 'Guest framebuffer checks failed'}
    python scripts/controller-diagnostics.py
    if($LASTEXITCODE -ne 0){throw 'Passive Windows metadata diagnostics failed'}
} finally { Pop-Location }
