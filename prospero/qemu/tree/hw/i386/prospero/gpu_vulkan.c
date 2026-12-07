/*
 * Vulkan GPU backend for Prospero (PS5): device, resources, compute and the
 * backend entry points. Graphics lives in gpu_vk_draw.c.
 *
 * A draw or dispatch runs on the host GPU only when rdna_spirv accepts its
 * shaders and every resource and piece of state can be mirrored exactly.
 * Everything else runs on the software backend, which is the correctness
 * reference. PROSPERO_VK_DRAW=0 forces all draws to software.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "gpu_vk_internal.h"

#define PVK_ALIGN           256u
#define PVK_MAX_BUFFER      (64u * MiB)
#define PVK_MAX_RECORDS     (1u << 20)
#define PVK_MAX_TEXTURE     8192u

PvkDevice g_pvk;

/* --- public descriptor helpers (also used by the unit test) --- */

void prospero_vk_parse_vsharp(const uint32_t v[4], ProsperoVkVSharp *out)
{
    out->base = ((uint64_t)(v[1] & 0xffffu) << 32) | v[0];
    out->stride = (v[1] >> 16) & 0x3fffu;
    out->num_records = v[2];
    out->byte_size = out->stride ? (uint64_t)out->stride * out->num_records
                                 : (uint64_t)out->num_records;
    out->data_format = (v[3] >> 12) & 0x7fu;
    out->num_format = (v[3] >> 19) & 0xfu;
}

uint64_t prospero_vk_vram_budget_from_heap(uint64_t device_local_bytes)
{
    uint64_t pct80, cap = 6ULL * GiB;

    if (device_local_bytes == 0) {
        return 512ULL * MiB;
    }
    pct80 = (device_local_bytes * 80ULL) / 100ULL;
    return MIN(pct80, cap);
}

/* ------------------------------------------------------------------ device */

static uint32_t memory_type(uint32_t bits, VkFlags want)
{
    uint32_t i;

    for (i = 0; i < g_pvk.memory.memoryTypeCount; i++) {
        if ((bits & (1u << i)) &&
            (g_pvk.memory.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

static void buffer_destroy(PvkBuffer *b)
{
    if (b->map) {
        g_pvk.unmap_memory(g_pvk.dev, b->mem);
    }
    if (b->buf) {
        g_pvk.destroy_buffer(g_pvk.dev, b->buf, NULL);
    }
    if (b->mem) {
        g_pvk.free_memory(g_pvk.dev, b->mem, NULL);
    }
    memset(b, 0, sizeof(*b));
}

static bool buffer_create(PvkBuffer *b, VkDeviceSize size, VkFlags usage)
{
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
    };
    VkMemoryRequirements req = { 0 };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    };
    void *map = NULL;

    memset(b, 0, sizeof(*b));
    if (g_pvk.create_buffer(g_pvk.dev, &ci, NULL, &b->buf) != VK_SUCCESS) {
        return false;
    }
    g_pvk.buffer_requirements(g_pvk.dev, b->buf, &req);
    ai.allocationSize = req.size;
    /* HOST_VISIBLE | HOST_COHERENT */
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0x6u);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        g_pvk.allocate_memory(g_pvk.dev, &ai, NULL, &b->mem) != VK_SUCCESS ||
        g_pvk.bind_buffer_memory(g_pvk.dev, b->buf, b->mem, 0) != VK_SUCCESS ||
        g_pvk.map_memory(g_pvk.dev, b->mem, 0, size, 0, &map) != VK_SUCCESS) {
        buffer_destroy(b);
        return false;
    }
    b->map = map;
    b->cap = size;
    return true;
}

/* Grow the arena. Only valid between submissions. */
bool pvk_arena_reserve(VkDeviceSize bytes)
{
    VkDeviceSize cap = 16u * MiB;

    g_pvk.arena_used = 0;
    if (g_pvk.arena.cap >= bytes) {
        return true;
    }
    if (bytes > 1024ULL * MiB) {
        return false;
    }
    while (cap < bytes) {
        cap *= 2u;
    }
    buffer_destroy(&g_pvk.arena);
    /* TRANSFER_SRC|DST, UNIFORM, STORAGE, INDEX */
    return buffer_create(&g_pvk.arena, cap, 0x01u | 0x02u | 0x10u | 0x20u |
                         0x40u);
}

bool pvk_arena_alloc(VkDeviceSize bytes, VkDeviceSize *offset, uint8_t **map)
{
    VkDeviceSize at = ROUND_UP(g_pvk.arena_used, PVK_ALIGN);

    if (at + bytes > g_pvk.arena.cap) {
        return false;
    }
    g_pvk.arena_used = at + bytes;
    *offset = at;
    if (map) {
        *map = g_pvk.arena.map + at;
    }
    return true;
}

void pvk_image_destroy(PvkImage *image)
{
    if (image->view) {
        g_pvk.destroy_view(g_pvk.dev, image->view, NULL);
    }
    if (image->img) {
        g_pvk.destroy_image(g_pvk.dev, image->img, NULL);
    }
    if (image->mem) {
        g_pvk.free_memory(g_pvk.dev, image->mem, NULL);
    }
    memset(image, 0, sizeof(*image));
}

/* Create, or keep the existing image when it already has this shape. */
bool pvk_image_create(PvkImage *image, uint32_t w, uint32_t h, uint32_t levels,
                      int format, uint32_t usage, uint32_t aspect,
                      const uint8_t swizzle[4])
{
    static const uint8_t identity[4] = { 0, 0, 0, 0 };
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = 1 /* 2D */,
        .format = format,
        .extent = { w, h, 1 },
        .mipLevels = levels,
        .arrayLayers = 1,
        .samples = 1,
        .usage = usage,
    };
    VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .viewType = 1 /* 2D */,
        .format = format,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VkMemoryRequirements req = { 0 };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    };

    if (!swizzle) {
        swizzle = identity;
    }
    if (image->img && image->w == w && image->h == h &&
        image->levels == levels && image->format == format &&
        image->usage == usage &&
        !memcmp(image->swizzle, swizzle, 4)) {
        return true;
    }
    pvk_image_destroy(image);
    if (g_pvk.create_image(g_pvk.dev, &ci, NULL, &image->img) != VK_SUCCESS) {
        return false;
    }
    g_pvk.image_requirements(g_pvk.dev, image->img, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 1u /* DEVICE_LOCAL */);
    if (ai.memoryTypeIndex == UINT32_MAX) {
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
    }
    if (ai.memoryTypeIndex == UINT32_MAX ||
        g_pvk.allocate_memory(g_pvk.dev, &ai, NULL,
                              &image->mem) != VK_SUCCESS ||
        g_pvk.bind_image_memory(g_pvk.dev, image->img, image->mem,
                                0) != VK_SUCCESS) {
        pvk_image_destroy(image);
        return false;
    }
    view.image = image->img;
    view.components.r = swizzle[0];
    view.components.g = swizzle[1];
    view.components.b = swizzle[2];
    view.components.a = swizzle[3];
    if (g_pvk.create_view(g_pvk.dev, &view, NULL, &image->view) != VK_SUCCESS) {
        pvk_image_destroy(image);
        return false;
    }
    image->w = w;
    image->h = h;
    image->levels = levels;
    image->format = format;
    image->usage = usage;
    memcpy(image->swizzle, swizzle, 4);
    image->undefined = true;
    return true;
}

