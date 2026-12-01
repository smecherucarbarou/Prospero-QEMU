# Reference comparison: Phase 3

Phase 7 supersedes the current comparison with
[PHASE7_COMPATIBILITY.md](PHASE7_COMPATIBILITY.md) and
the read-only trace comparison (`evidence/phase7/boot-comparison.json`, excluded local research artifact).
The local reference log's banner/device messages and thread/timer errors remain
printed observations. Separately, deferred Phase 4 debugger artifacts record
nine original-entry instruction steps and a memory side effect, followed by an
unsupported-MSR #GP. They are historical entry evidence only, not a Sony boot
or a new Phase 7 execution. No proprietary image was relaunched.

The Phase 6 comparison is [PHASE6_DEPENDENCIES.md](PHASE6_DEPENDENCIES.md).
The independent reference milestone reported by the user (13.60 banner,
build ID `99dd70d51abadddd`, device-configuration completion and SceSwapper
nonsleeping-lock frontier) is not attributed to this machine. We inspect
pinned Git source objects only; local reference binaries and modifications
are preserved. Alpine's successful scheduler/user-space test does not repair
the reference's reconstructed loader state or establish Sony SYSINIT success.

Source: [R0nov4/ps5-kernel-qemu](https://github.com/R0nov4/ps5-kernel-qemu/tree/429fe62d1f611f09a925354ab17f5ef65e1786bd),
revision `429fe62d1f611f09a925354ab17f5ef65e1786bd`. Reviewed statically;
no upstream script, prebuilt trampoline or downloaded kernel was executed.
`scripts/compare-reference.py` reproduces the source-report joins in
`evidence/phase3/reference-comparison.json`. These are reports supplied by that
project, not an independent disassembly of a locally verified Sony kernel.
The earlier [boot audit](BOOT_ANALYSIS.md) retains source families and historical
log limitations.

## Entry and initialization architecture

The reference launches PC/TCG, EPYC, eight CPUs and 2 GiB RAM. QEMU loads an
ELF32 Multiboot trampoline at physical `0x100000` and presents the kernel as a
module. The trampoline validates its expected length, relocates 65,224,704 bytes
to `[0x1e3f0000,0x22224000)`, checks and replaces bytes using `patches.inc`, seeds
parameters and preload metadata, builds page tables, enables PAE/LME/paging,
initializes GS/KERNELGS, and jumps to `btext` at `0xffffffff9e642a90`.

Parameters occupy `0x9b000..0x9c000`; preload metadata is at `0x22224000` and
physfree begins at `0x22225000`. The entry stack includes modulep/physfree page
numbers. These are reconstructed loader dependencies, not an authenticated Sony
cold-boot specification. The source also seeds per-CPU/live data and hides ACPI
RSDP signatures. Our own loader does neither and uses a separately named ABI.

| Mapping | Reference declaration | Phase 3 implementation and scope |
| --- | --- | --- |
| Kernel VA | `0xffffffff9e3f0000`, PA `0x1e3f0000` | Own payload relocated to the same addresses; entry offset genuinely executed |
| KVA window | PML4 511, PDPT 510, first 1 GiB | Same alias, independently built tables |
| DMAP | `0xffff8e7700000000`, PML4 284, PDPT 476 | Configurable 1–4 GiB; positive 4 GiB and faulting 1 GiB tested |
| Titania | PA `0xc1010100`, VA `0xffff8e77c1010100` | Existing TX model reached through actual high DMAP loads/stores |
| Boot state | Firmware/live-derived parameters and globals | Lab handoff only; full original loader state missing |

Titania lies in physical GiB 3, outside the reference's **initial** 1 GiB DMAP.
Increasing guest RAM does not create that PTE. Our 1 GiB control faults at status
VA `0xffff8e77c101010c`; extending the mapping makes the same access succeed.
This isolates a loader mapping prerequisite. It does not prove that the original
kernel fails to establish a later mapping or that its tty/mutex path works.

## Patch categories and replacement prospects

The reference has 676 trampoline records plus 7,621 separate encoded on-disk
diff fragments writing 66,083 bytes. Fragment count is not the number of
independent hardware requirements. Categories overlap: a mapping patch can
also repair stale live state. The table classifies reviewed families, not every
opaque byte in the cumulative diff.

| Requested category | Bypassed assumption / source example | Already implemented here | Missing work and replacement prospect |
| --- | --- | --- | --- |
| Hardware behavior emulatable in QEMU | `putc->debugcon`, UART polling, HPET substitutions | Titania TX subset, HPET progression, explicit MMIO traces, direct DMAP UART test | RX, FIFO, IRQ and complete console initialization require evidence; TX alone cannot retire all console patches |
| CPU / MSR compatibility | Blanket RDMSR→zero and WRMSR→NOP; FS/GS and debug/branch MSRs | Standard QEMU FS/GS, new opt-in coherent TSC MSR, fail-visible unknown-MSR mode | Accurate per-model whitelist, debug/branch facilities, PS5 CPUID and privileged behavior; some FS/GS patches are loader-state issues |
| Memory mapping | Forced pmap slots, ptwin arithmetic, smaller app/reserved-memory profiles | Configurable KVA/DMAP, relocation, page-fault capture, readonly fault control | Original memory descriptors, DRAM/reservation topology, aliases and live-state reconstruction; do not emulate stale pointers as hardware |
| Interrupt handling | `wp21_patch_g28_apicvector.py` NOPs allocation-failure branch, leaving interrupt unwired | LAPIC timer, IOAPIC mask/pending/delivery/source-clear/EOI/redelivery lifecycle | Original vector allocator inputs, routes, MSI and PS5 device IRQ semantics; existing PC delivery does not repair guest bookkeeping |
| Bootloader dependencies | Parameter/preload seeds, GS/per-CPU setup, ACPI hiding, live lists wiped | Independent Multiboot loader and documented lab ABI; hash-bound external-loader input | Original cold-entry contract, valid per-CPU/ACPI/preload state, pristine initialization data; address through loader validation rather than more stubs |
| Missing PS5-specific devices | SoC PCI bridge IDs `1022:13df` / `1022:13e4`, PSP mailbox ready/done forced, ICC/CCP paths | Narrow Titania subset only; standard PC PCI/ACPI supplied by QEMU | Reviewed register/command/reset/IRQ evidence for SoC bridges, PSP, ICC, CCP, storage and GPU; IDs and return-zero are insufficient |
| Unresolved proprietary interfaces | VMMCALL shims for memory/IOMMU/TMR, LAPIC/AP-start and services | Unknown calls remain unresolved; no invented successful hypercalls | Authorized traces/specification, arguments/results/lifetime/errors and ownership model; potentially hypervisor rather than device behavior |

Allocator ENOMEM substitutions, CFI disablement, scheduler/thread fallbacks and
deliberate parking remove original functionality. They cannot be classified as
successful emulation. Historical SYSINIT/device/timecounter messages coexist
with calibration and thread creation failures; they are not end-to-end boot.

## CPU improvement selected from evidence

Pinned QEMU's TCG system MSR switch lacks MSR `0x10`: reads fall through to zero
and writes are ignored, although RDTSC advances. The reference reports two TSC
read sites (`0xffffffff9f00f36f`, `0xffffffff9f01443a`). Their instruction starts
are covered by **neither** runtime patch ranges nor encoded disk-diff ranges.
Consequently this change retires **zero verified existing patches**; it fixes
a concrete CPU behavior needed by original instructions and avoids inventing
PS5 device semantics.

The source-report/patch join also finds 50 sites each for `0xc0000110..117`,
47 each for `0x1dd/1de`, nine GSBASE, five DEBUGCTL and several x2APIC sites.
This prioritizes future audits; it is not proof all those interfaces share
standard AMD semantics. No blanket success implementation was added.

Experimental flags default off. TSC reads/writes and RDTSC share QEMU virtual
time with a separate architectural offset; existing SVM offset is preserved.
Unknown fallback MSRs can instead fault with #GP(0) and log the index. This is
an investigative policy for QEMU's unhandled switch cases, **not** a complete
PS5 MSR map or validation of every reserved bit in handled registers.

Architectural basis: AMD's [system programming manual, section 3.2.5](https://docs.amd.com/v/u/en-US/24593_3.44_APM_Vol2),
the [Family 15h BKDG, MSR0000_0010](https://www.amd.com/content/dam/amd/en/documents/archived-tech-docs/programmer-references/42300_15h_Mod_10h-1Fh_BKDG.pdf),
and [instruction manual RDMSR/WRMSR exception rules](https://docs.amd.com/api/khub/documents/j44LvPXzuuXgM0WyHKQfeQ/content).
These establish standard CPU behavior, not PS5 frequency, power-state behavior,
Secure TSC, multi-CPU skew or undocumented MSR compatibility.

Actual patch retirement requires an authorized usable image, unchanged-byte
assertions, a source-reviewed loader, and an A/B run comparing first fault,
milestones and device traces. None of those results is inferred from synthetic
payload success.
