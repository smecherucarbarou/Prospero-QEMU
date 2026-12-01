# Native Sony memory continuation after pmap

Base: `e5101410bd316c92dba8545c21ed2ac36e665495`, branch `experimental/boot-continuation`.

The blocked original instruction at `FFFFFFFF80CD523A` is `mov dword ptr [rip+038F9698h],ecx`. Its preceding original instructions compute `ECX = ((u32[FFFFFFFF83E44080] & 0x10803) == 0x10000)`. The captured input word is `0x20001000`, so ECX is zero. The global's original symbol name is unavailable; no additional meaning or authentic platform policy is assigned to it.

VA page `FFFFFFFF845CE000` lies in original PT_LOAD 4 (`RW-`), within its zero-filled memory tail beyond `p_filesz`. The existing loader placed this page at PA `143BE000`; the original loader walk and staging formula agree. The missing native PTE was the blocker. No backing allocation, zeroing, descriptor mutation, or kernel initialization repair was needed. The existing native CR3 extension now maps this one page RW/NX, only when Sony TMR continuation is enabled. Its physical 4-KiB preimage was read back before execution and matched the existing memory model. Existing PTE preservation and A/D reconciliation assertions remain intact.

The actual Sony instruction single-stepped to `FFFFFFFF80CD5240`; its 4-byte write read back as `00000000`. The preimage was also zero: this is verified retirement with an idempotent store, not a claim that the bytes changed. See `evidence/native-write-continuation/verified-write.json` and `mapping-proof.json`.

Twelve original-ELF QEMU runs resolved subsequent directly observed missing pages for linker bounds, descriptor reads, the native address validator, a CFI-accepted thunk and its callees. Each added page uses original ELF staging and permissions through the existing backing interface. No new HLE operation, framework, observer, or ownership policy was introduced. TMR ID 1/6 and native pmap return still pass.

Latest independent RSP replay: 1,535 suffix instructions, 94 beyond the previous 1,441. Historical maximum continuous record remains 72,356; these counts are not added. SYSINIT has not been reached.

Last retired RIP: `FFFFFFFF80C6096B`. Next RIP: `FFFFFFFF80C6096F`, CR3 `14575000`. The next original instruction reads 8 bytes from `FFFFFFFF83178C10`; its native PTE is absent. The verifier stopped before execution, with no guest exception executed. This remains a profile translation blocker.

Reproduce from this worktree using a fresh output directory:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-tmr-hle-continue --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 --output runs/native-write-reproduction --max-steps 12000 --timeout 240
```

Full QEMU argv, source snapshots, compressed raw RSP, replay results, individual attempts, exact final registers and regression receipts are preserved under `evidence/native-write-continuation/`. Original raw execution directories remain in `runs/`; historical evidence and the Sony ELF are unchanged.