void pvk_image_prepare(VkCommandBuffer cmd, PvkImage *image, uint32_t aspect)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = 0x8000u | 0x10000u /* MEMORY_READ|WRITE */,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = ~0u,
        .dstQueueFamilyIndex = ~0u,
        .image = image->img,
        .subresourceRange = { aspect, 0, image->levels, 0, 1 },
    };

    if (!image->undefined) {
        return;
    }
    g_pvk.cmd_barrier(cmd, 0x1u /* TOP */, 0x10000u /* ALL_COMMANDS */, 0,
                      0, NULL, 0, NULL, 1, &b);
    image->undefined = false;
}

void pvk_full_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = 0x10000u /* MEMORY_WRITE */,
        .dstAccessMask = 0x8000u | 0x10000u | 0x2000u /* + HOST_READ */,
    };

    g_pvk.cmd_barrier(cmd, 0x10000u /* ALL_COMMANDS */,
                      0x10000u | 0x4000u /* HOST */, 0,
                      1, &b, 0, NULL, 0, NULL);
}

VkCommandBuffer pvk_begin(void)
{
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };

    g_pvk.serial++;
    if (g_pvk.begin_command_buffer(g_pvk.cmd, &bi) != VK_SUCCESS) {
        g_pvk.ready = false;
    }
    pvk_full_barrier(g_pvk.cmd);
    return g_pvk.cmd;
}

bool pvk_submit_wait(void)
{
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &g_pvk.cmd,
    };

    pvk_full_barrier(g_pvk.cmd);
    if (g_pvk.end_command_buffer(g_pvk.cmd) != VK_SUCCESS ||
        g_pvk.reset_fences(g_pvk.dev, 1, &g_pvk.fence) != VK_SUCCESS ||
        g_pvk.queue_submit(g_pvk.queue, 1, &si, g_pvk.fence) != VK_SUCCESS ||
        g_pvk.wait_fences(g_pvk.dev, 1, &g_pvk.fence, 1,
                          5ULL * NANOSECONDS_PER_SECOND) != VK_SUCCESS) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: submission failed; host GPU "
                      "disabled\n");
        g_pvk.ready = false;
        return false;
    }
    return true;
}

bool pvk_format_has(int format, uint32_t features)
{
    uint32_t props[3] = { 0 };      /* linear, optimal, buffer */

    g_pvk.get_format_properties(g_pvk.phys, format, props);
    return (props[1] & features) == features;
}

static bool load_device_functions(void)
{
#define LOAD(field, name)                                               \
    do {                                                                \
        g_pvk.field = (typeof(g_pvk.field))g_pvk.gdpa(g_pvk.dev, name); \
        if (!g_pvk.field) {                                             \
            return false;                                               \
        }                                                               \
    } while (0)
    LOAD(get_queue, "vkGetDeviceQueue");
    LOAD(create_command_pool, "vkCreateCommandPool");
    LOAD(allocate_command_buffers, "vkAllocateCommandBuffers");
    LOAD(begin_command_buffer, "vkBeginCommandBuffer");
    LOAD(end_command_buffer, "vkEndCommandBuffer");
    LOAD(create_fence, "vkCreateFence");
    LOAD(reset_fences, "vkResetFences");
    LOAD(wait_fences, "vkWaitForFences");
    LOAD(queue_submit, "vkQueueSubmit");
    LOAD(cmd_bind_pipeline, "vkCmdBindPipeline");
    LOAD(cmd_bind_sets, "vkCmdBindDescriptorSets");
    LOAD(cmd_bind_index, "vkCmdBindIndexBuffer");
    LOAD(cmd_dispatch, "vkCmdDispatch");
    LOAD(cmd_begin_pass, "vkCmdBeginRenderPass");
    LOAD(cmd_end_pass, "vkCmdEndRenderPass");
    LOAD(cmd_set_viewport, "vkCmdSetViewport");
    LOAD(cmd_set_scissor, "vkCmdSetScissor");
    LOAD(cmd_draw_indexed, "vkCmdDrawIndexed");
    LOAD(cmd_barrier, "vkCmdPipelineBarrier");
    LOAD(cmd_buffer_to_image, "vkCmdCopyBufferToImage");
    LOAD(cmd_image_to_buffer, "vkCmdCopyImageToBuffer");
    LOAD(create_query_pool, "vkCreateQueryPool");
    LOAD(cmd_reset_query, "vkCmdResetQueryPool");
    LOAD(cmd_begin_query, "vkCmdBeginQuery");
    LOAD(cmd_end_query, "vkCmdEndQuery");
    LOAD(get_query_results, "vkGetQueryPoolResults");
    LOAD(create_shader_module, "vkCreateShaderModule");
    LOAD(create_pipeline_cache, "vkCreatePipelineCache");
    LOAD(create_set_layout, "vkCreateDescriptorSetLayout");
    LOAD(create_descriptor_pool, "vkCreateDescriptorPool");
    LOAD(allocate_sets, "vkAllocateDescriptorSets");
    LOAD(update_sets, "vkUpdateDescriptorSets");
    LOAD(create_pipeline_layout, "vkCreatePipelineLayout");
    LOAD(create_compute_pipelines, "vkCreateComputePipelines");
    LOAD(create_graphics_pipelines, "vkCreateGraphicsPipelines");
    LOAD(destroy_pipeline, "vkDestroyPipeline");
    LOAD(create_buffer, "vkCreateBuffer");
    LOAD(destroy_buffer, "vkDestroyBuffer");
    LOAD(buffer_requirements, "vkGetBufferMemoryRequirements");
    LOAD(allocate_memory, "vkAllocateMemory");
    LOAD(free_memory, "vkFreeMemory");
    LOAD(bind_buffer_memory, "vkBindBufferMemory");
    LOAD(map_memory, "vkMapMemory");
    LOAD(unmap_memory, "vkUnmapMemory");
    LOAD(create_image, "vkCreateImage");
    LOAD(destroy_image, "vkDestroyImage");
    LOAD(image_requirements, "vkGetImageMemoryRequirements");
    LOAD(bind_image_memory, "vkBindImageMemory");
    LOAD(create_view, "vkCreateImageView");
    LOAD(destroy_view, "vkDestroyImageView");
    LOAD(create_sampler, "vkCreateSampler");
    LOAD(create_render_pass, "vkCreateRenderPass");
    LOAD(create_framebuffer, "vkCreateFramebuffer");
    LOAD(destroy_framebuffer, "vkDestroyFramebuffer");
#undef LOAD
    return true;
}

