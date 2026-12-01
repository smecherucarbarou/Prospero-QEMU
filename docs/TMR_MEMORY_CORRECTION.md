# TMR memory and continuation mapping experiment

The new opt-in profile is
`configs/pmap-lab/native-cr3-tmr-continuation-lab.json`. It adds two original
ELF code pages to the existing native CR3 extension and captures the ID 1
alignment tail at kernel entry and at the VMMCALL stop. The reference
continuity profile retains its historical mapping set.

## Memory finding

The metadata allocation begins at PA `16581000`. At the captured metadata
loop endpoint, RSI is `60930` and RDI is `FFFFAFE1165E1930`. This matches
`2031 * 48` bytes for the first pool's page records. The existing lab
allocation ends at the next 4 KiB boundary, `165E2000`. Original instructions
at `80AA37D4..80AA37F2` compute the 64 KiB boundary used by the TMR request,
`165F0000`. Their execution is inside the captured native batch. Its RAM
endpoint records the request and carries zero independently verified
instruction credit.

The 56 KiB interval `165E2000,165F0000)` therefore covers fourteen pages
after the metadata allocation. The separate `6D0` bytes between the metadata
byte end and `165E2000` are already covered by the existing allocation.

For each of the fourteen pages, the new physical snapshots establish zero
bytes at entry and at the final stop. E820 classifies the whole interval as
usable RAM and the supplied EFI map describes conventional memory, type 7.
The loader's known physical reservations, original ELF footprint, stack and
synthetic allocations have no overlap with these pages.

The active paging census contains 149 table pages and 39,163 leaves. The
fourteen pages are outside the table-page set and have two native 2 MiB
aliases, in the direct map and at `FFFFFFFF965E2000..FFFFFFFF965EF000`.
Both aliases permit supervisor reads and writes and have NX set. These
references establish translation coverage. Arbitrary pointers in other data
structures and writes between the two snapshots remain outside this audit.
No recovered loader instruction establishes an intentional policy to leave
this tail unused.

The evidence supports classification as a TMR alignment tail with existing
guest RAM and unassigned laboratory ownership. Sony platform ownership remains
unknown. The allocation ledger retains that classification.
[Per-page proof (`evidence/tmr-memory-correction/page-audit.json`, excluded local research artifact)

## Two executable pages

| Target instruction VA | Linked page | Original backing PA | Missing entry before correction |
|---|---|---|---|
| `FFFFFFFF80494140` | `FFFFFFFF80494000` | `10284000` | PTE at `2654A0` |
| `FFFFFFFF804B1928` | `FFFFFFFF804B1000` | `102A1000` | PTE at `265588` |

Both pages are entirely file-backed in PT_LOAD 1, with R-X permissions.
The loader translation and recorded physical placement agree. QMP page
readbacks before correction match the original ELF hashes. Native tables
already expose the same physical code through executable aliases at
`FFFFFFFF90284000` and `FFFFFFFF902A1000`.

The correction fills exactly two additional zero PTEs in the existing
laboratory PT at `265000`, retaining the native aliases. Each new linked
mapping is supervisor-only, read-only and executable. The existing extension
checks every native preimage and rejects conflicts. Qtest write records,
physical table readbacks and final CR3 walks validate the additions.

## Execution and reproduction

Two fresh original-kernel QEMU runs reached `FFFFFFFF80DC24DF`, CR3
`14575000`, with the corrected pages intact. Both stopped before
`VMMCALL 0x14`. Pmap has yet to return, and SYSINIT remains beyond the frontier.
The first required platform effect remains the undocumented ID 1 service
over `[14550000,165F0000)`.

The checkpoint profile uses a passively cross-checked prefix and excludes
metadata and construction batch events from the independently verified
instruction suffix. That suffix contains 131 instructions. The previous
72,356 continuous baseline and separate 72,372 checked subset retain their
original scopes.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-hv-integration-probe --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 --output runs/tmr-reproduce --max-steps 4096 --timeout 180
python -m unittest discover -s tests -p test_native_cr3_lab.py -v
python -m unittest discover -s tests -p test_tmr_pmap_audit.py -v
```

Use a fresh output directory. The full final live capture is retained in
`evidence/tmr-memory-correction/capture.zip`. The archive contains raw RSP
traffic, QMP replies, qtest writes, physical snapshots, original loaded
segments, the launch manifest and the launch-time source snapshot.
The independent verification JSON includes the final memory audit. Its
audit-source hash is recorded separately in `result.json`, covering the
final audit annotations added after execution.
