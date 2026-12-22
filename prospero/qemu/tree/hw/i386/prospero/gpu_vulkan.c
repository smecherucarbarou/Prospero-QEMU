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
#include "qapi/error.h"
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
    if (b->buf) {
        pvk_drain();
    }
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

static bool buffer_create(PvkBuffer *b, VkDeviceSize size, VkFlags usage,
                          bool device_local)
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
    /*
     * HOST_VISIBLE | HOST_COHERENT, preferably HOST_CACHED: the CPU reads
     * every render target and written buffer back from this arena, and
     * reads from write-combined or BAR memory cost seconds per 4K target.
     */
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits,
                                     device_local ? 0x1u : 0xeu);
    if (ai.memoryTypeIndex == UINT32_MAX && !device_local) {
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0x6u);
    }
    if (ai.memoryTypeIndex == UINT32_MAX ||
        g_pvk.allocate_memory(g_pvk.dev, &ai, NULL, &b->mem) != VK_SUCCESS ||
        g_pvk.bind_buffer_memory(g_pvk.dev, b->buf, b->mem, 0) != VK_SUCCESS ||
        (!device_local &&
         g_pvk.map_memory(g_pvk.dev, b->mem, 0, size, 0, &map) != VK_SUCCESS)) {
        buffer_destroy(b);
        return false;
    }
    b->map = map;
    b->cap = size;
    return true;
}

/*
 * perf-max: draws whose results nobody on the CPU needs are submitted without
 * waiting (a wait per draw cost ~0.25 ms, ~40 times per 4K UI frame). Each
 * one owns a slot: command buffer, fence, descriptor sets, occlusion query.
 * Their arena data stays in place until all of them are complete.
 * PROSPERO_VK_DRAW_ASYNC=0 waits for every draw.
 */
#define PVK_SLOTS 32
#define PVK_TRASH 64

typedef struct PvkSlot {
    VkCommandBuffer cmd;
    VkFence fence;
    VkDescriptorSet sets[2];
    VkQueryPool query;
    ProsperoGpuCp *zpass_cp;
    bool busy;                          /* submitted, not known complete */
} PvkSlot;

static struct {
    PvkSlot slot[PVK_SLOTS];
    uint32_t n;                         /* slots created, 0 = no ring */
    uint32_t cur, last, busy;
    VkImageView trash[PVK_TRASH];
    uint32_t ntrash;
} g_ring;

static bool g_side_open;

static void slot_retire(PvkSlot *s)
{
    uint64_t samples = 0;

    if (!s->busy) {
        return;
    }
    if (s->zpass_cp && g_pvk.ready &&
        g_pvk.get_query_results(g_pvk.dev, s->query, 0, 1, sizeof(samples),
                                &samples, sizeof(samples),
                                0x1u | 0x2u /* 64, WAIT */) == VK_SUCCESS) {
        prospero_cp_zpass_add(s->zpass_cp, samples);
    }
    s->zpass_cp = NULL;
    s->busy = false;
    g_ring.busy--;
}

/* Every deferred submission is known to be complete (or the host GPU died). */
static void ring_retire_all(void)
{
    uint32_t i;

    for (i = 0; i < g_ring.n && g_ring.busy; i++) {
        /* oldest first */
        slot_retire(&g_ring.slot[(g_ring.last + 1u + i) % g_ring.n]);
    }
    for (i = 0; i < g_ring.ntrash; i++) {
        g_pvk.destroy_view(g_pvk.dev, g_ring.trash[i], NULL);
    }
    g_ring.ntrash = 0;
}

static bool slot_wait(PvkSlot *s)
{
    if (g_pvk.ready &&
        g_pvk.wait_fences(g_pvk.dev, 1, &s->fence, 1,
                          5ULL * NANOSECONDS_PER_SECOND) != VK_SUCCESS) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: deferred draw failed; host GPU "
                      "disabled\n");
        g_pvk.ready = false;
    }
    return g_pvk.ready;
}

bool pvk_drain(void)
{
    bool ok = true;

    if (g_ring.busy) {
        /* A fence covers everything submitted to the queue before it. */
        ok = slot_wait(&g_ring.slot[g_ring.last]);
        ring_retire_all();
    }
    return ok;
}

void pvk_view_retire(VkImageView view)
{
    if (g_ring.busy && g_ring.ntrash == PVK_TRASH) {
        pvk_drain();
    }
    if (g_ring.busy) {
        g_ring.trash[g_ring.ntrash++] = view;
    } else {
        g_pvk.destroy_view(g_pvk.dev, view, NULL);
    }
}

/* Grow the arena. Only valid between submissions. */
bool pvk_arena_reserve(VkDeviceSize bytes)
{
    VkDeviceSize cap = 16u * MiB;

    if (g_ring.busy && !g_side_open) {
        VkDeviceSize used = ROUND_UP(g_pvk.arena_used, PVK_ALIGN);

        if (used + bytes <= g_pvk.arena.cap) {
            g_pvk.arena_used = used;
            return true;
        }
        pvk_drain();
        /* Room for a frame's worth of draws. */
        bytes = MAX(bytes, 64u * MiB);
    }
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
    buffer_destroy(&g_pvk.dev_arena);
    /* TRANSFER_SRC|DST, UNIFORM, STORAGE, INDEX */
    if (!buffer_create(&g_pvk.arena, cap, 0x01u | 0x02u | 0x10u | 0x20u |
                       0x40u, false)) {
        return false;
    }
    /* Optional: without it shaders read the host arena over the bus. */
    buffer_create(&g_pvk.dev_arena, cap, 0x01u | 0x02u | 0x10u | 0x20u,
                  true);
    return true;
}

/*
 * perf-max: what a dispatch reads from the arena (up) and stores to it (down):
 * texture staging and read-only buffers are never needed on the other side.
 * PROSPERO_VK_CS_RANGES=0 copies the whole arena both ways.
 */
#define PVK_MIRROR_REGIONS (RDNA_SPIRV_MAX_BUFFERS + 2) /* + UBO, status */

static struct {
    VkBufferCopy up[PVK_MIRROR_REGIONS], down[PVK_MIRROR_REGIONS];
    uint32_t nup, ndown;
} g_mirror;

static bool cs_ranges_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_RANGES");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Note an arena region for the copies around the dispatch being bound. */
static void pvk_arena_mirror_add(VkDeviceSize offset, VkDeviceSize bytes,
                                 bool down)
{
    VkBufferCopy c = { offset, offset, bytes };

    if (!g_pvk.bind_buf) {
        return;
    }
    assert(g_mirror.nup < PVK_MIRROR_REGIONS);
    g_mirror.up[g_mirror.nup++] = c;
    if (down) {
        g_mirror.down[g_mirror.ndown++] = c;
    }
}

static void pvk_arena_mirror_copy(VkCommandBuffer cmd, VkBuffer src,
                                  VkBuffer dst, const VkBufferCopy *r,
                                  uint32_t n)
{
    VkBufferCopy all = { 0, 0, g_pvk.arena_used };

    if (!cs_ranges_enabled()) {
        r = &all;
        n = all.size != 0;
    }
    if (n) {
        g_pvk.cmd_copy_buffer(cmd, src, dst, n, r);
    }
}

/*
 * Mirror the arena into device-local memory for a dispatch: shaders then
 * access VRAM instead of host memory across PCIe. Descriptors bound while
 * pvk_arena_mirror_begin() is active point at the mirror at equal offsets.
 */
static bool pvk_arena_mirror_begin(void)
{
    if (!g_pvk.dev_arena.buf || g_pvk.dev_arena.cap < g_pvk.arena.cap) {
        return false;
    }
    g_pvk.bind_buf = g_pvk.dev_arena.buf;
    g_mirror.nup = g_mirror.ndown = 0;
    return true;
}

static void pvk_arena_mirror_upload(VkCommandBuffer cmd)
{
    g_pvk.bind_buf = 0;
    pvk_arena_mirror_copy(cmd, g_pvk.arena.buf, g_pvk.dev_arena.buf,
                          g_mirror.up, g_mirror.nup);
    pvk_full_barrier(cmd);
}

static void pvk_arena_mirror_download(VkCommandBuffer cmd)
{
    pvk_full_barrier(cmd);
    pvk_arena_mirror_copy(cmd, g_pvk.dev_arena.buf, g_pvk.arena.buf,
                          g_mirror.down, g_mirror.ndown);
}

static VkBuffer bind_buffer(void)
{
    return g_pvk.bind_buf ? g_pvk.bind_buf : g_pvk.arena.buf;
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
    if (image->img) {
        pvk_drain();
    }
    /* Cached framebuffers may reference this view; handles get recycled. */
    pvk_fb_cache_flush();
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

    if (g_ring.n && !g_side_open) {
        PvkSlot *s = &g_ring.slot[g_ring.cur];

        if (s->busy) {
            g_ring.cur = (g_ring.cur + 1u) % g_ring.n;
            s = &g_ring.slot[g_ring.cur];
            if (s->busy) {
                slot_wait(s);
                slot_retire(s);
            }
        }
        g_pvk.cmd = s->cmd;
        g_pvk.fence = s->fence;
        g_pvk.query = s->query;
        memcpy(g_pvk.sets, s->sets, sizeof(g_pvk.sets));
    }
    g_pvk.serial++;
    if (g_pvk.begin_command_buffer(g_pvk.cmd, &bi) != VK_SUCCESS) {
        g_pvk.ready = false;
    }
    pvk_full_barrier(g_pvk.cmd);
    return g_pvk.cmd;
}

static bool submit(bool wait)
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
        (wait &&
         g_pvk.wait_fences(g_pvk.dev, 1, &g_pvk.fence, 1,
                           5ULL * NANOSECONDS_PER_SECOND) != VK_SUCCESS)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: submission failed; host GPU "
                      "disabled\n");
        g_pvk.ready = false;
        return false;
    }
    return true;
}

bool pvk_submit_wait(void)
{
    bool ok = submit(true);

    if (!g_side_open) {
        ring_retire_all();
    }
    return ok;
}

bool pvk_submit_defer(ProsperoGpuCp *zpass_cp)
{
    static int on = -1;
    PvkSlot *s = &g_ring.slot[g_ring.cur];
    bool ok;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_DRAW_ASYNC");
        on = !(e && e[0] == '0');
    }
    assert(!g_side_open && !s->busy);
    ok = submit(!on);
    if (!ok) {
        ring_retire_all();
        return false;
    }
    s->zpass_cp = zpass_cp;
    s->busy = true;
    g_ring.busy++;
    g_ring.last = g_ring.cur;
    if (!on) {
        ring_retire_all();
    }
    return true;
}

