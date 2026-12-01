/* SPDX-License-Identifier: MIT
 * exercises real Vulkan memory operations. */
#include "backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define EXPECT(condition) do { ++checks; if (!(condition)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); return 1; } } while (0)

int main(void)
{
    unsigned checks = 0;
    const GpuMemoryOperations *ops = &gpu_vulkan_memory_operations;
    GpuBackend *backend = NULL;
    GpuBackendConfig config = { 8 * 1024 * 1024, 4096, UINT64_C(5000000000) };
    GpuBackendConfig bad = { 1, 4096, 1000 };
    EXPECT(gpu_backend_create(&bad, &backend) == GPU_INVALID_ARGUMENT);
    EXPECT(backend == NULL);
    EXPECT(gpu_backend_create(&config, &backend) == GPU_OK);
    GpuBackendStats stats;
    EXPECT(gpu_backend_stats(backend, &stats) == GPU_OK);
    uint64_t staging_charge = stats.committed_bytes;
    EXPECT(staging_charge >= 4096 && staging_charge < config.budget_bytes);
    GpuGuestRange range = { 0x100000, 131072, 1 };
    GpuResource resource, other = {0, 0};
    EXPECT(ops->allocate(backend, range, &resource) == GPU_OK);
    EXPECT(ops->allocate(backend, (GpuGuestRange){0x100004, 4096, 1}, &other) == GPU_INVALID_ADDRESS);
    EXPECT(ops->allocate(backend, (GpuGuestRange){0x900000, 8 * 1024 * 1024, 1}, &other) == GPU_OUT_OF_BUDGET);
    EXPECT(ops->allocate(backend, (GpuGuestRange){UINT64_MAX - 3, 8, 1}, &other) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->allocate(backend, (GpuGuestRange){3, 4, 1}, &other) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->allocate(backend, (GpuGuestRange){0x900000, 0, 1}, &other) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->allocate(backend, (GpuGuestRange){0x900000, 4, 0}, &other) == GPU_INVALID_ARGUMENT);
    unsigned char *source = malloc(131072), *dest = malloc(131072);
    EXPECT(source && dest);
    for (size_t i = 0; i < 131072; ++i) { source[i] = (unsigned char)((i * 37 + 19) ^ (i >> 5)); }
    GpuCompletion completion = {999};
    EXPECT(ops->upload(backend, resource, 0, source, 3, &completion) == GPU_INVALID_ARGUMENT);
    EXPECT(completion.value == 999);
    EXPECT(ops->upload(backend, resource, UINT64_MAX, source, 4, &completion) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->upload(backend, resource, 0, NULL, 4, &completion) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->wait(backend, (GpuCompletion){999}, 1000) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->readback(backend, resource, 0, dest, 4, (GpuCompletion){999}) == GPU_INVALID_ARGUMENT);
    EXPECT(ops->upload(backend, resource, 4, source, 131068, &completion) == GPU_OK);
    EXPECT(completion.value == 1);
    EXPECT(ops->wait(backend, completion, 0) == GPU_OK);
    EXPECT(ops->readback(backend, resource, 4, dest, 131068, completion) == GPU_OK);
    EXPECT(memcmp(source, dest, 131068) == 0);
    unsigned char patch[64]; memset(patch, 0xA5, sizeof(patch));
    EXPECT(ops->upload(backend, resource, 1024, patch, sizeof(patch), &completion) == GPU_OK);
    memcpy(source + 1020, patch, sizeof(patch));
    EXPECT(ops->readback(backend, resource, 4, dest, 131068, completion) == GPU_OK);
    EXPECT(memcmp(source, dest, 131068) == 0);
    EXPECT(ops->release(backend, resource, completion) == GPU_OK);
    EXPECT(ops->upload(backend, resource, 0, source, 4, &completion) == GPU_STALE_MAPPING);
    EXPECT(ops->release(backend, resource, completion) == GPU_STALE_MAPPING);
    GpuResource replacement;
    range.mapping_generation = 2;
    EXPECT(ops->allocate(backend, range, &replacement) == GPU_OK);
    EXPECT(replacement.id == resource.id && replacement.generation != resource.generation);
    EXPECT(gpu_invalidate_range(backend, (GpuGuestRange){0x100000, 131072, 1}) == GPU_OK);
    EXPECT(ops->upload(backend, replacement, 0, source, 4096, &completion) == GPU_OK);
    EXPECT(ops->readback(backend, replacement, 0, dest, 4096, completion) == GPU_OK);
    EXPECT(memcmp(source, dest, 4096) == 0);
    EXPECT(gpu_invalidate_range(backend, range) == GPU_OK);
    EXPECT(ops->upload(backend, replacement, 0, source, 4, &completion) == GPU_STALE_MAPPING);
    for (unsigned i = 0; i < 32; ++i) {
        range.mapping_generation = i + 3;
        EXPECT(ops->allocate(backend, range, &replacement) == GPU_OK);
        EXPECT(ops->release(backend, replacement, completion) == GPU_OK);
        EXPECT(gpu_backend_stats(backend, &stats) == GPU_OK);
        EXPECT(stats.committed_bytes == staging_charge && stats.live_resources == 0);
    }
    EXPECT(gpu_backend_stats(backend, &stats) == GPU_OK);
    EXPECT(stats.peak_committed_bytes <= config.budget_bytes);
    EXPECT(stats.uploaded_bytes == 131068 + 64 + 4096);
    EXPECT(stats.readback_bytes == 131068 * 2 + 4096);
    EXPECT(gpu_backend_destroy(backend) == GPU_OK);
    printf("{\n  \"verified\": true,\n  \"native_checks\": %u,\n  \"device\": \"%s\",\n", checks, stats.device_name);
    printf("  \"uploaded_bytes\": %llu,\n  \"readback_bytes\": %llu,\n  \"peak_committed_bytes\": %llu,\n",
        (unsigned long long)stats.uploaded_bytes, (unsigned long long)stats.readback_bytes,
        (unsigned long long)stats.peak_committed_bytes);
    printf("  \"live_resources_before_destroy\": %u,\n  \"budget_bytes\": %llu,\n  \"ps5_commands_tested\": false\n}\n",
        stats.live_resources, (unsigned long long)config.budget_bytes);
    free(source); free(dest);
    return 0;
}
