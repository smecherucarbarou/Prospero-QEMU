/*
 * Prospero Vulkan GPU backend descriptor parsers & resource-manager helpers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_VULKAN_H
#define PROSPERO_GPU_VULKAN_H

#include "gpu_backend.h"

typedef struct ProsperoVkVSharp {
    uint64_t base;
    uint32_t stride;
    uint32_t num_records;
    uint64_t byte_size;
    uint32_t data_format;
    uint32_t num_format;
} ProsperoVkVSharp;

typedef struct ProsperoVkSSharp {
    uint32_t clamp_x;
    uint32_t clamp_y;
    uint32_t clamp_z;
    uint32_t mag_filter;
    uint32_t min_filter;
    uint32_t mip_filter;
} ProsperoVkSSharp;

void prospero_vk_parse_vsharp(const uint32_t v[4], ProsperoVkVSharp *out);

uint64_t prospero_vk_vram_budget_from_heap(uint64_t device_local_bytes);

#endif
