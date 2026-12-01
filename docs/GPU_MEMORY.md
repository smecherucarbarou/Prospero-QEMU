# Real Vulkan memory backend — current scope

`gpu/vulkan_backend.c` implements the memory operations declared in `backend.h`.
It creates a native Vulkan instance/device/transfer queue, a persistent coherent
staging allocation, per-resource device-local buffers, a command pool and a
reused fence. It executes actual CPU upload → Vulkan copy → device-local buffer
→ Vulkan copy → CPU readback operations. It is not connected to a guest GPU MMIO
device and does not decode AMD packets or translate shaders.

## Lifetime, addressing and budget

- Guest ranges are addresses/lengths/generations, never cast to host pointers.
  Zero-length, unaligned and overflowing ranges are rejected. Overlapping live
  guest ranges are rejected until a future aliasing model exists.
- Resource handles have independent generations. Releasing or invalidating a
  mapping makes old handles stale, even when a slot is reused. Invalidation
  includes the mapping generation, so an old invalidation cannot evict a newer
  allocation at the same guest address.
- Budget accounting charges the actual Vulkan memory-requirement allocation
  size, including staging, rather than just logical resource length. The test
  uses an 8 MiB allocation budget; this is a local policy, not the whole VRAM
  capacity or Vulkan heap free-memory budget.
  Driver-internal context/command allocation overhead is not included in this
  buffer-memory budget; it is not a total process/GPU memory cap.
- Transfers are chunked through bounded staging memory. The native test uses
  4 KiB staging while transferring a larger resource. Buffers and allocations
  are released in the correct order, and released capacity becomes available.

## Synchronization semantics

The backend is synchronous and single-caller. Each transfer records explicit
host/transfer access barriers, copies data, submits to the queue, and waits for
a fence with a configured timeout before reusing staging or reading results.
The operations follow the
[Vulkan buffer copy](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyBuffer.html)
and [memory barrier](https://docs.vulkan.org/refpages/latest/refpages/source/VkBufferMemoryBarrier.html)
contracts. Host-coherent staging avoids unimplemented non-coherent flush rules.
Completion tokens are issued only after the upload has actually completed;
unknown/future tokens are rejected. `wait()` checks already-completed synchronous
work and does not fabricate asynchronous progress.

Partial progress before a failed multi-chunk operation is not transactional.
No completion token is issued for a failed upload. Device loss and timeout
propagate. After a fence timeout, the context is poisoned and destruction
returns timeout rather than freeing memory potentially still in flight; the
bounded helper process must then be retired. Timeout/device-loss injection has
not been exercised on the physical GPU. The process wrapper has a 30-second
outer bound and per-submit GPU fence waits are five seconds.

## Executed native checks

`python scripts/test-gpu-backend.py` compiles with `-Wall -Wextra -Werror` and runs
on NVIDIA GeForce RTX 5060 Ti. **171 native assertions passed**: real upload and
readback over multiple chunks, nonzero offsets, partial overwrites, invalid
ranges, budget exhaustion, stale handles, mapping generations, unknown completion
tokens and 32 allocation/release cycles. It verified **135,228 bytes uploaded**
and **266,232 bytes read back**, with a peak charged allocation of 135,168 bytes.
No resource remained live before context destruction; only reusable staging
remained until destruction. Original standalone 4 KiB probe remains available.

## Command/shader/device boundary

No operation accepts an AMD command stream. A future decoder must validate
packet sizes/opcodes, guest GPU virtual-address mappings, resource ownership and
queue ordering before calling backend operations. It must preserve CPU/GPU
aliasing and visibility across mapping changes. Resource IDs, guest fences and
Vulkan addresses remain separate namespaces.

Shader translation requires verified ISA, metadata, descriptor and resource
layout evidence. No dummy shader or success-returning packet stub is installed.
An eventual QEMU GPU model needs a researched register/doorbell/interrupt map and
a serialized host backend interface; the current header is the memory boundary,
not that hardware specification. Multi-queue concurrency, asynchronous command
submission, non-coherent staging and arbitrary guest page aliasing remain open.

## Phase 3 transport preparation

[GPU_GUEST_INTERFACE.md](GPU_GUEST_INTERFACE.md) specifies the new bounded wire
decoder, resource ownership and explicit dependencies over this preserved Vulkan
backend. The tested 4 KiB round trip is native host execution; QEMU guest
transport and real PS5 command interpretation remain absent.
