<div align="center">

![Prospero-QEMU](.github/assets/prospero-qemu-banner.svg)

[![CI](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml/badge.svg)](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml)
[![License: MIT / GPL-2.0-or-later](https://img.shields.io/badge/License-MIT%20%2F%20GPL--2.0--or--later-blue.svg)](LICENSE)
[![Languages: C · Python · x86-64](https://img.shields.io/badge/Languages-C%20%7C%20Python%20%7C%20x86--64-informational.svg)](#repository-structure)
[![Platforms: Windows · Linux](https://img.shields.io/badge/Platforms-Windows%20%7C%20Linux-lightgrey.svg)](#build-and-installation)

**Experimental full-system PlayStation 5 (AMD Oberon / Prospero) hardware emulation built on QEMU v11.0.0.**

</div>

> **Current Project Scope:** Prospero-QEMU is an early-stage systems research and hardware emulation project. **The sources in this repository do not boot the PS5 system software on their own, and no game runs.** In a private environment, with parts that are not published (see [docs/STATUS.md](docs/STATUS.md)), the 13.20 system software reaches its home screen. No proprietary firmware, decrypted kernels, cryptographic keys, or Sony binaries are included in or distributed by this repository.

---

## Overview & Architectural Goals

Prospero-QEMU models the PlayStation 5 SoC (`prospero` machine) as a clean, out-of-tree patch stack and device tree layered on upstream **QEMU v11.0.0** (`98b060d`), paired with a deterministic Multiboot handoff builder, a low-overhead QEMU TCG observation plugin (`prospero-mon`), and synthetic verification suites.

Key architectural goals:

1. **Full-system x86-64 SoC modeling:** Emulate the Zen 2 (`Family 17h`) CPU personality, PCIe root complex/ECAM/fabric topology, hypervisor (`VMMCALL`) and IOMMU interfaces, PSP/SBL mailboxes, Titania southbridge, and Salina I/O peripherals.
2. **Non-intrusive observability:** Observe guest boot progression, retired instructions, exception edges, and milestones through `prospero-mon` and QMP without mutating guest state at runtime.
3. **Clean-room & lawful boundaries:** Never ship proprietary binaries, never implement cryptographic decryption or signature forgery, and keep QEMU (`GPL-2.0-or-later`) and host/test tooling (`MIT`) cleanly separated.
4. **Reproducible synthetic verification:** Validate device models, x86-64 instruction/paging semantics, and Vulkan host capability paths with standalone unit tests and `qtest` harnesses.

---

## Architecture

```mermaid
flowchart TB
    subgraph Host["Host Tooling & Verification (MIT)"]
        Launcher["prospero.run\n(QMP + Boot Launcher)"]
        Handoff["prospero.boot.handoff\n(Multiboot + loader.S)"]
        Lab["ps5lab & tests\n(Synthetic Semantics & qtest)"]
        VulkanLab["gpu/\n(Host Vulkan Capability Lab)"]
    end

    subgraph QEMU["QEMU v11.0.0 + Prospero Overlay (GPL-2.0-or-later)"]
        TCG["x86-64 TCG & Zen 2 Patches\n(MSRs, TSC/APIC, Legacy LBR)"]
        Plugin["prospero-mon TCG Plugin\n(Milestones & Exception Log)"]
        Machine["prospero Machine (machine.c)"]

        subgraph SoC["Prospero SoC & Southbridge Models"]
            HV["HV & IOMMU\n(hv.c, hv_iommu.c)"]
            PCI["Root Complex & Fabric\n(rc.c, ecam.c, fabric.c, regfn.c)"]
            PSP["PSP & SBL Front End\n(psp.c, psp_pci.c, sbl_hle.c)"]
            Titania["Titania UART & Glue\n(titania*.c)"]
            Salina["Salina AHCI / EMC / SFlash / xHCI / GbE\n(salina_*.c)"]
            GPU["GPU command processor, shaders, Vulkan\n(gpu*.c, rdna_*.c)"]
            DCN["Display & interrupt ring\n(dcn.c, gpu_engine.c)"]
            Storage["Titania NVMe, FTL, NAND\n(titania_ftl.c, openfw_nand.c)"]
            MP4["MP4 coprocessor interface\n(mp4*.c)"]
        end
    end

    Handoff -->|"Multiboot ELF + Boot Page"| Launcher
    Launcher -->|"Launch + QMP"| Machine
    Machine --> TCG
    TCG --> Plugin
    Machine --> SoC
    Lab -->|"qtest / Synthetic Guests"| QEMU
    VulkanLab -.->|"Host Vulkan Headers"| Host
```

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

---

## Hardware Emulation Status

| Subsystem | Implementation | Status | Notes |
| :--- | :--- | :---: | :--- |
| **Machine & Topology** | `machine.c`, `prospero.h` | **Functional (Experimental)** | Wires `prospero` machine, memory map, PCIe buses, and Zen 2 CPU defaults |
| **CPU & x86-64 TCG** | `prospero/qemu/patches/0007`–`0014`, `0023`–`0027`, `qemu-overlay/patches/` | **Functional (Experimental)** | Family 17h P-state/IBS/SoC timestamp MSRs, fixed TSC/APIC timer, AMD legacy LBR, slowed guest clock |
| **Hardware acceleration (Windows)** | `prospero/qemu/patches/0028`–`0041` | **Functional (Experimental)** | Zen 2 guest on Hyper-V (WHPX) on an Intel host, APICs in the hypervisor, written-page tracking |
| **Hypervisor & IOMMU** | `hv.c`, `hv_iommu.c` | **Partial / Experimental** | `VMMCALL` dispatch (`0x01`–`0x08` class probes), IOMMU attach/page-table handling; unsupported calls stop cleanly |
| **PCIe Root Complex & Fabric** | `rc.c`, `ecam.c`, `fabric.c`, `regfn.c` | **Partial** | ECAM config space, SoC/GPU bus separation, register-file presets & counters |
| **PSP & SBL Front End** | `psp.c`, `psp_pci.c`, `sbl_hle.c` | **Minimal / Non-Crypto** | Queued replies, module spawn/exit tokens, scanout and TLB configuration, keyless SHA, clock query. No authentication service; other requests fail |
| **Titania Southbridge** | `titania.c`, `titania_glue.c`, `titania_pcie.c`, `ps5-titania-uart.c` | **Partial** | MMIO UART TX/RX console output and PCIe glue; verified via qtest |
| **Salina Peripherals** | `salina_ahci.c`, `salina_emc.c`, `salina_sflash.c`, `salina_xhci.c`, `0016-xhci-split-control-td.patch` | **Partial** | AHCI, EMC, SFlash, and xHCI split control TD support; NVMe queue migration (`0015`) |
| **MP4** | `mp4.c`, `mp4_fw.c` | **Partial** | A53 I/O mailbox command subset |
| **Audio coprocessors** | `acv*.c`, `ajm_*.c` | **Partial** | ACV wave programs run in an interpreter; an AJM job subset. No sound output |
| **Video decoder** | `gpu_vcn*.c` | **Partial** | HEVC Main and Main 10 through Direct3D 11 on Windows. No H.264 |
| **Controller** | `usb_dualsense.c`, `prospero_pad.c`, `prospero_xinput.c` | **Functional (Experimental)** | USB DualSense driven by the keyboard, a script or an XInput pad |
| **GPU command processor & shaders** | `gpu_cp.c`, `gpu_shader.c`, `rdna_ir.c`, `gpu_tess.c`, `gpu_surface.c`, `gpu_sdma.c` | **Experimental** | PM4 and SDMA subsets, software RDNA interpreter and rasterizer |
| **Vulkan backend** | `rdna_spirv.c`, `gpu_vulkan.c`, `gpu_vk_draw.c` | **Experimental** | Translates shaders to SPIR-V, keeps render targets and buffers on the host GPU; falls back to the interpreter |
| **Display & interrupt ring** | `dcn.c`, `gpu_engine.c` | **Partial** | Scanout, HUBP latching, page flips, vertical interrupts and IH vectors |
| **Storage** | `titania_pcie.c`, `titania_ftl.c`, `openfw_nand.c` | **Partial** | NVMe vendor commands, virtual FTL, open NAND interface |
| **Guest programs** | `prospero/native/` | **Experimental** | Authored PID 1, AV control and GPU command-builder replacements |
| **Observability Plugin** | `contrib/plugins/prospero-mon.c` | **Functional** | Bounded instruction counter, milestone address hit log, and exception summary |

---

## Milestones

| Scope | Milestone |
| :--- | :--- |
| **Reproducible from this repository** | Emulator and plugin build; device qtests and authored-guest tests; synthetic CPU, ELF, paging and boot-contract tests |
| **Private environment only** (needs local 13.20 system software, a secure-processor compatibility layer and small in-memory guest patches; none of them is published) | The system software completes its initial setup and shows the home screen, settings and control center in 4K at up to 30 frames per second with the guest clock at half speed |
| **Not achieved** | Sound output, network services, game execution |

Full list: [docs/STATUS.md](docs/STATUS.md).

---

## Build and Installation

Needs Git, Python 3.10+, a C toolchain with Ninja, GLib and pixman, and Vulkan headers. Windows builds use MSYS2 UCRT64. Full prerequisites: [docs/BUILDING.md](docs/BUILDING.md).

```bash
git clone --depth 1 --branch v11.0.0 https://github.com/qemu/qemu.git third_party/qemu
bash scripts/build-prospero-qemu.sh
```

Outputs are `build/prospero-qemu/out/qemu-system-x86_64` and `contrib/plugins/prospero-mon.*` next to it.

To launch with your own lawfully obtained plaintext kernel (none is distributed):

```bash
python -m prospero.run --qemu build/prospero-qemu/out/qemu-system-x86_64 --kernel /path/to/kernel.elf
```

---

## Testing

`scripts/run-tests.py` runs the test suites and classifies every outcome into **passed**, **skipped (no QEMU / environment)**, **skipped (requires excluded local artifacts)**, or **failed**:

```bash
# Run all synthetic unit tests
python scripts/run-tests.py

# Include QEMU device qtest suites once Prospero-QEMU is built
PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64 python scripts/run-tests.py --suite prospero -v
```

### Verified Results (Windows 11, MSYS2 UCRT64 build, Python 3.12 + `capstone 5.0.7`)

| Suite | Total Run | Passed | Skipped (No QEMU / Other) | Skipped (Needs Local Artifacts) | Failed |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `tests` | 623 | **490** | 22 | 111 | **0** |
| `prospero/tests` with the built emulator | 431 | **403** | 28 | 0 | **0** |

---

## Roadmap

1. **Speed:** run the guest clock at full speed; compile large shaders without stalling the guest's queue.
2. **Media:** sound output, the remaining audio codecs, H.264.
3. **System bring-up:** model more of the services userland needs.
4. **Portability:** verify Linux builds of the current sources.

---

## Current Limitations & Unsupported Features

- **No game support, no sound output, no network services.**
- **No secure processor:** no PSP firmware, authentication, decryption or keys. Unmodified guest software that depends on them does not run, so these sources alone do not reach the system's user interface.
- **GPU work is not validated against hardware.** Unsupported draws are skipped or run slowly in software.
- **Artifact-dependent tests** in `tests/` skip when local `evidence/`, `research/` or `third_party/qemu` directories are absent.

---

## Repository Structure

```text
Prospero-QEMU/
├── .github/                  # CI workflow, issue forms, PR template, branding
├── configs/                  # Lab profiles (mpbs-lab, pmap-lab, boot, synthetic)
├── docs/                     # Architecture, build, status & historical research reports
├── gpu/                      # Standalone host Vulkan probe & command-queue tests (MIT)
├── guest/                    # Independently authored x86-64/C synthetic probes (MIT)
├── LICENSES/                 # Full GPL-2.0-or-later license text
├── prospero/
│   ├── boot/                 # Multiboot handoff builder (handoff.py, loader.S)
│   ├── native/               # Authored guest programs (MIT)
│   ├── qemu/
│   │   ├── patches/          # Prospero QEMU v11.0.0 patch stack
│   │   ├── series            # Ordered patch application list
│   │   └── tree/             # Prospero machine, SoC devices, GPU, & prospero-mon plugin
│   ├── tests/                # QEMU qtest device & regression suites
│   ├── tools/                # Standalone disk image utilities (mkfat32_disk.py)
│   └── run.py                # QMP + prospero-mon launcher
├── ps5lab/                   # Synthetic x86/paging/boot-contract verification modules
├── qemu-overlay/             # Early TCG/device overlay fragments & patches
├── scripts/                  # Build, bootstrap, tool-check, & classified test runner
├── tests/                    # Python unit & contract test suite
├── CONTRIBUTING.md           # Contribution rules & clean-room boundaries
├── LICENSE                   # MIT root license + GPL-2.0-or-later exceptions
├── THIRD_PARTY_NOTICES.md    # Upstream attributions & license summary
└── tools.lock.json           # Pinned upstream QEMU, Vulkan-Headers, & optional refs
```

---

## Contributing

Contributions that respect our clean-room and licensing boundaries are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) before opening an issue or pull request.

- Do **not** submit proprietary firmware, binaries, `.pup`/`.self`/`.sprx` files, keys, or memory dumps.
- Keep `GPL-2.0-or-later` (`prospero/qemu/tree/`, `qemu-overlay/`, patches) and `MIT` (tooling, tests, `gpu/`, `guest/`, `docs/`) SPDX headers accurate.

---

## Licensing & Third-Party Acknowledgments

- **Root License:** [MIT License](LICENSE) for tooling, harnesses, `gpu/`, `guest/`, `ps5lab/`, `prospero/native/`, `scripts/`, `tests/`, and `docs/`.
- **QEMU Components:** `GPL-2.0-or-later` ([LICENSES/GPL-2.0-or-later.txt](LICENSES/GPL-2.0-or-later.txt)) for `prospero/qemu/tree/**` and `qemu-overlay/**`. Patches under `prospero/qemu/patches/` and `qemu-overlay/patches/` retain the licenses of the upstream QEMU `v11.0.0` files they modify.
- **Third-Party Dependencies:** See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for QEMU, Khronos `Vulkan-Headers`, Capstone, and optional historical research references.

---

## Disclaimer

Prospero-QEMU is an independent, clean-room open-source research and emulation project. It is **not** affiliated with, endorsed by, or sponsored by Sony Interactive Entertainment Inc. "PlayStation" and "PS5" are registered trademarks of Sony Interactive Entertainment Inc.
