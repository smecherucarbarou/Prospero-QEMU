# Native Sony ACPI ownership continuation

Baseline: clean `experimental/boot-continuation` at `a651c360e373aed2aac6e5474423e4177b3d99a8`.
The original ELF hash is `8949a04f94b6f2a6a660881b4164f62c60996f60cdf813069355668f2b10f60e`.
The previous stop at `FFFFFFFF80A9A4B0` was an ownership limitation before a read,
not an observed guest exception. Its native mapping already reached `BFFE22C5`.

`--native-acpi-reads` defaults off and requires native BIOS discovery. After the
original `MOV EDI,[R15+10h]` at `80A9B20C` retires, the observer checks the captured
20-byte RSDP, its revision/checksum, the original operand read, and the resulting
RSDT physical pointer. Only the unique containing E820 reserved/reclaim/NVS pool
is eligible, with page-aligned bounds and a maximum size of 128 KiB. The live
system-memory FlatView must place the entire pool inside `pc.ram`, matching the
measured RAM profile; ROM, I/O, usable RAM and backing gaps are rejected.

For this profile the region is `[BFFE0000,C0000000)`, E820 type 2 (reserved RAM).
The observer saves the live memory tree/FlatView, takes two identical stopped-CPU
physical snapshots, and checks virtual RSDP readback. It supplies no firmware
bytes, table signatures, PTEs, allocations, register values or successful returns.
The existing physical-buffer architecture holds the snapshot read-only. Each
operand still requires the current native translation. Normal final physical
snapshot comparison also checks that the full pool stayed unchanged.

Independent replay checks the original instruction effects and raw RSP reads,
regenerates the contract, binds the live FlatView to its QMP receipt, compares
both physical snapshots, and replays later native reads against their bytes.
Native instructions, accelerated events, inferred prefix and HLE remain separate.

Reproduction: use the command and fully stepped prefix in
`NATIVE_BIOS_READ_CONTINUATION.md`, adding `--native-acpi-reads` and a fresh output
directory. No QEMU rebuild is necessary. `scripts/record-native-acpi.py` packages
only a replay-passed capture; original ELF RAM remains in its local run directory.

The next observed ownership limitation was the original `REP STOSQ` at
`80494174`, writing 64 KiB at `FFFFFFFF842894F0`, inside the existing original
ELF RW segment. All 17 native pages translate with write permission, starting
at PA `140794F0`. `--native-elf-bulk-access` permits bounded accesses inside one
original RW, non-executable segment, checking every page with the existing
permissions and relocation policy. It retains the 64-KiB scalar/RSP operand limit and the normal
REP effect checker, virtual preimage/postimage readback, native walks and full
ELF snapshot verification. It creates no physical or virtual owner.

For larger original ELF stores, the same opt-in reuses `observe_rep` and its
existing physical snapshot/completion-breakpoint engine. A single original
RW, non-executable owner must contain the entire extent, bounded by the existing
64-MiB laboratory limit. Every current native page must map to that owner's
actual staging PA. Native CPL0 and clear IF/TF/RF are required. Full physical
preimages must match the page-by-page model;
postimages must match every repeated RAX byte. Model updates use checked page
chunks and preserve pattern phase across page boundaries. Independent replay
binds code bytes, architectural registers, walks, snapshots and full ELF changes.
One completed original REP receives one instruction credit.

The host RSP receiver's former 65,536-character limit could not hold a 64-KiB
operand read, which produces 131,072 hex characters. Its bounded limit now
matches the actual QEMU-advertised `PacketSize=20020` (131,104 characters).
A stopped/reset QEMU probe read 65,536 bytes through RSP and compared them with
an actual QMP physical snapshot. This probe loaded no Sony kernel and earns no
Sony instruction credit. Fragmentation, checksum/ACK and oversized-packet tests
remain enforced. Run 03 was stopped to load this observer correction; its raw
partial capture is retained without independently verified progress credit.

Run 02 was found inactive with only an executor checkpoint, so it cannot provide
final or independently replayed execution credit. Its directory is preserved.

The first replay rejected the FlatView file because Windows text output had
expanded QMP's CRLF line endings. The raw capture and failed replay log are
retained. New captures write verbatim UTF-8; replay derives the contract from
the original indexed QMP response, admitting only its exact UTF-8 bytes or the
exact earlier Windows serialization. No memory, register or trace check was
removed to accommodate that file-format correction.

Run `native-acpi-continuation-05` passed independent replay: 648,156 individually
verified instructions across segments, 371,849 consecutive in that run,
19,059,319 separate accelerated events and 31,156 inferred-prefix instructions.
There are 48 SYSINIT callback calls and 47 returns. SYSINIT is incomplete.
The five existing HLE interventions are unchanged. The original kernel emitted
459 independently checked Titania UART bytes, including its 7.00 manu banner
and Build ID `2e32fc7f88d38426`. Twenty original ELF bulk writes were checked,
including the 64-KiB store and two 128-KiB stores. See `iteration-05/result.json`
and `iteration-05/verified-run/native-elf-bulk-verification.json` in the evidence.

