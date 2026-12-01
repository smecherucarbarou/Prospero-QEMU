# Phase 4 command submission

`gpu/command_queue.{h,c}` layers a bounded synchronous submission API over the
existing [guest memory protocol](GPU_GUEST_INTERFACE.md), without changing the
Vulkan backend. It copies up to 32 wire requests at enqueue, serializes execution
and returns submission ID, successful-prefix length, failure index/status and
latest completed transfer token. Duplicate submit is rejected until explicit
reset. Guest data is read at submit, so the caller must hold the registered
memory-view lock throughout submit and preserve mapping ownership.

On error the queue stops immediately. Already completed commands and owned
resources remain valid; unexecuted commands are not silently retried, rolled
back or reported complete. Reset cancels the pending batch; bridge close/release
still controls resource lifetime. This matters for future device-loss recovery
and asynchronous transports, but the current implementation is synchronous and
is not a guest hardware ring or a GPU hardware scheduler.

`test-gpu-queue.py` compiles with warnings as errors and verifies actual Vulkan
upload/readback, immutable queued command records, duplicate rejection, a future
dependency failure after a successful prefix, no following readback, explicit
reset/release and zero remaining resources. Existing 171 backend and 27 bridge
checks remain separate and pass. There is no PS5 rendering compatibility claim.

## Research boundary and next implementation requirements

AMD's [RDNA 2 ISA guide](https://www.amd.com/content/dam/amd/en/documents/radeon-tech-docs/instruction-set-architectures/rdna2-shader-instruction-set-architecture.pdf)
and [machine-readable ISA](https://gpuopen.com/machine-readable-isa/) are primary
instruction/encoding resources. They inform a future decoder/translator, not a
complete Sony GPU command specification. Shader translation needs register/wave
state, execution masks, divergent control flow, scalar/vector memory, LDS,
barriers and shader interface metadata before any SPIR-V output is meaningful.

The [AMDGPU driver VM documentation](https://docs.kernel.org/gpu/amdgpu/driver-core.html)
separates GPU address spaces/VMIDs and backing memory. Our bounded host window is
only an explicit memory-view contract, not the PS5 GPU MMU. Captured guest GPU
VA mappings, packet framing, queue submission/doorbell semantics, fences/cache
visibility, descriptors and per-IP register behavior need independent evidence.
PC AMD packet/ISA information must not be assumed to specify Sony extensions.

Buffers are real Vulkan buffers. Native texture transfers are implemented as
described below. Guest tiled formats, compression metadata, sampling, render
targets and presentation remain unimplemented; unsupported operations do not
return success. No shader translation is implemented.

The host has 16 GiB RAM and an 8 GiB RTX 5060 Ti as supplied by the user. Tests
use an explicit 8 MiB backend budget and small staging buffers. Neither a GPU VA
nor a PS5 unified-memory allocation is treated as a host pointer, and no blanket
16 GiB host allocation was introduced. A later residency manager needs separate
guest virtual size, committed backing, host GPU budget and eviction/lifetime
accounting.

## Bounded RGBA8 image transfers

`gpu_texture_allocate/upload/readback` use real optimal-tiling `VkImage` objects,
device-local memory and the existing shared resource/generation/budget manager.
The supported contract is RGBA8_UNORM, 2D, one mip, one layer and one sample.
Dimensions are checked against both the physical device limit and a 4096 lab
bound; packed pixel data must fit the configured staging buffer. Native memory
requirements, rather than just width*height*4, are charged against the budget.

Uploads pack validated caller rows into coherent staging memory. Readback copies
only active texels, preserving caller row padding. Layout transitions use
[`VkImageMemoryBarrier`](https://docs.vulkan.org/refpages/latest/refpages/source/VkImageMemoryBarrier.html),
with transfer/host dependencies around actual
[`vkCmdCopyBufferToImage`](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdCopyBufferToImage.html)
and image-to-buffer copies. Completion tokens advance after a successful fence;
uninitialized reads and future dependencies are rejected. Upload after readback
exercises the reverse layout transition. Buffer-only APIs reject image handles.
Release and mapping invalidation destroy images before freeing memory and stale
generations remain invalid. Timeout/device loss retain the existing backend policy.

`test-gpu-texture.py` verifies synthetic 16x16 pixels through actual image
upload/readback, padding, repeated transitions, size/pitch overflow rejection,
shared range ownership, generation invalidation and cleanup. This host API is
not exposed as an AMD/PS5 command or a guest texture descriptor. Larger streamed
textures, mipmaps and sampling need additional interfaces and tests.
