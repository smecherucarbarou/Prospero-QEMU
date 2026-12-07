# OpenMiniSysCore

An independently written PID 1 replacement for the 07.00 `mini-syscore.elf`,
built as an `ET_SCE_DYNEXEC` guest program. It contains no Sony code.

It initializes the console, discovers block devices, mounts `/system` and a
volatile data filesystem, initializes the registry manager, creates the boot
event flag, then launches and supervises the next system process. It signals
no boot-status bit whose meaning has not been established, and it requests no
privileged identity: operations the guest kernel refuses stay refused.

## Status

The sources build and their host-side behavior tests pass without any
proprietary input. **Running it inside a native guest is not reproducible from
this repository.** The unmodified guest kernel authenticates every executable
through a secure-processor service that Prospero-QEMU does not implement, and
the tooling that stages programs into a kernel image is not distributed.

## Building

Requires `clang`, `ld.lld` and `llvm-objcopy`. From the repository root:

```bash
python prospero/native/openminisyscore/build.py build/openminisyscore.elf
```
