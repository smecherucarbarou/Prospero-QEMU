# Iteration 001 — verified foundation

Completed locally on **12 November 2026**, in `<repo>`. Source and evidence are
version-controlled locally. No remote repository was created or pushed.

## What works

1. A source-built Windows QEMU **11.0.0** at revision
   `98b060da3a4f92b2a994ead5b16a87e783baf77c`, with the experimental Titania TX
   QOM device compiled and instantiated. The `-dirty` suffix denotes our local
   overlay. Build uses GCC 15.2, MSYS2 UCRT64 and two compiler jobs.
2. Our own Multiboot guest enters x86-64 long mode, verifies RAM and standard
   LAPIC/IOAPIC MMIO, observes an advancing HPET, receives a LAPIC timer interrupt
   at vector `0x40`, executes its ISR and writes EOI. It runs on both installed
   stock QEMU 11.0.50 and our pinned QEMU 11.0.0 build.
3. The device-backed guest writes `LAB:titania-mmio-ok` through the actual MMIO
   TX model. Exact backend bytes, independent serial/debugcon output, milestone
   assertions, interrupt trace and exit status agree. The positive trace has
   zero exception transitions, zero device diagnostics and no triple fault.
4. Removing the model makes the same device-dependent guest explicitly fail
   after the shared hardware checks, with exit status 35. The harness recognizes
   this as the expected negative control, not a successful guest boot.
5. Native Vulkan on **NVIDIA GeForce RTX 5060 Ti** successfully fills 4 KiB in
   device-local memory, copies to coherent host-visible staging, waits on a fence
   and verifies every word. Separate heaps/types are reported. No PS5 commands
   or shaders are submitted.

## Code and project changes

- Added the actual QEMU C model and a narrow, idempotent overlay installer.
- Added the independently authored assembly guest, pinned PC profile, bounded
  QMP/qtest process harness, diagnostics, source/input/output hashes and comparison
  tooling. TCP control/debug endpoints are restricted to loopback.
- Added 17 automated tests, native Vulkan probe, GPU memory-interface declarations,
  source bootstrap/tool inventory and build/launch/debug scripts.
- Audited the reference without executing it; recorded every tracked file's
  SHA-256, all 676 trampoline records and the 7,621 on-disk diff fragments.
- Prepared a **source-only** 675-record trampoline variant by removing exactly
  `putc->debugcon`, preserving every other patch. It has not booted a Sony kernel.
- Added README, architecture, boot analysis, compatibility ledger and roadmap.

## Executed checks

| Check | Result |
| --- | --- |
| Pinned source bootstrap/commit checks | Passed for reference, QEMU and Vulkan-Headers |
| Source QEMU configure/compile/link | Passed; 1,610-step Ninja build graph, target linked |
| Incremental build invocation | Passed; no device recompilation or executable relink needed |
| `scripts/test.ps1` | **17/17 passed**, no skipped tests, 2.146 seconds for unittest portion |
| Device cases | TX deadline, low byte, NUL/0xff, busy, overrun, reset, unknown offsets, invalid widths/alignment, adjacent space, migration rejection |
| Device failure cases | Missing backend, invalid timing bounds, overlapping mappings, disconnected backend retaining busy |
| Stock synthetic boot | Passed; 64-bit entry, RAM, HPET and LAPIC interrupt verified |
| Custom baseline boot | Passed |
| Custom Titania-backed boot | Passed; exact UART bytes verified |
| Device-removal negative control | Expected guest failure verified |
| Stock/custom baseline comparison | No milestone regression; same recorded CPUID |
| Native Vulkan build (`-Wall -Wextra -Werror`) and GPU transfer | Passed |
| Static reference audit and UART source-variant generation | Passed; reference checkout remains pristine |
| Python syntax compilation | Passed |

The 17 tests comprise five audit/diagnostic unit tests and twelve device/QEMU
integration test methods. Timing-bound rejection tests exercise both zero and
over-limit settings. The qtest accelerator directly exercises model callbacks;
the separate TCG guest is what proves instruction execution and IRQ delivery.
Whole-launch wall times in JSON are measurements of this small probe on this
host, not evidence of PS5 emulation speed or long-term stability.

## Failures found and corrected

- Initial synthetic boot stopped at an IOAPIC version assertion. Actual MMIO
  readback was `0x20`; QEMU supports both `0x11` and `0x20`. The assertion now
  accepts these documented implementations. The original failed run is retained
  under `runs/20261112T190806.580656Z-baseline`.
- The installed SeaBIOS emits its own debugcon text. Guest serial/debugcon
  comparison now starts at our explicit Multiboot marker and still requires
  matching guest bytes and all hardware assertions.
- Native build wrapper initially lacked MSYS tool paths before calling `dirname`
  and requested the Unix executable target name. PATH setup and Windows `.exe`
  target selection were corrected; source compilation then completed.
- The missing-device control needs to distinguish unmapped reads returning zero
  from an idle UART. The guest now checks the model's pending-TX busy transition
  before its artificial 1,000 ns completion deadline. It detects device absence
  instead of merely printing a completion marker.

No test failure was hidden with an unconditional success return. TCG emits
unsupported-EPYC-feature warnings; full stderr is retained. Those warnings are
not proof of exact PS5 CPUID compatibility. The initial `vulkaninfo --summary`
inventory reported stale/duplicate third-party overlay-layer configuration;
the native probe's own retained stderr is empty and its transfer/readback
succeeds. No layer or driver configuration was changed.

## Blockers and next task

**Original kernel execution is blocked by missing local authorized inputs.**
`kernel_raw.bin` is not in the reference checkout. No original Sony kernel,
system service or application was run. The reported historical SceSwapper lock
failure has not been reproduced here, and full boot is not claimed.

The UART protocol evidence is a public reverse-engineering report, not a
verified hardware specification. RX, interrupts, full register semantics and
real timing are absent. The UART model replaces a concrete missing hardware
behavior for our synthetic tests; retirement of the original kernel patch
still requires a reviewed ELF32 source build, correct live DMAP mapping and
an authorized-kernel A/B experiment.

The next kernel task is that A/B experiment, with hashes and the earliest actual
fault captured. Without those inputs, the next independent engineering task is
a synthetic IOAPIC-routed device interrupt and ACPI table verification. Original
scheduler/thread creation, services, secure processor, storage and AMD/Vulkan
command/shader translation remain unimplemented.

## Evidence locations

- `evidence/iteration-001.json` (`evidence/iteration-001.json`, excluded local research artifact): selected run
  paths, QEMU/model hashes and reference-pristine check.
- `evidence/tests.log` (`evidence/tests.log`, excluded local research artifact): all test outcomes and TCG boots.
- `evidence/iteration-001/` (`evidence/iteration-001/`, excluded local research artifact): archived launch JSON,
  serial/debug/UART output, CPU/IRQ trace, QMP and representative qtest transcripts.
- `evidence/reference-audit.json` (`evidence/reference-audit.json`, excluded local research artifact): full file
  provenance and static patch/log inventory.
- `evidence/host-tools.json` (`evidence/host-tools.json`, excluded local research artifact): actual tool paths,
  versions and binary hashes.
- `evidence/qemu-build.log` (`evidence/qemu-build.log`, excluded local research artifact): source build output.
- `evidence/comparison.json` (`evidence/comparison.json`, excluded local research artifact): baseline comparison.

Raw per-run directories, source checkouts, build outputs and local inputs are
ignored by Git. Selected evidence is committed so the result is reviewable
without relying on chat history. Scripts do not fetch original console software.
