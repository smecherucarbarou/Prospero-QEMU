# Descriptor experiment

This extends the existing experimental HV. It implements an original memory
transaction service, not Sony PSP/TMR behavior. The Sony kernel, its profiles,
and architectural QEMU exceptions are unchanged. No Sony execution was attempted
or credited by this experiment. Native pmap remains blocked at `FFFFFFFF80DC24DF`.

## Observable Globe 7.00 interface

REA/Ghidra evidence and original ELF instruction bytes are in
`evidence/experimental-hv-descriptor/rea/descriptor-contract.json`. It includes
bounded basic-block graphs, selected high-p-code dependencies, instruction
addresses/bytes, field sources, conditions and unresolved effects. The existing
analyzed PT_LOAD representation was reused. Only a separate project copy gained
two functions and the missing mailbox disassembly tail; no whole-image analysis
or source ELF modification was performed.

`8050B570` accepts identifiers 1, 6, 9, 10 and checks that address and length have
zero low 16 bits. There is no explicit nonzero-length/upper-bound/ownership check
in this wrapper. Invalid input returns local value 22.

1. At `8050B615`, call the wrapper selecting `0x14`: EBX=id, RCX=address-valued
   RSI, RDX=length. Nonzero EAX is logged and propagated. This call does **not**
   pass the descriptor: the descriptor is constructed later.
2. After EAX=0, clear `[RBP-0x70,RBP-0x30)` using `80494140` and select
   `RBX=align_down(RBP-0x50,32)`. The 32-byte descriptor fits inside this cleared
   64-byte stack area.
3. Submit its virtual stack address in RDI to `8050B6F0`, ESI=`0x75`,
   EDX=ECX=10,000,000 (loop limits; no hardware timing unit claimed).
4. At `8050B682`, require AL nonzero; at `8050B686`, load descriptor+4 and
   require zero. Both conditions select local return zero.
5. Either second-stage failure calls `0x15` at `8050B6BC`, with EBX=id, then
   returns local value 5. The compensating call's return is ignored. A failure
   of the first `0x14` does not take this compensation path.

| Offset | Width | Original source / observed use |
|---|---:|---|
| `00` | 4 | Literal `0x20`, store `8050B664` |
| `04` | 4 | Initially cleared; load `8050B686`, compare zero `8050B689` |
| `08` | 4 | R15D = input identifier, store `8050B66A` |
| `0c` | 4 | Literal zero, store `8050B66E`; meaning unknown |
| `10` | 8 | R12 = address-valued input, store `8050B675` |
| `18` | 8 | R14 = length-valued input, store `8050B679` |

The mailbox helper waits for bit31 set and command bits16..23 clear, rejects
bit30, calls `80AA59A0` with the descriptor VA, stores its 64-bit result at
mailbox+4, and writes command `0x75` into bits16..23 at mailbox+0. It then polls
until those command bits clear; its original tail returns a value whose AL is
nonzero on this path. Timeouts return false. The address helper subtracts the
DMAP base for direct-map addresses, otherwise extracts frame/offset bits from
paging structures. This supports a physical-address interpretation of the
submitted value; the actual descriptor PA and hardware consumption have not
been observed because native execution stops earlier.

Zero from `0x14`, zero descriptor+4, and mailbox completion are separate
kernel conditions. None establishes actual TMR mapping, PSP authorization,
NPT/IOMMU changes, coherency or ownership transitions. These remain unknown.
Decompiler constants `return 0x14/0x15` are artifacts of the opaque VMMCALL
operation, not verified return contracts.

## Original laboratory ABI

Selector `0x4c480003` is registered only with `laboratory_registry(descriptors=True)`.
Normal profiles do not include this binding. Both Sony selectors remain
unsupported. Existing capabilities/fill selectors retain their behavior; bit2
of R8 advertises the descriptor service only in this opt-in backend.

RBX=1, RCX=32-byte-aligned **guest physical** descriptor pointer, RDX=mode
(0 commit, 1 inject a failure after staging), RSI=fill byte. Descriptor and
target must be readable, writable, and owned by `lab-guest`. These are explicit
HV policy checks, not a claim of NPT/IOMMU protection. The guest cannot change
the host's ownership table. The single-vCPU fixture has no concurrent service
execution or mutable request between validation and commit.

Our `<IIIIQQ` format preserves only the independently established field widths
and byte order. It assigns its own meanings: `size=32`, `word04=0` on input,
`word08=1` for bounded fill, `opaque0c` preserved without interpretation,
`word10=owned physical target`, `word18=length` (1..256). Descriptor/target
aliasing is rejected. This lab operation has no mailbox command or TMR effect.

On commit, exactly the target receives repeated RSI bytes, word04 receives
our marker `0x4c414201`, and RAX=0. This marker is deliberately distinct from
the Sony zero-result check. Mode1 stages the actual payload bytes and a private
ledger, then restores both and returns `0x1006`. Rejected requests never touch
payload or ledger, even transiently. Scratch preimages stay in host-owned
diagnostic storage; they are not committed ownership records.

| Status | Original lab meaning |
|---|---|
| `1001` | Invalid bounds, overflow or unowned memory |
| `1002` | Memory permission denied |
| `1003` | Unsupported selector/descriptor operation |
| `1004` | Invalid state or missing immutable memory snapshot |
| `1005` | Invalid header, mode, byte or aliasing |
| `1006` | Injected transaction failure, rollback completed |
| `1007` | Descriptor misaligned |

These numbers are lab ABI values, not recovered Sony errors. Every resumable
service result advances guest RIP exactly 3, changes only declared registers,
and is applied by the executed NASM host before VMRUN. RSP never writes guest
registers, memory, or software breakpoints. QEMU TCG emulates SVM; this is not
host hardware acceleration.

## Reproduction and evidence

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-hv-descriptor-lab.py --execute --output evidence/my-descriptor-disabled
python scripts/run-hv-descriptor-lab.py --enable --execute --output evidence/my-descriptor-run
python -m unittest discover -s tests -p test_hv_descriptor.py -v
```

Output directories must be new. Without `--execute`, the runner only prints a
plan. Without `--enable`, its real guest takes #UD. There are 23 enabled cases:
valid/repeated/maximum/end-of-region requests; malformed, aliased, unauthorized,
read-only and overflowing ranges; explicit transaction failure; four consecutive
services; and unsupported `0x14`/`0x15` authored controls. Sony code is not loaded.

Each capture preserves raw RSP exchanges, original authored images, generated
requests, actual VMCB exit state, register states and QMP physical snapshots.
The verifier independently replays scalar instruction effects against the raw
transcript and reconstructs complete snapshots. It separately checks exact
payload/descriptor/ledger postconditions. Rollback captures include staged and
restored snapshots, including a failure after a prior successful transaction.
Repeatability compares every scalar step, physical delta and snapshot hash.
The 13 previous HV and 7 HLE guests were rerun; compiled images are byte-identical
to their preserved references. No native Sony instruction count increased.

Full regression with `PS5LAB_QEMU` set: **514/514 passed**, including fresh
multiple-call/rollback, permission rejection and disabled-intercept executions.
The retained matrix contains 23 enabled cases (26 VMEXIT/resume calls), plus a
separate disabled case; these are laboratory counts, not Sony instruction counts.
