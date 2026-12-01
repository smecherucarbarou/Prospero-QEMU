# Roadmap with acceptance criteria

## Phase 11 next original-kernel task

Original capture instructions now execute with a nonpatching loader; the first
confirmed failure is #GP at `ffffffff9ea9263d` after GS=0 supplies a BIOS pointer.
Next establish the actual bootstrap GS/per-CPU and handoff contract from
authorized evidence, then repeat with the same unchanged capture and explicit
entry-state validation. Do not invent a fake pcpu, disable CFI, or substitute
successful security-service replies. Historical reference milestones remain
unreproduced, and the authorized capture is still a partial live image.

## Phase 10 next measured boot task

The original boot probe and actual launcher now verify handoff/first
instruction, coherent TSC selection and strict unsupported-MSR diagnostics.
Next boot an unmodified open-source FreeBSD amd64 kernel through its official
loader with serial/QMP/GDB evidence, two CPUs, root/user-space and normal
shutdown. Compare the observed cold-entry contract and MSRs without claiming
Sony compatibility. FPU/SIMD, per-task CR3 and TLB shootdown remain separate
future work; they are not prerequisites for the current integer-only probe.
Proprietary inputs lack verified permitted use and a complete original
cold-entry contract; no reference script or patcher should be run as a shortcut.

## Phase 9 next measured task

CPL3/CPL0 transitions, per-CPU TSS/RSP0/IST, SYSRET/IRETQ, user protection and
four timer-preempted contexts are now verified. Next extend the original
probe with FPU/SIMD state preservation and separate CR3 per task, then add
barrier-controlled inter-vCPU TLB shootdown. Require negative controls for a
missed flush, stale mapping and lost vector register. Preserve the current
Linux storage/scheduler/shutdown and framebuffer/Vulkan tests. NMI/SWAPGS
entry races, five-level paging and other acceleration backends remain separate
milestones. No proprietary images are needed for this work.

## Phase 8 next measured task

INIT/SIPI, isolated per-CPU FS/GS/KernelGS, directed IPIs, ISR/EOI and TSC offset
preservation across INIT are verified; the full reset clears the custom offset.
Next test genuine CPL3→CPL0 interrupt entry and IRETQ with a distinct TSS/IST
and kernel stack for each CPU, FS/GS preservation and controlled privilege/
stack faults. The current standalone SMP guest remains at CPL0. Preserve Linux
storage/scheduler and the current negative controls while extending this path.
Sony's cold-entry/platform services remain a separate unknown contract.

## Phase 7 next measured task

Canonical FS/GS/KernelGS MSR writes, #GP(0) before mutation, preserved state and
SWAPGS now have an old/new executable A/B test. Next extend the independent
guest to INIT/SIPI on a second vCPU, distinct GS/KernelGS values per CPU,
directed IPIs and a barrier-controlled swap/readback. Require negative controls
for a missing AP/IPI and retain the current Linux storage/scheduler regression.
This tests standard architectural per-CPU state. The separate Sony cold-entry,
platform/MSR/service dependencies remain unknown or authorization-dependent;
do not substitute successful return values for them.

## Phase 6 current milestone and next task

Real Alpine ISO boot, live root, kernel threads, preempted user-space,
two vCPUs, LAPIC timers, VirtIO disk writes/reads and cross-boot persistence
are now verified; see [PHASE6_REPORT.md](PHASE6_REPORT.md).
Next: install an open-source guest onto a separate owned disk and require
firmware → on-disk bootloader → kernel → persistent root → non-root service,
then exercise block reset/error handling and repeatable SMP interrupt routing.
Retain the current live-ISO test as a baseline. This would extend PC OS
compatibility; original PS5 interfaces still need authorized technical evidence.
The older research priorities below are historical, not an instruction to run
proprietary images in the Phase 6 suite.

## Iteration 1: measurable foundation

Audit and preserve the pinned reference; boot a safe synthetic guest; implement
and test one actual QEMU peripheral subset; verify host Vulkan transfers. The
iteration report distinguishes passed checks from source-only preparation.

## Next concrete task: original UART-path A/B experiment

1. Obtain an authorized local kernel and preserve its original SHA-256/size.
2. Rebuild the reviewed reference trampoline from source with an ELF-capable
   linker. Compare its code/metadata to the source assumptions before booting.
3. Reproduce the patched reference baseline with complete stderr, QMP/CPU state,
   bounded logs and exact build/input hashes. Record the earliest divergence.