static bool create_device(void)
{
    VkPhysicalDevice devices[16];
    VkQueueFamilyProperties families[32];
    VkPhysicalDeviceProperties props = { 0 };
    VkBool32 have[PVK_FEAT_COUNT] = { 0 };
    static const int wanted[] = {
        PVK_FEAT_FULL_INDEX, PVK_FEAT_INDEP_BLEND, PVK_FEAT_GEOMETRY,
        PVK_FEAT_DEPTH_CLAMP, PVK_FEAT_BC, PVK_FEAT_PRECISE_QUERY,
    };
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qi = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qi,
    };
    uint32_t n = ARRAY_SIZE(devices), nf = ARRAY_SIZE(families), i;

    g_pvk.enumerate_devices(g_pvk.instance, &n, devices);
    if (!n) {
        return false;
    }
    g_pvk.phys = devices[0];
    for (i = 0; i < n; i++) {
        g_pvk.get_properties(devices[i], &props);
        if (props.deviceType == 2 /* DISCRETE_GPU */) {
            g_pvk.phys = devices[i];
            break;
        }
    }
    g_pvk.get_memory_properties(g_pvk.phys, &g_pvk.memory);

    g_pvk.get_queue_families(g_pvk.phys, &nf, families);
    for (i = 0; i < nf; i++) {
        if ((families[i].queueFlags & 3u) == 3u) {  /* graphics + compute */
            break;
        }
    }
    if (i == nf) {
        return false;
    }
    g_pvk.family = qi.queueFamilyIndex = i;

    g_pvk.get_features(g_pvk.phys, have);
    for (i = 0; i < ARRAY_SIZE(wanted); i++) {
        g_pvk.features[wanted[i]] = have[wanted[i]];
    }
    di.pEnabledFeatures = (const void *)g_pvk.features;
    return g_pvk.create_device(g_pvk.phys, &di, NULL,
                               &g_pvk.dev) == VK_SUCCESS;
}

static bool create_objects(void)
{
    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = 2u /* RESET_COMMAND_BUFFER */,
        .queueFamilyIndex = g_pvk.family,
    };
    VkCommandBufferAllocateInfo cbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkPipelineCacheCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
    };
    VkDescriptorSetLayoutBinding bindings[RDNA_SPIRV_BIND_STATUS + 1u];
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_SIZE(bindings),
        .pBindings = bindings,
    };
    VkDescriptorSetLayout layouts[2];
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2,
        .pSetLayouts = layouts,
    };
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          2 * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          2 * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2,
        .poolSizeCount = ARRAY_SIZE(sizes),
        .pPoolSizes = sizes,
    };
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 2,
        .pSetLayouts = layouts,
    };
    VkQueryPoolCreateInfo qpi = {
        .sType = 11 /* QUERY_POOL_CREATE_INFO */,
        .queryType = 0 /* OCCLUSION */,
        .queryCount = 1,
    };
    VkSamplerCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = 2, .addressModeV = 2, .addressModeW = 2,
        .maxLod = 16.0f,
    };
    uint32_t i;

    g_pvk.get_queue(g_pvk.dev, g_pvk.family, 0, &g_pvk.queue);
    if (g_pvk.create_command_pool(g_pvk.dev, &cpi, NULL,
                                  &g_pvk.pool) != VK_SUCCESS) {
        return false;
    }
    cbi.commandPool = g_pvk.pool;
    if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                       &g_pvk.cmd) != VK_SUCCESS ||
        g_pvk.create_fence(g_pvk.dev, &fi, NULL, &g_pvk.fence) != VK_SUCCESS) {
        return false;
    }
    g_pvk.create_pipeline_cache(g_pvk.dev, &pci, NULL, &g_pvk.pipeline_cache);

    for (i = 0; i < ARRAY_SIZE(bindings); i++) {
        int type = i == RDNA_SPIRV_BIND_UBO ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                   : (i >= RDNA_SPIRV_BIND_IMAGE && i < RDNA_SPIRV_BIND_STATUS)
                   ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                   : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = 0x7fffffffu /* ALL */,
        };
    }
    if (g_pvk.create_set_layout(g_pvk.dev, &dli, NULL,
                                &g_pvk.set_layout) != VK_SUCCESS) {
        return false;
    }
    layouts[0] = layouts[1] = g_pvk.set_layout;
    if (g_pvk.create_pipeline_layout(g_pvk.dev, &pli, NULL,
                                     &g_pvk.pipeline_layout) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_pvk.descriptor_pool) != VK_SUCCESS) {
        return false;
    }
    dsi.descriptorPool = g_pvk.descriptor_pool;
    if (g_pvk.allocate_sets(g_pvk.dev, &dsi, g_pvk.sets) != VK_SUCCESS ||
        g_pvk.create_query_pool(g_pvk.dev, &qpi, NULL,
                                &g_pvk.query) != VK_SUCCESS ||
        g_pvk.create_sampler(g_pvk.dev, &si, NULL,
                             &g_pvk.point_sampler) != VK_SUCCESS) {
        return false;
    }
    return pvk_arena_reserve(16u * MiB) &&
           pvk_image_create(&g_pvk.null_texture, 1, 1, 1, PVK_FMT_RGBA8_UNORM,
                            PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                            PVK_ASPECT_COLOR, NULL);
}

