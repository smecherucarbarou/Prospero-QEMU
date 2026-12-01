/* SPDX-License-Identifier: MIT */
#include "guest_bridge.h"
#include <string.h>

static uint64_t read_le(const unsigned char *p, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) { value |= (uint64_t)p[i] << (8 * i); }
    return value;
}
static void write_le(unsigned char *p, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) { p[i] = value >> (8 * i); }
}
static unsigned char *span(GpuGuestBridge *b, uint64_t address, uint64_t bytes)
{
    if (!bytes || address < b->window_gpa) { return NULL; }
    uint64_t offset = address - b->window_gpa;
    if (offset > b->window_bytes || bytes > b->window_bytes - offset || bytes > SIZE_MAX) { return NULL; }
    return b->window + (size_t)offset;
}
static int owned_slot(GpuGuestBridge *b, GpuResource handle)
{
    for (int i = 0; i < GPU_BRIDGE_MAX_RESOURCES; ++i) {
        if (handle.id && b->owned[i].id == handle.id && b->owned[i].generation == handle.generation) { return i; }
    }
    return -1;
}

GpuResult gpu_bridge_init(GpuGuestBridge *b, GpuBackend *backend, const GpuMemoryOperations *ops,
                          void *host_window, uint64_t guest_base, uint64_t bytes)
{
    if (!b || !backend || !ops || !ops->allocate || !ops->upload || !ops->readback || !ops->wait || !ops->release
        || !host_window || !bytes || bytes > SIZE_MAX || guest_base > UINT64_MAX - bytes) { return GPU_INVALID_ARGUMENT; }
    memset(b, 0, sizeof(*b));
    b->backend = backend; b->operations = ops; b->window = host_window;
    b->window_gpa = guest_base; b->window_bytes = bytes; b->active = true;
    return GPU_OK;
}

GpuBridgeReply gpu_bridge_execute(GpuGuestBridge *b, const void *wire, size_t wire_bytes)
{
    GpuBridgeReply reply = { .status = GPU_INVALID_ARGUMENT };
    if (!b || !b->active || !wire || wire_bytes != GPU_BRIDGE_REQUEST_BYTES) { return reply; }
    const unsigned char *p = wire;
    if (read_le(p, 4) != 0x31504750 || read_le(p + 4, 2) != 1 || read_le(p + 8, 4) != wire_bytes
        || read_le(p + 12, 4) != 0) { return reply; }
    reply.sequence = read_le(p + 16, 8);
    if (!reply.sequence || reply.sequence <= b->last_sequence) { return reply; }
    /* A structurally valid sequence is consumed even if the operation fails.
     * Retrying a failed operation requires a new sequence, not silent replay. */
    b->last_sequence = reply.sequence;
    uint16_t opcode = read_le(p + 6, 2);
    GpuResource handle = { read_le(p + 24, 8), read_le(p + 32, 8) };
    uint64_t address = read_le(p + 40, 8), length = read_le(p + 48, 8);
    uint64_t offset = read_le(p + 56, 8), mapping_generation = read_le(p + 72, 8);
    GpuCompletion dependency = { read_le(p + 64, 8) };
    int index = owned_slot(b, handle);
    unsigned char *data;
    switch (opcode) {
    case GPU_BRIDGE_ALLOCATE:
        if (handle.id || handle.generation || offset || dependency.value || !mapping_generation || !span(b, address, length)) { break; }
        index = -1;
        for (int i = 0; i < GPU_BRIDGE_MAX_RESOURCES; ++i) { if (!b->owned[i].id) { index = i; break; } }
        if (index < 0) { reply.status = GPU_OUT_OF_BUDGET; break; }
        reply.status = b->operations->allocate(b->backend, (GpuGuestRange){address, length, mapping_generation}, &reply.resource);
        if (reply.status == GPU_OK) { b->owned[index] = reply.resource; }
        break;
    case GPU_BRIDGE_UPLOAD:
    case GPU_BRIDGE_READBACK:
        if (index < 0) { reply.status = GPU_STALE_MAPPING; break; }
        if (mapping_generation) { break; }
        data = span(b, address, length);
        if (!data) { reply.status = GPU_INVALID_ADDRESS; break; }
        reply.status = b->operations->wait(b->backend, dependency, UINT64_C(5000000000));
        if (reply.status != GPU_OK) { break; }
        if (opcode == GPU_BRIDGE_UPLOAD) {
            reply.status = b->operations->upload(b->backend, handle, offset, data, (size_t)length, &reply.completion);
            if (reply.status == GPU_OK) { b->last_completion = reply.completion; }
        } else {
            reply.status = b->operations->readback(b->backend, handle, offset, data, (size_t)length, dependency);
            if (reply.status == GPU_OK) { reply.completion = dependency; }
        }
        reply.resource = handle;
        break;
    case GPU_BRIDGE_WAIT:
        if (handle.id || handle.generation || address || length || offset || mapping_generation) { break; }
        reply.status = b->operations->wait(b->backend, dependency, UINT64_C(5000000000));
        if (reply.status == GPU_OK) { reply.completion = dependency; }
        break;
    case GPU_BRIDGE_RELEASE:
        if (index < 0) { reply.status = GPU_STALE_MAPPING; break; }
        if (address || length || offset || mapping_generation) { break; }
        reply.status = b->operations->release(b->backend, handle, dependency);
        if (reply.status == GPU_OK) { b->owned[index] = (GpuResource){0, 0}; }
        break;
    default:
        reply.status = GPU_UNSUPPORTED_PACKET;
    }
    return reply;
}

GpuResult gpu_bridge_encode_reply(const GpuBridgeReply *reply, void *wire, size_t bytes)
{
    if (!reply || !wire || bytes != GPU_BRIDGE_REPLY_BYTES) { return GPU_INVALID_ARGUMENT; }
    unsigned char *p = wire; memset(p, 0, bytes);
    write_le(p, 0x31524750, 4); write_le(p + 4, 1, 2);
    write_le(p + 6, reply->status, 2); write_le(p + 8, bytes, 4);
    write_le(p + 16, reply->sequence, 8); write_le(p + 24, reply->resource.id, 8);
    write_le(p + 32, reply->resource.generation, 8); write_le(p + 40, reply->completion.value, 8);
    return GPU_OK;
}

GpuResult gpu_bridge_close(GpuGuestBridge *b)
{
    if (!b || !b->active) { return GPU_INVALID_ARGUMENT; }
    for (unsigned i = 0; i < GPU_BRIDGE_MAX_RESOURCES; ++i) {
        if (!b->owned[i].id) { continue; }
        GpuResult result = b->operations->release(b->backend, b->owned[i], b->last_completion);
        if (result != GPU_OK) { return result; }
        b->owned[i] = (GpuResource){0, 0};
    }
    b->active = false;
    return GPU_OK;
}