The next run-05 stop was before `BLSR EAX,EAX` at `FFFFFFFF80D3400D`, after the
original store at `80D34003`. BLSR is now supported by the integer oracle with
32/64-bit register or memory input and the defined CF/ZF/SF/OF effects. Only
undefined AF/PF are excluded, per the [Intel SDM](https://cdrdv2-public.intel.com/835781/325462-sdm-vol-1-2abcd-3abcd-4.pdf).
`scripts/test-native-blsr.py` reuses the authored loader and `lbr_probe.Probe`:
28 real EPYC QEMU steps pass register, memory, zero-extension and flag checks.
Those authored cases receive zero Sony instruction credit.

Run `native-acpi-continuation-06` independently replayed successfully with
665,496 verified instructions across segments, 389,189 consecutive instructions,
19,059,319 separate accelerated events and 31,156 inferred-prefix instructions.
The original BLSR at `FFFFFFFF80D3400D` retired: EAX changed from `4000` to zero
and execution continued at `FFFFFFFF80D34012`. Callback progress remains 48
entries / 47 returns, with five existing HLE interventions and 459 UART bytes.
See `iteration-06/verified-native-blsr.json` and the independent replay receipt.

Its next stop is another original `REP STOSQ` at `FFFFFFFF80494174`, now covering
1 MiB at VA `FFFFAFE192D00000`, PA `92D00000`, CR3 `14564000`. All 256 pages
translate writable. Sony selected this range from the largest native
`phys_avail` interval before zeroing it; its free cursor has not yet been
committed at that point. This is an ownership limitation, without a confirmed
guest exception. It is distinct from the earlier ELF-owned bulk stores.

Run `native-acpi-continuation-07` independently passed with 673,460 verified
instructions. The original 1-MiB REP retired with RCX zero and the correct RDI
and RIP endpoints; every page permission and complete physical pre/postimage
was checked. Its proof and snapshots are in
`iteration-07/verified-native-vm-rep.json` and `verified-run/`.

`--native-vm-boot-owner` is default off and requires the ELF/ACPI opt-ins.
It observes three specific native VM boot selection/map-return sites. Admission
requires the retired native subtraction, largest `phys_avail` range and pending
descending cursor, exact returned DMAP pointer, usable E820 RAM, measured/live
pc.ram FlatView, no reservation/owner overlap and exclusion of all active table
pages. All current pages must translate writable, supervisor and NX to the exact
selected PA. Two physical snapshots plus virtual prefix/free-array readback
must agree before a model view is granted. No target allocation, initialization,
register update, PTE edit or instruction patch is performed by this contract.
Replay regenerates the contract from original RSP/QMP receipts and snapshots.

The next run-07 stop was before `DIV word ptr [R14+48]` at `FFFFFFFF8067A392`,
inside UMA initialization: DX:AX is 4 and the captured divisor is 56.
This is an unsupported oracle width, without a confirmed guest exception.
Callback progress remains 48 entries / 47 returns; SYSINIT is incomplete.
UART remains 459 bytes and HLE remains five existing interventions.

The integer oracle now covers 16-bit DIV/IDIV (DX:AX, preserving upper register
bits), POPCNT, PDEP and nonzero BSF used by the captured UMA path. These are
offline instruction semantics, with QEMU executing the real instructions.
Only architecturally undefined flags are excluded. Zero-source BSF stops before
execution rather than inventing a destination. See the [Intel instruction
reference](https://cdrdv2-public.intel.com/835757/325383-sdm-vol-2abcd.pdf).
`scripts/test-native-div16.py` reuses the existing loader and `lbr_probe.Probe`:
22 DIV/IDIV, 24 POPCNT, 7 PDEP and 8 BSF authored QEMU cases pass. The 61 cases
have zero Sony instruction credit. Raw receipts are in
`uma-integer-qemu-probe-03/`; the integrated regression passes 600/600 tests.

Run 08 was found inactive at checkpoint 274,657 without a complete report or
replay. Its raw directory is preserved; it receives zero verified credit.
The necessary separate `native-acpi-continuation-08-retry-01` passed independent
replay with 719,613 individually verified instructions, 443,306 consecutive,
19,059,319 separate accelerated events and 31,156 inferred-prefix instructions.
It retired 47 native DIV16, 47 POPCNT64, 47 PDEP64 and 47 BSF64 operations in
the UMA path. `iteration-08-retry-01/verified-native-uma-integer.json` records
their actual registers, memory operands and checked flags, bound to the full
independent proof hash. These counts exclude the 61 authored QEMU cases.

The 1-MiB boot pool and 144-KiB bitmap zeroizations completed. The 17,055,744-byte
VM page array was selected and its existing backing captured, before its native
initialization. The new stop is before REP at `FFFFFFFF80494174`, covering
`A7260` bytes at VA `FFFFAFE191BF0000`, PA `91BF0000`, CR3 `14564000`.
Native helper `8076BF00` subtracted the aligned `A8000`-byte physical extent
from the previous selection cursor `91C98000` and returned its existing DMAP
pointer at `8076BF5F`. This is another ownership frontier, with no observed
guest exception. Callback progress remains 48/47, UART 459 bytes, HLE five,
and SYSINIT remains incomplete. See `iteration-08-retry-01/result.json` and its
independent replay receipt.

Version 2 of `--native-vm-boot-owner` admits only the first nested metadata
selection at `8076BF5A`, after the three previously verified selections.
All free-range, backing, exclusion, native page-permission and snapshot checks
are retained. Captures without an explicit version retain version 1. A second
full replay of run 08 with the current versioned verifier passed with identical
proof contents apart from the verifier hash; both receipts are archived.

Run `native-acpi-continuation-09` passed independent replay: 996,291 verified
instructions across segments and 719,984 consecutive, with the unchanged
19,059,319 accelerated events, 31,156 inferred-prefix instructions and five HLE
interventions. Four native VM selections were captured. Native REP completed
the 684,640-byte metadata zeroization and the 17,055,120-byte VM page array
zeroization, as well as the earlier 1-MiB and 144-KiB initializations.
The original free-range cursor store at `80D3467E` is recorded in
`iteration-09/verified-run/native-vm-boot-verification.json`.

The run retired 256,766 scalar instructions in the original VM page tagging
loop, including 32,096 byte stores at offset `68` in 120-byte records. It stopped
at its configured finite step budget, before CMP at `FFFFFFFF80D3470B`, after
MOV at `FFFFFFFF80D34706`, CR3 `14564000`. This is not a guest exception or a
hardware dependency. The full loop has 142,126 records. The focused scalar
extract is `iteration-09/verified-native-vm-page-initialization.json`; full
raw capture, physical snapshots and replay receipts remain preserved.
SYSINIT remains incomplete at 48 callback entries / 47 returns, UART 459 bytes.
The ownership version 2 integration passed 601/601 regressions and five focused
ownership tests.

`--native-vm-page-init-batch` is default off and requires the native VM ownership
opt-in. It reuses the existing batch/snapshot engine for the observed 32-byte,
eight-instruction loop at `80D346F0` through `80D34710`. The original bytes,
count/stride controls, native CPL0 with clear IF/TF/RF, exact existing writable
NX backing and every current destination page are checked. Its closed-form
model is tested against scalar instruction effects, including partial indices
and page boundaries. Full physical postimages preserve every non-tag byte.
The model's predicted VM buffers are retained during preimage reconciliation;
only permitted paging A/D updates are admitted elsewhere. CPU endpoints and
the exact measured icount delta must match. This is accelerated native event
evidence, never per-instruction retirement credit.

Run 10 independently passed with 996,290 verified instructions, 463,218
consecutive, 20,196,327 separate accelerated events, 31,156 inferred-prefix
instructions, five HLE interventions and 459 UART bytes. The VM batch executed
1,137,008 native events and tagged all 142,126 records. Original Sony execution
continued into physical-page buddy/coalescing operations. The latest individually
verified instruction was RET at `FFFFFFFF806E317F`; the next instruction is at
`FFFFFFFF80814A12`, CR3 `14564000`. It stopped at the finite step budget, without
a new observed guest exception. Callback progress remains 48 entries / 47
returns; SYSINIT is incomplete.

The verifier additionally binds every batch counter pair to unique adjacent
raw QMP replies. The recorder audits all such pairs and binds their receipt to
the independent proof and archived QMP hash. See
`iteration-10/verified-native-batch-qmp-counts.json` and
`iteration-10/verified-native-vm-page-initialization.json`, including the actual
full VM array batch pre/postimages. Integration passed 605/605 regressions and
four focused batch tests. The next performance frontier is the native free-page
loop and its nested calls; it needs verification of the existing boot stack
alongside the existing ELF/VM physical snapshots before batching those calls.

The captured run-10 free-list metadata exposes a separate ownership error in
the experimental handoff: VM record 64 marks PA `200000..400000` free (order
7), including 36 currently active compatibility page-table frames at
`260000..283000`. The replay still proves the actual instruction effects; no
guest exception was observed. The evidence is
`iteration-10/verified-active-table-free-conflict.json`. This must be corrected
before allowing native page allocation to reuse those frames.

`--reserve-native-cr3-arena` is default off and declares the already backed
`260000..2A0000` compatibility table arena EFI reserved memory in the
experimental preload. It verifies measured E820/FlatView pc.ram coverage,
exact EFI wire bytes, payload hash and the actual arena geometry. It adds no
RAM or mappings. Changed handoffs reject old inferred-prefix references and
step the initial metadata loop afresh.

`--native-vm-freepages-batch` requires that reservation and existing VM batching.
It predicts one observed phys_avail range with balanced native helper calls,
then runs the original instructions in QEMU. Only the observed helper address
ranges, original writable ELF/VM buffers and existing reserved boot stack are
admitted. Active page-table overlap stops before the native free operation.
The full 16-KiB stack pre/postimages, all ELF/VM images, original code, CPU
endpoint and measured QMP icount must agree with independent replay. Host
model progress has zero native instruction credit. Six new focused checks
bring the regression suite to 611 passing tests; real execution validation
of the corrected handoff is in run 11.
