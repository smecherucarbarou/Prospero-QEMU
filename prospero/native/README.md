# Native guest programs

Independently written replacements for guest-side system software, used to
exercise emulated devices through the guest kernel's own interfaces. None of
them contains Sony code or binary data.

| Directory | Contents |
| --- | --- |
| `openminisyscore/` | PID 1 replacement: console, storage, mounts, process supervision |
| `openavcontrol/` | AV control service: IPC session protocol subset, virtual 1080p SDR sink (EDID), native DCE mode-set transaction and display probes |
| `opengnmdriversys/` | Bounded SDMA copy/fence encoder and selected Gnm PM4 command builders |

Building needs `clang`, `ld.lld`, `llvm-objcopy` and `llvm-ar`:

```bash
python prospero/native/openminisyscore/build.py build/openminisyscore.elf
python -m prospero.native.openavcontrol.build build/openavcontrol.elf --dynlib-dir build/openavcontrol-dynlib
python prospero/native/opengnmdriversys/build.py --out build/opengnmdriversys
```

Only `opengnmdriversys` is also executed inside a guest by the public tests
(an authored Multiboot guest, not a Sony kernel). The other two cannot be run
against a native kernel with this repository alone; see
[docs/STATUS.md](../../docs/STATUS.md).
