# Experimental boot harness

Phase 10 exercises the fixed-contract launcher with entirely original inputs.
It now uses the existing strict/coherent CPU properties, private hash-checked
snapshots and an explicit input provenance/permitted-use record. Hardware
breakpoints and single-step verify loader and payload entry without injected
instructions. The reference profile is an audit-only source description;
no proprietary image is executed. See [BOOT_INTEGRATION.md](BOOT_INTEGRATION.md).

Phase 8 adds `guest/smp/` and `ps5lab/smp.py`; see [SMP.md](SMP.md). It reuses
the unmodified laboratory loader, then sends INIT/SIPI and fixed IPIs from
guest code. QMP/qtest only pause/read snapshots and acknowledge capture, plus
one documented whole-machine reset. They do not manufacture AP startup or
write CPU registers. The existing single-CPU boot ABI and tests are preserved.

Phase 7's separate source-built MSR guest tests canonical FS/GS/KernelGS
boundaries and recovers only from its own deliberate WRMSR #GPs. Its physical
mailbox, CPU trace and exact index/value/RIP diagnostics must agree.
The existing synthetic loader/ABI is unchanged. Reproduction and the read-only
boot comparator are in [PHASE7_VALIDATION.md](PHASE7_VALIDATION.md).

Phase 6 adds a separate real-distro path in [REAL_OS_BOOT.md](REAL_OS_BOOT.md).
Its unmodified ISO uses SeaBIOS → ISOLINUX → Linux setup/initramfs → init/OpenRC.
Linux constructs its own page tables, allocator and scheduler. The legacy
synthetic handoff described below is preserved and is not passed to Linux.

Current Phase 4 continuation uses only our own synthetic payload. It adds a
4 KiB alias, TLB-remap and NX controls, and richer architectural fault frames.
See [PHASE4_REPORT.md](PHASE4_REPORT.md). The Phase 3 details below retain their
original milestone scope; the new test driver does not launch external images.

Branch `experimental/phase3-boot` continues `613b0e8`. Existing lab commands and
XInput are retained. The stable binary is preserved locally at
`build/stable-613b0e8/qemu-system-x86_64.exe`; the rebuilt binary is experimental.
CPU additions are disabled unless the new profiles explicitly enable them.

```powershell
.\scripts\build-qemu.ps1 -Jobs 2
python scripts/boot.py build --profile configs/boot/lab-dmap.json --output build/boot/default
python scripts/boot.py run --profile configs/boot/lab-dmap.json --images build/boot/default/images.json
python scripts/boot.py suite
.\scripts\test-phase3.ps1
```

Build requires NASM and the pinned QEMU toolchain described in README. The
synthetic builder compiles only our `guest/boot/*.asm` sources. No downloaded
loader, console BIOS or kernel from the reference repository is executed.
QEMU uses the installed PC firmware, whose hash is recorded by QemuSession.

## Modules and input verification

`ps5lab/boot.py` separates profile validation, image inspection, manifest checks,
source building, process control and diagnostic normalization. `scripts/boot.py`
is the command-line entry point; `scripts/launch-kernel.py` is the retained older
fixed-contract launcher, not the new configuration system.

`inspect` reports full-file SHA-256/length, ELF class/machine/entry and bounded
PT_LOAD segments, and Multiboot header/checksum. SLB2/PUP/SELF and recognized
compressed archives are identified and rejected as boot payloads. Raw images
remain `raw-unknown`: a hash, filename or declared provenance does not certify
that bytes form a usable or authorized Sony kernel.

Every launch needs a JSON manifest. Paths are relative to the manifest or
absolute, and both images need exact lowercase SHA-256, byte count and declared
provenance:

```json
{
  "contract": "reference-1360-trampoline",
  "loader": {"path": "reviewed-loader.elf", "bytes": 12345,
    "sha256": "REPLACE_WITH_64_LOWERCASE_HEX_DIGITS", "provenance": "local reviewed source build"},
  "kernel": {"path": "authorized-raw.bin", "bytes": 65224704,
    "sha256": "REPLACE_WITH_64_LOWERCASE_HEX_DIGITS", "provenance": "describe authorized source"}
}
```

This historical example intentionally cannot launch. Measurements and a
provenance string alone are not execution authorization. Phase 10 marks
`configs/boot/reference-1360.json` audit-only; current proprietary inputs lack
verified permitted use and a complete handoff contract. Use the original-code
experiments in [BOOT_INTEGRATION.md](BOOT_INTEGRATION.md). The reference contract
accepts a reviewed Multiboot ELF32/flat loader and the audited raw size; it does
not implement ELF64 kernel loading, decryption or cold-state reconstruction.
The external loader controls its actual page tables and handoff. JSON fields
declare intended layout; they never rewrite an external binary.

