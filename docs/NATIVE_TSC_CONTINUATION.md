# Native TSC continuation after Sony CPUID HLE

The recovered CPUID/IMUL implementation and its passing preserved replay were committed first as `62faf4153ab01d0f85dfc233b757c012cbe0d4a9`. That capture contains 239,397 individually verified original instructions and stops before RDTSC at `FFFFFFFF806BC634`, CR3 `14564000`. One-operand signed IMUL was natively executed and independently verified. The historical 499,626-instruction consecutive record remains separate.

The next change is verification support for native RDTSC, not a clock or kernel patch. `scripts/build-sony-tsc-receipt.py` incrementally links a separate `qemu-system-x86_64-sony-tsc.exe`, retaining hashes of stock, Titania and CPUID executables. A copied existing TCG helper emits its actual timestamp sample and RIP after the established `cpu_get_tsc + tsc_offset + ps5lab_tsc_offset` calculation and before the unchanged register writes. Logging requires the existing default-off experimental Sony CPU property. No timestamp or guest register is supplied by the host.

`--native-tsc-receipts` is restricted to the existing measured 16-GiB Sony CPUID/TMR/Titania profile. Live preflight validates privilege and non-SVM context without guessing the external timestamp. QEMU executes the original RDTSC instruction. Its unique receipt must lie between that RSP step's trace boundaries and match its RIP. The effect checker then verifies EDX:EAX from that sampled value, zero-extension into RDX/RAX, flags, unchanged registers and native RIP advancement. Independent replay requires a separate receipt for every RDTSC and checks its exact bytes against the saved trace. Missing samples, stale RIPs and unsupported privilege contexts remain errors. No HLE credit is assigned to timestamp reads.

Fresh CPU and RAM captures bind the new diagnostic executable to the same measured E820 and CPUID data. The separate source, binary receipt, physical snapshots, RSP/QMP capture and actual UART file are retained in evidence and the recorded run directories.

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-tmr-hle-continue --titania-uart-compat --native-init-scan-batch --sony-cpuid-hle-continue --native-tsc-receipts --ram-profile-dir runs/native-tsc-profiles --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-tmr-continuation-lab.json --output runs/native-tsc-fresh --max-steps 400000 --timeout 2400
```

Final frontier, counts, regression and replay receipts: `evidence/native-tsc-continuation/result.json`. Original Sony bytes, HLE substitutions, instrumented batch events and individually verified instructions are accounted for separately.

The first TSC-enabled run passed independent replay: 243,670 individually verified Sony instructions, 10,352,421 separate batch events, four TMR and one CPUID HLE interventions. Native RDTSC at `806BC634` sampled `2A9A9590`; `80DCAA77` sampled `2A9A9617`. The original register results match both receipts. Last retired RIP `FFFFFFFF80DCAE80`; next `FFFFFFFF80DCAE83`, CR3 `14564000`. The new dependency is a 32-bit MMIO write to VA `FFFFAFE1E04F7000`, translated by native paging to PA `E04F7000`, in the PCI hole. No guest exception was executed. SYSINIT was not reached and UART is empty. Regression: 569/569, focused instruction effects 22/22.