/* Give the null texture defined (zero) contents. */
static bool fill_null_texture(void)
{
    VkBufferImageCopy region = {
        .imageSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
        .imageExtent = { 1, 1, 1 },
    };
    VkDeviceSize off;
    uint8_t *map;
    VkCommandBuffer cmd;

    if (!pvk_arena_alloc(4, &off, &map)) {
        return false;
    }
    memset(map, 0, 4);
    region.bufferOffset = off;
    cmd = pvk_begin();
    pvk_image_prepare(cmd, &g_pvk.null_texture, PVK_ASPECT_COLOR);
    g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, g_pvk.null_texture.img,
                              VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    return pvk_submit_wait();
}

bool pvk_ensure_init(void)
{
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "prospero-gpu",
        .apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0),
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };

    if (g_pvk.probed) {
        return g_pvk.ready;
    }
    g_pvk.probed = true;
#ifdef _WIN32
    g_pvk.lib = g_module_open("vulkan-1.dll", G_MODULE_BIND_LAZY);
#else
    g_pvk.lib = g_module_open("libvulkan.so.1", G_MODULE_BIND_LAZY);
#endif
    if (!g_pvk.lib ||
        !g_module_symbol(g_pvk.lib, "vkGetInstanceProcAddr",
                         (gpointer *)&g_pvk.gipa)) {
        return false;
    }
    g_pvk.create_instance =
        (PFN_vkCreateInstance)g_pvk.gipa(NULL, "vkCreateInstance");
    if (!g_pvk.create_instance ||
        g_pvk.create_instance(&ici, NULL, &g_pvk.instance) != VK_SUCCESS) {
        return false;
    }
#define LOAD(field, name)                                                  \
    do {                                                                   \
        g_pvk.field = (typeof(g_pvk.field))g_pvk.gipa(g_pvk.instance,      \
                                                      name);               \
        if (!g_pvk.field) {                                                \
            return false;                                                  \
        }                                                                  \
    } while (0)
    LOAD(gdpa, "vkGetDeviceProcAddr");
    LOAD(enumerate_devices, "vkEnumeratePhysicalDevices");
    LOAD(get_properties, "vkGetPhysicalDeviceProperties");
    LOAD(get_queue_families, "vkGetPhysicalDeviceQueueFamilyProperties");
    LOAD(get_memory_properties, "vkGetPhysicalDeviceMemoryProperties");
    LOAD(get_features, "vkGetPhysicalDeviceFeatures");
    LOAD(get_format_properties, "vkGetPhysicalDeviceFormatProperties");
    LOAD(create_device, "vkCreateDevice");
#undef LOAD
    if (!create_device() || !load_device_functions() || !create_objects()) {
        return false;
    }
    g_pvk.ready = true;
    g_pvk.ready = fill_null_texture();
    return g_pvk.ready;
}

VkShaderModule pvk_module(const RdnaSpirvModule *spv, uint64_t *hash)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv->count * 4u,
        .pCode = spv->words,
    };
    uint64_t h = 14695981039346656037ULL;
    VkShaderModule mod = 0;
    uint32_t i;

    for (i = 0; i < spv->count; i++) {
        h = (h ^ spv->words[i]) * 1099511628211ULL;
    }
    *hash = h;
    for (i = 0; i < g_pvk.nmodules; i++) {
        if (g_pvk.modules[i].hash == h && g_pvk.modules[i].words == spv->count) {
            return g_pvk.modules[i].mod;
        }
    }
    /* Pipelines refer to these, so they are never destroyed. */
    if (g_pvk.nmodules == PVK_MAX_MODULES ||
        g_pvk.create_shader_module(g_pvk.dev, &ci, NULL, &mod) != VK_SUCCESS) {
        return 0;
    }
    g_pvk.modules[g_pvk.nmodules].hash = h;
    g_pvk.modules[g_pvk.nmodules].words = spv->count;
    g_pvk.modules[g_pvk.nmodules].mod = mod;
    g_pvk.nmodules++;
    return mod;
}

/* --------------------------------------------------------------- resources */

void pvk_textures_invalidate(void)
{
    uint32_t i;

    for (i = 0; i < PVK_MAX_TEXTURES; i++) {
        g_pvk.textures[i].live = false;
    }
}

static const char *resolve_nodes(ProsperoGpuCp *cp, uint8_t vmid,
                                 PvkStage *s, uint32_t nuser)
{
    uint32_t i;

    for (i = 0; i < s->spv.nnodes; i++) {
        const RdnaSpirvNode *n = &s->spv.nodes[i];
        uint64_t addr;

        if (n->kind == RDNA_NODE_USER) {
            s->values[i] = n->value < nuser ? s->user[n->value] : 0;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_CONST) {
            s->values[i] = n->value;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_ADD) {
            s->values[i] = s->values[n->lo] + n->value;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_ADDC) {
            uint64_t sum = (uint64_t)s->values[n->lo] + (uint64_t)n->value;
            s->values[i] = s->values[n->hi] + (uint32_t)(sum >> 32);
            s->node_addr[i] = 0;
            continue;
        }
        addr = ((uint64_t)s->values[n->hi] << 32 | s->values[n->lo]) &
               0xffffffffffffULL;
        addr = (addr + (uint64_t)(int64_t)(int32_t)n->value) & ~3ULL;
        if (!prospero_cp_read_u32(cp, vmid, addr, &s->values[i])) {
            return "descriptor read fault";
        }
        s->node_addr[i] = addr;
    }
    return NULL;
}

static const char *resolve_buffer(PvkStage *s, uint32_t slot)
{
    const RdnaSpirvBuffer *b = &s->spv.buffers[slot];
    PvkStageBuffer *out = &s->buf[slot];
    ProsperoVkVSharp desc;
    uint32_t v[4], i;

    for (i = 0; i < 4u; i++) {
        v[i] = s->values[b->node[i]];
    }
    if ((v[1] >> 31) || ((v[3] >> 23) & 1u)) {
        return "swizzled or thread-id buffer";
    }
    prospero_vk_parse_vsharp(v, &desc);
    out->base = desc.base;
    out->stride = desc.stride;
    for (i = 0; i < 4u; i++) {
        out->dst_sel[i] = (v[3] >> (i * 3u)) & 7u;
    }
    if (b->typed) {
        uint32_t number = b->format ? b->format : desc.data_format;
        uint64_t records;

        if (!rdna_format_from_unified(number, &out->fmt)) {
            return "unsupported vertex buffer format";
        }
        records = desc.stride ? desc.num_records
                  : desc.num_records >= (uint64_t)b->offset + out->fmt.bytes;
        if (!desc.base) {
            records = 0;
        }
        if (records > PVK_MAX_RECORDS) {
            return "vertex buffer too large to convert";
        }
        out->span = records ? (records - 1u) * desc.stride + b->offset +
                              out->fmt.bytes : 0;
        out->size_word = (uint32_t)records;
        out->bytes = MAX(records * 16u, 16u);
    } else {
        uint64_t size = desc.base ? desc.byte_size : 0;

        if ((desc.base & 3u) || size > PVK_MAX_BUFFER) {
            return "buffer is unaligned or too large to mirror";
        }
        size &= ~3ULL;
        out->span = size;
        out->size_word = (uint32_t)size;
        out->bytes = MAX(size, 16u);
    }
    if (out->span > PVK_MAX_BUFFER) {
        return "buffer is too large to mirror";
    }
    return NULL;
}