static struct {
    PvkBuffer arena, dev_arena;
    VkBuffer bind_buf;
    VkDeviceSize arena_used;
    VkCommandBuffer cmd;
    VkFence fence;
    uint64_t serial;
} g_side;

static void side_swap(void)
{
#define SWAP(f) do {                                                    \
        typeof(g_side.f) t_ = g_side.f;                                 \
        g_side.f = g_pvk.f;                                             \
        g_pvk.f = t_;                                                   \
    } while (0)
    SWAP(arena);
    SWAP(dev_arena);
    SWAP(bind_buf);
    SWAP(arena_used);
    SWAP(cmd);
    SWAP(fence);
    SWAP(serial);
#undef SWAP
}

bool pvk_side_begin(void)
{
    /* Nesting would swap the wrong state. */
    if (g_side_open) {
        return false;
    }
    if (!g_side.fence) {
        VkCommandBufferAllocateInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_pvk.pool,
            .commandBufferCount = 1,
        };
        VkFenceCreateInfo fi = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO
        };

        if ((!g_side.cmd &&
             g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                            &g_side.cmd) != VK_SUCCESS) ||
            g_pvk.create_fence(g_pvk.dev, &fi, NULL,
                               &g_side.fence) != VK_SUCCESS) {
            return false;
        }
    }
    side_swap();
    g_side_open = true;
    return true;
}

void pvk_side_end(void)
{
    g_side_open = false;
    side_swap();
}

#define PVK_FMT_CACHE 256

static struct {
    bool valid;
    uint32_t optimal;
} g_fmt_cache[PVK_FMT_CACHE];

static void format_cache_reset(void)
{
    memset(g_fmt_cache, 0, sizeof(g_fmt_cache));
}

bool pvk_format_has(int format, uint32_t features)
{
    uint32_t props[3] = { 0 };      /* linear, optimal, buffer */

    if (format >= 0 && format < PVK_FMT_CACHE) {
        if (!g_fmt_cache[format].valid) {
            g_pvk.get_format_properties(g_pvk.phys, format, props);
            g_fmt_cache[format].optimal = props[1];
            g_fmt_cache[format].valid = true;
        }
        return (g_fmt_cache[format].optimal & features) == features;
    }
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
    LOAD(cmd_blit, "vkCmdBlitImage");
    LOAD(cmd_copy_buffer, "vkCmdCopyBuffer");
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
        PVK_FEAT_VERTEX_STORES,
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
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * PVK_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          2 * PVK_SLOTS * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          2 * PVK_SLOTS * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2 * PVK_SLOTS,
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
    memset(&g_ring, 0, sizeof(g_ring));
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
    for (i = 0; i < PVK_SLOTS; i++) {
        PvkSlot *s = &g_ring.slot[i];

        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           &s->cmd) != VK_SUCCESS ||
            g_pvk.create_fence(g_pvk.dev, &fi, NULL,
                               &s->fence) != VK_SUCCESS ||
            g_pvk.allocate_sets(g_pvk.dev, &dsi, s->sets) != VK_SUCCESS ||
            g_pvk.create_query_pool(g_pvk.dev, &qpi, NULL,
                                    &s->query) != VK_SUCCESS) {
            return false;
        }
    }
    g_ring.n = PVK_SLOTS;
    if (g_pvk.create_sampler(g_pvk.dev, &si, NULL,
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
    format_cache_reset();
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
    if (getenv("PROSPERO_VK_DUMP_SPV")) {
        g_autofree char *path = g_strdup_printf(
            "%s/%016" PRIx64 ".spv", getenv("PROSPERO_VK_DUMP_SPV"), h);

        g_file_set_contents(path, (const char *)spv->words,
                            (gssize)ci.codeSize, NULL);
    }
    g_pvk.modules[g_pvk.nmodules].hash = h;
    g_pvk.modules[g_pvk.nmodules].words = spv->count;
    g_pvk.modules[g_pvk.nmodules].mod = mod;
    g_pvk.nmodules++;
    return mod;
}

/* Content-addressed SPIR-V translation cache (avoids re-compiling hot shaders). */
#define PVK_MAX_SPV_CACHE 128u

typedef struct PvkSpvCacheEntry {
    bool valid;
    uint64_t key_hash;
    uint32_t code_words;
    uint32_t *code;
    RdnaSpirvOptions opt;
    RdnaSpirvModule spv;
    uint64_t spv_hash;
    VkShaderModule mod;
    VkDevice mod_dev;
    /* perf-max: where it was last fetched from (fast re-validation) */
    uint64_t last_addr;
    uint8_t last_vmid;
} PvkSpvCacheEntry;

static PvkSpvCacheEntry g_spv_cache[PVK_MAX_SPV_CACHE];
static uint32_t g_spv_cache_next;

static uint64_t fnv1a_bytes(uint64_t h, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 1099511628211ULL;
    }
    return h;
}

static void normalize_spirv_opt(RdnaSpirvOptions *dst,
                                const RdnaSpirvOptions *src, uint64_t addr)
{
    memset(dst, 0, sizeof(*dst));
    dst->stage = src->stage;
    dst->pgm_addr = addr;
    memcpy(dst->local, src->local, sizeof(dst->local));
    dst->rsrc2 = src->rsrc2;
    dst->set = src->set;
    dst->ngg = src->ngg ? true : false;
    dst->nparams = src->nparams;
    dst->mrt_mask = src->mrt_mask;
    dst->col_format = src->col_format;
    dst->ps_input_addr = src->ps_input_addr;
    memcpy(dst->ps_input_cntl, src->ps_input_cntl, sizeof(dst->ps_input_cntl));
}

static void spv_cache_take(PvkSpvCacheEntry *e, PvkStage *out)
{
    if (g_pvk.ready && (!e->mod || e->mod_dev != g_pvk.dev)) {
        e->mod = pvk_module(&e->spv, &e->spv_hash);
        e->mod_dev = g_pvk.dev;
    }
    out->spv = e->spv;
    out->spv_borrowed = true;
    out->spv_hash = e->spv_hash;
    out->spv_mod = (g_pvk.ready && e->mod_dev == g_pvk.dev) ? e->mod : 0;
}

const char *pvk_stage_compile_cached(ProsperoGpuCp *cp, uint8_t vmid,
                                     uint64_t addr,
                                     const RdnaSpirvOptions *opt,
                                     PvkStage *out)
{
    static uint32_t code_scratch[PROSPERO_MAX_SHADER_DWORDS];
    static char why[160];
    RdnaSpirvOptions o;
    RdnaSpirvModule tmp;
    uint64_t h = 14695981039346656037ULL;
    uint32_t i;
    int nw;

    int64_t prof_t = prospero_gpu_prof_now();

    normalize_spirv_opt(&o, opt, addr);
    /*
     * perf-max: the program last fetched from this address is usually still
     * there. Comparing it in place skips the chunked fetch, whose extent scan
     * reruns over the whole program after every 64 dwords.
     */
    for (i = 0; i < PVK_MAX_SPV_CACHE; i++) {
        PvkSpvCacheEntry *e = &g_spv_cache[i];
        if (e->valid && e->last_addr == addr && e->last_vmid == vmid &&
            !memcmp(&e->opt, &o, sizeof(o)) &&
            prospero_cp_mem_equal(cp, vmid, addr, e->code,
                                  (uint64_t)e->code_words * 4u)) {
            spv_cache_take(e, out);
            prospero_gpu_prof_add(PROSPERO_PROF_SPV_FAST, prof_t);
            return NULL;
        }
    }

    nw = prospero_gpu_load_shader(cp, vmid, addr, code_scratch,
                                  PROSPERO_MAX_SHADER_DWORDS);
    if (nw <= 0) {
        return "shader fetch failed";
    }
    h = fnv1a_bytes(h, &o, sizeof(o));
    h = fnv1a_bytes(h, code_scratch, (size_t)nw * 4u);

    for (i = 0; i < PVK_MAX_SPV_CACHE; i++) {
        PvkSpvCacheEntry *e = &g_spv_cache[i];
        if (e->valid && e->key_hash == h && e->code_words == (uint32_t)nw &&
            !memcmp(&e->opt, &o, sizeof(o)) &&
            !memcmp(e->code, code_scratch, (size_t)nw * 4u)) {
            e->last_addr = addr;
            e->last_vmid = vmid;
            spv_cache_take(e, out);
            return NULL;
        }
    }

    if (getenv("PROSPERO_VK_DUMP_SPV")) {
        /* options, then the program: input for a translation offline */
        g_autofree char *path = g_strdup_printf(
            "%s/%016" PRIx64 ".rdna", getenv("PROSPERO_VK_DUMP_SPV"), h);
        g_autoptr(GByteArray) both = g_byte_array_new();

        g_byte_array_append(both, (const uint8_t *)&o, sizeof(o));
        g_byte_array_append(both, (const uint8_t *)code_scratch, nw * 4u);
        g_file_set_contents(path, (const char *)both->data, both->len, NULL);
    }
    prof_t = prospero_gpu_prof_now();
    if (!rdna_spirv_compile(code_scratch, (uint32_t)nw, &o, &tmp, why,
                            sizeof(why))) {
        prospero_gpu_prof_add(PROSPERO_PROF_SPV_MISS, prof_t);
        return why;
    }
    prospero_gpu_prof_add(PROSPERO_PROF_SPV_MISS, prof_t);

    PvkSpvCacheEntry *e = &g_spv_cache[g_spv_cache_next % PVK_MAX_SPV_CACHE];
    g_spv_cache_next++;
    if (e->valid) {
        g_free(e->code);
        rdna_spirv_free(&e->spv);
    }
    memset(e, 0, sizeof(*e));
    e->valid = true;
    e->key_hash = h;
    e->code_words = (uint32_t)nw;
    e->code = g_memdup2(code_scratch, (size_t)nw * 4u);
    e->opt = o;
    e->spv = tmp;
    e->last_addr = addr;
    e->last_vmid = vmid;
    if (g_pvk.ready) {
        e->mod = pvk_module(&e->spv, &e->spv_hash);
        e->mod_dev = g_pvk.dev;
    }

    out->spv = e->spv;
    out->spv_borrowed = true;
    out->spv_hash = e->spv_hash;
    out->spv_mod = e->mod;
    return NULL;
}

/* --------------------------------------------------------------- resources */

