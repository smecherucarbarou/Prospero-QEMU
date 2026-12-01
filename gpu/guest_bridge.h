/* SPDX-License-Identifier: MIT
 * laboratory memory transport, NOT AMD packets. */
#ifndef PS5LAB_GUEST_BRIDGE_H
#define PS5LAB_GUEST_BRIDGE_H
#include "backend.h"
#include <stdbool.h>
#define GPU_BRIDGE_REQUEST_BYTES 80
#define GPU_BRIDGE_REPLY_BYTES 48
#define GPU_BRIDGE_MAX_RESOURCES 32
enum { GPU_BRIDGE_ALLOCATE = 1, GPU_BRIDGE_UPLOAD, GPU_BRIDGE_READBACK,
       GPU_BRIDGE_WAIT, GPU_BRIDGE_RELEASE };
typedef struct {
    GpuResult status;
    uint64_t sequence;
    GpuResource resource;
    GpuCompletion completion;
} GpuBridgeReply;
typedef struct {
    GpuBackend *backend;
    const GpuMemoryOperations *operations;
    unsigned char *window;
    uint64_t window_gpa, window_bytes, last_sequence;
    GpuCompletion last_completion;
    GpuResource owned[GPU_BRIDGE_MAX_RESOURCES];
    bool active;
} GpuGuestBridge;

/* Caller holds its memory-view lock throughout execute(). Single caller only.
 * Initialize fresh storage once; close before reuse. The caller owns the
 * backend/window and must keep both alive until close succeeds. */
GpuResult gpu_bridge_init(GpuGuestBridge *, GpuBackend *, const GpuMemoryOperations *,
                          void *host_window, uint64_t guest_base, uint64_t bytes);
GpuBridgeReply gpu_bridge_execute(GpuGuestBridge *, const void *wire, size_t wire_bytes);
GpuResult gpu_bridge_encode_reply(const GpuBridgeReply *, void *, size_t bytes);
GpuResult gpu_bridge_close(GpuGuestBridge *);
#endif
