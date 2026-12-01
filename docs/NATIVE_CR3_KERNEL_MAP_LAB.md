# Native CR3 kernel mapping laboratory

The opt-in `native-cr3-kernel-map-lab` profile restores one original code
page. `native-cr3-kernel-map-continuity-lab` derives a bounded coherent
suffix from original instructions and admits only pages of verified kernel
loads. Both extend the existing paging harness. Neither changes the
reference H profile, Sony ELF, RIP, native MOV CR3 or exception behavior.

## Demonstrated placement mismatch

Fresh A reproduces CR3 `200000 -> 14575000` at `FFFFFFFF80AA44AC`.
PML4[511] = `14576003`; PDPT[510] = `1460E003`; PD[5] is zero.
The old loader walk and original load placement agree on instruction PA
`108944AC` (page `10894000`). Physical code-page readback matches the ELF.

The original physical-address getters read captured globals at
`844A6B80` (510), `8446D248` (`FDF0000`), `819384B0` and `819384B8`
(all addresses have the `FFFFFFFF` prefix). They yield native range start
`0FFF0000`, text PA `10000000`, and aligned first PD index 127.
Native code at `80AA3F20` populates the PTE array; `80AA4000` installs
coalesced 2 MiB entries indexed by physical coordinates. Native translation
already maps the same instruction backing at `FFFFFFFF908944AC` and in
the direct map. Its absence at linked RIP is a placement mismatch in this
synthetic loader contract, rather than unfinished table construction.
The authentic relocation/placement contract remains unknown.

`inspect-cr3-kernel-handoff.py` reproduces these calculations from A's
physical captures and retains the exact original instruction windows.
No existing MPBS inputs were changed to make this experiment work.

## Exact synthetic additions

Injection occurs while the CPU is stopped immediately before original
`0F22DA`. Native root `14575000`, PDPT `14576000` and PD `1460E000`
belong to the observed native pool `[14550000,16581000)`.
Separate laboratory table RAM is `[260000,2A0000)`, checked for usable
RAM, exclusive ownership and zero physical preimages; it has no initial
virtual alias. No change is made to the EFI input of the reference run.

B adds PD[5] -> PT `260000`, PTE[164] = `10894001`. It proves the new
instruction translation and natural CR3 write. Before executing the next
instruction, its data operand at `FFFFFFFF84445EEC` is independently
diagnosed as absent. B does not claim that instruction retired.

C adds exactly these eight 4 KiB leaves, each backed by the original
loader allocation, with supervisor permissions:

| Virtual page | Physical page | Permissions | Role |
| --- | --- | --- | --- |
| `FFFFFFFF80AA4000` | `10894000` | RO, executable | pmap caller |
| `FFFFFFFF84445000` | `14235000` | RW, NX | CPU feature global |
| `FFFFFFFF83630000` | `13420000` | RW, NX | original kernel stack |
| `FFFFFFFF807FA000` | `105EA000` | RO, executable | pending-operation helper |
| `FFFFFFFF83F7D000` | `13D6D000` | RW, NX | original operation queue |
| `FFFFFFFF8050B000` | `102FB000` | RO, executable | native operation dispatcher |
| `FFFFFFFF841C0000` | `13FB0000` | RW, NX | native dispatcher globals |
| `FFFFFFFF80DC2000` | `10BB2000` | RO, executable | platform-call wrapper |

PT pages are `260000..267000`; eight existing zero PDE slots and eight
zero PTE slots change. Every valid native entry is preserved. The runner
records each qtest physical write, checks readback and verifies that
injection changed no CPU register. After CR3, each retired instruction's
fetch and data permissions are walked against the active native root.
Only hardware A/D additions on entries used by retired accesses are
accepted in final physical snapshots.

The SMAP audit admits only demonstrated supervisor translations without
masking CR4. User translations and unmodeled PKU/PKS remain rejected.
MFENCE and CPL0 WBINVD execute in QEMU, with architectural register
effects checked. This does not claim physical cache-content verification.

## Runtime frontier and count scope

C executes `FFFFFFFF80AA44AF` naturally and verifies 58 original
instructions after the CR3 write. Original CR4 becomes `2006A0` (SMAP
enabled). Execution enters helpers `807FA780`, `8050B570`, `80DC24D0`.
No additional helper return or native page-table construction after the
switch is claimed. Pmap `80AA3480` has not returned; main initialization,
SYSINIT dispatch and Sony userspace have not completed.

The stop is before `VMMCALL` at `FFFFFFFF80DC24DF`, bytes `0F01D9`:
EAX=`14`, EBX=`1`, RCX=`14550000`, RDX=`020A0000`, EFER=`D01`
(SVME clear). This requests an unverified platform service. The local
QEMU translator/helper would raise #UD in this context; that exception
was not executed. No service result, device response or success was
fabricated. This is a missing platform contract, not a demonstrated
QEMU implementation defect.

The final C run verifies **72,372 original instructions in one run**,
including the prefix and metadata loop via RSP and large REP stores via
full physical snapshots. The intervening native construction batch is
captured through endpoints/RAM deltas and excluded from that count.
Thus 72,372 is an independently checked subset of one execution, not
a contiguous full replay or the total original retirement count.
The previous **72,356** contiguous independently verified milestone is
preserved. Mixed events and counts from other runs are never added.

## Reproduction and evidence

Run from this worktree, with a fresh output directory each time:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/H-native-cr3-observation.json `
  --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 `
  --output evidence/native-cr3-kernel-map-lab/reproduce-A --max-steps 500 --timeout 180

python scripts/run-mpbs-lab.py --execute `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/native-cr3-kernel-map-lab.json `
  --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 `
  --output evidence/native-cr3-kernel-map-lab/reproduce-B --max-steps 500 --timeout 180

python scripts/run-mpbs-lab.py --execute `
  --profile configs/mpbs-lab/C-selector20.json `
  --pmap-profile configs/pmap-lab/native-cr3-kernel-map-continuity-lab.json `
  --output evidence/native-cr3-kernel-map-lab/reproduce-C --max-steps 80000 --timeout 300
```

Reviewed comparisons are `A-reference-live`, `B-final`, `C-final`.
Every intermediate run, including observer failures, is retained locally.
Compressed logs, source snapshots, per-write manifests, independent
replay proofs and capture indexes identify the raw runs. Original Sony
bytes remain in the existing binaries and local physical snapshots.
No QEMU rebuild, dependency installation or push is required.
