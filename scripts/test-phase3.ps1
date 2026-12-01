param([string]$Qemu = 'build/qemu/qemu-system-x86_64.exe')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Push-Location $root
try {
    & ./scripts/test.ps1 -Qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Regression suite failed' }
    python scripts/boot.py suite --qemu $Qemu
    if ($LASTEXITCODE -ne 0) { throw 'Boot contracts failed' }
    python scripts/test-gpu-backend.py
    if ($LASTEXITCODE -ne 0) { throw 'Vulkan backend failed' }
    python scripts/test-gpu-bridge.py
    if ($LASTEXITCODE -ne 0) { throw 'GPU bridge failed' }
    python scripts/probe-vulkan.py
    if ($LASTEXITCODE -ne 0) { throw 'Vulkan probe failed' }
    python scripts/compare-reference.py
    if ($LASTEXITCODE -ne 0) { throw 'Reference comparison failed' }
} finally { Pop-Location }
