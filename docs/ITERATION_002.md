# Iteration 002 — firmware, interrupt routing, GPU memory and input

Local work completed on **12 November 2026**, continuing commit `32d4e50` in
`<repo>`. The previous reference/source/evidence were preserved. The original
17-test suite was run successfully before changes, then the expanded suite was
rebuilt and run. No Sony kernel or PS5 application was executed.

## Firmware result

The local `firmware/PS5UPDATE.PUP` is **13.60.00 Update**, full label
`26.05-13.60.00.07-00.00.00.0.1`, established by exact measured SHA-256 and length
matching archived Sony `system_pup/image` metadata. Internal version metadata
was not decrypted. The file has 1,247,471,104 bytes and SHA-256:

```text
767a94eac034d33907a6ff57af05bc30ce057258ad1cf4b5ffb75d5e21112561
```

Read-only analysis parsed the SLB2 v3 header/table, one `PS5UPDATE1.PUP` byte
range at `0x400`, and its 16-byte readable prefix. The extended header/segment
table remains protected. A complete bounded scan found no ELF/SCE/ZIP/Zstandard
magic beyond the recognized outer/nested structures. No usable kernel or
executable boot component was recovered. Full SHA-256 before/after and unchanged
length/mtime verify the original was preserved. It is excluded from Git.

See [FIRMWARE_ANALYSIS.md](FIRMWARE_ANALYSIS.md) for exact fields, research-source
pins, metadata trust limits and the difference from the reference's live dump.

## Actual hardware improvement

Added `ps5lab-irq-timer`, a real QEMU QOM/MMIO timer used as an explicitly
synthetic interrupt source. Its laboratory register map is not claimed as PS5
or Titania hardware. The known Titania TX model is preserved unchanged.

The extended TCG guest verifies this complete path:

```text
virtual timer → pending source → ISA IRQ 10 → IOAPIC GSI 10
→ LAPIC vector 0x41 → real guest ISR → source W1C ACK → LAPIC EOI
→ clear remote-IRR → second expiration and delivery
```

Masking first prevents ISR delivery while source pending is visible. Unmasking
delivers the pending level. Both deliveries are required in QEMU's CPU trace;
the latest positive run contains vector `0x40` once and `0x41` twice, zero
exception transitions and zero device diagnostics. Removing the device produces
the expected explicit guest failure. Direct qtest cases verify deadline,
masking/latching, ACK/deassertion, rearm, reset, cancellation and invalid access.

The harness now rejects positive runs with any recorded exception transition or
device-error diagnostic. Negative controls remain separately classified as
expected failures. This does not repair Sony's kernel vector tables or prove
its scheduler/device initialization.

## GPU progress

Implemented a standalone **real Vulkan memory backend** behind `backend.h`:
device-local resources, persistent coherent staging, bounded transfers, explicit
barriers, fence completion, allocation budget, handle generations, mapping
invalidation and resource release. Unknown completion tokens, stale handles,
overlap, invalid ranges and exhausted budgets are rejected.

On RTX 5060 Ti the backend passed **171 native assertions**, including verified
135,228-byte aggregate uploads, 266,232-byte aggregate readbacks, partial updates
and 32 allocation/release cycles. Peak charged buffer allocation was 135,168
bytes under an 8 MiB test budget; no resource remained live before destruction.
That budget excludes driver-internal overhead and is not a total VRAM/RAM cap.
The original standalone 4 KiB Vulkan probe also passed again.

No AMD packet decoder, shader translator, emulated PS5 GPU registers or guest GPU
bridge is implemented. The backend is synchronous/single-caller; timeout and
device-loss recovery have documented untested limits. See [GPU_MEMORY.md](GPU_MEMORY.md).

## Xbox One S integration and physical evidence

Implemented a modular Windows XInput backend and canonical state/event layer:
all documented gamepad buttons, radial stick deadzones, symmetric signed axes,
independent triggers, D-pad, packet wrap, connection/disconnection events and
neutral/release behavior on disconnect. Eleven input tests use injected data;
native ABI diagnostic tests and actual System32 DLL binding also passed.
The Guide button and PS5 HID identity/report encoding remain unsupported.

