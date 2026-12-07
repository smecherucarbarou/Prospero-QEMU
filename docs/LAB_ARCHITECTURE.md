# Architecture and evidence boundaries

Phase 8's [independent SMP guest](SMP.md) validates upstream x86 startup and
interrupt facilities before adding a narrowly measured TSC/INIT correction.
The AP trampoline is original real-mode→protected-mode→long-mode code; the
BSP discovers IDs through checksummed ACPI tables. Both CPU contexts remain
at CPL0, with separate stacks and actual SWAPGS in the interrupt handlers.
This is architectural kernel-context evidence, not a user-mode transition,
an independently authored full OS, or a Sony SMP contract.

Phase 7 adds an opt-in architectural CPU check in overlay patch 0002 and an
independent guest MSR probe with recoverable #GPs and paused physical mailbox
readback. `ps5lab/boot_comparison.py` consumes hash-bound logs/artifacts without
executing guests; its origin-specific validators preserve printed-only and
historical scopes. The current [matrix](PHASE7_COMPATIBILITY.md) covers CPU,
loader/platform, scheduling, services and devices independently.

Phase 6 extends the executable evidence to an actual open-source OS:
`ps5lab/real_os.py` owns the ISO/serial/QMP/disk experiment and
`guest/real-os/verify.sh` runs after stock Alpine init/OpenRC have started.
The firmware and ISO bootloader perform the handoff; Linux owns memory,
interrupts, kernel threads, SMP and user-space. This uses existing QEMU PC/IDE,
16550 UART, VirtIO block and ACPI devices; it adds no PS5 register semantics.
The previous graphics pipeline and laboratory devices are unchanged.
See [REAL_OS_BOOT.md](REAL_OS_BOOT.md). The earlier synthetic scope follows.

The intended chain is original application → original kernel/services →
emulated hardware → QEMU → host. The current code exercises only the final two
layers using our own guest, one researched TX peripheral subset and an explicitly
synthetic interrupt source.

## Components

| Component | Current responsibility |
| --- | --- |
| `guest/probe.asm` | Self-contained Multiboot32 → x86-64 synthetic hardware probe; no Sony code |
| `configs/synthetic.json` | Versioned PC machine/CPU/RAM/TCG configuration |
| `qemu-overlay/hw/char/ps5-titania-uart.c` | Actual QOM device, physical MMIO callbacks, virtual TX timer and backend handling |
| `scripts/prepare_qemu.py` | Minimal overlay against a pinned QEMU source revision |
| `ps5lab/harness.py` | Bounded process ownership, QMP/qtest transport, logs, hashes and assertions |
| `ps5lab/audit.py` | Static patch parsing and source/log provenance; never executes downloaded Python |
| `gpu/vulkan_probe.c` | Independent host Vulkan capability/transfer verification |
| `gpu/backend.h`, `gpu/vulkan_backend.c` | Actual synchronous Vulkan memory backend with budgets, generations and real transfers; no AMD decoder linked |
| `ps5lab/firmware.py` | Read-only bounded SLB2/PUP prefix inspection; protected metadata is not interpreted |
| `ps5lab/controller.py` | XInput capture, normalization and canonical events; no PS5 HID device |
| `qemu-overlay/hw/misc/ps5lab-irq-timer.c` | Synthetic source for a complete standard PC interrupt-chain test |

