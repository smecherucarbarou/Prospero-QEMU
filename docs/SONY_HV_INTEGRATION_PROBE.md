# Sony HV observation bridge

`run-mpbs-lab.py --sony-hv-integration-probe` enables a read-only bridge at
`FFFFFFFF80DC24DF`, opcode `0F01D9`, selector `0x14`. Default is off; existing
profiles and QEMU are unchanged. It reuses the Sony VMMCALL observer and the
existing HV dispatcher's registry discovery. It never calls the lab execution
ABI with Sony registers or manufactures an SVM exit.

`sony-hv-integration.json` records original registers/CR3, exact call matching,
argument backing ownership and gaps, and the future 32-byte descriptor storage
derived from a proven caller frame. Its captured bytes are **not** an initialized
descriptor. `vmmcall-observation.json` retains the existing physical argument
samples, hashes and paging walks. Ownership gaps remain unread; no lab-guest
permission is granted to Sony memory.

The result is explicitly unsupported and non-resumable. The original instruction
is not attempted, RIP is not advanced and no return value is injected. With the
observed SVME-clear state, #UD remains the expected architecture behavior; this
probe does not execute exception delivery. No VMEXIT is claimed for this run.

Missing: authentic `0x14/0x15` service semantics and side effects, mailbox command
`0x75` completion, PSP/TMR ownership/authorization/cache/NPT/IOMMU behavior, and a
native SVM host environment. Existing lab memory/result/state abstractions can
support a future separately validated backend; the lab descriptor fill service
does not satisfy these requirements.

One bounded reproduction:

```powershell
$env:PYTHONPATH='<venv>/Lib/site-packages'
python scripts/run-mpbs-lab.py --execute --sony-hv-integration-probe --profile configs/mpbs-lab/C-selector20.json --pmap-profile configs/pmap-lab/native-cr3-kernel-map-continuity-lab.json --output evidence/sony-hv-integration/live-01 --max-steps 80000 --timeout 300
```

Use a new output directory. Original large captures stay locally preserved;
the integration JSON and independent verification result are committed.