static const char *sampler_for(const uint32_t s[4], VkSampler *out)
{
    /* CLAMP_*: wrap, mirror, clamp-edge, ..., clamp-border (6) */
    static const int address[8] = { 0, 1, 2, -1, -1, -1, 3, -1 };
    static const int border[3] = { 0, 2, 4 };   /* float variants */
    int u = address[s[0] & 7u], v = address[(s[0] >> 3) & 7u];
    int w = address[(s[0] >> 6) & 7u];
    uint32_t mip = (s[2] >> 26) & 3u;
    VkSamplerCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (s[2] >> 20) & 1u,
        .minFilter = (s[2] >> 22) & 1u,
        .mipmapMode = mip == 2u,
        .minLod = (s[1] & 0xfffu) / 256.0f,
        .maxLod = ((s[1] >> 12) & 0xfffu) / 256.0f,
    };
    int32_t bias = (int32_t)(s[2] << 18) >> 18;     /* LOD_BIAS s6.8 */
    uint32_t i;

    for (i = 0; i < g_pvk.nsamplers; i++) {
        if (!memcmp(g_pvk.samplers[i].s, s, 16)) {
            *out = g_pvk.samplers[i].sampler;
            return NULL;
        }
    }
    if ((s[0] >> 15) & 1u) {
        return "unnormalised sampler coordinates";
    }
    if (u < 0 || v < 0 || w < 0) {
        return "mirror-once or half-border sampler";
    }
    if ((u == 3 || v == 3 || w == 3) && (s[3] >> 30) == 3u) {
        return "register border colour";
    }
    ci.addressModeU = u;
    ci.addressModeV = v;
    ci.addressModeW = w;
    ci.mipLodBias = MAX(-15.0f, MIN(bias / 256.0f, 15.0f));
    ci.borderColor = border[MIN(s[3] >> 30, 2u)];
    if (!mip) {
        /* keep the min/mag distinction while staying on the base level */
        ci.minLod = 0.0f;
        ci.maxLod = 0.25f;
    }
    ci.maxLod = MAX(ci.maxLod, ci.minLod);
    if (g_pvk.nsamplers == PVK_MAX_SAMPLERS ||
        g_pvk.create_sampler(g_pvk.dev, &ci, NULL, out) != VK_SUCCESS) {
        return "sampler limit";
    }
    memcpy(g_pvk.samplers[g_pvk.nsamplers].s, s, 16);
    g_pvk.samplers[g_pvk.nsamplers].sampler = *out;
    g_pvk.nsamplers++;
    return NULL;
}

static const char *resolve_image(PvkStage *s, uint32_t slot)
{
    const RdnaSpirvImage *ref = &s->spv.images[slot];
    PvkStageImage *out = &s->image[slot];
    uint32_t i, ssharp[4];

    for (i = 0; i < 8u; i++) {
        out->tsharp[i] = s->values[ref->tnode[i]];
    }
    if (!prospero_surf_parse_image(out->tsharp, &out->img)) {
        return "unsupported texture format";
    }
    out->sampler = g_pvk.point_sampler;
    if (ref->has_sampler) {
        const char *why;
        for (i = 0; i < 4u; i++) {
            ssharp[i] = s->values[ref->snode[i]];
        }
        why = sampler_for(ssharp, &out->sampler);
        if (why) {
            return why;
        }
    }
    if (!out->img.base) {
        return NULL;
    }
    if (out->img.type != 9u && out->img.type != 13u) {
        return "texture type";
    }
    if (out->img.fmt.num == RDNA_NUM_UINT || out->img.fmt.num == RDNA_NUM_SINT) {
        return "integer texture";
    }
    if (out->img.width > PVK_MAX_TEXTURE || out->img.height > PVK_MAX_TEXTURE ||
        (uint64_t)out->img.width * out->img.height > 16u * MiB) {
        return "texture too large";
    }
    if (out->img.bc && !g_pvk.features[PVK_FEAT_BC]) {
        return "no host BC support";
    }
    prospero_surf_image_range(&out->img, &out->start, &out->span);
    return NULL;
}

const char *pvk_stage_resolve(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s,
                              const uint32_t *user, uint32_t nuser)
{
    uint32_t copy[RDNA_SPIRV_MAX_USER] = { 0 };
    const char *why;
    uint32_t i;

    /* `user` may be s->user itself when a stage is resolved again. */
    nuser = MIN(nuser, RDNA_SPIRV_MAX_USER);
    memcpy(copy, user, nuser * 4u);
    memcpy(s->user, copy, sizeof(s->user));
    why = resolve_nodes(cp, vmid, s, nuser);
    for (i = 0; !why && i < s->spv.nbuffers; i++) {
        why = resolve_buffer(s, i);
    }
    for (i = 0; !why && i < s->spv.nimages; i++) {
        why = resolve_image(s, i);
    }
    return why;
}

/* Upper bound of the texel data one image needs, all levels. */
static VkDeviceSize image_upload_bytes(const ProsperoImage *img)
{
    return img->base
           ? (VkDeviceSize)img->width * img->height * 16u * 4u / 3u + 4096u
           : 0;
}

VkDeviceSize pvk_stage_arena_bytes(const PvkStage *s)
{
    VkDeviceSize total = RDNA_SPIRV_UBO_DWORDS * 4u + 4u * PVK_ALIGN;
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        total += s->buf[i].bytes + PVK_ALIGN;
    }
    for (i = 0; i < s->spv.nimages; i++) {
        total += image_upload_bytes(&s->image[i].img) + 16u * PVK_ALIGN;
    }
    return total;
}

