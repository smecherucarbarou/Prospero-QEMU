# OpenGnmDriverSys command core

This independently authored C core supplies a bounded SDMA copy/fence encoder
and selected 07.00 Gnm PM4 command builders through its `ogds_*` API.
It neither registers a system service nor changes credentials.
It is not a replacement staged as `libSceGnmDriver_sys.prx`; no Sony NID or
module export is supplied. The selected Gnm CPU calling contracts are checked
against a locally held original library (that comparison harness is not distributed); module lifecycle, native submission
and Agc ABI compatibility remain unverified.

All argument and capacity checks finish before changing any command word.
Spans describe caller-owned GPU virtual memory, with checked offsets, sizes,
48-bit addresses and fence alignment. The current 64 KiB limit matches the
already implemented laboratory SDMA subset. Describing a span grants no
memory ownership, GPU mapping or kernel permission. Queue ownership,
resource allocation, native submission, graphics CP execution, shader execution,
service startup and native presentation remain unimplemented.

Packet fields follow AMD's public
[Navi10 SDMA definitions](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/amdgpu/navi10_sdma_pkt_open.h)
and [Linux SDMA copy emission](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/amdgpu/sdma_v5_0.c).
The seven-dword linear-copy packet is followed by a four-dword fence. No
completion is reported by the encoder; actual GPU execution must supply it.

Build an x86-64 freestanding position-independent archive locally:

```powershell
python prospero/native/opengnmdriversys/build.py --out build/opengnmdriversys
```

`test_opengnmdriversys.py` compiles this same C source into an authored i386
Multiboot guest and executes it on the CPU in full-system QEMU. The guest
checks nine invalid-argument/capacity cases without partial emission, then
submits an unaligned 256-byte copy and fence to the existing synthetic SDMA
engine. Destination bytes, neighboring bytes, consumer position and the actual
fence are checked. A second boot leaves synthetic engines disabled and verifies
there is no copy or fabricated fence. Both record UART `G` only after their
checks succeed. Neither boot uses the Sony kernel or claims native graphics.

The production C core contains no PCI/MMIO access. Raw PCI setup is confined
to the standalone authored test guest. Future native integration requires
an independently verified supported allocation/submission interface under
the caller's legitimate authority; no authorization boundary is replaced.

## 07.00 Gnm command interfaces

`src/gnm.c` implements these CPU command-building contracts. Sizes include
the entire trailing NOP reservation and are in **dwords**. Except for shader
setup, the size argument must equal the listed reservation exactly. The
caller owns and initializes the entire reservation; ignored NOP payloads
retain their original contents, matching the inspected routines.

| Independent API suffix after `ogds_gnm_` | Original routine | Reserved dwords |
| --- | --- | --- |
| `dispatch_direct` | `sceGnmDispatchDirect` | 9 |
| `dispatch_indirect` | `sceGnmDispatchIndirect` | 7 |
| `dispatch_indirect_mec` | `sceGnmDispatchIndirectOnMec` | 8 |
| `draw_index_auto` | `sceGnmDrawIndexAuto` | 7 |
| `draw_index` | `sceGnmDrawIndex` | 10 |
| `set_cs_shader` | `sceGnmSetCsShaderWithModifier` | 25, size argument may be larger |
| `compute_wait_on_address` | `sceGnmComputeWaitOnAddress` | 14 |

The shader builder binds seven caller-supplied raw compute registers; it
does not translate or manufacture shader code. A zero modifier preserves
RSRC1; a nonzero modifier replaces only bits 6..9. Invalid register descriptors
return an error without the original library's imported diagnostic callback.
The draw and dispatch flag masks, accepted zero counts, indirect-address
checks, and memory/register selection and address truncation in the wait
builder follow the inspected Gnm contracts. These low-level interfaces do
not establish address ownership or validate a mapped allocation. In particular,
the compatibility wait builder can encode a register poll below address 64 KiB;
it must not be used as an unrestricted native submission interface.

Packet field terminology is cross-checked against AMD's public
[PAL PFP packet definitions](https://raw.githubusercontent.com/GPUOpen-Drivers/pal/dev/src/core/hw/gfxip/gfx9/chip/gfx9_plus_merged_f32_pfp_pm4_packets.h)
and [PAL MEC packet definitions](https://raw.githubusercontent.com/GPUOpen-Drivers/pal/dev/src/core/hw/gfxip/gfx9/chip/gfx9_plus_merged_f32_mec_pm4_packets.h).
The firmware-specific reservations and input policy come from the inspected
local 07.00 plaintext Gnm image, rather than a claim that PAL specifies Sony's
ABI. No Sony binary bytes are included in source or the built archive.

The comparison against the original routines needs a locally held Sony library
and is therefore not part of the public test suite.
