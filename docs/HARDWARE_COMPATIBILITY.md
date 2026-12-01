# Hardware compatibility ledger

Phase 11 adds direct execution evidence from the owner-authorized original
Sony capture: source-matched entry steps and a reproducible GS-related #GP at
`ffffffff9ea9263d`, before any banner or device initialization. Full relocation
is byte-identical; custom and clean upstream agree. The bootstrap GS contract
remains incomplete. The historical reference loader is rejected because it
applies a CFI-disabling patch. No kernel bytes or security checks were patched
to advance boot. See [PHASE11_REPORT.md](PHASE11_REPORT.md).

Phase 10 fixes a launcher integration omission: the known TSC/MSR properties
were not enabled by the fixed-contract CLI. Same-byte original workloads now
verify the corrected selection, full relocation and handoff; unsupported MSR
0x1dd remains an explicit #GP. A 1 GiB DMAP excludes the UART and faults as
expected; this is a configuration dependency. No QEMU backend or Sony device
semantics were added, and the reference/proprietary inputs were not executed.
See [PHASE10_REPORT.md](PHASE10_REPORT.md).

Phase 9 verifies standard CPL3/CPL0 transitions on both CPUs, distinct
GDT/TSS/RSP0/IST, user page protection and four timer-preempted contexts.
SYSCALL requires explicit SWAPGS and kernel-stack selection; INT selects
RSP0 in hardware. Eleven exceptions per CPU are checked against physical
captures, QMP and per-CPU exception traces. The new overlay fixes an upstream
IRETQ noncanonical-target fault that occurred after CPL had already changed.
See [PRIVILEGE.md](PRIVILEGE.md) and [PHASE9_REPORT.md](PHASE9_REPORT.md).
This verifies standard CPU contracts, not Sony initialization or services.

Phase 8 adds measured standard two-CPU startup, per-CPU MSR isolation and
directed IPI/EOI evidence in [SMP.md](SMP.md). These were upstream QEMU
capabilities, now independently verified. Our own change fixes loss of the
opt-in architectural TSC offset at INIT; it does not implement Sony topology,
AP-start hypercalls, kernel boot state or system services. The Phase 7 matrix
below is updated with these precisely scoped results.

The current Phase 7 matrix is [PHASE7_COMPATIBILITY.md](PHASE7_COMPATIBILITY.md).
Its six classifications separate our measured standard hardware behavior,
reference-only observations, partial implementations, missing implementations,
unknown protocols and authorization-blocked execution. Strict CPU mode now
validates canonical FS/GS/KernelGS MSR writes; this is an AMD architectural
correction, with no newly demonstrated Sony-specific compatibility.

Phase 6's historical categorized ledger is
[PHASE6_DEPENDENCIES.md](PHASE6_DEPENDENCIES.md). Genuine Alpine boot on the
custom QEMU verifies standard PC ACPI, two-CPU scheduling, timer interrupts,
VirtIO block I/O, a live tmpfs root and a mounted FAT32 data filesystem.
These results do not verify Sony services, PS5 storage or a proprietary OS.
The earlier inventory below retains the scope of its original experiments.

Status concerns this laboratory, not a retail-console equivalence claim.

| Interface | Implementation/evidence | Remaining gap |
| --- | --- | --- |
| x86-64 CPU | QEMU TCG EPYC; Multiboot32, CPUID capture, PAE, long mode | Exact PS5 Zen 2 CPUID/MSRs, security and SoC quirks |
| Physical/virtual memory | Synthetic 4 GiB identity map, 256 MiB RAM, boundary inspection | Actual PS5 regions, page sizes, DMAP lifecycle and coherent GPU mappings |
| ACPI | Standard PC SeaBIOS tables retained | PS5 table contents and loader exposure unknown |
| LAPIC | Register read + real guest timer interrupt/EOI, trace checked | Sony scheduler/timer calibration and SMP correctness |
| IOAPIC | Synthetic source → GSI 10 → vector 0x41 ISR; masking, pending level, source ACK, EOI and second delivery verified | Actual Sony interrupt topology still unknown |
| HPET | Standard PC counter enabled and observed advancing | PS5 timer selection and frequency contract |
| Debug/serial | ISA debugcon 0x402 + independent COM1, matched guest output | Original Titania tty/lock/console path |
| Titania TX | New QOM model at 0xc1010100, busy/data protocol | RX, IRQ, FIFO, timing accuracy, full status; kernel A/B pending |
| SoC PCI bridges | Not implemented; two IDs described by upstream source only | Full config space, BARs, side effects, dependencies; IDs alone are insufficient |
| Secure processor/mailboxes | Not implemented | Public protocol evidence, service behavior, authenticated inputs |
| Storage | No Sony disks/filesystems mounted | Controller, I/O path, filesystem root and system-service prerequisites |
| GPU | Native memory backend: real allocations, multi-chunk upload/readback, fences, budgets and stale-handle checks | AMD queues, packets, virtual memory, shader/resource translation |
| Unified memory | Distinct heaps, generation-aware guest ranges and explicit staging implemented | CPU/GPU dirty tracking, guest page aliasing and full coherency integration |
| WHPX/KVM | Installed QEMU advertises WHPX; no compatibility run | Deferred until TCG baseline/CPU behavior is established |
| Xbox One S input | XInput backend and canonical events implemented; offline mapping/ABI tested | Bluetooth connection seen, but no HID gamepad or XInput state detected in first physical capture; no PS5 HID bridge |
| Original kernel/apps | Local Update PUP 13.60 identified and parsed read-only; no usable kernel recovered or executed | Protected PUP metadata is not the live raw image expected by the loader |

No unknown device returns fabricated success. The Titania model returns all
ones for unsupported register reads, rejects unsupported writes/access sizes,
logs errors, and refuses unsupported migration. The rest of the machine is an
ordinary PC configuration; unimplemented PS5 devices are absent.

Public sources do not establish a complete PS5 hardware specification. Source
claims and inferred behavior are identified in the boot/architecture documents.
The source revision, launch arguments, actual register observations and test
artifacts should accompany every future compatibility change.

Iteration 002 adds `ps5lab-irq-timer`, an explicitly synthetic test peripheral at
`0xfedc0000`. Its register map and timing are laboratory contracts, not PS5
hardware claims. Titania TX remains unchanged; no undocumented UART IRQ was
invented. Firmware analysis and host input/GPU limits are detailed in
`FIRMWARE_ANALYSIS.md`, `INPUT.md` and `GPU_MEMORY.md`.

## Phase 3 additions

See [REFERENCE_COMPARISON.md](REFERENCE_COMPARISON.md) for the seven-category
source comparison. New verified behavior is TCG TSC MSR/RDTSC coherence, optional
unknown-MSR #GP, and real high-DMAP accesses to Titania with controlled mapping
faults. EPYC and EPYC-Rome profiles passed the own payload. No PS5 CPUID, timing,
security, complete SoC device map or original kernel operation is established.
The earlier compatibility inventory remains scoped to its synthetic tests.