static const char *fill_buffer(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s,
                               uint32_t slot)
{
    const RdnaSpirvBuffer *b = &s->spv.buffers[slot];
    PvkStageBuffer *buf = &s->buf[slot];
    uint8_t *map;

    if (!pvk_arena_alloc(buf->bytes, &buf->offset, &map)) {
        return "arena exhausted";
    }
    memset(map, 0, buf->bytes);
    if (!buf->span) {
        return NULL;
    }
    if (!b->typed) {
        if (!prospero_cp_mem_rw(cp, vmid, buf->base, map,
                                (unsigned)buf->span, false)) {
            return "guest buffer read failed";
        }
        if (b->written) {
            buf->shadow = g_memdup2(map, buf->span);
        }
        return NULL;
    } else {
        g_autofree uint8_t *raw = g_try_malloc(buf->span);
        uint32_t one = (buf->fmt.num == RDNA_NUM_UINT ||
                        buf->fmt.num == RDNA_NUM_SINT) ? 1u : 0x3f800000u;
        uint32_t r, i;

        if (!raw || !prospero_cp_mem_rw(cp, vmid, buf->base, raw,
                                        (unsigned)buf->span, false)) {
            return "vertex buffer read failed";
        }
        for (r = 0; r < buf->size_word; r++) {
            uint64_t at = (uint64_t)r * buf->stride + b->offset;
            uint32_t val[4], out[4];

            if (at + buf->fmt.bytes > buf->span) {
                continue;
            }
            rdna_format_unpack(&buf->fmt, raw + at, val);
            for (i = 0; i < 4u; i++) {
                uint32_t sel = buf->dst_sel[i];
                out[i] = sel >= 4u ? val[sel - 4u] : (sel == 1u ? one : 0);
            }
            memcpy(map + (size_t)r * 16u, out, 16);
        }
    }
    return NULL;
}

/* Decode a guest texture into a host image, cached until the next flush. */
static const char *texture_for(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkStageImage *s)
{
    /* T# DST_SEL to VkComponentSwizzle */
    static const uint8_t swz[8] = { 1, 2, 1, 1, 3, 4, 5, 6 };
    const ProsperoImage *img = &s->img;
    PvkTexture *t = NULL;
    uint32_t levels, first, i;
    ProsperoTexelKind kind;
    uint8_t swizzle[4] = { 0, 0, 0, 0 };
    int format;

    if (!img->base) {
        s->view = g_pvk.null_texture.view;
        return NULL;
    }
    for (i = 0; i < PVK_MAX_TEXTURES; i++) {
        PvkTexture *c = &g_pvk.textures[i];
        if (c->live && c->vmid == vmid &&
            !memcmp(c->tsharp, s->tsharp, sizeof(c->tsharp))) {
            c->used_by = g_pvk.serial;
            s->view = c->image.view;
            return NULL;
        }
    }
    for (i = 0; i < PVK_MAX_TEXTURES && !t; i++) {
        if (!g_pvk.textures[i].live &&
            g_pvk.textures[i].used_by != g_pvk.serial) {
            t = &g_pvk.textures[i];
        }
    }
    for (i = 0; i < PVK_MAX_TEXTURES && !t; i++) {
        if (g_pvk.textures[i].used_by != g_pvk.serial) {
            t = &g_pvk.textures[i];
        }
    }
    if (!t) {
        return "texture cache exhausted";
    }

    first = MIN(img->base_level, img->levels - 1u);
    levels = MIN(img->last_level, img->levels - 1u);
    levels = levels >= first ? levels - first + 1u : 1u;
    /* A host image cannot have more levels than its size allows. */
    levels = MIN(levels, 32u - clz32(MAX(MAX(1u, img->width >> first),
                                         MAX(1u, img->height >> first))));
    if (img->bc) {
        /* Native upload; DST_SEL becomes the view swizzle. */
        static const int bc_format[7][2] = {
            { 133, 134 }, { 135, 136 }, { 137, 138 }, { 139, 140 },
            { 141, 142 }, { 143, 144 }, { 145, 146 },
        };
        bool second = img->fmt.num == RDNA_NUM_SRGB ||
                      img->fmt.num == RDNA_NUM_SNORM ||
                      img->fmt.num == RDNA_NUM_FLOAT;
        format = bc_format[img->bc - 1u][second];
        kind = PROSPERO_TEXEL_BLOCKS;
        for (i = 0; i < 4u; i++) {
            swizzle[i] = swz[img->dst_sel[i] & 7u];
        }
        if (first || (img->width >> first) < 1u ||
            (img->height >> first) < 1u) {
            return "compressed texture view with a base level";
        }
    } else if (img->fmt.num == RDNA_NUM_UNORM && img->fmt.bits[0] <= 8u &&
               img->fmt.bits[1] <= 8u && img->fmt.bits[2] <= 8u &&
               img->fmt.bits[3] <= 8u) {
        format = PVK_FMT_RGBA8_UNORM;
        kind = PROSPERO_TEXEL_RGBA8;
    } else {
        format = PVK_FMT_RGBA32_SFLOAT;
        kind = PROSPERO_TEXEL_RGBA32F;
    }
    /* SAMPLED_IMAGE | SAMPLED_IMAGE_FILTER_LINEAR */
    if (!pvk_format_has(format, 0x1u | 0x1000u)) {
        return "host texture format";
    }
    t->live = false;
    if (!pvk_image_create(&t->image, MAX(1u, img->width >> first),
                          MAX(1u, img->height >> first), levels, format,
                          PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                          PVK_ASPECT_COLOR, swizzle)) {
        return "host texture allocation failed";
    }
    pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
    for (i = 0; i < levels; i++) {
        uint32_t w = MAX(1u, img->width >> (first + i));
        uint32_t h = MAX(1u, img->height >> (first + i));
        VkDeviceSize bytes = img->bc
            ? (VkDeviceSize)DIV_ROUND_UP(w, 4u) * DIV_ROUND_UP(h, 4u) *
              img->fmt.bytes
            : (VkDeviceSize)w * h * (kind == PROSPERO_TEXEL_RGBA8 ? 4u : 16u);
        VkBufferImageCopy region = {
            .imageSubresource = { PVK_ASPECT_COLOR, i, 0, 1 },
            .imageExtent = { w, h, 1 },
        };
        VkDeviceSize off;
        uint8_t *map;

        if (!pvk_arena_alloc(bytes, &off, &map)) {
            return "arena exhausted";
        }
        if (!prospero_surf_image_read_level(cp, vmid, img, first + i,
                                            img->base_array, kind, map)) {
            return "texture read failed";
        }
        region.bufferOffset = off;
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, t->image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    t->live = true;
    t->vmid = vmid;
    memcpy(t->tsharp, s->tsharp, sizeof(t->tsharp));
    t->used_by = g_pvk.serial;
    s->view = t->image.view;
    return NULL;
}

static void write_set(uint32_t set, uint32_t binding, int type,
                      const VkDescriptorBufferInfo *buffer,
                      const VkDescriptorImageInfo *image)
{
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = g_pvk.sets[set],
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = type,
        .pImageInfo = image,
        .pBufferInfo = buffer,
    };

    g_pvk.update_sets(g_pvk.dev, 1, &w, 0, NULL);
}

