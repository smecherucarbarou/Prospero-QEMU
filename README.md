<div align="center">

![Prospero-QEMU](.github/assets/prospero-qemu-banner.svg)

[![CI](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml/badge.svg)](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml)
[![License: MIT / GPL-2.0-or-later](https://img.shields.io/badge/License-MIT%20%2F%20GPL--2.0--or--later-blue.svg)](LICENSE)
[![Languages: C · Python · x86-64](https://img.shields.io/badge/Languages-C%20%7C%20Python%20%7C%20x86--64-informational.svg)](#repository-structure)
[![Platforms: Windows · Linux (WIP)](https://img.shields.io/badge/Platforms-Windows%20%7C%20Linux%20(WIP)-lightgrey.svg)](#build-and-installation)

**Experimental full-system PlayStation 5 (AMD Oberon / Prospero) hardware emulation built on QEMU v11.0.0.**

</div>

> **Current Project Scope:** Prospero-QEMU is an experimental systems research and hardware emulation project. **The sources in this repository do not boot the PS5 system software or games on their own.** In a private development environment, with locally held system software and unpublished compatibility layers (see [docs/STATUS.md](docs/STATUS.md)), the 13.20 system software reaches its 4K home screen at 30 FPS and **Resident Evil 3 (RE3) runs in-game at ~19–20 FPS** over WHPX + Vulkan on Windows. **No games, proprietary firmware, decrypted kernels, cryptographic keys, or Sony binaries are included in or distributed by this repository.**

---

## Overview & Architectural Goals

Prospero-QEMU models the PlayStation 5 SoC (`prospero` machine) as a clean, out-of-tree patch stack (`0001`–`0047`) and device tree layered on upstream **QEMU v11.0.0** (`98b060d`), paired with a deterministic Multiboot handoff builder, a low-overhead QEMU TCG observation plugin (`prospero-mon`), and extensive C and Python/qtest verification suites.

Key architectural goals:

1. **Full-system x86-64 SoC modeling:** Emulate the Zen 2 (`Family 17h`) CPU personality, PCIe root complex/ECAM/fabric topology, hypervisor (`VMMCALL`) and IOMMU interfaces, PSP/SBL mailboxes, Titania southbridge, Salina I/O peripherals, audio/video coprocessors, and RDNA 2 GPU.
2. **Hardware-accelerated execution:** Run guest code natively on Windows via Hyper-V (**WHPX**), with **Linux KVM acceleration currently Work In Progress (WIP)** (see [docs/KVM_WIP.md](docs/KVM_WIP.md)).
3. **Clean-room & lawful boundaries:** Never ship proprietary firmware, games, or binaries; never implement cryptographic decryption, signature forgery, or security-processor bypasses; and keep QEMU (`GPL-2.0-or-later`) and host/test tooling (`MIT`) cleanly separated.
4. **Reproducible synthetic verification:** Validate device models, RDNA decoding/SPIR-V translation, audio codecs, x86-64 semantics, and Vulkan rendering paths with standalone C unit tests and `qtest` harnesses.

---

## Architecture

```mermaid
flowchart TB
    subgraph Host["Host Tooling & Verification (MIT)"]
        Launcher["prospero.run\n(QMP + Boot Launcher)"]
        Handoff["prospero.boot.handoff\n(Multiboot + loader.S)"]
        Lab["ps5lab & tests\n(Synthetic Semantics & qtest)"]
        VulkanLab["gpu/\n(Host Vulkan Capability Lab)"]
        LinuxCheck["scripts/linux-host.py\n(Linux/KVM WIP Checks)"]
    end

    subgraph QEMU["QEMU v11.0.0 + Prospero Overlay (GPL-2.0-or-later)"]
        Accel["x86-64 TCG / WHPX (KVM WIP)\n(Zen 2 MSRs, TSC/APIC, Dirty-Page & Owed RAM)"]
        Plugin["prospero-mon TCG Plugin\n(Milestones & Exception Log)"]
        Machine["prospero Machine (machine.c)"]

        subgraph SoC["Prospero SoC & Southbridge Models"]
            HV["HV & IOMMU\n(hv.c, hv_iommu.c)"]
            PCI["Root Complex & Fabric\n(rc.c, ecam.c, fabric.c, regfn.c)"]
            PSP["PSP & SBL Front End\n(psp.c, psp_pci.c, sbl_hle.c)"]
            Titania["Titania UART & Glue\n(titania*.c)"]
            Salina["Salina AHCI / EMC (VERDE EDID) / SFlash / xHCI / GbE\n(salina_*.c)"]
            GPU["GPU CP, RDNA->SPIR-V & Vulkan\n(gpu*.c, rdna_*.c, shaders/)"]
            Media["Audio & Video\n(acv*.c, ajm_*.c, azalia.c, gpu_vcn*.c)"]
            DCN["Display & Interrupt Ring\n(dcn.c, gpu_engine.c)"]
            Storage["Titania NVMe, FTL, NAND\n(titania_ftl.c, openfw_nand.c)"]
        end
    end

    Handoff -->|"Multiboot ELF + Boot Page"| Launcher
    Launcher -->|"Launch + QMP"| Machine
    Machine --> Accel
    Accel --> Plugin
    Machine --> SoC
    Lab -->|"qtest / Synthetic Guests"| QEMU
    VulkanLab -.->|"Host Vulkan Headers"| Host
```

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), [docs/analysis/shader-coverage.md](docs/analysis/shader-coverage.md), [docs/KVM_WIP.md](docs/KVM_WIP.md).

---

## Hardware Emulation Status

| Subsystem | Implementation | Status | Notes |
| :--- | :--- | :---: | :--- |
| **Machine & Topology** | `machine.c`, `prospero.h` | **Functional (Experimental)** | Wires `prospero` machine, memory map, PCIe buses, and Zen 2 CPU defaults |
| **CPU & x86-64 TCG** | `prospero/qemu/patches/0007`–`0014`, `0023`–`0027`, `0045`, `qemu-overlay/patches/` | **Functional (Experimental)** | Family 17h P-state/IBS/BAPM/SoC timestamp MSRs, fixed TSC/APIC timer, AMD legacy LBR, clock dilation |
| **Hardware Acceleration (Windows WHPX)** | `prospero/qemu/patches/0028`–`0047` | **Functional (Experimental)** | Full-speed Zen 2 guest on Intel/AMD Hyper-V, in-hypervisor APIC, Zen 2 `#UD` emulation (SHA-NI, SSE4a, `CLZERO`, `RDPRU`), dirty-page tracking, GPU-owned RAM pages |
| **Linux / KVM Acceleration** | `docs/KVM_WIP.md`, `docs/analysis/linux-host.md`, `scripts/linux-host.py` | **Work In Progress (WIP)** | Offline Linux source/host/artifact checks and KVM design; guest KVM execution is not yet enabled in `machine.c` |
| **Hypervisor & IOMMU** | `hv.c`, `hv_iommu.c` | **Partial / Experimental** | `VMMCALL` dispatch (`0x01`–`0x08` class probes), IOMMU attach/page-table handling; unsupported calls stop cleanly |
| **PCIe Root Complex & Fabric** | `rc.c`, `ecam.c`, `fabric.c`, `regfn.c` | **Partial** | ECAM config space, SoC/GPU bus separation, lockless register-file reads & counters |
| **PSP & SBL Front End** | `psp.c`, `psp_pci.c`, `sbl_hle.c` | **Minimal / Non-Crypto** | Queued replies, module spawn/exit tokens, scanout and TLB configuration, keyless SHA, clock query. No authentication service; other requests fail |
| **Titania Southbridge** | `titania.c`, `titania_glue.c`, `titania_pcie.c`, `ps5-titania-uart.c` | **Partial** | MMIO UART TX/RX console output and PCIe glue; verified via qtest |
| **Salina Peripherals** | `salina_ahci.c`, `salina_emc.c`, `salina_gbe.c`, `salina_sflash.c`, `salina_xhci.c`, `0016`, `0044` | **Partial** | AHCI, EMC (including opt-in VERDE HDMI EDID via `PROSPERO_HDMI_RES`), GbE, SFlash, xHCI split control TD & IOC TRB events; NVMe queue migration (`0015`) |
| **MP4** | `mp4.c`, `mp4_fw.c` | **Partial** | A53 I/O mailbox command subset |
| **Audio** | `acv*.c`, `ajm_*.c`, `azalia.c`, `ac3_enc.c`, `dts_enc.c`, `libatrac9/` | **Functional (Experimental)** | ACV interpreter + fast path, lockless AJM worker with ATRAC9 (`LibAtrac9`, MIT), CELT, AC-3/DTS encoders, and Azalia host audio output |
| **Video Decoder** | `gpu_vcn*.c` | **Partial** | HEVC Main and Main 10 through Direct3D 11 on Windows (no H.264; Linux VA-API/Vulkan Video not yet implemented) |
| **Controller** | `usb_dualsense.c`, `prospero_pad.c`, `prospero_xinput.c` | **Functional (Experimental)** | USB DualSense driven by keyboard, script, or XInput controller |
| **GPU Command Processor & Shaders** | `gpu_cp.c`, `gpu_shader.c`, `rdna_ir.c`, `gpu_tess.c`, `gpu_surface.c`, `gpu_sdma.c` | **Experimental** | PM4/SDMA subsets, shared RDNA 2 decoder (`docs/analysis/shader-coverage.md`), software interpreter/rasterizer |
| **Vulkan Backend** | `rdna_spirv.c`, `gpu_vulkan.c`, `gpu_vk_*.c`, `gpu_dirty.c`, `gpu_owed.c`, `shaders/` | **Experimental** | RDNA-to-SPIR-V (multi-wave subgroup32, HW FP16/3D/gather, direct image stores), GPU compute detile/tile/merge/pack, VRAM mirror with EPT lazy writeback, GPU-side indirect draws |
| **Display & Interrupt Ring** | `dcn.c`, `gpu_engine.c` | **Partial** | Scanout, HUBP latching, page flips, vertical interrupts, and IH vectors |
| **Storage** | `titania_pcie.c`, `titania_ftl.c`, `openfw_nand.c` | **Partial** | NVMe vendor commands, virtual FTL, open NAND interface |
| **Guest Programs** | `prospero/native/` | **Experimental** | Independently authored PID 1, AV control, and GPU command-builder replacements |
| **Observability Plugin** | `contrib/plugins/prospero-mon.c` | **Functional** | Bounded instruction counter, milestone address hit log, and exception summary |

---

## Milestones

| Scope | Milestone |
| :--- | :--- |
| **Reproducible from this repository** | Clean emulator and monitor plugin build (0 errors/warnings); 11/11 C unit test suites; synthetic Python, x86/paging, audio codec, Linux-host check, and QEMU/Vulkan qtest suites |
| **Private environment only** *(requires locally held 13.20 system software, a private game copy, a secure-processor compatibility layer, and small in-memory guest patches — **none of which is published here**)* | • **Home screen, settings & control center:** 4K at **30 FPS** with full-speed guest clock and audio.<br>• **Resident Evil 3 (RE3):** boots past menus/cutscenes and runs **in-game at ~19–20 FPS** (`50–52 ms/frame`, `84–88% <= 3× VSync`, 0 visual errors, 1080p HDMI EDID / `3360×1890` internal render) on Windows 11 (WHPX + Vulkan, Intel Core i7-10700 + NVIDIA RTX 5060 Ti). |
| **Work In Progress / Not achieved** | **Linux KVM acceleration (WIP — see [docs/KVM_WIP.md](docs/KVM_WIP.md))**, 30 FPS in-game target (currently capped by Windows WHPX dirty-page query overhead), H.264 video decode, online/network services |

Full list: [docs/STATUS.md](docs/STATUS.md).

---

## Build and Installation

Needs Git, Python 3.12+, a C toolchain with Ninja, GLib and pixman. Windows builds use MSYS2 UCRT64. Full prerequisites: [docs/BUILDING.md](docs/BUILDING.md).

```bash
git clone --depth 1 --branch v11.0.0 https://github.com/qemu/qemu.git third_party/qemu
bash scripts/build-prospero-qemu.sh
```

Outputs are `build/prospero-qemu/out/qemu-system-x86_64` (`.exe` on Windows) and `contrib/plugins/*prospero-mon.*` next to it.

To launch with your own lawfully obtained plaintext kernel (none is distributed):

```bash
python -m prospero.run --qemu build/prospero-qemu/out/qemu-system-x86_64 --kernel /path/to/kernel.elf
```

---

## Testing

`scripts/run-tests.py` runs the Python test suites and classifies every outcome into **passed**, **skipped (no QEMU / environment)**, **skipped (requires excluded local artifacts)**, or **failed**:

```bash
# Run all synthetic unit tests (no QEMU binary needed)
python scripts/run-tests.py

# Include QEMU device & Vulkan qtest suites once Prospero-QEMU is built
PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64 PROSPERO_VULKAN_TEST=1 \
  python scripts/run-tests.py --suite prospero -v

# Run all 11 C unit test suites against the built tree
python scripts/run-unit-tests.py --build build/prospero-qemu/out
```

### Verified Results (Windows 11, MSYS2 UCRT64 build, Python 3.12 + `capstone 5.0.7`)

| Suite | Total Run | Passed | Skipped (No QEMU / Other) | Skipped (Needs Local Artifacts) | Failed |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `scripts/run-unit-tests.py` (11 C suites) | 11 suites | **11 suites** | 0 | 0 | **0** |
| `tests` (synthetic Python + Linux host checks) | 627 | **494** | 22 | 111 | **0** |
| `prospero/tests` (CI / no QEMU binary) | 899 | **120** | 779 | 0 | **0** |
| `prospero/tests` (built emulator + Vulkan) | 899 | **843** | 50 | 0 | 6* |

*\*6 known failures in `prospero/tests` under Vulkan (`test_gpu_precompile` queue-count checks [3], `test_gpu_bvh.test_groups`, `test_gpu_pointers.test_textures`, `test_gpu_ps_pick.test_group_trusted`), matching the current development branch.*

---

## Roadmap

1. **Linux KVM acceleration (WIP):** implement KVM CPUID/MSR/TSC/dirty-log/hypercall support ([docs/KVM_WIP.md](docs/KVM_WIP.md)) to remove the Windows WHPX dirty-bitmap bottleneck and push toward 30 FPS in-game.
2. **GPU & shader completeness:** close remaining RDNA 2 coverage gaps ([docs/analysis/shader-coverage.md](docs/analysis/shader-coverage.md)) and fix the 6 known Vulkan qtest regressions.
3. **Media & Linux portability:** add H.264 decode, Linux VA-API/Vulkan Video backend, and Linux gamepad input; verify end-to-end Linux builds.

---

## Current Limitations & Unsupported Features

- **No games, firmware, keys, or security-processor bypasses are included.** Unmodified PS5 software depending on PSP/SBL authentication does not run from these public sources alone.
- **Linux KVM is Work In Progress (WIP):** only offline host/build checks and design notes are in the tree; `machine.c` does not yet accept `-accel kvm`.
- **GPU rendering is not validated against real hardware.** Unsupported draws fall back to the software interpreter or stop their queue.
- **Artifact-dependent tests** in `tests/` skip when local `evidence/`, `research/`, or `third_party/qemu` directories are absent.

---

## Repository Structure

```text
Prospero-QEMU/
├── .github/                  # CI workflow, issue forms, PR template, branding
├── configs/                  # Lab profiles (mpbs-lab, pmap-lab, boot, synthetic)
├── docs/                     # Architecture, build, status, KVM WIP & shader coverage docs
├── gpu/                      # Standalone host Vulkan probe & command-queue tests (MIT)
├── guest/                    # Independently authored x86-64/C synthetic probes (MIT)
├── LICENSES/                 # Full GPL-2.0-or-later license text
├── prospero/
│   ├── boot/                 # Multiboot handoff builder (handoff.py, loader.S)
│   ├── native/               # Authored guest programs (MIT)
│   ├── qemu/
│   │   ├── patches/          # Prospero QEMU v11.0.0 patch stack (0007-0047)
│   │   ├── series            # Ordered patch application list
│   │   └── tree/             # Prospero machine, SoC devices, GPU, audio, shaders & plugin
│   ├── tests/                # QEMU qtest device, audio, video & GPU/Vulkan regression suites
│   ├── tools/                # Standalone disk image utilities (mkfat32_disk.py)
│   └── run.py                # QMP + prospero-mon launcher
├── ps5lab/                   # Synthetic x86/paging/boot-contract verification modules
├── qemu-overlay/             # Early TCG/device overlay fragments & patches (0001-0006)
├── scripts/                  # Build, unit-test runner, Linux host checks & classified test runner
├── tests/                    # Python unit & contract test suite
├── CONTRIBUTING.md           # Contribution rules & clean-room boundaries
├── LICENSE                   # MIT root license + GPL-2.0-or-later exceptions
├── THIRD_PARTY_NOTICES.md    # Upstream attributions (QEMU, Vulkan-Headers, LibAtrac9, Capstone)
└── tools.lock.json           # Pinned upstream QEMU, Vulkan-Headers, & optional refs
```

---

## Contributing

Contributions that respect our clean-room and licensing boundaries are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) before opening an issue or pull request.

- Do **not** submit proprietary firmware, games, binaries, `.pup`/`.self`/`.sprx` files, keys, or memory dumps.
- Keep `GPL-2.0-or-later` (`prospero/qemu/tree/`, `qemu-overlay/`, patches) and `MIT` (tooling, tests, `gpu/`, `guest/`, `docs/`, `libatrac9/`) SPDX headers accurate.

---

## Licensing & Third-Party Acknowledgments

- **Root License:** [MIT License](LICENSE) for tooling, harnesses, `gpu/`, `guest/`, `ps5lab/`, `prospero/native/`, `scripts/`, `tests/`, and `docs/`.
- **QEMU Components:** `GPL-2.0-or-later` ([LICENSES/GPL-2.0-or-later.txt](LICENSES/GPL-2.0-or-later.txt)) for `prospero/qemu/tree/**` and `qemu-overlay/**` (with vendored `libatrac9/` under its original MIT license). Patches under `prospero/qemu/patches/` and `qemu-overlay/patches/` retain the licenses of the upstream QEMU `v11.0.0` files they modify.
- **Third-Party Dependencies:** See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for QEMU, Khronos `Vulkan-Headers`, `LibAtrac9`, Capstone, and optional historical research references.

---

## Disclaimer

Prospero-QEMU is an independent, clean-room open-source research and emulation project. It is **not** affiliated with, endorsed by, or sponsored by Sony Interactive Entertainment Inc. "PlayStation" and "PS5" are registered trademarks of Sony Interactive Entertainment Inc.
