# Linux KVM Acceleration — Work In Progress (WIP)

> **Status: Work In Progress (Design & Host Prep Only).**  
> Hardware-accelerated execution currently works on **Windows via Hyper-V / WHPX** (`prospero/qemu/patches/0028`–`0047`). **Linux KVM guest execution is not yet implemented**: `prospero/qemu/tree/hw/i386/prospero/machine.c` currently accepts only `tcg`, `whpx`, and `qtest`.

## Why Linux KVM Is Next

On Windows 11 with WHPX, the shared RDNA-to-SPIR-V + Vulkan backend has reached **~19–20 FPS** in demanding 3D workloads (and 30 FPS on the 4K home screen) in the private development environment. Profiling shows two Windows/WHPX-specific structural overheads that do not exist (or are dramatically cheaper) on Linux KVM:

1. **Dirty-page tracking overhead (`WHvQueryGpaRangeDirtyBitmap`):** querying and clearing EPT dirty bits across Hyper-V partition calls accounts for ~8 ms/frame on the single GPU command-processor thread and forces conservative batching. On Linux KVM, `KVM_GET_DIRTY_LOG` / dirty rings operate in-kernel with significantly lower per-query latency and no Windows hypervisor partition call overhead.
2. **Host-side EPT shootdowns & Win32 memory management:** GPU-owned lazy writeback pages (`0047-ram-kept-elsewhere.patch`) and split RAM mappings (`0046-win32-ram-in-parts.patch`) rely on Win32 VirtualProtect/EPT remap behavior that can be implemented more directly on Linux `mmap`/`mprotect` + `userfaultfd` or KVM memslots.

## Architecture Shared Between TCG, WHPX, and Future KVM

Several pieces built for WHPX were intentionally kept accelerator-agnostic so KVM can reuse them directly:

- **Shared MSR model (`0027-x86-shared-ps5lab-msr-model.patch`, `0045-x86-bapm-cac-weight-msrs.patch`):** `target/i386/ps5lab-msr.c` exposes `x86_accel_rdmsr()` / `x86_accel_wrmsr()` for both TCG and hardware accelerators.
- **Dirty-page tracking core (`gpu_dirty_core.h`, `gpu_dirty.c`, `gpu_owed.c`):** separates range bookkeeping and lazy-writeback state from the hypervisor backend.
- **Host Vulkan backend (`gpu_vulkan.c`):** already loads `libvulkan.so.1` dynamically on Linux.
- **Offline Linux host verification (`scripts/linux-host.py`, `tests/test_linux_host.py`):** validates sources, Linux build dependencies, and ELF build artifacts.

## Remaining KVM Implementation Checklist (WIP)

| Area | Planned KVM Mechanism | Status |
| :--- | :--- | :---: |
| **Machine accelerator gate** | Allow `kvm_enabled()` in `machine.c` and sync AP startup state (`hv.c`, `machine.c`) | Not started |
| **CPUID (Zen 2 identity)** | `KVM_SET_CPUID2` with named AMD EPYC model preserving AMD vendor across cross-vendor hosts | Design ready |
| **MSR routing** | `KVM_CAP_X86_USER_SPACE_MSR` + `KVM_X86_SET_MSR_FILTER` routed to `x86_accel_rdmsr` / `x86_accel_wrmsr` | Design ready |
| **Fixed 1.6 GHz TSC** | `KVM_SET_TSC_KHZ` (`1600000` kHz) using hardware TSC scaling (Intel VMX / AMD SVM) without RDTSC exits | Design ready |
| **MMIO instruction emulation** | Handled natively by KVM's in-kernel x86 emulator (BMI1/BMI2, MOVBE, SSE/VEX moves) | Native in KVM |
| **Dirty-page & GPU-owed pages** | KVM dirty log / dirty ring backend for `gpu_dirty.c` + Linux host-side fault/writeback hook for `gpu_owed.c` | Not started |
| **Hypercall (`VMMCALL`)** | **Open challenge on Intel KVM hosts:** KVM rewrites `VMMCALL` to `VMCALL` by default (`KVM_X86_QUIRK_FIX_HYPERCALL_INSN`) and returns `-ENOSYS` in-kernel. Candidate paths: (a) disable quirk + Xen/hypercall exit intercept, (b) small out-of-tree KVM patch forwarding `#UD` on `VMMCALL` to `KVM_EXIT_HYPERCALL`, or (c) run on an **AMD Zen 2/3+ host** where `VMMCALL` exits natively and Zen 2 instructions (SSE4a, SHA-NI, `CLZERO`, `RDPRU`) execute without emulation. | Open |
| **Linux media & input** | Replace Windows-only D3D11 HEVC decode (`gpu_vcn_d3d11.c`) with VA-API / Vulkan Video; add Linux evdev/SDL gamepad backend alongside `prospero_xinput.c` | Not started |

See [docs/analysis/linux-host.md](analysis/linux-host.md) for current offline Linux host check commands.
