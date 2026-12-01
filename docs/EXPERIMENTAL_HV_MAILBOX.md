# Experimental HV mailbox sequencing

The opt-in mailbox fixture executes an independent L1 host and L2 guest on
the existing QEMU TCG SVM path. It uses the existing VMMCALL observer, ABI v1
registry, dispatcher, VMCB exit and resume path, descriptor format, ownership
checks, QMP snapshot recorder and raw RSP effect replay. The fixture uses
host-side state in its RAM layout and runs one transaction at a time on one
vCPU.

The laboratory selector is `0x4c480004`. RBX selects ABI 1, RDX selects the
operation, RAX returns the lab status and R8 reports the phase. Bit 3 of the
capabilities response advertises the enabled service.

| RDX | Operation | RCX | RSI | Transition |
|---:|---|---|---|---|
| 0 | Prepare | Payload GPA | Length in bytes, 1–256 | Idle to prepared |
| 1 | Submit | 32-byte-aligned descriptor GPA | Lab command `0x75` | Prepared to pending |
| 2 | Poll | Submitted descriptor GPA | 0 for completion, 1 for injected timeout | Pending to completed or failed |
| 3 | Roll back | Unused | Unused | Active request to idle |

The caller initializes the descriptor after prepare returns. It uses the
existing 32-byte `<IIIIQQ` layout with size 32, status 0, identifier 1, an opaque
word, payload GPA and length. The host checks writable ownership before reading
the descriptor, rejects overlap and rereads the submitted content on poll.
Only the authored guest writes descriptor bytes. The host never dereferences
the payload address.

R8 values are 0 idle, 1 prepared, 2 pending, 3 completed and 4 failed.
Completion clears the six-word ledger and returns phase 3 to the guest, which
also checks the descriptor status. Injected timeout returns `0x1006` with the
command still recorded in phase 4. Rollback clears all six words and allows a
fresh transaction. Rejections leave the ledger as captured before the call.
The private ledger is fixture RAM reserved by convention and is visible in
physical snapshots. This experiment exercises sequencing, with synthetic
GPAs, a fixed identifier and an explicit poll outcome. PSP MMIO, TMR
authorization and mapping, ownership changes, cache and IOMMU effects, and
authentic selector `0x14` and `0x15` behavior remain unsupported.

## Reproduce

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-hv-mailbox-lab.py --execute --output runs/mailbox-default-off
python scripts/run-hv-mailbox-lab.py --execute --enable --output runs/mailbox-enabled
$env:PS5LAB_QEMU=(Resolve-Path build/globe-sony-msr/qemu-system-x86_64.exe).Path
python -m unittest discover -s tests -p test_hv_mailbox.py -v
python -m unittest discover -s tests -v
```

Use fresh output directories. Omit `--execute` for the plan. The default-off
fixture leaves the selector absent and yields architectural `#UD`. The enabled
matrix replayed 19 VMCB exit and resume pairs across completion, timeout and
retry, rejected commands and memory, and descriptor mutation. QMP snapshots
and raw RSP replay establish the phase transitions and the absence of host
writes to the descriptor and payload.

`evidence/experimental-hv-mailbox/captures.zip` contains the verified
compressed captures and suite summaries. After extraction, replay a case by
passing its directory to
`ps5lab.experimental_hv.verify.verify_capture(directory)`.

The original Globe 7.00 frontier remains `0xFFFFFFFF80DC24DF`, CR3
`0x14575000`, before `VMMCALL 0x14` in `psp_mbox_map_tmr`. The read-only Sony
bridge still reports an unsupported platform service and incomplete backing
ownership. The current experiment supplied zero original retirement credit.
The prior continuous baseline is 72,356. The separate independently verified
subset with native batches excluded is 72,372. Native pmap has yet to return,
leaving SYSINIT, SceSysCore, VideoOut and VSH beyond the measured frontier.
