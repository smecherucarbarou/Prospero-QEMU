/* SPDX-License-Identifier: MIT
 * Memory-only Vulkan backend. No implementation is linked into QEMU and no
 * AMD packet is accepted as a Vulkan job.
 */
#ifndef PS5LAB_GPU_BACKEND_H
#define PS5LAB_GPU_BACKEND_H
#include <stddef.h>
#include <stdint.h>

typedef enum {
    GPU_OK = 0,
    GPU_UNSUPPORTED_PACKET,
    GPU_UNSUPPORTED_SHADER,
    GPU_INVALID_ADDRESS,
    GPU_OUT_OF_BUDGET,
    GPU_DEVICE_LOST,
    GPU_TIMEOUT,
    GPU_STALE_MAPPING,
    GPU_INVALID_ARGUMENT,
    GPU_HOST_API_ERROR,
    GPU_UNSUPPORTED_FORMAT
} GpuResult;

/* Guest physical address is never a host pointer or Vulkan device address. */
typedef struct {
    uint64_t guest_physical_base;
    uint64_t byte_length;
    uint64_t mapping_generation;
} GpuGuestRange;

typedef struct {
    uint64_t id;
    uint64_t generation;
} GpuResource;

/* Monotonic backend completion token; not a translated PS5 fence by itself. */
typedef struct { uint64_t value; } GpuCompletion;

typedef struct GpuBackend GpuBackend;
typedef struct {
    uint64_t budget_bytes;
    uint64_t staging_bytes;
    uint64_t fence_timeout_ns;
} GpuBackendConfig;
typedef struct {
    uint64_t committed_bytes, peak_committed_bytes, completed_token;
    uint64_t uploaded_bytes, readback_bytes;
    uint32_t live_resources;
    char device_name[256];
} GpuBackendStats;
typedef struct {
    GpuResult (*allocate)(GpuBackend *, GpuGuestRange, GpuResource *);
    GpuResult (*upload)(GpuBackend *, GpuResource, uint64_t offset,
                        const void *bytes, size_t length, GpuCompletion *);
    GpuResult (*readback)(GpuBackend *, GpuResource, uint64_t offset,
                          void *bytes, size_t length, GpuCompletion dependency);
    GpuResult (*wait)(GpuBackend *, GpuCompletion, uint64_t timeout_ns);
    GpuResult (*release)(GpuBackend *, GpuResource, GpuCompletion last_use);
} GpuMemoryOperations;

GpuResult gpu_backend_create(const GpuBackendConfig *, GpuBackend **);
GpuResult gpu_backend_destroy(GpuBackend *);
GpuResult gpu_backend_stats(GpuBackend *, GpuBackendStats *);
GpuResult gpu_invalidate_range(GpuBackend *, GpuGuestRange);
/* Bounded transfer textures: RGBA8_UNORM, 2D, one mip/layer, no sampling.
 * Range length is exactly width*height*4 and fits the configured staging view.
 * Release/invalidate use the same generation/ownership rules as buffers. */
GpuResult gpu_texture_allocate(GpuBackend *, GpuGuestRange, uint32_t width, uint32_t height, GpuResource *);
GpuResult gpu_texture_upload(GpuBackend *, GpuResource, const void *, size_t bytes, size_t row_pitch, GpuCompletion *);
GpuResult gpu_texture_readback(GpuBackend *, GpuResource, void *, size_t bytes, size_t row_pitch, GpuCompletion);
extern const GpuMemoryOperations gpu_vulkan_memory_operations;

/* Decoder/shader interfaces require separate researched specifications.
 * Their absence is explicit: this interface currently covers memory only.
 */
#endif
