# Titania UART continuation and native CPU-state consumers

Base: `4aa8bc0c57c2ff62088609e1bfacfc5166a096f8`, `experimental/boot-continuation`.

The original kernel's `FFFFFFFF806F0ECF` is a 32-bit, non-LOCK `AND [RAX+8],0xFFFFFE00`. The native page tables already translate its address to device PA `C1010108`. Sony later reads and writes the same offset, executes stack-based LOCK barriers, then discards an RX/data read at +0 before returning. The TX path polls busy bit 0x800 at +0xC and writes a 32-bit value at +4.

The original source model and [firsthand UART tooling](https://github.com/symbrkrs/ps5-uart/blob/main/bin_blobs/uart_shell.cpp) support the UART register-bank layout and TX/RX placement, but do not establish a complete +8 register specification or reset value. No authentic bit meanings, baud controls, IRQs or undocumented side effects are claimed.

`x-sony-init-compat=on` adds only a retained 32-bit +8 latch and a side-effect-free empty-RX read at +0. Default is OFF. Its explicit experimental seed is 0xFFFFFFFF, inherited from the old unsupported-read sentinel, not an authenticated reset. The guest performs all masking itself. The latch does not pretend to implement baud/IRQ/FIFO effects. Existing TX/status behavior, unsupported-offset logging, width/alignment restrictions, reset and migration rejection remain intact. The non-LOCK RMW executes as ordinary QEMU MMIO read/write callbacks on the single vCPU; no hardware bus atomicity is claimed.

The existing boot runner's `--titania-uart-compat` requires `--sony-tmr-hle-continue` and a separately built, hash-bound QEMU receipt. Its memory capability admits only the observed alias, aligned 32-bit offsets and supported directions; +4 stays write-only. Native translation is checked for every access. TX writes are verified from the actual QEMU device trace between step boundaries, not a fabricated register readback. The complete UART file must equal the bytes from verified native TX instructions. Debugger MMIO observations also appear in the trace and are not counted as guest instructions.

The lab TX delay is 1 virtual nanosecond for this profile; it is not a measured baud rate. It lets the existing backend drain between the driver's native calls. The core device's default delay and behavior remain unchanged. The UART stream contains only bytes emitted by Sony code, including original CRLF.

The previously unhandled `WRMSR 0x1D9` is at `FFFFFFFF80BCA05F`, with EDX:EAX=1. Existing opt-in AMD LBR already implements this write and rejects controls outside 0x3D. The checker now uses that exact supported contract and requires a measured QEMU readback. A copied CPU diagnostic source exposes the existing DEBUGCTL/LBR fields through HMP; it changes no CPU/MSR behavior. Later native RDMSR 1DD/1DE reads use fresh actual QEMU measurements rather than assumed zeros. QMP records authenticate these inputs in independent replay.

Directly encountered standard ISA consumers were added to the existing x86 checker: BMI2 SHLX/SHRX/SARX, register BT/BTR/BTS/BTC, PUSHFQ, ring-zero CLI, measured debug-register reads, and measured SGDT/SIDT/SLDT/STR stores. No instruction is skipped or returned from synthetically. General-detect, unsupported privilege contexts, unmeasured inputs and unsupported memory bit-string forms remain stops. These changes let the native kernel save its CPU context and continue its initialization path.

Result: 21,517 independently verified suffix instructions. The final continuous span after the last HLE event is 21,233. Historical continuous record remains 72,356. The inferred 31,041-instruction prefix and 5,853,905 batch events cannot be converted into a verified total retired-instruction count; the mixed total 5,906,463 is explicitly not such a count. Existing four TMR HLE events receive zero native credit. TMR IDs 1/6, pmap return and the original ELF read remain verified. SYSINIT was not entered.

The kernel emitted 57 real UART bytes:

```text
panic: Failed to allocate application memory
cpuid = 0
```

The first native boot failure precedes the final stop. Caller `80BCEDAE` invokes `80BC8B30` with RDX=0x100000000 and RCX=0x32D600000. The native range allocator returns zero, and `80BCEDB6` branches to the panic path. The current measured QEMU profile has 512 MiB and no usable RAM above 4 GiB, so it cannot satisfy this request. This is a limit of the current synthetic memory profile, not proof that Sony's request is invalid.

Last retired RIP: `FFFFFFFF80C00DC4`. Next RIP: `FFFFFFFF80C00DCB`, CR3 `14575000`. The last instruction loads zero from `FFFFFFFF844A7020`; the next attempts `mov [rax+1088h],rdi`. The memory verifier stops before this 8-byte write to 0x1088 in panic handling. No page was fabricated and no guest exception executed. A profile/handoff repair for the earlier allocation must precede meaningful progress toward SYSINIT; mapping the low address would mask the failure.

Rebuild and reproduce, using a fresh output:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/build-titania-compat.py
python scripts/run-mpbs-lab.py --execute --sony-tmr-hle-continue --titania-uart-compat --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --fast-prefix-reference evidence/mpbs-runtime-lab/confirmed/C-selector20 --output runs/titania-reproduction --max-steps 25000 --timeout 300
```

The incremental build compiles separate device/diagnostic objects and links a separate executable using existing reviewed objects. Stock QEMU and the original Sony ELF retain their hashes. Earlier Titania variants are preserved. The baseline CPU profile remains tied to stock QEMU; the explicit variant receipt and live prefix comparison document the variant rather than relabeling the stock suite as a new-binary result.

Primary-run history: 12 original-Sony launches across the interrupted and resumed work, ten completed independently verified captures. Attempt 1 stopped in host prefix observation because trace output was redirected; attempt 5 failed before suffix execution due to a host variable initialization error. Both were corrected and their artifacts preserved. The resumed portion contains nine launches, eight completed captures. Synthetic tests are excluded from these counts.

Evidence is under `evidence/titania-uart-continuation/`: exact MMIO/MSR steps, QMP-authenticated state, raw UART, allocation-failure sequence, translation, compressed RSP/report/trace, source snapshot, build receipts and regression logs. Full raw directories remain in `runs/`. Final full regression is 555/555 with the new QEMU; focused device tests 14/14 and CPU tests 18/18.