void pvk_textures_invalidate(void)
{
    uint32_t i;

    for (i = 0; i < PVK_MAX_TEXTURES; i++) {
        if (!g_pvk.ready) {
            g_pvk.textures[i].live = false;
            g_pvk.textures[i].stale = false;
            g_pvk.textures[i].has_hash = false;
        } else if (g_pvk.textures[i].live) {
            g_pvk.textures[i].stale = true;
        }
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
        if (n->kind == RDNA_NODE_BUFLOAD) {
            const RdnaSpirvBuffer *b = &s->spv.buffers[n->lo];
            ProsperoVkVSharp desc;
            uint32_t v[4], j;
            int64_t off = (int64_t)(int32_t)n->value;

            for (j = 0; j < 4u; j++) {
                v[j] = s->values[b->node[j]];
            }
            prospero_vk_parse_vsharp(v, &desc);
            if (desc.base && off >= 0 && (uint64_t)off + 4u <= desc.byte_size) {
                addr = (desc.base + (uint64_t)off) & ~3ULL;
                if (!prospero_cp_read_u32(cp, vmid, addr, &s->values[i])) {
                    return "descriptor read fault";
                }
                s->node_addr[i] = addr;
            } else {
                s->values[i] = 0;
                s->node_addr[i] = 0;
            }
            continue;
        }
#define NODE(i) ((i) == RDNA_SPIRV_NO_NODE ? 0u : s->values[i])
        if (n->kind >= RDNA_NODE_ALU) {
            uint32_t a = NODE(n->lo), b = NODE(n->hi), x = NODE(n->x);
            uint64_t val = 0;
            int flag = 0;

            switch (n->kind) {
            case RDNA_NODE_ALU:
                rdna_eval_alu(n->value, false, a, b, x, 0, &val, &flag);
                break;
            case RDNA_NODE_ALU64:
            case RDNA_NODE_ALU64_HI:
                rdna_eval_alu(n->value, true, (uint64_t)x << 32 | a, b, 0, 0,
                              &val, &flag);
                val >>= n->kind == RDNA_NODE_ALU64_HI ? 32 : 0;
                break;
            case RDNA_NODE_CMP:
                val = rdna_eval_cmp(n->value & 0xffu, n->value >> 8, a, b);
                break;
            case RDNA_NODE_SELECT:
                val = x ? a : b;
                break;
            }
            s->values[i] = (uint32_t)val;
            s->node_addr[i] = 0;
            continue;
        }
#undef NODE
        addr = ((uint64_t)s->values[n->hi] << 32 | s->values[n->lo]) &
               0xffffffffffffULL;
        if (n->kind == RDNA_NODE_LOADX) {
            /* May sit on a path this draw does not take: no fault. */
            addr = (addr + (uint64_t)(int64_t)(int32_t)n->value +
                    s->values[n->x]) & ~3ULL;
            if (!prospero_cp_read_u32(cp, vmid, addr, &s->values[i])) {
                s->values[i] = 0;
                addr = 0;
            }
            s->node_addr[i] = addr;
            continue;
        }
        addr = (addr + (uint64_t)(int64_t)(int32_t)n->value) & ~3ULL;
        if (!prospero_cp_read_u32(cp, vmid, addr, &s->values[i])) {
            return "descriptor read fault";
        }
        s->node_addr[i] = addr;
    }
    return NULL;
}

static const char *resolve_buffer(ProsperoGpuCp *cp, uint8_t vmid,
                                  PvkStage *s, uint32_t slot)
{
    const RdnaSpirvBuffer *b = &s->spv.buffers[slot];
    PvkStageBuffer *out = &s->buf[slot];
    ProsperoVkVSharp desc;
    uint32_t v[4], i;

    if (b->image) {
        uint32_t t[8];

        for (i = 0; i < 4u; i++) {
            t[i] = s->values[b->node[i]];
            t[i + 4u] = s->values[b->image_node[i]];
        }
        out->base = out->span = out->size_word = out->stride = 0;
        out->bytes = 16u;
        if (!prospero_surf_parse_image(t, &out->img)) {
            return "unsupported format of a stored image";
        }
        if (!out->img.base) {
            return NULL;                /* stores are dropped */
        }
        if (out->img.type != 9u || out->img.bc || out->img.base_level ||
            out->img.samples_log2) {
            return "kind of stored image";
        }
        if ((uint64_t)out->img.width * out->img.height > PVK_MAX_RECORDS) {
            return "stored image too large";
        }
        prospero_surf_image_range(&out->img, &out->base, &out->span);
        out->size_word = out->img.width * out->img.height;
        out->bytes = (VkDeviceSize)out->size_word *
                     RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;
        return NULL;
    }
    if (b->raw_ptr) {
        uint64_t base = ((uint64_t)s->values[b->node[1]] << 32 |
                         s->values[b->node[0]]) & 0xffffffffffffULL;
        uint64_t limit = 64u * KiB;
        uint64_t span = 0;
        uint32_t probe;

        if (!base) {
            out->base = 0;
            out->stride = 0;
            out->span = 0;
            out->size_word = 0;
            out->bytes = 16u;
            return NULL;
        }
        if (base & 3u) {
            return "pointer buffer is unaligned";
        }
        while (span < limit) {
            uint64_t page_end = ((base + span) & ~0xfffULL) + 0x1000ULL;
            uint64_t chunk = MIN(limit - span, page_end - (base + span));
            if (!prospero_cp_read_u32(cp, vmid, base + span, &probe)) {
                break;
            }
            span += chunk;
        }
        if (!span) {
            return "pointer buffer read fault";
        }
        span &= ~3ULL;
        out->base = base;
        out->stride = 0;
        out->span = span;
        out->size_word = (uint32_t)span;
        out->bytes = MAX(span, 16u);
        return NULL;
    }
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
        if (b->typed_store && !desc.stride) {
            /* every index aliases one element; leave it to the interpreter */
            return "typed store without a record stride";
        }
        records = desc.stride ? desc.num_records
                  : desc.num_records >= (uint64_t)b->offset + out->fmt.bytes;
        if (!desc.base) {
            records = 0;
        }
        if (records > PVK_MAX_RECORDS) {
            return "vertex buffer too large to convert";
        }
        if (b->soffset != RDNA_SPIRV_NO_NODE) {
            out->base += s->values[b->soffset];
        }
        out->span = records ? (records - 1u) * desc.stride + b->offset +
                              out->fmt.bytes : 0;
        out->size_word = (uint32_t)records;
        out->bytes = MAX(records * (b->typed_store
                                    ? RDNA_SPIRV_STORE_RECORD_DWORDS * 4u
                                    : 16u), 16u);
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
        why = resolve_buffer(cp, vmid, s, i);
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

/*
 * Shadows are released after every dispatch; a fresh allocation of this size
 * would fault in each page again. Under the backend lock.
 */
#define PVK_SHADOWS 8

static struct {
    uint8_t *mem;
    size_t cap;
    bool used;
} g_shadow[PVK_SHADOWS];

static uint8_t *shadow_get(size_t len)
{
    int i, pick = -1;

    for (i = 0; i < PVK_SHADOWS; i++) {
        if (!g_shadow[i].used &&
            (pick < 0 || (g_shadow[i].cap >= len &&
                          (g_shadow[pick].cap < len ||
                           g_shadow[i].cap < g_shadow[pick].cap)))) {
            pick = i;
        }
    }
    if (pick < 0) {
        return g_malloc(len);
    }
    if (g_shadow[pick].cap < len) {
        g_free(g_shadow[pick].mem);
        g_shadow[pick].mem = g_malloc(len);
        g_shadow[pick].cap = len;
    }
    g_shadow[pick].used = true;
    return g_shadow[pick].mem;
}

static void shadow_put(uint8_t *mem)
{
    int i;

    for (i = 0; mem && i < PVK_SHADOWS; i++) {
        if (g_shadow[i].mem == mem) {
            g_shadow[i].used = false;
            return;
        }
    }
    g_free(mem);
}

/*
 * perf-max: one 32-bit integer or float component is the same dword in memory
 * and in a register, so rdna_format_unpack/pack reduce to a copy.
 */
static bool format_is_dword(const RdnaFormat *f)
{
    return f->bytes == 4u && f->ncomp == 1u && f->bits[0] == 32u &&
           (f->num == RDNA_NUM_UINT || f->num == RDNA_NUM_SINT ||
            f->num == RDNA_NUM_FLOAT);
}

/* ------------------------------------------------ resident compute buffers */

/*
 * perf-max: a raw buffer of a dispatch stays in device memory, so a chain of
 * dispatches neither reloads it nor stores it in between. Under backend_lock.
 *  - valid: VRAM holds what guest RAM holds, or newer when pending.
 *  - pending: VRAM holds results RAM lacks (relative to the shadow). They must
 *    be stored whatever valid says; only loss of the host device drops them.
 *  - shadow: RAM's bytes at the last load or store (written buffers only).
 * A guest page has no two diverging pending copies (buffer or target) of the
 * same bytes: every load reads guest memory through prospero_cp_*, which
 * stores overlapping pending copies first.
 * PROSPERO_VK_CS_KEEP_BUF=0 disables; PROSPERO_VK_CS_KEEP_MIN: bytes.
 */
#define PVK_RES_BUFS 8u
#define PVK_RES_RUNS (PROSPERO_PENDING_BUFFERS / PVK_RES_BUFS)
#define PVK_RES_MAX (32u * MiB)

struct PvkResBuf {
    bool valid;
    bool pending;
    bool has_shadow;
    uint8_t vmid;
    uint64_t base, span;
    PvkBuffer dev;              /* second half: backup for loop shaders */
    uint8_t *shadow;
    size_t shadow_cap;
    ProsperoMemWatch watch;
    int nruns;                  /* guest-physical runs behind the range */
    ProsperoPhysRun run[PVK_RES_RUNS];
    uint64_t used_by, stamp;
};

static PvkResBuf g_res[PVK_RES_BUFS];
static uint64_t g_res_stamp;
/* The buffer being validated: asking about its memory must not store it. */
static const PvkResBuf *g_buf_checking;

static bool res_buf_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_KEEP_BUF");
        on = !(e && e[0] == '0');
    }
    return on && prospero_dirty_ops;
}

static uint64_t res_buf_min(void)
{
    static int64_t min = -1;

    if (min < 0) {
        const char *e = getenv("PROSPERO_VK_CS_KEEP_MIN");
        min = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT64_MAX) : 64 * KiB;
    }
    return min;
}

