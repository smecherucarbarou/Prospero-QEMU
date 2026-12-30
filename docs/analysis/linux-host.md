# Prospero on a Minimal Linux Host (Work In Progress)

The first Linux target is **native x86-64 Linux + this patched QEMU + TCG**, with **Linux KVM acceleration currently Work In Progress (WIP)** (see [docs/KVM_WIP.md](../KVM_WIP.md)). Neither the Linux build nor Linux guest execution has been validated end-to-end yet.

| Approach | Current Status / Constraint |
|---|---|
| **Linux TCG** | [The machine](../../prospero/qemu/tree/hw/i386/prospero/machine.c) accepts TCG. Linux builds and SDL/Vulkan runtime behavior have not yet been validated end-to-end. |
| **Linux KVM (WIP)** | **Work in progress — not yet enabled.** `machine.c` currently exits unless TCG, WHPX, or qtest is active. Even with `/dev/kvm`, the guest CPUID/MSR routing, dirty-page tracking hooks, and `VMMCALL` hypercall interface need a KVM implementation and independent validation. See [KVM_WIP.md](../KVM_WIP.md). |
| **Standalone HLE** | Device models and HLE services are linked into QEMU's full-system machine (16 GiB guest RAM, boot code, kernel, and system services). There is no standalone userland loader target here. |

[QEMU system emulation](https://www.qemu.org/docs/master/system/introduction.html) describes accelerators. The [Linux KVM API](https://docs.kernel.org/virt/kvm/api.html) describes VM creation and vCPU execution.

## Offline Build Checks (No Guest Needed)

Use an independent Linux checkout with a fresh build directory. The [build script](../../scripts/build-prospero-qemu.sh) regenerates its source export and reuses configured Ninja trees. Keep the Windows tree separate. Supply the local `third_party/` inputs including Git metadata under the checkout or via `PROSPERO_DATA_ROOT`. The base revision, subprojects, and wheels are pinned in [tools.lock.json](../../tools.lock.json).

Prerequisites on x86-64 Linux: Python 3.12+ (`venv` + `pip`/`ensurepip`), GCC or Clang, GNU build utilities, Git, `patch`, Ninja, `pkg-config`, GLib/GModule, and zlib development files. The `--interactive` profile adds SDL2, pixman, and Python-enabled GDB.

```bash
# On either platform, without a build or firmware
python3 -B tests/test_linux_host.py -v
python3 -B scripts/linux-host.py sources

# On a Linux host, with a fresh output directory
export PROSPERO_DATA_ROOT="${PROSPERO_DATA_ROOT:-$PWD}"
build="$PROSPERO_DATA_ROOT/build/prospero-qemu"
python3 -B scripts/linux-host.py host --interactive &&
  test ! -e "$build" &&
  PYTHON="$(command -v python3)" QEMU_IMG=1 bash scripts/build-prospero-qemu.sh "$build" &&
  python3 -B scripts/linux-host.py artifacts --build-dir "$build" --interactive
```

The checks output JSON and exit `0` on success, `1` on failure:
- `sources`: checks the patch series, selected files, pinned Git revisions, and wheel hashes.
- `host`: repeats `sources` and probes local build tools and `pkg-config` dependencies.
- `artifacts`: checks generated headers (`CONFIG_PROSPERO`, `CONFIG_TCG`, optional `CONFIG_SDL`) and x86-64 ELF headers for `out/qemu-system-x86_64`, `out/contrib/plugins/libprospero-mon.so`, and `qemu-img` without executing them.

## Platform Notes on Linux

- [Vulkan](../../prospero/qemu/tree/hw/i386/prospero/gpu_vulkan.c) loads `libvulkan.so.1` dynamically on Linux.
- [XInput](../../prospero/qemu/tree/hw/i386/prospero/prospero_xinput.c) is Windows-only (returns no controller on Linux; keyboard/scripted DualSense input remains available).
- The [D3D11 HEVC backend](../../prospero/qemu/tree/hw/i386/prospero/gpu_vcn_d3d11.c) is Windows-only and reports unsupported on Linux (a VA-API / Vulkan Video backend is not yet implemented).