/*
 * Copy a stage's resources into the arena and point descriptor set `set` at
 * them. Texture uploads are recorded into `cmd` and must precede their use.
 */
const char *pvk_stage_bind(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                           PvkStage *s, uint32_t set)
{
    uint64_t clk = (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10u;
    VkDescriptorBufferInfo ubo = {
        .buffer = g_pvk.arena.buf,
        .range = RDNA_SPIRV_UBO_DWORDS * 4u,
    };
    uint32_t u[RDNA_SPIRV_UBO_DWORDS] = { 0 };
    const char *why;
    uint8_t *map;
    uint32_t i;

    for (i = 0; i < s->spv.nimages; i++) {
        why = texture_for(cp, vmid, cmd, &s->image[i]);
        if (why) {
            return why;
        }
    }
    for (i = 0; i < s->spv.nbuffers; i++) {
        why = fill_buffer(cp, vmid, s, i);
        if (why) {
            return why;
        }
    }
    memcpy(u + RDNA_SPIRV_UBO_USER, s->user, sizeof(s->user));
    for (i = 0; i < s->spv.nbuffers; i++) {
        u[RDNA_SPIRV_UBO_BUFSIZE + i] = s->buf[i].size_word;
    }
    u[RDNA_SPIRV_UBO_TIME] = (uint32_t)clk;
    u[RDNA_SPIRV_UBO_TIME + 1u] = (uint32_t)(clk >> 32);
    memcpy(u + RDNA_SPIRV_UBO_NODES, s->values, s->spv.nnodes * 4u);
    if (!pvk_arena_alloc(sizeof(u), &ubo.offset, &map)) {
        return "arena exhausted";
    }
    memcpy(map, u, sizeof(u));
    write_set(set, RDNA_SPIRV_BIND_UBO, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
              &ubo, NULL);

    for (i = 0; i < s->spv.nbuffers; i++) {
        VkDescriptorBufferInfo info = {
            g_pvk.arena.buf, s->buf[i].offset, s->buf[i].bytes
        };
        write_set(set, RDNA_SPIRV_BIND_BUFFER + i,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info, NULL);
    }
    for (i = 0; i < s->spv.nimages; i++) {
        VkDescriptorImageInfo info = {
            s->image[i].sampler, s->image[i].view, VK_IMAGE_LAYOUT_GENERAL
        };
        write_set(set, RDNA_SPIRV_BIND_IMAGE + i,
                  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL, &info);
    }
    if (s->spv.has_loop) {
        VkDescriptorBufferInfo info = { g_pvk.arena.buf, 0, 16 };
        if (!pvk_arena_alloc(16, &info.offset, &map)) {
            return "arena exhausted";
        }
        memset(map, 0, 16);
        s->status_offset = info.offset;
        write_set(set, RDNA_SPIRV_BIND_STATUS,
                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info, NULL);
    }
    return NULL;
}

void pvk_stage_release(PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < RDNA_SPIRV_MAX_BUFFERS; i++) {
        g_free(s->buf[i].shadow);
        s->buf[i].shadow = NULL;
    }
    rdna_spirv_free(&s->spv);
}

/* ----------------------------------------------------------------- compute */

typedef struct PvkComputePipeline {
    uint64_t hash;
    VkPipeline pipe;
} PvkComputePipeline;

static VkPipeline compute_pipeline(VkShaderModule mod, uint64_t hash)
{
    static PvkComputePipeline cache[PVK_MAX_MODULES];
    static uint32_t n;
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20 /* COMPUTE */,
            .module = mod,
            .pName = "main",
        },
        .layout = g_pvk.pipeline_layout,
    };
    VkPipeline pipe = 0;
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (cache[i].hash == hash) {
            return cache[i].pipe;
        }
    }
    if (n == PVK_MAX_MODULES ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &pipe) != VK_SUCCESS) {
        return 0;
    }
    cache[n].hash = hash;
    cache[n].pipe = pipe;
    n++;
    return pipe;
}

static bool ranges_overlap(uint64_t a, uint64_t na, uint64_t b, uint64_t nb)
{
    return na && nb && a < b + nb && b < a + na;
}

/*
 * Host buffers are separate copies, so a written range must not alias anything
 * else the dispatch reads.
 */
static const char *check_aliasing(const PvkStage *s)
{
    uint32_t w, i;

    for (w = 0; w < s->spv.nbuffers; w++) {
        const PvkStageBuffer *out = &s->buf[w];

        if (!s->spv.buffers[w].written) {
            continue;
        }
        for (i = 0; i < s->spv.nbuffers; i++) {
            if (i != w && ranges_overlap(out->base, out->span,
                                         s->buf[i].base, s->buf[i].span)) {
                return "written buffer aliases another buffer";
            }
        }
        for (i = 0; i < s->spv.nimages; i++) {
            if (ranges_overlap(out->base, out->span, s->image[i].start,
                               s->image[i].span)) {
                return "written buffer aliases a texture";
            }
        }
        for (i = 0; i < s->spv.nnodes; i++) {
            if (s->node_addr[i] &&
                ranges_overlap(out->base, out->span, s->node_addr[i], 4)) {
                return "dispatch rewrites its own descriptors";
            }
        }
    }
    return NULL;
}