static bool res_buf_store(ProsperoGpuCp *cp, PvkResBuf *s)
{
    int64_t t = prospero_gpu_prof_now();
    bool ok = false;
    ProsperoMemWatch w;
    VkDeviceSize off;
    uint8_t *map;

    if (!s->pending) {
        return true;
    }
    if (!g_pvk.ready) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: pending buffer lost with the "
                      "host device\n");
        s->pending = s->valid = false;
        pvk_publish_pending();
        return false;
    }
    /* Nothing is lost if this fails: the copy stays pending. */
    if (!pvk_side_begin()) {
        return false;
    }
    /* First, so the accesses below do not come back here. */
    s->pending = false;
    pvk_publish_pending();
    if (!pvk_arena_reserve(s->span + 4096u) ||
        !pvk_arena_alloc(s->span, &off, &map)) {
        s->pending = true;
        pvk_publish_pending();
        pvk_side_end();
        return false;
    }
    {
        VkCommandBuffer cmd = pvk_begin();
        VkBufferCopy c = { 0, off, s->span };

        g_pvk.cmd_copy_buffer(cmd, s->dev.buf, g_pvk.arena.buf, 1, &c);
    }
    if (pvk_submit_wait()) {
        ok = prospero_cp_phys_merge(cp, s->run, s->nruns, map, s->shadow);
    }
    if (ok) {
        memcpy(s->shadow, map, s->span);
    }
    pvk_side_end();
    if (!ok) {
        s->valid = false;
        return false;
    }
    /*
     * The watch is taken before the comparison, so a write between the two is
     * seen later. A difference means somebody else wrote there meanwhile: the
     * next use loads it again.
     */
    if (s->valid &&
        prospero_cp_mem_watch(cp, s->vmid, s->base, s->span, &w, NULL) &&
        w.map == s->watch.map &&
        prospero_cp_mem_equal(cp, s->vmid, s->base, s->shadow, s->span)) {
        s->watch = w;
    } else {
        s->valid = false;
    }
    prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
    return true;
}

static bool res_buf_current(ProsperoGpuCp *cp, const PvkResBuf *s)
{
    const PvkResBuf *outer = g_buf_checking;
    bool ok;

    g_buf_checking = s;
    ok = prospero_cp_mem_unchanged(cp, s->vmid, s->base, s->span, &s->watch);
    g_buf_checking = outer;
    return ok;
}

/*
 * The VRAM copy to bind for `buf`, loading it through `cmd` when needed. NULL
 * with *why unset: use the arena.
 */
static PvkResBuf *res_buf_get(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, const PvkStageBuffer *buf,
                              bool written, const char **why)
{
    PvkResBuf *s = NULL, *found = NULL;
    VkDeviceSize need, cap, off;
    ProsperoPhysRun run[PVK_RES_RUNS];
    ProsperoMemWatch watch;
    bool again;
    uint8_t *map;
    uint32_t i;
    int nruns;

    *why = NULL;
    if (!res_buf_enabled() || buf->span < res_buf_min() ||
        buf->span > PVK_RES_MAX || !g_pvk.bind_buf) {
        return NULL;
    }
    for (i = 0; i < PVK_RES_BUFS && !found; i++) {
        PvkResBuf *o = &g_res[i];

        /* One already bound by this dispatch is taken even when stale. */
        if ((o->valid || o->pending || o->used_by == g_pvk.serial) &&
            o->vmid == vmid && o->base == buf->base && o->span == buf->span) {
            found = o;
        }
    }
    s = found;
    if (s) {
        if (s->valid && res_buf_current(cp, s) &&
            (!written || (s->has_shadow && s->nruns > 0))) {
            s->used_by = g_pvk.serial;
            s->stamp = ++g_res_stamp;
            prospero_gpu_prof_add(PROSPERO_PROF_CS_KEEP,
                                  prospero_gpu_prof_now());
            return s;
        }
    } else {
        /* Never one this dispatch's descriptors point at. */
        for (i = 0; i < PVK_RES_BUFS; i++) {
            PvkResBuf *o = &g_res[i];

            if (o->used_by == g_pvk.serial) {
                continue;
            }
            if (!o->valid && !o->pending) {
                s = o;
                break;
            }
            if (!s || o->stamp < s->stamp) {
                s = o;
            }
        }
        if (!s) {
            return NULL;
        }
    }
    if (!res_buf_store(cp, s)) {
        *why = "pending buffer store failed";
        return NULL;
    }
    s->valid = false;
    again = s->used_by == g_pvk.serial;

    /* Before the contents are read. */
    if (!prospero_cp_mem_watch(cp, vmid, buf->base, buf->span, &watch, NULL)) {
        return NULL;
    }
    nruns = prospero_cp_phys_runs(cp, vmid, buf->base, buf->span, run,
                                  PVK_RES_RUNS);
    if (written && nruns <= 0) {
        return NULL;
    }
    need = ROUND_UP(buf->span, 256u) * 2u;
    if (s->dev.cap < need) {
        for (cap = 128u * KiB; cap < need; cap *= 2u) {
        }
        buffer_destroy(&s->dev);
        /* TRANSFER_SRC|DST, STORAGE */
        if (!buffer_create(&s->dev, cap, 0x01u | 0x02u | 0x20u, true)) {
            return NULL;
        }
    }
    if (!pvk_arena_alloc(buf->bytes, &off, &map)) {
        *why = "arena exhausted";
        return NULL;
    }
    if (!prospero_cp_mem_rw(cp, vmid, buf->base, map, (unsigned)buf->span,
                            false)) {
        *why = "guest buffer read failed";
        return NULL;
    }
    /* The descriptor may be longer than the guest range: zeros there. */
    if (buf->bytes > buf->span) {
        memset(map + buf->span, 0, buf->bytes - buf->span);
    }
    if (written) {
        if (s->shadow_cap < buf->span) {
            g_free(s->shadow);
            s->shadow = g_malloc(buf->span);
            s->shadow_cap = buf->span;
        }
        memcpy(s->shadow, map, buf->span);
    }
    {
        VkBufferCopy c = { off, 0, buf->bytes };

        if (again) {
            pvk_full_barrier(cmd);      /* after the earlier copy */
        }
        g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, s->dev.buf, 1, &c);
    }
    s->has_shadow = written;
    s->vmid = vmid;
    s->base = buf->base;
    s->span = buf->span;
    s->watch = watch;
    s->nruns = nruns;
    if (nruns > 0) {
        memcpy(s->run, run, nruns * sizeof(run[0]));
    }
    s->valid = true;
    s->used_by = g_pvk.serial;
    s->stamp = ++g_res_stamp;
    {
        static unsigned logged;

        if (logged++ < 16u) {
            qemu_log("prospero-vk: buffer 0x%" PRIx64 " vmid=%u (%" PRIu64
                     " bytes) kept in VRAM\n", s->base, vmid, s->span);
        }
    }
    return s;
}

int pvk_buf_pending_runs(ProsperoPhysRun *out)
{
    int n = 0;
    uint32_t i;

    for (i = 0; i < PVK_RES_BUFS; i++) {
        const PvkResBuf *s = &g_res[i];

        if (s->pending) {
            memcpy(out + n, s->run, s->nruns * sizeof(out[0]));
            n += s->nruns;
        }
    }
    return n;
}

static bool res_buf_hits(const PvkResBuf *s, const ProsperoPhysRun *run, int n)
{
    int i, j;

    for (i = 0; i < s->nruns; i++) {
        for (j = 0; j < n; j++) {
            if (s->run[i].lo < run[j].hi && run[j].lo < s->run[i].hi) {
                return true;
            }
        }
    }
    return false;
}

bool pvk_buf_sync_runs(ProsperoGpuCp *cp, const ProsperoPhysRun *run, int n)
{
    bool ok = true;
    uint32_t i;

    for (i = 0; i < PVK_RES_BUFS; i++) {
        PvkResBuf *s = &g_res[i];

        if (s->pending && (n <= 0 || res_buf_hits(s, run, n))) {
            ok &= res_buf_store(cp, s);
        }
    }
    return ok;
}

bool pvk_buf_store_all(ProsperoGpuCp *cp)
{
    return pvk_buf_sync_runs(cp, NULL, 0);
}

bool pvk_buf_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };
    bool ok = true;
    uint32_t i;

    for (i = 0; i < PVK_RES_BUFS; i++) {
        PvkResBuf *s = &g_res[i];

        if (s != g_buf_checking && s->pending && res_buf_hits(s, &r, 1)) {
            ok &= res_buf_store(cp, s);
        }
    }
    return ok;
}

/* Four half floats: the compositor's colour tables, 20480 texels a frame. */
static bool format_is_half4(const RdnaFormat *f)
{
    return f->bytes == 8u && f->ncomp == 4u && f->num == RDNA_NUM_FLOAT &&
           f->bits[0] == 16u && f->bits[1] == 16u && f->bits[2] == 16u &&
           f->bits[3] == 16u;
}

static const uint32_t *half_table(void)
{
    static uint32_t *table;

    if (!table) {
        uint32_t i;

        table = g_new(uint32_t, 65536);
        for (i = 0; i < 65536u; i++) {
            float f = rdna_f16_to_f32((uint16_t)i);
            memcpy(&table[i], &f, 4);
        }
    }
    return table;
}