4. Rebuild the 675-record UART variant. Validate the live DMAP mapping of
   `0xffff8e77c1010100`; observe the actual MMIO poll/write sequence. Do not
   silently force an invalid page mapping or bypass tty locks.
5. Require matching original console output over Titania, no dropped bytes,
   and the same kernel frontier before retiring the corresponding patch.

The independent IOAPIC-routed synthetic device interrupt task is now completed:
masking, pending levels, ISR delivery, source ACK, EOI and rearm are verified in
TCG, with direct qtest coverage of the device clock/line behavior. ACPI table
validation and explicit virtual-address/page-fault tests remain next independent
tasks. They can proceed while usable original-kernel inputs are unavailable.

## CPU/memory/interrupts

Record accepted guest CPUID leaves and required MSR accesses. Separate standard
architectural instructions from PS5-specific behavior. Test page translation,
holes, faults, interrupt masking/EOI, periodic/one-shot timers and SMP startup
with small guests. Add a custom machine only when a known topology/address map
can replace the current PC profile. Preserve a stock-QEMU comparison run.

## Original kernel and services

Replace live-state residual assumptions with a documented loader contract.
Work through allocator correctness, thread creation, scheduler transitions and
system-process prerequisites in order. A SYSINIT print or skipped error path is
not acceptance. Require observed thread context switches, timer-driven progress,
working device I/O, an actual system process and verified service behavior.
Secure/mailbox/storage interfaces remain blocked on legitimate protocol/input
evidence; they must not be replaced by unconditional success.

## GPU architecture

Start from captured, legally available packets and independently documented
register/ISA behavior. Implement a strict decoder, queue/resource lifetime and
GPU virtual-memory layer before shader translation. Invalid/unknown operations
must report unsupported. Add synchronization tests covering CPU writes,
GPU writes, aliasing, cache visibility, fences and reset/device loss. Use a
bounded host allocation/staging budget suitable for this 16 GiB/8 GiB host.
Neither a Vulkan extension listing nor VirtIO rendering constitutes PS5 graphics.

## Regression gates

Iteration 002 implements a synchronous Vulkan memory backend with a real bounded
staging path, generation-aware handles, explicit barriers/fences, allocation
budget and invalidation. It has no AMD command or shader execution. Next GPU
work should add failure injection and a researched decoder boundary before
asynchronous queues or a hardware-facing MMIO model.

XInput state/event mapping is implemented and offline-tested. Physical Bluetooth
input remains unconfirmed because Windows exposed no gamepad/XInput slot during
capture. Preserve that distinction; retry a real input test when the controller
becomes available, without blocking unrelated firmware/hardware work.

Every runtime change keeps QEMU/source/input hashes, config, logs, faults,
interrupts and model failures. Compare like-for-like revisions and classify
wall-clock differences separately from deterministic virtual time. Require a
negative control that fails when a needed device is removed. Extend migration,
hotplug, RX and hardware timing only with tests and evidence. Investigate WHPX
after TCG compatibility; do not equate an available accelerator with a verified
compatible kernel. Games remain out of scope until original OS/services and
GPU execution have independently demonstrated progress.

## Phase 3 status

Completed: modular boot manifests/profiles, own loader, high-DMAP UART access,
TSC MSR coherence, controlled architectural faults, repeat fingerprints and
native GPU memory wire decoding. See [PHASE3_REPORT.md](PHASE3_REPORT.md).
Next original-compatibility gate: an authorized usable image and independently
reviewed cold-entry state, followed by unchanged-kernel A/B tests. A partial live
capture with missing pages and the protected PUP do not satisfy that gate.
Only then prioritize the first measured CPU, hypervisor or device failure;
do not replace unknown interfaces with success or inflate synthetic coverage.

## Phase 4 scope and next work

The user's updated scope limits current execution to independently authored
programs and authorized open-source guests. The final driver does not continue
the earlier proprietary-image workflow. See [PHASE4_REPORT.md](PHASE4_REPORT.md).
New verified work covers 4 KiB aliases, INVLPG/NX, CPU diagnostics, GPU batches,
bounded native image transfers and offline controller evidence grading.

Next independently testable priorities are synthetic SMP/interrupt routing,
documented timer/device reset behavior, texture mip/streaming interfaces and a
generic guest transport with explicit residency/lifetime. Original hardware
interfaces remain dependent on authorized documentation; no missing behavior
should be replaced by a fabricated success result.
