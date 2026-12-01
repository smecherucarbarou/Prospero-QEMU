# Original experimental hypervisor service layer

`ps5lab/experimental_hv/` provides an opt-in authored laboratory ABI:
architectural guest state, explicit result states, memory capabilities,
service registry, exit dispatcher, execution control, evidence recording
and an independent verifier. The Python dispatcher plans expected effects;
the NASM host actually executes the service in QEMU. No debugger register
or memory writes implement the service.

The backend uses QEMU 11.0.0 TCG's emulated AMD SVM mechanisms. An authored
L1 host enters its authored L2 guest with VMRUN, handles VMMCALL VMEXIT
0x81, updates the VMCB, and re-enters with VMRUN. This is a functioning
nested SVM experiment inside TCG, not host hardware acceleration, a Sony
hypervisor, or an implementation of PSP/TMR behavior. No global intercept
or QEMU exception behavior changes.

## Components and ABI v1

| Component | Responsibility |
| --- | --- |
| `state.py` | Full register boundary and `Result` with handled, error, unsupported, invalid-state or exception-required outcome |
| `memory.py` | Ownership, read/write permissions, bounded nonwrapping ranges and transactional write plans |
| `services.py` | Registry and structured contracts; generated NASM dispatch include |
| `dispatcher.py` | Admission, service selection, explicit errors and effect validation |
| `execution.py` | Existing QEMU session, RSP oracle and bounded stepping/snapshots |
| `controller.py` | Authored guest build and complete SVM lifecycle |
| `verify.py` | Raw RSP effects, physical deltas, exact memory postcondition and unaffected register checks |
| `evidence.py` | Compact captures while retaining raw runs |

The call is exactly `0F01D9` at the configured authored call site, CPL0,
SVM enabled, with RBX=1 as ABI version. RAX is the selector. Successful
services return RAX=0; errors are explicit nonzero laboratory status codes.
Only declared output registers change. Resumption advances guest RIP by
exactly 3, with every other architectural register preserved unless listed.

| Selector | Laboratory service | Inputs and postcondition |
| --- | --- | --- |
| `4C480001` | Query capabilities | R8=3 advertises query and bounded fill; no guest-memory writes |
| `4C480002` | Fill owned memory | RCX=guest physical address, RDX=1..256 bytes, RSI=byte; exact fill only on success |
| `4C4800FF` | Defined unsupported | RAX=1003h; no memory write |

Unknown selectors, including 0x14 in an **authored control guest**, return
the original laboratory unsupported error 1003h. No Sony selector is
registered. There is no connection to original Sony execution.

Memory ownership is explicit: `[70000,71000)` is owned RW and
`[71000,72000)` is owned read-only. Other service ranges are unowned.
These are service-policy permissions; the experiment does not claim to
implement NPT/IOMMU isolation. An overflow, zero/oversize length or range
crossing an owner boundary returns 1001h; RO access returns 1002h; bad
ABI/fill byte returns 1005h. Failed operations leave payload bytes intact.
The host temporarily saves RCX/RDX/RDI in its private scratch area and
restores them before guest re-entry; all such writes are captured.

The executable dispatcher checks exit reason, exact RIP/opcode, CPL and
the expected EFER context. Invalid contexts halt the authored host without
advancing the guest. The planning interface separately supports invalid
state and exception-required results; these model-only branches are not
reported as live exception injection. The default-off live control omits
the VMMCALL intercept and genuinely receives #UD.

## Live validation and preservation

Thirteen QEMU cases cover default-off, capability query, successful fill,
RO/unowned/cross-boundary/overflow/bad-byte failures, ABI error, defined
unsupported, unknown selector, the unimplemented Sony-number control and
a repeated fill. The repeat has identical scalar steps, results, physical
snapshots and deltas. Each enabled case reaches VMEXIT 0x81, executes our
NASM dispatcher and resumes with the planned status, including failures.