static void write_back(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s)
{
    uint32_t w;

    for (w = 0; w < s->spv.nbuffers; w++) {
        const PvkStageBuffer *b = &s->buf[w];
        const uint8_t *now = g_pvk.arena.map + b->offset;
        uint64_t off = 0;

        if (!s->spv.buffers[w].written || !b->shadow) {
            continue;
        }
        while (off < b->span) {
            uint64_t run = off;

            while (run < b->span && memcmp(now + run, b->shadow + run, 4)) {
                run += 4u;
            }
            if (run == off) {
                off += 4u;
                continue;
            }
            if (!prospero_cp_mem_rw(cp, vmid, b->base + off,
                                    (void *)(now + off), (unsigned)(run - off),
                                    true)) {
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: write-back fault"
                              " at 0x%" PRIx64 "\n", b->base + off);
                break;
            }
            off = run;
        }
    }
}

/* Run one dispatch on the host GPU. NULL on success, else why it cannot. */
static const char *try_compute(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpPipelineState *st,
                               const uint32_t dim[3], PvkStage *s)
{
    g_autofree uint32_t *code = g_new0(uint32_t, 8192);
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS,
        .rsrc2 = st->cs_rsrc2,
    };
    static char why_buf[160];
    VkShaderModule mod;
    VkPipeline pipe;
    VkCommandBuffer cmd;
    const char *why;
    uint64_t hash;
    uint32_t i;
    int nw;

    for (i = 0; i < 3u; i++) {
        opt.local[i] = MAX(1u, st->cs_num_threads[i] & 0xffffu);
        if (st->cs_start[i]) {
            return "non-zero COMPUTE_START";
        }
        if (dim[i] > 65535u || opt.local[i] > 1024u) {
            return "dispatch exceeds host limits";
        }
    }
    if ((uint64_t)opt.local[0] * opt.local[1] * opt.local[2] > 1024u) {
        return "thread group exceeds host limits";
    }
    if (st->cs_dispatch_initiator & 2u) {
        return "partial thread groups";
    }
    nw = prospero_gpu_load_shader(cp, vmid, st->cs_pgm_addr, code, 8192);
    if (nw <= 0) {
        return "shader fetch failed";
    }
    opt.pgm_addr = st->cs_pgm_addr;
    if (!rdna_spirv_compile(code, (uint32_t)nw, &opt, &s->spv, why_buf,
                            sizeof(why_buf))) {
        return why_buf;
    }
    mod = pvk_module(&s->spv, &hash);
    pipe = mod ? compute_pipeline(mod, hash) : 0;
    if (!pipe) {
        return "host pipeline creation failed";
    }
    why = pvk_stage_resolve(cp, vmid, s, st->cs_user_data, CP_CS_USER_DATA);
    if (!why) {
        why = check_aliasing(s);
    }
    if (why) {
        return why;
    }
    if (!pvk_arena_reserve(pvk_stage_arena_bytes(s))) {
        return "host buffer allocation failed";
    }
    cmd = pvk_begin();
    why = pvk_stage_bind(cp, vmid, cmd, s, 0);
    if (why) {
        /* Finish the command buffer so it can be reused. */
        pvk_submit_wait();
        pvk_textures_invalidate();
        return why;
    }
    pvk_full_barrier(cmd);
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_pvk.pipeline_layout, 0, 1, &g_pvk.sets[0],
                        0, NULL);
    g_pvk.cmd_dispatch(cmd, dim[0], dim[1], dim[2]);
    if (!pvk_submit_wait()) {
        return "host queue submission failed";
    }
    if (s->spv.has_loop && ldl_le_p(g_pvk.arena.map + s->status_offset)) {
        return "loop exceeded the host iteration budget";
    }
    write_back(cp, vmid, s);
    /* The dispatch may have changed texture memory. */
    pvk_textures_invalidate();
    return NULL;
}

/* ----------------------------------------------------------------- backend */

static bool vk_backend_probe(void)
{
    return pvk_ensure_init();
}

static void vk_backend_flush(ProsperoGpuCp *cp)
{
    prospero_gpu_sw_backend.flush(cp);
    if (g_pvk.ready) {
        pvk_draw_flush(cp);
        pvk_textures_invalidate();
    }
}

static void vk_backend_invalidate(void)
{
    /* Modules and pipelines are keyed by their contents and stay valid. */
    prospero_gpu_sw_backend.invalidate();
}

static bool vk_backend_exec_cs(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpPipelineState *st,
                               uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                               char *err, size_t err_len)
{
    const uint32_t dim[3] = { dim_x, dim_y, dim_z };
    static unsigned logged;

    if (!dim_x || !dim_y || !dim_z) {
        return true;
    }
    if (st->cs_pgm_addr && pvk_ensure_init()) {
        g_autofree PvkStage *stage = g_new0(PvkStage, 1);
        const char *why;

        pvk_draw_flush(cp);
        why = try_compute(cp, vmid, st, dim, stage);
        pvk_stage_release(stage);
        if (!why) {
            return true;
        }
        if (logged < 32u) {
            logged++;
            qemu_log_mask(LOG_UNIMP, "prospero-vk: CS 0x%" PRIx64
                          " runs in software: %s\n", st->cs_pgm_addr, why);
        }
    }
    return prospero_gpu_sw_backend.exec_cs(cp, vmid, st, dim_x, dim_y, dim_z,
                                           err, err_len);
}

static bool vk_backend_exec_draw(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpPipelineState *st,
                                 uint32_t index_count, bool has_index_buf,
                                 uint64_t index_addr, char *err,
                                 size_t err_len)
{
    static unsigned logged;
    const char *why = "disabled by PROSPERO_VK_DRAW=0";
    const char *env = getenv("PROSPERO_VK_DRAW");

    if (!(env && !strcmp(env, "0")) && pvk_ensure_init()) {
        why = pvk_try_draw(cp, vmid, st, index_count, has_index_buf,
                           index_addr);
        if (!why) {
            return true;
        }
    }
    /* The interpreter reads guest memory: resident targets go back first. */
    vk_backend_flush(cp);
    if (logged < 32u) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-vk: DRAW ps=0x%" PRIx64
                      " runs in software: %s\n", st->ps_pgm_addr, why);
    }
    return prospero_gpu_sw_backend.exec_draw(cp, vmid, st, index_count,
                                             has_index_buf, index_addr,
                                             err, err_len);
}

const ProsperoGpuBackend prospero_gpu_vk_backend = {
    .name = "vulkan",
    .probe = vk_backend_probe,
    .exec_cs = vk_backend_exec_cs,
    .exec_draw = vk_backend_exec_draw,
    .scanout_read = NULL,
    .invalidate = vk_backend_invalidate,
    .flush = vk_backend_flush,
};
