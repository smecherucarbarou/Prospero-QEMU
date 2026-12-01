# Documented framebuffer graphics path

The first visible-output milestone uses our own x86-64 payload and QEMU's
`bochs-display` PCI device. It does not model or identify a Sony GPU. The
existing headless executable and all Phase 4 source remain usable.

## Build and reproduction

The separate executable is `build/qemu-display/qemu-system-x86_64.exe`, built
from the pinned QEMU revision plus the existing UART/interrupt/TSC overlays.
The previous executable remains at `build/qemu/qemu-system-x86_64.exe`.
The SDL/pixman build requires MSYS2 UCRT64 SDL2 and pixman development packages.
SDL2 was already installed; pixman was installed with package integrity checks.
The build uses two compiler jobs by default on this 16 GiB host.

```powershell
# Install only if missing, in an MSYS2 UCRT64 environment:
pacman -S --needed mingw-w64-ucrt-x86_64-SDL2 mingw-w64-ucrt-x86_64-pixman

# From <repo> in PowerShell:
.\scripts\build-qemu-display.ps1 -Jobs 2
python scripts/build-framebuffer-verifier.py
.\scripts\test-phase5.ps1
python scripts/graphics.py --display sdl --hold-seconds 600
```

The Python launcher supplies the UCRT64 runtime DLL search path and installed
SeaBIOS directory, records firmware/executable hashes, and owns/cleans up its
QEMU child. Closing the window or reaching the bounded hold time ends the demo.
Without `--display sdl`, tests verify an offscreen QEMU scanout. That alone is
not evidence of a visible native window.

## Guest device and renderer

The documented [QEMU standard display interface](https://www.qemu.org/docs/master/specs/standard-vga.html)
provides PCI ID `1234:1111`, framebuffer BAR0 and register BAR2. The exact local
implementation was reviewed at pinned QEMU commit
`98b060da3a4f92b2a994ead5b16a87e783baf77c` in
`hw/display/bochs-display.c` and `include/hw/display/bochs-vbe.h`.
The launcher selects `bochs-display,vgamem=16M,romfile=`. It uses no display ROM
or downloaded guest display driver. Standard installed PC boot firmware still
performs PCI resource allocation and Multiboot loading.

Our guest enumerates PCI bus 0, enables the memory command bit, discovers the
32-bit memory BARs, checks interface ID/capacity, writes mode registers and
reads them back. No hardcoded framebuffer physical address is assumed. It
sets the QEMU byte-order extension to little-endian and uses 32-bit BGRX pixels
(`B,G,R,X` in memory; the high byte is ignored by scanout). Other formats are
explicitly outside the current renderer contract.

The guest uses CPU stores to draw a background, independently defined 5x7
glyphs, three status rows and primary-color bars. There is no host-rendered
background image copied into VRAM. The title/subtitle explicitly identify an
independently authored guest and PCI framebuffer. The three frames show CPU
long-mode readiness, PCI framebuffer readiness and completed pixel output.
These are laboratory initialization checkpoints, not Sony OS milestones.

Both 640x480 with 656-pixel virtual width (2624-byte stride) and 800x600 with
800-pixel virtual width (3200-byte stride) pass. Padding is filled with a
magenta sentinel and excluded from visible scanout. The 640x480 mode was also
observed in the actual SDL window; the other mode is covered by scanout tests.

## Frame lifetime and verification

The graphics payload reuses the existing own Multiboot/long-mode loader and
64-byte handoff ABI. Its additional mailbox begins at handoff PA + `0x100`.
All fields are little-endian; the mailbox is a **lab protocol**, not a console
device register map.

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | 8 | `P5GFX001` |
| 8 | 4 | Version 1 |
| 12 | 4 | Guest-published frame sequence, 1..3 |
| 16 | 4 | Host acknowledgement |
| 20, 24 | 4 each | Width, height |
| 28 | 4 | Byte stride |
| 32 | 4 | Format 1 = BGRX8888 little-endian |
| 36, 40 | 4 each | Discovered framebuffer and MMIO physical BARs |
| 44 | 4 | Stride times height |
| 48 | 4 | PCI configuration address |
| 52 | 4 | Explicit guest error code |
| 56 | 4 | FNV-1a checksum over the complete padded framebuffer |
| 60 | 4 | Read-back bits per pixel |

After rendering/checksum, the guest executes SFENCE and publishes the sequence.
It retains the frame until the matching ACK; a future ACK is a guest failure.
The host pauses the vCPU for coherent physical readback and QMP screendump,
checks mode/pitch/channel order/status pixels/padding, and compares **all visible
RGB bytes** from guest VRAM with QEMU scanout. It also verifies the guest's
checksum. Withholding ACK must retain the sequence/checksum. Only then does
the host write ACK outside the framebuffer and permit the next frame.
This is explicit laboratory frame ownership, not a claim of hardware vblank
synchronization, presentation latency or measured FPS.

Each run records exact launch arguments, PCI enumeration, mode, image hashes,
NASM commands, QMP/qtest transcripts, serial/debug output, CPU diagnostics and
frame hashes. QMP produces PPM images; a small lossless PNG evidence encoder
uses the [PNG format](https://www.w3.org/TR/png-3/) without an imaging dependency.
No image generator is used. Raw VRAM and guest executables stay in ignored runs;
curated PNG/JPEG evidence is saved separately.

`report.json` covers automated pixel checks and conservatively does not infer
window visibility. `ui-observation.json` records the independent Computer Use
observation of the real SDL window. `window-verification.json` ties it to the
successful run PID, executable, screenshot hash and automated report hash.
The saved window image is native JPEG; QMP-derived frame images are lossless PNG.

## Vulkan's precise role

The optional native consumer receives the **actual final guest framebuffer**,
removes row padding, converts BGRX to RGBA8 with opaque alpha, and uploads it
through the existing `gpu_texture_*` Vulkan API. It waits for completion,
reads back the image and verifies every byte. The host independently checks the
RGBA result against the guest's visible RGB pixels. Both tested resolutions
pass; resources are released and the live-resource count must return to zero.

The QEMU window is presented by **SDL/pixman**, with OpenGL disabled. Vulkan is
integrated as a checked consumer of guest pixel data, **not** as the QEMU
presentation engine, a zero-copy shared image or a translated guest GPU job.
The helper uses a bounded 32 MiB backend budget rather than allocating a PS5's
unified-memory size on the host. `--without-vulkan` tests the direct framebuffer
path independently.

Original graphics compatibility still requires guest GPU addressing/residency,
documented command queues/doorbells, packet interpretation, descriptors/tiling,
shader translation, cache/synchronization semantics and presentation interfaces.
None of those is supplied by selecting a standard PCI framebuffer.
