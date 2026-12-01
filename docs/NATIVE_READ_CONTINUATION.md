# Native Sony read and validated loader continuity

Base: `498d6db04b1d717db4bb04d432fba1c4a9fcebcd`, branch `experimental/boot-continuation`.

The original instruction at `FFFFFFFF80C6096F` is `mov rax,qword ptr [rip+0251829Ah]`, addressing `FFFFFFFF83178C10`. It reads initialized file-backed data in ELF PT_LOAD 4, not its BSS tail. The original bytes are `01 00 00 00 00 00 00 00`. Staging and the loader translation agree on PA `12F68C10`. Sony next stores the loaded scalar into `[RBX+10h]` in an object it is initializing; RBX at the read is `FFFFFFFF83D472C8`. No original symbol name or undocumented meaning is assigned to the scalar. The captured register and stack-pointer values are in `verified-read.json`.

The prior native walk had a missing leaf PTE. This was an incomplete experimental continuity profile, not a dynamic allocation or invalid-pointer dependency. Repeated subsequent holes shared this cause. The existing `plan_extension` now restores the original loader's declared ELF footprint when `--sony-tmr-hle-continue` is enabled. It does not create mappings for other allocations or MMIO.

Before mutation, each segment must fit the recorded original-kernel physical reservation. Each page is checked against the loader walk and staging formula. Existing native valid mappings must agree in physical address and supervisor/RW/NX permissions; conflicts fail without overwriting entries. The existing allocator uses only its reserved zero table arena, and edits require zero preimages. Complete physical PT_LOAD snapshots are compared against original file bytes, loader zero-fill, and recorded native writes through the existing `expected_segment` implementation. The independent RSP verifier repeats these checks. No RAM is newly allocated and no ELF, payload or ownership is changed. This is experimental loader continuity, not a claim of authentic Sony paging policy.

The footprint contains 17,610 4-KiB pages. Existing mappings are preserved; the capture records 17,646 zero-entry additions including table links. Diagnostic overlays now use read-only memoryviews to avoid repeatedly copying large unchanged pools. A regression checks that these views cannot mutate the original backing.

Actual QEMU single-step evidence: the requested instruction loaded RAX=1 and advanced natively to `FFFFFFFF80C60976`; no RSP register update occurs at this read. TMR ID 1/6 and pmap return remain independently verified. The final suffix contains 1,708 verified Sony instructions, 173 beyond the previous 1,535. Its final continuous span after the last HLE event is 1,424 instructions. The historical continuous record stays 72,356; separate spans, inferred prefix and accelerated events are not added to it.

The next real blocker is Titania UART initialization. Last retired RIP is `FFFFFFFF806F0ECB`; stopped before `FFFFFFFF806F0ECF`, `and dword ptr [rax+8],0xfffffe00`. VA `FFFFAFE1C1010108` already has a native supervisor RW/NX translation to PA `C1010108` through a 2-MiB leaf. The memory/effect model refuses this MMIO access before execution. The existing QEMU Titania device supports TX at +4 and busy status at +0xC; +8 explicitly returns an unsupported-read sentinel and ignores writes. No new RAM mapping or fabricated successful register value was supplied. No guest exception executed. SYSINIT was not reached.

There were three QEMU launches: an initial slow planning attempt was explicitly aborted after a faster replacement had passed replay; two completed captures independently verify the same 1,708-instruction suffix and UART boundary. The aborted attempt earns no execution credit. All existing artifacts remain on disk.

Reproduction, using a fresh output path:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-tmr-hle-continue --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 --output runs/native-read-reproduction --max-steps 25000 --timeout 300
```

Evidence: `evidence/native-read-continuation/` contains the verified read, original data-page preimage, both translation walks, complete final registers, compressed raw RSP/QMP/report, source snapshot and independent replay. Full physical segment preimages remain at the recorded raw run path. Final regression: 545/545 with QEMU enabled, 20/20 focused paging tests.
