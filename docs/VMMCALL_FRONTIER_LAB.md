# VMMCALL frontier observation

`run-mpbs-lab.py --observe-vmmcall` adds read-only JSON diagnostics at
the existing stop. It defaults to false; the MPBS/CR3 profiles and QEMU
binary remain unchanged. It neither executes nor skips the unknown
Sony platform call. The opt-in diagnostics include:

- Original RIP/bytes, all RSP core registers, RFLAGS, CPL, CR0/3/4/EFER,
  the measured SVM CPUID leaf and full HMP register state.
- The active instruction translation, verified RBP frames and recent
  original call path, the pending-operation record and original stack.
- RCX/RDX as numeric arguments, their linear translations, and separately
  the candidate physical interval's owned intersections and bounded samples.
  Unowned gaps are reported without reading or manufacturing their contents.
- Original return-path bytes, caller status dependencies and exception
  delivery mappings. The offline verifier checks raw RSP observations,
  physical samples, original memory and all recorded CPU effects.

## Actual selector and immediate original caller

The original `MOV EAX` at `FFFFFFFF80DC24DA` is `B8 14 00 00 00`.
Thus EAX is **0x14 / decimal 20**, not 0x0E / decimal 14. JSON integers
are decimal; the register display and disassembly establish the radix.

Wrapper `80DC24D0` copies RSI to RCX, EDI to EBX, preserves RDX and
sets EAX to 0x14 before `0F01D9` at `80DC24DF`. The original next bytes
are `5B 5D C3`: restore RBX/RBP, then RET. Caller `8050B570` identifies
itself with the original string `psp_mbox_map_tmr`, accepts IDs 1/6/9/10
on this path, and checks 64 KiB alignment. A nonzero return is logged as
`unmap HV PT failed`. A zero return leads to a separate descriptor
operation using command value 0x75, so inventing zero would not establish
the required effects or complete the operation.

The current arguments are EBX=1, RCX=14550000, RDX=020A0000. The candidate
physical interval is `[14550000,165F0000)`. Known ownership covers the
native pool `[14550000,16581000)` and metadata through `165E2000`;
`[165E2000,165F0000)` is explicitly unowned in this lab. These facts and
the strings suggest hypervisor page-table removal before a PSP/TMR
operation. They do not authenticate a complete hypervisor ABI.

`scripts/inspect-vmmcall-contract.py` stores the exact bounded instruction
windows, original string references and inspected local QEMU source hashes.
Unknowns include ownership transitions, second-stage/NPT/IOMMU effects,
synchronization, errors/atomicity and PSP completion. A faithful service
needs a matching handler or documented ABI and trusted before/after
state, including negative cases. No compatibility response is implemented.
The existing `third_party/ps5-kernel-qemu` WP1 report independently labels
0x14/0x15 as TMR operations, at different linked addresses. Its WP3 build
script replaces VMMCALL with return-zero instructions. That is a bypass
patch, not a verified service implementation; it was only inspected and
was not executed or adopted. File hashes and related wrapper records are
retained in the local contract audit.

## Architectural results

The measured Sony state has CPUID.SVM=1, EFER=D01 (SVME=0), CPL=0 and
CR4=2006A0. QEMU's translator rejects VMMCALL before its helper when
SVME is clear. When enabled, the helper checks an SVM intercept and
otherwise raises #UD. AMD's manual lists disabled/unavailable SVM and
an absent VMMCALL intercept as #UD conditions; see [AMD APM Volume 3,
revision 3.36, page 491](https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf).
The inspected manual is identified by SHA-256 in `architecture-reference.json`.

Independent authored x86-64 guests, compiled with the existing NASM,
exercise the existing QEMU binary without Sony bytes:

| Case | Observed result |
| --- | --- |
| Current EPYC configuration, SVME clear | #UD at VMMCALL |
| CPUID SVM disabled | #UD at VMMCALL |
| SVM enabled, SVME set, no intercept | #UD at VMMCALL |
| Attempt SVME with CPUID SVM disabled | This QEMU masks the write; SVME remains clear; #UD |
| Authored VMRUN guest with VMMCALL intercept | VMEXIT 0x81; saved guest RIP and EAX verified |
| Selector 0x0E control | #UD; no special interpretation of the selector |

The VMEXIT test stops in the authored host before any handler response
or guest resumption. It is an intercept test, not a Sony hypervisor.
For #UD, the 40-byte no-error-code frame, fault RIP, saved flags and all
unchanged registers match independent replay. Hardware breakpoints stop
before exception-handler instructions. The SVM-disabled write behavior
is recorded as this build's policy, not proof of every physical CPU's
reserved-bit behavior. No VMMCALL architectural defect was demonstrated.

An early probe attempted RDMSR VM_CR and hit #GP on this build; that run
is retained in `architecture-01`. The final observer explicitly marks
native VM_CR state uncaptured instead of injecting an MSR read. Another
early guest NASM operand error was fixed in authored test code. Neither
is represented as a successful Sony execution or a hypercall response.

## Native execution evidence and reproduction

`native-final` is a fresh execution from entry, with the existing eight
CR3 mappings. It verifies 72,372 original instructions in that one run,
excluding the captured construction batch; 58 occur after CR3. It is
not a continuous effect-verified replay across that batch. The earlier
continuous 72,356 milestone is preserved and is not added to this run.
Five RBP frames match retired original CALLs. The #UD IDT gate lacks a
translation in the minimal mapping profile; the stack is translated.
The Sony VMMCALL remains unexecuted, pmap has not returned, and there
is no main/SYSINIT/userspace completion. No RIP, exception semantics,
instruction stream, EFI/MPBS input or CR3 profile was patched.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/test-vmmcall.py --output evidence/vmmcall-lab/reproduce-architecture
python scripts/run-mpbs-lab.py --execute --observe-vmmcall `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/native-cr3-kernel-map-continuity-lab.json `
  --output evidence/vmmcall-lab/reproduce-native --max-steps 80000 --timeout 300
```

Raw and intermediate runs are retained locally. Compact captures and
independent-verification results identify the exact runs and binaries.
Validation: six independent QEMU experiments and 448/448 regression tests,
including the QEMU-dependent tests, with none skipped.
