# Reference repository and boot investigation

Phase 10 inventory update: a local untracked `wp3_boot/kernel_raw.bin` is now
present and hash-bound in [PHASE10_REPORT.md](PHASE10_REPORT.md). Its permitted
use and complete reconstruction/cold-entry provenance remain unverified; it
was not executed. Statements about absence below describe the earlier pinned
tree/audit. The local edited run script and historical log are preserved.

Audited revision: `429fe62d1f611f09a925354ab17f5ef65e1786bd` of
[R0nov4/ps5-kernel-qemu](https://github.com/R0nov4/ps5-kernel-qemu).
The source checkout is preserved under `third_party/ps5-kernel-qemu` and ignored
by the laboratory Git repository. `evidence/reference-audit.json` records the
SHA-256 and length of every tracked file, parsed patch records, and exact log
line references. No reference script or prebuilt executable was run.

## Audited inputs and launch behavior

- `run.sh` uses `-M pc -cpu EPYC -m 2G -smp 8`, a prebuilt Multiboot trampoline
  and `kernel_raw.bin` as initrd, with firmware from its `bios/` directory.
  Kernel characters are redirected to port `0x402`; standard serial is null.
  Stderr is suppressed. Existing `serial.log` is removed. Quiet output causes
  termination after 45 seconds; silence is not a successful boot criterion.
- Missing kernel invokes `fetch_and_build.sh`. That script downloads a kernel
  dump, follows a Git LFS fallback and calls `build_kernel.py`. We did not run
  that chain and did not fetch the Sony kernel.
- `build_kernel.py` checks an input MD5 and applies a compressed Python-literal
  binary diff. Static `ast.literal_eval` decoding found **7,621 records writing
  66,083 bytes**, in addition to runtime trampoline patches. These are diff
  fragments, not 7,621 independent semantic compatibility changes.
- The older cumulative patcher uses `eval`, writes the file before its final
  digest assertion, and does not enforce its declared pristine input digest.
  It is unsuitable as our automatic input preparation path.
- `trampoline.elf` is tracked; `kernel_raw.bin` is absent. Presence of a loader
  does not provide the missing kernel or prove provenance of executable bytes.

The builder expects 65,224,704 bytes. Its declared base/target MD5 values are
`ca43f306298bab963974f2c2b028f4b8` and
`520808c90b58241f454baeae0db0c8cc`; these are source assertions, not hashes of a
kernel present here. Our evidence uses SHA-256. Another cumulative script uses
a different reconstructed-ELF starting digest, so the two bases cannot be
interchanged without verifying the full reconstruction chain.

## Loader, mappings and original behavior

The loader copies the image to physical `0x1e3f0000..0x22224000`, prepares
parameters at `0x9b000`, metadata at `0x22224000`, sets initial page tables and
jumps to `0xffffffff9e642a90`. Page tables initially cover a 1 GiB physical
window and live-derived high kernel/DMAP aliases. The source also corrupts ACPI
RSDP signatures in scan ranges; meanwhile the historical log prints an ACPI APIC
table. Runtime behavior of that exact combination is not independently verified.

`patches.inc` declares and parses as **676** old/new byte records. A simple
annotation triage counts 558 hardware/hypervisor substitutions, 113 loader/init
assumptions, 1 live-state/memory item and 4 disabled/substituted-functionality
items. These categories are hints for the trampoline table only; many later
memory/disabled-function changes live in the on-disk diff and are not reflected
in those counts. Full semantic classification of every revision is unfinished.

Representative reviewed changes:

| Source | Purpose | Compatibility consequence |
| --- | --- | --- |
| `patches.inc`, vmmcall/MSR records | Missing hypervisor/hardware interfaces | Replaces original CPU-facing behavior; cannot infer real services |
| `putc->debugcon`, offset `0x349bc0` | Missing Titania UART | Bypasses tty/mutex/softc path; candidate for model replacement |
| `wp21_patch_g18_socpci.py` | Missing AMD SoC PCI bridge | Changes missing bridge panic into ENOMEM; does not emulate a bridge |
| `wp21_patch_g28_apicvector.py` | Interrupt initialization bookkeeping | NOPs allocation-failure branch and leaves IRQ unwired; not proof of IRQ operation |
| `wp21_patch_g27_cpupstate.py` | Wild table index/memory safety | Returns exhaustion for a live-state-derived invalid index |
| `wp29_patch_g51.py` | Live-state list corruption/init assumptions | Clears a prelinked domains head to prevent a circular list |
| `wp31_build_from_wp29.py`, G54 | Timecounter-list residue | Clears a list head to avoid self-insertion cycle |
| G49/G50 and earlier patch families | Disabled/guarded paths and synthetic endpoint | Guard allocation failures and install a deliberate park path |

The supplied README's description of an unmodified kernel is inconsistent with
the patching required by its own source. The distinction matters for this
project's hardware-level objective; we retain original code when possible.

## What the historical log supports

The supplied `serial.log` has 1,436 lines. This is historical text, not a locally
reproduced execution. It contains trampoline entry, a Sony banner, memory-profile
printing, CPU/APIC enumeration, device/module registration, timecounter and
network initialization messages. It also contains module ENOMEM failures,
failed LAPIC calibration, failed `kthread_add`, failed buffer-daemon startup,
`cdinit_proc kproc_create fail.`, and finally
`sx_slock(allproc): SceSwapper has nonsleeping lock`.

| Stage | Evidence assessment |
| --- | --- |
| Original cold entry/banner | Reported by historical log; not reproduced locally |
| Memory management | Constants, sanitization and allocator substitutions exist; stable original VM unproven |
| SMP discovery | Enumeration text exists; functioning original AP scheduler/threads unproven |
| Device configuration milestone | Printed despite explicit failed/skipped device modules |
| Timer registration | Printed alongside calibration failures and forced assumptions |
| Scheduler/thread creation | Explicit failures; no verified real thread creation |
| System process/services/filesystem root | No demonstrated init process or system-service startup |
| Full boot or applications | Not demonstrated |

The end-of-log lock message is the **reported frontier**, not an independently
reproduced earliest CPU fault. Without the kernel we cannot identify the
earliest reproducible Sony-kernel failure. The earliest synthetic failure here
was a too-narrow IOAPIC version assertion; actual MMIO readback was `0x20`, which
QEMU's source supports alongside `0x11`. The corrected synthetic probe passes.

## First hardware patch replacement experiment

The new device models only the observed Titania TX path at physical
`0xc1010100`. `make-uart-variant.py` copies loader sources into
`build/uart-variant`, removes exactly the high-level console replacement at
offset `0x349bc0`, decrements the patch count to 675 and verifies every other
record's bytes remain unchanged. It does not modify the reference or kernel.

This **source-only variant** is preparation for an A/B boot, not a proven
patch retirement. A reviewed ELF32 build and authorized kernel are required.
The original low-level pointer is reported as `0xffff8e77c1010100`. The original
trampoline's 1 GiB DMAP setup does not cover that physical address; later guest
mapping must be observed or corrected through the loader contract. Physical
`0xc1010100` is also above a 2 GiB VM's RAM, contrary to one reference comment.
Remaining null-putc redirections, console muting, live locks and backend errors
must be accounted for before claiming the original console path works.

## Iteration 002: retail PUP and interrupt prerequisites

The user supplied a local 1,247,471,104-byte retail **Update PUP 13.60.00**. Its
complete SHA-256 and length match archived Sony image metadata. Read-only
inspection parsed one SLB2 entry at `0x400` and the nested PUP's 16-byte prefix;
the extended header/segment table is protected. Whole-file signature scanning
found no ELF/SCE image. The PUP is preserved unchanged and excluded from Git.
See `FIRMWARE_ANALYSIS.md` for measured fields, source provenance and limits.

This supplies an identified retail archive, not the reference's 65,224,704-byte
live/reconstructed kernel. No reference kernel-download script was run and no
PUP bytes were passed to QEMU. The original-kernel A/B experiment remains blocked
by the unavailable usable image and loader contract, rather than by absence of
any firmware archive.

Independent progress now verifies a standard interrupt prerequisite: the new
synthetic timer asserts ISA IRQ 10, QEMU routes it to the IOAPIC, and our guest
receives vector `0x41`. The guest first keeps the redirection masked and observes
pending status without ISR delivery; unmasking delivers it. The ISR clears the
source before LAPIC EOI, a second timer expiration is delivered, and the guest
checks remote-IRR is clear. Both deliveries are required in the CPU trace.
Removing the source device produces an explicit expected guest failure.

These are synthetic PC interrupt results. They do not repair the reference's
guest vector-allocation tables, demonstrate Sony scheduler execution, or reveal
the Titania interrupt interface. No new kernel binary patch was added.

## Phase 3 continuation

The new [reference comparison](REFERENCE_COMPARISON.md) separates hardware
substitution from loader/live-state reconstruction, joins reported MSR sites to
patch ranges, and verifies the initial DMAP gap with our own payload. The
[boot harness](BOOT_HARNESS.md) documents manifests, original inputs and fault
evidence. These additions supersede any suggestion below that no local archive
exists: a partial live-capture archive is present, but it is not a validated
usable image for the reference contract. No Sony code was executed.
