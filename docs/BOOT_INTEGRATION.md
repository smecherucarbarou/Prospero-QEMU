# Boot integration experiments

Phase 10 audits the existing reference as read-only inputs and exercises the
project's actual experimental launcher using exclusively authored code. It
does not start the reference `run.sh`, execute its trampoline/kernel, download
images or reconstruct protected content. See [PHASE10_REPORT.md](PHASE10_REPORT.md).

## Reproduce

```powershell
python scripts/test-boot-integration.py
.\scripts\test-phase10.ps1
python scripts/record-phase10.py
```

The first command performs a fresh reference audit, five bounded original
payload experiments and an A/B of the actual old/current launcher scripts.
`--one` runs only the two TSC-policy experiments. The full driver preserves
all Phase 9 regressions before running these additions. All QEMU processes,
QMP/qtest sockets and GDB connections belong to this harness and use loopback.

The old launcher source is obtained from the project Git object at
`258c522db86a2d8aa751586502f0a5198c53c6cf`. It is our own code, not a script
from the external reference repository. QEMU itself is unchanged from Phase 9.

## Inputs and observation

`guest/integration/kernel.asm` is a new original integer-only payload, loaded
by the unchanged original `guest/boot/loader.asm`. The standard experiments
configure eight EPYC CPUs, 2 GiB RAM, TCG single-thread and the existing PC
firmware. Only the BSP executes this payload; independent two-CPU execution
remains covered by the preserved SMP/privilege tests.

The observer uses GDB hardware breakpoints (`Z1`, not `Z0`) at the Multiboot
loader entry and high payload entry. It reads source bytes and CPU registers,
single-steps the actual first instruction, then compares the bytes again.
It never injects instructions or writes CPU registers/guest code. The two
first instructions are CLI in the loader and NOP in the payload.

At payload entry the observer saves the complete relocated payload using
QMP/HMP `pmemsave`; its SHA-256 must equal the original input's SHA-256. RDI,
RSP, CR3, CR0.PG, EFER.LMA, CS64 and the 64-byte `P5LAB001` handoff are checked
separately. This is the project laboratory ABI, not the reference or Sony ABI.
The payload then installs its exception gates, records CPUID, exercises
FS/GS/KernelGS and SWAPGS, tests TSC writes, and accesses physical Titania TX
through the high DMAP alias. COM1, debugcon and Titania logs are separate.

The five standard experiments are:

| Case | Same-byte comparison | Required outcome |
| --- | --- | --- |
| Legacy CPU selection | Same loader/kernel as corrected CPU case | TSC write ignored, RDMSR zero, RDTSC outside written high word; explicit payload failure |
| Corrected CPU selection | Identical inputs; only tested CPU properties change | TSC coherent, real Titania MMIO TX, original payload completes |
| Legacy unsupported MSR | Same inputs as strict case | `0x1dd` returns zero; payload explicitly fails and records acceptance |
| Strict unsupported MSR | Identical loader/kernel | #GP(0) at exact RDMSR RIP in CPL0; no later UART milestone |
| DMAP 1 GiB | Same kernel as successful 4 GiB case; loader page-table constant differs | #PF(0), exact RIP, CR2 `ffff8e77c101010c`, no physical UART TX |

An expected exception is a passed test expectation, not successful payload
completion. The DMAP result is a mapping dependency, not a QEMU defect. The
unknown-MSR result establishes unsupported behavior; it does not define the
register's original platform semantics. No success value is invented.

## Actual launcher A/B

The retained launcher requires a 65,224,704-byte raw input and ELF32 loader.
To test those actual CLI requirements without proprietary bytes, the harness
assembles the same original payload with explicit zero padding to that size.
It constructs an ELF32 wrapper with a non-loaded Multiboot header and one
PT_LOAD for the unchanged flat loader code. It verifies the ELF structure
before launch. The wrapper contains only our own loader and metadata.

Both script versions receive identical ELF/raw input hashes, eight CPUs,
2 GiB, Titania and a two-second observation limit. The old script selects
plain EPYC, produces an ignored TSC write and no Titania output. The corrected
script calls `kernel_cpu_argument()` to enable the existing strict/coherent
properties and reaches actual Titania TX. Both reports retain
`full_boot_verified: false`; timeout is never promoted to OS boot success.

The corrected script also snapshots both inputs into the private run
directory and rechecks their hashes before starting QEMU. The test changes
an input after verification to confirm that preflight rejects the copy.
It cannot overwrite an existing snapshot or original input.

## External-input record

`scripts/launch-kernel.py` now requires `--input-record` in addition to the
explicit loader/kernel hashes. The record contains `execution_authorized`,
an artifact-specific `permitted_use`, and `artifacts.loader/kernel` entries
with exact `sha256` and nonempty `provenance`. This records an attestation;
it does not independently prove ownership or legal authority. A source audit
must still establish that the loader is permitted and does not bypass access
controls. No affirmative record was created for any proprietary input here.

The only affirmative test record describes code authored in this project.
No external/proprietary experiment was attempted. The reference template is
marked audit-only and records its actual public-source parameter/stack fields,
including `9b000`/`97000`; it does not convert that reconstructed handoff into
a validated original boot contract.

Sources: [Multiboot 0.6.96 machine state and information structure](https://www.gnu.org/software/grub/manual/multiboot/multiboot.html),
[AMD Family 17h OSRR, TSC and segment-base MSRs](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/56255_OSRR.pdf),
the pinned local QEMU source and its versioned overlays, and public reference
source pinned at `429fe62d1f611f09a925354ab17f5ef65e1786bd`.
