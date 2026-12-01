# Isolated VMMCALL HLE research lab

`configs/vmmcall-hle-lab.json` defaults OFF. `load_profile(opt_in=True)`
or the explicit runner flag enables a synthetic research policy, not a
Sony service implementation. Original Sony ELF and existing QEMU binaries,
CPU exception semantics, MPBS/CR3 profiles and reference captures are preserved.

The policy admits only opcode `0F01D9`, CPL0 and full RAX=0x14 at its
configured site. Authored tests additionally require EBX=1 and an owned
diagnostic buffer `[70000,80000)`. Native admission requires exact RIP
`FFFFFFFF80DC24DF` and observed wrapper `FFFFFFFF80DC24D0`; it always
retains the real stop. Synthetic returns to original Sony execution are
explicitly rejected. No global hypercall intercept is enabled.

## Executable synthetic backend

`guest/boot/vmmcall-hle-probe.asm` creates one private SVM guest using the
existing QEMU. Its monitor intercepts VMMCALL only in that VMCB. It compares
the hardware exit code, exact guest RIP, full selector and arguments before
applying a configured response. It never modifies Sony instructions or
debugger RIP/registers. Responses are implemented by the authored monitor
updating its own VMCB result/RIP and performing normal VMRUN re-entry.

| Case | Measured behavior |
| --- | --- |
| Profile OFF | Real #UD with a 40-byte frame; no HLE response |
| Unsupported service | VMEXIT 0x81, strict match, no response/re-entry |
| Synthetic success | Return value zero; caller prepares a pending descriptor |
| Synthetic error | Return value 22; caller records its error branch |
| Unexpected call site | Monitor rejects; no VMCB return writes |
| Unexpected selector | Monitor rejects; no VMCB return writes |
| Repeated synthetic success | Identical steps, physical snapshots and deltas |

The synthetic caller models only the demonstrated zero/nonzero return
dependency. A prepared descriptor has size 0x20, an ID, base and length;
its completion field remains zero. The diagnostic payload remains A7 on
every byte in every phase. No PSP authorization/state, TMR mapping,
second-stage translation, IOMMU or ownership operation is fabricated.

Raw RSP single-step replay checks the authored host decision and caller
instructions. SVM transitions have separate boundary checks and are not
included in those instruction counts. Full physical snapshots cover the
mailbox, IDT, VMCB, HSAVE, both stacks and 64 KiB payload before/after each
boundary. Every adjacent memory delta is recorded and independently
recomputed. Scalar memory effects reconstruct the monitor decision and
caller continuation snapshots. No RSP memory/register writes are allowed.

Per-run verified authored instruction counts are 0 (OFF), 14 (unsupported),
28 (synthetic success), 23 (synthetic error), 5 (wrong site), 7 (wrong
selector) and 28 (repeat). These are synthetic observations only, with
zero native Sony retirement credit; they are never added to a Sony count.

## Original caller and native evidence

The existing original-code audit identifies `psp_mbox_map_tmr`, validates
64 KiB alignment and IDs 1/6/9/10, and tests EAX after the wrapper returns.
A nonzero result enters error handling (`unmap HV PT failed`); zero leads
to a separate descriptor/command operation. Zero alone cannot demonstrate
any TMR or PSP completion. The new authored caller exercises this limited
dependency; its descriptor is not a PSP protocol implementation.

The unknown contract still includes ownership transitions, hypervisor
page-table effects, error/atomicity rules, synchronization and PSP mailbox
completion. There is insufficient evidence to continue original Sony
execution through this call. Native policy testing replays the same 72,372
independently checked instructions (construction batch excluded; not a
continuous replay), stops at `FFFFFFFF80DC24DF`, and records no synthetic
response. The earlier continuous 72,356 milestone is separate. Pmap has
not returned; main/SYSINIT/userspace remain incomplete.

An early default-off authored test lacked the guest GDTR and could not
deliver #UD. The fixture now copies its own GDTR into the VMCB. QEMU was
not changed. A post-run verifier variable-shadowing error was fixed and
the saved native capture was independently replayed without new CPU
execution; verifier hashes/source snapshots record that distinction.
All intermediate and failed raw runs remain preserved locally.

## Reproduction

Use fresh output directories:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
# No --enable: architectural default-off control only.
python scripts/run-vmmcall-hle-lab.py --execute --output evidence/vmmcall-hle-lab/reproduce-off
# Explicit opt-in: seven authored experiments.
python scripts/run-vmmcall-hle-lab.py --enable --execute --output evidence/vmmcall-hle-lab/reproduce-matrix
# Original Sony policy only; no synthetic return is admitted.
python scripts/run-mpbs-lab.py --execute --vmmcall-hle-lab `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/native-cr3-kernel-map-continuity-lab.json `
  --output evidence/vmmcall-hle-lab/reproduce-native --max-steps 80000 --timeout 300
python scripts/verify-vmmcall-hle-lab.py --native evidence/vmmcall-hle-lab/reproduce-native/native-cr3-kernel-map-continuity-lab
```

Final evidence: `matrix-final`, `native-policy-01`, and `results.json`.
Validation: 7/7 authored QEMU cases, deterministic repeated success, and
465/465 regression tests including QEMU-dependent checks, with none skipped.
