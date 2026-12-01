# Native application-memory allocation with measured 16-GiB RAM

Base: `46ef85321052e57a1184b7feaefc0180ce8437f3`; worktree/branch `experimental/boot-continuation`.

The original call at `FFFFFFFF80BCEDAE` invokes `FFFFFFFF80BC8B30` with RDI pointing to the native free-interval array, RSI to its index/count, RDX=`100000000h` and RCX=`32D600000h`. This helper performs fixed placement: a free interval must begin at or below RDX and end at or above RDX+RCX. There is no separate alignment argument. Both supplied values are 2-MiB aligned. It returns the requested physical start in RAX on success, zero otherwise, and adjusts the native interval metadata. The request is 13,014 MiB at PA 4 GiB, ending at `42D600000h`.

The old 512-MiB profile had no RAM covering that interval. Its allocator return was zero, `80BCEDB6` took the branch to `80BCF240`, and Sony printed the application-memory panic. This was a capacity/map contract limitation, not the later null-pointer fault in panic processing.

The new default-off measured profile uses QEMU `-m 16384`. A fresh BIOS/E820/QMP capture reports 16 GiB total, with low RAM below `C0000000h` and high RAM `[100000000h,440000000h)`. The PCI hole is not advertised as usable. EFI now distinguishes total RAM capacity from the highest physical address, because PCI remapping makes the latter exceed the former. High-RAM support requires an explicit experimental profile; ordinary bounded low-RAM checks remain the default. Allocations still require E820 usable backing and nonoverlapping reservations.

The existing loader, original ELF staging, MPBS category hypothesis, TMR backend and Titania model are retained. The new profile uses fresh CPU/RAM receipts and a fresh instruction-by-instruction prefix; the old 512-MiB fast-prefix reference is explicitly prohibited. CPU, kernel and QEMU hashes are bound to the measurements. No original ELF or stock QEMU modification is made.

Original Sony execution returned RAX=`100000000h` to `80BCEDB3`. The native success branch was executed, and no allocator result or pointer was supplied through HLE. The entire allocated range is backed by the captured high-RAM interval and disjoint from the recorded loader/kernel/MPBS reservations. The remaining high tail is `[42D600000h,440000000h)` (298 MiB). The former application-memory panic did not occur.

The native success path exposed backward `memmove` and active-page-table DMAP accesses. STD and bounded, direction-safe backward REP copies were implemented in the existing instruction checker. Overlap in the destructive direction remains unsupported. The existing pmap memory manager now recognizes aliases to its already owned physical buffers, deriving the DMAP base from the existing native allocation records. It checks the real native translation against the exact physical backing. Only previously authorized hardware A/D additions are reconciled; unrelated mutations are rejected. No arbitrary DMAP RAM, heap object or zero-filled page is manufactured. Native INVLPG is executed by QEMU and checked for architectural register effects; internal TLB state is not claimed read back.

The final fresh run independently verified 149,752 original instructions across captured segments, separated by early native pmap batches. After the last TMR HLE event, all steps are single-stepped original instructions: 118,312 consecutive verified instructions, exceeding the prior record of 72,356. The 5,814,073 batch events are excluded from this retired-instruction count; the mixed total is not an authentic retired total. TMR IDs 1/6 and pmap return pass again. The native CR3 is now `14564000h`, derived by Sony from the changed map.

Last retired RIP: `FFFFFFFF80AA5343` (`add rax,1000h`). Next RIP: `FFFFFFFF80AA5349`. The run stopped at the configured 150,000-step bound while the kernel was continuing memory initialization. There is no next guest fault or dependency in this capture. SYSINIT entry at `8074C060` was not observed. UART capture is genuinely empty; no new output or panic bytes were fabricated.

Four original-Sony QEMU executions used the larger configuration: first stopped at STD, second at a paging alias, third at INVLPG, and the final run reached its instruction bound. All four completed independent replay. Two earlier runner invocations failed during profile preparation before launching Sony; their files remain preserved. BIOS/CPU measurement probes are not counted as Sony executions.

To reproduce, first capture RAM and CPU profiles into a fresh directory with existing scripts (the CPU tool requires its ordinary capture before `--with-hypervisor`):

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
$qemu='build/globe-sony-msr/qemu-system-x86_64-titania-lbr.exe'
$cpu='EPYC,x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on,x-ps5lab-amd-lbr=on,x-ps5lab-sony-msr-experiment=on'
python scripts/capture-globe-ram-layout.py --qemu $qemu --cpu $cpu --ram-mib 16384 --output runs/appmem-fresh-profiles
python scripts/capture-globe-cpuid.py --qemu $qemu --cpu $cpu --output runs/appmem-fresh-profiles
python scripts/capture-globe-cpuid.py --with-hypervisor --qemu $qemu --cpu $cpu --output runs/appmem-fresh-profiles
python scripts/run-mpbs-lab.py --execute --sony-tmr-hle-continue --titania-uart-compat --ram-profile-dir runs/appmem-fresh-profiles --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --output runs/appmem-fresh-execution --max-steps 150000 --timeout 1200
```

Evidence: `evidence/appmem-continuation/` contains measured profiles, exact allocator call/return/success branch, compressed raw RSP/QMP/report, source snapshot, empty raw UART and replay receipts. Full raw and physical RAM snapshots remain at the recorded run path. Regression: 559/559 with QEMU, focused EFI 14/14, instruction effects 20/20, pmap 22/22. Defaults and original low-RAM regression behavior are preserved.
