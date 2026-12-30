# Building

All commands run from the repository root. No firmware or kernel is needed to
build or to run the synthetic tests.

## Prerequisites

| Requirement | Needed for |
| --- | --- |
| `git` on the build shell's `PATH` | Build script |
| QEMU v11.0.0 source with commit `98b060d` | Emulator |
| Python 3.10 or newer | Everything |
| GCC, Ninja, `patch`, pkg-config, GLib and pixman development files | Emulator |
| `clang`, `ld.lld`, `llvm-objcopy`, `llvm-ar` | Guest programs and guest-based tests |
| `pip install capstone` | Some tests under `tests/` |

QEMU's `configure` may also ask for Python packages such as `tomli` on older
Python versions.

### Windows (MSYS2 UCRT64)

Install the toolchain from an MSYS2 UCRT64 shell:

```bash
pacman -S --needed git patch mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-ninja \
  mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-glib2 mingw-w64-ucrt-x86_64-pixman \
  mingw-w64-ucrt-x86_64-python mingw-w64-ucrt-x86_64-nasm mingw-w64-ucrt-x86_64-SDL2
```

The Vulkan backend is compiled against its own declarations; set
`PROSPERO_VULKAN_SDK` to use an SDK instead. SDL is enabled when it is installed.

## Fetch QEMU

```bash
git clone --depth 1 --branch v11.0.0 https://github.com/qemu/qemu.git third_party/qemu
```

An existing clone elsewhere can be used by setting `QEMU_UPSTREAM`.

## Build the emulator

```bash
bash scripts/build-prospero-qemu.sh
```

Set `JOBS` to change parallelism (default 2). The outputs are
`build/prospero-qemu/out/qemu-system-x86_64` and
`build/prospero-qemu/out/contrib/plugins/prospero-mon.*`.

## Run the tests

```bash
python scripts/run-tests.py
```

With the emulator built, add the device tests:

```bash
PROSPERO_QEMU="$PWD/build/prospero-qemu/out/qemu-system-x86_64" python scripts/run-tests.py --suite prospero
```

The C unit tests run separately (11 suites covering RDNA/SPIR-V, software shader
evaluation, ACV, tessellation, command processor, Vulkan cache/loss/pipeline
keys, DualSense, surfaces, and dirty-page tracking):

```bash
python scripts/run-unit-tests.py --build build/prospero-qemu/out
```

On Windows, keep the UCRT64 `bin` directory on `PATH` so the executable finds
its DLLs.

## Linux Host Checks & KVM (Work In Progress)

Offline Linux host/source/artifact checks are available via `scripts/linux-host.py`
(and unit-tested in `tests/test_linux_host.py`). Linux KVM acceleration is
currently **work in progress** and not yet enabled in `machine.c`; see
[docs/KVM_WIP.md](KVM_WIP.md) and [docs/analysis/linux-host.md](analysis/linux-host.md).

## Guest programs

```bash
python prospero/native/openminisyscore/build.py build/openminisyscore.elf
python -m prospero.native.openavcontrol.build build/openavcontrol.elf --dynlib-dir build/openavcontrol-dynlib
python prospero/native/opengnmdriversys/build.py --out build/opengnmdriversys
```

## Boot your own kernel (optional)

```bash
python -m prospero.run --qemu build/prospero-qemu/out/qemu-system-x86_64 --kernel /path/to/kernel.elf
```

You must supply a lawfully obtained plaintext kernel. None is distributed, and
the diagnostic milestone list is specific to the 07.00 kernel layout.