Preflight rejects hash/size mismatch, wrong contract/format, protected/container
images, malformed ELF bounds, kernel entry outside the image, RAM/KVA overruns,
noncanonical mappings, overlapping bootstrap allocations and unsafe CPU option
strings before QEMU starts. Verified inputs are copied into a private run
directory and rehashed before use, preserving originals and preventing a change
between preflight and launch. These snapshots stay ignored by Git.

The retail 13.60 Update PUP remains a protected archive. An independently present
`research/kernel-1360/` archive describes a 103,546,880-byte live reconstruction,
with 688 zero-filled missing data pages. Those are **unverified metadata claims**;
we did not decompress, alter, execute or commit it. Its declared size/layout is
different from this reference contract. Having a partial live capture does not
establish cold initialization state or a compatible image. `research/` is ignored.

## Own test ABI: ps5lab-handoff-v1

The loader checks Multiboot magic/module length, relocates overlap-safely, builds
identity/KVA/DMAP page tables and enters long mode with PAE, LME, PG and CR0.WP.
It passes RDI = physical address of a 64-byte handoff block. All fields are
little-endian. It is a lab ABI, not Sony's stack/metadata ABI.

| Offset | Size | Meaning |
| --- | --- | --- |
| 0 | 8 | ASCII `P5LAB001` |
| 8 | 4 | Version 1 |
| 12 | 4 | Structure length 64 |
| 16 | 8 | Relocated payload physical address |
| 24 | 8 | Payload bytes |
| 32 | 8 | DMAP base |
| 40 | 8 | DMAP span in bytes |
| 48 | 8 | Configured RAM bytes |
| 56 | 8 | Original Multiboot information physical pointer |

Defaults: 768 MiB RAM, payload PA `0x1e3f0000`, VA `0xffffffff9e3f0000`,
entry `0xffffffff9e642a90`; tables/IDT/alias `0x80000..0x8b000`, handoff `0x90000`,
16 KiB stack ending `0x98000`. Identity covers 4 GiB; KVA covers first 1 GiB;
DMAP covers 1–4 GiB with 2 MiB pages. Phase 4 adds a 4 KiB test alias at 4 GiB,
backed by the final two pages of our authored payload. These pages are cache-disabled for the
lab, not a reconstruction of PS5 PAT/MTRR/cache attributes. Mapping MMIO does
not allocate RAM for it. The synthetic payload checks the handoff through GSBASE,
tests TSC coherence, then accesses Titania directly and exits explicitly.

CPU model/count, memory, aliases, time/log bounds and fault injection are in the
profile. EPYC and EPYC-Rome both ran. Eight-vCPU external observation is allowed;
repeatable icount mode requires one vCPU. This is deterministic instruction-count
time, not PS5 timing or cycle-accurate hardware simulation.

## Diagnostics and meaning of outcomes

Every run records launch argv, hashes, profile, image metadata, QMP greeting,
CPU enumeration, address space, debugcon, independent COM1, Titania output,
QEMU exceptions/device errors/unhandled MSRs and targeted Titania MMIO events.
The trace mechanism follows [QEMU tracing](https://www.qemu.org/docs/master/devel/tracing.html).
MMIO coverage currently means the modeled Titania accesses; global arbitrary
PS5-bus tracing is not implemented. PC unmapped-access diagnostics remain enabled.

Payload #GP/#PF/#UD handlers record vector, error, RIP, CR2 and RCX. Earlier
faults can be extracted from QEMU's architectural frame. Timeout/trace-limit
stops capture QMP registers/status; silence never counts as boot. Fatal emulator
stderr is classified separately. Logs are bounded by time and a polled trace
limit (small overshoot between polls is possible), not a hard storage quota.

Milestones are ordered loader32 → relocated → tables → entry64 → handoff →
GSBASE → TSC → DMAP MMIO → synthetic PASS. A positive result additionally needs
exit 33, independent COM1 agreement, exact Titania bytes, MMIO events and no CPU,
device or unhandled-MSR diagnostics. Expected faults exit 35 and must match
architectural fields; meeting a failure expectation is not successful boot.

Failure fingerprints hash the normalized first architectural fault, reason,
last milestone, unresolved MSRs and exit status. Host addresses, paths and
timestamps are excluded. Repeated 1 GiB mapping faults matched. This property
does not promise repeatability under SMP/external timing. External reference
text markers are labeled printed-only, never promoted to proven subsystem
initialization or Sony boot. External observation returns a non-pass CLI status
by design while preserving evidence.

The first TSC experiment exposed QEMU's `Bad icount read`: clock access lacked
a translator I/O boundary. RDMSR/WRMSR now establish that boundary, retaining
icount mode. The original failure and corrected run are archived. VMState has
an opt-in subsection for flags/offset; migration, SVM nesting, SMP synchronization,
WHPX/KVM and reset-time PS5 behavior have not been validated.
