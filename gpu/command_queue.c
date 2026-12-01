/* SPDX-License-Identifier: MIT */
#include "command_queue.h"
#include <string.h>
GpuResult gpu_queue_init(GpuCommandQueue *q, GpuGuestBridge *bridge)
{
    if (!q || !bridge || !bridge->active) { return GPU_INVALID_ARGUMENT; }
    memset(q, 0, sizeof(*q)); q->bridge = bridge; return GPU_OK;
}
GpuResult gpu_queue_enqueue(GpuCommandQueue *q, const void *bytes, size_t length)
{
    if (!q || !q->bridge || !q->bridge->active || q->finished || !bytes || length != GPU_BRIDGE_REQUEST_BYTES) {
        return GPU_INVALID_ARGUMENT;
    }
    if (q->count == GPU_QUEUE_CAPACITY) { return GPU_OUT_OF_BUDGET; }
    memcpy(q->records[q->count++], bytes, length); return GPU_OK;
}
GpuSubmission gpu_queue_submit(GpuCommandQueue *q)
{
    GpuSubmission result = {.status=GPU_INVALID_ARGUMENT, .failed_index=SIZE_MAX};
    if (!q || !q->bridge || !q->bridge->active || q->finished || !q->count || q->submission == UINT64_MAX) { return result; }
    result.submission = ++q->submission; q->finished = true;
    for (size_t index=0; index<q->count; ++index) {
        GpuBridgeReply reply = gpu_bridge_execute(q->bridge, q->records[index], GPU_BRIDGE_REQUEST_BYTES);
        q->replies[index] = reply;
        if (reply.status != GPU_OK) { result.status=reply.status; result.failed_index=index; return result; }
        result.commands_completed++;
        if (reply.completion.value > result.completion.value) { result.completion=reply.completion; }
    }
    result.status=GPU_OK; return result;
}
GpuResult gpu_queue_reset(GpuCommandQueue *q)
{
    if (!q || !q->bridge || !q->bridge->active) { return GPU_INVALID_ARGUMENT; }
    q->count=0; q->finished=false; memset(q->replies,0,sizeof(q->replies)); return GPU_OK;
}