The required Romanian connection prompt was sent only after offline tests and
driver binding passed. The user confirmed Bluetooth before any physical poll.
The first physical attempt observed:

- Windows Bluetooth reported an Xbox Wireless Controller as connected, paired
  and authenticated.
- Raw Input exposed no gamepad, and all four XInput slots were disconnected.
- A bounded 45.027-second slot-0 capture made 448 polls and received **zero
  connection/button/axis events**. This is a detection failure, not a passed
  controller test.
- A later check showed remembered/authenticated but disconnected state. HID
  service `00001124-0000-1000-8000-00805f9b34fb` was already enabled. No driver,
  service or pairing setting was changed.

The user could not reconnect and asked development to continue with the existing
setup. We continued unrelated work without another connection prompt. Physical
button/axis/disconnect-reconnect validation remains **unconfirmed**. The evidence
does not identify a hardware/driver root cause, and XInput cannot independently
establish the exact controller model. See [INPUT.md](INPUT.md).

## Final executed checks

| Check | Result |
| --- | --- |
| Prior commit / existing 17 tests | Verified and passed before changes |
| Pinned source bootstrap | Passed for reference, QEMU, Vulkan headers and two research sources |
| QEMU new device compilation/link | Passed after one include-path correction |
| Final incremental QEMU build | Passed |
| Final unit/qtest suite | **45/45 passed**, no skips |
| Baseline synthetic TCG boot | Passed |
| Titania-backed synthetic TCG boot | Passed |
| Full IOAPIC interrupt-chain TCG boot | Passed; two vector-0x41 deliveries |
| Titania-removal control | Explicit expected guest failure verified |
| IRQ-source-removal control | Explicit expected guest failure verified |
| Original Vulkan capability/4 KiB transfer | Passed again |
| New native GPU memory checks | **171 assertions passed** |
| Firmware read-only parser/full scan | Passed; original hash unchanged |
| Physical Bluetooth controller capture | No gamepad input detected; physical integration not passed |
| Reference checkout | Still pristine |

The 45 tests consist of 17 device/QEMU integration methods and 28 offline
audit, firmware, input, ABI and diagnostic methods. They are separate from the
171 native GPU assertions and the three positive/two negative TCG boots. Wall
times are measurements of small probes, not PS5 emulation performance claims.

## Failures and limitations

The first new-model compile used `hw/irq.h`; QEMU 11 uses `hw/core/irq.h`.
That was corrected and both failure/fixed build logs are retained. No kernel
panic was suppressed and no compatibility patch was added to a game or kernel.
The Bluetooth input detection failure is retained independently of the passing
software tests. No successful original OS, game, shader or physical controller
test is claimed.

The main boot blocker remains a usable authorized kernel image and its original
loader/hardware contract. Identifying a retail PUP does not solve protected
segment extraction or secure-processor behavior. The next independent hardware
tasks are ACPI-table validation and explicit page mapping/fault tests. The next
GPU work is failure injection and a researched command/shader boundary.

## Artifacts and reproduction

```powershell
.\scripts\bootstrap.ps1
python scripts/analyze-firmware.py
.\scripts\build-qemu.ps1
.\scripts\test.ps1
python scripts/probe-vulkan.py
python scripts/test-gpu-backend.py
python scripts/controller.py
python scripts/record-iteration-002.py
```

The controller command above binds the DLL only; it does not poll hardware.
Physical capture and diagnostics must follow connection confirmation.

`evidence/iteration-002/manifest.json` (`evidence/iteration-002/manifest.json`, excluded local research artifact)
records the binary/source hashes, research pins, results and selected run paths.
The directory also contains firmware-analysis JSON, archived Sony metadata,
test/build logs, QMP/qtest transcripts, CPU traces, serial/UART output, native
GPU results and the actual failed physical capture. Iteration-001 evidence was
not overwritten. No original firmware or downloaded proprietary dump is staged.
