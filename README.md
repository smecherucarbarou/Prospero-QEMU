<div align="center">

![Prospero-QEMU](.github/assets/prospero-qemu-banner.svg)

[![CI](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml/badge.svg)](https://github.com/smecherucarbarou/Prospero-QEMU/actions/workflows/ci.yml)
[![License: MIT / GPL-2.0-or-later](https://img.shields.io/badge/License-MIT%20%2F%20GPL--2.0--or--later-blue.svg)](LICENSE)
[![Languages: C · Python · x86-64](https://img.shields.io/badge/Languages-C%20%7C%20Python%20%7C%20x86--64-informational.svg)](#repository-structure)
[![Platforms: Windows · Linux](https://img.shields.io/badge/Platforms-Windows%20%7C%20Linux-lightgrey.svg)](#build-and-installation)

**Experimental full-system PlayStation 5 (AMD Oberon / Prospero) hardware emulation built on QEMU v11.0.0.**

</div>

> **Current Project Scope:** Prospero-QEMU is an early-stage systems research and hardware emulation project. **VSH (shell/UI), graphical PS5 OS boot, and commercial game compatibility have NOT been achieved.** No proprietary firmware, decrypted kernels, cryptographic keys, or Sony binaries are included in or distributed by this repository.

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
            Salina["Salina AHCI / EMC / SFlash / xHCI\n(salina_*.c)"]
            MP4["MP4 & GPU / DCN Stubs\n(mp4*.c, gpu.c, dcn.c)"]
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

---

## Hardware Emulation Status

| Subsystem | Implementation | Status | Notes |
| :--- | :--- | :---: | :--- |
| **Machine & Topology** | `machine.c`, `prospero.h` | **Functional (Experimental)** | Wires `prospero` machine, memory map, PCIe buses, and Zen 2 CPU defaults |
| **CPU & x86-64 TCG** | `prospero/qemu/patches/0007`–`0014`, `qemu-overlay/patches/` | **Functional (Experimental)** | Family 17h P-state/IBS/SoC timestamp MSRs, fixed TSC/APIC timer, AMD legacy LBR |
| **Hypervisor & IOMMU** | `hv.c`, `hv_iommu.c` | **Partial / Experimental** | `VMMCALL` dispatch (`0x01`–`0x08` class probes), IOMMU attach/page-table handling; unsupported calls stop cleanly |
| **PCIe Root Complex & Fabric** | `rc.c`, `ecam.c`, `fabric.c`, `regfn.c` | **Partial** | ECAM config space, SoC/GPU bus separation, register-file presets & counters |
| **PSP & SBL Front End** | `psp.c`, `psp_pci.c`, `sbl_hle.c` | **Minimal / Non-Crypto** | Answers non-cryptographic SysMail (scanout region, MP1 error toggle, MP4 TLB load); fails all other SBL/AuthMgr requests cleanly |
| **Titania Southbridge** | `titania.c`, `titania_glue.c`, `titania_pcie.c`, `ps5-titania-uart.c` | **Partial** | MMIO UART TX/RX console output and PCIe glue; verified via qtest |
| **Salina Peripherals** | `salina_ahci.c`, `salina_emc.c`, `salina_sflash.c`, `salina_xhci.c`, `0016-xhci-split-control-td.patch` | **Partial** | AHCI, EMC, SFlash, and xHCI split control TD support; NVMe queue migration (`0015`) |
| **MP4** | `mp4.c`, `mp4_fw.c`, `ps5-mp4-assist.c` | **Stub / Partial** | A53 I/O mailbox and register interface; verified via `test_mp4_a53io.py` |
| **GPU & Display (DCN)** | `gpu.c`, `dcn.c`, `gpu/` | **Stub / Host Lab** | PCIe device & DCN stubs only; `gpu/` tests host Vulkan transfers with synthetic buffers |
| **Observability Plugin** | `contrib/plugins/prospero-mon.c` | **Functional** | Bounded instruction counter, milestone address hit log, and exception summary |

---

## Native Execution Milestones

It is important to distinguish **publicly reproducible capabilities** from **historical research observations** that depend on locally supplied, authorized system artifacts not distributed in this repository:

| Scope | Capability / Milestone | Reproducible from Public Repo? |
| :--- | :--- | :--- |
| **Publicly Reproducible** | Clean-room QEMU `v11.0.0` patch application, `prospero` machine build, and `prospero-mon` plugin build | Yes |
| **Publicly Reproducible** | Synthetic Multiboot/x86-64 guest execution (`guest/`, `prospero/tests/guest/hvtest.S`), Titania UART, MP4 A53 I/O, xHCI split control TD, and IRQ timer `qtest` suites | Yes (requires built `PROSPERO_QEMU`) |
| **Publicly Reproducible** | `tests/` synthetic CPU semantics, ELF/paging/boot-contract, and GPU/Vulkan unit suites | Yes (`python scripts/run-tests.py`) |
| **Local Authorized Artifacts Only** | Native Prospero OS kernel boot progression through `pmap_bootstrap`, `native-cr3-switch`, `sysinit`, `gc-pci-attach`, and `mp3-sysinit` (`prospero/boot/milestones-0700.txt`) | Requires user-supplied kernel image (`--kernel` / `PROSPERO_KERNEL`) |
| **Not Achieved** | VSH / Shell UI, graphical PS5 OS boot, audio, full RDNA2 GPU command-processor emulation, commercial game execution | No |

---

## Build and Installation

### Prerequisites

**Essential (Prospero-QEMU & Synthetic Tests):**
- **QEMU v11.0.0** source (`98b060da3a4f92b2a994ead5b16a87e783baf77c`, pinned in `tools.lock.json`)
- **Python 3.10+**
- **Linux:** `gcc` or `clang`, `meson`, `ninja`, `patch`, `pkg-config`, GLib & pixman dev packages, `nasm` (for guest assembly probes)
- **Windows (MSYS2 UCRT64):** `mingw-w64-ucrt-x86_64-gcc`, `mingw-w64-ucrt-x86_64-meson`, `mingw-w64-ucrt-x86_64-ninja`, `mingw-w64-ucrt-x86_64-glib2`, `mingw-w64-ucrt-x86_64-pixman`, `mingw-w64-ucrt-x86_64-nasm`, `patch` (set `MSYS2_ROOT` if not `C:/msys64`)

**Optional:**
- **Khronos `Vulkan-Headers` `v1.4.357`:** Required only to compile the host Vulkan probe tests under `gpu/`
- **Python `capstone` (`pip install capstone`):** Required for x86 instruction-decoding unit tests in `tests/`

### 1. Fetch Pinned Build Dependencies

On Windows (PowerShell):

```powershell
.\scripts\bootstrap.ps1
```

On Linux (or if you already have an upstream QEMU clone):

```bash
git clone --depth 1 --branch v11.0.0 https://github.com/qemu/qemu.git third_party/qemu
```

### 2. Build `qemu-system-x86_64` and `prospero-mon`

From Linux or an **MSYS2 UCRT64** shell on Windows:

```bash
bash scripts/build-prospero-qemu.sh
```

Build outputs are written to `build/prospero-qemu/out/` (`qemu-system-x86_64` and `contrib/plugins/prospero-mon.*`).

### 3. Launch with a Locally Supplied Kernel (Optional)

Prospero-QEMU does **not** include any kernel or firmware images. With your own lawfully obtained plaintext kernel:

```bash
python -m prospero.run \
  --qemu build/prospero-qemu/out/qemu-system-x86_64 \
  --kernel /path/to/kernel.elf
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

### Verified Results (Public Clean Checkout, Python 3.12 + `capstone 5.0.7`)

| Suite | Total Run | Passed | Skipped (No QEMU / Other) | Skipped (Needs Local Artifacts) | Failed |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `tests` | 623 | **490** | 22 | 111 | **0** |
| `prospero/tests` | 22 | **0** | 22 *(awaiting `PROSPERO_QEMU`)* | 0 | **0** |

---

## Roadmap

1. **System Services & Userland Bring-up:** Expand clean-room OS/runtime service modeling needed beyond `mp3-sysinit` toward userland process initialization.
2. **Graphics & Display (DCN / RDNA2):** Move from `gpu.c`/`dcn.c` stubs and the host Vulkan bridge (`gpu/`) to functional display scanout and command submission handling.
3. **VSH & System UI:** Achieve enough kernel, IPC, and display integration to reach system shell (`VSH`) bring-up.
4. **Plaintext ELF Compatibility:** Support execution of authorized homebrew and plaintext ELF workloads on top of emulated system services.

---

## Current Limitations & Unsupported Features

- **No VSH, no graphical PS5 boot, and no commercial game support.**
- **No PSP secure-processor firmware emulation:** Cryptographic operations, key derivation, and encrypted SELF/PUP decryption are not implemented and will not be added.
- **Incomplete GPU/Audio/Network:** Display (`dcn.c`), GPU (`gpu.c`), and peripheral models outside early boot are stubs or partial implementations.
- **Artifact-dependent historical tests:** 111 tests in `tests/` validate historical capture/evidence contracts and automatically skip when local `evidence/`, `research/`, or `third_party/qemu` directories are absent.

---

## Repository Structure

```text
Prospero-QEMU/
├── .github/                  # CI workflow, issue forms, PR template, branding
├── configs/                  # Lab profiles (mpbs-lab, pmap-lab, boot, synthetic)
├── docs/                     # Architecture notes & historical research reports
├── gpu/                      # Standalone host Vulkan probe & command-queue tests (MIT)
├── guest/                    # Independently authored x86-64/C synthetic probes (MIT)
├── LICENSES/                 # Full GPL-2.0-or-later license text
├── prospero/
│   ├── boot/                 # Multiboot handoff builder (handoff.py, loader.S)
│   ├── qemu/
│   │   ├── patches/          # Prospero QEMU v11.0.0 patch stack
│   │   ├── series            # Ordered patch application list
│   │   └── tree/             # Prospero machine, SoC devices, & prospero-mon plugin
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

- **Root License:** [MIT License](LICENSE) for tooling, harnesses, `gpu/`, `guest/`, `ps5lab/`, `scripts/`, `tests/`, and `docs/`.
- **QEMU Components:** `GPL-2.0-or-later` ([LICENSES/GPL-2.0-or-later.txt](LICENSES/GPL-2.0-or-later.txt)) for `prospero/qemu/tree/**` and `qemu-overlay/**`. Patches under `prospero/qemu/patches/` and `qemu-overlay/patches/` retain the licenses of the upstream QEMU `v11.0.0` files they modify.
- **Third-Party Dependencies:** See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for QEMU, Khronos `Vulkan-Headers`, Capstone, and optional historical research references.

---

## Disclaimer

Prospero-QEMU is an independent, clean-room open-source research and emulation project. It is **not** affiliated with, endorsed by, or sponsored by Sony Interactive Entertainment Inc. "PlayStation" and "PS5" are registered trademarks of Sony Interactive Entertainment Inc.