static const char *fill_buffer(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkStage *s, uint32_t slot)
{
    const RdnaSpirvBuffer *b = &s->spv.buffers[slot];
    PvkStageBuffer *buf = &s->buf[slot];
    uint8_t *map;

    buf->res = NULL;
    if (buf->span && !b->typed && (!b->raw_ptr || b->written)) {
        const char *why;

        buf->res = res_buf_get(cp, vmid, cmd, buf, b->written, &why);
        if (why || buf->res) {
            return why;
        }
    }
    if (!pvk_arena_alloc(buf->bytes, &buf->offset, &map)) {
        return "arena exhausted";
    }
    if (!buf->span || b->typed) {
        memset(map, 0, buf->bytes);
    } else if (buf->bytes > buf->span) {
        memset(map + buf->span, 0, buf->bytes - buf->span);
    }
    if (!buf->span || b->image) {
        return NULL;
    }
    if (!b->typed) {
        if (!prospero_cp_mem_rw(cp, vmid, buf->base, map,
                                (unsigned)buf->span, false)) {
            return "guest buffer read failed";
        }
        if (b->written) {
            buf->shadow = shadow_get(buf->span);
            memcpy(buf->shadow, map, buf->span);
        }
        return NULL;
    } else if (b->typed_store) {
        /* Compute read/write layout: raw components, marker, one. */
        g_autofree uint8_t *raw = g_try_malloc(buf->span);
        uint32_t one = (buf->fmt.num == RDNA_NUM_UINT ||
                        buf->fmt.num == RDNA_NUM_SINT) ? 1u : 0x3f800000u;
        bool dword = format_is_dword(&buf->fmt);
        const uint32_t *half = format_is_half4(&buf->fmt) ? half_table() : NULL;
        uint32_t r;

        if (!raw || !prospero_cp_mem_rw(cp, vmid, buf->base, raw,
                                        (unsigned)buf->span, false)) {
            return "typed buffer read failed";
        }
        if (!b->loaded) {
            return NULL;        /* only stored to: markers start at zero */
        }
        for (r = 0; r < buf->size_word; r++) {
            uint8_t *rec = map + (size_t)r * RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;
            uint64_t at = (uint64_t)r * buf->stride + b->offset;
            uint32_t val[4];

            if (dword && at + 4u <= buf->span) {
                stl_le_p(rec, ldl_le_p(raw + at));
                stl_le_p(rec + 12, one);
            } else if (half && at + 8u <= buf->span) {
                uint32_t i;

                for (i = 0; i < 4u; i++) {
                    stl_le_p(rec + i * 4u, half[lduw_le_p(raw + at + i * 2u)]);
                }
            } else if (at + buf->fmt.bytes <= buf->span) {
                rdna_format_unpack(&buf->fmt, raw + at, val);
                memcpy(rec, val, 16);
            }
            stl_le_p(rec + 20, one);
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

/*
 * perf-max: a Vulkan format with the same memory layout as a non-BC guest
 * texel, so texels are copied raw (no per-texel unpack to RGBA32F, no powf
 * for sRGB) and DST_SEL becomes the view swizzle. 0 when there is none.
 * Integer formats stay on the float path: shaders sample them as float.
 */
static int native_texel_format(const ProsperoImage *img)
{
    static int enabled = -1;
    const RdnaFormat *f = &img->fmt;
    int format = 0;
    uint32_t i;

    if (enabled < 0) {
        const char *e = getenv("PROSPERO_VK_NATIVE_TEX");
        enabled = !(e && e[0] == '0');
    }
    if (!enabled || img->bc || (img->compressed && img->meta)) {
        return 0;
    }
#define LY(b, n, b0, b1, b2, b3) \
    (f->bytes == (b) && f->ncomp == (n) && f->bits[0] == (b0) && \
     f->bits[1] == (b1) && f->bits[2] == (b2) && f->bits[3] == (b3))
    if (LY(4, 4, 8, 8, 8, 8)) {
        format = f->num == RDNA_NUM_SRGB ? PVK_FMT_RGBA8_SRGB
               : f->num == RDNA_NUM_SNORM ? 38 /* R8G8B8A8_SNORM */ : 0;
    } else if (LY(1, 1, 8, 0, 0, 0)) {
        format = f->num == RDNA_NUM_SRGB ? 15 /* R8_SRGB */
               : f->num == RDNA_NUM_SNORM ? 10 /* R8_SNORM */ : 0;
    } else if (LY(2, 2, 8, 8, 0, 0)) {
        format = f->num == RDNA_NUM_SRGB ? 22 /* R8G8_SRGB */
               : f->num == RDNA_NUM_SNORM ? 17 /* R8G8_SNORM */ : 0;
    } else if (LY(4, 4, 10, 10, 10, 2)) {
        format = f->num == RDNA_NUM_UNORM ? PVK_FMT_A2BGR10_UNORM : 0;
    } else if (LY(4, 3, 11, 11, 10, 0)) {
        /* R in bits 0..10, G 11..21, B 22..31 */
        format = f->num == RDNA_NUM_FLOAT ? PVK_FMT_B10G11R11_UFLOAT : 0;
    } else if (LY(8, 4, 16, 16, 16, 16)) {
        format = f->num == RDNA_NUM_FLOAT ? PVK_FMT_RGBA16_SFLOAT
               : f->num == RDNA_NUM_UNORM ? PVK_FMT_RGBA16_UNORM
               : f->num == RDNA_NUM_SNORM ? 92 /* R16G16B16A16_SNORM */ : 0;
    } else if (LY(2, 1, 16, 0, 0, 0)) {
        format = f->num == RDNA_NUM_FLOAT ? 76 /* R16_SFLOAT */
               : f->num == RDNA_NUM_UNORM ? 70 /* R16_UNORM */ : 0;
    } else if (LY(4, 2, 16, 16, 0, 0)) {
        format = f->num == RDNA_NUM_FLOAT ? PVK_FMT_RG16_SFLOAT
               : f->num == RDNA_NUM_UNORM ? 77 /* R16G16_UNORM */ : 0;
    } else if (LY(4, 1, 32, 0, 0, 0)) {
        format = f->num == RDNA_NUM_FLOAT ? PVK_FMT_R32_SFLOAT : 0;
    } else if (LY(8, 2, 32, 32, 0, 0)) {
        format = f->num == RDNA_NUM_FLOAT ? 103 /* R32G32_SFLOAT */ : 0;
    } else if (LY(16, 4, 32, 32, 32, 32)) {
        format = f->num == RDNA_NUM_FLOAT ? PVK_FMT_RGBA32_SFLOAT : 0;
    }
#undef LY
    if (!format) {
        return 0;
    }
    /* A channel the format lacks must read 0 (colour) / 1 (alpha) as in Vulkan. */
    for (i = 0; i < 4u; i++) {
        uint8_t sel = img->dst_sel[i] & 7u;
        if (sel >= 4u && sel - 4u >= f->ncomp && sel != 7u) {
            return 0;
        }
    }
    /* SAMPLED_IMAGE | SAMPLED_IMAGE_FILTER_LINEAR */
    return pvk_format_has(format, 0x1u | 0x1000u) ? format : 0;
}

/* Decode a guest texture into a host image, validated by content hash across flushes. */
static const char *texture_for(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkStageImage *s)
{
    /* T# DST_SEL to VkComponentSwizzle */
    static const uint8_t swz[8] = { 1, 2, 1, 1, 3, 4, 5, 6 };
    const ProsperoImage *img = &s->img;
    PvkTexture *t = NULL;
    uint32_t levels, first, i;
    uint64_t raw_hash = 0, raw_len = 0;
    bool have_hash = false;
    uint64_t range = 0, range_len = 0;
    ProsperoMemWatch watch = { 0 };
    ProsperoTexelKind kind;
    uint8_t swizzle[4] = { 0, 0, 0, 0 };
    int format;

    if (!img->base) {
        s->view = g_pvk.null_texture.view;
        return NULL;
    }
    first = MIN(img->base_level, img->levels - 1u);
    levels = MIN(img->last_level, img->levels - 1u);
    levels = levels >= first ? levels - first + 1u : 1u;
    /* A host image cannot have more levels than its size allows. */
    levels = MIN(levels, 32u - clz32(MAX(MAX(1u, img->width >> first),
                                         MAX(1u, img->height >> first))));

    for (i = 0; i < PVK_MAX_TEXTURES; i++) {
        PvkTexture *c = &g_pvk.textures[i];
        if (c->live && c->vmid == vmid &&
            !memcmp(c->tsharp, s->tsharp, sizeof(c->tsharp))) {
            if (!c->stale) {
                c->used_by = g_pvk.serial;
                s->view = c->image.view;
                return NULL;
            }
            int64_t hash_t = prospero_gpu_prof_now();
            if (prospero_surf_image_slice_range(img, img->base_array, &range,
                                                &range_len)) {
                if (prospero_cp_mem_unchanged(cp, vmid, range, range_len,
                                              &c->watch)) {
                    c->stale = false;
                    c->used_by = g_pvk.serial;
                    s->view = c->image.view;
                    prospero_gpu_prof_add(PROSPERO_PROF_TEX_HASH, hash_t);
                    return NULL;
                }
                prospero_cp_mem_watch(cp, vmid, range, range_len, &watch,
                                      NULL);
            }
            have_hash = prospero_surf_image_raw_hash(cp, vmid, img, first,
                                                     levels, img->base_array,
                                                     &raw_hash, &raw_len);
            prospero_gpu_prof_add(PROSPERO_PROF_TEX_HASH, hash_t);
            if (have_hash && c->has_hash &&
                c->content_hash == raw_hash && c->content_len == raw_len) {
                c->watch = watch;
                c->stale = false;
                c->used_by = g_pvk.serial;
                s->view = c->image.view;
                return NULL;
            }
            c->live = false;
            c->stale = false;
            c->has_hash = false;
            if (c->used_by != g_pvk.serial) {
                t = c;
            }
            break;
        }
    }
    for (i = 0; i < PVK_MAX_TEXTURES && !t; i++) {
        if (!g_pvk.textures[i].live &&
            g_pvk.textures[i].used_by != g_pvk.serial) {
            t = &g_pvk.textures[i];
        }
    }
    if (!t) {
        uint64_t oldest = UINT64_MAX;
        for (i = 0; i < PVK_MAX_TEXTURES; i++) {
            if (g_pvk.textures[i].used_by != g_pvk.serial &&
                g_pvk.textures[i].used_by < oldest) {
                oldest = g_pvk.textures[i].used_by;
                t = &g_pvk.textures[i];
            }
        }
    }
    if (!t) {
        return "texture cache exhausted";
    }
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
    } else if ((format = native_texel_format(img)) != 0) {
        kind = PROSPERO_TEXEL_BLOCKS;
        for (i = 0; i < 4u; i++) {
            swizzle[i] = swz[img->dst_sel[i] & 7u];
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
    if (!have_hash &&
        prospero_surf_image_slice_range(img, img->base_array, &range,
                                        &range_len)) {
        prospero_cp_mem_watch(cp, vmid, range, range_len, &watch, NULL);
    }
    if (!pvk_image_create(&t->image, MAX(1u, img->width >> first),
                          MAX(1u, img->height >> first), levels, format,
                          PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                          PVK_ASPECT_COLOR, swizzle)) {
        return "host texture allocation failed";
    }
    pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
    int64_t up_t = prospero_gpu_prof_now();
    for (i = 0; i < levels; i++) {
        uint32_t w = MAX(1u, img->width >> (first + i));
        uint32_t h = MAX(1u, img->height >> (first + i));
        uint32_t blk = img->bc ? 4u : 1u;
        VkDeviceSize bytes = kind == PROSPERO_TEXEL_BLOCKS
            ? (VkDeviceSize)DIV_ROUND_UP(w, blk) * DIV_ROUND_UP(h, blk) *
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
    prospero_gpu_prof_add(PROSPERO_PROF_TEX_UPLOAD, up_t);
    if (up_t) {
        static unsigned slow_logs;
        int64_t ms = (get_clock_realtime() - up_t) / 1000000;

        if (ms >= 40 && slow_logs < 64) {
            slow_logs++;
            qemu_log("prospero-prof: slow tex upload %ux%u levels=%u fmt=%u "
                     "num=%u bpe=%u bc=%u dcc=%u kind=%u host=%d sw=%u "
                     "%" PRId64 "ms\n", img->width, img->height, levels,
                     img->format, img->fmt.num, img->fmt.bytes, img->bc,
                     img->compressed && img->meta, kind, format, img->sw_mode,
                     ms);
        }
    }
    if (!have_hash) {
        have_hash = prospero_surf_image_raw_hash(cp, vmid, img, first, levels,
                                                 img->base_array, &raw_hash,
                                                 &raw_len);
    }
    t->live = true;
    t->stale = false;
    t->has_hash = have_hash;
    t->content_hash = raw_hash;
    t->content_len = raw_len;
    t->watch = watch;
    t->vmid = vmid;
    memcpy(t->tsharp, s->tsharp, sizeof(t->tsharp));
    t->used_by = g_pvk.serial;
    s->view = t->image.view;
    return NULL;
}

typedef struct PvkWrites {
    VkWriteDescriptorSet w[1 + RDNA_SPIRV_MAX_BUFFERS +
                           RDNA_SPIRV_MAX_IMAGES + 1];
    VkDescriptorBufferInfo buf[1 + RDNA_SPIRV_MAX_BUFFERS + 1];
    VkDescriptorImageInfo img[RDNA_SPIRV_MAX_IMAGES];
    uint32_t nw, nbuf, nimg;
} PvkWrites;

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

static void batch_buffer(PvkWrites *b, uint32_t set, uint32_t binding,
                         int type, const VkDescriptorBufferInfo *info)
{
    VkDescriptorBufferInfo *bi = &b->buf[b->nbuf++];

    *bi = *info;
    b->w[b->nw++] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = g_pvk.sets[set],
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = type,
        .pBufferInfo = bi,
    };
}

static void batch_image(PvkWrites *b, uint32_t set, uint32_t binding,
                        const VkDescriptorImageInfo *info)
{
    VkDescriptorImageInfo *ii = &b->img[b->nimg++];

    *ii = *info;
    b->w[b->nw++] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = g_pvk.sets[set],
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = ii,
    };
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
        .buffer = bind_buffer(),
        .range = RDNA_SPIRV_UBO_DWORDS * 4u,
    };
    uint32_t u[RDNA_SPIRV_UBO_DWORDS] = { 0 };
    PvkWrites wr = { .nw = 0 };
    const char *why;
    uint8_t *map;
    uint32_t i;

    {
        static uint32_t tex_gen;
        uint32_t gen = qatomic_read(&prospero_gpu_texture_gen);

        if (gen != tex_gen) {
            tex_gen = gen;
            pvk_textures_invalidate();
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        if (pvk_bind_rt_views && s->image[i].img.base) {
            /* perf-max: read a resident target from its host image */
            bool matched;
            VkImageView v = pvk_draw_resident_view(&s->image[i].img,
                                                   &matched);
            if (v) {
                s->image[i].own_view = v;
                s->image[i].view = v;
                continue;
            }
            if (matched) {
                return "resident target view creation failed";
            }
        }
        if (s->image[i].img.base) {
            /* perf-max: a parked target, stored to memory or not */
            VkImageView v = pvk_draw_slot_view(cp, vmid, &s->image[i].img);

            if (v) {
                s->image[i].own_view = v;
                s->image[i].view = v;
                continue;
            }
        }
        why = texture_for(cp, vmid, cmd, &s->image[i]);
        if (why) {
            return why;
        }
    }
    for (i = 0; i < s->spv.nbuffers; i++) {
        why = fill_buffer(cp, vmid, cmd, s, i);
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
    pvk_arena_mirror_add(ubo.offset, sizeof(u), false);
    batch_buffer(&wr, set, RDNA_SPIRV_BIND_UBO,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &ubo);

    for (i = 0; i < s->spv.nbuffers; i++) {
        VkDescriptorBufferInfo info = {
            bind_buffer(), s->buf[i].offset, s->buf[i].bytes
        };
        if (s->buf[i].res) {
            info.buffer = s->buf[i].res->dev.buf;
            info.offset = 0;
        } else {
            pvk_arena_mirror_add(s->buf[i].offset, s->buf[i].bytes,
                                 s->spv.buffers[i].written);
        }
        batch_buffer(&wr, set, RDNA_SPIRV_BIND_BUFFER + i,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info);
    }
    for (i = 0; i < s->spv.nimages; i++) {
        VkDescriptorImageInfo info = {
            s->image[i].sampler, s->image[i].view, VK_IMAGE_LAYOUT_GENERAL
        };
        batch_image(&wr, set, RDNA_SPIRV_BIND_IMAGE + i, &info);
    }
    if (s->spv.has_loop) {
        VkDescriptorBufferInfo info = { bind_buffer(), 0, 16 };
        if (!pvk_arena_alloc(16, &info.offset, &map)) {
            return "arena exhausted";
        }
        memset(map, 0, 16);
        s->status_offset = info.offset;
        pvk_arena_mirror_add(info.offset, 16, true);
        batch_buffer(&wr, set, RDNA_SPIRV_BIND_STATUS,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info);
    }
    g_pvk.update_sets(g_pvk.dev, wr.nw, wr.w, 0, NULL);
    return NULL;
}

void pvk_stage_rebind_buffer(uint32_t set, uint32_t slot, VkDeviceSize offset,
                             VkDeviceSize bytes)
{
    VkDescriptorBufferInfo info = { bind_buffer(), offset, bytes };

    write_set(set, RDNA_SPIRV_BIND_BUFFER + slot,
              VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info, NULL);
}

void pvk_stage_release(PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < RDNA_SPIRV_MAX_BUFFERS; i++) {
        shadow_put(s->buf[i].shadow);
        s->buf[i].shadow = NULL;
    }
    for (i = 0; i < RDNA_SPIRV_MAX_IMAGES; i++) {
        if (s->image[i].own_view) {
            pvk_view_retire(s->image[i].own_view);
            s->image[i].own_view = 0;
        }
    }
    if (!s->spv_borrowed) {
        rdna_spirv_free(&s->spv);
    }
    s->spv_borrowed = false;
    s->spv_mod = 0;
    s->spv_hash = 0;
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
const char *pvk_stage_check_aliasing(const PvkStage *s)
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

/*
 * Pack the records a dispatch stored to. The shader already placed each
 * component through DST_SEL, so the record is packed in format order and the
 * whole element is written, as the interpreter's formatted store does.
 */
/* Flush packed elements [at, at + len) of a typed write-back run. */
static bool write_back_run(ProsperoGpuCp *cp, uint8_t vmid,
                           const PvkStageBuffer *b, uint64_t at,
                           GByteArray *run)
{
    if (!run->len) {
        return true;
    }
    if (!prospero_cp_mem_rw(cp, vmid, b->base + at, run->data, run->len,
                            true)) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: typed write-back "
                      "fault at 0x%" PRIx64 "\n", b->base + at);
        return false;
    }
    g_byte_array_set_size(run, 0);
    return true;
}

static void write_back_typed(ProsperoGpuCp *cp, uint8_t vmid,
                             const RdnaSpirvBuffer *ref,
                             const PvkStageBuffer *b)
{
    const uint8_t *rec = g_pvk.arena.map + b->offset;
    const bool half = format_is_half4(&b->fmt);
    g_autoptr(GByteArray) run = g_byte_array_new();
    uint64_t run_at = 0;
    uint32_t r, i;

    if (ref->image) {
        uint32_t marked = 0;

        for (r = 0; r < b->size_word; r++) {
            const uint8_t *p = rec + (size_t)r *
                               RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;
            uint32_t val[4];

            if (!ldl_le_p(p + 16)) {
                continue;
            }
            memcpy(val, p, sizeof(val));
            marked++;
            if (!prospero_surf_image_store(cp, vmid, &b->img,
                                           r % b->img.width, r / b->img.width,
                                           b->img.base_array, 0, val)) {
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: image store "
                              "fault at 0x%" PRIx64 "\n", b->base);
                return;
            }
        }
        qemu_log_mask(LOG_UNIMP, "prospero-vk: vertex shader stored %u texels "
                      "of a %ux%u image, format %u mode %u\n", marked,
                      b->img.width, b->img.height, b->img.format,
                      b->img.sw_mode);
        return;
    }

    if (format_is_dword(&b->fmt) && b->stride == 4u) {
        /* The same runs, without a call per element. */
        uint32_t n = b->span < ref->offset + 4ull ? 0 :
                     MIN(b->size_word, (b->span - ref->offset) / 4u);

        g_byte_array_set_size(run, n * 4u);
        for (r = 0; r < n; r = i) {
            uint32_t len = 0;

            for (i = r; i < n; i++, len += 4u) {
                const uint8_t *p = rec + (size_t)i *
                                   RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;

                if (!ldl_le_p(p + 16)) {
                    break;
                }
                stl_le_p(run->data + len, ldl_le_p(p));
            }
            if (!len) {
                i++;
            } else if (!prospero_cp_mem_rw(cp, vmid, b->base + ref->offset +
                                           (uint64_t)r * 4u, run->data, len,
                                           true)) {
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: typed write-back "
                              "fault at 0x%" PRIx64 "\n",
                              b->base + ref->offset + (uint64_t)r * 4u);
                return;
            }
        }
        return;
    }

    /* Marked elements that abut in memory go out as one write. */
    for (r = 0; r < b->size_word; r++) {
        const uint8_t *p = rec + (size_t)r * RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;
        uint32_t marked = ldl_le_p(p + 16), val[4];
        uint64_t at = (uint64_t)r * b->stride + ref->offset;
        uint8_t raw[16];

        if (!marked || at + b->fmt.bytes > b->span) {
            continue;
        }
        for (i = 0; i < 4u; i++) {
            val[i] = ldl_le_p(p + i * 4u);
        }
        if (half) {
            for (i = 0; i < 4u; i++) {
                float f;

                memcpy(&f, &val[i], 4);
                stw_le_p(raw + i * 2u, rdna_f32_to_f16(f, false));
            }
        } else {
            rdna_format_pack(&b->fmt, val, raw);
        }
        if (run->len && run_at + run->len != at) {
            if (!write_back_run(cp, vmid, b, run_at, run)) {
                return;
            }
        }
        if (!run->len) {
            run_at = at;
        }
        g_byte_array_append(run, raw, b->fmt.bytes);
    }
    write_back_run(cp, vmid, b, run_at, run);
}

