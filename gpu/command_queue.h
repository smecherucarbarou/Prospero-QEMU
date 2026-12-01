/* SPDX-License-Identifier: MIT
 * synchronous laboratory submissions only. */
#ifndef PS5LAB_COMMAND_QUEUE_H
#define PS5LAB_COMMAND_QUEUE_H
#include "guest_bridge.h"
#define GPU_QUEUE_CAPACITY 32
typedef struct {
    GpuGuestBridge *bridge;
    unsigned char records[GPU_QUEUE_CAPACITY][GPU_BRIDGE_REQUEST_BYTES];
    GpuBridgeReply replies[GPU_QUEUE_CAPACITY];
    size_t count;
    uint64_t submission;
    bool finished;
} GpuCommandQueue;
typedef struct {
    GpuResult status;
    uint64_t submission;
    size_t commands_completed, failed_index;
    GpuCompletion completion;
} GpuSubmission;
/* Single caller. Commands copied on enqueue; caller locks the guest-memory
 * window for submit. Data is read at submit, not at enqueue. Prefix execution
 * is preserved on failure; reset discards pending commands, never rolls back. */
GpuResult gpu_queue_init(GpuCommandQueue *, GpuGuestBridge *);
GpuResult gpu_queue_enqueue(GpuCommandQueue *, const void *, size_t);
GpuSubmission gpu_queue_submit(GpuCommandQueue *);
GpuResult gpu_queue_reset(GpuCommandQueue *);
#endif
