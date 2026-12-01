# TMR transaction profile of the existing experimental HV

Run the existing mailbox runner with `--tmr --enable` to select the authored
TMR policy. The selector stays in the lab namespace, `0x4C480004`, and the
host uses the existing SVM bootstrap, registry, dispatcher, VMCB resume
path, descriptor parser, ownership checks and physical evidence recorder.
The profile is single-vCPU with one in-flight transaction.

RDX selects prepare (0), validate descriptor (4), submit (1), await (5),
complete (2) or rollback (3). RDI carries the ID on prepare. RCX is the
payload GPA on prepare and descriptor GPA on validate, submit and complete.
RSI carries the length on prepare, command on submit, and the selected lab
outcome on complete. Completion mode 0 succeeds in the lab and mode 1
injects a failure. RAX returns the lab status and R8 reports the phase.

| Phase | Value |
|---|---:|
| Uninitialized | 0 |
| Prepared | 1 |
| Validated | 2 |
| Submitted | 3 |
| Awaiting completion | 4 |
| Completed | 5 |
| Failed | 6 |
| Rolled back | 7 |
| Unsupported platform operation | 8 |

The fixture has two disjoint 64 KiB allocations, ID 1 at `300000` and ID 6
at `310000`. The RAM interval `[320000,330000)` is captured as an unowned
padding control. Interval checks reject zero length, overflow, misalignment,
unowned or read-only allocations, reuse of a committed ID and assignment of
an ID to another allocation. The active fixture tables
`[80000,8B000)` and VMCB/HSAVE `[68000,6A000)` are explicitly protected.
The tests include an incorrectly granted table owner to verify that table
protection precedes ownership acceptance.

The existing aligned 32-byte descriptor format is checked against the prepared
ID, address and length. Status must be zero. The opaque word is captured on
validation and checked again before submit and completion. The descriptor
is initialized by the guest. The host records phase, command and a pending
reservation in its fixture ledger. Completion moves that reservation into a
committed bitmap. Rollback discards the pending reservation and restores the
previous committed bitmap, retaining the terminal rolled-back phase.

These reservations are laboratory bookkeeping in the existing host ledger.
Allocation owners, guest page tables and payload bytes retain their recorded
state. The raw RSP replay checks every scalar host effect and every guest
resumption, allowing only the declared RAX/R8 outputs and the VMMCALL return
RIP change performed by the executed SVM host. Complete physical snapshots
check the payload, unowned padding and active fixture page tables.

## Original-kernel boundary

The existing REA evidence and original ELF byte anchors establish the ID
checks, zero test at `8050B61A`, descriptor stores
`8050B664..8050B679`, command `0x75`, the AL/status checks at
`8050B682/8050B686` and compensating call `8050B6BC`. The saved queue
contains pending IDs 1 and 6. The original code has yet to process ID 1.

The profile defines its own two fixed allocation windows, phases, status
codes, reservation bitmap and deterministic completion control. Authentic
selectors `0x14/0x15`, PSP authorization, secure ownership, NPT/IOMMU
changes, cache effects and hardware command completion remain unsupported.
Sony-origin state is rejected by the existing dispatcher.

This change supplies no loader or architectural correction affecting the
original kernel. Its previously verified frontier remains
`FFFFFFFF80DC24DF`, CR3 `14575000`, before `VMMCALL 0x14`.
The current session executes authored lab guests. Native pmap, SYSINIT,
SceSysCore, VideoOut and VSH remain beyond the recorded frontier.

The next platform evidence task is a matched read-only capture for the ID 1
request, bracketing the `0x14` result and `0x75` completion with ownership,
translation and descriptor preimages/postimages. That capture would constrain
the missing platform adapter and its failure behavior.

## Reproduction

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-hv-mailbox-lab.py --tmr --execute --output runs/tmr-disabled
python scripts/run-hv-mailbox-lab.py --tmr --enable --execute --output runs/tmr-enabled
$env:PS5LAB_QEMU=(Resolve-Path build/globe-sony-msr/qemu-system-x86_64.exe).Path
python -m unittest discover -s tests -p test_hv_tmr.py -v
```

Use fresh output directories. The enabled cases cover completion, ID 1
commit followed by ID 6 failure and rollback, memory/operation rejections,
and successful sequential IDs 1/6. The disabled case receives architectural
`#UD`. Compressed captures are retained in
`evidence/experimental-hv-tmr/captures.zip` and can be replayed after
extraction through `ps5lab.experimental_hv.verify.verify_capture(directory)`.