/*
 * perf-max: store written buffers a page at a time, not with one guest access
 * per run of changed dwords (PROSPERO_VK_CS_MERGE=0 does the latter).
 */
static bool cs_merge_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_MERGE");
        on = !(e && e[0] == '0');
    }
    return on;
}

void pvk_stage_writeback(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s)
{
    uint32_t w;

    for (w = 0; w < s->spv.nbuffers; w++) {
        const PvkStageBuffer *b = &s->buf[w];
        const uint8_t *now = g_pvk.arena.map + b->offset;
        uint64_t off = 0;

        if (b->res) {
            continue;           /* stored when something needs it */
        }
        if (s->spv.buffers[w].typed_store) {
            if (s->spv.buffers[w].written) {
                write_back_typed(cp, vmid, &s->spv.buffers[w], b);
            }
            continue;
        }
        if (!s->spv.buffers[w].written || !b->shadow) {
            continue;
        }
        /* The merge works on whole dwords only. */
        if (cs_merge_enabled() && QEMU_IS_ALIGNED(b->base | b->span, 4)) {
            if (!prospero_cp_mem_merge(cp, vmid, b->base, now, b->shadow,
                                       b->span)) {
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: write-back fault"
                              " at 0x%" PRIx64 "\n", b->base);
            }
            continue;
        }
        while (off < b->span) {
            uint64_t run = off;

            /* Most of a large buffer is usually untouched. */
            if (!(off & 4095u) && b->span - off >= 4096u &&
                !memcmp(now + off, b->shadow + off, 4096)) {
                off += 4096u;
                continue;
            }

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
/*
 * perf-max: keep resident render targets across a dispatch that does not
 * touch them (PROSPERO_VK_CS_KEEP_RT=0 writes them back before every one).
 */
bool pvk_bind_rt_views;

static bool cs_keep_rt_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_KEEP_RT");
        on = !(e && e[0] == '0');
    }
    return on;
}

