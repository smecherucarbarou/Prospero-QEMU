# Guest memory protocol preparation

The existing Vulkan backend is preserved. `gpu/guest_bridge.{h,c}` adds a
transport-independent decoder for explicit little-endian requests over a
caller-owned guest-memory view. It is **ps5lab-memory-v1**, not AMD PM4, Liverpool,
Oberon or a documented PS5 GPU protocol. No PS5 command has been interpreted.
It is tested as a native wire decoder; no QEMU PCI/MMIO transport or guest GPU
driver is connected yet.

The caller supplies the backend operations and a bounded `(host pointer, GPA,
length)` view, holds its mapping lock for every operation, serializes calls,
and keeps the view/backend alive until close succeeds. Guest addresses never
become host pointers directly. Bounds use subtraction to reject overflow.
Initialize fresh bridge storage once; close before reuse.

## Wire format

Request size is exactly 80 bytes; all multibyte fields are little-endian.

| Offset | Type | Meaning |
| --- | --- | --- |
| 0 | u32 | Magic `0x31504750` (`PGP1`) |
| 4 | u16 | Version 1 |
| 6 | u16 | Opcode: allocate 1, upload 2, readback 3, wait 4, release 5 |
| 8 | u32 | Record bytes 80 |
| 12 | u32 | Reserved zero |
| 16 | u64 | Strictly increasing nonzero sequence |
| 24, 32 | u64 each | Resource ID, generation |
| 40, 48 | u64 each | Guest buffer address, byte length |
| 56 | u64 | Resource byte offset |
| 64 | u64 | Explicit dependency completion |
| 72 | u64 | Mapping generation for allocation; otherwise zero |

Replies are 48 bytes: magic `PGR1`, version u16, status u16, length u32,
reserved u32, sequence u64, resource ID/generation u64 each, completion u64.
Malformed requests, replays, unknown opcodes, stale/foreign handles, future
dependencies and out-of-range buffers return errors. Structurally valid requests
consume their sequence even on operation failure; retries use a new sequence.

Allocate registers ownership and mapping generation; maximum 32 bridge resources.
Upload waits for its dependency, submits actual Vulkan transfer/fence work and
returns completion only after backend success. Readback explicitly consumes a
completion and copies only after synchronization. Release validates handle
ownership and completion before destroying it. Close releases remaining owned
resources using the last successful upload completion, and preserves ownership
if a release fails. Backend failure/device loss is propagated, never success.
The current backend is synchronous, so completion tokens name completed fence
work, not pending asynchronous jobs or a cross-queue timeline semaphore.

`python scripts/test-gpu-bridge.py` builds with GCC warnings as errors and runs
against the real Vulkan backend. It verifies a 4 KiB wire upload/readback,
replay rejection, overflow, future tokens, unknown/malformed requests, stale
generations, foreign ownership and cleanup with zero remaining resources.
The existing 171 native backend checks and original standalone probe also pass.
QEMU guest transport, multiple queues, command interpretation, shaders, render
targets, presentation and original graphics remain open work.