Full physical snapshots cover the mailbox/scratch, IDT, VMCB, HSAVE, both
stacks and payload/guards at each boundary. The independent verifier
replays raw RSP scalar effects, reconstructs host/caller writes, recomputes
all captured deltas and checks the service's final payload independently
of the scalar oracle. VMRUN/VMEXIT intervals are checked at their
architectural boundaries and excluded from scalar instruction counts.
All counts concern authored code only and give zero Sony/native credit.

The earlier SVM bootstrap is reused via conditional NASM extension hooks.
The seven old HLE cases were recompiled and rerun: kernel and loader
hashes match their previous captures byte for byte. Original ELF, kdata,
firmware, QEMU builds, MPBS/CR3 profiles and previous evidence are preserved.

## Future validated platform interface

`ServiceSpec` records selector, namespace, inputs, optional memory range
bindings (base/length registers, permissions, owner and maximum size),
output registers, permitted memory effects, preconditions, postconditions,
errors, evidence and executable backend binding. `Result` separates status,
register outputs, planned writes and exception requests. The dispatcher
rejects undeclared effects and prevents unsupported/error results from
being silently represented as success.

A new lab service needs a handler, a matching executed NASM binding,
contract tests and raw QEMU validation. A future platform adapter must
provide a separately reviewed/validated contract and isolated backend;
the current laboratory registry rejects that namespace and selector 0x14.
Adding metadata or a zero-return patch is insufficient admission evidence.

## REA and the remaining Sony dependency

REA/Ghidra 12.1.4 reused the existing PT_LOAD-derived Globe image in a
separate copy of the existing analysis project. Only targeted functions
were added, with analyst labels rather than claimed original symbols.
`evidence/experimental-hv/rea/contract.json` binds eight retained REA
observations to exact original ELF byte anchors and provider limitations.

Direct observations: wrapper `80DC24D0` sets EAX=14h, RBX from EDI, RCX
from RSI and preserves RDX. Caller `8050B570` checks IDs 1/6/9/10 and
64 KiB address/length alignment. After a zero hypercall result, it builds
a 32-byte descriptor (size, status, ID, zero, address, length), submits
command 75h with two limits of 10,000,000, and checks AL plus descriptor+4.
Only a nonzero AL and zero descriptor status produce the caller's zero
return. A second-stage failure calls wrapper 15h and returns local error 5.

The 14h/15h wrappers decompile as constant returns because Ghidra treats
VMMCALL as an opaque operation without output clobbers. Assembly shows
no post-VMMCALL MOV EAX: those decompiler constants are not service results.
Observed xrefs are limited by the targeted project's prior analysis;
they are not a complete whole-kernel caller inventory.

Local public research describes firmware 13.60 wrappers at 9F006F10 and
9F006F30, versus this Globe 7.00 wrapper at 80DC24D0. Selectors and argument
marshalling match; addresses and the ordering of independent register
preparation instructions differ. Its TMR semantic names are hypotheses
about the larger operation. Its return-zero kernel patches do not provide
an authenticated HV implementation and were not executed or adopted.

Unknowns remain the real hypervisor handler, ownership and second-stage
effects, synchronization/cache/error rules and PSP register/completion
behavior. Sony execution is neither modified nor advanced by this layer;
native pmap still stops at `FFFFFFFF80DC24DF`. Main/SYSINIT/userspace have
not completed. The prior Sony count milestones are unchanged.

## Reproduction

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-experimental-hv.py --execute --output evidence/experimental-hv/reproduce-off
python scripts/run-experimental-hv.py --enable --execute --output evidence/experimental-hv/reproduce-services
```

Use fresh directories. Canonical captures are `matrix-validated` and
`hle-reference`; intermediate and raw runs remain locally available.
Validation: 13/13 live HV cases, 7/7 byte-identical reference HLE cases,
and 489/489 regression tests including QEMU-dependent checks, none skipped.