The device attaches through QEMU's ISA bus so a PC can instantiate it with
`-device`. This is packaging, not a claim that PS5 uses ISA. A future SoC machine
can move the same protocol to SysBus after mapping/topology evidence exists.
We use QOM realization and reset, MemoryRegionOps, CharFrontend and a virtual
QEMU timer, following the [QEMU device APIs](https://www.qemu.org/docs/master/devel/qdev-api.html).
Device callbacks are exercised using the real [qtest protocol](https://www.qemu.org/docs/master/devel/testing/qtest.html).

## Synthetic IOAPIC interrupt source

Iteration 002 adds an explicitly laboratory-only ISA-attached MMIO timer. Its
base is `0xfedc0000`, size `0x20`, default IRQ 10. No address, timing or field here
is presented as a PS5 specification; the device exists to exercise QEMU's
standard IOAPIC/LAPIC behavior while original device protocols are unavailable.

| Offset | Laboratory register contract |
| --- | --- |
| `0x00`, read32 | Fixed lab identifier `0x4c414249` |
| `0x04`, read32/write32 | Pending bit 0; write-one-to-clear source ACK |
| `0x08`, read32/write32 | Delay 1..1,000,000 virtual microseconds; applies on next arm |
| `0x0c`, read32/write32 | Bit 0 arm/armed; bit 1 source IRQ enable; rearm clears pending and replaces timer |
| `0x10`, read32 | Expiration counter, wrapping unsigned 32-bit |
| Other accesses | Unsupported values/offsets logged, reads all ones; invalid widths/alignment rejected |

Expiration latches pending and disarms; the line is pending AND IRQ-enabled.
Masking the source leaves pending latched. Reset cancels the timer, clears
pending/count, restores 100 us delay and deasserts the line. MMIO conflicts and
invalid IRQ selection fail realization. Migration is blocked until implemented.

The new guest configures a level-triggered GSI 10 redirection at vector `0x41`,
checks that a masked interrupt remains pending, unmasks it, acknowledges the
source before EOI, then requires a second interrupt and clear remote-IRR. The
CPU trace must contain two deliveries. This proves a standard synthetic path;
it does not establish Titania's IRQ registers or Sony's interrupt topology.

## CPU, memory and interrupts

The synthetic guest maps 4 GiB with 2 MiB identity pages, including LAPIC,
IOAPIC, HPET and Titania physical addresses. Its guest RAM allocation is only
256 MiB; mapping an address does not make that address RAM. Page-table pages
occupy `0x70000..0x75fff`; stack top is `0x90000`; guest image starts at
`0x100000`; RAM scratch is at `0x200000`. Long mode uses EFER.LME, CR4.PAE and
CR0.PG rather than relying on a preconfigured 64-bit CPU entry.

The LAPIC timer has a real guest IDT entry at vector `0x40`, raises a hardware
interrupt, runs an ISR and writes EOI. This proves a bounded PC timer path.
The baseline reads the IOAPIC version; the extended synthetic test also verifies
level delivery, masking and EOI/rearm. Neither establishes Sony's device IRQ
topology. SeaBIOS ACPI is left intact in the
synthetic baseline, and QMP records the physical map. No PS5 ACPI tables are
invented. EPYC's accepted guest CPUID and rejected TCG feature warnings are
evidence to investigate, not proof of exact console CPU compatibility.

## Titania protocol and intentional limits

The only public protocol evidence used is the reference's
[`wp3_2_console_chain.md`, section 2](https://github.com/R0nov4/ps5-kernel-qemu/blob/429fe62d1f611f09a925354ab17f5ef65e1786bd/ps5_wp3/wp3_2_console_chain.md).
It describes 32-bit polling of `base+0xc`, waiting while bit 11 is set, then a
32-bit character write to `base+4`. This is a reverse-engineering report, not
an independent hardware specification; its disassembly must be checked against
an authorized local dump before making a kernel-compatibility claim.

| Address | Implemented contract |
| --- | --- |
| `0xc1010104`, write32 | Retain low 8 bits in a one-byte TX slot |
| `0xc101010c`, read32 | Bit `0x800` while byte pending; zero after backend accepts it |
| Other offsets | Reads all ones and logs unsupported access; writes log and have no side effect |
| Unsupported width/alignment | Rejected by QEMU's access validation |

TX delay defaults to 1,000 **virtual** ns and is configurable. It is a laboratory
choice, not a known baud rate. Overrun rejects the new byte and preserves the
old byte. A blocked/erroring backend retains busy and retries after at least
1 ms virtual time; no dropped byte is acknowledged. Missing backend is a
realization error. Reset cancels pending TX. RX, FIFO depth, interrupts, baud
control and other status bits are unknown/unimplemented. Migration is explicitly
blocked until a state format and continuity tests exist. Existing mappings at
the physical address cause realization failure rather than overriding RAM.

## Future GPU and unified-memory work

Sony's [public PS5 hardware overview](https://blog.playstation.com/2020/03/18/unveiling-new-details-of-playstation-5-hardware-technical-specs/)
describes an AMD Zen 2 CPU, RDNA 2 graphics and 16 GiB GDDR6. Our host's system
RAM and NVIDIA device memory do not form an equivalent coherent address space.
The capability probe reports Vulkan heap sizes/types; these are capacities,
not current free budgets or a reservation of the whole heap.

Guest physical addresses, GPU virtual addresses, host pointers, and Vulkan
allocation/device addresses must remain distinct. `GpuGuestRange` includes a
mapping generation; handles include generations so reused addresses cannot
silently reuse stale resources. A future implementation needs page ownership,
CPU/GPU dirty tracking, upload/readback, mapping invalidation, bounded staging,
budget accounting, guest fence completion and explicit host memory barriers.
It must preserve aliasing and visibility across queues. No work may report
completion solely because it has been queued on the host.

The present Vulkan probe records fill → transfer barrier → copy → host-read
barrier → queue submit → bounded fence wait → coherent mapped readback. See
the [Vulkan fill contract](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdFillBuffer.html).
Advertised extensions and features are not automatically enabled or exercised.
Shader translation needs researched ISA/metadata, resource layout and descriptor
semantics. Command-ring decoding and synchronization need validated packet
specifications/captures. No VirtIO or PCI ID substitution solves those gaps.

## Phase 3 extension

The experimental boot path is described in [BOOT_HARNESS.md](BOOT_HARNESS.md).
It adds a separate manifest/profile layer, own Multiboot loader and a payload
using the reference-derived high addresses. The existing stable commands remain
usable. QEMU CPU extensions are opt-in; Titania adds trace events without new
register semantics. The host-side GPU wire interface is specified in
[GPU_GUEST_INTERFACE.md](GPU_GUEST_INTERFACE.md). Original software remains unverified.