/*
 * perf-max: copy each written resident buffer to its backup half, or back when
 * the dispatch is abandoned. True if there was any.
 */
static bool res_buf_backup(VkCommandBuffer cmd, const PvkStage *s, bool restore)
{
    bool any = false;
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkResBuf *r = s->buf[i].res;

        if (r && s->spv.buffers[i].written) {
            VkDeviceSize half = r->dev.cap / 2u;
            VkBufferCopy c = {
                restore ? half : 0, restore ? 0 : half, r->span
            };

            g_pvk.cmd_copy_buffer(cmd, r->dev.buf, r->dev.buf, 1, &c);
            any = true;
        }
    }
    return any;
}

/* The dispatch ran: its written resident buffers are now newer than memory. */
static void res_buf_written(const PvkStage *s)
{
    bool any = false;
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].res && s->spv.buffers[i].written) {
            s->buf[i].res->pending = true;
            any = true;
        }
    }
    if (any) {
        pvk_publish_pending();
    }
}

/*
 * perf-max: a dispatch that left all the memory it can see as it found it does
 * so again while that memory and its registers stay the same. The compositor
 * recomputes its colour tables every frame, 10 ms each time (run 297).
 * PROSPERO_VK_CS_SAME=0 runs every dispatch.
 */
#define CS_SAME_SLOTS 8u
#define CS_SAME_MAX   (4u * MiB)

typedef struct CsSame {
    GByteArray *key;
    GByteArray *mem;            /* what every buffer held before and after */
    uint64_t stamp;
} CsSame;

static CsSame g_cs_same[CS_SAME_SLOTS];
static uint64_t g_cs_same_stamp;

static bool cs_same_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_SAME");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Everything but memory that the result depends on. NULL: not such a one. */
static GByteArray *cs_same_key(uint8_t vmid, uint64_t hash,
                               const uint32_t dim[3], const PvkStage *s)
{
    uint64_t total = 0, head[2] = { hash, vmid };
    GByteArray *key;
    uint32_t i;

    if (!cs_same_enabled() || s->spv.nimages || s->spv.uses_time ||
        !s->spv.nbuffers) {
        return NULL;
    }
    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkStageBuffer *b = &s->buf[i];

        /* Reading one that is kept in VRAM would store it. */
        if (!s->spv.buffers[i].typed && res_buf_enabled() &&
            b->span >= res_buf_min()) {
            return NULL;
        }
        total += b->span;
    }
    if (!total || total > CS_SAME_MAX) {
        return NULL;
    }
    key = g_byte_array_new();
    g_byte_array_append(key, (const uint8_t *)head, sizeof(head));
    g_byte_array_append(key, (const uint8_t *)dim, 3u * sizeof(dim[0]));
    g_byte_array_append(key, (const uint8_t *)s->user, sizeof(s->user));
    g_byte_array_append(key, (const uint8_t *)s->values,
                        s->spv.nnodes * sizeof(s->values[0]));
    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkStageBuffer *b = &s->buf[i];
        uint64_t w[8] = {
            b->base, b->span, b->size_word, b->bytes, b->stride,
            (uint64_t)b->fmt.bytes << 32 | b->fmt.ncomp, b->fmt.num,
            ldl_le_p(b->dst_sel),
        };
        uint32_t k;

        g_byte_array_append(key, (const uint8_t *)w, sizeof(w));
        for (k = 0; k < 4u; k++) {
            uint32_t bits = b->fmt.bits[k];

            g_byte_array_append(key, (const uint8_t *)&bits, sizeof(bits));
        }
    }
    return key;
}

static GByteArray *cs_same_memory(ProsperoGpuCp *cp, uint8_t vmid,
                                  const PvkStage *s)
{
    GByteArray *mem = g_byte_array_new();
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkStageBuffer *b = &s->buf[i];
        guint at = mem->len;

        if (!b->span) {
            continue;
        }
        g_byte_array_set_size(mem, at + (guint)b->span);
        if (!prospero_cp_mem_rw(cp, vmid, b->base, mem->data + at,
                                (unsigned)b->span, false)) {
            g_byte_array_unref(mem);
            return NULL;
        }
    }
    return mem;
}

static bool cs_same_bytes(const GByteArray *a, const GByteArray *b)
{
    return a && b && a->len == b->len && !memcmp(a->data, b->data, a->len);
}

static bool cs_same_known(const GByteArray *key, const GByteArray *mem)
{
    uint32_t i;

    for (i = 0; i < CS_SAME_SLOTS; i++) {
        if (cs_same_bytes(g_cs_same[i].key, key) &&
            cs_same_bytes(g_cs_same[i].mem, mem)) {
            g_cs_same[i].stamp = ++g_cs_same_stamp;
            return true;
        }
    }
    return false;
}

/* Takes both references. */
static void cs_same_learn(GByteArray *key, GByteArray *mem)
{
    CsSame *e = &g_cs_same[0];
    uint32_t i;

    for (i = 0; i < CS_SAME_SLOTS; i++) {
        if (cs_same_bytes(g_cs_same[i].key, key)) {
            e = &g_cs_same[i];
            break;
        }
        if (g_cs_same[i].stamp < e->stamp) {
            e = &g_cs_same[i];
        }
    }
    if (e->key) {
        g_byte_array_unref(e->key);
        g_byte_array_unref(e->mem);
    }
    e->key = key;
    e->mem = mem;
    e->stamp = ++g_cs_same_stamp;
}

static const char *try_compute(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpPipelineState *st,
                               const uint32_t dim[3], PvkStage *s,
                               bool *wb_failed)
{
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS,
        .rsrc2 = st->cs_rsrc2,
    };
    VkShaderModule mod;
    VkPipeline pipe;
    VkCommandBuffer cmd;
    const char *why;
    uint64_t hash;
    uint32_t i;
    bool mirror;
    g_autoptr(GByteArray) same_key = NULL;
    g_autoptr(GByteArray) same_mem = NULL;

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
    int64_t prof_c = prospero_gpu_prof_now();
    why = pvk_stage_compile_cached(cp, vmid, st->cs_pgm_addr, &opt, s);
    if (why) {
        return why;
    }
    mod = s->spv_mod ? s->spv_mod : pvk_module(&s->spv, &hash);
    if (s->spv_mod) {
        hash = s->spv_hash;
    }
    pipe = mod ? compute_pipeline(mod, hash) : 0;
    prospero_gpu_prof_add(PROSPERO_PROF_CS_COMPILE, prof_c);
    if (!pipe) {
        return "host pipeline creation failed";
    }
    prof_c = prospero_gpu_prof_now();
    why = pvk_stage_resolve(cp, vmid, s, st->cs_user_data, CP_CS_USER_DATA);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_RESOLVE, prof_c);
    if (!why && (!cs_keep_rt_enabled() ||
                 pvk_draw_stage_touches_resident(s))) {
        /* Memory this dispatch uses is (or may be) a resident target. */
        bool flushed;

        prospero_gpu_prof_wb_site("cs-touches-target", 0);
        flushed = pvk_draw_settle(cp);
        prospero_gpu_prof_wb_site(NULL, 0);
        if (!flushed) {
            *wb_failed = true;
            return "render target write-back failed";
        }
        /* Descriptors may have lived in a target. */
        why = pvk_stage_resolve(cp, vmid, s, st->cs_user_data,
                                CP_CS_USER_DATA);
    }
    if (!why) {
        why = pvk_stage_check_aliasing(s);
    }
    if (why) {
        return why;
    }
    int64_t prof_t = prospero_gpu_prof_now();
    same_key = cs_same_key(vmid, hash, dim, s);
    same_mem = same_key ? cs_same_memory(cp, vmid, s) : NULL;
    if (same_mem && cs_same_known(same_key, same_mem)) {
        prospero_gpu_prof_add(PROSPERO_PROF_CS_SAME, prof_t);
        return NULL;
    }
    if (!pvk_arena_reserve(pvk_stage_arena_bytes(s))) {
        return "host buffer allocation failed";
    }
    prof_t = prospero_gpu_prof_now();
    cmd = pvk_begin();
    mirror = pvk_arena_mirror_begin();
    /* Targets still resident here are only sampled (touches_resident). */
    pvk_bind_rt_views = cs_keep_rt_enabled();
    why = pvk_stage_bind(cp, vmid, cmd, s, 0);
    pvk_bind_rt_views = false;
    prospero_gpu_prof_add(PROSPERO_PROF_CS_BIND, prof_t);
    if (mirror) {
        /* Also ends descriptor redirection on the error path. */
        pvk_arena_mirror_upload(cmd);
    }
    if (why) {
        /* Finish the command buffer so it can be reused. */
        pvk_submit_wait();
        pvk_textures_invalidate();
        return why;
    }
    pvk_full_barrier(cmd);
    if (s->spv.has_loop && res_buf_backup(cmd, s, false)) {
        pvk_full_barrier(cmd);
    }
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_pvk.pipeline_layout, 0, 1, &g_pvk.sets[0],
                        0, NULL);
    g_pvk.cmd_dispatch(cmd, dim[0], dim[1], dim[2]);
    if (mirror) {
        pvk_arena_mirror_download(cmd);
    }
    prof_t = prospero_gpu_prof_now();
    if (!pvk_submit_wait()) {
        return "host queue submission failed";
    }
    prospero_gpu_prof_add(PROSPERO_PROF_CS_GPU, prof_t);
    if (prospero_gpu_prof_on()) {
        static unsigned logged_gpu;

        if (logged_gpu++ < 64u || logged_gpu % 64u == 0) {
            qemu_log("prospero-prof: cs pgm=0x%" PRIx64 " dim=%ux%ux%u "
                     "local=%ux%ux%u buffers=%u span0=%" PRIu64 " span1=%"
                     PRIu64 " images=%u loop=%d gpu=%" PRId64
                     "us\n", st->cs_pgm_addr, dim[0], dim[1], dim[2],
                     opt.local[0], opt.local[1], opt.local[2],
                     s->spv.nbuffers, s->buf[0].span, s->buf[1].span,
                     s->spv.nimages, s->spv.has_loop,
                     (prospero_gpu_prof_now() - prof_t) / 1000);
        }
    }
    prof_t = prospero_gpu_prof_now();
    if (s->spv.has_loop && ldl_le_p(g_pvk.arena.map + s->status_offset)) {
        /* The interpreter starts from what was there before. */
        res_buf_backup(pvk_begin(), s, true);
        pvk_submit_wait();
        return "loop exceeded the host iteration budget";
    }
    res_buf_written(s);
    pvk_stage_writeback(cp, vmid, s);
    if (same_mem) {
        g_autoptr(GByteArray) after = cs_same_memory(cp, vmid, s);

        if (cs_same_bytes(after, same_mem)) {
            cs_same_learn(g_steal_pointer(&same_key),
                          g_steal_pointer(&same_mem));
        }
    }
    prospero_gpu_prof_add(PROSPERO_PROF_CS_WB, prof_t);
    /* The dispatch may have changed texture memory. */
    pvk_textures_invalidate();
    return NULL;
}

