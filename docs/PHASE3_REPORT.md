# Phase 3: boot research results

Continues local commit `613b0e8` on `experimental/phase3-boot`. No Sony kernel,
system services, applications or games were executed. No real PS5 graphics
commands were interpreted. This is a more reproducible research environment,
not a completed or hardware-accurate PS5 machine.

The branch contains the implementation, reports and text/JSON evidence. Identify
the delivery commit with `git log -1 --format=%H -- docs/PHASE3_REPORT.md`.
The exact commit hash is also supplied in the delivery message; it cannot be
embedded inside the same commit's contents without changing that hash.

## Understood requirements

The pinned reference's relocation, high KVA/DMAP, entry address, parameter page,
preload metadata and handoff stack are documented. Static review distinguishes
676 runtime patch records from 7,621 on-disk diff fragments. The
[comparison](REFERENCE_COMPARISON.md) classifies CPU/MSR, mapping, interrupts,
loader, hardware, missing PS5 devices and proprietary interfaces, and marks the
scope of every replacement prospect.

The initial 1 GiB reference DMAP does not cover Titania at physical `0xc1010100`.
Our source-built payload reproduces the exact missing-map page fault and then
succeeds through the extended alias. Thus mapping and device existence can now
be investigated independently. Original kernel pmap/tty behavior is unverified.

## Implemented and measured

- Manifest-bound image inspection, SHA-256/size/provenance checks, container and
  structural ELF rejection, private reverified snapshots and bounded runs.
- Configurable CPU models/count and memory layout, own Multiboot/long-mode
  loader, independently named handoff ABI and reference-derived addresses.
- Ordered initialization milestones, COM1/debugcon/Titania agreement, targeted
  MMIO events, QEMU CPU frames, #GP/#PF/#UD records, timeout register snapshots
  and normalized failure fingerprints. Silence cannot satisfy completion.
- Opt-in TCG TSC MSR reads/writes coherent with RDTSC, plus unknown-MSR fallback
  #GP and logging. The significant missing CPU behavior was chosen from pinned
  QEMU code and standard AMD documentation, without guessing PS5 registers.
- Transport-independent GPU memory wire decoding with bounded views, sequence
  replay rejection, owned/generation-bound resources, explicit completion
  dependencies and Vulkan error propagation. Existing Vulkan code is preserved.
- XInput implementation preserved; offline regression coverage passed. No new
  physical-controller test or Bluetooth reconnection was requested/performed.

The first TSC run failed inside QEMU with `Bad icount read`. Adding translator
I/O boundaries around RDMSR/WRMSR fixed it while retaining deterministic icount.
The initial failure, corrected build and subsequent runtime evidence are saved.

## Which patches could become unnecessary

Standard CPU MSRs, correct address mappings, real UART/device behavior and
correct interrupt routing are candidates for replacing hardware bypasses.
FS/GS patches also need a correct loader/per-CPU state; a device model cannot
repair arbitrary live-state residue. Forced memory profiles and stale lists
require a valid initialization contract. Thread-creation/allocator/CFI stubs
disable functionality and are not hardware emulation.

**No original-kernel patch retirement has been verified.** In particular, the
two reported TSC read sites are not patched by either audited patch range set;
the new TSC behavior does not retire two existing patches. Titania's direct
DMAP success does not establish the original high-level console/locking path.
Future patch removal needs an authorized-image A/B test with original-byte checks.

## Exact blockers

1. No validated usable kernel/loader pair for original execution. The retail
   13.60 PUP remains protected. A local compressed live-capture archive describes
   a different 103,546,880-byte layout and 688 missing zero-filled data pages;
   those metadata claims have not been independently verified. It was not
   decompressed, imported, modified or executed. It does not meet the audited
   65,224,704-byte raw contract. Nothing was silently reconstructed or patched.
2. The reference derives initialization state from live memory. Exact original
   cold-entry parameters, preload/per-CPU state, memory reservations and ACPI
   contract still need evidence. Our lab ABI does not supply them.
3. PS5 CPUID, implementation-specific MSR/debug facilities and VMMCALL services
   remain incomplete. Strict mode exposes unknown fallbacks; it does not invent
   support or validate all reserved bits. TSC frequency, SMP skew, migration,
   nested SVM and hardware acceleration have not been validated.
4. SoC bridges, full Titania RX/IRQ/FIFO, PSP/ICC/CCP, security, storage/IOMMU
   interfaces and original interrupt routing lack sufficient validated behavior.
   PCI IDs or forced mailbox ready bits would not implement those devices.
5. The GPU interface has no QEMU transport, AMD/PS5 packet interpreter, shader
   translator or presentation pipeline. A native Vulkan transfer proves only
   host memory/synchronization/resource handling.

## Validation

Reproduce with `.\scripts\test-phase3.ps1`. The full log and hashes are in
`evidence/phase3` (`evidence/phase3/manifest.json`, excluded local research artifact); generated guest binaries,
third-party executables, firmware and research archives are excluded from Git.

| Check | Result / evidence meaning |
| --- | --- |
| Existing plus new Python/qtest regressions | 53 passed, no skips; includes all original 45 |
| Existing CPU/Titania/IOAPIC guests | Three positive cases pass; both device-removal cases fail explicitly as expected |
| Own full-DMAP payload, EPYC and EPYC-Rome | Both complete with coherent TSC, GS alias, matching independent output and actual UART MMIO |
| DMAP shortened / UART page readonly | #PF(14), error 0 at `ffff8e77c101010c`; #PF error 3 at `ffff8e77c1010104` |
| Unknown RDMSR and WRMSR | Both #GP(13), error 0, RCX `deadbeef` |
| Previous zero-return TSC behavior | Explicit `tsc-contract` failure, no false completion |
| Invalid instruction / deliberate halt | #UD(6) captured; timeout captures CPU registers |
| Repeated shortened-map failure | Same normalized fault fingerprint |
| Existing native Vulkan backend | All 171 checks pass on NVIDIA GeForce RTX 5060 Ti; original probe also passes |
| GPU wire interface | 27 checks pass, real 4 KiB round trip, zero live resources before backend destruction |
| Preserved stable binary | Original suite and guest controls pass; SHA-256 matches the pre-experiment binary |
| Original Sony kernel / PS5 rendering | Not executed / not verified |

The boot suite has nine distinct expectations plus one repeated failure. Expected
fault/timeout cases are diagnostic tests, not successful kernel boots. Test counts
are recorded for regression accountability; the compatibility gain is the
reproducible mapping/CPU experiment and actionable first-fault evidence.

Stable `main` remains at `613b0e8`; its binary is preserved locally as documented
in [BOOT_HARNESS.md](BOOT_HARNESS.md). The experimental binary and all input/run
hashes are recorded in the evidence manifest. No remote push was performed.
