# Architecture

Prospero-QEMU is a patch series plus a set of new source files on top of
upstream QEMU v11.0.0. The guest CPU runs under TCG or Windows Hyper-V (WHPX),
with Linux KVM acceleration currently work in progress (see [KVM_WIP.md](KVM_WIP.md)).
The `prospero` machine adds the SoC and southbridge devices.

```text
prospero.run ──► boot handoff ──► qemu-system-x86_64 -machine prospero
     │                                   │
     └── QMP + prospero-mon plugin ◄─────┤
                                         ├── CPU: TCG / WHPX (KVM WIP) + Family 17h patches
                                         ├── HV / IOMMU
                                         ├── PCIe root complex, ECAM, fabric
                                         ├── PSP mailbox + SBL front end (minimal, non-crypto)
                                         ├── Titania storage, Salina peripherals, MP4
                                         ├── Audio: ACV, AJM (ATRAC9/CELT/AC-3/DTS), Azalia
                                         ├── Video: VCN HEVC (D3D11 on Windows)
                                         └── GPU ── command processor ──┬── software interpreter
                                                │                       └── Vulkan backend
                                                └── DCN display + interrupt ring
```

Device sources are under `prospero/qemu/tree/hw/i386/prospero/`.

## Boot and observation

`prospero/boot/` builds a Multiboot loader and the initial memory image from a
user-supplied kernel. `prospero/run.py` starts QEMU and observes it through QMP
and the `prospero-mon` TCG plugin. It does not change guest registers or memory
after start.

## GPU

| Part | Sources |
| --- | --- |
| PM4 command processor | `gpu_cp.c` |
| Shared RDNA decoder and ALU semantics | `rdna_ir.c` |
| Software shader interpreter and rasterizer | `gpu_shader.c` |
| Tessellator | `gpu_tess.c` |
| RDNA to SPIR-V translator | `rdna_spirv.c` |
| Vulkan compute, graphics, detile/tile & guest sync | `gpu_vulkan.c`, `gpu_vk_draw.c`, `gpu_vk_detile.c`, `gpu_vk_guest.c`, `gpu_vk_ms.c`, `gpu_vk_pipeline_key.c`, `shaders/` |
| Dirty-page & GPU-owned RAM tracking | `gpu_dirty.c`, `gpu_dirty_core.h`, `gpu_owed.c` |
| Surface layouts, DCC clear codes, BC formats | `gpu_surface.c`, `gpu_swizzle.h` |
| SDMA engines | `gpu_sdma.c` |
| VCN video decoder (HEVC Main / Main 10) | `gpu_vcn.c`, `gpu_vcn_dec.c`, `gpu_vcn_d3d11.c` |
| Bounded SDMA0 and interrupt ring transport | `gpu_engine.c`, `gpu_vm.h` |

Both shader paths share one decoder. Work the Vulkan path cannot translate
faithfully runs on the interpreter, and unsupported packets stop their queue
instead of reporting completion.

Runtime switches:

| Variable | Effect |
| --- | --- |
| `PROSPERO_VK_DRAW=0` | Send all draws to the interpreter |
| `PROSPERO_GPU_BACKEND=sw` | Use the software path for compute |
| `PROSPERO_HDMI_RES=1080p\|1440p` | Opt-in VERDE HDMI EDID advertisement via `salina_emc.c` (default unset = native 4K) |

`-global prospero-gpu.synthetic-engines=on` enables the laboratory SDMA0 engine
used by the synthetic tests. It is off by default.

## Display and interrupts

`dcn.c` models timing generators, HUBP surface latching, scanout (including
tiled surfaces), vertical interrupts, and the matching
interrupt-handler (IH) ring vectors. The IH ring is written through the guest's
own GPU page tables.

## Storage

| Part | Sources |
| --- | --- |
| Titania PCIe functions and NVMe | `titania_pcie.c`, QEMU patches `0015`, `0017`, `0019`, `0020` |
| Virtual flash translation layer | `titania_ftl.c`, `scripts/provision-titania-ftl.py` |
| Open NAND interface for authored guests | `openfw_nand.c` |
| AHCI, SPI flash, xHCI | `salina_ahci.c`, `salina_sflash.c`, `salina_xhci.c` |

The FTL uses its own host-private metadata format, not Sony's on-media format.

## Secure processor boundary

No PSP or SBL firmware executes. `sbl_hle.c` answers a transport and
configuration subset: connect, module spawn tokens and exit, scanout region,
MP1 error detection toggle, MP4 TLB load, keyless one-shot SHA and a clock
query. It fails everything else. There is no authentication service, so the
emulator approves no executable and grants no process identity or activation
state.

## Guest programs

`prospero/native/` holds independently written guest-side replacements. See its
[README](../prospero/native/README.md).

## Earlier laboratory work

The architecture of the pre-Prospero-machine laboratory (synthetic guests,
`qemu-overlay/`, `ps5lab/`) is described in [LAB_ARCHITECTURE.md](LAB_ARCHITECTURE.md).