/* ----------------------------------------------------------------- backend */

static bool vk_backend_probe(void)
{
    return pvk_ensure_init();
}

static bool vk_backend_flush(ProsperoGpuCp *cp)
{
    bool ok = prospero_gpu_sw_backend.flush(cp);

    /* Also after losing the device: resident pixels are then gone, which has
     * to be reported before software reads the stale guest copy. */
    ok &= pvk_draw_flush(cp);
    if (g_pvk.ready) {
        pvk_textures_invalidate();
    }
    return ok;
}

static bool vk_backend_settle(ProsperoGpuCp *cp)
{
    bool ok = prospero_gpu_sw_backend.flush(cp);

    return pvk_draw_settle(cp) && ok;
}

static bool vk_backend_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    bool ok = pvk_buf_sync_range(cp, pa, len);

    return pvk_draw_sync_range(cp, pa, len) && ok;
}

static bool vk_backend_prepare_checkpoint(ProsperoGpuCp *cp, Error **errp)
{
    if (!g_pvk.ready || !pvk_drain() || !pvk_draw_checkpoint_writeback(cp)) {
        error_setg(errp, "prospero-vk: checkpoint render-target write-back failed");
        return false;
    }
    pvk_textures_invalidate();
    return true;
}

static void vk_backend_finish_draws(void)
{
    pvk_drain();
}

static void vk_backend_invalidate(void)
{
    /* Modules and pipelines are keyed by their contents and stay valid. */
    prospero_gpu_sw_backend.invalidate();
}

typedef struct VkSwLogKey {
    uint64_t a, b;
    uint8_t vmid;
    char why[160];
} VkSwLogKey;

static bool vk_sw_log_once(VkSwLogKey *seen, unsigned *nseen, unsigned cap,
                           uint8_t vmid, uint64_t a, uint64_t b,
                           const char *why)
{
    const char *w = why ? why : "";

    for (unsigned i = 0; i < *nseen; i++) {
        if (seen[i].vmid == vmid && seen[i].a == a && seen[i].b == b &&
            !strcmp(seen[i].why, w)) {
            return false;
        }
    }
    if (*nseen < cap) {
        seen[*nseen].vmid = vmid;
        seen[*nseen].a = a;
        seen[*nseen].b = b;
        snprintf(seen[*nseen].why, sizeof(seen[*nseen].why), "%s", w);
        (*nseen)++;
        return true;
    }
    return false;
}

static bool vk_backend_exec_cs(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpPipelineState *st,
                               uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                               char *err, size_t err_len)
{
    const uint32_t dim[3] = { dim_x, dim_y, dim_z };
    static VkSwLogKey seen[128];
    static unsigned nseen;
    const char *why = "vulkan unavailable";

    if (!dim_x || !dim_y || !dim_z) {
        return true;
    }
    if (st->cs_pgm_addr && pvk_ensure_init()) {
        g_autofree PvkStage *stage = g_new0(PvkStage, 1);
        bool wb_failed = false;

        why = try_compute(cp, vmid, st, dim, stage, &wb_failed);
        int64_t prof_r = prospero_gpu_prof_now();
        pvk_stage_release(stage);
        prospero_gpu_prof_add(PROSPERO_PROF_CS_RELEASE, prof_r);
        if (!why) {
            return true;
        }
        if (wb_failed) {
            snprintf(err, err_len, "render target write-back failed");
            return false;
        }
        if (vk_sw_log_once(seen, &nseen, G_N_ELEMENTS(seen), vmid,
                           st->cs_pgm_addr, 0, why)) {
            qemu_log_mask(LOG_UNIMP, "prospero-vk: CS vmid=%u 0x%" PRIx64
                          " runs in software: %s\n", vmid, st->cs_pgm_addr, why);
        }
    }
    /* The interpreter reads guest memory: resident targets go back first. */
    prospero_gpu_prof_wb_site("sw-cs", 0);
    if (!pvk_draw_flush(cp)) {
        prospero_gpu_prof_wb_site(NULL, 0);
        snprintf(err, err_len, "render target write-back failed");
        return false;
    }
    prospero_gpu_prof_wb_site(NULL, 0);
    {
        int64_t t = prospero_gpu_prof_now();
        bool ok = prospero_gpu_sw_backend.exec_cs(cp, vmid, st, dim_x, dim_y,
                                                  dim_z, err, err_len);
        prospero_gpu_prof_add(PROSPERO_PROF_SW_CS, t);
        if (t) {
            int64_t ms = (prospero_gpu_prof_now() - t) / 1000000;
            if (ms >= 500) {
                qemu_log_mask(LOG_UNIMP, "prospero-vk: SLOW SW CS %" PRId64
                              "ms vmid=%u cs=0x%" PRIx64 " dim=%ux%ux%u: %s\n",
                              ms, vmid, st->cs_pgm_addr, dim_x, dim_y, dim_z,
                              why);
            }
        }
        return ok;
    }
}

static bool vk_backend_exec_draw(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpPipelineState *st,
                                 uint32_t index_count, bool has_index_buf,
                                 uint64_t index_addr, const char **skip,
                                 char *err, size_t err_len)
{
    static VkSwLogKey seen[128];
    static unsigned nseen;
    const char *why = "disabled by PROSPERO_VK_DRAW=0";
    static int draw_off = -1;
    bool writeback_failed = false;

    if (draw_off < 0) {
        const char *env = getenv("PROSPERO_VK_DRAW");

        draw_off = (env && !strcmp(env, "0")) ? 1 : 0;
    }
    if (!draw_off && pvk_ensure_init()) {
        why = pvk_try_draw(cp, vmid, st, index_count, has_index_buf,
                           index_addr, skip, &writeback_failed);
        if (!why) {
            return true;
        }
    }
    /* The interpreter reads guest memory: resident targets go back first. */
    prospero_gpu_prof_wb_site("sw-draw", 0);
    if (!writeback_failed && !vk_backend_flush(cp)) {
        writeback_failed = true;
    }
    prospero_gpu_prof_wb_site(NULL, 0);
    if (writeback_failed) {
        /* Software would read stale inputs after a failed target switch. */
        snprintf(err, err_len, "render target write-back failed");
        return false;
    }
    if (vk_sw_log_once(seen, &nseen, G_N_ELEMENTS(seen), vmid,
                       st->vs_pgm_addr ? st->vs_pgm_addr : st->es_pgm_addr,
                       st->ps_pgm_addr, why)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: DRAW vmid=%u vs=0x%" PRIx64
                      " es=0x%" PRIx64 " ps=0x%" PRIx64
                      " runs in software: %s\n", vmid, st->vs_pgm_addr,
                      st->es_pgm_addr, st->ps_pgm_addr, why);
    }
    {
        int64_t t = prospero_gpu_prof_now();
        bool ok = prospero_gpu_sw_backend.exec_draw(cp, vmid, st, index_count,
                                                    has_index_buf, index_addr,
                                                    skip, err, err_len);
        prospero_gpu_prof_add(PROSPERO_PROF_SW_DRAW, t);
        if (t) {
            int64_t ms = (prospero_gpu_prof_now() - t) / 1000000;
            if (ms >= 500) {
                uint32_t w = ((st->cb[0].attrib2 >> 14) & 0x3fffu) + 1u;
                uint32_t h = (st->cb[0].attrib2 & 0x3fffu) + 1u;
                qemu_log_mask(LOG_UNIMP, "prospero-vk: SLOW SW DRAW %" PRId64
                              "ms vmid=%u vs=0x%" PRIx64 " es=0x%" PRIx64
                              " ps=0x%" PRIx64 " idx=%u ib=%d cb0=0x%" PRIx64
                              " (%ux%u): %s\n", ms, vmid, st->vs_pgm_addr,
                              st->es_pgm_addr, st->ps_pgm_addr, index_count,
                              (int)has_index_buf, st->cb[0].base, w, h, why);
            }
        }
        return ok;
    }
}

const ProsperoGpuBackend prospero_gpu_vk_backend = {
    .name = "vulkan",
    .probe = vk_backend_probe,
    .exec_cs = vk_backend_exec_cs,
    .exec_draw = vk_backend_exec_draw,
    .scanout_read = NULL,
    .invalidate = vk_backend_invalidate,
    .flush = vk_backend_flush,
    .prepare_checkpoint = vk_backend_prepare_checkpoint,
    .settle = vk_backend_settle,
    .sync_range = vk_backend_sync_range,
    .store_buffers = pvk_buf_store_all,
    .finish_draws = vk_backend_finish_draws,
    .scanout_image = pvk_draw_scanout_image,
};
