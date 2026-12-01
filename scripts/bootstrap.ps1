param([switch]$IncludeHistoricalResearch)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$lock = Get-Content -LiteralPath (Join-Path $root 'tools.lock.json') -Raw | ConvertFrom-Json
$sources = @(
    @{ Folder='qemu'; Spec=$lock.qemu },
    @{ Folder='Vulkan-Headers'; Spec=$lock.vulkan_headers }
)
if ($IncludeHistoricalResearch) {
    $sources += @(
        @{ Folder='ps5-kernel-qemu'; Spec=$lock.reference },
        @{ Folder='ps5-official-firmware-list'; Spec=$lock.firmware_metadata }
    )
}
foreach ($source in $sources) {
    $directory = Join-Path $root ('third_party\' + $source.Folder)
    if (!(Test-Path -LiteralPath (Join-Path $directory '.git'))) {
        New-Item -ItemType Directory -Path $directory -Force | Out-Null
        git init --quiet $directory
        if ($LASTEXITCODE -ne 0) { throw 'git init failed' }
        git -C $directory remote add origin $source.Spec.url
        if ($LASTEXITCODE -ne 0) { throw 'git remote failed' }
        git -C $directory fetch --quiet --depth 1 origin $source.Spec.commit
        if ($LASTEXITCODE -ne 0) { throw 'Pinned fetch failed' }
        git -C $directory -c core.hooksPath=NUL checkout --quiet --detach FETCH_HEAD
        if ($LASTEXITCODE -ne 0) { throw 'Checkout failed' }
    }
    $head = git -C $directory rev-parse HEAD
    if ($head -ne $source.Spec.commit) { throw "Unexpected revision in $directory; preserve and inspect it" }
    Write-Output ($source.Folder + ' ' + $head)
}
Write-Output 'Pinned build checkouts ready.'
