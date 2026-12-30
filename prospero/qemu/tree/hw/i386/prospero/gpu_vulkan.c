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
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "gpu_vk_internal.h"
#include "gpu_capture.h"
#include "gpu_film_rec.h"
#include <zlib.h>

#define PVK_MAX_BUFFER      (64u * MiB)
#define PVK_MAX_RECORDS     (1u << 20)
#define PVK_MAX_IMAGE       (4u << 20)      /* texels of a stored image */
#define PVK_MAX_PACKED      (16u << 20)     /* same, packed records */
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

/*
 * Memory that was freed, for the next that wants as much of the same kind. RE3
 * gives up and gets again some eleven large pieces each frame, and the system
 * takes 13 ms for that (run 501). It counts as used, but goes first when there
 * is a need, and after two seconds without one. It is not cleared: nothing may
 * expect that of new memory.
 */
#define KEPT_MEMS       256u
#define KEPT_MIN        (64u * KiB)
#define KEPT_MOST       (512u * MiB)
#define KEPT_US         (2 * G_USEC_PER_SEC)

typedef struct PvkMemKind {
    uint64_t size;
    uint32_t type;
    float priority;
} PvkMemKind;

static struct {
    VkDevice dev;
    GHashTable *kind;                   /* of memory in use: PvkMemKind */
    struct {
        VkDeviceMemory mem;
        PvkMemKind kind;
        int64_t since;
    } e[KEPT_MEMS];
    uint32_t n;
    uint64_t bytes;
} g_kept;

static void kept_check(void)
{
    if (g_kept.dev != g_pvk.dev) {      /* the old ones died with theirs */
        if (g_kept.kind) {
            g_hash_table_destroy(g_kept.kind);
        }
        memset(&g_kept, 0, sizeof(g_kept));
        g_kept.dev = g_pvk.dev;
        g_kept.kind = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                            g_free);
    }
}

static void kept_drop(uint32_t i)
{
    g_pvk.free_memory(g_pvk.dev, g_kept.e[i].mem, NULL);
    g_pvk.device_bytes -= g_kept.e[i].kind.size;
    g_kept.bytes -= g_kept.e[i].kind.size;
    g_kept.n--;
    memmove(&g_kept.e[i], &g_kept.e[i + 1u],
            (g_kept.n - i) * sizeof(g_kept.e[0]));
}

/* The oldest go: until `bytes` are free, or those that nobody wanted. */
static void kept_trim(uint64_t bytes)
{
    int64_t old = g_get_monotonic_time() - KEPT_US;

    kept_check();
    while (g_kept.n && (bytes || g_kept.e[0].since < old)) {
        bytes -= MIN(bytes, g_kept.e[0].kind.size);
        kept_drop(0);
    }
}

/* PROSPERO_VK_KEEP_MEMORY=0: all that is freed goes back to the system. */
static bool kept_on(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_KEEP_MEMORY"), "0") != 0;
    }
    return on;
}

static bool kept_take(const PvkMemKind *want, VkDeviceMemory *mem)
{
    uint32_t i;

    kept_check();
    for (i = g_kept.n; i-- > 0;) {
        if (g_kept.e[i].kind.size == want->size &&
            g_kept.e[i].kind.type == want->type &&
            g_kept.e[i].kind.priority == want->priority) {
            *mem = g_kept.e[i].mem;
            g_kept.bytes -= want->size;
            g_kept.n--;
            memmove(&g_kept.e[i], &g_kept.e[i + 1u],
                    (g_kept.n - i) * sizeof(g_kept.e[0]));
            return true;
        }
    }
    return false;
}

/* The host GPU is done with it. `bytes`: as counted in device_bytes. */
static void device_free(VkDeviceMemory mem, uint64_t bytes)
{
    uint64_t key = (uint64_t)(uintptr_t)mem;
    PvkMemKind *kind;

    kept_check();
    kind = bytes && g_pvk.ready ? g_hash_table_lookup(g_kept.kind, &key) : NULL;
    if (kind && kind->size == bytes && bytes <= KEPT_MOST / 4u && kept_on()) {
        while (g_kept.n && (g_kept.n == KEPT_MEMS ||
                            g_kept.bytes + bytes > KEPT_MOST)) {
            kept_drop(0);
        }
        g_kept.e[g_kept.n].mem = mem;
        g_kept.e[g_kept.n].kind = *kind;
        g_kept.e[g_kept.n++].since = g_get_monotonic_time();
        g_kept.bytes += bytes;
    } else {
        g_pvk.free_memory(g_pvk.dev, mem, NULL);
        g_pvk.device_bytes -= bytes;
    }
    g_hash_table_remove(g_kept.kind, &key);
}

static void device_note(VkDeviceMemory mem, const PvkMemKind *kind)
{
    uint64_t key = (uint64_t)(uintptr_t)mem;

    if (kind->size >= KEPT_MIN) {
        kept_check();
        g_hash_table_insert(g_kept.kind, g_memdup2(&key, sizeof(key)),
                            g_memdup2(kind, sizeof(*kind)));
    }
}

static void buffer_destroy_now(PvkBuffer *b)
{
    if (b->map) {
        g_pvk.unmap_memory(g_pvk.dev, b->mem);
    }
    if (b->buf) {
        g_pvk.destroy_buffer(g_pvk.dev, b->buf, NULL);
    }
    if (b->mem) {
        device_free(b->mem, b->bytes);
    }
    memset(b, 0, sizeof(*b));
}

static void buffer_destroy(PvkBuffer *b)
{
    if (b->buf) {
        pvk_drain();
    }
    buffer_destroy_now(b);
}

/*
 * Timeline-tagged deferred destruction queue: avoids synchronous pvk_drain()
 * stalls when evicting cached textures, vertex buffers, page copies, or
 * framebuffers. g_pvk.device_bytes is decremented only when memory is actually
 * freed, and allocate_device() drains the queue if VRAM pressure hits budget.
 */
#define PVK_DEFER_MAX 2048u

typedef struct PvkDefer {
    uint64_t value;
    uint32_t batch;                     /* pvk_batch_serial() at that time */
    VkFramebuffer fb;
    VkPipeline pipe;
    VkImageView view;
    VkImage img;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t device_bytes;
    bool mapped;
} PvkDefer;

static struct {
    PvkDefer e[PVK_DEFER_MAX];
    uint32_t first, n;
    bool draining;
} g_defer;

/* The batch that is open, or 0. */
static uint32_t pvk_batch_serial(void);

static void defer_free_one(PvkDefer *e)
{
    if (g_pvk.ready && e->batch && e->batch == pvk_batch_serial()) {
        /* Its commands may name it, and the device would be lost. */
        qemu_log("prospero-vk: BUG: given up before the open batch ran, "
                 "submission %" PRIu64 "\n", e->value);
    }
    if (e->fb && g_pvk.dev && g_pvk.destroy_framebuffer) {
        g_pvk.destroy_framebuffer(g_pvk.dev, e->fb, NULL);
    }
    if (e->pipe && g_pvk.ready) {
        g_pvk.destroy_pipeline(g_pvk.dev, e->pipe, NULL);
    }
    if (e->view && g_pvk.dev) {
        g_pvk.destroy_view(g_pvk.dev, e->view, NULL);
    }
    if (e->img && g_pvk.dev) {
        g_pvk.destroy_image(g_pvk.dev, e->img, NULL);
    }
    if (e->buf && g_pvk.dev) {
        g_pvk.destroy_buffer(g_pvk.dev, e->buf, NULL);
    }
    if (e->mem && g_pvk.dev) {
        if (e->mapped) {
            g_pvk.unmap_memory(g_pvk.dev, e->mem);
        }
        device_free(e->mem, e->device_bytes);
    }
    memset(e, 0, sizeof(*e));
}

/* Monotonic timeline high-water mark and last kernel query timestamp. */
static uint64_t g_timeline_seen;
static int64_t g_timeline_polled_ns;
#define PVK_TIMELINE_POLL_NS 200000ll   /* 200 us throttle for non-blocking polls */

static uint64_t pvk_timeline_poll(void)
{
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    if (now_ns - g_timeline_polled_ns >= PVK_TIMELINE_POLL_NS) {
        uint64_t done = pvk_timeline_now();

        g_timeline_polled_ns = now_ns;
        if (done > g_timeline_seen) {
            g_timeline_seen = done;
        }
    }
    return g_timeline_seen;
}

void pvk_defer_reap(void)
{
    uint64_t done;

    if (!g_defer.n) {
        return;
    }
    if (!g_pvk.ready || !g_pvk.timeline) {
        while (g_defer.n) {
            defer_free_one(&g_defer.e[g_defer.first]);
            g_defer.first = (g_defer.first + 1u) % PVK_DEFER_MAX;
            g_defer.n--;
        }
        return;
    }
    done = g_defer.draining ? pvk_timeline_now() : pvk_timeline_poll();
    if (done > g_timeline_seen) {
        g_timeline_seen = done;
    }
    while (g_defer.n && g_defer.e[g_defer.first].value <= done) {
        defer_free_one(&g_defer.e[g_defer.first]);
        g_defer.first = (g_defer.first + 1u) % PVK_DEFER_MAX;
        g_defer.n--;
    }
}

static bool pvk_defer_drain(void)
{
    if (!g_defer.n || g_defer.draining) {
        return false;
    }
    pvk_defer_reap();
    if (!g_defer.n) {
        return true;
    }
    g_defer.draining = true;
    pvk_drain();
    pvk_defer_reap();
    g_defer.draining = false;
    return g_defer.n == 0;
}

/*
 * The last submission that may use what is given up now. The open batch may,
 * also while something is recorded beside it, which is submitted before it.
 */
static uint64_t pvk_defer_tag(void);

/* The open batch comes after another submission: see batch_bump_value(). */
static void defer_bump_batch_value(uint64_t old_val, uint64_t new_val)
{
    uint32_t i, moved = 0;

    for (i = 0; i < g_defer.n; i++) {
        PvkDefer *e = &g_defer.e[(g_defer.first + i) % PVK_DEFER_MAX];

        if (e->value == old_val) {
            e->value = new_val;
            moved++;
        }
    }
    if (moved) {
        gpu_frame_mark("defer-moved", moved, old_val, new_val, 0);
    }
}

static void pvk_defer_push(const PvkDefer *item)
{
    uint32_t idx;

    if (g_defer.n == PVK_DEFER_MAX) {
        pvk_defer_reap();
        if (g_defer.n == PVK_DEFER_MAX) {
            pvk_defer_drain();
        }
    }
    if (g_defer.n == PVK_DEFER_MAX) {
        PvkDefer tmp = *item;
        pvk_drain();
        defer_free_one(&tmp);
        return;
    }
    idx = (g_defer.first + g_defer.n++) % PVK_DEFER_MAX;
    g_defer.e[idx] = *item;
    g_defer.e[idx].batch = pvk_batch_serial();
}

void pvk_defer_fb(VkFramebuffer fb)
{
    uint64_t val;

    if (!fb || !g_pvk.dev || !g_pvk.destroy_framebuffer) {
        return;
    }
    val = pvk_defer_tag();
    if (!g_pvk.timeline || !g_pvk.ready || val <= pvk_timeline_now()) {
        g_pvk.destroy_framebuffer(g_pvk.dev, fb, NULL);
        return;
    }
    pvk_defer_push(&(PvkDefer){ .value = val, .fb = fb });
}

void pvk_defer_buffer(PvkBuffer *b)
{
    uint64_t val;

    if (!b->buf && !b->mem) {
        memset(b, 0, sizeof(*b));
        return;
    }
    val = pvk_defer_tag();
    if (!g_pvk.timeline || !g_pvk.ready || !b->buf ||
        val <= pvk_timeline_now()) {
        buffer_destroy_now(b);
        return;
    }
    pvk_defer_push(&(PvkDefer){
        .value = val,
        .buf = b->buf,
        .mem = b->mem,
        .mapped = b->map != NULL,
        .device_bytes = b->bytes,
    });
    memset(b, 0, sizeof(*b));
}

static bool textures_trim(void);
static bool idle_trim(void);

/*
 * What the device may use in all. Past what the host has to give, it moves
 * memory over the bus while the shaders run: a dispatch of 4 ms took 47 to
 * 234 ms with 7.2 of 8 GB in use (run 469). PROSPERO_VK_VRAM_MB sets it.
 */
static uint64_t device_budget(void)
{
    static uint64_t budget;

    if (!budget) {
        const VkPhysicalDeviceMemoryProperties *mp = &g_pvk.memory;
        uint64_t heap = 0;
        uint32_t i;

        for (i = 0; i < mp->memoryHeapCount; i++) {
            if (mp->memoryHeaps[i].flags & 1u /* DEVICE_LOCAL */) {
                heap = MAX(heap, mp->memoryHeaps[i].size);
            }
        }
        budget = prospero_vk_vram_budget_from_heap(heap);
        if (g_getenv("PROSPERO_VK_VRAM_MB")) {
            budget = MAX(1, g_ascii_strtoll(g_getenv("PROSPERO_VK_VRAM_MB"),
                                            NULL, 10)) * MiB;
        }
    }
    return budget;
}

/*
 * What this process may use of it now. The driver never refuses: past what the
 * system grants, which other programs change, it moves memory to and from
 * the host's, and a draw of 22 us takes 15 ms. It is asked four times a
 * second at most, and its answer is used but for a sixteenth. The fixed share
 * of device_budget() is for a system that does not say, and
 * PROSPERO_VK_VRAM_MB fixes the budget.
 */
static uint64_t device_limit(void)
{
    static uint64_t limit;
    static int64_t next;
    static bool over;
    uint64_t most = device_budget() / 8u * 7u, budget = 0, usage = 0, other;
    int64_t now;
    uint32_t i;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {
        .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT,
    };
    VkPhysicalDeviceMemoryProperties2 p = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
        .pNext = &b,
    };

    if (!g_pvk.get_memory_budget) {
        return most;
    }
    now = g_get_monotonic_time();
    if (limit && now < next) {
        return limit;
    }
    g_pvk.get_memory_budget(g_pvk.phys, &p);
    next = now + G_USEC_PER_SEC / 4;
    for (i = 0; i < p.memoryProperties.memoryHeapCount; i++) {
        if ((p.memoryProperties.memoryHeaps[i].flags & 1u) &&
            b.heapBudget[i] > budget) {
            budget = b.heapBudget[i];
            usage = b.heapUsage[i];
        }
    }
    limit = most;
    if (budget) {
        /* The driver's own share, such as pipelines, is not counted here. */
        other = usage > g_pvk.device_bytes ? usage - g_pvk.device_bytes : 0;
        budget = budget / 16u * 15u;
        limit = MAX(budget > other ? budget - other : 0, most / 2u);
        gpu_frame_mark("vram-real", budget, usage, g_pvk.device_bytes, limit);
        if ((usage > budget) != over) {
            over = usage > budget;
            qemu_log("prospero-vk: host GPU memory %s: %" PRIu64 " of %" PRIu64
                     " MiB in use, limit %" PRIu64 " MiB\n",
                     over ? "is short" : "suffices again", usage >> 20,
                     budget >> 20, limit >> 20);
        }
    }
    return limit;
}

bool pvk_device_room(uint64_t bytes)
{
    return g_pvk.device_bytes - g_kept.bytes + bytes <= device_limit();
}

bool pvk_device_room_or_trim(uint64_t bytes)
{
    uint64_t limit = device_limit();

    pvk_defer_reap();
    if (g_pvk.device_bytes - g_kept.bytes + bytes <= limit) {
        return true;
    }
    kept_trim(g_pvk.device_bytes + bytes > limit
              ? g_pvk.device_bytes + bytes - limit : 0);
    while (g_pvk.device_bytes + bytes > limit && idle_trim()) {
    }
    /* Trim cold cached textures (without flushing open CBs) so g_mirror
     * never starves behind dead Home/menu textures. */
    while (g_pvk.device_bytes + bytes > limit &&
           g_pvk.texture_bytes > limit / 4u && textures_trim()) {
    }
    pvk_defer_reap();
    return g_pvk.device_bytes - g_kept.bytes + bytes <= limit;
}

/* As the host does, or refused for a test (PROSPERO_VK_TEXTURES_MB). */
static bool allocate_once(const VkMemoryAllocateInfo *ai, VkDeviceMemory *mem)
{
    static int64_t limit = -1;

    if (limit < 0) {
        const char *s = g_getenv("PROSPERO_VK_TEXTURES_MB");

        limit = s ? MAX(0, g_ascii_strtoll(s, NULL, 10)) << 20 : 0;
    }
    return !(limit && g_pvk.texture_bytes > (uint64_t)limit) &&
           g_pvk.allocate_memory(g_pvk.dev, ai, NULL, mem) == VK_SUCCESS;
}

/*
 * Memory of the device. Cached textures make room for it: they can be loaded
 * again, but a 4K draw without its target ran in software for 48 s, and the
 * guest took its GPU for hung (run 469). Should the system still have to move
 * some to the host's memory, it starts with the lowest priority.
 */
static bool allocate_device(VkMemoryAllocateInfo *ai, float priority,
                            VkDeviceMemory *mem)
{
    VkMemoryPriorityAllocateInfoEXT pi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
        .priority = priority,
    };
    uint64_t had = g_pvk.texture_bytes, size = ai->allocationSize;
    uint64_t want = MAX(size, (uint64_t)64 << 20);
    PvkMemKind kind = { size, ai->memoryTypeIndex, priority };
    uint64_t limit = device_limit();
    bool ok;

    ai->pNext = g_pvk.has_priority ? &pi : NULL;
    pvk_defer_reap();
    if (kept_take(&kind, mem)) {
        device_note(*mem, &kind);
        return true;                    /* it was counted all the time */
    }
    kept_trim(g_pvk.device_bytes + size > limit
              ? g_pvk.device_bytes + size - limit : 0);
    if (g_pvk.device_bytes + size > limit) {
        /* Evict least-valuable pools first: retired idle images, then cold
         * cached textures, and only trim g_mirror (the GDDR7 guest-RAM mirror)
         * as a last resort — losing g_mirror forces 425 MiB/f over PCIe. */
        while (g_pvk.device_bytes + size > limit && idle_trim()) {
        }
        if (g_defer.n && g_pvk.device_bytes + size > limit) {
            pvk_defer_drain();
        }
        /* Some at once, as each waits for the host GPU; never all of them. */
        while (g_pvk.device_bytes + size > limit / 16u * 15u &&
               g_pvk.texture_bytes > limit / 8u && textures_trim()) {
        }
        if (g_defer.n && g_pvk.device_bytes + size > limit) {
            pvk_defer_drain();
        }
        if (g_pvk.device_bytes + size > limit) {
            pvk_guest_trim(g_pvk.device_bytes + size - limit);
            if (g_defer.n) {
                pvk_defer_drain();
            }
        }
        if (had != g_pvk.texture_bytes) {
            gpu_frame_mark("vram-trim", g_pvk.device_bytes, had,
                           g_pvk.texture_bytes, size);
        }
        had = g_pvk.texture_bytes;
    }
    ok = allocate_once(ai, mem);
    if (!ok && (kept_trim(UINT64_MAX), pvk_defer_drain())) {
        ok = allocate_once(ai, mem);
    }
    while (!ok && idle_trim()) {
        pvk_defer_drain();
        ok = allocate_once(ai, mem);
    }
    while (!ok && textures_trim()) {
        if (had - g_pvk.texture_bytes >= want) {
            pvk_defer_drain();
            ok = allocate_once(ai, mem);
        }
    }
    if (!ok && g_defer.n) {
        pvk_defer_drain();
    }
    ok = ok || allocate_once(ai, mem);
    if (ok) {
        device_note(*mem, &kind);
        g_pvk.device_bytes += size;
        if (size >= 4u * MiB) {
            gpu_frame_mark("vram", g_pvk.device_bytes, g_pvk.texture_bytes,
                           size, limit);
        }
    }
    if (!ok) {
        qemu_log("prospero-vk: no host GPU memory for %" PRIu64 " KiB\n",
                 (uint64_t)ai->allocationSize >> 10);
    } else if (had != g_pvk.texture_bytes) {
        qemu_log("prospero-vk: %" PRIu64 " KiB of cached textures made room "
                 "for %" PRIu64 " KiB\n", (had - g_pvk.texture_bytes) >> 10,
                 (uint64_t)ai->allocationSize >> 10);
    }
    return ok;
}

static bool buffer_create_for(PvkBuffer *b, VkDeviceSize size, VkFlags usage,
                              bool device_local, bool shared)
{
    uint32_t both[2] = { g_pvk.family, g_pvk.copy_family };
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = shared,
        .queueFamilyIndexCount = shared ? 2u : 0,
        .pQueueFamilyIndices = shared ? both : NULL,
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
        !(device_local ? allocate_device(&ai, 0.9f, &b->mem) &&
                         (b->bytes = req.size)
                       : g_pvk.allocate_memory(g_pvk.dev, &ai, NULL,
                                               &b->mem) == VK_SUCCESS) ||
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

static bool buffer_create(PvkBuffer *b, VkDeviceSize size, VkFlags usage,
                          bool device_local)
{
    return buffer_create_for(b, size, usage, device_local,
                             device_local && g_pvk.copy_compute);
}

bool pvk_shared_buffer(PvkBuffer *b, VkDeviceSize bytes)
{
    if (b->cap >= bytes) {
        return true;
    }
    buffer_destroy(b);
    return buffer_create_for(b, bytes, 0x01u | 0x02u | 0x20u, true,
                             g_pvk.copy_queue != 0);
}

bool pvk_device_buffer(PvkBuffer *b, VkDeviceSize bytes)
{
    if (b->cap >= bytes) {
        return true;
    }
    buffer_destroy(b);
    return buffer_create(b, bytes, 0x01u | 0x02u | 0x20u, true);
}

bool pvk_host_buffer(PvkBuffer *b, VkDeviceSize bytes)
{
    if (b->cap >= bytes) {
        return true;
    }
    buffer_destroy(b);
    return buffer_create(b, bytes, 0x01u | 0x02u | 0x20u, false);
}

/*
 * perf-max: draws whose results nobody on the CPU needs are submitted without
 * waiting (a wait per draw cost ~0.25 ms, ~40 times per 4K UI frame). Each
 * one owns a slot: command buffer, fence, descriptor sets, occlusion query.
 * Their arena data stays in place until all of them are complete.
 * PROSPERO_VK_DRAW_ASYNC=0 waits for every draw.
 */
#define PVK_TRASH 1024
#define PVK_DS_SLOTS 2048u

typedef struct PvkLearnedCheck {
    PvkLearned *learned;
    uint64_t pgm;
    PvkPicks *picks;
    uint64_t picks_id;
    VkDeviceSize status;
} PvkLearnedCheck;

typedef struct PvkSlot {
    uint64_t frame_submit;
    VkCommandBuffer cmd;
    VkFence fence;
    VkQueryPool query;                  /* PVK_BATCH_OPS of them */
    uint32_t nqueries;                  /* used, if zpass_cp */
    ProsperoGpuCp *zpass_cp;
    bool redo;                  /* its samples count in pvk_redo_samples */
    bool busy;                          /* submitted, not known complete */
    PvkLearnedCheck checks[PVK_BATCH_OPS];
    uint32_t nchecks;
} PvkSlot;

static struct {
    VkDescriptorSet sets[PVK_DS_SLOTS][2];
    uint64_t value[PVK_DS_SLOTS];
    uint32_t next;
    uint64_t done;
} g_ds_ring;

static struct {
    bool open;
    bool recording;
    bool pass_open;
    bool host_writes;
    bool has_zpass;
    bool used_img_pipe;
    bool used_ms;
    bool last_was_compute;
    bool leaves;                        /* see pvk_batch_leaves() */
    uint32_t ops;
    uint64_t value;
    ProsperoGpuCp *zpass_cp;
    bool zpass_redo;
    VkFramebuffer fb;
    uint32_t pass_idx;
    VkPipeline bound_gfx_pipe;
    bool has_vp, has_sc;
    VkViewport vp;
    VkRect2D sc;
    PvkLearnedCheck checks[PVK_BATCH_OPS];
    uint32_t nchecks;
    uint32_t serial;                    /* of the batch, never 0 */
} g_batch;

static struct {
    PvkSlot slot[PVK_SLOTS];
    uint32_t n;                         /* slots created, 0 = no ring */
    uint32_t cur, last, busy;
    VkImageView trash[PVK_TRASH];
    uint32_t ntrash;
    VkPipeline retired[PVK_TRASH];
    uint32_t nretired;
} g_ring;

static bool g_side_open;
static void cs_unwaited(uint64_t value);
static void cs_jobs_init(void);

/*
 * With PROSPERO_GPU_FRAME_TRACE: the host GPU's time per submission, as a
 * mark that names the draw or dispatch it was made for. One pair for each
 * ring slot, one for side submissions, and one for each of what
 * pvk_submit_beside() takes, told of when its command buffer is used again.
 */
#define TIME_PAIRS  (PVK_SLOTS + 1u + PVK_TIME_BESIDE)

static struct {
    VkQueryPool pool;
    bool open[TIME_PAIRS];
    uint64_t owner[TIME_PAIRS], value[TIME_PAIRS];
    /*
     * With PROSPERO_GPU_OP_TIME=1 also one stamp after each draw or dispatch
     * of a batch: "op-time" is what it adds to the time of its submission.
     */
    VkQueryPool op_pool;
    uint32_t nops[PVK_SLOTS];
    uint64_t op_owner[PVK_SLOTS][PVK_BATCH_OPS];
} g_time;

static uint32_t time_index(void)
{
    return g_ring.n && !g_side_open ? g_ring.cur : PVK_SLOTS;
}

static void time_begin_at(VkCommandBuffer cmd, uint32_t i)
{
    g_time.open[i] = false;
    g_time.value[i] = 0;
    if (g_time.pool && gpu_frame_tracing()) {
        g_pvk.cmd_reset_query(cmd, g_time.pool, i * 2u, 2);
        g_pvk.cmd_timestamp(cmd, 0x2000u /* BOTTOM_OF_PIPE */, g_time.pool,
                            i * 2u);
        g_time.open[i] = true;
    }
}

static void time_begin(VkCommandBuffer cmd)
{
    uint32_t i = time_index();

    time_begin_at(cmd, i);
    if (i < PVK_SLOTS) {
        g_time.nops[i] = 0;
        if (g_time.op_pool && g_time.open[i]) {
            g_pvk.cmd_reset_query(cmd, g_time.op_pool, i * PVK_BATCH_OPS,
                                  PVK_BATCH_OPS);
        }
    }
}

/* One more draw or dispatch of the open batch is recorded. */
static void time_op(VkCommandBuffer cmd)
{
    uint32_t i = g_ring.cur, n;

    if (!g_time.op_pool || !g_time.open[i] ||
        (n = g_time.nops[i]) >= PVK_BATCH_OPS) {
        return;
    }
    g_pvk.cmd_timestamp(cmd, 0x2000u, g_time.op_pool, i * PVK_BATCH_OPS + n);
    g_time.op_owner[i][n] = gpu_frame_owner();
    g_time.nops[i]++;
}

static void time_end_at(VkCommandBuffer cmd, uint64_t value, uint32_t i)
{
    if (g_time.open[i]) {
        g_pvk.cmd_timestamp(cmd, 0x2000u, g_time.pool, i * 2u + 1u);
        g_time.owner[i] = gpu_frame_owner();
        g_time.value[i] = value;
    }
}

static void time_end(VkCommandBuffer cmd, uint64_t value)
{
    time_end_at(cmd, value, time_index());
}

/* The submission is complete. */
static void time_report(uint32_t i)
{
    uint64_t t[2];

    if (!g_time.open[i]) {
        return;
    }
    g_time.open[i] = false;
    if (g_pvk.ready && g_time.value[i] &&
        g_pvk.get_query_results(g_pvk.dev, g_time.pool, i * 2u, 2, sizeof(t),
                                t, 8, 0x1u /* 64 */) == VK_SUCCESS) {
        gpu_frame_mark("gpu-time", t[1] - t[0], g_time.owner[i],
                       g_time.value[i], t[0]);
        if (i < PVK_SLOTS && g_time.nops[i]) {
            uint64_t at[PVK_BATCH_OPS], from = t[0];
            uint32_t n = g_time.nops[i], j;

            if (g_pvk.get_query_results(g_pvk.dev, g_time.op_pool,
                                        i * PVK_BATCH_OPS, n, n * sizeof(at[0]),
                                        at, 8, 0x1u) == VK_SUCCESS) {
                for (j = 0; j < n; j++) {
                    gpu_frame_mark("op-time", at[j] - from,
                                   g_time.op_owner[i][j], g_time.value[i], j);
                    from = at[j];
                }
            }
        }
    }
}

void pvk_beside_begun(VkCommandBuffer cmd, uint32_t i)
{
    i += PVK_SLOTS + 1u;
    time_report(i);                     /* of what it was used for before */
    time_begin_at(cmd, i);
}

uint64_t pvk_submit_beside_nth(VkCommandBuffer cmd, uint32_t i)
{
    i += PVK_SLOTS + 1u;
    time_end_at(cmd, 0, i);
    g_time.value[i] = pvk_submit_beside(cmd);
    return g_time.value[i];
}

static bool learned_late(PvkLearned *l, uint64_t pgm, PvkPicks *picks,
                         uint64_t picks_id, const uint8_t *status);

bool pvk_redo_count;
uint64_t pvk_redo_samples;

static void slot_retire(PvkSlot *s)
{
    uint64_t samples = 0, count[PVK_BATCH_OPS];

    if (!s->busy) {
        return;
    }
    time_report(s - g_ring.slot);
    if (s->zpass_cp && s->nqueries && g_pvk.ready &&
        g_pvk.get_query_results(g_pvk.dev, s->query, 0, s->nqueries,
                                s->nqueries * sizeof(count[0]), count,
                                sizeof(count[0]),
                                0x1u | 0x2u /* 64, WAIT */) == VK_SUCCESS) {
        uint32_t j;

        for (j = 0; j < s->nqueries; j++) {
            samples += count[j];
        }
        prospero_cp_zpass_add(s->zpass_cp, samples);
        if (s->redo) {
            pvk_redo_samples += samples;
        }
    }
    if (s->nchecks && g_pvk.ready) {
        uint32_t j;

        for (j = 0; j < s->nchecks; j++) {
            const PvkLearnedCheck *c = &s->checks[j];

            pvk_learned_missed |= !learned_late(c->learned, c->pgm,
                                                c->picks, c->picks_id,
                                                g_pvk.arena.map + c->status);
        }
    }
    s->nchecks = 0;
    s->nqueries = 0;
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
    if (g_pvk.ready) {
        for (i = 0; i < g_ring.nretired; i++) {
            g_pvk.destroy_pipeline(g_pvk.dev, g_ring.retired[i], NULL);
        }
    }
    g_ring.nretired = 0;
    pvk_defer_reap();
}

static void ring_retire_done(void)
{
    uint64_t done;
    uint32_t i;

    pvk_defer_reap();
    if (!g_pvk.timeline || !g_ring.busy) {
        return;
    }
    done = pvk_timeline_now();
    for (i = 0; i < g_ring.n && g_ring.busy; i++) {
        PvkSlot *r = &g_ring.slot[(g_ring.last + 1u + i) % g_ring.n];

        if (r->busy && r->frame_submit <= done) {
            slot_retire(r);
        }
    }
}

/*
 * vkQueueSubmit takes 27 us and RE3's scene has 900 a frame: a thread of its
 * own does them, in order. Whoever waits for one first waits until it is on
 * its way. PROSPERO_VK_SUBMIT=0: where they are made.
 */
#define PVK_SENDS 256u

/* Times that the CPU waited for a dispatch because it wanted its results. */
static uint32_t pvk_cs_asked;

static struct {
    bool on, failed;            /* atomic */
    QemuThread thread;
    QemuMutex lock;
    QemuMutex queue;            /* the VkQueue is one thread's at a time */
    QemuCond more, less;
    struct {
        VkCommandBuffer cmd;
        VkFence fence;
        uint64_t value;
        uint64_t after;         /* of the other queue: this one first */
        bool copy;              /* to the copy queue */
    } e[PVK_SENDS];
    uint64_t put, got;
    uint64_t sent;              /* atomic: the newest value on its way */
} g_send;

/*
 * The values that went to the copy queue. A value is done once both queues have
 * done all of theirs up to it, so whoever knows only values need not care.
 */
#define PVK_COPIES 1024u

static struct {
    uint64_t val[PVK_COPIES];
    uint64_t n;
    uint64_t before;            /* pvk_copy_before(), until a submission has it */
} g_copies;
static QemuMutex g_copies_lock;

/* The newest value up to `value` of each queue; 0: none that matters. */
static void copies_split(uint64_t value, uint64_t *drawn, uint64_t *copied)
{
    uint64_t i;

    *drawn = value;
    *copied = 0;
    if (!g_pvk.copy_queue) {
        return;
    }
    qemu_mutex_lock(&g_copies_lock);
    for (i = g_copies.n; i && g_copies.n - i < PVK_COPIES; i--) {
        uint64_t c = g_copies.val[(i - 1u) % PVK_COPIES];

        if (c > value) {
            continue;
        }
        *copied = *copied ? *copied : c;
        if (c != *drawn) {
            break;
        }
        --*drawn;
    }
    qemu_mutex_unlock(&g_copies_lock);
}

void pvk_copy_before(uint64_t value)
{
    pvk_guest_copy_lbl_flush();
    qemu_mutex_lock(&g_copies_lock);
    g_copies.before = MAX(g_copies.before, value);
    qemu_mutex_unlock(&g_copies_lock);
}

uint64_t pvk_copied_now(void)
{
    uint64_t now = 0;

    if (g_pvk.copy_queue && g_pvk.ready) {
        g_pvk.semaphore_value(g_pvk.dev, g_pvk.copied, &now);
    }
    return now;
}

/* What vkWaitSemaphores() needs for `value`. */
static void copies_wait_info(uint64_t value, VkSemaphoreWaitInfo *wi,
                             VkSemaphore sem[2], uint64_t val[2])
{
    sem[0] = g_pvk.timeline;
    sem[1] = g_pvk.copied;
    copies_split(value, &val[0], &val[1]);
    *wi = (VkSemaphoreWaitInfo){
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = val[1] ? 2u : 1u,
        .pSemaphores = sem,
        .pValues = val,
    };
}

static bool send_now(VkCommandBuffer cmd, VkFence fence, uint64_t value,
                     uint64_t after, bool copy)
{
    static const VkFlags all = PVK_STAGE_ALL;
    VkTimelineSemaphoreSubmitInfo ti = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = after != 0,
        .pWaitSemaphoreValues = &after,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &value,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };

    if (g_pvk.timeline) {
        si.pNext = &ti;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = copy ? &g_pvk.copied : &g_pvk.timeline;
        if (after) {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = copy ? &g_pvk.timeline : &g_pvk.copied;
            si.pWaitDstStageMask = &all;
        }
    }
    return g_pvk.queue_submit(copy ? g_pvk.copy_queue : g_pvk.queue, 1, &si,
                              fence) == VK_SUCCESS;
}

static void *send_thread(void *opaque)
{
    qemu_mutex_lock(&g_send.lock);
    for (;;) {
        typeof(g_send.e[0]) e;
        bool ok;

        while (g_send.put == g_send.got) {
            qemu_cond_wait(&g_send.more, &g_send.lock);
        }
        e = g_send.e[g_send.got % PVK_SENDS];
        qemu_mutex_unlock(&g_send.lock);
        qemu_mutex_lock(&g_send.queue);
        /* After one that failed no other may run: it could rely on it. */
        ok = !qatomic_read(&g_send.failed) &&
             send_now(e.cmd, e.fence, e.value, e.after, e.copy);
        qemu_mutex_unlock(&g_send.queue);
        qemu_mutex_lock(&g_send.lock);
        if (!ok) {
            qatomic_set(&g_send.failed, true);
        }
        g_send.got++;
        qatomic_store_release(&g_send.sent, e.value);
        qemu_cond_broadcast(&g_send.less);
    }
    return NULL;
}

static void send_start(void)
{
    qemu_mutex_init(&g_copies_lock);
    memset(&g_copies, 0, sizeof(g_copies));
    qemu_mutex_init(&g_send.lock);
    qemu_mutex_init(&g_send.queue);
    qemu_cond_init(&g_send.more);
    qemu_cond_init(&g_send.less);
    if (g_pvk.timeline && g_strcmp0(getenv("PROSPERO_VK_SUBMIT"), "0")) {
        qemu_thread_create(&g_send.thread, "prospero-submit", send_thread,
                           NULL, QEMU_THREAD_DETACHED);
        g_send.on = true;
    }
}

/* `cmd` has ended. False: the device is lost, now or before. */
static bool send_to(VkCommandBuffer cmd, VkFence fence, uint64_t value,
                    bool copy)
{
    uint64_t after = 0, none;

    if (copy) {
        copies_split(value - 1u, &after, &none);
        qemu_mutex_lock(&g_copies_lock);
        g_copies.val[g_copies.n++ % PVK_COPIES] = value;
        qemu_mutex_unlock(&g_copies_lock);
    } else if (g_pvk.copy_queue) {
        qemu_mutex_lock(&g_copies_lock);
        after = g_copies.before;
        g_copies.before = 0;
        qemu_mutex_unlock(&g_copies_lock);
    }
    if (!g_send.on) {
        return send_now(cmd, fence, value, after, copy);
    }
    if (qatomic_read(&g_send.failed)) {
        return false;
    }
    qemu_mutex_lock(&g_send.lock);
    while (g_send.put - g_send.got == PVK_SENDS) {
        qemu_cond_wait(&g_send.less, &g_send.lock);
    }
    g_send.e[g_send.put % PVK_SENDS].cmd = cmd;
    g_send.e[g_send.put % PVK_SENDS].fence = fence;
    g_send.e[g_send.put % PVK_SENDS].value = value;
    g_send.e[g_send.put % PVK_SENDS].after = after;
    g_send.e[g_send.put % PVK_SENDS].copy = copy;
    g_send.put++;
    qemu_cond_signal(&g_send.more);
    qemu_mutex_unlock(&g_send.lock);
    return true;
}

static bool send_later(VkCommandBuffer cmd, VkFence fence, uint64_t value)
{
    return send_to(cmd, fence, value, false);
}

/* Any thread: until `value` is on its way. False: it never will be. */
static bool send_wait(uint64_t value)
{
    if (!g_send.on) {
        return true;
    }
    if (qatomic_load_acquire(&g_send.sent) < value) {
        qemu_mutex_lock(&g_send.lock);
        while (g_send.sent < value && g_send.put != g_send.got) {
            qemu_cond_wait(&g_send.less, &g_send.lock);
        }
        qemu_mutex_unlock(&g_send.lock);
    }
    return !qatomic_read(&g_send.failed);
}

/* A wait may cover many submissions. Preserve the trigger via the parent,
 * keep its duration unassigned to any one shader. */
static VkResult frame_fence_wait(VkFence fence, uint64_t value)
{
    GPU_FRAME_OWNED(wait_span, "fence-wait", 0, value);

    if (!send_wait(value)) {
        return (VkResult)-4 /* DEVICE_LOST */;
    }
    if (g_pvk.copy_queue) {
        /* Whoever waits takes all that came before for done as well. */
        VkSemaphoreWaitInfo wi;
        VkSemaphore sem[2];
        uint64_t val[2];
        VkResult result;

        copies_wait_info(value, &wi, sem, val);
        result = val[1] ? g_pvk.wait_semaphores(g_pvk.dev, &wi,
                                                5ULL * NANOSECONDS_PER_SECOND)
                        : VK_SUCCESS;
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    return g_pvk.wait_fences(g_pvk.dev, 1, &fence, 1,
                             5ULL * NANOSECONDS_PER_SECOND);
}

/*
 * PROSPERO_GPU_TUNE=FILE: bits to compare settings with while a game runs, read
 * twice a second. 1: no checkpoints.
 */
static uint32_t pvk_tune(void)
{
    static const char *path;
    static bool known;
    static int64_t next;
    static uint32_t bits;
    int64_t now;

    if (!known) {
        known = true;
        path = getenv("PROSPERO_GPU_TUNE");
    }
    if (path && (now = g_get_monotonic_time()) >= next) {
        g_autofree char *text = NULL;

        next = now + G_USEC_PER_SEC / 2;
        if (g_file_get_contents(path, &text, NULL, NULL)) {
            bits = strtoul(text, NULL, 0);
        }
    }
    return bits;
}

void pvk_checkpoint(VkCommandBuffer cmd, uint64_t what)
{
    if (g_pvk.set_checkpoint && !(pvk_tune() & 1u)) {
        g_pvk.set_checkpoint(cmd, (const void *)(uintptr_t)what);
    }
}

/*
 * Where the driver put what, and what it took away again: tells what lies at
 * the address of a fault. PROSPERO_VK_ADDRESSES=0: not kept.
 */
#define PVK_PLACES 65536u
#define PVK_WRITES 128u

static struct {
    GMutex lock;
    struct {
        uint64_t base, size, handle;
        int64_t when;
        int type;
        bool unbind, internal;
    } *place;
    uint64_t nplaces;
    struct {
        uint64_t value, from, to, at, bytes;
    } write[PVK_WRITES];
    uint64_t nwrites;
} g_place;

static bool places_wanted(void)
{
    return g_strcmp0(getenv("PROSPERO_VK_ADDRESSES"), "0") != 0;
}

static VkBool32 place_note(int severity, VkFlags type,
                           const ProsperoVkMessage *m, void *opaque)
{
    const ProsperoVkBinding *b = m->pNext;

    while (b && b->sType != 1000354001 /* ADDRESS_BINDING_CALLBACK_DATA */) {
        b = b->pNext;
    }
    if (!b) {
        return 0;
    }
    g_mutex_lock(&g_place.lock);
    if (!g_place.place) {
        g_place.place = g_malloc0_n(PVK_PLACES, sizeof(*g_place.place));
    }
    {
        typeof(g_place.place) p = &g_place.place[g_place.nplaces++ %
                                                 PVK_PLACES];

        p->base = b->base;
        p->size = b->size;
        p->unbind = b->unbind;
        p->internal = b->flags & 1u;
        p->when = g_get_monotonic_time();
        p->type = m->nobjects ? m->objects[0].type : 0;
        p->handle = m->nobjects ? m->objects[0].handle : 0;
    }
    g_mutex_unlock(&g_place.lock);
    return 0;
}

void pvk_note_write(uint64_t value, VkBuffer from, VkBuffer to, uint64_t at,
                    uint64_t bytes)
{
    typeof(&g_place.write[0]) w = &g_place.write[g_place.nwrites++ %
                                                 PVK_WRITES];

    w->value = value;
    w->from = (uintptr_t)from;
    w->to = (uintptr_t)to;
    w->at = at;
    w->bytes = bytes;
}

static void place_tell(uint64_t i)
{
    typeof(g_place.place) p = &g_place.place[i % PVK_PLACES];

    qemu_log("prospero-vk: lost: %s 0x%" PRIx64 " +0x%" PRIx64 " object %d "
             "0x%" PRIx64 "%s, %.3f s before\n", p->unbind ? "freed" : "bound",
             p->base, p->size, p->type, p->handle,
             p->internal ? " (the driver's)" : "",
             (g_get_monotonic_time() - p->when) / 1e6);
}

/* What was at `address`, newest first, and what lies next to it. */
static void places_lost(uint64_t address, uint64_t slack)
{
    uint64_t first = g_place.nplaces - MIN(g_place.nplaces, PVK_PLACES);
    uint64_t i, below = UINT64_MAX, above = UINT64_MAX;
    uint32_t told = 0;

    if (!g_place.place) {
        return;
    }
    for (i = g_place.nplaces; i-- > first; ) {
        typeof(g_place.place) p = &g_place.place[i % PVK_PLACES];

        if (address + slack >= p->base && address < p->base + p->size + slack) {
            if (told++ < 12u) {
                place_tell(i);
            }
        } else if (p->base > address) {
            if (above == UINT64_MAX ||
                p->base < g_place.place[above % PVK_PLACES].base) {
                above = i;
            }
        } else if (below == UINT64_MAX ||
                   p->base + p->size > g_place.place[below % PVK_PLACES].base +
                                       g_place.place[below % PVK_PLACES].size) {
            below = i;
        }
    }
    qemu_log("prospero-vk: lost: %u notes of 0x%" PRIx64 "; next to it:\n",
             told, address);
    if (below != UINT64_MAX) {
        place_tell(below);
    }
    if (above != UINT64_MAX) {
        place_tell(above);
    }
}

/* Where a buffer lay, last. */
static void place_of(const char *what, uint64_t handle)
{
    uint64_t first = g_place.nplaces - MIN(g_place.nplaces, PVK_PLACES), i;

    for (i = g_place.nplaces; g_place.place && i-- > first; ) {
        if (g_place.place[i % PVK_PLACES].handle == handle) {
            qemu_log("prospero-vk: lost: %s:\n", what);
            place_tell(i);
            return;
        }
    }
}

static void writes_lost(uint64_t done)
{
    uint64_t i = g_place.nwrites - MIN(g_place.nwrites, PVK_WRITES);

    for (; i < g_place.nwrites; i++) {
        typeof(&g_place.write[0]) w = &g_place.write[i % PVK_WRITES];

        if (w->value + 40u < g_pvk.submit_value) {
            continue;
        }
        qemu_log("prospero-vk: lost: submission 0x%" PRIx64 " wrote 0x%" PRIx64
                 " bytes to 0x%" PRIx64 "\n", w->value, w->bytes, w->at);
        place_of("from", w->from);
        place_of("to", w->to);
    }
}

void pvk_lost(const char *what)
{
    /* VkDeviceFaultAddressTypeEXT */
    static const char *const kinds[] = {
        "nothing", "a read of", "a write to", "code at", "an instruction at",
        "an invalid instruction at", "a faulting instruction at",
    };
    bool first = g_pvk.ready;
    uint64_t done = 0;
    uint32_t i;

    g_pvk.ready = false;
    g_timeline_seen = 0;
    g_timeline_polled_ns = 0;
    qemu_log_mask(LOG_UNIMP, "prospero-vk: %s; host GPU disabled\n", what);
    if (!first) {
        return;
    }
    if (g_pvk.timeline && g_pvk.semaphore_value) {
        g_pvk.semaphore_value(g_pvk.dev, g_pvk.timeline, &done);
    }
    qemu_log("prospero-vk: lost: %" PRIu64 " submissions done of %" PRIu64
             ", %" PRIu64 " MiB in use\n", done, g_pvk.submit_value,
             g_pvk.device_bytes / MiB);
    if (g_pvk.get_checkpoints) {
        ProsperoVkCheckpoint at[16];
        uint32_t n = ARRAY_SIZE(at);

        memset(at, 0, sizeof(at));
        for (i = 0; i < n; i++) {
            at[i].sType = 1000206000 /* CHECKPOINT_DATA_NV */;
        }
        qemu_mutex_lock(&g_send.queue);
        g_pvk.get_checkpoints(g_pvk.queue, &n, at);
        qemu_mutex_unlock(&g_send.queue);
        for (i = 0; i < n; i++) {
            /* Stage 1: begun last, 0x2000: finished last. */
            qemu_log("prospero-vk: lost: stage 0x%x at 0x%" PRIx64 "\n",
                     at[i].stage, (uint64_t)(uintptr_t)at[i].marker);
        }
    }
    if (g_pvk.fault_info) {
        ProsperoVkFaultCounts n = {
            .sType = 1000341001 /* DEVICE_FAULT_COUNTS_EXT */,
        };
        g_autofree ProsperoVkFaultInfo *info = g_new0(ProsperoVkFaultInfo, 1);

        info->sType = 1000341002 /* DEVICE_FAULT_INFO_EXT */;
        if (g_pvk.fault_info(g_pvk.dev, &n, NULL) != VK_SUCCESS) {
            n.addresses = n.vendors = 0;
        }
        n.addresses = MIN(n.addresses, 64u);
        n.vendors = MIN(n.vendors, 64u);
        n.binary = 0;
        info->addresses = g_new0(ProsperoVkFaultAddress, n.addresses + 1u);
        info->vendors = g_new0(ProsperoVkFaultVendor, n.vendors + 1u);
        if (g_pvk.fault_info(g_pvk.dev, &n, info) >= 0) {
            qemu_log("prospero-vk: lost: %.255s\n", info->description);
            for (i = 0; i < n.addresses; i++) {
                uint32_t kind = info->addresses[i].type;

                qemu_log("prospero-vk: lost: %s 0x%" PRIx64 " (+-0x%" PRIx64
                         ")\n", kind < ARRAY_SIZE(kinds) ? kinds[kind] : "?",
                         info->addresses[i].address,
                         info->addresses[i].precision);
                g_mutex_lock(&g_place.lock);
                places_lost(info->addresses[i].address,
                            info->addresses[i].precision);
                g_mutex_unlock(&g_place.lock);
            }
            for (i = 0; i < n.vendors; i++) {
                qemu_log("prospero-vk: lost: %.255s 0x%" PRIx64 " 0x%" PRIx64
                         "\n", info->vendors[i].description,
                         info->vendors[i].code, info->vendors[i].data);
            }
        }
        g_free(info->addresses);
        g_free(info->vendors);
    }
    g_mutex_lock(&g_place.lock);
    writes_lost(done);
    g_mutex_unlock(&g_place.lock);
}

static bool slot_wait(PvkSlot *s)
{
    if (g_pvk.ready &&
        frame_fence_wait(s->fence, s->frame_submit) != VK_SUCCESS) {
        pvk_lost("deferred draw failed");
    }
    return g_pvk.ready;
}

bool pvk_drain(void)
{
    bool ok = true;

    if (!g_side_open && g_batch.open && !g_batch.recording) {
        ok = pvk_batch_flush();
    }
    if (g_ring.busy) {
        /* A fence covers everything submitted to the queue before it. */
        ok &= slot_wait(&g_ring.slot[g_ring.last]);
        ring_retire_all();
    }
    return pvk_guest_wait() && ok;
}

/*
 * Deferred draws and compute both submit through submit_slot(). A fence
 * retires their use of a pipeline even if CPU write-back is still pending.
 */
void pvk_pipeline_retire(VkPipeline pipe)
{
    if (g_pvk.timeline && g_pvk.ready) {
        pvk_defer_push(&(PvkDefer){ .value = pvk_defer_tag(), .pipe = pipe });
        return;
    }
    if (g_ring.busy && g_ring.nretired == PVK_TRASH) {
        pvk_drain();
    }
    if (g_ring.busy) {
        g_ring.retired[g_ring.nretired++] = pipe;
    } else if (g_pvk.ready) {
        g_pvk.destroy_pipeline(g_pvk.dev, pipe, NULL);
    }
}

void pvk_view_retire(VkImageView view)
{
    if (g_pvk.timeline && g_pvk.ready) {
        pvk_defer_push(&(PvkDefer){ .value = pvk_defer_tag(), .view = view });
        return;
    }
    if (g_ring.busy && g_ring.ntrash == PVK_TRASH) {
        pvk_drain();
    }
    if (g_ring.busy) {
        g_ring.trash[g_ring.ntrash++] = view;
    } else {
        g_pvk.destroy_view(g_pvk.dev, view, NULL);
    }
}

static uint32_t cs_queued(void);
static bool cs_complete_to(uint64_t value);
static bool cs_ranges_enabled(void);

uint32_t pvk_ring_slot(void)
{
    return g_ring.cur;
}

/*
 * The arena is a ring: what lies at its start is used again as soon as the
 * host GPU and the queued write-backs are done with it, not when both have
 * nothing left to do. An item is what was allocated between two reservations;
 * `value` is the newest submission that may use it. The last one is open.
 */
#define PVK_ARENA_MAX   (1024ULL * MiB)
#define PVK_ARENA_ITEMS 4096u

static struct {
    struct {
        VkDeviceSize at;
        uint64_t value;
        uint32_t lap;
    } item[PVK_ARENA_ITEMS];
    uint32_t first, n;
    uint32_t lap, changes;
    VkDeviceSize limit;                 /* allocate up to here; 0: the end */
    bool refused;                       /* an allocation has failed */
} g_lap;

static bool arena_small(void)
{
    /* PROSPERO_VK_ARENA_SMALL=1, for tests: go around often. */
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_ARENA_SMALL"), "1") == 0;
    }
    return on;
}

static bool arena_ring(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_ARENA_RING"), "0") != 0;
    }
    return on && g_pvk.timeline && cs_ranges_enabled();
}

static VkDeviceSize arena_limit(void)
{
    return g_side_open || !g_lap.limit ? g_pvk.arena.cap : g_lap.limit;
}

bool pvk_arena_ring_on(void)
{
    return arena_ring();
}

bool pvk_arena_refused(void)
{
    return g_lap.refused;
}

void pvk_arena_refused_clear(void)
{
    g_lap.refused = false;
}

VkDeviceSize pvk_arena_limit(void)
{
    return arena_limit();
}

static void arena_lap_reset(void)
{
    g_lap.first = g_lap.n = 0;
    g_lap.limit = 0;
    g_lap.changes++;
}

/* A new item starts at `at`. False: there are too many. */
static bool arena_item(VkDeviceSize at)
{
    uint32_t last = (g_lap.first + g_lap.n - 1u) % PVK_ARENA_ITEMS;

    g_lap.changes++;
    if (g_lap.n && g_lap.item[last].lap == g_lap.lap &&
        at - g_lap.item[last].at < 256u * KiB) {
        return true;                    /* goes on with a small one */
    }
    if (g_lap.n == PVK_ARENA_ITEMS) {
        return false;
    }
    last = (g_lap.first + g_lap.n++) % PVK_ARENA_ITEMS;
    g_lap.item[last].at = at;
    g_lap.item[last].value = g_pvk.submit_value;
    g_lap.item[last].lap = g_lap.lap;
    return true;
}

/*
 * Find `bytes` in the ring, waiting for as little as possible. False: only
 * an empty, or larger, arena will do.
 */
static bool arena_ring_reserve(VkDeviceSize used, VkDeviceSize bytes)
{
    VkDeviceSize cap = g_pvk.arena.cap, limit = g_lap.limit;
    VkDeviceSize need = bytes + 256u * KiB;     /* an estimate a bit short */
    uint32_t drop = 0, lap = g_lap.lap, changes, i;
    uint64_t value = 0;
    bool around = false;

    if (g_lap.n) {
        g_lap.item[(g_lap.first + g_lap.n - 1u) % PVK_ARENA_ITEMS].value =
            g_pvk.submit_value;
    }
    for (;;) {
        typeof(g_lap.item[0]) *it = &g_lap.item[(g_lap.first + drop) %
                                                PVK_ARENA_ITEMS];

        if (limit ? used + need <= limit : used + bytes <= cap) {
            break;
        }
        if (limit) {
            /* The oldest item of the lap before goes. */
            value = MAX(value, it->value);
            drop++;
            it = &g_lap.item[(g_lap.first + drop) % PVK_ARENA_ITEMS];
            if (drop == g_lap.n || it->lap == lap) {
                limit = 0;
            } else {
                limit = MAX(it->at, 1u);
            }
        } else if (around || drop == g_lap.n || need > cap) {
            return false;
        } else {
            around = true;
            used = 0;
            lap++;
            limit = MAX(it->at, 1u);
        }
    }
    if (value) {
        uint64_t now = pvk_timeline_now();

        /* A good piece at once, if it is free: each time ends some jobs. */
        while (limit && limit < used + need + 64u * MiB) {
            typeof(g_lap.item[0]) *it = &g_lap.item[(g_lap.first + drop) %
                                                    PVK_ARENA_ITEMS];

            if (it->value > now) {
                break;
            }
            value = MAX(value, it->value);
            drop++;
            it = &g_lap.item[(g_lap.first + drop) % PVK_ARENA_ITEMS];
            limit = drop == g_lap.n || it->lap == lap ? 0 : MAX(it->at, 1u);
        }
        if (value > now && cap < PVK_ARENA_MAX && !arena_small()) {
            return false;               /* better grow than wait */
        }
        gpu_frame_mark("arena-around", bytes, value, now, g_pvk.submit_value);
        changes = g_lap.changes;
        if (!cs_complete_to(value) || !pvk_timeline_wait(value)) {
            return false;
        }
        for (i = 0; i < g_ring.n && g_ring.busy; i++) {
            PvkSlot *s = &g_ring.slot[(g_ring.last + 1u + i) % g_ring.n];

            if (s->busy && s->frame_submit <= value) {
                slot_retire(s);
            }
        }
        if (changes != g_lap.changes) {
            return false;
        }
    }
    g_lap.first = (g_lap.first + drop) % PVK_ARENA_ITEMS;
    g_lap.n -= drop;
    g_lap.lap = lap;
    g_lap.limit = limit;
    g_pvk.arena_used = used;
    return arena_item(used);
}

/* Grow the arena. Only valid between submissions. */
bool pvk_arena_reserve(VkDeviceSize bytes)
{
    VkDeviceSize cap = 16u * MiB;

    if (!g_side_open && g_batch.open && !g_batch.recording) {
        VkDeviceSize used = ROUND_UP(g_pvk.arena_used, PVK_ALIGN);

        if (used + bytes <= arena_limit()) {
            g_pvk.arena_used = used;
            return true;
        }
        if (!pvk_batch_flush()) {
            return false;
        }
    }
    /* Queued write-backs read their part of the arena, too. */
    if ((g_ring.busy || cs_queued()) && !g_side_open) {
        VkDeviceSize used = ROUND_UP(g_pvk.arena_used, PVK_ALIGN);

        if (arena_ring()) {
            if (arena_ring_reserve(used, bytes)) {
                return true;
            }
        } else if (used + bytes <= g_pvk.arena.cap) {
            g_pvk.arena_used = used;
            return true;
        }
        gpu_frame_mark("arena-full", used, bytes, g_pvk.arena.cap, 0);
        pvk_cs_flush();
        pvk_drain();
        /* Room for a frame's worth of draws. */
        if (!arena_small()) {
            bytes = MAX(bytes, MIN(MAX(256u * MiB, arena_ring() ?
                                       g_pvk.arena.cap * 2u : 0),
                                   PVK_ARENA_MAX));
        }
    }
    g_pvk.arena_used = 0;
    if (!g_side_open) {
        arena_lap_reset();
        arena_item(0);
    }
    if (g_pvk.arena.cap >= bytes) {
        return true;
    }
    if (bytes > PVK_ARENA_MAX) {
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
                                 bool up, bool down)
{
    VkBufferCopy c = { offset, offset, bytes };

    if (!g_pvk.bind_buf) {
        return;
    }
    assert(g_mirror.nup < PVK_MIRROR_REGIONS);
    if (up) {
        g_mirror.up[g_mirror.nup++] = c;
    }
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
    pvk_barrier_transfer_to_compute(cmd);
}

static void pvk_arena_mirror_download(VkCommandBuffer cmd)
{
    pvk_barrier_compute_to_transfer(cmd);
    pvk_arena_mirror_copy(cmd, g_pvk.dev_arena.buf, g_pvk.arena.buf,
                          g_mirror.down, g_mirror.ndown);
    if (g_mirror.ndown || !cs_ranges_enabled()) {
        pvk_batch_mark_host_writes();
    }
}

static VkBuffer bind_buffer(void)
{
    return g_pvk.bind_buf ? g_pvk.bind_buf : g_pvk.arena.buf;
}

bool pvk_arena_alloc(VkDeviceSize bytes, VkDeviceSize *offset, uint8_t **map)
{
    VkDeviceSize at = ROUND_UP(g_pvk.arena_used, PVK_ALIGN);

    if (at + bytes > arena_limit()) {
        g_lap.refused = true;
        return false;
    }
    g_pvk.arena_used = at + bytes;
    *offset = at;
    if (map) {
        *map = g_pvk.arena.map + at;
    }
    return true;
}

VkImageView pvk_image_view_for(PvkImage *image, const uint8_t swz[4],
                               uint32_t aspect, bool *owned)
{
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image->img,
        .viewType = 1 /* 2D */,
        .format = image->format,
        .components = { swz[0], swz[1], swz[2], swz[3] },
        .subresourceRange = { aspect, 0, 1, 0, 1 },
    };
    VkImageView view = 0;
    uint32_t k;

    *owned = false;
    if (aspect == PVK_ASPECT_COLOR && !(image->usage & PVK_USAGE_DEPTH) &&
        image->view && !memcmp(image->swizzle, swz, 4)) {
        return image->view;
    }
    for (k = 0; k < image->nextra; k++) {
        if (image->extra[k].aspect == (uint8_t)aspect &&
            !memcmp(image->extra[k].swz, swz, 4)) {
            return image->extra[k].view;
        }
    }
    if (g_pvk.create_view(g_pvk.dev, &ci, NULL, &view) != VK_SUCCESS) {
        return 0;
    }
    if (image->nextra < PVK_IMAGE_EXTRA_VIEWS) {
        k = image->nextra++;
        image->extra[k].view = view;
        memcpy(image->extra[k].swz, swz, 4);
        image->extra[k].aspect = (uint8_t)aspect;
        return view;
    }
    *owned = true;
    return view;
}

void pvk_image_destroy(PvkImage *image)
{
    uint64_t val;
    uint32_t k;

    /* Cached framebuffers may reference this view; drop them first so they
     * precede the view in the deferred-destroy FIFO. */
    if (image->view) {
        pvk_fb_cache_drop(image->view);
    }
    if (!image->img && !image->view && !image->mem && !image->nextra) {
        memset(image, 0, sizeof(*image));
        return;
    }
    val = pvk_defer_tag();
    if (!g_pvk.timeline || !g_pvk.ready || !image->img ||
        val <= pvk_timeline_now()) {
        for (k = 0; k < image->nextra; k++) {
            g_pvk.destroy_view(g_pvk.dev, image->extra[k].view, NULL);
        }
        if (image->view) {
            g_pvk.destroy_view(g_pvk.dev, image->view, NULL);
        }
        if (image->img) {
            g_pvk.destroy_image(g_pvk.dev, image->img, NULL);
        }
        if (image->mem) {
            device_free(image->mem, image->bytes);
        }
        memset(image, 0, sizeof(*image));
        return;
    }
    for (k = 0; k < image->nextra; k++) {
        pvk_view_retire(image->extra[k].view);
    }
    pvk_defer_push(&(PvkDefer){
        .value = val,
        .view = image->view,
        .img = image->img,
        .mem = image->mem,
        .device_bytes = image->bytes,
    });
    memset(image, 0, sizeof(*image));
}

/*
 * Images and buffers that nothing holds any more, for the next that needs one
 * like it. Whoever only grows its own keeps what its largest user needed: in
 * RE3's scene 2.6 of 6.3 GB were such, and 120 textures a frame had to make
 * room and were loaded again (run 471).
 *
 * Commands being recorded may still use what is put here, so nothing is taken
 * or freed before the next ones, which begin with a full barrier.
 */
typedef struct PvkIdle {
    PvkImage image;             /* one of the two */
    PvkBuffer buf;
    uint64_t epoch, stamp;
} PvkIdle;

static struct {
    PvkIdle e[128];
    uint64_t epoch, stamp;
    uint64_t bytes;
} g_idle;

static uint64_t idle_bytes(const PvkIdle *e)
{
    return e->image.bytes + e->buf.bytes;
}

static bool idle_usable(const PvkIdle *e)
{
    return idle_bytes(e) && e->epoch != g_idle.epoch;
}

/* Free the one that has been there longest. */
static bool idle_trim(void)
{
    PvkIdle *old = NULL;
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(g_idle.e); i++) {
        PvkIdle *e = &g_idle.e[i];

        if (idle_usable(e) && (!old || e->stamp < old->stamp)) {
            old = e;
        }
    }
    if (!old) {
        return false;
    }
    g_idle.bytes -= idle_bytes(old);
    pvk_image_destroy(&old->image);
    pvk_defer_buffer(&old->buf);
    memset(old, 0, sizeof(*old));
    return true;
}

static PvkIdle *idle_slot(void)
{
    uint32_t i, tries;

    for (tries = 0; tries < 2u; tries++) {
        for (i = 0; i < ARRAY_SIZE(g_idle.e); i++) {
            if (!idle_bytes(&g_idle.e[i])) {
                return &g_idle.e[i];
            }
        }
        if (!idle_trim()) {
            break;
        }
    }
    return NULL;
}

static void idle_added(PvkIdle *e)
{
    e->epoch = g_idle.epoch;
    e->stamp = ++g_idle.stamp;
    g_idle.bytes += idle_bytes(e);
    while (g_idle.bytes > device_budget() / 16u && idle_trim()) {
    }
}

void pvk_image_put(PvkImage *image)
{
    PvkIdle *e = image->img && image->bytes ? idle_slot() : NULL;

    if (!e) {
        pvk_image_destroy(image);
        return;
    }
    e->image = *image;
    memset(image, 0, sizeof(*image));
    idle_added(e);
}

static void idle_take(PvkIdle *e)
{
    g_idle.bytes -= idle_bytes(e);
    memset(e, 0, sizeof(*e));
}

/*
 * A device buffer with room for `need`, but not for far more, to be written.
 * What it held is lost if it is another one than before.
 */
static bool buffer_fit(PvkBuffer *b, VkDeviceSize need)
{
    VkDeviceSize cap = ROUND_UP(need, MAX(64u * KiB, pow2floor(need) / 8u));
    PvkBuffer had = *b;
    PvkIdle *best = NULL, *e;
    uint32_t i;

    if (b->cap >= need && b->cap <= need * 2u + 256u * KiB) {
        pvk_guest_buf_written(b->buf);
        return true;
    }
    memset(b, 0, sizeof(*b));
    if (had.buf) {
        e = idle_slot();
        if (e) {
            e->buf = had;
            idle_added(e);
        } else {
            buffer_destroy(&had);
        }
    }
    for (i = 0; i < ARRAY_SIZE(g_idle.e); i++) {
        e = &g_idle.e[i];
        if (idle_usable(e) && e->buf.cap >= need &&
            e->buf.cap <= cap + cap / 4u &&
            (!best || e->buf.cap < best->buf.cap)) {
            best = e;
        }
    }
    if (best) {
        *b = best->buf;
        idle_take(best);
        pvk_guest_buf_written(b->buf);
        return true;
    }
    /* TRANSFER_SRC|DST, STORAGE */
    return buffer_create(b, cap, 0x01u | 0x02u | 0x20u, true);
}

static bool image_is(const PvkImage *image, uint32_t w, uint32_t h,
                     uint32_t levels, int format, uint32_t usage,
                     const uint8_t swizzle[4], RdnaSpirvView kind,
                     uint32_t slices, uint32_t samples)
{
    return image->img && image->w == w && image->h == h &&
           image->levels == levels && image->format == format &&
           image->usage == usage && image->kind == kind &&
           image->slices == slices && image->samples == samples &&
           !memcmp(image->swizzle, swizzle, 4);
}

/* Create, or keep the existing image when it already has this shape. */
static bool image_create_view(PvkImage *image, uint32_t w, uint32_t h,
                              uint32_t levels, int format, uint32_t usage,
                              uint32_t aspect, const uint8_t swizzle[4],
                              RdnaSpirvView kind, uint32_t slices,
                              uint32_t samples)
{
    bool volume = kind == RDNA_VIEW_3D;
    uint32_t layers = kind == RDNA_VIEW_2D_ARRAY ? slices : 1u;
    static const uint8_t identity[4] = { 0, 0, 0, 0 };
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = volume ? 2 : 1,
        .format = format,
        .extent = { w, h, volume ? slices : 1u },
        .mipLevels = levels,
        .arrayLayers = layers,
        .samples = samples,
        .usage = usage,
    };
    VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .viewType = volume ? 2 : kind == RDNA_VIEW_2D_ARRAY ? 5 : 1,
        .format = format,
        .subresourceRange = { aspect, 0, levels, 0, layers },
    };
    VkMemoryRequirements req = { 0 };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    };
    uint32_t i;

    if (!swizzle) {
        swizzle = identity;
    }
    if (image_is(image, w, h, levels, format, usage, swizzle, kind, slices,
                 samples)) {
        return true;
    }
    pvk_image_put(image);
    for (i = 0; i < ARRAY_SIZE(g_idle.e); i++) {
        PvkIdle *e = &g_idle.e[i];

        if (idle_usable(e) && image_is(&e->image, w, h, levels, format, usage,
                                       swizzle, kind, slices, samples)) {
            *image = e->image;
            idle_take(e);
            return true;
        }
    }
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
        !allocate_device(&ai, usage & 0x30u /* attachment */ ? 1.0f : 0.2f,
                         &image->mem) ||
        !(image->bytes = req.size) ||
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
    image->kind = kind;
    image->slices = slices;
    image->samples = samples;
    image->format = format;
    image->usage = usage;
    memcpy(image->swizzle, swizzle, 4);
    image->undefined = true;
    return true;
}

bool pvk_image_create(PvkImage *image, uint32_t w, uint32_t h, uint32_t levels,
                      int format, uint32_t usage, uint32_t aspect,
                      const uint8_t swizzle[4])
{
    return image_create_view(image, w, h, levels, format, usage, aspect,
                             swizzle, RDNA_VIEW_2D, 1, 1);
}

bool pvk_image_create_ms(PvkImage *image, uint32_t w, uint32_t h,
                         uint32_t samples, int format, uint32_t usage,
                         uint32_t aspect)
{
    return image_create_view(image, w, h, 1, format, usage, aspect, NULL,
                             RDNA_VIEW_2D, 1, samples);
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
        .subresourceRange = { aspect, 0, image->levels, 0,
            image->kind == RDNA_VIEW_2D_ARRAY ? image->slices : 1u },
    };

    if (!image->undefined) {
        return;
    }
    pvk_batch_end_pass();
    g_pvk.cmd_barrier(cmd, 0x1u /* TOP */, 0x10000u /* ALL_COMMANDS */, 0,
                      0, NULL, 0, NULL, 1, &b);
    image->undefined = false;
}

void pvk_barrier(VkCommandBuffer cmd, uint32_t src_stage, uint32_t dst_stage,
                 uint32_t src_access, uint32_t dst_access)
{
    VkMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
    };

    g_pvk.cmd_barrier(cmd, src_stage, dst_stage, 0, 1, &b, 0, NULL, 0, NULL);
}

void pvk_barrier_transfer_to_gfx(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                PVK_STAGE_VERTEX_INPUT | PVK_STAGE_VERTEX |
                PVK_STAGE_GEOMETRY | PVK_STAGE_FRAGMENT |
                PVK_STAGE_EARLY_Z | PVK_STAGE_LATE_Z | PVK_STAGE_COLOR_OUT,
                PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_INDEX_READ | PVK_ACCESS_UNIFORM_READ |
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                PVK_ACCESS_COLOR_READ | PVK_ACCESS_COLOR_WRITE |
                PVK_ACCESS_DEPTH_READ | PVK_ACCESS_DEPTH_WRITE);
}

void pvk_barrier_transfer_to_compute(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                PVK_STAGE_DRAW_INDIRECT | PVK_STAGE_COMPUTE,
                PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_INDIRECT_READ | PVK_ACCESS_UNIFORM_READ |
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE);
}

void pvk_barrier_transfer_to_transfer(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_TRANSFER, PVK_STAGE_TRANSFER,
                PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
}

void pvk_barrier_compute_to_compute(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_COMPUTE,
                PVK_STAGE_DRAW_INDIRECT | PVK_STAGE_COMPUTE,
                PVK_ACCESS_SHADER_WRITE,
                PVK_ACCESS_INDIRECT_READ | PVK_ACCESS_UNIFORM_READ |
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE);
}

void pvk_barrier_compute_to_transfer(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_COMPUTE, PVK_STAGE_TRANSFER,
                PVK_ACCESS_SHADER_WRITE,
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
}

void pvk_barrier_att_to_read(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_COLOR_OUT | PVK_STAGE_LATE_Z,
                PVK_STAGE_VERTEX | PVK_STAGE_GEOMETRY | PVK_STAGE_FRAGMENT |
                PVK_STAGE_EARLY_Z | PVK_STAGE_LATE_Z | PVK_STAGE_COLOR_OUT |
                PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                PVK_ACCESS_COLOR_WRITE | PVK_ACCESS_DEPTH_WRITE,
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_COLOR_READ |
                PVK_ACCESS_COLOR_WRITE | PVK_ACCESS_DEPTH_READ |
                PVK_ACCESS_DEPTH_WRITE | PVK_ACCESS_TRANSFER_READ |
                PVK_ACCESS_TRANSFER_WRITE);
}

void pvk_barrier_gpu_only(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_ALL, PVK_STAGE_ALL,
                PVK_ACCESS_MEM_WRITE, PVK_ACCESS_MEM_READ | PVK_ACCESS_MEM_WRITE);
}

void pvk_barrier_host_read(VkCommandBuffer cmd)
{
    pvk_barrier(cmd, PVK_STAGE_ALL, PVK_STAGE_ALL | PVK_STAGE_HOST,
                PVK_ACCESS_MEM_WRITE,
                PVK_ACCESS_MEM_READ | PVK_ACCESS_MEM_WRITE |
                PVK_ACCESS_HOST_READ);
}

void pvk_full_barrier(VkCommandBuffer cmd)
{
    pvk_barrier_host_read(cmd);
}

static bool draw_async_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_DRAW_ASYNC");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void pvk_ds_acquire(void)
{
    uint32_t idx = g_ds_ring.next;
    uint64_t val = g_ds_ring.value[idx];

    if (val > g_ds_ring.done) {
        if (g_pvk.timeline) {
            g_ds_ring.done = pvk_timeline_now();
            if (val > g_ds_ring.done) {
                if (g_batch.open && val >= g_batch.value) {
                    pvk_batch_flush();
                }
                pvk_timeline_wait(val);
                g_ds_ring.done = pvk_timeline_now();
            }
        } else {
            pvk_drain();
            g_ds_ring.done = g_pvk.submit_value;
        }
    }
    g_ds_ring.next = (idx + 1u) % PVK_DS_SLOTS;
    g_ds_ring.value[idx] = g_batch.open ? g_batch.value
                                        : g_pvk.submit_value + 1u;
    memcpy(g_pvk.sets, g_ds_ring.sets[idx], sizeof(g_pvk.sets));
}

static VkCommandBuffer begin_cmd_raw(bool for_batch)
{
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };

    if (!g_side_open) {
        pvk_guest_copy_lbl_flush();
    }
    if (g_ring.n && !g_side_open) {
        PvkSlot *s = &g_ring.slot[g_ring.cur];

        if (s->busy) {
            g_ring.cur = (g_ring.cur + 1u) % g_ring.n;
            s = &g_ring.slot[g_ring.cur];
            if (s->busy) {
                ring_retire_done();
                if (s->busy) {
                    slot_wait(s);
                    slot_retire(s);
                    ring_retire_done();
                }
            }
        }
        g_pvk.cmd = s->cmd;
        g_pvk.fence = s->fence;
        g_pvk.query = s->query;
    }
    g_pvk.serial++;
    if (!g_side_open) {
        /* A side submission runs before the commands being recorded. */
        g_idle.epoch++;
        pvk_ds_acquire();
        if (for_batch) {
            g_batch.open = true;
            g_batch.recording = true;
            g_batch.pass_open = false;
            g_batch.host_writes = false;
            g_batch.has_zpass = false;
            g_batch.used_img_pipe = false;
            g_batch.used_ms = false;
            g_batch.last_was_compute = false;
            g_batch.leaves = false;
            g_batch.ops = 0;
            g_batch.value = g_pvk.submit_value + 1u;
            g_batch.serial = MAX(1u, g_batch.serial + 1u);
            g_batch.zpass_cp = NULL;
            g_batch.zpass_redo = false;
            g_batch.fb = 0;
            g_batch.pass_idx = 0;
            g_batch.bound_gfx_pipe = 0;
            g_batch.has_vp = false;
            g_batch.has_sc = false;
            g_batch.nchecks = 0;
        }
    }
    if (g_pvk.begin_command_buffer(g_pvk.cmd, &bi) != VK_SUCCESS) {
        g_pvk.ready = false;
    }
    if (g_ring.n && !g_side_open) {
        g_pvk.nqueries = 0;
        g_pvk.cmd_reset_query(g_pvk.cmd, g_pvk.query, 0, PVK_BATCH_OPS);
    }
    pvk_barrier_gpu_only(g_pvk.cmd);
    time_begin(g_pvk.cmd);
    return g_pvk.cmd;
}

VkCommandBuffer pvk_begin(void)
{
    if (!g_side_open && g_batch.open) {
        pvk_batch_flush();
    }
    return begin_cmd_raw(false);
}

VkCommandBuffer pvk_batch_begin(void)
{
    if (g_side_open) {
        return begin_cmd_raw(false);
    }
    if (!g_batch.open) {
        return begin_cmd_raw(true);
    }
    g_batch.recording = true;
    pvk_ds_acquire();
    return g_pvk.cmd;
}

bool pvk_batch_is_open(void)
{
    return !g_side_open && g_batch.open;
}

static uint32_t pvk_batch_serial(void)
{
    return g_batch.open ? g_batch.serial : 0;
}

static uint64_t pvk_defer_tag(void)
{
    return g_batch.open ? g_batch.value
                        : g_pvk.submit_value + (g_side_open ? 1u : 0);
}

/* Its samples would count with those of draws that they do not belong to. */
bool pvk_batch_zpass_full(void)
{
    static int many = -1;

    if (many < 0) {
        many = g_strcmp0(getenv("PROSPERO_VK_BATCH_QUERIES"), "0") != 0;
    }
    return !g_side_open && g_batch.open && g_batch.has_zpass &&
           (g_batch.zpass_redo != pvk_redo_count ||
            !many || g_pvk.nqueries >= PVK_BATCH_OPS);
}

bool pvk_batch_pass_open(void)
{
    return !g_side_open && g_batch.open && g_batch.pass_open;
}

bool pvk_batch_pass_matches(VkFramebuffer fb, uint32_t pass_idx)
{
    return g_batch.pass_open && g_batch.fb == fb &&
           g_batch.pass_idx == pass_idx;
}

void pvk_batch_pass_opened(VkFramebuffer fb, uint32_t pass_idx)
{
    if (!g_side_open && g_batch.open) {
        g_batch.pass_open = true;
        g_batch.fb = fb;
        g_batch.pass_idx = pass_idx;
    }
}

void pvk_batch_end_pass(void)
{
    if (!g_side_open && g_batch.open && g_batch.pass_open) {
        g_pvk.cmd_end_pass(g_pvk.cmd);
        g_batch.pass_open = false;
        g_batch.fb = 0;
        g_batch.bound_gfx_pipe = 0;
        g_batch.has_vp = false;
        g_batch.has_sc = false;
        pvk_barrier_att_to_read(g_pvk.cmd);
    }
}

void pvk_batch_bind_gfx_state(VkCommandBuffer cmd, VkPipeline pipe,
                              const VkViewport *vp, const VkRect2D *sc)
{
    if (g_side_open || !g_batch.open) {
        g_pvk.cmd_bind_pipeline(cmd, 0 /* GRAPHICS */, pipe);
        g_pvk.cmd_set_viewport(cmd, 0, 1, vp);
        g_pvk.cmd_set_scissor(cmd, 0, 1, sc);
        return;
    }
    if (g_batch.bound_gfx_pipe != pipe) {
        g_pvk.cmd_bind_pipeline(cmd, 0 /* GRAPHICS */, pipe);
        g_batch.bound_gfx_pipe = pipe;
    }
    if (!g_batch.has_vp || memcmp(&g_batch.vp, vp, sizeof(*vp)) != 0) {
        g_pvk.cmd_set_viewport(cmd, 0, 1, vp);
        g_batch.vp = *vp;
        g_batch.has_vp = true;
    }
    if (!g_batch.has_sc || memcmp(&g_batch.sc, sc, sizeof(*sc)) != 0) {
        g_pvk.cmd_set_scissor(cmd, 0, 1, sc);
        g_batch.sc = *sc;
        g_batch.has_sc = true;
    }
}

void pvk_batch_mark_host_writes(void)
{
    if (!g_side_open && g_batch.open) {
        g_batch.host_writes = true;
    }
}

uint64_t pvk_batch_value(void)
{
    return !g_side_open && g_batch.open ? g_batch.value : g_pvk.submit_value;
}

bool pvk_batch_consume_compute(void)
{
    if (!g_side_open && g_batch.open && g_batch.last_was_compute) {
        g_batch.last_was_compute = false;
        return true;
    }
    return false;
}

void pvk_batch_need_ms(void)
{
    if (!g_side_open && g_batch.open) {
        if (g_batch.used_ms) {
            pvk_batch_flush();
        }
    }
    if (!g_side_open && g_batch.open) {
        g_batch.used_ms = true;
    }
}

static void cs_bump_batch_value(uint64_t old_val, uint64_t new_val);

static void batch_bump_value(uint64_t old_val, uint64_t new_val)
{
    uint32_t i;

    g_batch.value = new_val;
    for (i = 0; i < PVK_DS_SLOTS; i++) {
        if (g_ds_ring.value[i] == old_val) {
            g_ds_ring.value[i] = new_val;
        }
    }
    defer_bump_batch_value(old_val, new_val);
    pvk_ms_bump_batch_value(old_val, new_val);
    cs_bump_batch_value(old_val, new_val);
}

static bool submit(bool wait, bool host_read)
{
    uint64_t value;
    bool ok;

    pvk_guest_copy_lbl_flush();
    value = g_pvk.submit_value + 1u;

    if (host_read) {
        pvk_barrier_host_read(g_pvk.cmd);
    } else {
        pvk_barrier_gpu_only(g_pvk.cmd);
    }
    time_end(g_pvk.cmd, value);
    GPU_FRAME_OWNED(submit_span, "submit", gpu_frame_owner(), value);
    ok = g_pvk.end_command_buffer(g_pvk.cmd) == VK_SUCCESS &&
         g_pvk.reset_fences(g_pvk.dev, 1, &g_pvk.fence) == VK_SUCCESS &&
         send_later(g_pvk.cmd, g_pvk.fence, value);
    gpu_frame_end(&submit_span);
    if (ok) {
        if (g_side_open && g_batch.open && value >= g_batch.value) {
            batch_bump_value(g_batch.value, value + 1u);
        }
        g_pvk.submit_value = value;
        if (!g_side_open) {
            pvk_mirror_submitted();
            if (pvk_guest_submitted(value)) {
                cs_unwaited(value);
            }
        }
    }
    if (!ok || (wait && frame_fence_wait(g_pvk.fence, value) != VK_SUCCESS)) {
        pvk_lost("submission failed");
        return false;
    }
    if (wait) {
        time_report(time_index());
    }
    return true;
}

static uint64_t submit_beside(VkCommandBuffer cmd, bool copy)
{
    uint64_t value;

    if (!g_side_open && g_batch.open && !g_batch.recording &&
        !pvk_batch_flush()) {
        return 0;
    }
    pvk_guest_copy_lbl_flush();
    value = g_pvk.submit_value + 1u;
    pvk_barrier_host_read(cmd);
    GPU_FRAME_OWNED(submit_span, "submit", gpu_frame_owner(), value);
    if (g_pvk.end_command_buffer(cmd) != VK_SUCCESS ||
        !send_to(cmd, 0, value, copy)) {
        pvk_lost("submission failed");
        return 0;
    }
    if (g_batch.open && value >= g_batch.value) {
        batch_bump_value(g_batch.value, value + 1u);
    }
    g_pvk.submit_value = value;
    return value;
}

uint64_t pvk_submit_beside(VkCommandBuffer cmd)
{
    return submit_beside(cmd, false);
}

uint64_t pvk_submit_copy(VkCommandBuffer cmd)
{
    return submit_beside(cmd, true);
}

bool pvk_can_copy_now(void)
{
    /* The other thread's lock is the one of the queue. */
    return g_pvk.ready && g_pvk.copy_queue && g_send.on;
}

bool pvk_copy_now(VkCommandBuffer cmd, VkFence fence, uint64_t after)
{
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    VkResult result;

    /*
     * Wait here, not in the queue: what `after` itself waits for may have to
     * go through the same queue, and not be in it yet.
     */
    if (after) {
        VkSemaphoreWaitInfo wi;
        VkSemaphore sem[2];
        uint64_t val[2];

        copies_wait_info(after, &wi, sem, val);
        if (!send_wait(after) ||
            g_pvk.wait_semaphores(g_pvk.dev, &wi, 5ULL *
                                  NANOSECONDS_PER_SECOND) != VK_SUCCESS) {
            return false;
        }
    }
    qemu_mutex_lock(&g_send.queue);
    result = g_pvk.queue_submit(g_pvk.copy_queue, 1, &si, fence);
    qemu_mutex_unlock(&g_send.queue);
    return result == VK_SUCCESS &&
           g_pvk.wait_fences(g_pvk.dev, 1, &fence, 1, 5ULL *
                             NANOSECONDS_PER_SECOND) == VK_SUCCESS &&
           g_pvk.reset_fences(g_pvk.dev, 1, &fence) == VK_SUCCESS;
}

static bool submit_slot(ProsperoGpuCp *zpass_cp, bool wait);

bool pvk_submit_wait(void)
{
    bool ok;

    if (!g_side_open && g_batch.open) {
        /* With the samples and the checks of the draws in it. */
        return submit_slot(g_batch.zpass_cp, true);
    }
    ok = submit(true, true);
    if (!g_side_open) {
        ring_retire_all();
    }
    return ok;
}

/* Submit the current slot; retired by a later wait. */
static bool submit_slot(ProsperoGpuCp *zpass_cp, bool wait)
{
    PvkSlot *s = &g_ring.slot[g_ring.cur];
    bool host_read = wait || g_batch.host_writes || !g_batch.open;
    bool redo = g_batch.open ? g_batch.zpass_redo : pvk_redo_count;

    assert(!g_side_open && !s->busy);
    if (g_batch.open) {
        pvk_batch_end_pass();
        if (g_batch.nchecks) {
            memcpy(s->checks, g_batch.checks,
                   g_batch.nchecks * sizeof(s->checks[0]));
            s->nchecks = g_batch.nchecks;
            g_batch.nchecks = 0;
        }
        g_batch.open = false;
        g_batch.recording = false;
        g_batch.ops = 0;
        g_batch.zpass_cp = NULL;
        g_batch.has_zpass = false;
    }
    if (!submit(wait, host_read)) {
        s->nchecks = 0;
        ring_retire_all();
        return false;
    }
    if (g_lap.n) {
        g_lap.item[(g_lap.first + g_lap.n - 1u) % PVK_ARENA_ITEMS].value =
            g_pvk.submit_value;
    }
    s->frame_submit = g_pvk.submit_value;
    s->zpass_cp = zpass_cp;
    s->nqueries = g_pvk.nqueries;
    s->redo = redo;
    s->busy = true;
    g_ring.busy++;
    g_ring.last = g_ring.cur;
    if (wait) {
        ring_retire_all();
    }
    return true;
}

static uint64_t g_op_seq = 1;
static uint32_t g_tex_inval_gen = 1;

void pvk_op_begin(void)
{
    g_op_seq++;
}

bool pvk_batch_flush(void)
{
    g_op_seq++;
    if (g_side_open || !g_batch.open || g_batch.recording) {
        return true;
    }
    return submit_slot(g_batch.zpass_cp, !draw_async_enabled());
}

bool pvk_batch_op_done(ProsperoGpuCp *zpass_cp, bool force_flush)
{
    if (g_side_open) {
        return submit(true, true);
    }
    g_batch.recording = false;
    if (!g_batch.open) {
        return pvk_submit_defer(zpass_cp);
    }
    if (zpass_cp) {
        g_batch.zpass_cp = zpass_cp;
        g_batch.zpass_redo = pvk_redo_count;
        g_batch.has_zpass = true;
    }
    g_batch.ops++;
    time_op(g_pvk.cmd);
    if (force_flush || !draw_async_enabled() ||
        g_batch.ops >= PVK_BATCH_OPS ||
        g_batch.nchecks >= PVK_BATCH_OPS) {
        return pvk_batch_flush();
    }
    return true;
}

bool pvk_submit_defer(ProsperoGpuCp *zpass_cp)
{
    return submit_slot(zpass_cp, !draw_async_enabled());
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

bool pvk_side_is_open(void)
{
    return g_side_open;
}

bool pvk_side_begin(void)
{
    /* Nesting would swap the wrong state. */
    if (g_side_open) {
        return false;
    }
    if (g_batch.open && !g_batch.recording && !pvk_batch_flush()) {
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
    /* NULL without their extensions. */
    g_pvk.fault_info = (PfnProsperoVkFaultInfo)
        g_pvk.gdpa(g_pvk.dev, "vkGetDeviceFaultInfoEXT");
    g_pvk.set_checkpoint = (PfnProsperoVkSetCheckpoint)
        g_pvk.gdpa(g_pvk.dev, "vkCmdSetCheckpointNV");
    g_pvk.get_checkpoints = (PfnProsperoVkCheckpoints)
        g_pvk.gdpa(g_pvk.dev, "vkGetQueueCheckpointDataNV");
    LOAD(get_queue, "vkGetDeviceQueue");
    LOAD(create_command_pool, "vkCreateCommandPool");
    LOAD(allocate_command_buffers, "vkAllocateCommandBuffers");
    LOAD(begin_command_buffer, "vkBeginCommandBuffer");
    LOAD(end_command_buffer, "vkEndCommandBuffer");
    LOAD(create_fence, "vkCreateFence");
    LOAD(reset_fences, "vkResetFences");
    LOAD(wait_fences, "vkWaitForFences");
    LOAD(queue_submit, "vkQueueSubmit");
    if (g_pvk.has_timeline) {
        LOAD(create_semaphore, "vkCreateSemaphore");
        LOAD(wait_semaphores, "vkWaitSemaphores");
        LOAD(semaphore_value, "vkGetSemaphoreCounterValue");
    }
    LOAD(cmd_bind_pipeline, "vkCmdBindPipeline");
    LOAD(cmd_bind_sets, "vkCmdBindDescriptorSets");
    LOAD(cmd_bind_index, "vkCmdBindIndexBuffer");
    LOAD(cmd_dispatch, "vkCmdDispatch");
    LOAD(cmd_dispatch_indirect, "vkCmdDispatchIndirect");
    LOAD(cmd_update_buffer, "vkCmdUpdateBuffer");
    LOAD(cmd_push_constants, "vkCmdPushConstants");
    LOAD(cmd_begin_pass, "vkCmdBeginRenderPass");
    LOAD(cmd_end_pass, "vkCmdEndRenderPass");
    LOAD(cmd_set_viewport, "vkCmdSetViewport");
    LOAD(cmd_set_scissor, "vkCmdSetScissor");
    LOAD(cmd_draw_indexed, "vkCmdDrawIndexed");
    LOAD(cmd_draw, "vkCmdDraw");
    LOAD(cmd_draw_indirect, "vkCmdDrawIndirect");
    LOAD(cmd_draw_indexed_indirect, "vkCmdDrawIndexedIndirect");
    if (g_pvk.has_draw_indirect_count) {
        g_pvk.cmd_draw_indirect_count = (PFN_vkCmdDrawIndirectCount)
            g_pvk.gdpa(g_pvk.dev, "vkCmdDrawIndirectCountKHR");
        if (!g_pvk.cmd_draw_indirect_count) {
            g_pvk.cmd_draw_indirect_count = (PFN_vkCmdDrawIndirectCount)
                g_pvk.gdpa(g_pvk.dev, "vkCmdDrawIndirectCount");
        }
        g_pvk.cmd_draw_indexed_indirect_count =
            (PFN_vkCmdDrawIndexedIndirectCount)
            g_pvk.gdpa(g_pvk.dev, "vkCmdDrawIndexedIndirectCountKHR");
        if (!g_pvk.cmd_draw_indexed_indirect_count) {
            g_pvk.cmd_draw_indexed_indirect_count =
                (PFN_vkCmdDrawIndexedIndirectCount)
                g_pvk.gdpa(g_pvk.dev, "vkCmdDrawIndexedIndirectCount");
        }
        if (!g_pvk.cmd_draw_indirect_count ||
            !g_pvk.cmd_draw_indexed_indirect_count) {
            g_pvk.has_draw_indirect_count = false;
        }
    }
    LOAD(cmd_barrier, "vkCmdPipelineBarrier");
    LOAD(cmd_buffer_to_image, "vkCmdCopyBufferToImage");
    LOAD(cmd_image_to_buffer, "vkCmdCopyImageToBuffer");
    LOAD(cmd_blit, "vkCmdBlitImage");
    LOAD(cmd_copy_buffer, "vkCmdCopyBuffer");
    LOAD(cmd_fill_buffer, "vkCmdFillBuffer");
    LOAD(create_query_pool, "vkCreateQueryPool");
    LOAD(cmd_reset_query, "vkCmdResetQueryPool");
    LOAD(cmd_begin_query, "vkCmdBeginQuery");
    LOAD(cmd_end_query, "vkCmdEndQuery");
    LOAD(cmd_timestamp, "vkCmdWriteTimestamp");
    LOAD(get_query_results, "vkGetQueryPoolResults");
    LOAD(create_shader_module, "vkCreateShaderModule");
    LOAD(destroy_shader_module, "vkDestroyShaderModule");
    LOAD(create_pipeline_cache, "vkCreatePipelineCache");
    LOAD(get_pipeline_cache_data, "vkGetPipelineCacheData");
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

static bool device_has(VkPhysicalDevice phys, const char *name)
{
    g_autofree VkExtensionProperties *list = NULL;
    uint32_t n = 0, i;

    if (g_pvk.get_extensions(phys, NULL, &n, NULL) != VK_SUCCESS || !n) {
        return false;
    }
    list = g_new0(VkExtensionProperties, n);
    if (g_pvk.get_extensions(phys, NULL, &n, list) != VK_SUCCESS) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (!strcmp(list[i].extensionName, name)) {
            return true;
        }
    }
    return false;
}

/*
 * Can a compute program have subgroups of exactly 32, all of them full, and
 * ballots in them? PROSPERO_VK_SUBGROUPS=0: they are not used.
 */
static bool device_has_subgroup32(uint32_t api)
{
    ProsperoVkSubgroupSizeFeatures feat = { .sType = 1000225002 };
    ProsperoVkSubgroupSizeProperties size = { .sType = 1000225000 };
    ProsperoVkSubgroupProperties group = { .sType = 1000094000,
                                           .pNext = &size };
    g_autofree ProsperoVkQuery2 *q = g_new0(ProsperoVkQuery2, 1);
    void (*features)(VkPhysicalDevice, ProsperoVkQuery2 *);
    void (*properties)(VkPhysicalDevice, ProsperoVkQuery2 *);

    features = (void *)g_pvk.gipa(g_pvk.instance,
                                  "vkGetPhysicalDeviceFeatures2");
    properties = (void *)g_pvk.gipa(g_pvk.instance,
                                    "vkGetPhysicalDeviceProperties2");
    if (!g_strcmp0(getenv("PROSPERO_VK_SUBGROUPS"), "0") ||
        api < VK_MAKE_API_VERSION(0, 1, 1, 0) || !features || !properties ||
        !device_has(g_pvk.phys, "VK_EXT_subgroup_size_control")) {
        return false;
    }
    q->sType = 1000059000;                      /* FEATURES_2 */
    q->pNext = &feat;
    features(g_pvk.phys, q);
    memset(q, 0, sizeof(*q));
    q->sType = 1000059001;                      /* PROPERTIES_2 */
    q->pNext = &group;
    properties(g_pvk.phys, q);
    return feat.subgroupSizeControl && feat.computeFullSubgroups &&
           size.minSubgroupSize <= 32u && size.maxSubgroupSize >= 32u &&
           size.maxComputeWorkgroupSubgroups >= 2u &&
           (size.requiredSubgroupSizeStages & 0x20u) &&
           (group.supportedStages & 0x20u) &&
           /* basic, ballot, shuffle */
           (group.supportedOperations & 0x19u) == 0x19u;
}

static bool create_device(void)
{
    static const char *const barycentric_name =
        "VK_KHR_fragment_shader_barycentric";
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR barycentric = {
        .sType =
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR,
        .fragmentShaderBarycentric = 1,
    };
    VkPhysicalDeviceMemoryPriorityFeaturesEXT mem_priority = {
        .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT,
        .memoryPriority = 1,
    };
    VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable = {
        .sType =
VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT,
        .pageableDeviceLocalMemory = 1,
    };
    ProsperoVkSubgroupSizeFeatures subgroup = {
        .sType = 1000225002 /* SUBGROUP_SIZE_CONTROL_FEATURES */,
        .subgroupSizeControl = 1,
        .computeFullSubgroups = 1,
    };
    ProsperoVkFaultFeatures fault = {
        .sType = 1000341000 /* PHYSICAL_DEVICE_FAULT_FEATURES_EXT */,
        .deviceFault = 1,
    };
    ProsperoVkBindingFeatures binding = {
        .sType = 1000354000 /* ADDRESS_BINDING_REPORT_FEATURES_EXT */,
        .reportAddressBinding = 1,
    };
    ProsperoVkDrawParamsFeatures draw_params = {
        .sType = 1000063000 /* SHADER_DRAW_PARAMETERS_FEATURES */,
        .shaderDrawParameters = 1,
    };
    ProsperoVkListRestartFeatures list_restart = {
        .sType = 1000356000 /* PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT */,
        .primitiveTopologyListRestart = 1,
    };
    ProsperoVk8BitStorageFeatures storage8 = {
        .sType = 1000177000 /* 8BIT_STORAGE_FEATURES */,
        .storageBuffer8BitAccess = 1,
    };
    const char *names[16];
    uint32_t nnames = 0;
    VkPhysicalDevice devices[16];
    VkQueueFamilyProperties families[32];
    VkPhysicalDeviceProperties props = { 0 };
    VkBool32 have[PVK_FEAT_COUNT] = { 0 };
    static const int wanted[] = {
        PVK_FEAT_FULL_INDEX, PVK_FEAT_INDEP_BLEND, PVK_FEAT_GEOMETRY,
        PVK_FEAT_MULTI_DRAW_INDIRECT, PVK_FEAT_DRAW_INDIRECT_FIRST_INST,
        PVK_FEAT_DEPTH_CLAMP, PVK_FEAT_BC, PVK_FEAT_PRECISE_QUERY,
        PVK_FEAT_VERTEX_STORES, PVK_FEAT_FRAGMENT_STORES,
        PVK_FEAT_IMAGE_GATHER_EXT, PVK_FEAT_FLOAT64, PVK_FEAT_MIN_LOD,
    };
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qi[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueCount = 1,
            .pQueuePriorities = &priority,
        },
    };
    VkDeviceCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = qi,
    };
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = 1,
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
    g_pvk.family = qi[0].queueFamilyIndex = i;
    qi[1] = qi[0];
    g_pvk.copy_family = i;
    /* PROSPERO_VK_COPY_QUEUE=compute: one that runs shaders beside drawing. */
    g_pvk.copy_compute = !g_strcmp0(getenv("PROSPERO_VK_COPY_QUEUE"),
                                    "compute");
    for (i = 0; i < nf && g_strcmp0(getenv("PROSPERO_VK_COPY_QUEUE"), "0");
         i++) {
        /* Of graphics, compute and transfer only the last (two). */
        if ((families[i].queueFlags & 7u) == (g_pvk.copy_compute ? 6u : 4u)) {
            g_pvk.copy_family = qi[1].queueFamilyIndex = i;
            di.queueCreateInfoCount = 2;
            break;
        }
    }
    g_pvk.copy_compute &= di.queueCreateInfoCount == 2u;

    g_pvk.get_features(g_pvk.phys, have);
    for (i = 0; i < ARRAY_SIZE(wanted); i++) {
        g_pvk.features[wanted[i]] = have[wanted[i]];
    }
    di.pEnabledFeatures = (const void *)g_pvk.features;
    /* Vulkan 1.2 requires the feature; older devices wait per dispatch. */
    g_pvk.get_properties(g_pvk.phys, &props);
    g_pvk.vendor_id = props.vendorID;
    g_pvk.device_id = props.deviceID;
    memcpy(g_pvk.cache_uuid, props.pipelineCacheUUID,
           sizeof(g_pvk.cache_uuid));
    g_pvk.has_timeline = props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0);
    if (g_pvk.has_timeline) {
        di.pNext = &timeline;
    }
    /* A device with the extension has the feature. */
    g_pvk.has_barycentric = device_has(g_pvk.phys, barycentric_name) &&
                            props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0);
    if (g_pvk.has_barycentric) {
        barycentric.pNext = (void *)di.pNext;
        di.pNext = &barycentric;
        names[nnames++] = barycentric_name;
    }
    g_pvk.has_subgroup32 = device_has_subgroup32(props.apiVersion);
    if (g_pvk.has_subgroup32) {
        subgroup.pNext = (void *)di.pNext;
        di.pNext = &subgroup;
        names[nnames++] = "VK_EXT_subgroup_size_control";
    }
    g_pvk.has_priority = false;
    g_pvk.get_memory_budget = NULL;
    if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
        if (device_has(g_pvk.phys, "VK_EXT_memory_priority")) {
            g_pvk.has_priority = true;
            mem_priority.pNext = (void *)di.pNext;
            di.pNext = &mem_priority;
            names[nnames++] = "VK_EXT_memory_priority";
            /* Lets the driver leave the choice of what to move to these. */
            if (device_has(g_pvk.phys,
                           "VK_EXT_pageable_device_local_memory")) {
                pageable.pNext = (void *)di.pNext;
                di.pNext = &pageable;
                names[nnames++] = "VK_EXT_pageable_device_local_memory";
            }
        }
        if (!g_getenv("PROSPERO_VK_VRAM_MB") &&
            device_has(g_pvk.phys, "VK_EXT_memory_budget")) {
            names[nnames++] = "VK_EXT_memory_budget";
            g_pvk.get_memory_budget = (PFN_vkGetPhysicalDeviceMemoryProperties2)
                g_pvk.gipa(g_pvk.instance,
                           "vkGetPhysicalDeviceMemoryProperties2");
        }
    }
    g_pvk.has_host_memory = props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0) &&
                            device_has(g_pvk.phys, "VK_EXT_external_memory_host");
    if (g_pvk.has_host_memory) {
        names[nnames++] = "VK_EXT_external_memory_host";
    }
    if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0) &&
        device_has(g_pvk.phys, "VK_EXT_device_fault")) {
        fault.pNext = (void *)di.pNext;
        di.pNext = &fault;
        names[nnames++] = "VK_EXT_device_fault";
    }
    if (g_pvk.has_messages &&
        device_has(g_pvk.phys, "VK_EXT_device_address_binding_report")) {
        binding.pNext = (void *)di.pNext;
        di.pNext = &binding;
        names[nnames++] = "VK_EXT_device_address_binding_report";
    }
    g_pvk.has_draw_indirect_count = device_has(g_pvk.phys,
                                               "VK_KHR_draw_indirect_count");
    if (g_pvk.has_draw_indirect_count) {
        names[nnames++] = "VK_KHR_draw_indirect_count";
    }
    g_pvk.has_draw_params = false;
    g_pvk.has_list_restart = false;
    g_pvk.has_8bit_storage = false;
    if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
        void (*features2)(VkPhysicalDevice, ProsperoVkQuery2 *) =
            (void *)g_pvk.gipa(g_pvk.instance,
                               "vkGetPhysicalDeviceFeatures2");
        if (features2) {
            g_autofree ProsperoVkQuery2 *q2 = g_new0(ProsperoVkQuery2, 1);
            ProsperoVkDrawParamsFeatures dpq = { .sType = 1000063000 };

            q2->sType = 1000059000;
            q2->pNext = &dpq;
            features2(g_pvk.phys, q2);
            if (dpq.shaderDrawParameters) {
                g_pvk.has_draw_params = true;
                draw_params.pNext = (void *)di.pNext;
                di.pNext = &draw_params;
            }
            if (props.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0) ||
                device_has(g_pvk.phys, "VK_KHR_8bit_storage")) {
                ProsperoVk8BitStorageFeatures s8q = { .sType = 1000177000 };

                memset(q2, 0, sizeof(*q2));
                q2->sType = 1000059000;
                q2->pNext = &s8q;
                features2(g_pvk.phys, q2);
                if (s8q.storageBuffer8BitAccess) {
                    g_pvk.has_8bit_storage = true;
                    storage8.pNext = (void *)di.pNext;
                    di.pNext = &storage8;
                    if (props.apiVersion < VK_MAKE_API_VERSION(0, 1, 2, 0)) {
                        names[nnames++] = "VK_KHR_8bit_storage";
                    }
                }
            }
            if (device_has(g_pvk.phys,
                           "VK_EXT_primitive_topology_list_restart")) {
                ProsperoVkListRestartFeatures lrq = { .sType = 1000356000 };

                memset(q2, 0, sizeof(*q2));
                q2->sType = 1000059000;
                q2->pNext = &lrq;
                features2(g_pvk.phys, q2);
                if (lrq.primitiveTopologyListRestart) {
                    g_pvk.has_list_restart = true;
                    list_restart.pNext = (void *)di.pNext;
                    di.pNext = &list_restart;
                    names[nnames++] = "VK_EXT_primitive_topology_list_restart";
                }
            }
        }
    }
    if (device_has(g_pvk.phys, "VK_NV_device_diagnostic_checkpoints")) {
        names[nnames++] = "VK_NV_device_diagnostic_checkpoints";
    }
    assert(nnames <= ARRAY_SIZE(names));
    di.enabledExtensionCount = nnames;
    di.ppEnabledExtensionNames = names;
    return g_pvk.create_device(g_pvk.phys, &di, NULL,
                               &g_pvk.dev) == VK_SUCCESS;
}

/*
 * The driver's pipeline cache is kept in PROSPERO_VK_WARM/host-cache.bin: a
 * header of our own and the driver's data, which names the device and driver
 * it is for. A file that does not check out is ignored and replaced.
 */
#define PVK_CACHE_MAGIC     0x43505650u     /* "PVPC" */
#define PVK_CACHE_VERSION   1u
#define PVK_CACHE_SECONDS   30              /* between two saves */

typedef struct PvkCacheHead {
    uint32_t magic, version, bytes, crc;
} PvkCacheHead;

static struct {
    bool dirty;                 /* a pipeline was added since the save */
    bool saving;                /* atomic: a thread has bytes and crc */
    uint32_t bytes, crc;        /* of the data on disk */
    int64_t saved_at;
} g_cache;

typedef struct PvkCacheSave {
    VkDevice dev;               /* never destroyed, not even when lost */
    VkPipelineCache cache;
} PvkCacheSave;

static char *cache_path(void)
{
    const char *dir = getenv("PROSPERO_VK_WARM");

    return dir && *dir && !getenv("PROSPERO_VK_COLD")
           ? g_build_filename(dir, "host-cache.bin", NULL) : NULL;
}

/* Why the file cannot be used, or NULL. */
static const char *cache_check(const uint8_t *file, size_t len)
{
    const uint8_t *data = file + sizeof(PvkCacheHead);
    PvkCacheHead h;

    if (len < sizeof(h)) {
        return "too short";
    }
    memcpy(&h, file, sizeof(h));
    if (h.magic != PVK_CACHE_MAGIC || h.version != PVK_CACHE_VERSION) {
        return "another format";
    }
    if (h.bytes != len - sizeof(h) || h.crc != crc32(0, data, h.bytes)) {
        return "damaged";
    }
    /* VkPipelineCacheHeaderVersionOne: length, 1, vendor, device, UUID */
    if (h.bytes < 32u || ldl_le_p(data) < 32 || ldl_le_p(data + 4) != 1) {
        return "unknown driver header";
    }
    if ((uint32_t)ldl_le_p(data + 8) != g_pvk.vendor_id ||
        (uint32_t)ldl_le_p(data + 12) != g_pvk.device_id ||
        memcmp(data + 16, g_pvk.cache_uuid, sizeof(g_pvk.cache_uuid))) {
        return "of another device or driver";
    }
    return NULL;
}

static void cache_save(const PvkCacheSave *from, bool behind)
{
    g_autofree char *path = cache_path();
    g_autofree char *dir = path ? g_path_get_dirname(path) : NULL;
    g_autofree uint8_t *file = NULL;
    g_autoptr(GError) err = NULL;
    PvkCacheHead h = { PVK_CACHE_MAGIC, PVK_CACHE_VERSION };
    size_t bytes = 0;

    if (!path || !from->cache ||
        g_pvk.get_pipeline_cache_data(from->dev, from->cache, &bytes,
                                      NULL) != VK_SUCCESS ||
        !bytes || bytes > 512 * MiB) {
        return;
    }
    file = g_try_malloc(sizeof(h) + bytes);
    if (!file ||
        g_pvk.get_pipeline_cache_data(from->dev, from->cache, &bytes,
                                      file + sizeof(h)) != VK_SUCCESS) {
        return;
    }
#ifdef CONFIG_WIN32
    /* Not before here: the driver may hold a lock that a draw waits for. */
    if (behind) {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    }
#endif
    h.bytes = bytes;
    h.crc = crc32(0, file + sizeof(h), bytes);
    if (h.bytes == g_cache.bytes && h.crc == g_cache.crc) {
        return;
    }
    memcpy(file, &h, sizeof(h));
    g_mkdir_with_parents(dir, 0755);
    /* Written aside and renamed: the file is the old one or the new one. */
    if (!g_file_set_contents(path, (const char *)file, sizeof(h) + bytes,
                             &err)) {
        qemu_log("prospero-vk: host pipeline cache not saved: %s\n",
                 err->message);
        return;
    }
    g_cache.bytes = h.bytes;
    g_cache.crc = h.crc;
    qemu_log("prospero-vk: host pipeline cache saved, %zu bytes\n", bytes);
}

static void *cache_save_fn(void *opaque)
{
    g_autofree PvkCacheSave *from = opaque;

    cache_save(from, true);
    qatomic_store_release(&g_cache.saving, false);
    return NULL;
}

static void cache_save_wait(void)
{
    int i;

    for (i = 0; i < 2000 && qatomic_load_acquire(&g_cache.saving); i++) {
        g_usleep(5000);
    }
}

void pvk_cache_dirty(void)
{
    g_cache.dirty = true;
}

/*
 * After a draw or a dispatch, and at a flush: a run is often ended by killing
 * the process, so waiting for the exit would lose the file. A settle that
 * has nothing rendered does not reach the backend, so it is no place for it.
 *
 * A thread does it: with 51 MB on a busy disk a draw waited 3 s here (RE3 run
 * 495), and the guest took its GPU for hung and restarted the shell.
 */
static void cache_save_due(void)
{
    if (g_cache.dirty && g_pvk.ready &&
        !qatomic_load_acquire(&g_cache.saving) &&
        (!g_cache.saved_at || g_get_monotonic_time() - g_cache.saved_at >=
                              PVK_CACHE_SECONDS * G_USEC_PER_SEC)) {
        PvkCacheSave *from = g_new(PvkCacheSave, 1);
        QemuThread th;

        *from = (PvkCacheSave){ g_pvk.dev, g_pvk.pipeline_cache };
        g_cache.dirty = false;
        g_cache.saved_at = g_get_monotonic_time();
        g_cache.saving = true;
        qemu_thread_create(&th, "prospero-cache", cache_save_fn, from,
                           QEMU_THREAD_DETACHED);
    }
}

static void cache_save_at_exit(void)
{
    cache_save_wait();
    if (g_cache.dirty && g_pvk.ready &&
        !qatomic_load_acquire(&g_cache.saving)) {
        PvkCacheSave from = { g_pvk.dev, g_pvk.pipeline_cache };

        g_cache.dirty = false;
        cache_save(&from, false);
    }
}

static void cache_create(void)
{
    static bool hooked;
    VkPipelineCacheCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
    };
    g_autofree char *path = cache_path();
    g_autofree char *file = NULL;
    gsize len = 0;

    cache_save_wait();          /* of a device that was lost */
    memset(&g_cache, 0, sizeof(g_cache));
    if (path && g_file_get_contents(path, &file, &len, NULL)) {
        const char *why = cache_check((const uint8_t *)file, len);

        if (why) {
            qemu_log("prospero-vk: host pipeline cache on disk ignored: %s\n",
                     why);
        } else {
            pci.initialDataSize = len - sizeof(PvkCacheHead);
            pci.pInitialData = file + sizeof(PvkCacheHead);
        }
    }
    if (g_pvk.create_pipeline_cache(g_pvk.dev, &pci, NULL,
                                    &g_pvk.pipeline_cache) != VK_SUCCESS) {
        pci.initialDataSize = 0;
        pci.pInitialData = NULL;
        g_pvk.create_pipeline_cache(g_pvk.dev, &pci, NULL,
                                    &g_pvk.pipeline_cache);
    }
    if (pci.initialDataSize) {
        g_cache.bytes = pci.initialDataSize;
        g_cache.crc = crc32(0, pci.pInitialData, pci.initialDataSize);
        qemu_log("prospero-vk: host pipeline cache: %zu bytes from disk\n",
                 (size_t)pci.initialDataSize);
    }
    if (!hooked) {
        hooked = true;
        atexit(cache_save_at_exit);
    }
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
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * PVK_DS_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          2 * PVK_DS_SLOTS * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          2 * PVK_DS_SLOTS * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2 * PVK_DS_SLOTS,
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
        .queryCount = PVK_BATCH_OPS,
    };
    VkSamplerCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = 2, .addressModeV = 2, .addressModeW = 2,
        .maxLod = 16.0f,
    };
    uint32_t i;

    g_pvk.get_queue(g_pvk.dev, g_pvk.family, 0, &g_pvk.queue);
    g_pvk.copy_queue = 0;
    if (g_pvk.create_command_pool(g_pvk.dev, &cpi, NULL,
                                  &g_pvk.pool) != VK_SUCCESS) {
        return false;
    }
    cbi.commandPool = g_pvk.pool;
    memset(&g_ring, 0, sizeof(g_ring));
    cache_create();
    if (g_pvk.has_timeline) {
        VkSemaphoreTypeCreateInfo type = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        };
        VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &type,
        };

        g_pvk.submit_value = 0;
        if (g_pvk.create_semaphore(g_pvk.dev, &sci, NULL,
                                   &g_pvk.timeline) != VK_SUCCESS) {
            return false;
        }
        if (g_pvk.copy_family != g_pvk.family &&
            g_pvk.create_semaphore(g_pvk.dev, &sci, NULL,
                                   &g_pvk.copied) == VK_SUCCESS) {
            g_pvk.get_queue(g_pvk.dev, g_pvk.copy_family, 0,
                            &g_pvk.copy_queue);
        }
    }
    send_start();
    cs_jobs_init();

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
    memset(&g_ds_ring, 0, sizeof(g_ds_ring));
    memset(&g_batch, 0, sizeof(g_batch));
    for (i = 0; i < PVK_DS_SLOTS; i++) {
        if (g_pvk.allocate_sets(g_pvk.dev, &dsi,
                                g_ds_ring.sets[i]) != VK_SUCCESS) {
            return false;
        }
    }
    for (i = 0; i < PVK_SLOTS; i++) {
        PvkSlot *s = &g_ring.slot[i];

        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           &s->cmd) != VK_SUCCESS ||
            g_pvk.create_fence(g_pvk.dev, &fi, NULL,
                               &s->fence) != VK_SUCCESS ||
            g_pvk.create_query_pool(g_pvk.dev, &qpi, NULL,
                                    &s->query) != VK_SUCCESS) {
            return false;
        }
    }
    qpi.queryType = 2 /* TIMESTAMP */;
    qpi.queryCount = 2u * TIME_PAIRS;
    memset(&g_time, 0, sizeof(g_time));
    if (gpu_frame_tracing() &&
        g_pvk.create_query_pool(g_pvk.dev, &qpi, NULL,
                                &g_time.pool) != VK_SUCCESS) {
        g_time.pool = 0;
    }
    qpi.queryCount = PVK_SLOTS * PVK_BATCH_OPS;
    if (g_time.pool && !g_strcmp0(getenv("PROSPERO_GPU_OP_TIME"), "1") &&
        g_pvk.create_query_pool(g_pvk.dev, &qpi, NULL,
                                &g_time.op_pool) != VK_SUCCESS) {
        g_time.op_pool = 0;
    }
    g_ring.n = PVK_SLOTS;
    if (g_pvk.create_sampler(g_pvk.dev, &si, NULL,
                             &g_pvk.point_sampler) != VK_SUCCESS) {
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(g_pvk.null_texture); i++) {
        if (!image_create_view(&g_pvk.null_texture[i], 1, 1, 1,
                               PVK_FMT_RGBA8_UNORM,
                               PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                               PVK_ASPECT_COLOR, NULL, i, 1, 1)) {
            return false;
        }
    }
    return pvk_arena_reserve(16u * MiB);
}

/* Give the null textures defined (zero) contents. */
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
    for (uint32_t i = 0; i < ARRAY_SIZE(g_pvk.null_texture); i++) {
        PvkImage *null = &g_pvk.null_texture[i];

        pvk_image_prepare(cmd, null, PVK_ASPECT_COLOR);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, null->img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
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
    static const char *const messages[] = { "VK_EXT_debug_utils" };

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
    if (!g_pvk.create_instance) {
        return false;
    }
    if (places_wanted()) {
        ici.enabledExtensionCount = 1;
        ici.ppEnabledExtensionNames = messages;
        g_pvk.has_messages = g_pvk.create_instance(&ici, NULL,
                                                   &g_pvk.instance) ==
                             VK_SUCCESS;
        ici.enabledExtensionCount = 0;
        ici.ppEnabledExtensionNames = NULL;
    }
    if (!g_pvk.has_messages &&
        g_pvk.create_instance(&ici, NULL, &g_pvk.instance) != VK_SUCCESS) {
        return false;
    }
    if (g_pvk.has_messages) {
        PfnProsperoVkMessenger create = (PfnProsperoVkMessenger)
            g_pvk.gipa(g_pvk.instance, "vkCreateDebugUtilsMessengerEXT");
        ProsperoVkMessenger mi = {
            .sType = 1000128004 /* DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT */,
            .severity = 0x1111u,
            .type = 0x8u /* DEVICE_ADDRESS_BINDING */,
            .callback = place_note,
        };
        uint64_t messenger;

        g_pvk.has_messages = create && create(g_pvk.instance, &mi, NULL,
                                              &messenger) == VK_SUCCESS;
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
    LOAD(get_extensions, "vkEnumerateDeviceExtensionProperties");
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
    g_timeline_seen = 0;
    g_timeline_polled_ns = 0;
    g_pvk.ready = true;
    g_pvk.ready = fill_null_texture();
    if (g_pvk.ready) {
        pvk_draw_warm();
    }
    return g_pvk.ready;
}

/* The capabilities come first: ballots are only used with full subgroups. */
static bool spv_full_subgroups(const uint32_t *w, uint32_t n)
{
    uint32_t i;

    for (i = 5; i + 1u < n && w[i] == (2u << 16 | 17u); i += 2) {
        if (w[i + 1u] == 64u /* GroupNonUniformBallot */) {
            return true;
        }
    }
    return false;
}

bool pvk_module_full(VkShaderModule mod)
{
    uint32_t i;

    for (i = 0; i < g_pvk.nmodules; i++) {
        if (g_pvk.modules[i].mod == mod) {
            return g_pvk.modules[i].full_subgroups;
        }
    }
    return false;
}

static PvkModule *module_get(const RdnaSpirvModule *spv, uint64_t *hash)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv->count * 4u,
        .pCode = spv->words,
    };
    uint64_t h = 14695981039346656037ULL;
    VkShaderModule mod = 0;
    g_autofree uint32_t *cold = NULL;
    PvkModule *slot = NULL;
    uint32_t i;

    for (i = 0; i < spv->count; i++) {
        h = (h ^ spv->words[i]) * 1099511628211ULL;
    }
    *hash = h;
    for (i = 0; i < g_pvk.nmodules; i++) {
        if (g_pvk.modules[i].hash == h && g_pvk.modules[i].words == spv->count) {
            g_pvk.modules[i].used = ++g_pvk.module_clock;
            return &g_pvk.modules[i];
        }
    }
    if (g_pvk.nmodules == PVK_MAX_MODULES) {
        /*
         * Finished pipelines no longer need their modules. Background builds
         * do, as does the current draw (VS, PS, GS fetched in that order).
         * Keep the two most recent lookups while fetching the third.
         */
        for (i = 0; i < g_pvk.nmodules; i++) {
            PvkModule *m = &g_pvk.modules[i];

            if ((!slot || m->used < slot->used) &&
                g_pvk.module_clock - m->used >= 2 && !pvk_module_busy(m->mod)) {
                slot = m;
            }
        }
        if (!slot) {
            return NULL;
        }
    }
    if (getenv("PROSPERO_VK_COLD") && spv->count >= 3) {
        /* Miss the driver's cache without changing the translated program's
         * identity when this module is evicted and created again. */
        cold = g_memdup2(spv->words, ci.codeSize);
        cold[2] = (uint32_t)g_get_real_time();
        ci.pCode = cold;
    }
    if (g_pvk.create_shader_module(g_pvk.dev, &ci, NULL, &mod) != VK_SUCCESS) {
        return NULL;
    }
    if (getenv("PROSPERO_VK_DUMP_SPV")) {
        g_autofree char *path = g_strdup_printf(
            "%s/%016" PRIx64 ".spv", getenv("PROSPERO_VK_DUMP_SPV"), h);

        g_file_set_contents(path, (const char *)spv->words,
                            (gssize)ci.codeSize, NULL);
    }
    if (slot) {
        g_pvk.destroy_shader_module(g_pvk.dev, slot->mod, NULL);
    } else {
        slot = &g_pvk.modules[g_pvk.nmodules++];
    }
    *slot = (PvkModule){ .hash = h, .words = spv->count, .mod = mod,
                         .full_subgroups = spv_full_subgroups(spv->words,
                                                              spv->count),
                         .used = ++g_pvk.module_clock };
    return slot;
}

VkShaderModule pvk_module(const RdnaSpirvModule *spv, uint64_t *hash)
{
    PvkModule *m = module_get(spv, hash);

    return m ? m->mod : 0;
}

/* Content-addressed SPIR-V translation cache (avoids re-compiling hot shaders). */
#define PVK_MAX_SPV_CACHE 512u

typedef struct PvkSpvCacheEntry {
    bool valid;
    unsigned borrowers;
    uint64_t key_hash;
    uint64_t opt_hash;
    uint32_t code_words;
    uint32_t *code;
    RdnaSpirvOptions opt;
    RdnaSpirvModule spv;
    /* Why the program cannot be translated: no SPIR-V then. A game may run such
     * a program a dozen times in each frame. */
    char *refused;
    uint64_t spv_hash;
    PvkModule *module;          /* weak reference to a reusable slot */
    VkDevice mod_dev;
    /*
     * perf-max: where it was last fetched from (fast re-validation). The guest
     * keeps copies of one program, such as the particles on the home screen.
     */
    struct {
        bool valid;
        uint8_t vmid;
        uint64_t addr;
        ProsperoMemWatch watch;
        ProsperoWatchFast fast;
    } at[8];
    uint32_t at_next;
} PvkSpvCacheEntry;

static PvkSpvCacheEntry g_spv_cache[PVK_MAX_SPV_CACHE];
static uint32_t g_spv_cache_next;

#define PVK_SPV_HASH 8192u      /* <= 50% load even if all 512*8 slots used */
static uint16_t g_spv_ht[PVK_SPV_HASH];
static bool g_spv_ht_ready;

static uint64_t spv_opt_hash(const RdnaSpirvOptions *o)
{
    uint64_t h = 14695981039346656037ULL;
    const uint64_t *w = (const uint64_t *)o;
    size_t n = sizeof(*o) / sizeof(uint64_t);
    size_t rem = sizeof(*o) % sizeof(uint64_t);

    for (size_t i = 0; i < n; i++) {
        h = (h ^ w[i]) * 0x9e3779b97f4a7c15ULL;
    }
    if (rem) {
        uint64_t tail = 0;

        memcpy(&tail, (const uint8_t *)o + n * sizeof(uint64_t), rem);
        h = (h ^ tail) * 0x9e3779b97f4a7c15ULL;
    }
    return h ^ (h >> 33);
}

static inline uint32_t spv_loc_hash(uint8_t vmid, uint64_t addr,
                                    uint64_t opt_hash)
{
    uint64_t h = (addr >> 4) * 0x9e3779b97f4a7c15ULL ^
                 opt_hash ^
                 (uint64_t)vmid * 0x517cc1b727220a95ULL;
    return (uint32_t)((h ^ (h >> 32)) & (PVK_SPV_HASH - 1u));
}

static void spv_ht_init(void)
{
    if (!g_spv_ht_ready) {
        memset(g_spv_ht, 0xff, sizeof(g_spv_ht));
        g_spv_ht_ready = true;
    }
}

static void spv_ht_insert(uint32_t e_idx, uint32_t a_idx)
{
    const PvkSpvCacheEntry *e = &g_spv_cache[e_idx];
    uint16_t tag = (uint16_t)((e_idx << 3) | a_idx);
    uint32_t pos = spv_loc_hash(e->at[a_idx].vmid, e->at[a_idx].addr,
                                e->opt_hash);

    spv_ht_init();
    while (g_spv_ht[pos] != 0xffffu) {
        pos = (pos + 1u) & (PVK_SPV_HASH - 1u);
    }
    g_spv_ht[pos] = tag;
}

static void spv_ht_remove(uint32_t e_idx, uint32_t a_idx)
{
    const PvkSpvCacheEntry *e = &g_spv_cache[e_idx];
    uint16_t tag = (uint16_t)((e_idx << 3) | a_idx);
    uint32_t mask = PVK_SPV_HASH - 1u;
    uint32_t pos = spv_loc_hash(e->at[a_idx].vmid, e->at[a_idx].addr,
                                e->opt_hash);
    uint32_t hole, cur;

    if (!g_spv_ht_ready) {
        return;
    }
    while (g_spv_ht[pos] != 0xffffu && g_spv_ht[pos] != tag) {
        pos = (pos + 1u) & mask;
    }
    if (g_spv_ht[pos] != tag) {
        return;
    }
    hole = pos;
    for (cur = (hole + 1u) & mask; g_spv_ht[cur] != 0xffffu;
         cur = (cur + 1u) & mask) {
        uint16_t v = g_spv_ht[cur];
        const PvkSpvCacheEntry *ce = &g_spv_cache[v >> 3];
        uint32_t home = spv_loc_hash(ce->at[v & 7u].vmid,
                                     ce->at[v & 7u].addr, ce->opt_hash);

        if (((hole - home) & mask) < ((cur - home) & mask)) {
            g_spv_ht[hole] = v;
            hole = cur;
        }
    }
    g_spv_ht[hole] = 0xffffu;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 1099511628211ULL;
    }
    return h;
}

static void normalize_spirv_opt(RdnaSpirvOptions *dst,
                                const RdnaSpirvOptions *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->stage = src->stage;
    dst->uint_images = src->uint_images;
    dst->wave64_count = src->wave64_count;
    dst->uint_images_hi = src->uint_images_hi;
    dst->host_views = (1u << RDNA_VIEW_3D) | (1u << RDNA_VIEW_2D_ARRAY);
    if (src->stage == PROSPERO_STAGE_PS && g_pvk.has_barycentric) {
        dst->host_views |= RDNA_HOST_BARYCENTRIC;
    }
    if (src->stage == PROSPERO_STAGE_CS && g_pvk.features[PVK_FEAT_FLOAT64]) {
        dst->host_views |= RDNA_HOST_DOUBLES;
    }
    if (src->stage == PROSPERO_STAGE_CS && g_pvk.has_subgroup32) {
        dst->host_views |= RDNA_HOST_SUBGROUP32;
    }
    if (g_pvk.features[PVK_FEAT_IMAGE_GATHER_EXT]) {
        dst->host_views |= RDNA_HOST_GATHER_EXT;
    }
    if (g_pvk.features[PVK_FEAT_MIN_LOD]) {
        dst->host_views |= RDNA_HOST_MIN_LOD;
    }
    if (g_pvk.has_8bit_storage) {
        dst->host_views |= RDNA_HOST_8BIT_STORAGE;
    }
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

static typeof(((PvkSpvCacheEntry *)0)->at[0]) *
spv_cache_at(PvkSpvCacheEntry *e, uint8_t vmid, uint64_t addr)
{
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(e->at); i++) {
        if (e->at[i].valid && e->at[i].addr == addr && e->at[i].vmid == vmid) {
            return &e->at[i];
        }
    }
    return NULL;
}

static void spv_cache_seen(ProsperoGpuCp *cp, PvkSpvCacheEntry *e, uint8_t vmid,
                           uint64_t addr)
{
    uint32_t e_idx = (uint32_t)(e - g_spv_cache);
    typeof(&e->at[0]) loc = spv_cache_at(e, vmid, addr);

    if (!loc) {
        uint32_t i = e->at_next++ % ARRAY_SIZE(e->at);

        loc = &e->at[i];
        if (loc->valid) {
            spv_ht_remove(e_idx, i);
        }
        loc->valid = true;
        loc->addr = addr;
        loc->vmid = vmid;
        spv_ht_insert(e_idx, i);
    }
    if (!prospero_cp_mem_watch(cp, vmid, addr, (uint64_t)e->code_words * 4u,
                               &loc->watch, NULL)) {
        loc->watch.epoch = 0;
        loc->fast.round = 0;
    } else {
        prospero_cp_watch_fast_record(cp, vmid, addr,
                                      (uint64_t)e->code_words * 4u, &loc->fast);
    }
}

static void spv_copy_active(RdnaSpirvModule *dst, const RdnaSpirvModule *src)
{
    uint32_t nn = MIN(src->nnodes, (uint32_t)RDNA_SPIRV_MAX_NODES);
    uint32_t ng = MIN(src->nguards + 1u, (uint32_t)RDNA_SPIRV_MAX_GUARDS);
    uint32_t nb = MIN(src->nbuffers, (uint32_t)RDNA_SPIRV_MAX_BUFFERS);
    uint32_t ni = MIN(src->nimages, (uint32_t)RDNA_SPIRV_MAX_IMAGES);

    dst->words = src->words;
    dst->count = src->count;
    dst->capacity = src->capacity;
    dst->nnodes = src->nnodes;
    if (nn) {
        memcpy(dst->nodes, src->nodes, nn * sizeof(dst->nodes[0]));
    }
    dst->nguards = src->nguards;
    memcpy(dst->guard, src->guard, ng * sizeof(dst->guard[0]));
    dst->nbuffers = src->nbuffers;
    if (nb) {
        memcpy(dst->buffers, src->buffers, nb * sizeof(dst->buffers[0]));
    }
    dst->nimages = src->nimages;
    if (ni) {
        memcpy(dst->images, src->images, ni * sizeof(dst->images[0]));
    }
    memcpy(&dst->mrt_written, &src->mrt_written,
           sizeof(*dst) - offsetof(RdnaSpirvModule, mrt_written));
}

static void spv_cache_take(PvkSpvCacheEntry *e, PvkStage *out)
{
    PvkModule *m = e->module;

    if (g_pvk.ready) {
        if (!m || e->mod_dev != g_pvk.dev || m->hash != e->spv_hash ||
            m->words != e->spv.count) {
            e->module = m = module_get(&e->spv, &e->spv_hash);
            e->mod_dev = g_pvk.dev;
        } else {
            m->used = ++g_pvk.module_clock;
        }
    }
    spv_copy_active(&out->spv, &e->spv);
    out->spv_owner = e;
    e->borrowers++;
    out->spv_hash = e->spv_hash;
    out->spv_mod = g_pvk.ready && m ? m->mod : 0;
}

/* Keep the exact code and normalized options. A precompiled entry has no
 * guest address until a real shader fetch matches both byte for byte. */
static PvkSpvCacheEntry *spv_cache_insert(const uint32_t *code, uint32_t nw,
                                           const RdnaSpirvOptions *o, uint64_t h,
                                           RdnaSpirvModule *tmp)
{
    for (unsigned i = 0; i < PVK_MAX_SPV_CACHE; i++) {
        uint32_t idx = g_spv_cache_next++ % PVK_MAX_SPV_CACHE;
        PvkSpvCacheEntry *e = &g_spv_cache[idx];
        if (e->borrowers) {
            continue;
        }
        if (e->valid) {
            for (uint32_t j = 0; j < ARRAY_SIZE(e->at); j++) {
                if (e->at[j].valid) {
                    spv_ht_remove(idx, j);
                }
            }
            g_free(e->code);
            g_free(e->refused);
            rdna_spirv_free(&e->spv);
        }
        memset(e, 0, sizeof(*e));
        e->valid = true;
        e->key_hash = h;
        e->opt_hash = spv_opt_hash(o);
        e->code_words = nw;
        e->code = g_memdup2(code, (size_t)nw * 4u);
        e->opt = *o;
        e->spv = *tmp;
        return e;
    }
    rdna_spirv_free(tmp);
    return NULL;
}

VkShaderModule pvk_precompile_cs(const char *dir, const char *name,
                                 uint64_t *hash)
{
    const size_t limit = sizeof(RdnaSpirvOptions) + PROSPERO_MAX_SHADER_DWORDS * 4u;
    g_autofree char *path = g_build_filename(dir, name, NULL);
    g_autofree uint8_t *data = g_malloc(limit + 1);
    g_autofree char *expected = NULL;
    RdnaSpirvOptions o, normalized;
    RdnaSpirvModule tmp;
    PvkSpvCacheEntry *e;
    char why[160];
    bool complete = false;
    FILE *f = fopen(path, "rb");
    size_t len;
    uint64_t h, threads = 1;
    uint32_t nw, *code;

    if (!f) {
        return 0;
    }
    len = fread(data, 1, limit + 1, f);
    bool ok = feof(f) && !ferror(f);
    fclose(f);
    if (!ok || len > limit || len <= sizeof(o) || len % 4) {
        return 0;
    }
    h = fnv1a_bytes(14695981039346656037ULL, data, len);
    expected = g_strdup_printf("%016" PRIx64 ".rdna", h);
    if (strcmp(name, expected) || data[offsetof(RdnaSpirvOptions, ngg)]) {
        return 0;
    }
    memcpy(&o, data, sizeof(o));
    if (o.stage != PROSPERO_STAGE_CS || o.set || o.nparams) {
        return 0;
    }
    for (unsigned i = 0; i < 3; i++) {
        if (!o.local[i] || o.local[i] > 1024) {
            return 0;
        }
        threads *= o.local[i];
    }
    normalize_spirv_opt(&normalized, &o);
    /* Captured before the host was asked for these, or on another one. */
    o.host_views ^= (o.host_views ^ normalized.host_views) &
                    (RDNA_HOST_DOUBLES | RDNA_HOST_SUBGROUP32);
    memcpy(data, &o, sizeof(o));
    h = fnv1a_bytes(14695981039346656037ULL, data, len);
    if (threads > 1024 ||
        (o.wave64_count == 1 ? threads > 64
         : o.wave64_count && threads != 64u * o.wave64_count) ||
        memcmp(&normalized, &o, sizeof(o))) {
        return 0;
    }
    code = (uint32_t *)(data + sizeof(o));
    nw = (len - sizeof(o)) / 4;
    if (rdna_program_extent(code, nw, &complete) != nw || !complete ||
        !rdna_spirv_compile(code, nw, &o, &tmp, why, sizeof(why))) {
        return 0;
    }
    e = spv_cache_insert(code, nw, &o, h, &tmp);
    if (!e) {
        return 0;
    }
    e->module = module_get(&e->spv, &e->spv_hash);
    e->mod_dev = g_pvk.dev;
    *hash = e->spv_hash;
    return e->module ? e->module->mod : 0;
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
    PvkSpvCacheEntry *e;
    uint64_t h = 14695981039346656037ULL, oh;
    uint32_t i, pos;
    int nw;

    int64_t prof_t = prospero_gpu_prof_now();

    normalize_spirv_opt(&o, opt);
    out->pgm_addr = addr;
    /*
     * perf-max: the program last fetched from this address is usually still
     * there. Open-addressing hash lookup avoids scanning all 512 entries, and
     * prospero_cp_mem_unchanged_fast() skips full page walks + dirty lock when
     * no VM/dirty round/host write occurred since last validation.
     */
    oh = spv_opt_hash(&o);
    if (g_spv_ht_ready) {
        pos = spv_loc_hash(vmid, addr, oh);
        for (; g_spv_ht[pos] != 0xffffu; pos = (pos + 1u) & (PVK_SPV_HASH - 1u)) {
            uint16_t tag = g_spv_ht[pos];
            typeof(&e->at[0]) loc;
            uint64_t bytes;

            e = &g_spv_cache[tag >> 3];
            loc = &e->at[tag & 7u];
            if (loc->addr != addr || loc->vmid != vmid || e->opt_hash != oh ||
                memcmp(&e->opt, &o, sizeof(o))) {
                continue;
            }
            bytes = (uint64_t)e->code_words * 4u;
            if ((loc->watch.epoch &&
                 prospero_cp_mem_unchanged_fast(cp, vmid, addr, bytes,
                                                &loc->watch, &loc->fast)) ||
                (prospero_cp_mem_equal(cp, vmid, addr, e->code, bytes) &&
                 (prospero_cp_mem_watch(cp, vmid, addr, bytes,
                                        &loc->watch, NULL)
                  ? (prospero_cp_watch_fast_record(cp, vmid, addr, bytes,
                                                   &loc->fast), true)
                  : ((loc->watch.epoch = 0), (loc->fast.round = 0), true)))) {
                if (e->refused) {
                    g_strlcpy(why, e->refused, sizeof(why));
                    return why;
                }
                spv_cache_take(e, out);
                prospero_gpu_prof_add(PROSPERO_PROF_SPV_FAST, prof_t);
                return NULL;
            }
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
        e = &g_spv_cache[i];
        if (e->valid && e->key_hash == h && e->code_words == (uint32_t)nw &&
            !memcmp(&e->opt, &o, sizeof(o)) &&
            !memcmp(e->code, code_scratch, (size_t)nw * 4u)) {
            if (e->refused) {
                spv_cache_seen(cp, e, vmid, addr);
                g_strlcpy(why, e->refused, sizeof(why));
                return why;
            }
            if (!e->at_next) {
                qemu_log("prospero-vk: precompiled CS hit vmid=%u addr=0x%" PRIx64
                         " key=%016" PRIx64 " module=%016" PRIx64 "\n",
                         vmid, addr, h, e->spv_hash);
            }
            spv_cache_seen(cp, e, vmid, addr);
            spv_cache_take(e, out);
            return NULL;
        }
    }

    if (getenv("PROSPERO_VK_DUMP_SPV")) {
        /* Correlate local translation captures with dispatch timing. */
        qemu_log_mask(LOG_UNIMP, "prospero-vk: capture vmid=%u addr=0x%" PRIx64
                      " key=%016" PRIx64 " words=%d\n", vmid, addr, h, nw);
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
                            sizeof(why)) &&
        !rdna_spirv_guarded_ps(code_scratch, (uint32_t)nw, &o, &tmp)) {
        prospero_gpu_prof_add(PROSPERO_PROF_SPV_MISS, prof_t);
        memset(&tmp, 0, sizeof(tmp));
        e = spv_cache_insert(code_scratch, nw, &o, h, &tmp);
        if (e) {
            e->refused = g_strdup(why);
            spv_cache_seen(cp, e, vmid, addr);
        }
        return why;
    }
    prospero_gpu_prof_add(PROSPERO_PROF_SPV_MISS, prof_t);

    /* A PS miss can wrap onto the VS that this draw just borrowed. */
    e = spv_cache_insert(code_scratch, nw, &o, h, &tmp);
    if (!e) {
        return "all shader translations in use";
    }
    spv_cache_seen(cp, e, vmid, addr);
    spv_cache_take(e, out);
    return NULL;
}

/* --------------------------------------------------------------- resources */

void pvk_textures_invalidate(void)
{
    uint32_t i;

    g_tex_inval_gen++;
    g_op_seq++;
    for (i = 0; i < g_pvk.textures_top; i++) {
        if (!g_pvk.ready) {
            g_pvk.textures[i].live = false;
            g_pvk.textures[i].stale = false;
            g_pvk.textures[i].has_hash = false;
        } else if (g_pvk.textures[i].live) {
            g_pvk.textures[i].stale = true;
        }
    }
}

void pvk_textures_invalidate_range(uint8_t vmid, uint64_t base, uint64_t len)
{
    uint32_t i;

    if (!g_pvk.ready) {
        pvk_textures_invalidate();
        return;
    }
    if (!len) {
        return;
    }
    for (i = 0; i < g_pvk.textures_top; i++) {
        PvkTexture *c = &g_pvk.textures[i];

        if (!c->live || c->stale) {
            continue;
        }
        if (c->vmid != vmid && vmid && c->vmid) {
            continue;
        }
        if (!c->has_range ||
            (c->range_len && c->range_base < base + len &&
             base < c->range_base + c->range_len) ||
            (c->meta_len && c->meta_base < base + len &&
             base < c->meta_base + c->meta_len)) {
            c->stale = true;
            g_tex_inval_gen++;
        }
    }
}

/*
 * What each compute program was found to use through pointers and T# of its
 * own making: guest pages, copied again for every dispatch, and textures.
 */
#define PVK_PAGES_MAX   1536u           /* of RDNA_SPIRV_PAGES_SLOTS */

/* Pages that follow each other in memory, and are watched together */
typedef struct PvkPageRun {
    uint32_t first, n;                  /* of PvkPageCopy.order */
    ProsperoMemWatch watch;
} PvkPageRun;

/* What draws load through pointers, kept on the host GPU: pages_keep() */
typedef struct PvkPageCopy {
    PvkBuffer dev;
    uint8_t *host;                      /* what dev has, or is about to */
    uint32_t cap, len;                  /* pages: room for, and known */
    uint32_t order[PVK_PAGES_MAX];      /* their places, by address */
    PvkPageRun run[PVK_PAGES_MAX];
    uint32_t nruns, ndirty;
    bool table_dirty;
    bool dirty[PVK_PAGES_MAX];          /* host is newer than dev */
    bool pinned;                        /* bound by a stage being prepared */
    uint64_t used_stamp;
    uint64_t uploaded_serial;
} PvkPageCopy;

struct PvkLearned {
    uint64_t pgm;
    uint8_t vmid;
    uint32_t used;
    uint32_t good;                      /* runs in a row that had all pages */
    PvkPageCopy *copy;                  /* separately LRU-budgeted in VRAM */
    GArray *page;                       /* uint32_t: address >> 12 */
};

/*
 * A program has slots for 16 textures or so, but RE3 draws a hundred meshes
 * with the same one, each with its own textures. When they shared the slots
 * each forgot those of the others, and every mesh was asked, two or three times
 * over, in every frame: 650 of 917 ms (run 496). So each mesh has its own.
 */
struct PvkPicks {
    uint64_t id;
    uint32_t used;
    uint32_t good;                      /* runs in a row that had them all */
    bool cleared;                       /* by this draw or dispatch */
    uint32_t npicks[RDNA_SPIRV_PICK_POOLS];
    uint32_t pick[RDNA_SPIRV_PICK_POOLS][RDNA_SPIRV_PICK_SLOTS][12];
};

#define PVK_PICKS       1024u           /* of 8 KiB */
#define PVK_CS_PICKS    256u            /* isolated from PS mesh churn */
#define PVK_LEARNED     512u

static struct {
    uint64_t id[PVK_PICKS];             /* as in the entries, 0: free */
    PvkPicks *e[PVK_PICKS];
    uint32_t n, clock;
} g_picks;

static struct {
    uint64_t id[PVK_CS_PICKS];
    PvkPicks *e[PVK_CS_PICKS];
    uint32_t n, clock;
} g_cs_picks;

static PvkLearned g_learned[PVK_LEARNED];
static uint32_t g_learned_clock;
static uint64_t g_page_copy_bytes, g_page_copy_clock;
static uint8_t *g_pages_copy;           /* what pages_fill() left */

/* Nothing of it counts, but the buffer can be used again. */
static void page_copy_forget(PvkPageCopy *c)
{
    if (!c) {
        return;
    }
    c->len = c->nruns = c->ndirty = 0;
    memset(c->dirty, 0, sizeof(c->dirty));
}

static void page_copy_free(PvkLearned *l)
{
    PvkPageCopy *c = l->copy;

    if (!c) {
        return;
    }
    if (c->dev.buf) {
        g_page_copy_bytes -= c->dev.cap;
        pvk_defer_buffer(&c->dev);
    }
    g_free(c->host);
    g_free(c);
    l->copy = NULL;
}

static bool stage_has_picks(const RdnaSpirvModule *spv)
{
    uint32_t i;

    for (i = 0; i < spv->nnodes; i++) {
        if (spv->nodes[i].kind == RDNA_NODE_PICK) {
            return true;
        }
    }
    return false;
}

static PvkLearned *learned_of(uint8_t vmid, uint64_t pgm)
{
    PvkLearned *p, *old = &g_learned[0];

    for (p = g_learned; p < g_learned + ARRAY_SIZE(g_learned); p++) {
        if (p->page && p->pgm == pgm && p->vmid == vmid) {
            p->used = ++g_learned_clock;
            return p;
        }
        if (!p->page || (old->page && p->used < old->used)) {
            old = p;
        }
    }
    if (!old->page) {
        old->page = g_array_new(false, false, sizeof(uint32_t));
    }
    g_array_set_size(old->page, 0);
    page_copy_free(old);
    old->good = 0;
    old->pgm = pgm;
    old->vmid = vmid;
    old->used = ++g_learned_clock;
    return old;
}

static PvkPicks *picks_of(uint8_t vmid, uint64_t pgm, uint64_t key, bool is_cs)
{
    static uint16_t ps_hint[2048], cs_hint[512];
    uint64_t id = ((pgm ^ (uint64_t)vmid << 56) * 0x9e3779b97f4a7c15ULL ^ key) *
                  0xff51afd7ed558ccdULL;
    uint32_t cap = is_cs ? PVK_CS_PICKS : PVK_PICKS;
    uint64_t *ids = is_cs ? g_cs_picks.id : g_picks.id;
    PvkPicks **es = is_cs ? g_cs_picks.e : g_picks.e;
    uint32_t *np = is_cs ? &g_cs_picks.n : &g_picks.n;
    uint32_t *clk = is_cs ? &g_cs_picks.clock : &g_picks.clock;
    uint16_t *hint = is_cs ? &cs_hint[id & 511u] : &ps_hint[id & 2047u];
    uint32_t i, k = 0;
    PvkPicks *p;

    id = (id ^ id >> 32) | 1u;
    if (*hint < *np && ids[*hint] == id) {
        es[*hint]->used = ++(*clk);
        return es[*hint];
    }
    for (i = 0; i < *np; i++) {
        if (ids[i] == id) {
            *hint = (uint16_t)i;
            es[i]->used = ++(*clk);
            return es[i];
        }
    }
    if (*np < cap) {
        k = (*np)++;
        es[k] = g_new(PvkPicks, 1);
    } else {
        for (i = 1; i < *np; i++) {
            k = es[i]->used < es[k]->used ? i : k;
        }
    }
    p = es[k];
    memset(p, 0, sizeof(*p));
    p->id = ids[k] = id;
    p->used = ++(*clk);
    *hint = (uint16_t)k;
    return p;
}

/* Forget the textures, once a dispatch: some may be long gone. */
static bool picks_clear(PvkPicks *p)
{
    if (!p || p->cleared) {
        return false;
    }
    p->cleared = true;
    memset(p->npicks, 0, sizeof(p->npicks));
    return true;
}

/* Does the program get to where it loads a node with this guard? */
static bool guard_holds(const PvkStage *s, uint32_t g)
{
    static int on = -1;

    if (on < 0) {                       /* 0: every load is read */
        on = g_strcmp0(getenv("PROSPERO_VK_GUARDS"), "0") != 0;
    }
    g = on ? g : 0;
    while (g) {
        const RdnaSpirvGuard *guard = &s->spv.guard[g];

        if (!s->values[guard->node] == guard->want) {
            return false;
        }
        g = guard->parent;
    }
    return true;
}

/*
 * Loads through a pointer that made the CPU wait for a dispatch, though only
 * the program itself uses the values: from the next time on it does them.
 * RE3 builds trees over bounds that the host GPU has just computed, and the
 * CPU waited 40 ms a frame for 24 bytes (run 502). PROSPERO_VK_CS_LOADS=0:
 * all are the host's.
 */
static struct {
    uint64_t pgm;
    uint32_t loads;
    uint8_t vmid;
    bool never;                         /* it does not work without them */
} g_cs_loads[256];

static typeof(&g_cs_loads[0]) cs_loads_of(uint8_t vmid, uint64_t pgm, bool add)
{
    typeof(&g_cs_loads[0]) e = &g_cs_loads[((pgm >> 8) ^ vmid) *
                                           0x9e3779b97f4a7c15ULL >> 56];
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_CS_LOADS"), "0") != 0;
    }
    if (!on || e->pgm != pgm || e->vmid != vmid) {
        if (!on || !add) {
            return NULL;
        }
        *e = (typeof(*e)){ .pgm = pgm, .vmid = vmid };
    }
    return e;
}

static bool cs_label_dword(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint32_t *out);

/* A dword that decides what is bound, as the shader will find it. */
static bool resolve_dword(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint32_t *out)
{
    return cs_label_dword(cp, vmid, va, out) ||
           prospero_cp_read_u32(cp, vmid, va, out);
}

/*
 * Fast-path descriptor dword read with a 1-page (4 KiB) local cache inside
 * resolve_nodes(). Consecutive dwords of T#/V#/S# descriptors on the same
 * non-pending page avoid redundant GPUVM TLB lookups and cs_label_dword scans.
 */
static inline bool resolve_dword_pg(ProsperoGpuCp *cp, uint8_t vmid,
                                    uint64_t addr, uint64_t *pg_va,
                                    const uint8_t **pg_host, uint32_t *out)
{
    uint64_t page = addr & ~4095ULL;
    const uint8_t *h = *pg_host;

    if (likely(h && page == *pg_va)) {
        *out = le32_to_cpu(qatomic_read((const uint32_t *)(h + (addr & 4095u))));
        return true;
    }
    h = prospero_cp_page_read_ptr(cp, vmid, page);
    if (likely(h)) {
        *pg_va = page;
        *pg_host = h;
        *out = le32_to_cpu(qatomic_read((const uint32_t *)(h + (addr & 4095u))));
        return true;
    }
    *pg_host = NULL;
    return resolve_dword(cp, vmid, addr, out);
}

static const char *resolve_nodes(ProsperoGpuCp *cp, uint8_t vmid,
                                 PvkStage *s, uint32_t nuser)
{
    uint32_t i, asked;
    uint64_t pg_va = UINT64_MAX;
    const uint8_t *pg_host = NULL;

    s->waited = 0;
    for (i = 0; i < s->spv.nnodes; i++) {
        const RdnaSpirvNode *n = &s->spv.nodes[i];
        uint64_t addr;

        if (n->guard && !guard_holds(s, n->guard)) {
            s->values[i] = 0;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_USER) {
            s->values[i] = n->value < nuser ? s->user[n->value] : 0;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_PICK) {
            uint32_t pool = n->value >> 16, slot = n->value >> 8 & 0xffu;

            s->values[i] = slot < s->picks->npicks[pool]
                           ? s->picks->pick[pool][slot][n->value & 0xffu] : 0;
            s->node_addr[i] = 0;
            continue;
        }
        if (n->kind == RDNA_NODE_PC) {
            s->values[i] = (uint32_t)(s->pgm_addr >> (n->value * 32u));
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
        if (n->kind == RDNA_NODE_BUFLOAD || n->kind == RDNA_NODE_BUFLOADX) {
            const RdnaSpirvBuffer *b = &s->spv.buffers[n->lo];
            ProsperoVkVSharp desc;
            uint32_t v[4], j;
            int64_t off = (int64_t)(int32_t)n->value;

            for (j = 0; j < 4u; j++) {
                v[j] = s->values[b->node[j]];
            }
            if (n->kind == RDNA_NODE_BUFLOADX) {
                off = (n->value + s->values[n->x]) & ~3u;
            }
            prospero_vk_parse_vsharp(v, &desc);
            if (desc.base && off >= 0 && (uint64_t)off + 4u <= desc.byte_size) {
                addr = (desc.base + (uint64_t)off) & ~3ULL;
                if (!resolve_dword_pg(cp, vmid, addr, &pg_va, &pg_host,
                                      &s->values[i])) {
                    /* As LOADX, maybe on a path this draw does not take. */
                    if (n->kind != RDNA_NODE_BUFLOADX) {
                        return "descriptor read fault";
                    }
                    s->values[i] = 0;
                    addr = 0;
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
            if (!resolve_dword_pg(cp, vmid, addr, &pg_va, &pg_host,
                                  &s->values[i])) {
                s->values[i] = 0;
                addr = 0;
            }
            s->node_addr[i] = addr;
            continue;
        }
        addr = (addr + (uint64_t)(int64_t)(int32_t)n->value) & ~3ULL;
        asked = pvk_cs_asked;
        if (!resolve_dword_pg(cp, vmid, addr, &pg_va, &pg_host, &s->values[i])) {
            return "descriptor read fault";
        }
        if (unlikely(asked != pvk_cs_asked) && n->smem) {
            s->waited |= s->spv.data_loads & 1u << (n->smem - 1u);
        }
        s->node_addr[i] = addr;
    }
    return NULL;
}

/* The table and the copies. A page where nothing is reads as 0. */
static const char *pages_table(const GArray *page, uint8_t *map)
{
    g_autofree uint32_t *table = g_malloc(RDNA_SPIRV_PAGES_SLOTS * 8u);
    uint32_t i, k, n;

    memset(table, 0xff, RDNA_SPIRV_PAGES_SLOTS * 8u);
    for (i = 0; i < page->len; i++) {
        uint32_t in[2] = { g_array_index(page, uint32_t, i), i };
        uint32_t at = rdna_spirv_page_hash(in[0], false);

        /* Either place will do: move what is there to its other one. */
        for (n = 0; n < 512u; n++) {
            uint32_t out[2] = { table[at * 2u], table[at * 2u + 1u] };

            table[at * 2u] = in[0];
            table[at * 2u + 1u] = in[1];
            if (out[0] == UINT32_MAX) {
                break;
            }
            memcpy(in, out, sizeof(in));
            k = rdna_spirv_page_hash(in[0], false);
            at = at == k ? rdna_spirv_page_hash(in[0], true) : k;
        }
        if (n == 512u) {
            return "guest page table is full";
        }
    }
    memcpy(map, table, RDNA_SPIRV_PAGES_SLOTS * 8u);
    return NULL;
}

/* The page, or zeros where there is none. */
static void page_read(ProsperoGpuCp *cp, uint8_t vmid, uint32_t page,
                      uint8_t *out)
{
    if (!prospero_cp_mem_rw(cp, vmid, (uint64_t)page << 12, out, 4096u,
                            false)) {
        memset(out, 0, 4096u);
    }
}

static const char *pages_fill(ProsperoGpuCp *cp, uint8_t vmid,
                              const GArray *page, uint8_t *map)
{
    uint32_t i;

    for (i = 0; i < page->len; i++) {
        page_read(cp, vmid, g_array_index(page, uint32_t, i),
                  map + RDNA_SPIRV_PAGES_SLOTS * 8u + i * 4096u);
    }
    return pages_table(page, map);
}

/* Add what a dispatch missed. False: nothing that exists is new. */
static bool learned_add(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s,
                        const uint8_t *status)
{
    PvkLearned *l = s->learned;
    PvkPicks *p = s->picks;
    const uint8_t *log = status + RDNA_SPIRV_PAGES_LOG * 4u;
    uint32_t i, k, probe, len = l->page->len;
    bool more = false, lost = false;

again:
    for (i = 0; i < RDNA_SPIRV_PAGES_LOGGED; i++) {
        uint32_t want = ldl_le_p(log + i * 4u) - 1u;

        if (want == UINT32_MAX || l->page->len >= PVK_PAGES_MAX) {
            continue;
        }
        for (k = 0; k < l->page->len &&
                    g_array_index(l->page, uint32_t, k) != want; k++) {
        }
        if (k == l->page->len &&
            (lost ||
             prospero_cp_read_u32(cp, vmid, (uint64_t)want << 12, &probe))) {
            g_array_append_val(l->page, want);
        }
    }
    if (!lost && l->page->len == len && ldl_le_p(status)) {
        /* Nothing is where a lane looks: it finds 0. */
        lost = true;
        goto again;
    }
    log = status + RDNA_SPIRV_PICK_LOG * 4u;
    for (i = 0; p && i < RDNA_SPIRV_PICK_LOGGED; i++) {
        uint32_t w[13], pool, slots;

        memcpy(w, log + i * RDNA_SPIRV_PICK_WORDS * 4u, sizeof(w));
        pool = w[0] & ~RDNA_SPIRV_PICK_SEEN;
        if (!w[0] || pool >= RDNA_SPIRV_PICK_POOLS) {
            continue;
        }
        slots = rdna_spirv_pick_slots(pool);
        for (k = 0; k < p->npicks[pool] &&
                    memcmp(p->pick[pool][k], w + 1, 48); k++) {
        }
        if (k < p->npicks[pool]) {
            continue;
        }
        if (k == slots) {
            if (!picks_clear(p)) {
                return false;           /* more than there are slots */
            }
            k = 0;
        }
        memcpy(p->pick[pool][k], w + 1, 48);
        p->npicks[pool] = k + 1u;
        more = true;
    }
    if (more && p) {
        p->good = 0;
    }
    if (l->page->len > len) {
        l->good = 0;
    }
    if (more || l->page->len > len) {
        gpu_frame_mark("learned", l->pgm, s->pick_key, l->page->len - len,
                       more);
    }
    return more || l->page->len > len;
}

const char pvk_pages_missed[] = "guest pages missed";

const char *pvk_learned_check(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s)
{
    const uint8_t *status = g_pvk.arena.map + s->status_offset;

    if (learned_add(cp, vmid, s, status)) {
        return pvk_pages_missed;
    }
    s->learned->good = ldl_le_p(status) ? 0
                       : MIN(s->learned->good + 1u, INT32_MAX);
    if (s->picks) {
        s->picks->good = ldl_le_p(status) ? 0
                         : MIN(s->picks->good + 1u, INT32_MAX);
    }
    return ldl_le_p(status) ? "pointer to unmapped memory, too many textures "
                              "or loop budget" : NULL;
}

/*
 * PROSPERO_VK_LEARN_TRUST: after how many good runs of the program in a row,
 * 0 for never. The mesh itself needs two of them: it comes once a frame.
 */
bool pvk_learned_trusted(const PvkStage *s)
{
    static int64_t need = -1;

    if (need < 0) {
        const char *e = getenv("PROSPERO_VK_LEARN_TRUST");
        need = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT32_MAX) : 32;
    }
    return need && s->learned && s->learned->good >= need &&
           (!s->picks || s->picks->good >= MIN(need, 2));
}

bool pvk_learned_missed;

/*
 * Until then pvk_draw_sure() waits for the draws of each frame, to repeat them
 * if one did miss something. That holds up everything behind them, and RE3's
 * scene plays for minutes without a miss. A mesh and a program that were right
 * for long are drawn and not waited for: should one miss something after all,
 * those pixels are not drawn in one frame, and it is asked from the next on.
 * PROSPERO_VK_LEARN_SURE: after how many good runs, 0 for never.
 */
bool pvk_learned_sure(const PvkStage *s)
{
    static int64_t need = -1;

    if (need < 0) {
        const char *e = getenv("PROSPERO_VK_LEARN_SURE");
        need = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT32_MAX) : 256;
    }
    return need && pvk_learned_trusted(s) && s->learned->good >= need &&
           (!s->picks || s->picks->good >= MIN(need, 16));
}

/*
 * The status of a trusted draw or dispatch, once the host GPU is done. False:
 * it missed something. The pixels that did left nothing: pvk_draw_sure() draws
 * again, asking first.
 */
static bool learned_late(PvkLearned *l, uint64_t pgm, PvkPicks *picks,
                         uint64_t picks_id, const uint8_t *status)
{
    const uint8_t *log = status + RDNA_SPIRV_PICK_LOG * 4u;
    static uint32_t missed;
    bool texture = false;
    uint32_t i;

    if (l->pgm != pgm) {
        return !ldl_le_p(status);
    }
    if (!ldl_le_p(status)) {
        /* Still zero after a miss: only asking tells that it has them all. */
        l->good += l->good && l->good < INT32_MAX;
        if (picks && picks->id == picks_id) {
            picks->good += picks->good && picks->good < INT32_MAX;
        }
        return true;
    }
    for (i = 0; i < RDNA_SPIRV_PICK_LOGGED; i++) {
        texture |= ldl_le_p(log + i * RDNA_SPIRV_PICK_WORDS * 4u) != 0;
    }
    if (picks && picks->id == picks_id) {
        picks->good = 0;
    }
    if (!texture || !picks ||
        ldl_le_p(status + RDNA_SPIRV_PAGES_LOG * 4u) != 0) {
        l->good = 0;
    }
    if (is_power_of_2(++missed)) {
        qemu_log("prospero-vk: 0x%" PRIx64 " needed new pages or textures "
                 "after many runs without: it is asked again, %u so far\n",
                 pgm, missed);
    }
    return false;
}

void pvk_learned_later(const PvkStage *s)
{
    PvkLearnedCheck c = {
        .learned = s->learned,
        .pgm = s->learned->pgm,
        .picks = s->picks,
        .picks_id = s->picks ? s->picks->id : 0,
        .status = s->status_offset,
    };

    if (!g_side_open && g_batch.open && g_batch.nchecks < PVK_BATCH_OPS) {
        g_batch.checks[g_batch.nchecks++] = c;
        g_batch.host_writes = true;
    } else if (g_ring.busy && g_ring.slot[g_ring.last].busy &&
               g_ring.slot[g_ring.last].nchecks < PVK_BATCH_OPS) {
        PvkSlot *slot = &g_ring.slot[g_ring.last];

        slot->checks[slot->nchecks++] = c;
    } else {
        pvk_learned_missed |= !learned_late(c.learned, c.pgm, c.picks,
                                            c.picks_id,
                                            g_pvk.arena.map + c.status);
    }
}

const char pvk_arena_short[] = "arena smaller than needed";

bool pvk_learned_retry(const PvkStage *s, const char *why)
{
    return why == pvk_arena_short ||
           (why && s->learned &&
            (why == pvk_pages_missed || picks_clear(s->picks)));
}

void pvk_learned_done(const PvkStage *s)
{
    if (s->picks) {
        s->picks->cleared = false;
    }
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
        out->packed = out->direct = false;
        if (!prospero_surf_parse_image(t, &out->img)) {
            return "unsupported format of a stored image";
        }
        if (!out->img.base) {
            return NULL;                /* stores are dropped */
        }
        bool flat = (!b->image_sliced &&
                     prospero_surf_store_level(&out->img)) ||
                    prospero_surf_store_slice(&out->img, b->image_sliced);

        out->layers = flat ? 0 : prospero_surf_store_layers(&out->img,
                                                            b->image_sliced);
        if (out->layers) {
            uint64_t texels = (uint64_t)out->layers *
                MAX(1u, out->img.width >> out->img.base_level) *
                MAX(1u, out->img.height >> out->img.base_level);

            if (texels > PVK_MAX_IMAGE) {
                return "stored image too large";
            }
            prospero_surf_layers_range(&out->img, out->layers, &out->base,
                                       &out->span);
            out->size_word = texels;
            out->bytes = texels * RDNA_SPIRV_STORE_RECORD_DWORDS * 4u;
            goto kind;
        }
        if (!flat) {
            static char kind[128];
            const ProsperoImage *m = &out->img;

            snprintf(kind, sizeof(kind), "kind of stored image (type %u, "
                     "%ux%ux%u, levels %u:%u of %u, slice %u, format %u, "
                     "mode %u%s)", m->type, m->width, m->height, m->depth,
                     m->base_level, m->last_level, m->levels, m->base_array,
                     m->format, m->sw_mode,
                     m->compressed && m->meta ? ", DCC" : "");
            return kind;
        }
        /* R8 with exactly one writer of red needs just the raw component
         * and the dirty marker. Keep the same 128 MiB per-slot limit. */
        bool red = out->img.format == 1u && out->img.dst_sel[0] == 4u &&
                   out->img.dst_sel[1] != 4u && out->img.dst_sel[2] != 4u &&
                   out->img.dst_sel[3] != 4u;
        bool snorm = out->img.format == 57u && (t[3] & 0xfffu) == 0xfacu;
        out->packed = red || snorm ||
                      (out->img.format == 36u && out->img.dst_sel[0] == 4u &&
                       out->img.dst_sel[1] == 5u && out->img.dst_sel[2] == 6u);
        if ((uint64_t)out->img.width * out->img.height >
            (out->packed ? PVK_MAX_PACKED : PVK_MAX_IMAGE)) {
            return "stored image too large";
        }
        prospero_surf_image_range(&out->img, &out->base, &out->span);
        out->size_word = out->img.width * out->img.height;
        out->bytes = (VkDeviceSize)out->size_word * 4u *
                     (out->packed ? RDNA_SPIRV_IMAGE_PACKED_DWORDS
                                  : RDNA_SPIRV_STORE_RECORD_DWORDS);
        if (out->packed) {
            out->size_word |= RDNA_SPIRV_IMAGE_PACKED;
            if (red) {
                out->size_word |= RDNA_SPIRV_IMAGE_RED;
            } else if (snorm) {
                out->size_word |= RDNA_SPIRV_IMAGE_SNORM8;
            }
        }
kind:
        if (out->img.fmt.num == RDNA_NUM_UINT) {
            out->size_word |= RDNA_SPIRV_IMAGE_UINT;
        } else if (out->img.fmt.num == RDNA_NUM_SINT) {
            out->size_word |= RDNA_SPIRV_IMAGE_SINT;
        }
        return NULL;
    }
    if (b->pages) {
        out->pages = s->learned->page;
        out->bytes = RDNA_SPIRV_PAGES_SLOTS * 8u +
                     MAX(1u, out->pages->len) * 4096u;
        return NULL;
    }
    if (b->ptr_bytes) {
        uint64_t at, base = ((uint64_t)s->values[b->node[1]] << 32 |
                             s->values[b->node[0]]) & 0xfffffffffffcULL;

        if (!guard_holds(s, b->ptr_guard)) {    /* the program does not either */
            out->base = out->stride = out->span = out->size_word = 0;
            out->bytes = 16u;
            return NULL;
        }
        for (at = base; at < base + b->ptr_bytes; at = (at | 0xfffu) + 1u) {
            if (!prospero_cp_readable(cp, vmid, at)) {
                return "descriptor read fault";
            }
        }
        out->base = base;
        out->stride = 0;
        out->span = b->ptr_bytes;
        out->size_word = b->ptr_bytes;
        out->bytes = MAX(b->ptr_bytes, 16u);
        return NULL;
    }
    if (b->raw_ptr) {
        uint64_t base = ((uint64_t)s->values[b->node[1]] << 32 |
                         s->values[b->node[0]]) & 0xffffffffffffULL;
        uint64_t limit = 64u * KiB;
        uint64_t span = 0;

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
            /*
             * Not by reading it: the window may reach into what the last
             * dispatch writes (narrow_windows()). RE3's film waited for each
             * of 254 dispatches that way.
             */
            if (!prospero_cp_readable(cp, vmid, base + span)) {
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
        /* One with a format of its own (MTBUF) does not ask the V#. */
        out->dst_sel[i] = b->typed && b->format ? 4u + i
                                                : (v[3] >> (i * 3u)) & 7u;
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

static inline uint32_t sampler_hash(const uint32_t s[4], bool integer)
{
    uint64_t h = ((uint64_t)s[0] | (uint64_t)s[1] << 32) * 0x9e3779b97f4a7c15ULL ^
                 ((uint64_t)s[2] | (uint64_t)s[3] << 32) * 0xc2b2ae3d27d4eb4fULL ^
                 (integer ? 0x517cc1b727220a95ULL : 0ULL);
    return (uint32_t)((h ^ (h >> 32)) & (PVK_SAMPLER_HASH - 1u));
}

static const char *sampler_for(const uint32_t s[4], bool integer,
                               VkSampler *out)
{
    /* CLAMP_*: wrap, mirror, clamp-edge, ..., clamp-border (6) */
    static const int address[8] = { 0, 1, 2, -1, -1, -1, 3, -1 };
    static const int border[3] = { 0, 2, 4 };   /* float variants; +1 = int */
    uint32_t pos;

    if (!g_pvk.sampler_ht_ready) {
        memset(g_pvk.sampler_ht, 0xff, sizeof(g_pvk.sampler_ht));
        g_pvk.sampler_ht_ready = true;
    }
    pos = sampler_hash(s, integer);
    for (; g_pvk.sampler_ht[pos] != 0xffffu;
         pos = (pos + 1u) & (PVK_SAMPLER_HASH - 1u)) {
        uint16_t idx = g_pvk.sampler_ht[pos];

        if (g_pvk.samplers[idx].integer == integer &&
            !memcmp(g_pvk.samplers[idx].s, s, 16)) {
            *out = g_pvk.samplers[idx].sampler;
            return NULL;
        }
    }
    {
        int u = address[s[0] & 7u], v = address[(s[0] >> 3) & 7u];
        int w = address[(s[0] >> 6) & 7u];
        uint32_t mip = (s[2] >> 26) & 3u;
        VkSamplerCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = integer ? 0u : ((s[2] >> 20) & 1u),
            .minFilter = integer ? 0u : ((s[2] >> 22) & 1u),
            .mipmapMode = integer ? 0u : (mip == 2u),
            .minLod = (s[1] & 0xfffu) / 256.0f,
            .maxLod = ((s[1] >> 12) & 0xfffu) / 256.0f,
        };
        int32_t bias = (int32_t)(s[2] << 18) >> 18;     /* LOD_BIAS s6.8 */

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
        ci.borderColor = border[MIN(s[3] >> 30, 2u)] + (integer ? 1 : 0);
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
        g_pvk.samplers[g_pvk.nsamplers].integer = integer;
        g_pvk.samplers[g_pvk.nsamplers].sampler = *out;
        g_pvk.sampler_ht[pos] = (uint16_t)g_pvk.nsamplers;
        g_pvk.nsamplers++;
        return NULL;
    }
}

static int native_texel_format(const ProsperoImage *img);

/* Texels that a program gets as integers, through an unsigned host view */
static bool image_integer(const ProsperoImage *img)
{
    return img->fmt.num == RDNA_NUM_UINT || img->fmt.num == RDNA_NUM_SINT;
}

/* Upload space per texel: RGBA32F stands for what the host cannot sample. */
static uint32_t upload_texel_bytes(const ProsperoImage *img)
{
    return img->fmt.num == RDNA_NUM_UINT || native_texel_format(img)
           ? img->fmt.bytes : 16u;
}

static const char uint_variant[] = "image fetch type changed";

/*
 * The host format with the same unsigned texels, or 0. Integer views keep
 * every bit, including values that would be NaNs in a floating-point view.
 */
static int uint_texel_format(const ProsperoImage *img)
{
    const RdnaFormat *f = &img->fmt;
    int format = 0;
    uint32_t i;

    if (f->num == RDNA_NUM_SINT && !img->bc) {
        /* Uploaded as decoded: 32 bits each, with the sign extended. */
        return pvk_format_has(107, 1u) ? 107 /* R32G32B32A32_UINT */ : 0;
    }
    if (f->num != RDNA_NUM_UINT || img->bc) {
        return 0;
    }
    for (i = 1; i < f->ncomp; i++) {
        if (f->bits[i] != f->bits[0]) {
            return 0;
        }
    }
    if (f->bits[0] == 8u) {
        format = f->ncomp == 1u ? 13 /* R8 */ : f->ncomp == 2u ? 20 /* R8G8 */
               : f->ncomp == 4u ? 41 /* R8G8B8A8 */ : 0;
    } else if (f->bits[0] == 16u) {
        format = f->ncomp == 1u ? 74 : f->ncomp == 2u ? 81
               : f->ncomp == 4u ? 95 : 0;
    } else if (f->bits[0] == 32u) {
        format = f->ncomp == 1u ? 98 : f->ncomp == 2u ? 101
               : f->ncomp == 4u ? 107 : 0;
    }
    if (f->bytes * 8u != f->ncomp * f->bits[0]) {
        return 0;
    }
    /* A channel the format lacks must read 0 (colour) / 1 (alpha). */
    for (i = 0; i < 4u; i++) {
        uint8_t sel = img->dst_sel[i] & 7u;
        if (sel >= 4u && sel - 4u >= f->ncomp && sel != 7u) {
            return 0;
        }
    }
    return format && pvk_format_has(format, 1u) ? format : 0;
}

/* Direct-mapped cache of parsed & validated T# image descriptors. */
#define PVK_IMG_DESC_CACHE 2048u

typedef struct PvkImgDescCache {
    bool valid;
    VkDevice dev;
    uint32_t tsharp[8];
    uint8_t view;
    bool has_sampler;
    bool guard_nonpositive;
    uint32_t slices;
    uint64_t start, span;
    ProsperoImage img;
} PvkImgDescCache;

static PvkImgDescCache g_img_desc_cache[PVK_IMG_DESC_CACHE];

static inline uint32_t img_desc_idx(const uint32_t t[8], uint8_t view,
                                    bool has_sampler, bool guard)
{
    uint64_t h = ((uint64_t)t[0] | (uint64_t)t[1] << 32) * 0x9e3779b97f4a7c15ULL ^
                 ((uint64_t)t[2] | (uint64_t)t[3] << 32) * 0xc2b2ae3d27d4eb4fULL ^
                 ((uint64_t)t[4] | (uint64_t)t[5] << 32) * 0x517cc1b727220a95ULL ^
                 ((uint64_t)t[6] | (uint64_t)t[7] << 32) * 0x94d049bb133111ebULL ^
                 (((uint64_t)view << 2) | ((uint64_t)has_sampler << 1) |
                  (uint64_t)guard);
    return (uint32_t)((h ^ (h >> 32)) & (PVK_IMG_DESC_CACHE - 1u));
}

static const char *resolve_image_sampler(PvkStage *s, const RdnaSpirvImage *ref,
                                         PvkStageImage *out)
{
    uint32_t i, ssharp[4];

    out->sampler = g_pvk.point_sampler;
    if (!ref->has_sampler) {
        return NULL;
    }
    for (i = 0; i < 4u; i++) {
        ssharp[i] = s->values[ref->snode[i]];
    }
    if (out->img.type == 11u) {
        /* Cube faces sampled via 2D_ARRAY clamp U/V to face edges. */
        ssharp[0] = (ssharp[0] & ~0x3fu) | 2u | (2u << 3);
    }
    prospero_surf_sampler_min_lod(&out->img, ssharp);
    return sampler_for(ssharp, image_integer(&out->img), &out->sampler);
}

static const char *resolve_image(PvkStage *s, uint32_t slot)
{
    const RdnaSpirvImage *ref = &s->spv.images[slot];
    PvkStageImage *out = &s->image[slot];
    bool guard = s->spv.guard_nonpositive && slot == 0;
    PvkImgDescCache *ce;
    const char *swhy;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        out->tsharp[i] = s->values[ref->tnode[i]];
    }
    ce = &g_img_desc_cache[img_desc_idx(out->tsharp, ref->view,
                                        ref->has_sampler, guard)];
    if (ce->valid && ce->dev == g_pvk.dev && ce->view == ref->view &&
        ce->has_sampler == ref->has_sampler &&
        ce->guard_nonpositive == guard &&
        !memcmp(ce->tsharp, out->tsharp, sizeof(out->tsharp))) {
        out->img = ce->img;
        out->kind = ref->view;
        out->guard_nonpositive = guard;
        out->slices = ce->slices;
        out->start = ce->start;
        out->span = ce->span;
        return resolve_image_sampler(s, ref, out);
    }
    if (!prospero_surf_parse_image(out->tsharp, &out->img)) {
        return "unsupported texture format";
    }
    swhy = resolve_image_sampler(s, ref, out);
    if (swhy) {
        return swhy;
    }
    out->kind = ref->view;
    out->guard_nonpositive = guard;
    if (out->guard_nonpositive) {
        const ProsperoImage *img = &out->img;

        if (ref->view != RDNA_VIEW_2D || ref->has_sampler ||
            !img->base || img->type != 9 || img->format != 22 ||
            img->dst_sel[0] != 4 || !img->width || !img->height ||
            img->bc || img->compressed || img->base_array ||
            img->depth != 1 || img->levels != 1 || img->base_level ||
            img->last_level) {
            return "PS guard needs a single R32F level";
        }
    }
    out->slices = 1;
    out->start = out->span = 0;
    if (!out->img.base) {
        return ref->view < ARRAY_SIZE(g_pvk.null_texture)
               ? NULL : "null multisampled texture";
    }
    if (ref->view != RDNA_VIEW_2D) {
        const ProsperoImage *img = &out->img;
        bool volume = ref->view == RDNA_VIEW_3D;
        bool singleton = img->type == 9u && img->width == 1u &&
                         img->height == 1u && img->depth == 1u;

        /* Bound uploads to the slice layout implemented by gpu_surface.
         * Never substitute an ordinary 2D view, even for one slice. */
        if (volume ? ((img->type != 10u && !singleton) || img->base_array ||
                      MAX(img->width, img->height) > 256u || img->depth > 256u)
                   : (ref->view != RDNA_VIEW_2D_ARRAY ||
                      (img->type != 13u && img->type != 12u &&
                       img->type != 11u && !singleton))) {
            return "layered texture type or size";
        }
        if (img->base_array >= img->depth ||
            (img->bc && volume && !prospero_surf_image_thick_volume(img)) ||
            (img->compressed && img->meta) ||
            ((img->base_level || img->last_level || img->levels != 1u) &&
             !prospero_surf_array_mips(img)) ||
            (img->type == 12u && img->height != 1u)) {
            static char why[144];
            const uint32_t *t = out->tsharp;

            snprintf(why, sizeof(why), "layered texture layout (%08x %08x %08x "
                     "%08x %08x %08x %08x %08x)", t[0], t[1], t[2], t[3], t[4],
                     t[5], t[6], t[7]);
            return why;
        }
        out->slices = img->depth - img->base_array;
        if (img->type == 11u) {
            out->slices = MAX(6u, out->slices);
        }
        if (out->slices > 256u) {
            return "too many texture slices";
        }
    } else if (out->img.type != 9u && out->img.type != 13u) {
        return "texture type";
    }
    if (image_integer(&out->img) &&
        (!uint_texel_format(&out->img) ||
         !((ref->view == RDNA_VIEW_2D && out->img.type == 9u) ||
           (ref->view == RDNA_VIEW_2D_ARRAY && !ref->has_sampler) ||
           (ref->view == RDNA_VIEW_3D && out->img.type == 10u &&
            out->img.format == 20u && !ref->has_sampler)) ||
         (out->img.compressed && out->img.meta))) {
        static char why[96];

        snprintf(why, sizeof(why), "integer texture (fmt=%u type=%u view=%u "
                 "dcc=%d)", out->img.format, out->img.type, ref->view,
                 out->img.compressed && out->img.meta);
        return why;
    }
    if (out->img.width > PVK_MAX_TEXTURE || out->img.height > PVK_MAX_TEXTURE ||
        (uint64_t)out->img.width * out->img.height * out->slices *
        upload_texel_bytes(&out->img) > 256u * MiB) {
        static char why[96];

        snprintf(why, sizeof(why), "texture too large (%ux%ux%u fmt=%u type=%u "
                 "dcc=%d)", out->img.width, out->img.height, out->slices,
                 out->img.format, out->img.type,
                 out->img.compressed && out->img.meta);
        return why;
    }
    if (out->img.bc && !g_pvk.features[PVK_FEAT_BC]) {
        return "no host BC support";
    }
    prospero_surf_image_range(&out->img, &out->start, &out->span);
    if (prospero_surf_image_thick_volume(&out->img)) {
        /* image_range includes all slabs. Adjacent Z slices share a tile. */
        if (out->start >= (1ULL << 48) || !out->span ||
            out->span > (1ULL << 48) - out->start) {
            return "invalid texture volume range";
        }
    } else if (out->slices > 1u) {
        uint64_t base, size;
        if (!prospero_surf_image_slice_range(&out->img, out->img.base_array,
                                             &base, &size) ||
            base >= (1ULL << 48) || size > ((1ULL << 48) - base) / out->slices) {
            return "invalid texture slice range";
        }
        out->span = base - out->start + size * out->slices;
    }
    ce->valid = true;
    ce->dev = g_pvk.dev;
    memcpy(ce->tsharp, out->tsharp, sizeof(ce->tsharp));
    ce->view = ref->view;
    ce->has_sampler = ref->has_sampler;
    ce->guard_nonpositive = guard;
    ce->slices = out->slices;
    ce->start = out->start;
    ce->span = out->span;
    ce->img = out->img;
    return NULL;
}

/* End the window of a pointer where [base, base + span) starts. */
static void narrow_window(const RdnaSpirvBuffer *b, PvkStageBuffer *w,
                          uint64_t base, uint64_t span)
{
    if (b->raw_ptr && !b->quiet && span && w->base < base &&
        base - w->base < w->span) {
        w->span = (base - w->base) & ~3ULL;
        w->size_word = (uint32_t)w->span;
        w->bytes = MAX(w->span, 16u);
    }
}

/*
 * How much is behind a pointer is not known: its window of 64 KiB may reach
 * into something else that the program uses. RE3's lighting read tables that
 * way right before the image it wrote, and ran in software for that, 4 s at a
 * time. When either is written the window ends at the other. An access that
 * does need more is reported, and the dispatch left to the interpreter.
 */
static void narrow_windows(PvkStage *s)
{
    uint32_t i, k;

    for (i = 0; i < s->spv.nbuffers; i++) {
        const RdnaSpirvBuffer *b = &s->spv.buffers[i];

        for (k = 0; k < s->spv.nbuffers; k++) {
            if (b->written || s->spv.buffers[k].written) {
                narrow_window(b, &s->buf[i], s->buf[k].base, s->buf[k].span);
            }
        }
        for (k = 0; b->written && k < s->spv.nimages; k++) {
            narrow_window(b, &s->buf[i], s->image[k].start, s->image[k].span);
        }
    }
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
    s->learned = s->spv.uses_pages ? learned_of(vmid, s->pgm_addr) : NULL;
    s->picks = s->learned && stage_has_picks(&s->spv)
               ? picks_of(vmid, s->pgm_addr, s->pick_key,
                          s->spv_owner &&
                          s->spv_owner->opt.stage == PROSPERO_STAGE_CS)
               : NULL;
    why = resolve_nodes(cp, vmid, s, nuser);
    for (i = 0; !why && i < s->spv.nbuffers; i++) {
        why = resolve_buffer(cp, vmid, s, i);
    }
    for (i = 0; !why && i < s->spv.nimages; i++) {
        why = resolve_image(s, i);
    }
    /* A T# can change without changing the shader or its address. Resolve
     * every slot before asking the compute path for a typed variant. */
    for (i = 0; !why && i < s->spv.nimages; i++) {
        const ProsperoImage *img = &s->image[i].img;
        bool integer = img->base && image_integer(img);

        if (integer != s->spv.images[i].uint_fetch) {
            return uint_variant;
        }
    }
    if (!why) {
        narrow_windows(s);
    }
    return why;
}

/*
 * After pvk_stage_resolve() returned `why`: whether the stage has to be
 * compiled again, with the integer images it turned out to have in *opt.
 */
bool pvk_stage_uint_variant(const PvkStage *s, const char *why,
                            RdnaSpirvOptions *opt)
{
    uint64_t slots = 0;

    if (why != uint_variant || rdna_spirv_uint_images(opt)) {
        return false;
    }
    for (uint32_t i = 0; i < s->spv.nimages; i++) {
        const ProsperoImage *img = &s->image[i].img;

        if (img->base && image_integer(img)) {
            slots |= 1ull << i;
        }
    }
    rdna_spirv_set_uint_images(opt, slots);
    return slots;
}

/*
 * The levels of a view: the host image starts at *first, but MIN_LOD hides
 * what is below *low.
 */
static uint32_t image_view_levels(const ProsperoImage *img, uint32_t *first,
                                  uint32_t *low)
{
    uint32_t f = MIN(img->base_level, img->levels - 1u);
    uint32_t n = MIN(img->last_level, img->levels - 1u);

    n = n >= f ? n - f + 1u : 1u;
    /* A host image cannot have more levels than its size allows. */
    n = MIN(n, 32u - clz32(MAX(MAX(1u, img->width >> f),
                               MAX(1u, img->height >> f))));
    *first = f;
    *low = MIN(MAX(f, img->min_lod >> 8), f + n - 1u);
    return n;
}

/* One slice of a level as it is uploaded. */
static VkDeviceSize level_upload_bytes(const ProsperoImage *img, uint32_t m)
{
    uint32_t blk = img->bc ? 4u : 1u;

    return (VkDeviceSize)DIV_ROUND_UP(MAX(1u, img->width >> m), blk) *
           DIV_ROUND_UP(MAX(1u, img->height >> m), blk) *
           (img->bc ? img->fmt.bytes : upload_texel_bytes(img));
}

/* What detiling on the GPU takes on top: the tiled bytes and the tables. */
static VkDeviceSize image_detile_bytes(const ProsperoImage *img)
{
    uint32_t tw, th, tb, first, low;
    uint64_t start, size;

    image_view_levels(img, &first, &low);
    if (!img->sw_mode ||
        (!prospero_surf_image_levels_range(img, low,
                                           img->base_array, &start, &size) &&
         !prospero_surf_image_slice_range(img, img->base_array, &start,
                                          &size))) {
        return 0;
    }
    prospero_surf_tile_dims(img->fmt.bytes, img->sw_mode, &tw, &th, &tb);
    /* Small levels stay on the CPU, so few levels need a table. */
    return size + MIN(img->levels, 10u) *
                  ((uint64_t)tw * th * 4u + 3u * PVK_ALIGN);
}

/* Upper bound of the texel data one image needs, all levels. */
/*
 * Textures that the host GPU itself wrote - RE3 has mip chains of its depth
 * and of the picture - come from guest memory without the CPU, which would
 * wait for it and then load what is there again. PROSPERO_VK_TEX_GUEST=0
 * turns it off.
 */
static bool tex_guest_maybe(const ProsperoImage *img)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_TEX_GUEST"), "0") != 0;
    }
    return on && !img->bc && img->sw_mode && !img->samples_log2 &&
           img->fmt.bytes >= 2u;
}

/*
 * Do the DCC keys say that nothing of the image is compressed? RE3 fills them
 * so before a dispatch copies to the image, which stores no keys.
 */
static bool texture_keys_plain(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint64_t len)
{
    static uint8_t plain[256u * KiB];
    uint64_t n = prospero_surf_image_key_bytes(img, len);

    if (!plain[0]) {
        memset(plain, 0xff, sizeof(plain));
    }
    return n && n <= sizeof(plain) &&
           prospero_cp_mem_equal(cp, vmid, img->meta, plain, n);
}

static VkDeviceSize image_upload_bytes(const ProsperoImage *img)
{
    VkDeviceSize linear = 0;
    uint32_t first, low, n;

    if (!img->base) {
        return 0;
    }
    n = image_view_levels(img, &first, &low);
    for (uint32_t m = low; m < first + n; m++) {
        linear += ROUND_UP(level_upload_bytes(img, m), PVK_ALIGN);
    }
    /* A small level comes from guest memory as a whole tile, with a table. */
    if (tex_guest_maybe(img)) {
        linear += (n + first - low) * (128u * KiB + 4u * PVK_ALIGN);
    }
    /* twice: a level that cannot be detiled after all takes the other path */
    return 2u * linear + 4096u + image_detile_bytes(img);
}

/* Layered uploads copy one contiguous region per level. texture_for()
 * decodes them on the CPU, so no tiled GPU input or walk tables are
 * allocated for any Z slice. Bound the exact mip chain even for 1xN. */
static VkDeviceSize layered_upload_bytes(const PvkStageImage *s)
{
    const ProsperoImage *img = &s->img;
    VkDeviceSize bytes = 0;

    for (uint32_t m = 0; m < img->levels; m++) {
        bytes += ROUND_UP(level_upload_bytes(img, m) * s->slices, PVK_ALIGN);
    }
    return bytes;
}

static VkDeviceSize stage_image_bytes(const PvkStageImage *tex)
{
    if (tex->img.base && tex->slices_new) {
        /* One more, as the guest may write until they are read. */
        return image_upload_bytes(&tex->img) *
               (ctpop64(tex->slices_new) + 1u) +
               16u * PVK_ALIGN;
    }
    if (tex->img.base && (tex->kind == RDNA_VIEW_3D ||
                          tex->kind == RDNA_VIEW_2D_ARRAY)) {
        return layered_upload_bytes(tex);
    }
    return image_upload_bytes(&tex->img) * tex->slices + 16u * PVK_ALIGN;
}

static bool store_img_plane(const ProsperoImage *img, ProsperoSurfPlane *p);

static VkDeviceSize vtx_stale_bytes(const PvkVtxCopy *v);

VkDeviceSize pvk_stage_arena_bytes(const PvkStage *s)
{
    VkDeviceSize total = RDNA_SPIRV_UBO_DWORDS * 4u + 4u * PVK_ALIGN;
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].vtx) {
            total += vtx_stale_bytes(s->buf[i].vtx);
            continue;
        }
        if (s->buf[i].res) {
            continue;
        }
        if (s->buf[i].kept) {
            total += RDNA_SPIRV_PAGES_SLOTS * 8u + PVK_ALIGN +
                     s->buf[i].kept->ndirty * 4096u;
            continue;
        }
        total += s->buf[i].bytes + PVK_ALIGN;
        if (s->buf[i].span >= 256u * KiB) {
            total += 128u * KiB;        /* pvk_rt_tiled_to()'s tables */
        }
        if (s->spv.buffers[i].image && s->buf[i].span) {
            ProsperoSurfPlane geo;

            /* Loading a resident image and resolving into it. */
            if (s->buf[i].layers) {
                continue;               /* never resident */
            }
            if (store_img_plane(&s->buf[i].img, &geo)) {
                total += pvk_plane_detile_bytes(&geo);
            }
            total += (VkDeviceSize)s->buf[i].img.width *
                     s->buf[i].img.height * s->buf[i].img.fmt.bytes +
                     3u * PVK_ALIGN;
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        if (!s->image[i].uploaded) {
            total += stage_image_bytes(&s->image[i]);
        }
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
 *  - direct: the host GPU loads and stores it in guest memory by itself, and
 *    the shadow is in VRAM too, as the third part of `dev`.
 * A guest page has no two diverging pending copies (buffer or target) of the
 * same bytes: every load reads guest memory through prospero_cp_*, which
 * stores overlapping pending copies first.
 * PROSPERO_VK_CS_KEEP_BUF=0 disables; PROSPERO_VK_CS_KEEP_MIN: bytes.
 */
#define PVK_RES_BUFS 512u       /* RE3 uses ~260 in a level, 29 in its menus */
#define PVK_RES_RUNS (PROSPERO_PENDING_BUFFERS / PVK_RES_BUFS)
#define PVK_RES_MAX (32u * MiB)
#define PVK_RES_HASH 2048u      /* power of 2, <= 25% load for 512 slots */

struct PvkResBuf {
    uint64_t frame_owner;
    bool valid;
    bool pending;
    bool has_shadow;
    bool direct;
    bool full_written;          /* whole [0, span) overwritten; no old shadow */
    bool lazy;                  /* sampled afterwards: see g_res_tex */
    bool in_ht;
    uint8_t vmid;
    uint32_t storing;           /* queued jobs that put it into memory */
    uint64_t base, span;
    uint64_t contents;          /* a number for what a dispatch left */
    uint64_t target;            /* the serial it copied a target for */
    PvkBuffer dev;              /* and a backup for loop shaders, at `part` */
    VkDeviceSize part;
    uint8_t *shadow;
    size_t shadow_cap;
    ProsperoMemWatch watch;
    ProsperoWatchFast fast;
    uint64_t checked_op;
    int nruns;                  /* guest-physical runs behind the range */
    ProsperoPhysRun run[PVK_RES_RUNS];
    uint64_t new_lo, new_hi;    /* pending: what may be newer than memory */
    int nnew;                   /* and the runs behind that */
    ProsperoPhysRun new_run[PVK_RES_RUNS];
    uint64_t used_by, stamp;
};

static PvkResBuf g_res[PVK_RES_BUFS];
static int16_t g_res_ht[PVK_RES_HASH];
static bool g_res_ht_ready;
static uint64_t g_res_pending_mask[PVK_RES_BUFS / 64u];
static uint64_t g_res_ht_mask[PVK_RES_BUFS / 64u];
static uint64_t g_res_contents_mask[PVK_RES_BUFS / 64u];
#define PVK_RES_BASE_BUCKETS 1024u
static uint16_t g_res_base_cnt[PVK_RES_BASE_BUCKETS];
static uint64_t g_res_stamp, g_res_contents;

static inline uint32_t res_base_bucket(uint64_t base)
{
    return (uint32_t)(((base >> 12) ^ (base >> 22)) &
                      (PVK_RES_BASE_BUCKETS - 1u));
}

static inline void res_set_contents(PvkResBuf *s, uint64_t c)
{
    uint32_t idx = (uint32_t)(s - g_res);
    bool had = s->contents != 0;
    bool has = c != 0;

    if (had != has) {
        uint32_t b = res_base_bucket(s->base);

        if (has) {
            g_res_base_cnt[b]++;
            g_res_contents_mask[idx >> 6] |= 1ULL << (idx & 63u);
        } else {
            if (g_res_base_cnt[b]) {
                g_res_base_cnt[b]--;
            }
            g_res_contents_mask[idx >> 6] &= ~(1ULL << (idx & 63u));
        }
    }
    s->contents = c;
}

static inline void res_set_pending(PvkResBuf *s, bool on)
{
    uint32_t idx = (uint32_t)(s - g_res);

    s->pending = on;
    if (on) {
        s->fast.round = 0;
        s->checked_op = 0;
        g_res_pending_mask[idx >> 6] |= 1ULL << (idx & 63u);
    } else {
        g_res_pending_mask[idx >> 6] &= ~(1ULL << (idx & 63u));
    }
}

static inline uint32_t res_hash(uint8_t vmid, uint64_t base, uint64_t span)
{
    uint64_t h = (base >> 6) * 0x9e3779b97f4a7c15ULL ^
                 span * 0xc2b2ae3d27d4eb4fULL ^
                 (uint64_t)vmid * 0x517cc1b727220a95ULL;
    return (uint32_t)((h ^ (h >> 32)) & (PVK_RES_HASH - 1u));
}

static void res_ht_init(void)
{
    if (!g_res_ht_ready) {
        memset(g_res_ht, -1, sizeof(g_res_ht));
        g_res_ht_ready = true;
    }
}

static void res_ht_clear(void)
{
    memset(g_res_ht, -1, sizeof(g_res_ht));
    memset(g_res_ht_mask, 0, sizeof(g_res_ht_mask));
    memset(g_res_contents_mask, 0, sizeof(g_res_contents_mask));
    memset(g_res_base_cnt, 0, sizeof(g_res_base_cnt));
    g_res_ht_ready = true;
    for (uint32_t i = 0; i < PVK_RES_BUFS; i++) {
        g_res[i].in_ht = false;
        g_res[i].contents = 0;
    }
}

static void res_ht_remove(PvkResBuf *s)
{
    int16_t slot = (int16_t)(s - g_res);
    uint32_t mask = PVK_RES_HASH - 1u;
    uint32_t pos, hole, cur;

    if (!s->in_ht || !g_res_ht_ready) {
        s->in_ht = false;
        return;
    }
    res_set_contents(s, 0);
    g_res_ht_mask[(uint32_t)slot >> 6] &= ~(1ULL << ((uint32_t)slot & 63u));
    pos = res_hash(s->vmid, s->base, s->span);
    while (g_res_ht[pos] >= 0 && g_res_ht[pos] != slot) {
        pos = (pos + 1u) & mask;
    }
    if (g_res_ht[pos] == slot) {
        hole = pos;
        for (cur = (hole + 1u) & mask; g_res_ht[cur] >= 0;
             cur = (cur + 1u) & mask) {
            int16_t idx = g_res_ht[cur];
            uint32_t home = res_hash(g_res[idx].vmid, g_res[idx].base,
                                     g_res[idx].span);

            if (((hole - home) & mask) < ((cur - home) & mask)) {
                g_res_ht[hole] = idx;
                hole = cur;
            }
        }
        g_res_ht[hole] = -1;
    }
    s->in_ht = false;
}

static void res_ht_insert(PvkResBuf *s)
{
    int16_t slot = (int16_t)(s - g_res);
    uint32_t pos;

    res_ht_init();
    if (s->in_ht) {
        res_ht_remove(s);
    }
    pos = res_hash(s->vmid, s->base, s->span);
    while (g_res_ht[pos] >= 0) {
        pos = (pos + 1u) & (PVK_RES_HASH - 1u);
    }
    g_res_ht[pos] = slot;
    s->in_ht = true;
    g_res_ht_mask[(uint32_t)slot >> 6] |= 1ULL << ((uint32_t)slot & 63u);
}

static PvkResBuf *res_ht_find(uint8_t vmid, uint64_t base, uint64_t span,
                              bool allow_serial)
{
    uint32_t pos;

    if (!g_res_ht_ready) {
        return NULL;
    }
    pos = res_hash(vmid, base, span);
    for (; g_res_ht[pos] >= 0; pos = (pos + 1u) & (PVK_RES_HASH - 1u)) {
        PvkResBuf *o = &g_res[g_res_ht[pos]];

        if ((o->valid || o->pending ||
             (allow_serial && o->used_by == g_pvk.serial)) &&
            o->vmid == vmid && o->base == base && o->span == span) {
            return o;
        }
    }
    return NULL;
}

/*
 * Buffers that dispatches fill and later work samples as textures: what a game
 * copies a target to. They are kept as targets are, until something reads the
 * memory, and the texture is made from the copy in VRAM.
 * PROSPERO_VK_TEX_FROM_BUF=0 stores them before every fence.
 */
#define PVK_RES_TEX 32u

static struct {
    uint64_t base, span;
    uint8_t vmid;
} g_res_tex[PVK_RES_TEX];
static uint32_t g_res_tex_next;

static bool res_tex_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_TEX_FROM_BUF"), "0") != 0;
    }
    return on && pvk_lazy_enabled();
}

static bool res_tex_known(const PvkResBuf *s)
{
    uint32_t i;

    for (i = 0; i < PVK_RES_TEX; i++) {
        if (g_res_tex[i].base == s->base && g_res_tex[i].span == s->span &&
            g_res_tex[i].vmid == s->vmid) {
            return true;
        }
    }
    return false;
}

/* Does a texture there need to ask? O(1) bucket filter. */
static bool res_tex_maybe(uint64_t base)
{
    return g_res_base_cnt[res_base_bucket(base)] != 0;
}

/* The buffer that a dispatch filled with [base, base + len), all of a texture,
 * pending or not. */
static PvkResBuf *res_tex_find(uint8_t vmid, uint64_t base, uint64_t len)
{
    uint32_t w;

    if (!res_tex_maybe(base)) {
        return NULL;
    }
    for (w = 0; w < ARRAY_SIZE(g_res_contents_mask); w++) {
        uint64_t m = g_res_contents_mask[w];

        while (m) {
            uint32_t i = (w << 6) + ctz64(m);
            PvkResBuf *s = &g_res[i];

            m &= m - 1u;
            if (s->base == base && s->contents && (s->pending || s->valid) &&
                s->vmid == vmid && s->span >= len &&
                s->span - len < 64u * KiB &&
                s->span >= pvk_lazy_min() * 4u) {
                if (!res_tex_known(s)) {
                    uint32_t n = g_res_tex_next++ % PVK_RES_TEX;

                    g_res_tex[n].base = s->base;
                    g_res_tex[n].span = s->span;
                    g_res_tex[n].vmid = s->vmid;
                }
                return s;
            }
        }
    }
    return NULL;
}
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

/*
 * Dwords that somebody else wrote since the copy was made are newer than what
 * is about to be stored, `map`: make them look like nothing to store.
 */
static void res_buf_keep_writes(ProsperoGpuCp *cp, const PvkResBuf *s,
                                uint8_t *map)
{
    uint64_t skew = s->base & 4095u;
    uint64_t pages = (skew + s->span + 4095u) >> 12, page;
    g_autofree unsigned long *written = bitmap_new(pages);
    uint8_t now[4096];

    if (prospero_cp_mem_written(cp, s->vmid, s->base, s->span, &s->watch,
                                written) <= 0) {
        return;
    }
    for (page = find_first_bit(written, pages); page < pages;
         page = find_next_bit(written, pages, page + 1)) {
        uint64_t at = page ? (page << 12) - skew : 0;
        uint64_t n = MIN(((page + 1) << 12) - skew, s->span) - at, i;

        if (!prospero_cp_mem_rw(cp, s->vmid, s->base + at, now, n, false)) {
            continue;
        }
        for (i = 0; i < n; i += 4u) {
            size_t len = MIN(n - i, 4u);

            if (memcmp(now + i, s->shadow + at + i, len)) {
                memcpy(map + at + i, s->shadow + at + i, len);
            }
        }
    }
}

static bool cs_store_finish(const void *owner, bool newer);

static void res_buf_shadow(PvkResBuf *s, const uint8_t *from)
{
    if (s->shadow_cap < s->span) {
        g_free(s->shadow);
        s->shadow = g_malloc(s->span);
        s->shadow_cap = s->span;
    }
    memcpy(s->shadow, from, s->span);
}

/*
 * `map` is what the host GPU left in the buffer: memory gets what changed.
 * The buffer's own memory must not ask for it again meanwhile.
 */
static bool res_buf_put(ProsperoGpuCp *cp, PvkResBuf *s, uint8_t *map)
{
    ProsperoMemWatch w;

    res_buf_keep_writes(cp, s, map);
    if (!prospero_cp_phys_merge(cp, s->run, s->nruns, map, s->shadow)) {
        s->valid = false;
        return false;
    }
    prospero_cp_copy(s->shadow, map, s->span);
    /*
     * The watch is taken before the comparison, so a write between the two is
     * seen later. A difference means somebody else wrote there meanwhile: the
     * next use loads it again. One that is newer again keeps the old watch,
     * which tells the next store the same.
     */
    if (s->valid &&
        prospero_cp_mem_watch(cp, s->vmid, s->base, s->span, &w, NULL) &&
        w.map == s->watch.map &&
        prospero_cp_mem_equal(cp, s->vmid, s->base, s->shadow, s->span)) {
        s->watch = w;
        s->fast.round = 0;
        s->checked_op = 0;
    } else if (!s->pending) {
        s->valid = false;
        s->fast.round = 0;
        s->checked_op = 0;
    }
    return true;
}

/* A signal comes after it: the store need not have ended. */
static bool g_store_later;

void pvk_res_buf_batch_done(ProsperoGpuCp *cp, PvkResBuf *s, bool ok,
                            uint32_t expected_epoch)
{
    const PvkResBuf *outer = g_buf_checking;
    ProsperoMemWatch w;
    bool guest = false;

    if (!ok || !s->valid) {
        s->valid = false;
        return;
    }
    g_buf_checking = s;
    if (prospero_cp_mem_watch(cp, s->vmid, s->base, s->span, &w, &guest) &&
        !guest && w.map == s->watch.map &&
        (!expected_epoch || w.epoch <= expected_epoch)) {
        s->watch = w;
        s->fast.round = 0;
        s->checked_op = 0;
    } else {
        s->valid = false;
        s->fast.round = 0;
        s->checked_op = 0;
    }
    g_buf_checking = outer;
}

/*
 * Store a direct one. 0: it has to go through the CPU, 1: done, -1: failed.
 * It is not marked pending any more.
 */
static int res_buf_store_direct(ProsperoGpuCp *cp, PvkResBuf *s)
{
    const PvkResBuf *outer = g_buf_checking;
    ProsperoMemWatch w;
    bool guest = false;
    int written;
    uint64_t value;

    /* Fast path for fully-overwritten direct buffers: no old shadow or merge. */
    if (s->full_written && s->new_lo == 0 && s->new_hi == s->span) {
        if (s->dev.cap < s->span) {
            return -1;
        }
        pvk_cs_order_runs(s->new_run, s->nnew);
        g_buf_checking = s;
        written = prospero_cp_phys_written(cp, s->new_run, s->nnew,
                                           s->watch.epoch);
        pvk_guest_buf_written(s->dev.buf);
        value = written < 0 ? 0
                : pvk_guest_buffer_store_raw(s->new_run, s->nnew, s->span,
                                             s->dev.buf, 0);
        if (value) {
            if (!written &&
                prospero_cp_mem_watch(cp, s->vmid, s->base, s->span, &w,
                                      &guest) &&
                !guest && w.map == s->watch.map) {
                s->watch = w;
                s->fast.round = 0;
                s->checked_op = 0;
            } else {
                s->valid = false;
                s->fast.round = 0;
                s->checked_op = 0;
            }
        }
        g_buf_checking = outer;
        return !value ? 0 : pvk_guest_stored(cp, s->vmid, value, s->new_run,
                                             s->nnew, g_store_later) ? 1 : -1;
    }
    if (s->dev.cap < 2u * s->part + s->span) {
        /* Writing past its end costs the host GPU. */
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: buffer 0x%" PRIx64
                      " has %" PRIu64 " bytes of %" PRIu64 "\n", s->base,
                      (uint64_t)s->dev.cap, 2u * (uint64_t)s->part + s->span);
        return -1;
    }
    /* What the CPU still has to write there is older. */
    pvk_cs_order_runs(s->new_run, s->nnew);
    g_buf_checking = s;
    written = prospero_cp_phys_written(cp, s->new_run, s->nnew, s->watch.epoch);
    if (written >= 0 && g_store_later &&
        pvk_guest_batch_add_store(cp, s->vmid, s->new_run, s->nnew,
                                  s->new_hi - s->new_lo, s->dev.buf, s->new_lo,
                                  2u * s->part + s->new_lo, written > 0,
                                  written == 0 ? s : NULL)) {
        if (written > 0) {
            s->valid = false;
        }
        g_buf_checking = outer;
        return 1;
    }
    pvk_guest_buf_written(s->dev.buf);  /* its second half */
    value = written < 0 ? 0
            : pvk_guest_buffer_store(s->new_run, s->nnew,
                                     s->new_hi - s->new_lo, s->dev.buf,
                                     s->new_lo, 2u * s->part + s->new_lo,
                                     written > 0);
    if (value) {
        /* A write by somebody else: the next use loads it again. */
        if (!written &&
            prospero_cp_mem_watch(cp, s->vmid, s->base, s->span, &w, &guest) &&
            !guest && w.map == s->watch.map) {
            s->watch = w;
            s->fast.round = 0;
            s->checked_op = 0;
        } else {
            s->valid = false;
            s->fast.round = 0;
            s->checked_op = 0;
        }
    }
    g_buf_checking = outer;
    return !value ? 0 : pvk_guest_stored(cp, s->vmid, value, s->new_run,
                                         s->nnew, g_store_later) ? 1 : -1;
}

static bool res_buf_store(ProsperoGpuCp *cp, PvkResBuf *s)
{
    int64_t t = prospero_gpu_prof_now();
    bool ok = false;
    VkDeviceSize off, bytes = s->span;
    uint8_t *map;

    if (s->storing && !cs_store_finish(s, s->pending)) {
        return false;
    }
    if (!s->pending) {
        return true;
    }
    GPU_FRAME_OWNED(store_span, "buffer-store", s->frame_owner, s->base);
    pvk_cs_asked += !prospero_gpu_order_only;
    if (!g_pvk.ready) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: pending buffer lost with the "
                      "host device\n");
        res_set_pending(s, false);
        s->valid = false;
        pvk_publish_pending();
        return false;
    }
    if (s->direct) {
        int done;

        res_set_pending(s, false);
        pvk_publish_pending();
        done = res_buf_store_direct(cp, s);
        if (done) {
            s->valid &= done > 0;
            prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
            return done > 0;
        }
        res_set_pending(s, true);
        pvk_publish_pending();
        /* The shadow comes along, behind the contents (unless full_written). */
        bytes = s->full_written ? s->span : 2u * s->part + s->span;
    }
    /* Nothing is lost if this fails: the copy stays pending. */
    if ((s->direct && !pvk_cs_settle_runs(s->run, s->nruns)) ||
        !pvk_side_begin()) {
        return false;
    }
    /* First, so the accesses below do not come back here. */
    res_set_pending(s, false);
    pvk_publish_pending();
    if (!pvk_arena_reserve(bytes + 4096u) ||
        !pvk_arena_alloc(bytes, &off, &map)) {
        res_set_pending(s, true);
        pvk_publish_pending();
        pvk_side_end();
        return false;
    }
    {
        VkCommandBuffer cmd = pvk_begin();
        VkBufferCopy c = { 0, off, bytes };

        g_pvk.cmd_copy_buffer(cmd, s->dev.buf, g_pvk.arena.buf, 1, &c);
    }
    if (pvk_submit_wait()) {
        if (s->full_written) {
            ok = prospero_cp_mem_rw(cp, s->vmid, s->base, map, s->span, true);
            s->valid = false;
        } else {
            if (s->direct) {
                res_buf_shadow(s, map + 2u * s->part);
            }
            ok = res_buf_put(cp, s, map);
            s->valid &= !s->direct;     /* the shadow in VRAM is old now */
        }
    } else {
        s->valid = false;
    }
    pvk_side_end();
    prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
    return ok;
}

static bool pvk_other_pending_hit(const ProsperoWatchFast *f,
                                  const PvkResBuf *skip_buf,
                                  const PvkStoreImage *skip_img);

static bool res_buf_current(ProsperoGpuCp *cp, PvkResBuf *s)
{
    const PvkResBuf *outer;
    bool ok;

    if (s->checked_op == g_op_seq && s->valid) {
        return true;
    }
    if (!s->storing && s->watch.epoch && s->fast.round) {
        if (!s->pending) {
            if (prospero_cp_mem_unchanged_fast(cp, s->vmid, s->base, s->span,
                                               &s->watch, &s->fast)) {
                s->checked_op = g_op_seq;
                return true;
            }
        } else if (prospero_cp_mem_unchanged_fast_only(cp, s->vmid, s->span,
                                                       &s->watch, &s->fast) &&
                   !pvk_other_pending_hit(&s->fast, s, NULL)) {
            s->checked_op = g_op_seq;
            return true;
        }
    }
    outer = g_buf_checking;
    g_buf_checking = s;
    ok = prospero_cp_mem_unchanged(cp, s->vmid, s->base, s->span, &s->watch);
    g_buf_checking = outer;
    if (ok) {
        s->checked_op = g_op_seq;
        if (!s->storing && !s->fast.round) {
            prospero_cp_watch_fast_record(cp, s->vmid, s->base, s->span,
                                          &s->fast);
        }
    } else {
        s->fast.round = 0;
        s->checked_op = 0;
    }
    return ok;
}

/*
 * Small buffers are kept as well where the host GPU gets at guest memory by
 * itself: those a dispatch writes, and those that read what is on its way to
 * memory. Through the CPU either one is a wait for all the work queued so far.
 * PROSPERO_VK_CS_SMALL=0 turns it off.
 */
static bool g_res_no_small;             /* the dispatch is compared, see cs_same */

/* Has the host GPU something newer for this memory, or is it on its way? */
static bool runs_pending(const ProsperoPhysRun *run, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (prospero_gpu_pending_hit(run[i].lo, run[i].hi - run[i].lo)) {
            return true;
        }
    }
    return false;
}

static bool res_small_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_CS_SMALL"), "0") != 0;
    }
    return on;
}

static bool g_vtx_draw;                /* a draw is being prepared */

/*
 * What a draw stores to stays on the host GPU like that of a dispatch. Two of
 * RE3's draws note what is visible in a buffer: the CPU waited for them, and
 * so for everything before. PROSPERO_VK_DRAW_KEEP=0: it does.
 */
static bool draw_keep_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_DRAW_KEEP"), "0") != 0;
    }
    return on;
}

static bool res_buf_small(ProsperoGpuCp *cp, uint8_t vmid,
                          const PvkStageBuffer *buf, bool written)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    int n;

    if (g_res_no_small || !res_small_enabled() || (buf->base & 3u)) {
        return false;
    }
    n = prospero_cp_phys_runs(cp, vmid, buf->base, buf->span, run,
                              PVK_RES_RUNS);
    return n > 0 && (written || runs_pending(run, n)) &&
           pvk_guest_buffer_ok(run, n, buf->span);
}

static bool res_buf_try_patch(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, PvkResBuf *s,
                              const PvkStageBuffer *buf, bool written)
{
    ProsperoMemWatch now;
    uint64_t skew, pages, ndirty, total_patch = 0;
    uint64_t r_at[64], r_len[64];
    VkBufferCopy copies[64];
    VkDeviceSize off;
    uint8_t *map;
    uint32_t nr = 0, i;
    unsigned long p;
    int st;

    if (written || !s->valid || s->pending || s->storing || !s->direct ||
        s->nruns <= 0 || s->span < 65536u || s->used_by == g_pvk.serial ||
        buf->bytes > s->part || runs_pending(s->run, s->nruns)) {
        return false;
    }
    skew = s->base & 4095u;
    pages = (skew + s->span + 4095u) >> 12;
    if (!pages || !prospero_cp_mem_watch(cp, vmid, s->base, s->span, &now,
                                         NULL)) {
        return false;
    }
    {
        g_autofree unsigned long *bm = bitmap_new(pages);

        st = prospero_cp_mem_changed(cp, vmid, s->base, s->span, &s->watch, bm);
        if (st < 0) {
            return false;
        }
        if (st == 0) {
            s->watch = now;
            s->fast.round = 0;
            s->checked_op = g_op_seq;
            s->used_by = g_pvk.serial;
            s->stamp = ++g_res_stamp;
            return true;
        }
        ndirty = bitmap_count_one(bm, pages);
        if (!ndirty || ndirty * 2u >= pages) {
            return false;
        }
        for (p = find_first_bit(bm, pages); p < pages; ) {
            unsigned long end = find_next_zero_bit(bm, pages, p + 1);
            uint64_t at = p ? ((uint64_t)p << 12) - skew : 0;
            uint64_t stop = MIN(((uint64_t)end << 12) - skew, s->span);
            uint64_t len = stop - at;

            if (nr == ARRAY_SIZE(r_at)) {
                return false;
            }
            r_at[nr] = at;
            r_len[nr] = len;
            total_patch += len;
            nr++;
            p = find_next_bit(bm, pages, end + 1);
        }
    }
    if (!total_patch || total_patch > (4u << 20) ||
        g_pvk.arena_used + total_patch + (512u << 10) > arena_limit() ||
        !pvk_arena_alloc(total_patch, &off, &map)) {
        return false;
    }
    {
        uint64_t pos = 0;

        for (i = 0; i < nr; i++) {
            if (!prospero_cp_mem_rw(cp, vmid, s->base + r_at[i], map + pos,
                                    (unsigned)r_len[i], false)) {
                return false;
            }
            copies[i] = (VkBufferCopy){ off + pos, r_at[i], r_len[i] };
            pos += r_len[i];
        }
    }
    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, s->dev.buf, nr, copies);
    pvk_barrier_gpu_only(cmd);
    s->watch = now;
    s->fast.round = 0;
    s->checked_op = g_op_seq;
    s->used_by = g_pvk.serial;
    s->stamp = ++g_res_stamp;
    gpu_frame_mark("buf-patch", s->base, total_patch, s->span, nr);
    return true;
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
    VkDeviceSize need, off;
    ProsperoPhysRun run[PVK_RES_RUNS];
    ProsperoMemWatch watch;
    bool again, direct;
    uint8_t *map;
    uint32_t i;
    int nruns;

    *why = NULL;
    if (!res_buf_enabled() || buf->span > PVK_RES_MAX ||
        (!g_pvk.bind_buf && !(written && g_vtx_draw && draw_keep_enabled())) ||
        (buf->span < res_buf_min() &&
         (buf->bytes > ROUND_UP(buf->span, 256u) ||
          !res_buf_small(cp, vmid, buf, written)))) {
        return NULL;
    }
    found = res_ht_find(vmid, buf->base, buf->span, true);
    s = found;
    if (s && !written && s->target == g_pvk.serial) {
        return s;
    }
    if (s && !written && !s->pending && !s->storing &&
        s->used_by != g_pvk.serial) {
        /*
         * A target there may be newer; asking about the memory stores it. No
         * other buffer for it: most often there is none, and this one's
         * contents count. In place of a larger one it may be larger than
         * buffer_fit() would have it.
         */
        if (buf->bytes <= ROUND_UP(buf->span, 256u) &&
            s->dev.cap >= ROUND_UP(buf->span, 256u) * 2u &&
            pvk_rt_tiled_to(cp, vmid, cmd, buf->base, buf->span, s->dev.buf)) {
            pvk_guest_buf_written(s->dev.buf);
            goto from_target;
        }
    }
    if (s) {
        if (s->valid && res_buf_current(cp, s) &&
            (!written || (s->has_shadow && s->nruns > 0 &&
                          (!s->full_written || s->dev.cap >= 3u * s->part)))) {
            if (written) {
                pvk_guest_buf_written(s->dev.buf);
                if (s->full_written) {
                    VkBufferCopy c = { 0, 2u * s->part, s->span };

                    pvk_batch_end_pass();
                    pvk_barrier_gpu_only(cmd);
                    g_pvk.cmd_copy_buffer(cmd, s->dev.buf, s->dev.buf, 1, &c);
                    pvk_barrier_transfer_to_transfer(cmd);
                    s->full_written = false;
                }
            }
            s->used_by = g_pvk.serial;
            s->stamp = ++g_res_stamp;
            prospero_gpu_prof_add(PROSPERO_PROF_CS_KEEP,
                                  prospero_gpu_prof_now());
            return s;
        }
        if (res_buf_try_patch(cp, vmid, cmd, s, buf, written)) {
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
    /* Cause: 0 new here, 1 memory was written, 2 now stored to as well. */
    gpu_frame_mark("buf-load", buf->base, buf->span,
                   !found || !found->valid ? 0
                   : res_buf_current(cp, found) ? 2 : 1, written);
    {
        /* What takes its place is loaded by the host GPU, after that. */
        bool ok, outer = prospero_gpu_order_only;

        prospero_gpu_order_only = true;
        ok = res_buf_store(cp, s);
        prospero_gpu_order_only = outer;
        if (!ok) {
            *why = "pending buffer store failed";
            return NULL;
        }
    }
    res_ht_remove(s);
    s->valid = false;
    again = s->used_by == g_pvk.serial;
    res_set_contents(s, 0);
    if (!written && !again && buf->bytes <= ROUND_UP(buf->span, 256u) &&
        buffer_fit(&s->dev, ROUND_UP(buf->span, 256u) * 2u) &&
        pvk_rt_tiled_to(cp, vmid, cmd, buf->base, buf->span, s->dev.buf)) {
from_target:
        res_ht_remove(s);
        /* For this dispatch only: the next may find the target drawn to. */
        s->valid = s->has_shadow = s->direct = s->full_written = false;
        res_set_contents(s, 0);
        s->vmid = vmid;
        s->base = buf->base;
        s->span = buf->span;
        s->nruns = 0;
        s->used_by = s->target = g_pvk.serial;
        s->stamp = ++g_res_stamp;
        res_ht_insert(s);
        return s;
    }

    /* Before the contents are read. */
    if (!prospero_cp_mem_watch(cp, vmid, buf->base, buf->span, &watch, NULL)) {
        return NULL;
    }
    nruns = prospero_cp_phys_runs(cp, vmid, buf->base, buf->span, run,
                                  PVK_RES_RUNS);
    if (written && nruns <= 0) {
        return NULL;
    }
    need = ROUND_UP(buf->span, 256u);
    /* One that this dispatch has bound already keeps its buffer. */
    direct = (!again || s->direct) && !(buf->base & 3u) && buf->bytes <= need &&
             pvk_guest_buffer_ok(run, nruns, buf->span);
    if (!buffer_fit(&s->dev, need * (direct ? 3u : 2u))) {
        return NULL;
    }
    s->direct = direct;
    s->part = need;
    pvk_batch_end_pass();
    if (direct) {
        VkBufferCopy c = { 0, 2u * need, buf->span };

        pvk_barrier_gpu_only(cmd);
        if (!pvk_guest_buffer_load(cmd, run, nruns, buf->span, s->dev.buf, 0)) {
            *why = "guest buffer was unmapped while it was loaded";
            return NULL;
        }
        if (need > buf->span) {
            g_pvk.cmd_fill_buffer(cmd, s->dev.buf, buf->span, need - buf->span,
                                  0);
        }
        pvk_barrier_transfer_to_transfer(cmd);
        if (written) {
            g_pvk.cmd_copy_buffer(cmd, s->dev.buf, s->dev.buf, 1, &c);
        }
        goto loaded;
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
        s->span = buf->span;
        res_buf_shadow(s, map);
    }
    {
        VkBufferCopy c = { off, 0, buf->bytes };

        if (again) {
            pvk_barrier_transfer_to_transfer(cmd); /* after the earlier copy */
        }
        g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, s->dev.buf, 1, &c);
    }
loaded:
    s->has_shadow = written;
    s->full_written = false;
    s->vmid = vmid;
    s->base = buf->base;
    s->span = buf->span;
    s->watch = watch;
    s->fast.round = 0;
    s->checked_op = g_op_seq;
    s->nruns = nruns;
    if (nruns > 0) {
        memcpy(s->run, run, nruns * sizeof(run[0]));
    }
    s->valid = true;
    s->used_by = g_pvk.serial;
    s->stamp = ++g_res_stamp;
    res_ht_insert(s);
    {
        static unsigned logged;

        if (logged++ < 16u) {
            qemu_log("prospero-vk: buffer 0x%" PRIx64 " vmid=%u (%" PRIu64
                     " bytes) kept in VRAM\n", s->base, vmid, s->span);
        }
    }
    return s;
}

bool pvk_runs_overlap(const ProsperoPhysRun *a, int na,
                      const ProsperoPhysRun *b, int nb)
{
    int i, j;

    for (i = 0; i < na; i++) {
        for (j = 0; j < nb; j++) {
            if (a[i].lo < b[j].hi && b[j].lo < a[i].hi) {
                return true;
            }
        }
    }
    return false;
}

static bool pvk_buf_pending_hit(const ProsperoPhysRun *run, int n)
{
    uint32_t w;

    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            uint32_t i = (w << 6) + ctz64(m);

            m &= m - 1u;
            if (g_res[i].pending &&
                pvk_runs_overlap(g_res[i].new_run, g_res[i].nnew, run, n)) {
                return true;
            }
        }
    }
    return false;
}

int pvk_buf_pending_runs(ProsperoPhysRun *out)
{
    int n = 0;
    uint32_t w;

    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            const PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s->pending) {
                memcpy(out + n, s->new_run, s->nnew * sizeof(out[0]));
                n += s->nnew;
            }
        }
    }
    return n;
}

/* Of one that is pending. */
static bool res_buf_hits(const PvkResBuf *s, const ProsperoPhysRun *run, int n)
{
    return pvk_runs_overlap(s->new_run, s->nnew, run, n);
}

bool pvk_buf_sync_runs(ProsperoGpuCp *cp, const ProsperoPhysRun *run, int n)
{
    bool ok = true;
    uint32_t w;

    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s->pending && (n <= 0 || res_buf_hits(s, run, n))) {
                ok &= res_buf_store(cp, s);
            }
        }
    }
    return ok;
}

bool pvk_buf_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };
    bool ok = true;
    uint32_t w;

    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s != g_buf_checking && s->pending && res_buf_hits(s, &r, 1)) {
                ok &= res_buf_store(cp, s);
            }
        }
    }
    return ok;
}

/* Four half floats: the compositor's colour tables, 20480 texels a frame. */
/* ------------------------------------------------ resident stored images */

/*
 * perf-max: an image a dispatch stores to stays on the host GPU, so a chain of
 * passes that sample each other's results (a blur pyramid) neither writes them
 * back nor hashes and uploads them again. The dispatch fills records as
 * before; a small shader moves the marked ones into `linear`, the texels in
 * memory order, which is copied to the image that later stages sample or the
 * next dispatch stores over.
 *
 * The lazy write-back rules of the render targets apply
 * (PROSPERO_VK_LAZY_WB): the copy is "pending" until something reads its
 * memory through the CP (another view or format, a DMA, a buffer, software,
 * the display), its slot is needed, or, unless it is tiled and at least
 * PROSPERO_VK_LAZY_MIN texels, until the CPU is about to be told of the end.
 * Each use checks that nobody wrote the memory since it was loaded or stored;
 * if somebody did, the texels they changed are kept and the image is loaded
 * again. Under backend_lock. PROSPERO_VK_CS_KEEP_IMG=0 writes every stored
 * image back.
 *
 * Only single-level 2D images without DCC or MSAA, of the formats in
 * store_img_format(); others are written back as before.
 *
 * Where a record would be the texel itself the dispatch writes `linear`
 * directly (PROSPERO_VK_IMG_DIRECT=0: never). RE3's movies store some 300
 * times a frame to one image, a few blocks each time; clearing the records,
 * looking through all of them and waiting twice took far longer than the
 * decoding. `image` then follows only when it is next needed: until then it
 * holds what was there before, which is what a dispatch reads that works in
 * place, and what `linear` gets back if the dispatch does not count.
 */
struct PvkStoreImage {
    uint64_t frame_owner;
    bool valid;                 /* holds what memory holds, or newer */
    bool pending;               /* newer: memory lacks it */
    uint8_t vmid;
    ProsperoImage img;          /* the storing T# */
    ProsperoSurfPlane plane;    /* geometry, watch, what memory held */
    ProsperoWatchFast fast;     /* lock-free fast-path for non-pending checks */
    int nruns;                  /* guest-physical runs behind the plane */
    ProsperoPhysRun run[PVK_STORE_RUNS];
    PvkBuffer linear;           /* VRAM */
    /*
     * As `linear`: what memory held, when no CPU had it (gpu_vk_guest.c).
     * `kept`: it does. A write of the guest into a pending image is told from
     * the texels around it by that.
     */
    PvkBuffer before;
    bool kept;
    PvkImage image;
    int img_format;
    bool image_old;             /* `linear` was written since the last copy */
    uint32_t chain;             /* dispatches in a row that worked in place */
    uint32_t told;              /* fences since the last of them */
    bool sampled_this_write;
    uint32_t storing;           /* queued jobs that put it into memory */
    uint64_t used_by, stamp;
    uint64_t copy_serial;       /* serial that ran store_img_copy (for abort) */
};

/*
 * A linear image is stored before every fence, as a CPU may read it. Not in
 * the middle of a chain of dispatches that each go on from the last one's
 * result: it is stored when no other one came for some fences.
 */
#define PVK_IMG_CHAIN        8u
#define PVK_IMG_CHAIN_FENCES 4u

static PvkStoreImage g_img[PVK_STORE_IMAGES];
static uint64_t g_img_stamp;
static uint64_t g_img_base_bloom;
/* The image being checked or stored: its own memory must not store it. */
static const PvkStoreImage *g_img_checking;
/* Set while binding a compute stage: stored images may be resident. */
static bool g_img_bind;

/* What the records hold, for the shader below. */
enum { IMG_PACKED, IMG_WORDS, IMG_HALF, IMG_UNORM, IMG_SNORM, IMG_RED8 };

/*
 * Moves the marked records into the texel buffer. Compiled with
 * glslangValidator -V --target-env vulkan1.0 -Os --vn pvk_img_store_spv from:
 *
 * #version 450
 * layout(local_size_x = 64) in;
 *
 * layout(set = 0, binding = 0) uniform Params {
 *     uint count, rec_dwords, texel_dwords, kind;
 *     uvec4 from;     // record component of memory channel i; 4: zero
 *     uvec4 bits;     // 0: no such channel
 * } p;
 * layout(set = 0, binding = 1, std430) readonly buffer Rec { uint rec[]; };
 * layout(set = 0, binding = 2, std430) buffer Dst { uint dst[]; };
 *
 * // rdna_f32_to_f16(f, false)
 * uint f16(uint x)
 * {
 *     uint sgn = (x >> 16) & 0x8000u;
 *     uint a = x & 0x7fffffffu;
 *     uint e, mant, rest, half_, o;
 *
 *     if (a > 0x7f800000u) {
 *         return sgn | 0x7e00u;
 *     }
 *     if (a >= 0x47800000u) {
 *         return sgn | 0x7c00u;
 *     }
 *     e = a >> 23;
 *     mant = a & 0x7fffffu;
 *     if (e >= 113u) {
 *         o = ((e - 112u) << 10) | (mant >> 13);
 *         rest = mant & 0x1fffu;
 *         half_ = 0x1000u;
 *     } else if (e >= 102u) {
 *         uint sh = 126u - e;
 *         mant |= 0x800000u;
 *         o = mant >> sh;
 *         rest = mant & ((1u << sh) - 1u);
 *         half_ = 1u << (sh - 1u);
 *     } else {
 *         return sgn;
 *     }
 *     if (rest > half_ || (rest == half_ && (o & 1u) != 0u)) {
 *         o++;
 *     }
 *     return sgn | o;
 * }
 *
 * uint unorm(uint v, uint n)
 * {
 *     float f = uintBitsToFloat(v);
 *     f = (v & 0x7fffffffu) <= 0x7f800000u && f > 0.0 ? min(f, 1.0) : 0.0;
 *     precise float s = f * float((1u << n) - 1u);
 *     precise float q = s + 0.5;
 *     return uint(q);
 * }
 *
 * void main()
 * {
 *     uint t = gl_WorkGroupID.y * gl_NumWorkGroups.x * 64u +
 *              gl_GlobalInvocationID.x;
 *     if (p.kind == 5u) {             // R8_UNORM: four texels a dword
 *         uint old, now;
 *         if (t * 4u >= p.count) {
 *             return;
 *         }
 *         old = now = dst[t];
 *         for (uint i = 0u; i < 4u && t * 4u + i < p.count; i++) {
 *             uint k = (t * 4u + i) * 2u;
 *             if (rec[k + 1u] != 0u) {
 *                 now = bitfieldInsert(now, unorm(rec[k], 8u), int(i * 8u), 8);
 *             }
 *         }
 *         if (now != old) {
 *             dst[t] = now;
 *         }
 *         return;
 *     }
 *     if (t >= p.count) {
 *         return;
 *     }
 *     uint r = t * p.rec_dwords;
 *     if (p.kind == 0u) {             // the texel as it goes to memory
 *         if (rec[r + 1u] != 0u) {
 *             dst[t] = rec[r];
 *         }
 *         return;
 *     }
 *     if (rec[r + 4u] == 0u) {
 *         return;
 *     }
 *     uint w[4] = uint[4](0u, 0u, 0u, 0u);
 *     uint off = 0u;
 *     for (uint i = 0u; i < 4u; i++) {
 *         uint n = p.bits[i];
 *         if (n == 0u) {
 *             continue;
 *         }
 *         uint v = p.from[i] < 4u ? rec[r + p.from[i]] : 0u;
 *         uint u = v;
 *         if (p.kind == 2u) {
 *             u = f16(v);
 *         } else if (p.kind == 3u) {
 *             u = unorm(v, n);
 *         } else if (p.kind == 4u) {  // SNORM, ties to even
 *             float f = uintBitsToFloat(v);
 *             f = (v & 0x7fffffffu) <= 0x7f800000u ? clamp(f, -1.0, 1.0)
 *                                                  : 0.0;
 *             precise float s = f * float((1u << (n - 1u)) - 1u);
 *             u = uint(int(roundEven(s))) & ((1u << n) - 1u);
 *         }
 *         w[off >> 5] |= u << (off & 31u);
 *         off += n;
 *     }
 *     for (uint i = 0u; i < p.texel_dwords; i++) {
 *         dst[t * p.texel_dwords + i] = w[i];
 *     }
 * }
 */
static const uint32_t pvk_img_store_spv[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x000002cf, 0x00000000, 0x00020011,
    0x00000001, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
    0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0008000f, 0x00000005,
    0x00000004, 0x6e69616d, 0x00000000, 0x000000a9, 0x000000ad, 0x000000b3,
    0x00060010, 0x00000004, 0x00000011, 0x00000040, 0x00000001, 0x00000001,
    0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004, 0x6e69616d,
    0x00000000, 0x00060005, 0x000000a9, 0x575f6c67, 0x476b726f, 0x70756f72,
    0x00004449, 0x00070005, 0x000000ad, 0x4e5f6c67, 0x6f576d75, 0x72476b72,
    0x7370756f, 0x00000000, 0x00080005, 0x000000b3, 0x475f6c67, 0x61626f6c,
    0x766e496c, 0x7461636f, 0x496e6f69, 0x00000044, 0x00040005, 0x000000b8,
    0x61726150, 0x0000736d, 0x00050006, 0x000000b8, 0x00000000, 0x6e756f63,
    0x00000074, 0x00060006, 0x000000b8, 0x00000001, 0x5f636572, 0x726f7764,
    0x00007364, 0x00070006, 0x000000b8, 0x00000002, 0x65786574, 0x77645f6c,
    0x7364726f, 0x00000000, 0x00050006, 0x000000b8, 0x00000003, 0x646e696b,
    0x00000000, 0x00050006, 0x000000b8, 0x00000004, 0x6d6f7266, 0x00000000,
    0x00050006, 0x000000b8, 0x00000005, 0x73746962, 0x00000000, 0x00030005,
    0x000000ba, 0x00000070, 0x00030005, 0x000000d0, 0x00747344, 0x00040006,
    0x000000d0, 0x00000000, 0x00747364, 0x00030005, 0x000000d2, 0x00000000,
    0x00030005, 0x000000f0, 0x00636552, 0x00040006, 0x000000f0, 0x00000000,
    0x00636572, 0x00030005, 0x000000f2, 0x00000000, 0x00030005, 0x0000013a,
    0x00000077, 0x00040047, 0x000000a9, 0x0000000b, 0x0000001a, 0x00040047,
    0x000000ad, 0x0000000b, 0x00000018, 0x00040047, 0x000000b3, 0x0000000b,
    0x0000001c, 0x00030047, 0x000000b8, 0x00000002, 0x00050048, 0x000000b8,
    0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x000000b8, 0x00000001,
    0x00000023, 0x00000004, 0x00050048, 0x000000b8, 0x00000002, 0x00000023,
    0x00000008, 0x00050048, 0x000000b8, 0x00000003, 0x00000023, 0x0000000c,
    0x00050048, 0x000000b8, 0x00000004, 0x00000023, 0x00000010, 0x00050048,
    0x000000b8, 0x00000005, 0x00000023, 0x00000020, 0x00040047, 0x000000ba,
    0x00000021, 0x00000000, 0x00040047, 0x000000ba, 0x00000022, 0x00000000,
    0x00040047, 0x000000cf, 0x00000006, 0x00000004, 0x00030047, 0x000000d0,
    0x00000003, 0x00050048, 0x000000d0, 0x00000000, 0x00000023, 0x00000000,
    0x00040047, 0x000000d2, 0x00000021, 0x00000002, 0x00040047, 0x000000d2,
    0x00000022, 0x00000000, 0x00040047, 0x000000ef, 0x00000006, 0x00000004,
    0x00030047, 0x000000f0, 0x00000003, 0x00040048, 0x000000f0, 0x00000000,
    0x00000018, 0x00050048, 0x000000f0, 0x00000000, 0x00000023, 0x00000000,
    0x00030047, 0x000000f2, 0x00000018, 0x00040047, 0x000000f2, 0x00000021,
    0x00000001, 0x00040047, 0x000000f2, 0x00000022, 0x00000000, 0x00030047,
    0x0000018e, 0x0000002a, 0x00030047, 0x00000190, 0x0000002a, 0x00030047,
    0x00000192, 0x0000002a, 0x00040047, 0x000001c2, 0x0000000b, 0x00000019,
    0x00030047, 0x000001e7, 0x0000002a, 0x00030047, 0x000001e9, 0x0000002a,
    0x00030047, 0x00000260, 0x0000002a, 0x00030047, 0x00000262, 0x0000002a,
    0x00030047, 0x00000264, 0x0000002a, 0x00020013, 0x00000002, 0x00030021,
    0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000,
    0x00040020, 0x00000007, 0x00000007, 0x00000006, 0x00040015, 0x00000013,
    0x00000020, 0x00000001, 0x0004002b, 0x00000013, 0x00000014, 0x00000010,
    0x0004002b, 0x00000006, 0x00000016, 0x00008000, 0x0004002b, 0x00000006,
    0x0000001a, 0x7fffffff, 0x0004002b, 0x00000006, 0x0000001d, 0x7f800000,
    0x00020014, 0x0000001e, 0x0004002b, 0x00000006, 0x00000023, 0x00007e00,
    0x0004002b, 0x00000006, 0x00000027, 0x47800000, 0x0004002b, 0x00000006,
    0x0000002c, 0x00007c00, 0x0004002b, 0x00000013, 0x00000031, 0x00000017,
    0x0004002b, 0x00000006, 0x00000035, 0x007fffff, 0x0004002b, 0x00000006,
    0x00000038, 0x00000071, 0x0004002b, 0x00000006, 0x0000003e, 0x00000070,
    0x0004002b, 0x00000013, 0x00000040, 0x0000000a, 0x0004002b, 0x00000013,
    0x00000043, 0x0000000d, 0x0004002b, 0x00000006, 0x00000048, 0x00001fff,
    0x0004002b, 0x00000006, 0x0000004b, 0x00001000, 0x0004002b, 0x00000006,
    0x0000004e, 0x00000066, 0x0004002b, 0x00000006, 0x00000053, 0x0000007e,
    0x0004002b, 0x00000006, 0x00000056, 0x00800000, 0x0004002b, 0x00000006,
    0x0000005d, 0x00000001, 0x0004002b, 0x00000006, 0x00000075, 0x00000000,
    0x0004002b, 0x00000013, 0x0000007c, 0x00000001, 0x00030016, 0x00000083,
    0x00000020, 0x0004002b, 0x00000083, 0x0000008c, 0x00000000, 0x0004002b,
    0x00000083, 0x00000093, 0x3f800000, 0x0004002b, 0x00000083, 0x000000a0,
    0x3f000000, 0x00040017, 0x000000a7, 0x00000006, 0x00000003, 0x00040020,
    0x000000a8, 0x00000001, 0x000000a7, 0x0004003b, 0x000000a8, 0x000000a9,
    0x00000001, 0x00040020, 0x000000aa, 0x00000001, 0x00000006, 0x0004003b,
    0x000000a8, 0x000000ad, 0x00000001, 0x0004002b, 0x00000006, 0x000000b1,
    0x00000040, 0x0004003b, 0x000000a8, 0x000000b3, 0x00000001, 0x00040017,
    0x000000b7, 0x00000006, 0x00000004, 0x0008001e, 0x000000b8, 0x00000006,
    0x00000006, 0x00000006, 0x00000006, 0x000000b7, 0x000000b7, 0x00040020,
    0x000000b9, 0x00000002, 0x000000b8, 0x0004003b, 0x000000b9, 0x000000ba,
    0x00000002, 0x0004002b, 0x00000013, 0x000000bb, 0x00000003, 0x00040020,
    0x000000bc, 0x00000002, 0x00000006, 0x0004002b, 0x00000006, 0x000000bf,
    0x00000005, 0x0004002b, 0x00000006, 0x000000c4, 0x00000004, 0x0004002b,
    0x00000013, 0x000000c6, 0x00000000, 0x0003001d, 0x000000cf, 0x00000006,
    0x0003001e, 0x000000d0, 0x000000cf, 0x00040020, 0x000000d1, 0x00000002,
    0x000000d0, 0x0004003b, 0x000000d1, 0x000000d2, 0x00000002, 0x0004002b,
    0x00000006, 0x000000ed, 0x00000002, 0x0003001d, 0x000000ef, 0x00000006,
    0x0003001e, 0x000000f0, 0x000000ef, 0x00040020, 0x000000f1, 0x00000002,
    0x000000f0, 0x0004003b, 0x000000f1, 0x000000f2, 0x00000002, 0x0004002b,
    0x00000006, 0x000000fc, 0x00000008, 0x0004002b, 0x00000013, 0x00000105,
    0x00000008, 0x0004001c, 0x00000138, 0x00000006, 0x000000c4, 0x00040020,
    0x00000139, 0x00000007, 0x00000138, 0x0007002c, 0x00000138, 0x0000013b,
    0x00000075, 0x00000075, 0x00000075, 0x00000075, 0x0004002b, 0x00000013,
    0x00000146, 0x00000005, 0x0004002b, 0x00000013, 0x00000150, 0x00000004,
    0x0004002b, 0x00000006, 0x0000016e, 0x00000003, 0x0004002b, 0x00000083,
    0x00000187, 0xbf800000, 0x0004002b, 0x00000006, 0x0000019f, 0x0000001f,
    0x0004002b, 0x00000013, 0x000001b2, 0x00000002, 0x0006002c, 0x000000a7,
    0x000001c2, 0x000000b1, 0x0000005d, 0x0000005d, 0x0004002b, 0x00000083,
    0x000002cd, 0x437f0000, 0x0004002b, 0x00000006, 0x000002ce, 0x0000007d,
    0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
    0x00000005, 0x0004003b, 0x00000139, 0x0000013a, 0x00000007, 0x000300f7,
    0x000001c3, 0x00000000, 0x000300fb, 0x00000075, 0x000001c4, 0x000200f8,
    0x000001c4, 0x00050041, 0x000000aa, 0x000000ab, 0x000000a9, 0x0000005d,
    0x0004003d, 0x00000006, 0x000000ac, 0x000000ab, 0x00050041, 0x000000aa,
    0x000000ae, 0x000000ad, 0x00000075, 0x0004003d, 0x00000006, 0x000000af,
    0x000000ae, 0x00050084, 0x00000006, 0x000000b0, 0x000000ac, 0x000000af,
    0x00050084, 0x00000006, 0x000000b2, 0x000000b0, 0x000000b1, 0x00050041,
    0x000000aa, 0x000000b4, 0x000000b3, 0x00000075, 0x0004003d, 0x00000006,
    0x000000b5, 0x000000b4, 0x00050080, 0x00000006, 0x000000b6, 0x000000b2,
    0x000000b5, 0x00050041, 0x000000bc, 0x000000bd, 0x000000ba, 0x000000bb,
    0x0004003d, 0x00000006, 0x000000be, 0x000000bd, 0x000500aa, 0x0000001e,
    0x000000c0, 0x000000be, 0x000000bf, 0x000300f7, 0x000000c2, 0x00000000,
    0x000400fa, 0x000000c0, 0x000000c1, 0x000000c2, 0x000200f8, 0x000000c1,
    0x00050084, 0x00000006, 0x000000c5, 0x000000b6, 0x000000c4, 0x00050041,
    0x000000bc, 0x000000c7, 0x000000ba, 0x000000c6, 0x0004003d, 0x00000006,
    0x000000c8, 0x000000c7, 0x000500ae, 0x0000001e, 0x000000c9, 0x000000c5,
    0x000000c8, 0x000300f7, 0x000000cb, 0x00000000, 0x000400fa, 0x000000c9,
    0x000000ca, 0x000000cb, 0x000200f8, 0x000000ca, 0x000200f9, 0x000001c3,
    0x000200f8, 0x000000cb, 0x00060041, 0x000000bc, 0x000000d4, 0x000000d2,
    0x000000c6, 0x000000b6, 0x0004003d, 0x00000006, 0x000000d5, 0x000000d4,
    0x000200f9, 0x000000d7, 0x000200f8, 0x000000d7, 0x000700f5, 0x00000006,
    0x000002a4, 0x000000d5, 0x000000cb, 0x000002c8, 0x000000da, 0x000700f5,
    0x00000006, 0x000002a1, 0x00000075, 0x000000cb, 0x00000108, 0x000000da,
    0x000400f6, 0x000000d9, 0x000000da, 0x00000000, 0x000200f9, 0x000000db,
    0x000200f8, 0x000000db, 0x000500b0, 0x0000001e, 0x000000dd, 0x000002a1,
    0x000000c4, 0x000300f7, 0x000000df, 0x00000000, 0x000400fa, 0x000000dd,
    0x000000de, 0x000000df, 0x000200f8, 0x000000de, 0x00050080, 0x00000006,
    0x000000e3, 0x000000c5, 0x000002a1, 0x000500b0, 0x0000001e, 0x000000e6,
    0x000000e3, 0x000000c8, 0x000200f9, 0x000000df, 0x000200f8, 0x000000df,
    0x000700f5, 0x0000001e, 0x000000e7, 0x000000dd, 0x000000db, 0x000000e6,
    0x000000de, 0x000400fa, 0x000000e7, 0x000000d8, 0x000000d9, 0x000200f8,
    0x000000d8, 0x00050080, 0x00000006, 0x000000ec, 0x000000c5, 0x000002a1,
    0x00050084, 0x00000006, 0x000000ee, 0x000000ec, 0x000000ed, 0x00050080,
    0x00000006, 0x000000f4, 0x000000ee, 0x0000005d, 0x00060041, 0x000000bc,
    0x000000f5, 0x000000f2, 0x000000c6, 0x000000f4, 0x0004003d, 0x00000006,
    0x000000f6, 0x000000f5, 0x000500ab, 0x0000001e, 0x000000f7, 0x000000f6,
    0x00000075, 0x000300f7, 0x000000f9, 0x00000000, 0x000400fa, 0x000000f7,
    0x000000f8, 0x000000f9, 0x000200f8, 0x000000f8, 0x00060041, 0x000000bc,
    0x000000fe, 0x000000f2, 0x000000c6, 0x000000ee, 0x0004003d, 0x00000006,
    0x000000ff, 0x000000fe, 0x0004007c, 0x00000083, 0x000001d5, 0x000000ff,
    0x000500c7, 0x00000006, 0x000001d7, 0x000000ff, 0x0000001a, 0x000500b2,
    0x0000001e, 0x000001d8, 0x000001d7, 0x0000001d, 0x000500ba, 0x0000001e,
    0x000001da, 0x000001d5, 0x0000008c, 0x000500a7, 0x0000001e, 0x000001db,
    0x000001d8, 0x000001da, 0x000300f7, 0x000001e0, 0x00000000, 0x000400fa,
    0x000001db, 0x000001dc, 0x000001df, 0x000200f8, 0x000001dc, 0x0007000c,
    0x00000083, 0x000001de, 0x00000001, 0x00000025, 0x000001d5, 0x00000093,
    0x000200f9, 0x000001e0, 0x000200f8, 0x000001df, 0x000200f9, 0x000001e0,
    0x000200f8, 0x000001e0, 0x000700f5, 0x00000083, 0x000002a9, 0x000001de,
    0x000001dc, 0x0000008c, 0x000001df, 0x00050085, 0x00000083, 0x000001e7,
    0x000002a9, 0x000002cd, 0x00050081, 0x00000083, 0x000001e9, 0x000001e7,
    0x000000a0, 0x0004006d, 0x00000006, 0x000001eb, 0x000001e9, 0x00050084,
    0x00000006, 0x00000103, 0x000002a1, 0x000000fc, 0x0004007c, 0x00000013,
    0x00000104, 0x00000103, 0x000700c9, 0x00000006, 0x00000106, 0x000002a4,
    0x000001eb, 0x00000104, 0x00000105, 0x000200f9, 0x000000f9, 0x000200f8,
    0x000000f9, 0x000700f5, 0x00000006, 0x000002c8, 0x000002a4, 0x000000d8,
    0x00000106, 0x000001e0, 0x000200f9, 0x000000da, 0x000200f8, 0x000000da,
    0x00050080, 0x00000006, 0x00000108, 0x000002a1, 0x0000007c, 0x000200f9,
    0x000000d7, 0x000200f8, 0x000000d9, 0x000500ab, 0x0000001e, 0x0000010b,
    0x000002a4, 0x000000d5, 0x000300f7, 0x0000010d, 0x00000000, 0x000400fa,
    0x0000010b, 0x0000010c, 0x0000010d, 0x000200f8, 0x0000010c, 0x0003003e,
    0x000000d4, 0x000002a4, 0x000200f9, 0x0000010d, 0x000200f8, 0x0000010d,
    0x000200f9, 0x000001c3, 0x000200f8, 0x000000c2, 0x00050041, 0x000000bc,
    0x00000113, 0x000000ba, 0x000000c6, 0x0004003d, 0x00000006, 0x00000114,
    0x00000113, 0x000500ae, 0x0000001e, 0x00000115, 0x000000b6, 0x00000114,
    0x000300f7, 0x00000117, 0x00000000, 0x000400fa, 0x00000115, 0x00000116,
    0x00000117, 0x000200f8, 0x00000116, 0x000200f9, 0x000001c3, 0x000200f8,
    0x00000117, 0x00050041, 0x000000bc, 0x0000011b, 0x000000ba, 0x0000007c,
    0x0004003d, 0x00000006, 0x0000011c, 0x0000011b, 0x00050084, 0x00000006,
    0x0000011d, 0x000000b6, 0x0000011c, 0x000500aa, 0x0000001e, 0x00000120,
    0x000000be, 0x00000075, 0x000300f7, 0x00000122, 0x00000000, 0x000400fa,
    0x00000120, 0x00000121, 0x00000122, 0x000200f8, 0x00000121, 0x00050080,
    0x00000006, 0x00000124, 0x0000011d, 0x0000005d, 0x00060041, 0x000000bc,
    0x00000125, 0x000000f2, 0x000000c6, 0x00000124, 0x0004003d, 0x00000006,
    0x00000126, 0x00000125, 0x000500ab, 0x0000001e, 0x00000127, 0x00000126,
    0x00000075, 0x000300f7, 0x00000129, 0x00000000, 0x000400fa, 0x00000127,
    0x00000128, 0x00000129, 0x000200f8, 0x00000128, 0x00060041, 0x000000bc,
    0x0000012c, 0x000000f2, 0x000000c6, 0x0000011d, 0x0004003d, 0x00000006,
    0x0000012d, 0x0000012c, 0x00060041, 0x000000bc, 0x0000012e, 0x000000d2,
    0x000000c6, 0x000000b6, 0x0003003e, 0x0000012e, 0x0000012d, 0x000200f9,
    0x00000129, 0x000200f8, 0x00000129, 0x000200f9, 0x000001c3, 0x000200f8,
    0x00000122, 0x00050080, 0x00000006, 0x00000131, 0x0000011d, 0x000000c4,
    0x00060041, 0x000000bc, 0x00000132, 0x000000f2, 0x000000c6, 0x00000131,
    0x0004003d, 0x00000006, 0x00000133, 0x00000132, 0x000500aa, 0x0000001e,
    0x00000134, 0x00000133, 0x00000075, 0x000300f7, 0x00000136, 0x00000000,
    0x000400fa, 0x00000134, 0x00000135, 0x00000136, 0x000200f8, 0x00000135,
    0x000200f9, 0x000001c3, 0x000200f8, 0x00000136, 0x0003003e, 0x0000013a,
    0x0000013b, 0x000200f9, 0x0000013e, 0x000200f8, 0x0000013e, 0x000700f5,
    0x00000006, 0x00000280, 0x00000075, 0x00000136, 0x000002c5, 0x00000141,
    0x000700f5, 0x00000006, 0x00000267, 0x00000075, 0x00000136, 0x000001aa,
    0x00000141, 0x000500b0, 0x0000001e, 0x00000144, 0x00000267, 0x000000c4,
    0x000400f6, 0x00000140, 0x00000141, 0x00000000, 0x000400fa, 0x00000144,
    0x0000013f, 0x00000140, 0x000200f8, 0x0000013f, 0x00060041, 0x000000bc,
    0x00000148, 0x000000ba, 0x00000146, 0x00000267, 0x0004003d, 0x00000006,
    0x00000149, 0x00000148, 0x000500aa, 0x0000001e, 0x0000014b, 0x00000149,
    0x00000075, 0x000300f7, 0x0000014d, 0x00000000, 0x000400fa, 0x0000014b,
    0x0000014c, 0x0000014d, 0x000200f8, 0x0000014c, 0x000200f9, 0x00000141,
    0x000200f8, 0x0000014d, 0x00060041, 0x000000bc, 0x00000152, 0x000000ba,
    0x00000150, 0x00000267, 0x0004003d, 0x00000006, 0x00000153, 0x00000152,
    0x000500b0, 0x0000001e, 0x00000154, 0x00000153, 0x000000c4, 0x000300f7,
    0x00000157, 0x00000000, 0x000400fa, 0x00000154, 0x00000156, 0x0000015f,
    0x000200f8, 0x00000156, 0x00050080, 0x00000006, 0x0000015c, 0x0000011d,
    0x00000153, 0x00060041, 0x000000bc, 0x0000015d, 0x000000f2, 0x000000c6,
    0x0000015c, 0x0004003d, 0x00000006, 0x0000015e, 0x0000015d, 0x000200f9,
    0x00000157, 0x000200f8, 0x0000015f, 0x000200f9, 0x00000157, 0x000200f8,
    0x00000157, 0x000700f5, 0x00000006, 0x0000026c, 0x0000015e, 0x00000156,
    0x00000075, 0x0000015f, 0x000500aa, 0x0000001e, 0x00000165, 0x000000be,
    0x000000ed, 0x000300f7, 0x00000167, 0x00000000, 0x000400fa, 0x00000165,
    0x00000166, 0x0000016b, 0x000200f8, 0x00000166, 0x000300f7, 0x00000247,
    0x00000000, 0x000300fb, 0x00000075, 0x000001f8, 0x000200f8, 0x000001f8,
    0x000500c2, 0x00000006, 0x000001fa, 0x0000026c, 0x00000014, 0x000500c7,
    0x00000006, 0x000001fb, 0x000001fa, 0x00000016, 0x000500c7, 0x00000006,
    0x000001fd, 0x0000026c, 0x0000001a, 0x000500ac, 0x0000001e, 0x000001ff,
    0x000001fd, 0x0000001d, 0x000300f7, 0x00000203, 0x00000000, 0x000400fa,
    0x000001ff, 0x00000200, 0x00000203, 0x000200f8, 0x00000200, 0x000500c5,
    0x00000006, 0x00000202, 0x000001fb, 0x00000023, 0x000200f9, 0x00000247,
    0x000200f8, 0x00000203, 0x000500ae, 0x0000001e, 0x00000205, 0x000001fd,
    0x00000027, 0x000300f7, 0x00000209, 0x00000000, 0x000400fa, 0x00000205,
    0x00000206, 0x00000209, 0x000200f8, 0x00000206, 0x000500c5, 0x00000006,
    0x00000208, 0x000001fb, 0x0000002c, 0x000200f9, 0x00000247, 0x000200f8,
    0x00000209, 0x000500c2, 0x00000006, 0x0000020b, 0x000001fd, 0x00000031,
    0x000500c7, 0x00000006, 0x0000020d, 0x0000026c, 0x00000035, 0x000500ae,
    0x0000001e, 0x0000020f, 0x0000020b, 0x00000038, 0x000300f7, 0x0000022f,
    0x00000000, 0x000400fa, 0x0000020f, 0x00000210, 0x00000219, 0x000200f8,
    0x00000210, 0x00050082, 0x00000006, 0x00000212, 0x0000020b, 0x0000003e,
    0x000500c4, 0x00000006, 0x00000213, 0x00000212, 0x00000040, 0x000500c2,
    0x00000006, 0x00000215, 0x0000020d, 0x00000043, 0x000500c5, 0x00000006,
    0x00000216, 0x00000213, 0x00000215, 0x000500c7, 0x00000006, 0x00000218,
    0x0000026c, 0x00000048, 0x000200f9, 0x0000022f, 0x000200f8, 0x00000219,
    0x000500ae, 0x0000001e, 0x0000021b, 0x0000020b, 0x0000004e, 0x000300f7,
    0x0000021c, 0x00000000, 0x000400fa, 0x0000021b, 0x0000021c, 0x0000022c,
    0x000200f8, 0x0000021c, 0x00050082, 0x00000006, 0x0000021e, 0x00000053,
    0x0000020b, 0x000500c5, 0x00000006, 0x00000220, 0x0000020d, 0x00000056,
    0x000500c2, 0x00000006, 0x00000223, 0x00000220, 0x0000021e, 0x000500c4,
    0x00000006, 0x00000226, 0x0000005d, 0x0000021e, 0x00050082, 0x00000006,
    0x00000227, 0x00000226, 0x0000005d, 0x000500c7, 0x00000006, 0x00000228,
    0x00000220, 0x00000227, 0x00050082, 0x00000006, 0x0000022a, 0x000002ce,
    0x0000020b, 0x000500c4, 0x00000006, 0x0000022b, 0x0000005d, 0x0000022a,
    0x000200f9, 0x0000022f, 0x000200f8, 0x0000022c, 0x000200f9, 0x00000247,
    0x000200f8, 0x0000022f, 0x000700f5, 0x00000006, 0x00000274, 0x00000216,
    0x00000210, 0x00000223, 0x0000021c, 0x000700f5, 0x00000006, 0x00000273,
    0x0000004b, 0x00000210, 0x0000022b, 0x0000021c, 0x000700f5, 0x00000006,
    0x00000272, 0x00000218, 0x00000210, 0x00000228, 0x0000021c, 0x000500ac,
    0x0000001e, 0x00000232, 0x00000272, 0x00000273, 0x000400a8, 0x0000001e,
    0x00000233, 0x00000232, 0x000300f7, 0x0000023e, 0x00000000, 0x000400fa,
    0x00000233, 0x00000234, 0x0000023e, 0x000200f8, 0x00000234, 0x000500aa,
    0x0000001e, 0x00000237, 0x00000272, 0x00000273, 0x000300f7, 0x0000023c,
    0x00000000, 0x000400fa, 0x00000237, 0x00000238, 0x0000023c, 0x000200f8,
    0x00000238, 0x000500c7, 0x00000006, 0x0000023a, 0x00000274, 0x0000005d,
    0x000500ab, 0x0000001e, 0x0000023b, 0x0000023a, 0x00000075, 0x000200f9,
    0x0000023c, 0x000200f8, 0x0000023c, 0x000700f5, 0x0000001e, 0x0000023d,
    0x00000237, 0x00000234, 0x0000023b, 0x00000238, 0x000200f9, 0x0000023e,
    0x000200f8, 0x0000023e, 0x000700f5, 0x0000001e, 0x0000023f, 0x00000232,
    0x0000022f, 0x0000023d, 0x0000023c, 0x000300f7, 0x00000243, 0x00000000,
    0x000400fa, 0x0000023f, 0x00000240, 0x00000243, 0x000200f8, 0x00000240,
    0x00050080, 0x00000006, 0x00000242, 0x00000274, 0x0000007c, 0x000200f9,
    0x00000243, 0x000200f8, 0x00000243, 0x000700f5, 0x00000006, 0x0000027b,
    0x00000274, 0x0000023e, 0x00000242, 0x00000240, 0x000500c5, 0x00000006,
    0x00000246, 0x000001fb, 0x0000027b, 0x000200f9, 0x00000247, 0x000200f8,
    0x00000247, 0x000b00f5, 0x00000006, 0x0000027c, 0x00000202, 0x00000200,
    0x00000208, 0x00000206, 0x000001fb, 0x0000022c, 0x00000246, 0x00000243,
    0x000200f9, 0x00000167, 0x000200f8, 0x0000016b, 0x000500aa, 0x0000001e,
    0x0000016f, 0x000000be, 0x0000016e, 0x000300f7, 0x00000171, 0x00000000,
    0x000400fa, 0x0000016f, 0x00000170, 0x00000177, 0x000200f8, 0x00000170,
    0x0004007c, 0x00000083, 0x00000250, 0x0000026c, 0x000500c7, 0x00000006,
    0x00000252, 0x0000026c, 0x0000001a, 0x000500b2, 0x0000001e, 0x00000253,
    0x00000252, 0x0000001d, 0x000500ba, 0x0000001e, 0x00000255, 0x00000250,
    0x0000008c, 0x000500a7, 0x0000001e, 0x00000256, 0x00000253, 0x00000255,
    0x000300f7, 0x0000025b, 0x00000000, 0x000400fa, 0x00000256, 0x00000257,
    0x0000025a, 0x000200f8, 0x00000257, 0x0007000c, 0x00000083, 0x00000259,
    0x00000001, 0x00000025, 0x00000250, 0x00000093, 0x000200f9, 0x0000025b,
    0x000200f8, 0x0000025a, 0x000200f9, 0x0000025b, 0x000200f8, 0x0000025b,
    0x000700f5, 0x00000083, 0x00000270, 0x00000259, 0x00000257, 0x0000008c,
    0x0000025a, 0x000500c4, 0x00000006, 0x0000025f, 0x0000005d, 0x00000149,
    0x00050082, 0x00000006, 0x00000260, 0x0000025f, 0x0000005d, 0x00040070,
    0x00000083, 0x00000261, 0x00000260, 0x00050085, 0x00000083, 0x00000262,
    0x00000270, 0x00000261, 0x00050081, 0x00000083, 0x00000264, 0x00000262,
    0x000000a0, 0x0004006d, 0x00000006, 0x00000266, 0x00000264, 0x000200f9,
    0x00000171, 0x000200f8, 0x00000177, 0x000500aa, 0x0000001e, 0x0000017a,
    0x000000be, 0x000000c4, 0x000300f7, 0x0000017c, 0x00000000, 0x000400fa,
    0x0000017a, 0x0000017b, 0x0000017c, 0x000200f8, 0x0000017b, 0x0004007c,
    0x00000083, 0x0000017f, 0x0000026c, 0x000500c7, 0x00000006, 0x00000181,
    0x0000026c, 0x0000001a, 0x000500b2, 0x0000001e, 0x00000182, 0x00000181,
    0x0000001d, 0x000300f7, 0x00000185, 0x00000000, 0x000400fa, 0x00000182,
    0x00000184, 0x00000189, 0x000200f8, 0x00000184, 0x0008000c, 0x00000083,
    0x00000188, 0x00000001, 0x0000002b, 0x0000017f, 0x00000187, 0x00000093,
    0x000200f9, 0x00000185, 0x000200f8, 0x00000189, 0x000200f9, 0x00000185,
    0x000200f8, 0x00000185, 0x000700f5, 0x00000083, 0x0000026d, 0x00000188,
    0x00000184, 0x0000008c, 0x00000189, 0x00050082, 0x00000006, 0x0000018e,
    0x00000149, 0x0000005d, 0x000500c4, 0x00000006, 0x0000018f, 0x0000005d,
    0x0000018e, 0x00050082, 0x00000006, 0x00000190, 0x0000018f, 0x0000005d,
    0x00040070, 0x00000083, 0x00000191, 0x00000190, 0x00050085, 0x00000083,
    0x00000192, 0x0000026d, 0x00000191, 0x0006000c, 0x00000083, 0x00000194,
    0x00000001, 0x00000002, 0x00000192, 0x0004006e, 0x00000013, 0x00000195,
    0x00000194, 0x0004007c, 0x00000006, 0x00000196, 0x00000195, 0x000500c4,
    0x00000006, 0x00000198, 0x0000005d, 0x00000149, 0x00050082, 0x00000006,
    0x00000199, 0x00000198, 0x0000005d, 0x000500c7, 0x00000006, 0x0000019a,
    0x00000196, 0x00000199, 0x000200f9, 0x0000017c, 0x000200f8, 0x0000017c,
    0x000700f5, 0x00000006, 0x0000028b, 0x0000026c, 0x00000177, 0x0000019a,
    0x00000185, 0x000200f9, 0x00000171, 0x000200f8, 0x00000171, 0x000700f5,
    0x00000006, 0x0000028a, 0x00000266, 0x0000025b, 0x0000028b, 0x0000017c,
    0x000200f9, 0x00000167, 0x000200f8, 0x00000167, 0x000700f5, 0x00000006,
    0x00000289, 0x0000027c, 0x00000247, 0x0000028a, 0x00000171, 0x000500c2,
    0x00000006, 0x0000019c, 0x00000280, 0x00000146, 0x000500c7, 0x00000006,
    0x000001a0, 0x00000280, 0x0000019f, 0x000500c4, 0x00000006, 0x000001a1,
    0x00000289, 0x000001a0, 0x00050041, 0x00000007, 0x000001a2, 0x0000013a,
    0x0000019c, 0x0004003d, 0x00000006, 0x000001a3, 0x000001a2, 0x000500c5,
    0x00000006, 0x000001a4, 0x000001a3, 0x000001a1, 0x0003003e, 0x000001a2,
    0x000001a4, 0x00050080, 0x00000006, 0x000001a8, 0x00000280, 0x00000149,
    0x000200f9, 0x00000141, 0x000200f8, 0x00000141, 0x000700f5, 0x00000006,
    0x000002c5, 0x00000280, 0x0000014c, 0x000001a8, 0x00000167, 0x00050080,
    0x00000006, 0x000001aa, 0x00000267, 0x0000007c, 0x000200f9, 0x0000013e,
    0x000200f8, 0x00000140, 0x000200f9, 0x000001ac, 0x000200f8, 0x000001ac,
    0x000700f5, 0x00000006, 0x00000268, 0x00000075, 0x00000140, 0x000001c1,
    0x000001ad, 0x00050041, 0x000000bc, 0x000001b3, 0x000000ba, 0x000001b2,
    0x0004003d, 0x00000006, 0x000001b4, 0x000001b3, 0x000500b0, 0x0000001e,
    0x000001b5, 0x00000268, 0x000001b4, 0x000400f6, 0x000001ae, 0x000001ad,
    0x00000000, 0x000400fa, 0x000001b5, 0x000001ad, 0x000001ae, 0x000200f8,
    0x000001ad, 0x00050084, 0x00000006, 0x000001b9, 0x000000b6, 0x000001b4,
    0x00050080, 0x00000006, 0x000001bb, 0x000001b9, 0x00000268, 0x00050041,
    0x00000007, 0x000001bd, 0x0000013a, 0x00000268, 0x0004003d, 0x00000006,
    0x000001be, 0x000001bd, 0x00060041, 0x000000bc, 0x000001bf, 0x000000d2,
    0x000000c6, 0x000001bb, 0x0003003e, 0x000001bf, 0x000001be, 0x00050080,
    0x00000006, 0x000001c1, 0x00000268, 0x0000007c, 0x000200f9, 0x000001ac,
    0x000200f8, 0x000001ae, 0x000200f9, 0x000001c3, 0x000200f8, 0x000001c3,
    0x000100fd, 0x00010038,
};

/*
 * One set per image of a dispatch, per ring slot: a set is not written while
 * a submitted dispatch may still use it.
 */
#define PVK_IMG_SETS (PVK_SLOTS * RDNA_SPIRV_MAX_BUFFERS)
static struct {
    VkDevice dev;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet sets[PVK_IMG_SETS];
} g_img_pipe;

static bool store_img_pipeline(void)
{
    VkShaderModuleCreateInfo mci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(pvk_img_store_spv),
        .pCode = pvk_img_store_spv,
    };
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, PVK_IMG_SETS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          PVK_IMG_SETS * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          PVK_IMG_SETS * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = PVK_IMG_SETS,
        .poolSizeCount = ARRAY_SIZE(sizes),
        .pPoolSizes = sizes,
    };
    g_autofree VkDescriptorSetLayout *layouts = NULL;
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = PVK_IMG_SETS,
    };
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20 /* COMPUTE */,
            .pName = "main",
        },
        .layout = g_pvk.pipeline_layout,
    };
    static bool failed;
    VkShaderModule mod = 0;
    uint32_t i;

    if (g_img_pipe.pipe && g_img_pipe.dev == g_pvk.dev) {
        return true;
    }
    if (failed) {
        return false;
    }
    memset(&g_img_pipe, 0, sizeof(g_img_pipe));
    layouts = g_new(VkDescriptorSetLayout, PVK_IMG_SETS);
    dsi.pSetLayouts = layouts;
    for (i = 0; i < PVK_IMG_SETS; i++) {
        layouts[i] = g_pvk.set_layout;
    }
    if (g_pvk.create_shader_module(g_pvk.dev, &mci, NULL, &mod) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_img_pipe.pool) != VK_SUCCESS) {
        goto fail;
    }
    dsi.descriptorPool = g_img_pipe.pool;
    ci.stage.module = mod;
    if (g_pvk.allocate_sets(g_pvk.dev, &dsi, g_img_pipe.sets) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_img_pipe.pipe) != VK_SUCCESS) {
        goto fail;
    }
    g_img_pipe.dev = g_pvk.dev;
    return true;

fail:
    failed = true;
    g_img_pipe.pipe = 0;
    qemu_log_mask(LOG_UNIMP, "prospero-vk: stored images cannot stay on the "
                  "host GPU\n");
    return false;
}

static bool store_img_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_KEEP_IMG");
        on = !(e && e[0] == '0');
    }
    return on && pvk_lazy_enabled();
}

/*
 * The host format with the memory layout of `img`'s texels, and how records
 * become them (what rdna_format_pack does); 0 when there is none.
 */
static int store_img_format(const ProsperoImage *img, bool packed,
                            uint32_t *kind)
{
    const RdnaFormat *f = &img->fmt;
    uint32_t b = f->bits[0], i;
    bool same = true;

    if (packed) {
        *kind = img->format == 1u ? IMG_RED8 : IMG_PACKED;
        return img->format == 1u ? PVK_FMT_R8_UNORM
             : img->format == 57u ? PVK_FMT_RGBA8_SNORM
             : PVK_FMT_B10G11R11_UFLOAT;
    }
    for (i = 1; i < f->ncomp; i++) {
        same &= f->bits[i] == b;
    }
    if (f->num == RDNA_NUM_FLOAT && same && b == 32u) {
        *kind = IMG_WORDS;
        return f->ncomp == 1u ? PVK_FMT_R32_SFLOAT
             : f->ncomp == 2u ? 103 /* R32G32_SFLOAT */
             : f->ncomp == 4u ? PVK_FMT_RGBA32_SFLOAT : 0;
    }
    if (f->num == RDNA_NUM_FLOAT && same && b == 16u) {
        *kind = IMG_HALF;
        return f->ncomp == 2u ? PVK_FMT_RG16_SFLOAT
             : f->ncomp == 4u ? PVK_FMT_RGBA16_SFLOAT : 0;
    }
    if (f->num == RDNA_NUM_UINT && same && b == 32u) {
        *kind = IMG_WORDS;
        return f->ncomp == 1u ? 98 /* R32_UINT */
             : f->ncomp == 2u ? 101 /* R32G32_UINT */
             : f->ncomp == 4u ? 107 /* R32G32B32A32_UINT */ : 0;
    }
    if (f->num == RDNA_NUM_SNORM && same && f->ncomp == 4u) {
        *kind = IMG_SNORM;
        return b == 8u ? PVK_FMT_RGBA8_SNORM
             : b == 16u ? PVK_FMT_RGBA16_SNORM : 0;
    }
    if (f->num == RDNA_NUM_UNORM && same && f->ncomp == 4u && b == 16u) {
        *kind = IMG_UNORM;
        return PVK_FMT_RGBA16_UNORM;
    }
    if (f->num == RDNA_NUM_UNORM && f->ncomp == 4u && f->bytes == 4u) {
        *kind = IMG_UNORM;
        if (same && b == 8u) {
            return PVK_FMT_RGBA8_UNORM;
        }
        if (b == 10u && f->bits[1] == 10u && f->bits[2] == 10u &&
            f->bits[3] == 2u) {
            return PVK_FMT_A2BGR10_UNORM;
        }
    }
    return 0;
}

/* What a stage does with a resident image of this format: it samples it. */
static bool store_img_format_ok(const ProsperoImage *img, int format)
{
    /* SAMPLED_IMAGE | SAMPLED_IMAGE_FILTER_LINEAR */
    return format &&
           pvk_format_has(format, img->fmt.num == RDNA_NUM_UINT ? 0x1u
                                                                : 0x1001u);
}

/* The plane of an image that can be resident. */
static bool store_img_plane(const ProsperoImage *img, ProsperoSurfPlane *p)
{
    return img->type == 9u && !img->bc && !img->samples_log2 &&
           !img->base_level && !(img->compressed && img->meta) &&
           prospero_surf_image_plane(img, p);
}

static uint64_t store_img_texels(const PvkStoreImage *e)
{
    return (uint64_t)e->plane.width * e->plane.height;
}

static PvkStoreImage *store_img_find(uint8_t vmid, const ProsperoImage *img,
                                     const ProsperoSurfPlane *p)
{
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        PvkStoreImage *e = &g_img[i];

        if (e->valid && e->vmid == vmid && e->img.format == img->format &&
            e->plane.base == p->base && e->plane.size == p->size &&
            e->plane.width == p->width && e->plane.height == p->height &&
            e->plane.pitch == p->pitch && e->plane.sw_mode == p->sw_mode &&
            e->plane.pbx == p->pbx) {
            return e;
        }
    }
    return NULL;
}

#define PVK_IMG_SAMPLED 64u

static struct {
    uint64_t base;
    uint8_t vmid;
    uint8_t hits;
} g_img_sampled[PVK_IMG_SAMPLED];
static uint32_t g_img_sampled_next;

static void img_sampled_note(uint8_t vmid, uint64_t base)
{
    uint32_t i;

    for (i = 0; i < PVK_IMG_SAMPLED; i++) {
        if (g_img_sampled[i].hits && g_img_sampled[i].vmid == vmid &&
            g_img_sampled[i].base == base) {
            if (g_img_sampled[i].hits < 255u) {
                g_img_sampled[i].hits++;
            }
            return;
        }
    }
    i = g_img_sampled_next++ % PVK_IMG_SAMPLED;
    g_img_sampled[i].vmid = vmid;
    g_img_sampled[i].base = base;
    g_img_sampled[i].hits = 1u;
}

static bool img_sampled_gpu_only(const PvkStoreImage *e)
{
    uint32_t i;

    if (!pvk_lazy_enabled() || !e->plane.sw_mode) {
        return false;
    }
    for (i = 0; i < PVK_IMG_SAMPLED; i++) {
        if (g_img_sampled[i].hits >= 3u && g_img_sampled[i].vmid == e->vmid &&
            g_img_sampled[i].base == e->plane.base) {
            return true;
        }
    }
    return false;
}

static bool store_img_eager(const PvkStoreImage *e)
{
    /* A linear surface is what a CPU reads; a tiled one is for the GPU. */
    if (img_sampled_gpu_only(e)) {
        return false;
    }
    return !e->plane.sw_mode || store_img_texels(e) < pvk_lazy_min();
}

/*
 * Gone from the CPU's hands altogether (gpu_vk_guest.c)? Not a linear one: the
 * CPU writes those as well.
 */
static bool store_img_guest(const PvkStoreImage *e)
{
    return e->plane.sw_mode && pvk_guest_on();
}

bool pvk_img_eager_pending(void)
{
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        if (g_img[i].pending && store_img_eager(&g_img[i])) {
            return true;
        }
    }
    return false;
}

static bool pvk_img_pending_hit(const ProsperoPhysRun *run, int n)
{
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        if (g_img[i].pending &&
            pvk_runs_overlap(g_img[i].run, g_img[i].nruns, run, n)) {
            return true;
        }
    }
    return false;
}

int pvk_img_pending_runs(ProsperoPhysRun *out)
{
    int n = 0;
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        const PvkStoreImage *e = &g_img[i];

        if (e->pending) {
            memcpy(out + n, e->run, e->nruns * sizeof(out[0]));
            n += e->nruns;
        }
    }
    return n;
}

/*
 * The guest wrote the memory of a pending image: what it changed is newer than
 * the host's texels, the rest is older.
 */
/* `before`: the texels memory had; NULL: the plane has them, if anyone. */
static bool store_img_merge(ProsperoGpuCp *cp, PvkStoreImage *e,
                            const uint8_t *host, const uint8_t *before)
{
    size_t bpe = e->plane.bpe, bytes = store_img_texels(e) * bpe, at;
    g_autofree uint8_t *now = g_try_malloc(bytes);
    g_autofree uint8_t *merged = g_try_malloc(bytes);
    ProsperoSurfPlane p = {
        .base = e->plane.base, .width = e->plane.width,
        .height = e->plane.height, .pitch = e->plane.pitch,
        .bpe = e->plane.bpe, .sw_mode = e->plane.sw_mode,
        .pbx = e->plane.pbx, .size = e->plane.size,
    };
    bool ok;

    if (!before && !e->plane.tiled && e->plane.tiled_later) {
        /* What memory had is gone: by pages, as for targets. */
        g_autofree unsigned long *written =
            bitmap_new((e->plane.size >> 12) + 2u);
        const PvkStoreImage *outer = g_img_checking;

        g_img_checking = e;
        ok = prospero_cp_mem_written(cp, e->vmid, e->plane.base, e->plane.size,
                                     &e->plane.watch, written) >= 0;
        g_img_checking = outer;
        e->plane.skip = written;
        ok = ok && prospero_surf_plane_store(cp, e->vmid, &e->plane, host);
        e->plane.skip = NULL;
        return ok;
    }
    if (!before) {
        prospero_surf_plane_shadow_now(&e->plane);
        before = e->plane.linear;
    }
    if (!now || !merged || !before ||
        !prospero_surf_plane_load(cp, e->vmid, &p, NULL, now)) {
        prospero_surf_plane_free(&p);
        return false;
    }
    for (at = 0; at < bytes; at += bpe) {
        memcpy(merged + at,
               memcmp(now + at, before + at, bpe) ? now + at
                                                           : host + at, bpe);
    }
    ok = prospero_surf_plane_store(cp, e->vmid, &p, merged);
    prospero_surf_plane_free(&p);
    return ok;
}

/* 0: nobody wrote the memory; 1: somebody did; -1: it was remapped. */
static int store_img_written(ProsperoGpuCp *cp, const PvkStoreImage *e)
{
    const PvkStoreImage *outer = g_img_checking;
    int st;

    g_img_checking = e;
    st = prospero_cp_mem_written(cp, e->vmid, e->plane.base, e->plane.size,
                                 &e->plane.watch, NULL);
    g_img_checking = outer;
    return st;
}

/* The same for who only reads the image, or goes on with it. */
static int store_img_changed(ProsperoGpuCp *cp, PvkStoreImage *e)
{
    const PvkStoreImage *outer = g_img_checking;
    int st;

    if (e->plane.watch.epoch && e->fast.round) {
        if (!e->pending) {
            if (prospero_cp_mem_unchanged_fast(cp, e->vmid, e->plane.base,
                                               e->plane.size, &e->plane.watch,
                                               &e->fast)) {
                return 0;
            }
        } else if (prospero_cp_mem_unchanged_fast_only(cp, e->vmid,
                                                       e->plane.size,
                                                       &e->plane.watch,
                                                       &e->fast) &&
                   !pvk_other_pending_hit(&e->fast, NULL, e)) {
            return 0;
        }
    }
    g_img_checking = e;
    st = prospero_cp_mem_changed(cp, e->vmid, e->plane.base, e->plane.size,
                                 &e->plane.watch, NULL);
    g_img_checking = outer;
    if (st == 0) {
        if (!e->fast.round) {
            prospero_cp_watch_fast_record(cp, e->vmid, e->plane.base,
                                          e->plane.size, &e->fast);
        }
    } else {
        e->fast.round = 0;
    }
    return st;
}

/* PROSPERO_VK_IMG_TILE=0: the CPU detiles and tiles stored images. */
static bool store_img_gpu_tiles(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_IMG_TILE");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void store_img_log(const PvkStoreImage *e, bool ok)
{
    static unsigned logged;

    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: image write-back fault "
                      "at 0x%" PRIx64 "\n", e->plane.base);
    } else if (logged++ < 256u) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: image 0x%" PRIx64 " %ux%u "
                      "format %u mode %u stored from the host\n",
                      e->plane.base, e->plane.width, e->plane.height,
                      e->img.format, e->plane.sw_mode);
    }
}

/* Put a pending image into guest memory. */
static bool store_img_store(ProsperoGpuCp *cp, PvkStoreImage *e)
{
    int64_t t = prospero_gpu_prof_now();
    size_t bytes = store_img_texels(e) * e->plane.bpe;
    const PvkStoreImage *outer = g_img_checking;
    VkDeviceSize off;
    uint8_t *map;
    bool ok = false;
    int written;

    if (e->storing && !cs_store_finish(e, e->pending)) {
        return false;
    }
    if (!e->pending) {
        return true;
    }
    GPU_FRAME_OWNED(store_span, "image-store", e->frame_owner, e->img.base);
    if (!g_pvk.ready) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: pending image lost with the "
                      "host device\n");
        e->pending = e->valid = false;
        pvk_publish_pending();
        return false;
    }
    /*
     * A queued dispatch over the same memory is newer than the image: its
     * write-back stores the image first, then writes. What the host GPU puts
     * there by itself comes before this anyway.
     */
    pvk_cs_order_runs(e->run, e->nruns);
    if (!e->pending) {
        return true;
    }
    /* First, so the accesses below do not come back here. */
    e->pending = false;
    pvk_publish_pending();
    written = store_img_written(cp, e);
    if (written < 0) {
        static unsigned logged;

        if (logged++ < 32u) {
            ProsperoMemWatch now;
            bool watched = prospero_cp_mem_watch(cp, e->vmid, e->plane.base,
                                                 e->plane.size, &now, NULL);

            qemu_log("prospero-vk: pending image 0x%" PRIx64 "+%" PRIx64
                     " vmid=%u dropped: %s (map %" PRIx64 " to %" PRIx64
                     ", epoch %" PRIu64 ")\n", e->plane.base,
                     (uint64_t)e->plane.size, e->vmid,
                     !e->plane.watch.epoch ? "memory was not watched" :
                     !watched ? "memory cannot be watched" : "memory remapped",
                     e->plane.watch.map, watched ? now.map : 0,
                     e->plane.watch.epoch);
        }
        e->valid = false;
        return true;
    }
    if (!written && store_img_guest(e)) {
        PvkGuestPlane g = { .plane = &e->plane, .linear = e->linear.buf };
        uint64_t value;

        if (buffer_fit(&e->before, ROUND_UP(bytes, 4u))) {
            g.keep = e->before.buf;
        }
        value = g.keep ? pvk_guest_store(cp, e->vmid, &g, 1) : 0;
        if (value) {
            e->kept = true;
            ok = pvk_guest_stored(cp, e->vmid, value, e->run, e->nruns,
                                  g_store_later);
            if (!ok || !e->plane.watch.epoch) {
                e->valid = false;
            }
            store_img_log(e, ok);
            prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
            return ok;
        }
    }
    /* Nothing is lost if this fails: the image stays pending. */
    if (!pvk_cs_settle_runs(e->run, e->nruns) || !pvk_side_begin()) {
        e->pending = true;
        pvk_publish_pending();
        return false;
    }
    g_img_checking = e;
    if (pvk_arena_reserve(2u * bytes + pvk_plane_detile_bytes(&e->plane) +
                          4096u)) {
        VkCommandBuffer cmd = pvk_begin();
        VkBufferCopy c = { 0, 0, bytes }, b = { 0, 0, bytes };
        bool kept = written && e->kept && !e->plane.tiled;
        uint8_t *before = NULL;

        if (!written && store_img_gpu_tiles() &&
            pvk_tile_linear(cmd, &e->plane, e->linear.buf, &off)) {
            ok = pvk_submit_wait() &&
                 prospero_surf_plane_store_tiled(cp, e->vmid, &e->plane,
                                                 g_pvk.arena.map + off);
            /* A merge after this one compares with what memory has now. */
            prospero_surf_plane_shadow_later(&e->plane);
        } else if (pvk_arena_alloc(bytes, &c.dstOffset, &map) &&
                   (!kept || pvk_arena_alloc(bytes, &b.dstOffset, &before))) {
            g_pvk.cmd_copy_buffer(cmd, e->linear.buf, g_pvk.arena.buf, 1, &c);
            if (kept) {
                g_pvk.cmd_copy_buffer(cmd, e->before.buf, g_pvk.arena.buf, 1,
                                      &b);
            }
            ok = pvk_submit_wait() &&
                 (written ? store_img_merge(cp, e, map, before)
                  : prospero_surf_plane_store(cp, e->vmid, &e->plane, map));
        }
    }
    g_img_checking = outer;
    pvk_side_end();
    /* A write by somebody else leaves the watch unusable. */
    if (!ok || written || !e->plane.watch.epoch) {
        e->valid = false;
    }
    store_img_log(e, ok);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
    return ok;
}

static bool store_img_hits(const PvkStoreImage *e, const ProsperoPhysRun *run,
                           int n)
{
    int i, j;

    for (i = 0; i < e->nruns; i++) {
        for (j = 0; j < n; j++) {
            if (e->run[i].lo < run[j].hi && run[j].lo < e->run[i].hi) {
                return true;
            }
        }
    }
    return false;
}

bool pvk_img_sync_runs(ProsperoGpuCp *cp, const ProsperoPhysRun *run, int n)
{
    bool ok = true;
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        PvkStoreImage *e = &g_img[i];

        if (e != g_img_checking && e->pending &&
            (n <= 0 || store_img_hits(e, run, n))) {
            ok &= store_img_store(cp, e);
        }
    }
    return ok;
}

bool pvk_img_store_all(ProsperoGpuCp *cp)
{
    return pvk_img_sync_runs(cp, NULL, 0);
}

bool pvk_img_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };

    return pvk_img_sync_runs(cp, &r, 1);
}

void pvk_img_forget(void)
{
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        g_img[i].valid = g_img[i].pending = false;
    }
    g_img_base_bloom = 0;
    pvk_publish_pending();
}

bool pvk_buf_eager_pending(void)
{
    uint32_t w;

    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            uint32_t i = (w << 6) + ctz64(m);

            m &= m - 1u;
            if (g_res[i].pending && !g_res[i].lazy) {
                return true;
            }
        }
    }
    return false;
}

static bool cs_store_later(ProsperoGpuCp *cp, PvkResBuf *s,
                           PvkStoreImage *e);

/* `later`: queue what can be; it must be stored before the next signal. */
static bool store_eager(ProsperoGpuCp *cp, bool lazy, bool later)
{
    /* Buffers and images over the memory of a target are newer. */
    bool ok = pvk_draw_store_eager(cp, later);
    ProsperoPhysRun batch_runs[256];
    int nbatch_runs = 0;
    uint32_t i, w;

    /* Coalesce exact(true) Hyper-V dirty queries across all pending direct
     * buffers about to be stored into one merged pass. */
    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s->pending && (lazy || !s->lazy) && s->direct &&
                s->nnew > 0 && nbatch_runs + s->nnew <= (int)ARRAY_SIZE(batch_runs)) {
                memcpy(batch_runs + nbatch_runs, s->new_run,
                       (size_t)s->nnew * sizeof(batch_runs[0]));
                nbatch_runs += s->nnew;
            }
        }
    }
    prospero_cp_exact_batch_begin(cp, batch_runs, nbatch_runs);
    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            i = (w << 6) + ctz64(m);
            m &= m - 1u;
            if (g_res[i].pending && (lazy || !g_res[i].lazy) &&
                !(later && !g_res[i].direct &&
                  cs_store_later(cp, &g_res[i], NULL))) {
                g_store_later = later;
                ok &= res_buf_store(cp, &g_res[i]);
                g_store_later = false;
            }
        }
    }
    prospero_cp_exact_batch_end();

    /* The CPU is about to be told: what it may read goes to memory. */
    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        PvkStoreImage *e = &g_img[i];

        if (e->pending && store_img_eager(e)) {
            if (e->chain >= PVK_IMG_CHAIN &&
                ++e->told <= PVK_IMG_CHAIN_FENCES) {
                continue;
            }
            if (pvk_guest_batch_pending()) {
                pvk_guest_batch_flush();
            }
            if (!(later && !store_img_guest(e) &&
                  cs_store_later(cp, NULL, e))) {
                g_store_later = later;
                ok &= store_img_store(cp, e);
                g_store_later = false;
            }
        }
    }
    return ok;
}

bool pvk_buf_store_all(ProsperoGpuCp *cp, bool lazy)
{
    return store_eager(cp, lazy, false);
}

/*
 * Is the image still what memory holds (or newer)? If somebody wrote there, it
 * is stored around those writes and given up.
 */
static bool store_img_current(ProsperoGpuCp *cp, PvkStoreImage *e)
{
    int written = store_img_changed(cp, e);

    if (!written) {
        return true;
    }
    gpu_frame_mark("img-stale", e->plane.base, written < 0, e->plane.watch.epoch,
                   e->pending);
    store_img_store(cp, e);
    e->valid = false;
    return false;
}

bool pvk_hand_over_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_HAND_OVER");
        on = !(e && e[0] == '0');
    }
    return on;
}

/*
 * The pending image that is exactly the plane `geo` of a render target about
 * to be loaded. pvk_img_given() must follow.
 */
bool pvk_img_give(ProsperoGpuCp *cp, uint8_t vmid,
                  const ProsperoSurfPlane *geo, PvkImgGift *g)
{
    uint32_t i;

    memset(g, 0, sizeof(*g));
    if (geo->dcc_base || !pvk_hand_over_enabled()) {
        return false;
    }
    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        PvkStoreImage *e = &g_img[i];

        if (!e->valid || !e->pending || e->vmid != vmid ||
            e->plane.base != geo->base || e->plane.size != geo->size ||
            e->plane.width != geo->width || e->plane.height != geo->height ||
            e->plane.pitch != geo->pitch || e->plane.bpe != geo->bpe ||
            e->plane.sw_mode != geo->sw_mode || e->plane.pbx != geo->pbx) {
            continue;
        }
        /* A queued dispatch over this memory is newer than the image. */
        if (!pvk_cs_order_runs(e->run, e->nruns) || !e->valid || !e->pending) {
            return false;
        }
        if (store_img_changed(cp, e)) {
            return false;
        }
        e->pending = false;
        g->from = e;
        g->buf = e->linear.buf;
        g->plane = e->plane;
        g->frame_owner = e->frame_owner;
        memset(&e->plane, 0, sizeof(e->plane));
        return true;
    }
    return false;
}

void pvk_img_given(PvkImgGift *g, bool taken)
{
    PvkStoreImage *e = g->from;

    if (!e) {
        return;
    }
    if (taken) {
        gpu_frame_mark("img-to-target", g->plane.base, 0, 0, 0);
        e->valid = false;
    } else {
        e->plane = g->plane;
        e->pending = true;
    }
    memset(g, 0, sizeof(*g));
    pvk_publish_pending();
}

static inline uint64_t store_img_bloom_bits(uint64_t base)
{
    uint64_t h = (base >> 8) ^ (base >> 20);

    return (1ULL << (h & 63u)) | (1ULL << ((h >> 6) & 63u));
}

static void store_img_bloom_rebuild(void)
{
    uint64_t m = 0;
    uint32_t i;

    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        if (g_img[i].valid) {
            m |= store_img_bloom_bits(g_img[i].plane.base);
        }
    }
    g_img_base_bloom = m;
}

static void store_img_use(PvkStoreImage *e)
{
    e->used_by = g_pvk.serial;
    e->stamp = ++g_img_stamp;
    g_img_base_bloom |= store_img_bloom_bits(e->plane.base);
}

static bool img_direct_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_IMG_DIRECT");
        on = !(e && e[0] == '0');
    }
    return on;
}

static bool store_img_ensure_image(PvkStoreImage *e)
{
    return pvk_image_create(&e->image, e->plane.width, e->plane.height, 1,
                            e->img_format,
                            PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST |
                            PVK_USAGE_TRANSFER_SRC,
                            PVK_ASPECT_COLOR, NULL);
}

/* Bring the image that stages sample up to date, or `linear` back to it. */
static void store_img_copy(VkCommandBuffer cmd, PvkStoreImage *e, bool back)
{
    VkBufferImageCopy r = {
        .imageSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
        .imageExtent = { e->plane.width, e->plane.height, 1 },
    };

    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);
    if (back) {
        g_pvk.cmd_image_to_buffer(cmd, e->image.img, VK_IMAGE_LAYOUT_GENERAL,
                                  e->linear.buf, 1, &r);
    } else {
        pvk_image_prepare(cmd, &e->image, PVK_ASPECT_COLOR);
        g_pvk.cmd_buffer_to_image(cmd, e->linear.buf, e->image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    }
    pvk_barrier_gpu_only(cmd);
    e->image_old = false;
    if (!back) {
        e->copy_serial = g_pvk.serial;
    }
}

/* Read-only check: will store_img_view() serve `img` without arena staging? */
static bool store_img_view_hits(ProsperoGpuCp *cp, uint8_t vmid,
                                const ProsperoImage *img)
{
    ProsperoImage level = *img;
    ProsperoSurfPlane p;
    PvkStoreImage *e;
    uint32_t i;

    if (img->levels > 1u && img->base_level == img->last_level) {
        if (!prospero_surf_store_level(&level)) {
            return false;
        }
        img = &level;
    }
    if ((g_img_base_bloom & store_img_bloom_bits(img->base)) !=
        store_img_bloom_bits(img->base)) {
        return false;
    }
    if (!store_img_enabled() || !store_img_plane(img, &p)) {
        return false;
    }
    e = store_img_find(vmid, img, &p);
    if (!e || store_img_changed(cp, e) != 0) {
        return false;
    }
    for (i = 0; i < 4u; i++) {
        uint8_t sel = img->dst_sel[i] & 7u;

        if (sel >= 4u && sel - 4u >= img->fmt.ncomp && sel != 7u) {
            return false;
        }
    }
    return true;
}

/* A view of the resident image that holds what `img` reads, or 0. */
static VkImageView store_img_view(ProsperoGpuCp *cp, uint8_t vmid,
                                  VkCommandBuffer cmd,
                                  const ProsperoImage *img, bool *owned)
{
    ProsperoImage level = *img;
    uint8_t swz[4];
    ProsperoSurfPlane p;
    PvkStoreImage *e;
    VkImageView view = 0;
    uint32_t i;

    *owned = false;
    /* One level of a chain: what a store to that level left. */
    if (img->levels > 1u && img->base_level == img->last_level) {
        if (!prospero_surf_store_level(&level)) {
            return 0;
        }
        img = &level;
    }
    if ((g_img_base_bloom & store_img_bloom_bits(img->base)) !=
        store_img_bloom_bits(img->base)) {
        return 0;
    }
    if (!store_img_enabled() || !store_img_plane(img, &p)) {
        return 0;
    }
    e = store_img_find(vmid, img, &p);
    if (!e || !store_img_current(cp, e)) {
        return 0;
    }
    /* DST_SEL onto the image's channels, which are those of memory. */
    for (i = 0; i < 4u; i++) {
        uint8_t sel = img->dst_sel[i] & 7u;

        if (sel >= 4u && sel - 4u < img->fmt.ncomp) {
            swz[i] = 3u + (sel - 4u);                   /* R + channel */
        } else if (sel == 1u || sel == 7u) {
            swz[i] = 2u;                                /* ONE */
        } else if (sel >= 4u) {
            return 0;
        } else {
            swz[i] = 1u;                                /* ZERO */
        }
    }
    if (!store_img_ensure_image(e)) {
        return 0;
    }
    view = pvk_image_view_for(&e->image, swz, PVK_ASPECT_COLOR, owned);
    if (!view) {
        return 0;
    }
    if (e->image_old) {
        store_img_copy(cmd, e, false);
    }
    if (e->plane.sw_mode && !e->sampled_this_write &&
        store_img_texels(e) < pvk_lazy_min()) {
        e->sampled_this_write = true;
        img_sampled_note(e->vmid, e->plane.base);
    }
    store_img_use(e);
    return view;
}

/*
 * The resident image a dispatch stores to through buffer `buf`, loading it
 * through `cmd` when needed. NULL: write the records back.
 */
static PvkStoreImage *store_img_acquire(ProsperoGpuCp *cp, uint8_t vmid,
                                        VkCommandBuffer cmd,
                                        const PvkStageBuffer *buf,
                                        bool full_write)
{
    ProsperoSurfPlane geo;
    ProsperoPhysRun run[PVK_STORE_RUNS];
    g_auto(ProsperoSurfWalkInfo) walk = { 0 };
    VkBuffer from = g_pvk.arena.buf;
    PvkDetileJob job;
    PvkStoreImage *e = NULL;
    VkDeviceSize off;
    uint64_t texels, bytes;
    uint32_t kind, i;
    uint8_t *map;
    int format, nruns;

    format = store_img_format(&buf->img, buf->packed, &kind);
    if (!store_img_enabled() || !store_img_format_ok(&buf->img, format) ||
        !store_img_plane(&buf->img, &geo) || !store_img_pipeline()) {
        return NULL;
    }
    texels = (uint64_t)geo.width * geo.height;
    bytes = ROUND_UP(texels * geo.bpe, 4u);     /* the shader writes dwords */
    nruns = prospero_cp_phys_runs(cp, vmid, geo.base, geo.size, run,
                                  PVK_STORE_RUNS);
    if (texels > PVK_MAX_PACKED || nruns <= 0) {
        return NULL;
    }
    e = store_img_find(vmid, &buf->img, &geo);
    if (e) {
        store_img_use(e);
        if (full_write && geo.width == buf->img.width &&
            geo.height == buf->img.height && store_img_gpu_tiles() &&
            store_img_guest(e) && !e->storing) {
            /*
             * This dispatch unconditionally overwrites every pixel of `e`:
             * if memory changed underneath (e.g. transient pool alias), drop
             * dead pending pixels instead of writing them back to RAM.
             */
            if (store_img_changed(cp, e) == 0) {
                return e;
            }
            if (e->pending) {
                pvk_cs_order_runs(e->run, e->nruns);
                e->pending = false;
                pvk_publish_pending();
            }
            e->valid = false;
        } else if (store_img_current(cp, e)) {
            return e;
        }
    } else {
        gpu_frame_mark("img-none", geo.base, geo.width, geo.height, geo.bpe);
        /* Never one this dispatch's descriptors point at. */
        for (i = 0; i < PVK_STORE_IMAGES; i++) {
            PvkStoreImage *o = &g_img[i];

            if (o->used_by == g_pvk.serial) {
                continue;
            }
            if (!o->valid && !o->pending) {
                e = o;
                break;
            }
            if (!e || o->stamp < e->stamp) {
                e = o;
            }
        }
        if (!e) {
            return NULL;
        }
    }
    if (!store_img_store(cp, e)) {
        return NULL;
    }
    e->valid = e->image_old = false;
    e->fast.round = 0;
    store_img_bloom_rebuild();
    e->chain = e->told = 0;
    e->sampled_this_write = false;
    e->img_format = format;
    if (e->image.img &&
        (e->image.w != geo.width || e->image.h != geo.height ||
         e->image.format != format)) {
        pvk_image_destroy(&e->image);
    }
    if (!buffer_fit(&e->linear, bytes)) {
        return NULL;
    }
    prospero_surf_plane_free(&e->plane);
    e->plane = geo;
    e->kept = false;
    if (pvk_rt_give(cp, vmid, cmd, &geo, e->linear.buf, &e->plane,
                    &e->pending)) {
        gpu_frame_mark("target-to-img", geo.base, geo.width, geo.height,
                       geo.bpe);
        if (!e->pending && !e->plane.tiled && buffer_fit(&e->before, bytes)) {
            VkBufferCopy c = { 0, 0, bytes };

            pvk_barrier(cmd, PVK_STAGE_TRANSFER | PVK_STAGE_COMPUTE,
                        PVK_STAGE_TRANSFER,
                        PVK_ACCESS_TRANSFER_WRITE | PVK_ACCESS_SHADER_WRITE,
                        PVK_ACCESS_TRANSFER_READ);
            g_pvk.cmd_copy_buffer(cmd, e->linear.buf, e->before.buf, 1, &c);
            e->kept = true;
        }
        pvk_barrier(cmd, PVK_STAGE_TRANSFER | PVK_STAGE_COMPUTE,
                    PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_ACCESS_TRANSFER_WRITE | PVK_ACCESS_SHADER_WRITE,
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                    PVK_ACCESS_TRANSFER_READ);
        e->valid = true;
        e->image_old = true;
        e->vmid = vmid;
        e->img = buf->img;
        e->nruns = nruns;
        memcpy(e->run, run, nruns * sizeof(run[0]));
        store_img_use(e);
        pvk_publish_pending();
        return e;
    }
    if (full_write && geo.width == buf->img.width &&
        geo.height == buf->img.height && store_img_gpu_tiles() &&
        store_img_guest(e) && pvk_guest_fetch(cp, vmid, &e->plane, NULL) &&
        e->plane.watch.epoch) {
        gpu_frame_mark("img-skip-load", geo.base, geo.width, geo.height,
                       geo.bpe);
        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_COMPUTE,
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_SHADER_WRITE);
        e->valid = true;
        e->image_old = true;
        e->vmid = vmid;
        e->img = buf->img;
        e->nruns = nruns;
        memcpy(e->run, run, nruns * sizeof(run[0]));
        store_img_use(e);
        return e;
    }
    gpu_frame_mark("img-load", geo.base, geo.width, geo.height, geo.bpe);
    if (!(store_img_gpu_tiles() && store_img_guest(e) &&
          buffer_fit(&e->before, bytes) &&
          pvk_guest_fetch(cp, vmid, &e->plane, NULL)) &&
        (!prospero_surf_plane_fetch(cp, vmid, &e->plane, NULL) ||
         !e->plane.watch.epoch)) {
        return NULL;
    }
    if (store_img_gpu_tiles() &&
        pvk_plane_detile_job(&e->plane, false, &walk, &job) &&
        (job.guest = e->plane.tiled ? NULL : &e->plane, true) &&
        pvk_detile_possible(&job) && pvk_detile_stage(&job, &map)) {
        if (e->plane.tiled) {
            memcpy(map, e->plane.tiled, e->plane.size);
            prospero_surf_plane_shadow_later(&e->plane);
        } else {
            job.cp = cp;
            job.vmid = vmid;
        }
        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_TRANSFER_READ);
        from = pvk_detile_record(cmd, &job);
        off = job.out_off;
    } else {
        if (!pvk_arena_alloc(bytes, &off, &map) ||
            !prospero_surf_plane_tiled_now(cp, vmid, &e->plane)) {
            return NULL;
        }
        prospero_surf_plane_detile(&e->plane, map);
        if (!e->plane.linear) {
            return NULL;
        }
    }
    {
        VkBufferCopy c = { off, 0, bytes };

        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        g_pvk.cmd_copy_buffer(cmd, from, e->linear.buf, 1, &c);
        if (!e->plane.tiled) {
            g_pvk.cmd_copy_buffer(cmd, from, e->before.buf, 1, &c);
            e->kept = true;
        }
        pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                    PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                    PVK_ACCESS_TRANSFER_READ);
    }
    e->valid = true;
    e->image_old = true;
    e->vmid = vmid;
    e->img = buf->img;
    e->nruns = nruns;
    memcpy(e->run, run, nruns * sizeof(run[0]));
    store_img_use(e);
    return e;
}

/* Can a dispatch write the texels of `buf` straight into its image? */
static bool store_img_direct(const PvkStageBuffer *buf)
{
    uint32_t kind;

    if (!img_direct_enabled() ||
        !store_img_format(&buf->img, buf->packed, &kind)) {
        return false;
    }
    return kind == IMG_PACKED ||
           (kind == IMG_WORDS && buf->img.fmt.ncomp == 1u &&
            buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] != 4u &&
            buf->img.dst_sel[2] != 4u && buf->img.dst_sel[3] != 4u);
}

static bool store_img_direct_ext(const PvkStageBuffer *buf,
                                 uint32_t *flags_out)
{
    uint32_t kind;
    int fmt;

    if (!img_direct_enabled() || buf->packed) {
        return false;
    }
    fmt = store_img_format(&buf->img, false, &kind);
    if (!fmt) {
        return false;
    }
    if (fmt == PVK_FMT_RGBA8_UNORM &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u &&
        buf->img.dst_sel[2] == 6u && buf->img.dst_sel[3] == 7u) {
        if (flags_out) {
            *flags_out = RDNA_SPIRV_IMAGE_DIRECT | RDNA_SPIRV_IMAGE_RED;
        }
        return true;
    }
    if (fmt == PVK_FMT_RG16_SFLOAT &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u) {
        if (flags_out) {
            *flags_out = RDNA_SPIRV_IMAGE_DIRECT | RDNA_SPIRV_IMAGE_RED |
                         RDNA_SPIRV_IMAGE_SNORM8;
        }
        return true;
    }
    if (fmt == PVK_FMT_A2BGR10_UNORM &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u &&
        buf->img.dst_sel[2] == 6u && buf->img.dst_sel[3] == 7u) {
        if (flags_out) {
            *flags_out = RDNA_SPIRV_IMAGE_DIRECT | RDNA_SPIRV_IMAGE_RED |
                         RDNA_SPIRV_IMAGE_PACKED;
        }
        return true;
    }
    if (fmt == PVK_FMT_RGBA8_SNORM &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u &&
        buf->img.dst_sel[2] == 6u && buf->img.dst_sel[3] == 7u) {
        if (flags_out) {
            *flags_out = RDNA_SPIRV_IMAGE_DIRECT | RDNA_SPIRV_IMAGE_RED |
                         RDNA_SPIRV_IMAGE_PACKED | RDNA_SPIRV_IMAGE_SNORM8;
        }
        return true;
    }
    return false;
}

static bool store_img_direct_byte(const PvkStageBuffer *buf)
{
    return g_pvk.has_8bit_storage && img_direct_enabled() && buf->packed &&
           buf->img.format == 1u && buf->img.dst_sel[0] == 4u &&
           buf->img.dst_sel[1] != 4u && buf->img.dst_sel[2] != 4u &&
           buf->img.dst_sel[3] != 4u;
}

static bool store_img_direct2(const PvkStageBuffer *buf, uint32_t *kind_out)
{
    uint32_t kind;
    const RdnaFormat *f = &buf->img.fmt;

    if (!img_direct_enabled() ||
        !store_img_format(&buf->img, buf->packed, &kind)) {
        return false;
    }
    if ((kind == IMG_HALF || kind == IMG_SNORM || kind == IMG_UNORM) &&
        f->ncomp == 4u && f->bytes == 8u &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u &&
        buf->img.dst_sel[2] == 6u && buf->img.dst_sel[3] == 7u) {
        if (kind_out) {
            *kind_out = kind;
        }
        return true;
    }
    if (kind == IMG_WORDS && f->ncomp == 2u && f->bytes == 8u &&
        buf->img.dst_sel[0] == 4u && buf->img.dst_sel[1] == 5u) {
        if (kind_out) {
            *kind_out = kind;
        }
        return true;
    }
    return false;
}

/* Give the images back what they held before a dispatch that failed. */
static void store_img_undo(VkCommandBuffer cmd, const PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].store && s->buf[i].direct &&
            s->buf[i].store->image.img) {
            store_img_copy(cmd, s->buf[i].store, true);
        }
    }
}

static bool stage_has_records(const PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].store && !s->buf[i].direct) {
            return true;
        }
    }
    return false;
}

static bool stage_stores_resident(const PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].store) {
            return true;
        }
    }
    return false;
}

/*
 * Record, after the dispatch: its records (in `records`, at the stage's arena
 * offsets) into the resident images.
 */
static void store_img_resolve(VkCommandBuffer cmd, const PvkStage *s,
                              VkBuffer records)
{
    VkDescriptorSet *sets = g_img_pipe.sets +
                            g_ring.cur * RDNA_SPIRV_MAX_BUFFERS;
    uint32_t i, k, n = 0, groups;

    pvk_batch_end_pass();
    if (!g_side_open && g_batch.open) {
        g_batch.used_img_pipe = true;
    }
    pvk_barrier_compute_to_compute(cmd);
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_img_pipe.pipe);
    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkStageBuffer *b = &s->buf[i];
        const PvkStoreImage *e = b->store;
        /* count, record dwords, texel dwords, kind, from[4], bits[4] */
        uint32_t par[12] = { 0 };
        VkDescriptorBufferInfo info[3];
        VkWriteDescriptorSet w[3];
        VkDeviceSize off;
        uint8_t *map;

        if (!e || b->direct || !pvk_arena_alloc(sizeof(par), &off, &map)) {
            assert(!e || b->direct);    /* pvk_stage_arena_bytes() */
            continue;
        }
        par[0] = store_img_texels(e);
        par[1] = b->packed ? RDNA_SPIRV_IMAGE_PACKED_DWORDS
                           : RDNA_SPIRV_STORE_RECORD_DWORDS;
        par[2] = e->plane.bpe / 4u;
        store_img_format(&b->img, b->packed, &par[3]);
        for (k = 0; k < 4u; k++) {
            par[4 + k] = 4u;
            par[8 + k] = k < b->img.fmt.ncomp ? b->img.fmt.bits[k] : 0u;
        }
        for (k = 0; k < 4u; k++) {
            uint32_t sel = b->img.dst_sel[k] & 7u;

            if (sel >= 4u) {
                par[4 + sel - 4u] = k;
            }
        }
        memcpy(map, par, sizeof(par));
        info[0] = (VkDescriptorBufferInfo){ g_pvk.arena.buf, off,
                                            sizeof(par) };
        info[1] = (VkDescriptorBufferInfo){ records, b->offset, b->bytes };
        info[2] = (VkDescriptorBufferInfo){ e->linear.buf, 0,
                                            ROUND_UP(store_img_texels(e) *
                                                     e->plane.bpe, 4u) };
        for (k = 0; k < 3u; k++) {
            w[k] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = sets[n],
                .dstBinding = k ? RDNA_SPIRV_BIND_BUFFER + k - 1u
                                : RDNA_SPIRV_BIND_UBO,
                .descriptorCount = 1,
                .descriptorType = k ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                    : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .pBufferInfo = &info[k],
            };
        }
        g_pvk.update_sets(g_pvk.dev, 3, w, 0, NULL);
        g_pvk.cmd_bind_sets(cmd, 1, g_pvk.pipeline_layout, 0, 1,
                            &sets[n], 0, NULL);
        groups = DIV_ROUND_UP(par[0], par[3] == IMG_RED8 ? 256u : 64u);
        if (groups <= 65535u) {
            pvk_checkpoint(cmd, PVK_AT_RECORDS);
            g_pvk.cmd_dispatch(cmd, groups, 1, 1);
        } else {
            pvk_checkpoint(cmd, PVK_AT_RECORDS);
            g_pvk.cmd_dispatch(cmd, 32768, DIV_ROUND_UP(groups, 32768u), 1);
        }
        n++;
    }
    pvk_barrier(cmd, PVK_STAGE_COMPUTE,
                PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                PVK_ACCESS_SHADER_WRITE,
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                PVK_ACCESS_TRANSFER_READ);
}

/* The dispatch ran: its resident images are now newer than memory. */
static void store_img_dispatched(const PvkStage *s)
{
    uint32_t i, k;

    for (i = 0; i < s->spv.nbuffers; i++) {
        PvkStoreImage *e = s->buf[i].store;

        if (e) {
            bool in_place = false;

            for (k = 0; k < s->spv.nimages; k++) {
                in_place |= s->image[k].img.base == e->plane.base;
            }
            e->chain = in_place ? e->chain + 1u : 0;
            e->told = 0;
            e->sampled_this_write = false;
            e->image_old = true;
            e->frame_owner = gpu_frame_owner();
            e->pending = true;
        }
    }
    if (stage_stores_resident(s)) {
        pvk_publish_pending();
    }
}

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

/*
 * perf-max: what draws read, kept on the host GPU: large raw buffers, and
 * vertex buffers as shaders read them, four dwords a record. RE3's menus draw from one buffer of its whole interface, 10 ms
 * to convert, up to fifteen times a frame; its scenes draw from buffers of
 * many models, 9 to 15 ms a draw just to copy up what was converted before.
 * Under backend_lock. PROSPERO_VK_VTX_KEEP=0 converts for every draw.
 */
#define VTX_CACHE     192u
#define VTX_CACHE_MIN 1024u             /* records */
#define VTX_RAW_MIN   (16u * KiB)
#define VTX_CACHE_BYTES (512u * MiB)    /* all of them */

typedef struct VtxKey {
    uint64_t base, span;
    uint32_t vmid, stride, offset, records;
    uint32_t bytes, ncomp, num, bits[4], dst_sel;
} VtxKey;

struct PvkVtxCopy {
    VtxKey key;
    RdnaFormat fmt;                     /* of one with records */
    ProsperoMemWatch watch;             /* taken before the memory was read */
    ProsperoWatchFast fast;
    PvkBuffer dev;
    bool valid;
    bool pinned;                        /* the draw being prepared binds it */
    bool in_ht;
    /* While pinned: these pages of the memory are newer. */
    unsigned long *stale;
    uint64_t npages, nstale;
    uint64_t stamp;
    uint64_t uploaded_serial;
};

#define PVK_VTX_HASH 1024u      /* power of 2, <= 19% load for 192 slots */
static PvkVtxCopy g_vtx[VTX_CACHE];
static int16_t g_vtx_ht[PVK_VTX_HASH];
static bool g_vtx_ht_ready;
static uint64_t g_vtx_clock, g_vtx_bytes;

static inline uint32_t vtx_hash(const VtxKey *k)
{
    uint64_t h = (k->base >> 4) * 0x9e3779b97f4a7c15ULL ^
                 k->span * 0xc2b2ae3d27d4eb4fULL ^
                 (((uint64_t)k->offset << 32) | k->vmid) * 0x94d049bb133111ebULL ^
                 (((uint64_t)k->records << 32) | k->stride) * 0x517cc1b727220a95ULL;
    return (uint32_t)((h ^ (h >> 32)) & (PVK_VTX_HASH - 1u));
}

static void vtx_ht_init(void)
{
    if (!g_vtx_ht_ready) {
        memset(g_vtx_ht, -1, sizeof(g_vtx_ht));
        g_vtx_ht_ready = true;
    }
}

static void vtx_ht_clear(void)
{
    memset(g_vtx_ht, -1, sizeof(g_vtx_ht));
    g_vtx_ht_ready = true;
    for (uint32_t i = 0; i < VTX_CACHE; i++) {
        g_vtx[i].in_ht = false;
    }
}

static void vtx_ht_remove(PvkVtxCopy *v)
{
    int16_t slot = (int16_t)(v - g_vtx);
    uint32_t mask = PVK_VTX_HASH - 1u;
    uint32_t pos, hole, cur;

    if (!v->in_ht || !g_vtx_ht_ready) {
        v->in_ht = false;
        return;
    }
    pos = vtx_hash(&v->key);
    while (g_vtx_ht[pos] >= 0 && g_vtx_ht[pos] != slot) {
        pos = (pos + 1u) & mask;
    }
    if (g_vtx_ht[pos] == slot) {
        hole = pos;
        for (cur = (hole + 1u) & mask; g_vtx_ht[cur] >= 0;
             cur = (cur + 1u) & mask) {
            int16_t idx = g_vtx_ht[cur];
            uint32_t home = vtx_hash(&g_vtx[idx].key);

            if (((hole - home) & mask) < ((cur - home) & mask)) {
                g_vtx_ht[hole] = idx;
                hole = cur;
            }
        }
        g_vtx_ht[hole] = -1;
    }
    v->in_ht = false;
}

static void vtx_ht_insert(PvkVtxCopy *v)
{
    int16_t slot = (int16_t)(v - g_vtx);
    uint32_t pos;

    vtx_ht_init();
    if (v->in_ht) {
        vtx_ht_remove(v);
    }
    pos = vtx_hash(&v->key);
    while (g_vtx_ht[pos] >= 0) {
        pos = (pos + 1u) & (PVK_VTX_HASH - 1u);
    }
    g_vtx_ht[pos] = slot;
    v->in_ht = true;
}

static PvkVtxCopy *vtx_ht_find(const VtxKey *key)
{
    uint32_t pos;

    if (!g_vtx_ht_ready) {
        return NULL;
    }
    pos = vtx_hash(key);
    for (; g_vtx_ht[pos] >= 0; pos = (pos + 1u) & (PVK_VTX_HASH - 1u)) {
        PvkVtxCopy *v = &g_vtx[g_vtx_ht[pos]];

        if ((v->valid || v->stale) && !memcmp(&v->key, key, sizeof(*key))) {
            return v;
        }
    }
    return NULL;
}
static bool vtx_keep_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_VTX_KEEP");
        on = !(e && e[0] == '0');
    }
    return on && prospero_dirty_ops;
}

typedef struct VtxRows {
    const PvkStageBuffer *buf;
    const uint8_t *raw;
    uint8_t *out;
    uint32_t offset;
    RdnaRows rows;
} VtxRows;

#define VTX_PIECE 4096u                 /* records */

static void vertex_rows(void *opaque, uint32_t from, uint32_t to)
{
    const VtxRows *v = opaque;
    const PvkStageBuffer *buf = v->buf;
    uint32_t end = MIN((uint64_t)to * VTX_PIECE, buf->size_word);
    uint32_t r = from * VTX_PIECE, in = r;
    uint64_t need = (uint64_t)v->offset + buf->fmt.bytes;

    /* Those that lie in the buffer; the rest are zeros. */
    if (need <= buf->span) {
        in = !buf->stride ? end
             : MIN(end, (buf->span - need) / buf->stride + 1u);
        in = MAX(in, r);
    }
    rdna_format_unpack_rows(&v->rows,
                            v->raw + (uint64_t)r * buf->stride + v->offset,
                            buf->stride, in - r, v->out + (size_t)r * 16u);
    memset(v->out + (size_t)in * 16u, 0, (size_t)(end - in) * 16u);
}

/*
 * perf-max: the bytes of a vertex buffer, kept for the next attribute that lies
 * between them: 24 of RE3 each copied the same 2.6 MiB, into new memory (run
 * 486). Whole pages, as the attributes start at different bytes. Valid until
 * the next call. Under backend_lock.
 */
static const uint8_t *vertex_raw(ProsperoGpuCp *cp, uint8_t vmid,
                                 uint64_t base, uint64_t span)
{
    static struct {
        uint8_t *mem;
        uint64_t cap, base, len;
        uint8_t vmid;
        ProsperoMemWatch watch;
    } g;
    uint64_t from = base & ~4095ULL, len = base - from + span;

    if (g.watch.epoch && g.vmid == vmid && g.base == from && len <= g.len &&
        prospero_cp_mem_unchanged(cp, vmid, g.base, g.len, &g.watch)) {
        return g.mem + (base - from);
    }
    g.watch.epoch = 0;
    if (g.cap < len || g.cap / 16u > MAX(len, 4u * MiB)) {
        g_free(g.mem);
        g.mem = g_try_malloc(len);
        g.cap = g.mem ? len : 0;
        if (!g.mem) {
            return NULL;
        }
    }
    g.vmid = vmid;
    g.base = from;
    g.len = len;
    /* Before they are read: what is written from here on is found by it. */
    if (!prospero_cp_mem_watch(cp, vmid, from, len, &g.watch, NULL)) {
        g.watch.epoch = 0;
    }
    if (!prospero_cp_mem_rw(cp, vmid, from, g.mem, (unsigned)len, false)) {
        g.watch.epoch = 0;
        return NULL;
    }
    return g.mem + (base - from);
}

static const char *vertex_convert(ProsperoGpuCp *cp, uint8_t vmid,
                                  const PvkStageBuffer *buf, uint32_t offset,
                                  uint8_t *out)
{
    const uint8_t *raw = vertex_raw(cp, vmid, buf->base, buf->span);
    VtxRows v = { .buf = buf, .raw = raw, .out = out, .offset = offset };

    if (!raw) {
        return "vertex buffer read failed";
    }
    rdna_format_rows(&v.rows, &buf->fmt, buf->dst_sel);
    prospero_surf_parallel(DIV_ROUND_UP(buf->size_word, VTX_PIECE),
                           buf->size_word, vertex_rows, &v);
    return NULL;
}

static bool vtx_key(const RdnaSpirvBuffer *b, const PvkStageBuffer *buf,
                    uint8_t vmid, VtxKey *key)
{
    uint32_t i;

    if (!vtx_keep_enabled() || !g_vtx_draw) {
        return false;
    }
    memset(key, 0, sizeof(*key));
    key->base = buf->base;
    key->span = buf->span;
    key->vmid = vmid;
    if (!b->typed) {
        key->bytes = buf->bytes;
        return !b->raw_ptr && !b->written && buf->span >= VTX_RAW_MIN;
    }
    if (b->typed_store || !buf->span || buf->size_word < VTX_CACHE_MIN) {
        return false;
    }
    key->stride = buf->stride;
    key->offset = b->offset;
    key->records = buf->size_word;
    key->bytes = buf->fmt.bytes;
    key->ncomp = buf->fmt.ncomp;
    key->num = buf->fmt.num;
    key->dst_sel = ldl_le_p(buf->dst_sel);
    for (i = 0; i < 4u; i++) {
        key->bits[i] = buf->fmt.bits[i];
    }
    return true;
}

static uint16_t g_vtx_pinned[VTX_CACHE];
static uint32_t g_vtx_pinned_n;
static uint16_t g_page_pinned[PVK_LEARNED];
static uint32_t g_page_pinned_n;

static void vtx_pin(PvkVtxCopy *v)
{
    if (!v->pinned) {
        v->pinned = true;
        if (g_vtx_pinned_n < VTX_CACHE) {
            g_vtx_pinned[g_vtx_pinned_n++] = (uint16_t)(v - g_vtx);
        }
    }
}

static void page_pin(const PvkLearned *l, PvkPageCopy *c)
{
    if (!c->pinned) {
        c->pinned = true;
        if (g_page_pinned_n < PVK_LEARNED) {
            g_page_pinned[g_page_pinned_n++] = (uint16_t)(l - g_learned);
        }
    }
}

void pvk_vtx_unpin(bool draw)
{
    uint32_t i;

    g_vtx_draw = draw;
    for (i = 0; i < g_vtx_pinned_n; i++) {
        PvkVtxCopy *v = &g_vtx[g_vtx_pinned[i]];

        v->pinned = false;
        g_clear_pointer(&v->stale, g_free);
    }
    g_vtx_pinned_n = 0;
    for (i = 0; i < g_page_pinned_n; i++) {
        PvkPageCopy *c = g_learned[g_page_pinned[i]].copy;

        if (c) {
            c->pinned = false;
        }
    }
    g_page_pinned_n = 0;
}

/* Forget them all, as after the loss of the device. */
static void vtx_forget(void)
{
    uint32_t i;

    for (i = 0; i < VTX_CACHE; i++) {
        g_vtx[i].valid = g_vtx[i].pinned = false;
        g_vtx[i].fast.round = 0;
        g_clear_pointer(&g_vtx[i].stale, g_free);
    }
    g_vtx_pinned_n = 0;
    vtx_ht_clear();
    for (i = 0; i < ARRAY_SIZE(g_learned); i++) {
        page_copy_forget(g_learned[i].copy);
    }
    g_page_pinned_n = 0;
}

/*
 * perf-max: a copy in memory that was written since it was made: which pages?
 * RE3 fills one of 24 MiB anew each frame, a part of it, and draws from it; and
 * one of 2.6 MiB that 24 attributes lie in, 62 MiB to convert (run 486).
 * It is not valid until vtx_update(). PROSPERO_VK_VTX_PARTS=0: all of it.
 */
static bool vtx_stale(ProsperoGpuCp *cp, uint8_t vmid, PvkVtxCopy *v)
{
    static int on = -1;
    uint64_t pages = ((v->key.base & 4095u) + v->key.span + 4095u) >> 12;
    ProsperoMemWatch now;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_VTX_PARTS"), "0") != 0;
    }
    if (!on || (v->key.records && !v->key.stride) || pages < 16u ||
        !prospero_cp_mem_watch(cp, vmid, v->key.base, v->key.span, &now,
                               NULL)) {
        return false;
    }
    v->stale = bitmap_new(pages);
    if (prospero_cp_mem_changed(cp, vmid, v->key.base, v->key.span, &v->watch,
                                v->stale) < 0) {
        g_clear_pointer(&v->stale, g_free);
        return false;
    }
    v->npages = pages;
    v->nstale = bitmap_count_one(v->stale, pages);
    if (v->key.records && v->nstale > pages / 2u) {
        gpu_frame_mark("vtx-most", v->key.base, v->key.span, v->nstale, pages);
        g_clear_pointer(&v->stale, g_free);     /* by several threads, then */
        return false;
    }
    v->watch = now;
    v->fast.round = 0;
    v->valid = false;
    return true;
}

static VkDeviceSize vtx_stale_bytes(const PvkVtxCopy *v)
{
    /* As runs: at most every other page starts one. */
    return !v->stale ? 0
           : v->nstale * (v->key.records
                          ? (4112u / v->key.stride + 3u) * 16u : 4096u) +
             MIN(v->nstale, v->npages / 2u + 1u) * PVK_ALIGN;
}

/* Convert the records that touch bytes [from, to) of the memory. */
static const char *vtx_update_rows(ProsperoGpuCp *cp, uint8_t vmid,
                                   VkCommandBuffer cmd, PvkVtxCopy *v,
                                   const RdnaRows *rows, uint64_t from,
                                   uint64_t to)
{
    const VtxKey *k = &v->key;
    uint64_t need = (uint64_t)k->offset + k->bytes;
    /* Those behind the end are zeros, whatever memory holds. */
    uint64_t end = need > k->span ? 0
                   : MIN(k->records, (k->span - need) / k->stride + 1u);
    uint64_t first = from < need ? 0 : (from - need) / k->stride + 1u;
    g_autofree uint8_t *raw = NULL;
    VkBufferCopy c = { .dstOffset = first * 16u };
    uint64_t bytes;
    uint8_t *map;

    end = to <= k->offset ? 0
          : MIN(end, DIV_ROUND_UP(to - k->offset, k->stride));
    if (first >= end) {
        return NULL;
    }
    c.size = (end - first) * 16u;
    bytes = (end - first - 1u) * k->stride + k->bytes;
    raw = g_try_malloc(bytes);
    if (!pvk_arena_alloc(c.size, &c.srcOffset, &map)) {
        return "arena exhausted";
    }
    if (!raw || !prospero_cp_mem_rw(cp, vmid, k->base + first * k->stride +
                                    k->offset, raw, (unsigned)bytes, false)) {
        return "vertex buffer read failed";
    }
    rdna_format_unpack_rows(rows, raw, k->stride, (uint32_t)(end - first), map);
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, v->dev.buf, 1, &c);
    return NULL;
}

static const char *vtx_update(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, PvkVtxCopy *v)
{
    uint64_t skew = v->key.base & 4095u, page, end;
    ProsperoPhysRun run[PVK_GUEST_RUNS];
    const char *why = NULL;
    bool direct = false;
    RdnaRows rows;
    int n;

    if (!v->stale) {
        return NULL;
    }
    if (v->key.records) {
        uint8_t sel[4];

        stl_he_p(sel, v->key.dst_sel);
        rdna_format_rows(&rows, &v->fmt, sel);
    }
    n = v->nstale < 64u || v->key.records ? 0
        : prospero_cp_phys_runs(cp, vmid, v->key.base, v->key.span, run,
                                PVK_GUEST_RUNS);
    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);          /* after draws that read the old one */
    if (n > 0 && !(v->key.base & 3u) &&
        pvk_guest_buffer_ok(run, n, v->key.span)) {
        direct = pvk_guest_buffer_load(cmd, run, n, v->key.span, v->dev.buf, 0);
        if (!direct) {
            why = "guest buffer was unmapped while it was loaded";
        }
    }
    for (page = find_first_bit(v->stale, v->npages);
         !why && !direct && page < v->npages;
         page = find_next_bit(v->stale, v->npages, end)) {
        uint64_t from = page ? (page << 12) - skew : 0, len;
        VkBufferCopy c = { .dstOffset = from };
        uint8_t *map;

        end = find_next_zero_bit(v->stale, v->npages, page);
        len = MIN((end << 12) - skew, v->key.span) - from;
        c.size = len;
        if (v->key.records) {
            why = vtx_update_rows(cp, vmid, cmd, v, &rows, from, from + len);
        } else if (!pvk_arena_alloc(len, &c.srcOffset, &map)) {
            why = "arena exhausted";
        } else if (!prospero_cp_mem_rw(cp, vmid, v->key.base + from, map,
                                       (unsigned)len, false)) {
            why = "guest buffer read failed";
        } else {
            g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, v->dev.buf, 1, &c);
        }
    }
    pvk_barrier_transfer_to_gfx(cmd);
    gpu_frame_mark("vtx-part", v->key.base, v->key.span, v->nstale, direct);
    g_clear_pointer(&v->stale, g_free);
    v->valid = !why;
    if (!why) {
        v->uploaded_serial = g_pvk.serial;
    }
    return why;
}

/* The stage's vertex buffers that are there already, before arena space is
 * reserved for the others. */
static void vtx_find(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        const RdnaSpirvBuffer *b = &s->spv.buffers[i];
        PvkStageBuffer *buf = &s->buf[i];
        VtxKey key;

        buf->vtx = NULL;
        buf->res = NULL;
        if (!vtx_key(b, buf, vmid, &key)) {
            continue;
        }
        /* One that dispatches use is there, perhaps newer than memory. */
        if (!b->typed && buf->bytes == buf->span) {
            PvkResBuf *r = res_ht_find(vmid, buf->base, buf->span, false);

            if (r && r->valid && res_buf_current(cp, r)) {
                buf->res = r;
                r->stamp = ++g_res_stamp;
            }
        }
        if (buf->res) {
            continue;
        }
        if (!prospero_capture_new) {
            PvkVtxCopy *v = vtx_ht_find(&key);

            if (v && (v->pinned ||
                      prospero_cp_mem_unchanged_fast(cp, vmid, buf->base,
                                                     buf->span, &v->watch,
                                                     &v->fast) ||
                      vtx_stale(cp, vmid, v))) {
                v->stamp = ++g_vtx_clock;
                vtx_pin(v);
                buf->vtx = v;
            }
        }
    }
}

static void vtx_drop(PvkVtxCopy *v)
{
    vtx_ht_remove(v);
    if (v->dev.buf) {
        g_vtx_bytes -= v->dev.cap;
        pvk_defer_buffer(&v->dev);
    }
    v->valid = false;
    v->fast.round = 0;
}

/* What was just converted at `off` in the arena, for the draws after this. */
static void vtx_keep(VkCommandBuffer cmd, const PvkStageBuffer *buf,
                     const VtxKey *key, const ProsperoMemWatch *watch)
{
    PvkVtxCopy *v = vtx_ht_find(key);
    VkBufferCopy c = { buf->offset, 0, buf->bytes };
    uint32_t i;

    if (v && (!v->valid || v->pinned)) {
        v = NULL;
    }
    if (!v) {
        for (i = 0; i < VTX_CACHE; i++) {
            PvkVtxCopy *o = &g_vtx[i];

            if (o->pinned) {
                continue;
            }
            if (!v || (v->valid && (!o->valid || o->stamp < v->stamp))) {
                v = o;
            }
        }
    }
    if (!v || buf->bytes > VTX_CACHE_BYTES / 2u) {
        return;
    }
    vtx_ht_remove(v);
    v->valid = false;
    if (v->dev.cap != buf->bytes) {
        vtx_drop(v);
        while (g_vtx_bytes + buf->bytes > VTX_CACHE_BYTES) {
            PvkVtxCopy *old = NULL;

            for (i = 0; i < VTX_CACHE; i++) {
                PvkVtxCopy *o = &g_vtx[i];

                if (o->dev.buf && !o->pinned &&
                    (!old || o->stamp < old->stamp)) {
                    old = o;
                }
            }
            if (!old) {
                return;
            }
            vtx_drop(old);
        }
        /* TRANSFER_DST, STORAGE */
        if (!buffer_create(&v->dev, buf->bytes, 0x02u | 0x20u, true)) {
            return;
        }
        g_vtx_bytes += v->dev.cap;
    }
    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);          /* after draws that read the old one */
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, v->dev.buf, 1, &c);
    pvk_barrier_transfer_to_gfx(cmd);
    v->key = *key;
    v->fmt = buf->fmt;
    v->watch = *watch;
    v->fast.round = 0;
    v->stamp = ++g_vtx_clock;
    v->valid = true;
    v->uploaded_serial = g_pvk.serial;
    vtx_ht_insert(v);
}

static const char *vertex_fill(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, const RdnaSpirvBuffer *b,
                               const PvkStageBuffer *buf, uint8_t *map)
{
    ProsperoMemWatch watch;
    const char *why;
    VtxKey key;
    bool keep = vtx_key(b, buf, vmid, &key) &&
                prospero_cp_mem_watch(cp, vmid, buf->base, buf->span, &watch,
                                      NULL);

    gpu_frame_mark("vtx-load", buf->base, buf->span,
                   b->typed ? buf->size_word : 0, keep);
    if (b->typed) {
        why = vertex_convert(cp, vmid, buf, b->offset, map);
    } else {
        why = prospero_cp_mem_rw(cp, vmid, buf->base, map,
                                 (unsigned)buf->span, false)
              ? NULL : "guest buffer read failed";
    }
    if (!why && keep) {
        vtx_keep(cmd, buf, &key, &watch);
    }
    return why;
}

static int page_order(const void *a, const void *b, void *pages)
{
    uint32_t x = g_array_index((GArray *)pages, uint32_t, *(uint32_t *)a);
    uint32_t y = g_array_index((GArray *)pages, uint32_t, *(uint32_t *)b);

    return x < y ? -1 : x > y;
}

static void page_dirty(PvkPageCopy *c, uint32_t i)
{
    c->ndirty += !c->dirty[i];
    c->dirty[i] = true;
}

/*
 * perf-max: the guest pages a program loads from, kept on the host GPU for its
 * next draw. RE3 has 36 draws a frame that each copied megabytes, twice, and
 * then read them over the bus. Here only what changed goes up. False: use the
 * arena. Under backend_lock.
 */
static bool pages_keep(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s,
                       PvkStageBuffer *buf)
{
    const VkDeviceSize table = RDNA_SPIRV_PAGES_SLOTS * 8u;
    const GArray *page = s->learned->page;
    PvkPageCopy *c = s->learned->copy;
    uint8_t now[4096];
    uint32_t i, k, nread = 0;

    buf->kept = NULL;
    if (!g_vtx_draw || !vtx_keep_enabled() || !page->len) {
        return false;
    }
    if (!c) {
        c = s->learned->copy = g_new0(PvkPageCopy, 1);
    }
    c->used_stamp = ++g_page_copy_clock;
    if (page->len > c->cap) {
        uint32_t cap = MIN(MAX(pow2ceil(page->len), 16u), PVK_PAGES_MAX);
        VkDeviceSize need = table + cap * 4096u;
        uint64_t budget = MAX(device_budget() / 16u, need);

        if (c->dev.buf) {
            pvk_drain();                /* submitted draws may read it */
            g_page_copy_bytes -= c->dev.cap;
            buffer_destroy(&c->dev);
        }
        page_copy_forget(c);
        c->cap = 0;
        /* Evict LRU unpinned page copies without resetting learned->good/page. */
        while (g_page_copy_bytes + need > budget) {
            PvkLearned *old = NULL;

            for (i = 0; i < ARRAY_SIZE(g_learned); i++) {
                PvkPageCopy *o = g_learned[i].copy;

                if (o && o != c && o->dev.buf && !o->pinned &&
                    (!old || o->used_stamp < old->copy->used_stamp)) {
                    old = &g_learned[i];
                }
            }
            if (!old) {
                break;
            }
            page_copy_free(old);
        }
        /* TRANSFER_DST, STORAGE */
        if (!buffer_create(&c->dev, need, 0x02u | 0x20u, true)) {
            return false;
        }
        g_page_copy_bytes += c->dev.cap;
        c->host = g_realloc(c->host, need);
        c->cap = cap;
    }
    page_pin(s->learned, c);
    if (page->len != c->len) {
        uint32_t *order = c->order, last = 0;

        s->pages_why = pages_table(page, c->host);
        if (s->pages_why) {
            page_copy_forget(c);
            return true;
        }
        c->table_dirty = true;
        for (i = c->len; i < page->len; i++) {
            page_dirty(c, i);
        }
        c->len = page->len;
        for (i = 0; i < c->len; i++) {
            order[i] = i;
        }
        g_qsort_with_data(order, c->len, sizeof(order[0]), page_order,
                          (void *)page);
        c->nruns = 0;
        for (i = 0; i < c->len; i++) {
            uint32_t at = g_array_index(page, uint32_t, order[i]);

            /* Short ones: a write has all of its run read again. */
            if (!i || at != last + 1u || c->run[c->nruns - 1u].n == 64u) {
                c->run[c->nruns++] = (PvkPageRun) { .first = i };
            }
            c->run[c->nruns - 1u].n++;
            last = at;
        }
    }
    for (i = 0; i < c->nruns; i++) {
        PvkPageRun *r = &c->run[i];
        uint64_t at = (uint64_t)g_array_index(page, uint32_t,
                                              c->order[r->first]) << 12;

        if (prospero_cp_mem_unchanged(cp, vmid, at, r->n * 4096ull,
                                      &r->watch)) {
            continue;
        }
        /* Fails where a page is missing: then it is read every time. */
        prospero_cp_mem_watch(cp, vmid, at, r->n * 4096ull, &r->watch, NULL);
        nread += r->n;
        for (k = 0; k < r->n; k++) {
            uint32_t place = c->order[r->first + k];
            uint8_t *old = c->host + table + place * 4096u;

            page_read(cp, vmid, (uint32_t)(at >> 12) + k, now);
            if (c->dirty[place] || memcmp(old, now, sizeof(now))) {
                memcpy(old, now, sizeof(now));
                page_dirty(c, place);
            }
        }
    }
    if (nread) {
        gpu_frame_mark("pages-read", s->pgm_addr, c->len, c->nruns, nread);
    }
    buf->kept = c;
    return true;
}

static const char *pages_upload(VkCommandBuffer cmd, PvkPageCopy *c)
{
    const VkDeviceSize table = RDNA_SPIRV_PAGES_SLOTS * 8u;
    g_autofree VkBufferCopy *part = NULL;
    VkDeviceSize off, at = 0;
    uint32_t i, n = 0;
    uint8_t *map;

    if (!c->table_dirty && !c->ndirty) {
        return NULL;
    }
    if (!pvk_arena_alloc((c->table_dirty ? table : 0) + c->ndirty * 4096ull,
                         &off, &map)) {
        return "arena exhausted";
    }
    gpu_frame_mark("pages-load", c->len, c->ndirty, c->nruns, c->table_dirty);
    part = g_new(VkBufferCopy, c->ndirty + 1u);
    if (c->table_dirty) {
        memcpy(map, c->host, table);
        part[n++] = (VkBufferCopy) { off, 0, table };
        at = table;
    }
    for (i = 0; i < c->len; i++) {
        VkDeviceSize to = table + i * 4096ull;

        if (!c->dirty[i]) {
            continue;
        }
        c->dirty[i] = false;
        memcpy(map + at, c->host + to, 4096u);
        if (n && part[n - 1u].dstOffset + part[n - 1u].size == to) {
            part[n - 1u].size += 4096u;
        } else {
            part[n++] = (VkBufferCopy) { off + at, to, 4096u };
        }
        at += 4096u;
    }
    c->table_dirty = false;
    c->ndirty = 0;
    c->uploaded_serial = g_pvk.serial;
    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);          /* after draws that read the old one */
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, c->dev.buf, n, part);
    pvk_barrier_transfer_to_gfx(cmd);
    return NULL;
}

/* Can the host GPU put what is stored to this one into memory by itself?
 * PROSPERO_VK_TYPED_DIRECT=0: never. */
static bool cs_typed_direct(const RdnaSpirvBuffer *b, const PvkStageBuffer *buf)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_TYPED_DIRECT"), "0") != 0;
    }
    return on && b->typed_store && !b->image && b->written && buf->span &&
           buf->stride == buf->fmt.bytes && !((buf->base | buf->span) & 3u) &&
           pvk_guest_on();
}

static bool cs_check_all(void);

static bool store_img_bound_covers(uint32_t raw, bool is_float, uint32_t need)
{
    if (!is_float) {
        return raw >= need;
    }
    {
        float f;

        memcpy(&f, &raw, 4);
        if (!(f >= 0.0f)) {
            return false;
        }
        return f >= 4294967296.0f || (uint32_t)f >= need;
    }
}

static bool store_img_full_write(const PvkStage *s, const RdnaSpirvBuffer *b,
                                 const PvkStageBuffer *buf)
{
    static int on = -1;
    uint32_t need, k;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_IMG_SKIP_LOAD"), "0") != 0;
    }
    if (!on || !b->image_full_write || s->spv.can_fail || cs_check_all() ||
        !s->cs_dim[0] || !s->cs_dim[1] || !s->cs_local[0] || !s->cs_local[1] ||
        !buf->img.width || !buf->img.height || !buf->img.fmt.ncomp) {
        return false;
    }
    if ((uint64_t)s->cs_dim[0] * s->cs_local[0] < buf->img.width ||
        (uint64_t)s->cs_dim[1] * s->cs_local[1] < buf->img.height) {
        return false;
    }
    need = (1u << buf->img.fmt.ncomp) - 1u;
    if ((b->full_dmask & need) != need) {
        return false;
    }
    if (b->full_w_node != RDNA_SPIRV_NO_NODE &&
        (b->full_w_node >= s->spv.nnodes ||
         !store_img_bound_covers(s->values[b->full_w_node], b->full_w_float,
                                 buf->img.width))) {
        return false;
    }
    if (b->full_h_node != RDNA_SPIRV_NO_NODE &&
        (b->full_h_node >= s->spv.nnodes ||
         !store_img_bound_covers(s->values[b->full_h_node], b->full_h_float,
                                 buf->img.height))) {
        return false;
    }
    for (k = 0; k < s->spv.nimages; k++) {
        if (s->image[k].img.base == buf->img.base) {
            return false;
        }
    }
    return store_img_direct(buf) || store_img_direct_ext(buf, NULL) ||
           store_img_direct_byte(buf) || store_img_direct2(buf, NULL);
}

static const char *fill_buffer(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkStage *s, uint32_t slot)
{
    const RdnaSpirvBuffer *b = &s->spv.buffers[slot];
    PvkStageBuffer *buf = &s->buf[slot];
    uint8_t *map;

    buf->store = NULL;
    buf->direct = false;
    buf->put = false;
    if (buf->kept) {
        return pages_upload(cmd, buf->kept);
    }
    if (buf->vtx) {
        return vtx_update(cp, vmid, cmd, buf->vtx);
    }
    if (buf->res) {
        return NULL;                    /* found by pvk_stage_preload() */
    }
    if (b->image && buf->span && g_img_bind && !buf->layers) {
        uint32_t kind = 0;

        buf->store = store_img_acquire(cp, vmid, cmd, buf,
                                       store_img_full_write(s, b, buf));
        if (buf->store && store_img_direct(buf)) {
            buf->direct = true;
            buf->size_word |= RDNA_SPIRV_IMAGE_DIRECT;
            buf->bytes = (buf->size_word & ~RDNA_SPIRV_IMAGE_FLAGS) * 4u;
            return NULL;
        }
        {
            uint32_t ext_flags = 0;

            if (buf->store && store_img_direct_ext(buf, &ext_flags)) {
                buf->direct = true;
                buf->size_word |= ext_flags;
                buf->bytes = (buf->size_word & ~RDNA_SPIRV_IMAGE_FLAGS) * 4u;
                return NULL;
            }
        }
        if (buf->store && store_img_direct_byte(buf)) {
            buf->direct = true;
            buf->size_word |= RDNA_SPIRV_IMAGE_DIRECT |
                              RDNA_SPIRV_IMAGE_DIRECT2 |
                              RDNA_SPIRV_IMAGE_PACKED |
                              RDNA_SPIRV_IMAGE_RED;
            buf->bytes = ROUND_UP(buf->size_word & ~RDNA_SPIRV_IMAGE_FLAGS, 4u);
            return NULL;
        }
        if (buf->store && store_img_direct2(buf, &kind)) {
            buf->direct = true;
            buf->size_word |= RDNA_SPIRV_IMAGE_DIRECT |
                              RDNA_SPIRV_IMAGE_DIRECT2 |
                              (kind == IMG_WORDS
                               ? RDNA_SPIRV_IMAGE_RED
                               : kind == IMG_SNORM
                               ? RDNA_SPIRV_IMAGE_PACKED |
                                 RDNA_SPIRV_IMAGE_SNORM8
                               : kind == IMG_UNORM
                               ? RDNA_SPIRV_IMAGE_PACKED : 0u);
            buf->bytes = (buf->size_word & ~RDNA_SPIRV_IMAGE_FLAGS) * 8u;
            return NULL;
        }
    }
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
    if (b->pages) {
        buf->cleared = false;
        memcpy(map, g_pages_copy, buf->bytes);
        return NULL;
    }
    buf->cleared = b->image && buf->span && g_pvk.bind_buf &&
                   cs_ranges_enabled();
    if (buf->cleared) {
        g_pvk.cmd_fill_buffer(cmd, g_pvk.bind_buf, buf->offset, buf->bytes, 0);
    } else if (!buf->span || b->typed_store) {
        memset(map, 0, buf->bytes);
    } else if (!b->typed && buf->bytes > buf->span) {
        memset(map + buf->span, 0, buf->bytes - buf->span);
    }
    if (!buf->span || b->image) {
        return NULL;
    }
    if (!b->typed && g_vtx_draw && !b->written && !b->raw_ptr) {
        return vertex_fill(cp, vmid, cmd, b, buf, map);
    } else if (!b->typed) {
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

        if (!b->loaded) {
            ProsperoMemWatch older;

            /* Only stored to: markers start at zero. What is newer than memory
             * now goes there before this does. */
            if (cs_typed_direct(b, buf) &&
                prospero_cp_mem_watch(cp, vmid, buf->base, buf->span, &older,
                                      NULL)) {
                return NULL;
            }
        }
        if (!raw || !prospero_cp_mem_rw(cp, vmid, buf->base, raw,
                                        (unsigned)buf->span, false)) {
            return "typed buffer read failed";
        }
        if (!b->loaded) {
            return NULL;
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
    }
    return vertex_fill(cp, vmid, cmd, b, buf, map);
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
    if (!enabled || img->bc ||
        (img->compressed && img->meta &&
         !prospero_surf_image_clear_exact(img))) {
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

/*
 * One level read and detiled by the host GPU (gpu_vk_detile.c). False: the
 * CPU reads it.
 */
static bool texture_level_gpu(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, const PvkImage *image,
                              uint32_t host_level, const ProsperoImage *img,
                              uint32_t level, uint32_t layer,
                              ProsperoTexelKind kind, const PvkResBuf *from)
{
    g_auto(ProsperoSurfWalkInfo) walk = { 0 };
    ProsperoSurfLevel lv;
    PvkDetileJob job = { .walk = &walk };
    VkBufferImageCopy region = {
        .imageSubresource = { PVK_ASPECT_COLOR, host_level, layer, 1 },
        .imageExtent = { MAX(1u, img->width >> level),
                         MAX(1u, img->height >> level), 1 },
    };
    VkBuffer out;
    uint8_t *map;

    if (!prospero_surf_image_level_tiled(img, level, img->base_array + layer,
                                         kind,
                                         &lv, &walk)) {
        return false;
    }
    job.width = lv.width;
    job.height = lv.height;
    job.bpe = lv.bpe;
    job.src_bytes = lv.bytes;
    job.mode = lv.rgba8 ? PVK_DETILE_RGBA8 : PVK_DETILE_COPY;
    job.sel = lv.sel;
    if (from) {
        if (lv.addr < from->base || (lv.addr & 3u) ||
            lv.addr - from->base > from->span ||
            lv.bytes > from->span - (lv.addr - from->base)) {
            return false;
        }
        job.from = from->dev.buf;
        job.from_off = lv.addr - from->base;
    }
    if (!pvk_detile_possible(&job) || !pvk_detile_stage(&job, &map)) {
        return false;
    }
    if (!from &&
        !prospero_surf_image_fetch(cp, vmid, img, lv.addr, map, lv.bytes)) {
        return false;           /* texture_for() decides */
    }
    out = pvk_detile_record(cmd, &job);
    region.bufferOffset = job.out_off;
    g_pvk.cmd_buffer_to_image(cmd, out, image->img, VK_IMAGE_LAYOUT_GENERAL,
                              1, &region);
    return true;
}

/* The same straight from guest memory, once the host GPU has written there. */
static bool texture_level_guest(ProsperoGpuCp *cp, uint8_t vmid,
                                VkCommandBuffer cmd, const PvkImage *image,
                                uint32_t host_level, const ProsperoImage *img,
                                uint32_t level, uint32_t layer,
                                ProsperoTexelKind kind)
{
    g_auto(ProsperoSurfWalkInfo) walk = { 0 };
    ProsperoImage one = *img;
    ProsperoSurfPlane p;
    PvkDetileJob job;
    VkBufferImageCopy region = {
        .imageSubresource = { PVK_ASPECT_COLOR, host_level, layer, 1 },
        .imageExtent = { MAX(1u, img->width >> level),
                         MAX(1u, img->height >> level), 1 },
    };
    uint8_t *map;
    VkBuffer out;
    bool ok = false;

    one.base_level = one.last_level = level;
    one.base_array += layer;
    one.compressed = false;             /* see texture_guest() */
    if (kind != PROSPERO_TEXEL_BLOCKS ||
        (img->type != 9u && !prospero_surf_store_slice(&one, false)) ||
        !prospero_surf_store_level(&one) ||
        !prospero_surf_image_plane(&one, &p)) {
        return false;
    }
    if (pvk_guest_fetch(cp, vmid, &p, NULL) &&
        pvk_plane_detile_job(&p, false, &walk, &job)) {
        job.guest = &p;
        job.cp = cp;
        job.vmid = vmid;
        if (pvk_detile_possible(&job) && pvk_detile_stage(&job, &map)) {
            out = pvk_detile_record(cmd, &job);
            region.bufferOffset = job.out_off;
            g_pvk.cmd_buffer_to_image(cmd, out, image->img,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            ok = true;
        }
    }
    prospero_surf_plane_free(&p);
    return ok;
}

/* The guest memory of every slice a sampled view reads, for a write watch. */
static bool texture_range(const PvkStageImage *s, uint64_t *start, uint64_t *size)
{
    const ProsperoImage *img = &s->img;
    uint64_t last;

    if (img->compressed && img->meta) {
        /* The texels only; texture_keys_watch() covers the DCC keys. */
        ProsperoImage texels = *img;

        texels.compressed = false;
        return img->type == 9u && s->slices == 1u && img->depth == 1u &&
               !img->base_array && img->levels == 1u && !img->samples_log2 &&
               prospero_surf_image_slice_range(&texels, 0, start, size);
    }
    if (s->slices == 1u && (img->min_lod >> 8) > img->base_level &&
        prospero_surf_image_levels_range(img, MIN(img->min_lod >> 8,
                                                  img->levels - 1u),
                                         img->base_array, start, size)) {
        return true;
    }
    if (!prospero_surf_image_slice_range(img, img->base_array, start, size)) {
        return false;
    }
    if (s->slices > 1u) {
        if (!prospero_surf_image_slice_range(img, img->base_array + s->slices - 1u,
                                             &last, size) || last < *start) {
            return false;
        }
        *size += last - *start;
    }
    return true;
}

/* A fast clear writes the keys of a compressed image, not its texels. */
static bool texture_keys_watch(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint64_t len,
                               ProsperoMemWatch *w)
{
    return !img->compressed || !img->meta ||
           prospero_cp_mem_watch(cp, vmid, img->meta,
                                 prospero_surf_image_key_bytes(img, len),
                                 w, NULL);
}

/* For the frame trace: why a cached texture is read again. */
static void texture_miss_trace(ProsperoGpuCp *cp, uint8_t vmid,
                               const PvkTexture *c, const PvkStageImage *s,
                               uint64_t range, uint64_t len)
{
    enum { NEW, UNTRACKED, REMAPPED, WRITTEN, KEYS } cause = NEW;
    uint64_t pages = 0, first = 0, id = 14695981039346656037ULL;
    uint32_t i;

    if (!gpu_frame_tracing()) {
        return;
    }
    for (i = 0; i < 8u; i++) {
        id = (id ^ s->tsharp[i]) * 1099511628211ULL;
    }
    if (c) {
        uint64_t n = ((range & 4095u) + len + 4095u) >> 12;
        g_autofree unsigned long *map = bitmap_new(n);
        int r = len ? prospero_cp_mem_changed(cp, vmid, range, len, &c->watch,
                                              map) : -1;

        cause = r > 0 ? WRITTEN : !r ? KEYS : c->watch.epoch ? REMAPPED
                                                              : UNTRACKED;
        if (r > 0) {
            pages = bitmap_count_one(map, n);
            first = find_first_bit(map, n);
        }
    }
    gpu_frame_mark("tex-miss", s->img.base, id, first << 32 | pages, cause);
}

/*
 * The same texture? The fraction of MIN_LOD is the sampler's: a game that
 * streams lowers it a little each frame.
 */
static bool texture_same(const uint32_t a[8], const uint32_t b[8])
{
    return a[0] == b[0] && !((a[1] ^ b[1]) & ~0xff00u) &&
           !memcmp(a + 2, b + 2, 6u * sizeof(a[0]));
}

/*
 * The slices of an array texture that were written since its copy was made, a
 * bit each. 0: not known, or none. A shadow atlas has 32 slices of which a
 * frame draws a few.
 */
static uint64_t texture_slices_new(ProsperoGpuCp *cp, uint8_t vmid,
                                   const PvkTexture *c, const PvkStageImage *s,
                                   uint64_t range, uint64_t len)
{
    g_autofree unsigned long *map = NULL;
    uint64_t base = range & ~4095ULL, pages, out = 0;
    uint32_t z;

    if (s->kind != RDNA_VIEW_2D_ARRAY || s->slices < 2u || s->slices > 64u ||
        s->guard_nonpositive || (s->img.compressed && s->img.meta) || !len ||
        !c->watch.epoch) {
        return 0;
    }
    pages = (range - base + len + 4095u) >> 12;
    map = bitmap_new(pages);
    if (prospero_cp_mem_changed(cp, vmid, range, len, &c->watch, map) <= 0) {
        return 0;
    }
    for (z = 0; z < s->slices; z++) {
        uint64_t at, n, first, last;

        if (!prospero_surf_image_slice_range(&s->img, s->img.base_array + z,
                                             &at, &n) || at < range) {
            return 0;
        }
        first = (at - base) >> 12;
        last = MIN((at - base + n + 4095u) >> 12, pages);
        if (find_next_bit(map, last, first) < last) {
            out |= 1ULL << z;
        }
    }
    return out;
}

static uint16_t g_tex_hint[2048];

static inline uint32_t tex_hint_idx(uint8_t vmid, uint32_t t0,
                                    RdnaSpirvView kind)
{
    uint64_t h = (uint64_t)t0 * 0x9e3779b97f4a7c15ULL ^
                 (((uint64_t)vmid << 8) | (uint64_t)kind) * 0xc2b2ae3d27d4eb4fULL;
    return (uint32_t)(h >> 53);
}

/* The cached copy of a texture, if its memory is known to be unchanged. */
static PvkTexture *texture_fresh(ProsperoGpuCp *cp, uint8_t vmid,
                                 const PvkStageImage *s)
{
    uint16_t *th = &g_tex_hint[tex_hint_idx(vmid, s->tsharp[0], s->kind)];
    uint32_t k, i;

    for (k = 0; k <= g_pvk.textures_top; k++) {
        PvkTexture *c;
        ProsperoMemWatch keys = { 0 };
        uint64_t range, len;

        i = k ? k - 1u : *th;
        if (i >= g_pvk.textures_top) {
            continue;
        }
        c = &g_pvk.textures[i];
        if (g_pvk.texture_key[i] != s->tsharp[0] || !c->live ||
            c->vmid != vmid || c->image.kind != s->kind ||
            !texture_same(c->tsharp, s->tsharp)) {
            continue;
        }
        *th = (uint16_t)i;
        if (c->stale) {
            if (!texture_range(s, &range, &len) ||
                !texture_keys_watch(cp, vmid, &s->img, len, &keys) ||
                keys.map != c->key_watch.map ||
                keys.epoch != c->key_watch.epoch ||
                !prospero_cp_mem_unchanged_fast(cp, vmid, range, len,
                                                &c->watch, &c->fast)) {
                return NULL;
            }
            c->stale = false;
        }
        c->used_by = g_pvk.serial;      /* recent: not the next to go */
        return c;
    }
    return NULL;
}

/* Which slices of an array texture will be read again: they take space. */
static void texture_array_state(ProsperoGpuCp *cp, uint8_t vmid,
                                PvkStageImage *s)
{
    uint16_t *th = &g_tex_hint[tex_hint_idx(vmid, s->tsharp[0], s->kind)];
    uint64_t range, len;
    uint32_t k, i;

    for (k = 0; k <= g_pvk.textures_top; k++) {
        const PvkTexture *c;

        i = k ? k - 1u : *th;
        if (i >= g_pvk.textures_top) {
            continue;
        }
        c = &g_pvk.textures[i];
        if (g_pvk.texture_key[i] == s->tsharp[0] &&
            c->live && c->stale && c->vmid == vmid &&
            c->image.kind == s->kind && texture_same(c->tsharp, s->tsharp)) {
            *th = (uint16_t)i;
            if (texture_range(s, &range, &len)) {
                s->slices_new = texture_slices_new(cp, vmid, c, s, range, len);
            }
            return;
        }
    }
}

/* Free the oldest texture that the current submission does not use. */
static bool textures_trim(void)
{
    PvkTexture *old = NULL;
    uint32_t i;

    for (i = 0; i < g_pvk.textures_top; i++) {
        PvkTexture *c = &g_pvk.textures[i];

        /* Nor what is being recorded while a side submission is open. */
        if (c->image.img && c->used_by != g_pvk.serial &&
            !(g_side_open && c->used_by == g_side.serial) &&
            (!old || c->used_by < old->used_by)) {
            old = c;
        }
    }
    if (!old) {
        return false;
    }
    g_pvk.texture_bytes -= old->image.bytes;
    pvk_image_destroy(&old->image);
    g_clear_pointer(&old->rt_arr, g_free);
    old->live = old->stale = old->has_hash = old->rt_array = false;
    return true;
}

/* Host memory for cached textures: a quarter of what the device may use. */
static uint64_t texture_budget(void)
{
    return device_budget() / 4u;
}

/*
 * A slot for a texture of this size. One that holds none, or an image to be
 * written again: replacing an image waits for the host GPU.
 */
static PvkTexture *texture_slot(uint32_t w, uint32_t h, uint32_t levels)
{
    PvkTexture *empty = NULL, *dead = NULL, *old = NULL;
    uint32_t i;

    for (i = 0; i < g_pvk.textures_top; i++) {
        PvkTexture *c = &g_pvk.textures[i];

        if (c->used_by == g_pvk.serial) {
            continue;
        }
        if (!c->image.img) {
            empty = empty ? empty : c;
        } else if (!c->live) {
            if (c->image.w == w && c->image.h == h &&
                c->image.levels == levels) {
                return c;
            }
            dead = dead ? dead : c;
        }
        if (!old || c->used_by < old->used_by) {
            old = c;
        }
    }
    if (!empty && g_pvk.textures_top < PVK_MAX_TEXTURES) {
        empty = &g_pvk.textures[g_pvk.textures_top++];
    }
    return empty ? empty : dead ? dead : old;
}

/* Decode a guest texture into a host image, validated by content hash across flushes. */
/* An image that is read through guest memory, for the frame trace. */
static void mark_texture(const char *kind, const ProsperoImage *img)
{
    gpu_frame_mark(kind, img->base, (uint64_t)img->width << 32 | img->height,
                   img->format | img->type << 12 | img->levels << 16 |
                   img->sw_mode << 24,
                   img->compressed ? img->meta | 1u : 0);
}

/*
 * Shall the host GPU load a texture from [va, va + len)? If what it wrote is
 * on its way there, and from then on: `c` is what was made of it before.
 */
static bool texture_guest(ProsperoGpuCp *cp, uint8_t vmid,
                          const PvkStageImage *s,
                          const PvkTexture *c, uint64_t va, uint64_t len)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    int n;

    if (!tex_guest_maybe(&s->img) || s->img.type != 9u || s->img.base_array ||
        s->kind != RDNA_VIEW_2D || s->slices != 1u || s->guard_nonpositive ||
        !len || !pvk_guest_on()) {
        return false;
    }
    if (!(c && c->guest)) {
        n = prospero_cp_phys_runs(cp, vmid, va, len, run, PVK_RES_RUNS);
        if (n <= 0 || !runs_pending(run, n)) {
            return false;
        }
    }
    return !(s->img.compressed && s->img.meta) ||
           texture_keys_plain(cp, vmid, &s->img, len);
}

/* The same for one slice of an array, of which others stay as they are. */
static bool texture_slice_guest(ProsperoGpuCp *cp, uint8_t vmid,
                                const PvkStageImage *s, uint32_t z)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    uint64_t va, len;
    int n;

    if (!tex_guest_maybe(&s->img) || s->guard_nonpositive || !pvk_guest_on() ||
        !prospero_surf_image_slice_range(&s->img, s->img.base_array + z, &va,
                                         &len)) {
        return false;
    }
    n = prospero_cp_phys_runs(cp, vmid, va, len, run, PVK_RES_RUNS);
    return n > 0 && runs_pending(run, n);
}

/* All of a volume whose memory the host GPU still writes, by the host GPU. */
static bool texture_volume_guest(ProsperoGpuCp *cp, uint8_t vmid,
                                 VkCommandBuffer cmd, const PvkStageImage *s,
                                 const PvkImage *image,
                                 VkBufferImageCopy *region)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    ProsperoImage img = s->img;
    uint64_t base, len;
    VkBuffer linear;
    int n;

    if (s->kind != RDNA_VIEW_3D || img.type != 10u || img.levels != 1u ||
        prospero_surf_store_layers(&img, true) != s->slices ||
        !pvk_guest_on()) {
        return false;
    }
    prospero_surf_layers_range(&img, s->slices, &base, &len);
    n = prospero_cp_phys_runs(cp, vmid, base, len, run, PVK_RES_RUNS);
    if (n <= 0 || !pvk_cs_order_runs(run, n) ||
        !pvk_guest_texels(run, n, len, &img, s->slices, base, 0, 0, &linear)) {
        return false;
    }
    region->bufferOffset = 0;
    pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                PVK_STAGE_TRANSFER,
                PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_TRANSFER_READ);
    g_pvk.cmd_buffer_to_image(cmd, linear, image->img, VK_IMAGE_LAYOUT_GENERAL,
                              1, region);
    return true;
}

static bool texture_for_rt_array(ProsperoGpuCp *cp, uint8_t vmid,
                                 VkCommandBuffer cmd, PvkStageImage *s,
                                 PvkTexture *c_hit, uint16_t *th,
                                 const char **err_out)
{
    static const uint8_t swz[8] = { 1, 2, 1, 1, 3, 4, 5, 6 };
    const ProsperoImage *img = &s->img;
    PvkTexture *t = NULL;
    PvkRtArrayState *ra;
    uint8_t swizzle[4] = { 0, 0, 0, 0 };
    int format;
    bool need_prep, any_copy = false;
    VkDeviceSize slice_bytes;
    uint32_t i, z;

    *err_out = NULL;
    if (img->fmt.num == RDNA_NUM_UINT) {
        format = uint_texel_format(img);
    } else if (img->fmt.num != RDNA_NUM_SINT) {
        format = native_texel_format(img);
    } else {
        return false;
    }
    if (!format || !pvk_format_has(format, image_integer(img) ? 1u : 0x1001u)) {
        return false;
    }
    for (i = 0; i < 4u; i++) {
        swizzle[i] = swz[img->dst_sel[i] & 7u];
    }
    if (c_hit) {
        if (c_hit->used_by == g_pvk.serial && c_hit->rt_array) {
            s->view = c_hit->image.view;
            return true;
        }
        if (c_hit->used_by != g_pvk.serial && c_hit->image.img &&
            !c_hit->image.undefined && c_hit->image.format == format &&
            c_hit->image.w == img->width && c_hit->image.h == img->height &&
            c_hit->image.levels == 1u) {
            t = c_hit;
            if (!t->rt_arr) {
                t->rt_arr = g_new0(PvkRtArrayState, 1);
            } else if (!t->rt_array) {
                memset(t->rt_arr, 0, sizeof(*t->rt_arr));
            }
        }
    }
    if (!t) {
        t = texture_slot(img->width, img->height, 1u);
        if (!t) {
            return false;
        }
        t->live = false;
        if (g_pvk.texture_bytes > texture_budget()) {
            t->used_by = g_pvk.serial;
            while (g_pvk.texture_bytes > texture_budget() / 8u * 7u &&
                   textures_trim()) {
            }
        }
        g_pvk.texture_bytes -= t->image.bytes;
        t->used_by = g_pvk.serial;
        while (!image_create_view(&t->image, img->width, img->height, 1u,
                                  format,
                                  PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                                  PVK_ASPECT_COLOR, swizzle, s->kind,
                                  s->slices, 1)) {
            if (!textures_trim()) {
                *err_out = "host texture allocation failed";
                return true;
            }
        }
        g_pvk.texture_bytes += t->image.bytes;
        if (!t->rt_arr) {
            t->rt_arr = g_new0(PvkRtArrayState, 1);
        } else {
            memset(t->rt_arr, 0, sizeof(*t->rt_arr));
        }
    }
    ra = t->rt_arr;
    need_prep = t->image.undefined;
    slice_bytes = (VkDeviceSize)img->width * img->height * img->fmt.bytes;
    for (z = 0; z < s->slices; z++) {
        bool copied = false;
        uint64_t sva = 0, slen = 0;

        if (pvk_draw_slot_slice_copy(cp, vmid, 0, 0, 0, z, format, img,
                                     img->base_array + z, &ra->slice_seq[z],
                                     &copied)) {
            if (!copied && !need_prep) {
                continue;
            }
            if (!any_copy) {
                pvk_batch_end_pass();
                pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
                any_copy = true;
            }
            if (pvk_draw_slot_slice_copy(cp, vmid, cmd, t->image.img, 0, z,
                                         format, img, img->base_array + z,
                                         &ra->slice_seq[z], &copied)) {
                ra->slice_watch[z].epoch = 0;
                ra->slice_fast[z].round = 0;
                continue;
            }
        }
        prospero_surf_image_slice_range(img, img->base_array + z, &sva, &slen);
        if (!need_prep && ra->slice_watch[z].epoch && sva && slen &&
            prospero_cp_mem_unchanged_fast(cp, vmid, sva, slen,
                                           &ra->slice_watch[z],
                                           &ra->slice_fast[z])) {
            continue;
        }
        if (!any_copy) {
            pvk_batch_end_pass();
            pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
            any_copy = true;
        }
        ra->slice_seq[z] = 0;
        if (texture_slice_guest(cp, vmid, s, z) &&
            texture_level_guest(cp, vmid, cmd, &t->image, 0, img, 0, z,
                                PROSPERO_TEXEL_BLOCKS)) {
            gpu_frame_mark("tex-slice", img->base, z, 0, 0);
        } else if (!texture_level_gpu(cp, vmid, cmd, &t->image, 0, img, 0, z,
                                      PROSPERO_TEXEL_BLOCKS, NULL)) {
            VkDeviceSize off;
            uint8_t *map;
            VkBufferImageCopy region = {
                .imageSubresource = { PVK_ASPECT_COLOR, 0, z, 1 },
                .imageExtent = { img->width, img->height, 1 },
            };

            if (!pvk_arena_alloc(slice_bytes, &off, &map)) {
                *err_out = "arena exhausted";
                return true;
            }
            if (!prospero_surf_image_read_level(cp, vmid, img, 0,
                                                img->base_array + z,
                                                PROSPERO_TEXEL_BLOCKS, map)) {
                memset(map, 0, slice_bytes);
            }
            region.bufferOffset = off;
            g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, t->image.img,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        }
        ra->slice_fast[z].round = 0;
        if (sva && slen &&
            prospero_cp_mem_watch(cp, vmid, sva, slen, &ra->slice_watch[z],
                                  NULL)) {
            prospero_cp_watch_fast_record(cp, vmid, sva, slen,
                                          &ra->slice_fast[z]);
        } else {
            ra->slice_watch[z].epoch = 0;
        }
    }
    if (need_prep && !any_copy) {
        pvk_batch_end_pass();
        pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
    }
    t->live = true;
    t->stale = true;
    t->rt_array = true;
    t->has_hash = false;
    t->from = 0;
    t->watch.epoch = 0;
    t->fast.round = 0;
    t->guest = false;
    t->vmid = vmid;
    memcpy(t->tsharp, s->tsharp, sizeof(t->tsharp));
    g_pvk.texture_key[t - g_pvk.textures] = s->tsharp[0];
    *th = (uint16_t)(t - g_pvk.textures);
    t->used_by = g_pvk.serial;
    if (need_prep) {
        t->uploaded_serial = g_pvk.serial;
    }
    s->view = t->image.view;
    return true;
}

static const char *texture_for(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkStageImage *s)
{
    uint32_t nguest = 0;
    /* T# DST_SEL to VkComponentSwizzle */
    static const uint8_t swz[8] = { 1, 2, 1, 1, 3, 4, 5, 6 };
    const ProsperoImage *img = &s->img;
    PvkTexture *t = NULL;
    uint32_t levels, first, low, i;     /* low: the first to be sampled */
    uint64_t raw_hash = 0, raw_len = 0;
    bool have_hash = false, seen = false, guest = false;
    uint64_t range = 0, range_len = 0, only = 0;
    ProsperoMemWatch watch = { 0 }, key_watch = { 0 };
    PvkResBuf *from = NULL;
    ProsperoTexelKind kind;
    uint8_t swizzle[4] = { 0, 0, 0, 0 };
    int format;

    if (!img->base) {
        s->view = g_pvk.null_texture[s->kind].view;
        return NULL;
    }
    if (s->kind == RDNA_VIEW_2D && s->slices == 1u && !s->guard_nonpositive &&
        res_tex_maybe(img->base) && !(img->compressed && img->meta) &&
        res_tex_enabled() && texture_range(s, &range, &range_len)) {
        from = res_tex_find(vmid, range, range_len);
        /* Else memory has it, or something newer. */
        if (from && (!from->pending || !res_buf_current(cp, from) ||
                     !from->pending)) {
            from = NULL;
        }
    }
    levels = image_view_levels(img, &first, &low);

    uint16_t *th = &g_tex_hint[tex_hint_idx(vmid, s->tsharp[0], s->kind)];
    uint32_t hk;
    bool rt_arr = false;

    if (s->kind == RDNA_VIEW_2D_ARRAY && levels == 1u && !first &&
        !img->bc && !(img->compressed && img->meta) &&
        !s->guard_nonpositive && s->slices >= 2u &&
        s->slices <= 64u && !from) {
        uint32_t sgen = pvk_draw_slot_gen();

        if (s->rt_array_gen == sgen) {
            rt_arr = s->rt_array_hit;
        } else {
            rt_arr = pvk_draw_slot_array_any(cp, vmid, img, s->slices);
            s->rt_array_gen = sgen;
            s->rt_array_hit = rt_arr;
        }
    }

    for (hk = 0; hk <= g_pvk.textures_top; hk++) {
        PvkTexture *c;

        i = hk ? hk - 1u : *th;
        if (i >= g_pvk.textures_top) {
            continue;
        }
        c = &g_pvk.textures[i];
        if (g_pvk.texture_key[i] == s->tsharp[0] &&
            !s->guard_nonpositive && c->live && c->vmid == vmid &&
            c->image.kind == s->kind && texture_same(c->tsharp, s->tsharp)) {
            *th = (uint16_t)i;
            if (rt_arr) {
                const char *err = NULL;

                if (texture_for_rt_array(cp, vmid, cmd, s, c, th, &err)) {
                    return err;
                }
                rt_arr = false;
            }
            if (from ? c->from == from->contents : !c->stale) {
                c->used_by = g_pvk.serial;
                s->view = c->image.view;
                return NULL;
            }
            if (from) {
                seen = true;
                c->live = c->stale = c->has_hash = false;
                if (c->used_by != g_pvk.serial) {
                    t = c;
                }
                break;
            }
            mark_texture("tex-check", img);
            GPU_FRAME_SCOPE(hash_span, "tex-hash");
            int64_t hash_t = prospero_gpu_prof_now();
            if (texture_range(s, &range, &range_len)) {
                bool keys = texture_keys_watch(cp, vmid, img, range_len,
                                               &key_watch);

                if (keys && key_watch.map == c->key_watch.map &&
                    key_watch.epoch == c->key_watch.epoch &&
                    prospero_cp_mem_unchanged_fast(cp, vmid, range, range_len,
                                                   &c->watch, &c->fast)) {
                    c->stale = false;
                    c->used_by = g_pvk.serial;
                    s->view = c->image.view;
                    prospero_gpu_prof_add(PROSPERO_PROF_TEX_HASH, hash_t);
                    return NULL;
                }
                prospero_cp_mem_watch(cp, vmid, range, range_len, &watch,
                                      NULL);
            }
            guest = texture_guest(cp, vmid, s, c, range, range_len);
            /* A first-slice hash cannot certify the other slices. */
            have_hash = s->slices == 1u && !guest &&
                        prospero_surf_image_raw_hash(cp, vmid, img, low,
                                                     first + levels - low,
                                                     img->base_array,
                                                     &raw_hash, &raw_len);
            gpu_frame_end(&hash_span);
            prospero_gpu_prof_add(PROSPERO_PROF_TEX_HASH, hash_t);
            if (have_hash && c->has_hash &&
                c->content_hash == raw_hash && c->content_len == raw_len) {
                c->watch = watch;
                c->fast.round = 0;
                c->stale = false;
                c->used_by = g_pvk.serial;
                s->view = c->image.view;
                return NULL;
            }
            texture_miss_trace(cp, vmid, c, s, range, range_len);
            seen = true;
            if (s->slices_new && c->used_by != g_pvk.serial && watch.epoch) {
                only = texture_slices_new(cp, vmid, c, s, range, range_len);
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
    if (rt_arr) {
        const char *err = NULL;

        if (texture_for_rt_array(cp, vmid, cmd, s, NULL, th, &err)) {
            return err;
        }
    }
    if (!t) {
        t = texture_slot(MAX(1u, img->width >> first),
                         MAX(1u, img->height >> first), levels);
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
    } else if (img->fmt.num == RDNA_NUM_SINT) {
        format = uint_texel_format(img);
        kind = PROSPERO_TEXEL_RGBA32F;
    } else if (img->fmt.num == RDNA_NUM_UINT) {
        /* resolve_image admits only fetches and gathers. */
        format = uint_texel_format(img);
        kind = PROSPERO_TEXEL_BLOCKS;
        for (i = 0; i < 4u; i++) {
            swizzle[i] = swz[img->dst_sel[i] & 7u];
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
    if (!pvk_format_has(format, image_integer(img) ? 1u : 0x1001u)) {
        return "host texture format";
    }
    t->live = false;
    if (!from && !have_hash && texture_range(s, &range, &range_len)) {
        prospero_cp_mem_watch(cp, vmid, range, range_len, &watch, NULL);
        if (!texture_keys_watch(cp, vmid, img, range_len, &key_watch)) {
            watch.epoch = 0;
        }
    }
    guest |= !seen && !from && texture_range(s, &range, &range_len) &&
             texture_guest(cp, vmid, s, NULL, range, range_len);
    if (!seen) {
        texture_miss_trace(cp, vmid, NULL, s, 0, 0);
    }
    if (g_pvk.texture_bytes > texture_budget()) {
        /* Some at once, as each time waits for the host GPU. */
        t->used_by = g_pvk.serial;
        while (g_pvk.texture_bytes > texture_budget() / 8u * 7u &&
               textures_trim()) {
        }
    }
    g_pvk.texture_bytes -= t->image.bytes;
    t->used_by = g_pvk.serial;          /* not one to make room with */
    while (!image_create_view(&t->image, MAX(1u, img->width >> first),
                              MAX(1u, img->height >> first), levels, format,
                              PVK_USAGE_SAMPLED | PVK_USAGE_TRANSFER_DST,
                              PVK_ASPECT_COLOR, swizzle, s->kind, s->slices,
                              1)) {
        if (!textures_trim()) {
            return "host texture allocation failed";
        }
    }
    g_pvk.texture_bytes += t->image.bytes;
    if (t->image.undefined) {
        only = 0;                       /* a new image: nothing to keep */
    }
    pvk_batch_end_pass();
    pvk_image_prepare(cmd, &t->image, PVK_ASPECT_COLOR);
    pvk_draw_log_slot_miss(img);
    g_auto(GpuFrameSpan) upload_span =
        gpu_frame_begin("tex-upload", gpu_frame_owner(), img->base,
                        (uint64_t)img->width << 32 | img->height,
                        (uint64_t)s->slices << 32 | levels, img->format);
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
            .imageSubresource = { PVK_ASPECT_COLOR, i, 0,
                s->kind == RDNA_VIEW_2D_ARRAY ? s->slices : 1u },
            .imageExtent = { w, h, s->kind == RDNA_VIEW_3D ? s->slices : 1u },
        };
        VkDeviceSize off;
        uint8_t *map;

        if (first + i < low) {
            continue;           /* never sampled, and may not be mapped */
        }
        if (guest && !from &&
            texture_level_guest(cp, vmid, cmd, &t->image, i, img, first + i,
                                0, kind)) {
            nguest++;
            continue;
        }
        if (!s->guard_nonpositive && s->kind == RDNA_VIEW_2D &&
            texture_level_gpu(cp, vmid, cmd, &t->image, i, img, first + i, 0,
                              kind, from)) {
            continue;
        }
        from = NULL;            /* read the memory, which stores it first */
        if (only) {
            region.imageSubresource.layerCount = 1;
            for (uint32_t z = 0; z < s->slices; z++) {
                if (!(only >> z & 1u)) {
                    continue;
                }
                if (texture_slice_guest(cp, vmid, s, z) &&
                    texture_level_guest(cp, vmid, cmd, &t->image, i, img,
                                        first + i, z, kind)) {
                    gpu_frame_mark("tex-slice", img->base, z, 0, 0);
                    continue;
                }
                if (texture_level_gpu(cp, vmid, cmd, &t->image, i, img,
                                      first + i, z, kind, NULL)) {
                    continue;
                }
                if (!pvk_arena_alloc(bytes, &off, &map)) {
                    return "arena exhausted";
                }
                if (!prospero_surf_image_read_level(cp, vmid, img, first + i,
                                                    img->base_array + z, kind,
                                                    map)) {
                    memset(map, 0, bytes);
                }
                region.bufferOffset = off;
                region.imageSubresource.baseArrayLayer = z;
                g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, t->image.img,
                                          VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            }
            continue;
        }
        if (levels == 1u && !s->guard_nonpositive &&
            kind == PROSPERO_TEXEL_BLOCKS &&
            texture_volume_guest(cp, vmid, cmd, s, &t->image, &region)) {
            continue;
        }
        if (!pvk_arena_alloc(bytes * s->slices, &off, &map)) {
            return "arena exhausted";
        }
        for (uint32_t z = 0; z < s->slices; z++) {
            if (!prospero_surf_image_read_level(cp, vmid, img, first + i,
                                                img->base_array + z, kind,
                                                map + z * bytes)) {
                static unsigned logs;
                const uint32_t *w8 = s->tsharp;

                if (logs < 64u) {
                    logs++;
                    qemu_log("prospero-vk: texture level failed vmid=%u "
                             "level=%u slice=%u T# %08x %08x %08x %08x %08x "
                             "%08x %08x %08x\n", vmid, first + i,
                             img->base_array + z, w8[0], w8[1], w8[2], w8[3],
                             w8[4], w8[5], w8[6], w8[7]);
                }
                if (s->guard_nonpositive || (img->compressed && img->meta)) {
                    return "texture read failed";
                }
                /* What is not mapped reads as zero. */
                memset(map + z * bytes, 0, bytes);
            }
        }
        if (s->guard_nonpositive) {
            /* Prove EXECZ against the same immutable bytes we bind. Reject
             * all positive bit patterns, including positive subnormals. */
            if (kind != PROSPERO_TEXEL_BLOCKS || format != PVK_FMT_R32_SFLOAT ||
                bytes != (VkDeviceSize)w * h * 4u) {
                return "PS guard requires a native R32F upload";
            }
            for (VkDeviceSize j = 0; j < bytes; j += 4) {
                uint32_t bits = ldl_le_p(map + j);
                if (bits && bits < 0x80000000u) {
                    return "PS guard found a possible positive texel";
                }
            }
        }
        region.bufferOffset = off;
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, t->image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    gpu_frame_end(&upload_span);
    prospero_gpu_prof_add(PROSPERO_PROF_TEX_UPLOAD, up_t);
    if (up_t) {
        static unsigned slow_logs;
        int64_t ms = (get_clock_realtime() - up_t) / 1000000;

        if (ms >= 40 && slow_logs < 64) {
            slow_logs++;
            qemu_log("prospero-prof: slow tex upload 0x%" PRIx64 " %ux%ux%u levels=%u fmt=%u "
                     "num=%u bpe=%u bc=%u dcc=%u kind=%u host=%d sw=%u "
                     "%" PRId64 "ms\n", img->base, img->width, img->height, s->slices, levels,
                     img->format, img->fmt.num, img->fmt.bytes, img->bc,
                     img->compressed && img->meta, kind, format, img->sw_mode,
                     ms);
        }
    }
    if (guest) {
        static unsigned logged;

        gpu_frame_mark("tex-guest", img->base, nguest, first + levels - low,
                       watch.epoch);
        if (logged++ < 16u) {
            qemu_log("prospero-vk: texture 0x%" PRIx64 " %ux%u: %u of %u "
                     "levels from guest memory by the host GPU\n", img->base,
                     img->width, img->height, nguest, first + levels - low);
        }
    }
    guest = nguest == first + levels - low;
    if (s->slices == 1u && !have_hash && !from && !guest) {
        have_hash = prospero_surf_image_raw_hash(cp, vmid, img, low,
                                                 first + levels - low,
                                                 img->base_array, &raw_hash,
                                                 &raw_len);
    }
    if (from) {
        gpu_frame_mark("tex-from-buf", img->base, from->contents, 0, 0);
        memset(&watch, 0, sizeof(watch));       /* memory is not it */
        memset(&key_watch, 0, sizeof(key_watch));
    }
    if (!range_len) {
        texture_range(s, &range, &range_len);
    }
    t->has_range = range_len != 0;
    t->range_base = range;
    t->range_len = range_len;
    t->phys_len = 0;
    if (s->span && !(img->compressed && img->meta)) {
        ProsperoPhysRun pr[2];

        if (prospero_cp_phys_runs(cp, vmid, s->start, s->span, pr, 2) == 1 &&
            pr[0].hi - pr[0].lo >= s->span) {
            t->phys_lo = pr[0].lo;
            t->phys_len = pr[0].hi - pr[0].lo;
            t->phys_stamp = prospero_cp_map_stamp(cp);
        }
    }
    if (img->compressed && img->meta && range_len) {
        t->meta_base = img->meta;
        t->meta_len = prospero_surf_image_key_bytes(img, range_len);
    } else {
        t->meta_base = t->meta_len = 0;
    }
    t->from = from ? from->contents : 0;
    t->guest = guest;
    t->live = !s->guard_nonpositive;
    t->stale = from != NULL;
    t->rt_array = false;
    t->has_hash = have_hash;
    t->content_hash = raw_hash;
    t->content_len = raw_len;
    t->watch = watch;
    t->fast.round = 0;
    if (watch.epoch && range_len) {
        prospero_cp_watch_fast_record(cp, vmid, range, range_len, &t->fast);
    }
    t->key_watch = key_watch;
    t->vmid = vmid;
    memcpy(t->tsharp, s->tsharp, sizeof(t->tsharp));
    g_pvk.texture_key[t - g_pvk.textures] = s->tsharp[0];
    *th = (uint16_t)(t - g_pvk.textures);
    t->used_by = g_pvk.serial;
    t->uploaded_serial = g_pvk.serial;
    s->view = t->image.view;
    return NULL;
}

void pvk_abort_cmd(VkDeviceSize arena_from)
{
    uint32_t i;

    g_pvk.bind_buf = 0;
    if (!g_side_open && g_batch.open) {
        g_batch.open = false;
        g_batch.recording = false;
        g_batch.pass_open = false;
        g_batch.ops = 0;
        g_batch.nchecks = 0;
        g_batch.zpass_cp = NULL;
        g_batch.has_zpass = false;
    }
    if (g_pvk.ready) {
        g_pvk.end_command_buffer(g_pvk.cmd);
    }
    g_time.open[time_index()] = false;
    g_pvk.arena_used = arena_from;
    g_lap.refused = false;
    g_tex_inval_gen++;
    g_op_seq++;
    pvk_guest_abort();
    for (i = 0; i < g_pvk.textures_top; i++) {
        PvkTexture *c = &g_pvk.textures[i];

        if (c->uploaded_serial == g_pvk.serial) {
            c->live = false;
            c->stale = false;
            c->rt_array = false;
            c->has_hash = false;
            c->image.undefined = true;
            c->uploaded_serial = 0;
        } else if (c->rt_array && c->rt_arr) {
            memset(c->rt_arr->slice_seq, 0, sizeof(c->rt_arr->slice_seq));
        }
    }
    for (i = 0; i < VTX_CACHE; i++) {
        if (g_vtx[i].uploaded_serial == g_pvk.serial) {
            vtx_ht_remove(&g_vtx[i]);
            g_vtx[i].valid = false;
            g_vtx[i].fast.round = 0;
            g_vtx[i].uploaded_serial = 0;
        }
    }
    for (i = 0; i < ARRAY_SIZE(g_learned); i++) {
        if (g_learned[i].copy &&
            g_learned[i].copy->uploaded_serial == g_pvk.serial) {
            page_copy_forget(g_learned[i].copy);
            g_learned[i].copy->uploaded_serial = 0;
        }
    }
    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        if (g_img[i].copy_serial == g_pvk.serial) {
            g_img[i].image_old = true;
            g_img[i].copy_serial = 0;
        }
    }
}

static void pvk_textures_sync_gen(void)
{
    static uint32_t tex_gen;
    uint32_t gen = qatomic_read(&prospero_gpu_texture_gen);

    if (gen != tex_gen) {
        tex_gen = gen;
        pvk_textures_invalidate();
    }
}

/*
 * The arena space a stage needs. A material can use two dozen compressed
 * textures. Those that are cached need no space; if the others need more than
 * the arena should hold at once, they are uploaded here, a part at a time.
 * Neither compressed images nor arrays and volumes are read from a target or a
 * stored image, so the order against pvk_stage_bind() does not matter.
 */
VkDeviceSize pvk_stage_preload(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s)
{
    const VkDeviceSize part = 128u * MiB;
    static int64_t least = -1;
    uint32_t i, k, n = s->spv.nimages;
    VkDeviceSize total;

    if (n > 0) {
        pvk_textures_sync_gen();
    }
    for (i = 0; i < n; i++) {
        PvkStageImage *t = &s->image[i];

        t->uploaded = false;
        t->slices_new = 0;
        t->cached_view = 0;
        t->cached_gen = 0;
        t->cached_pa = 0;
        t->cached_len = 0;
        /*
         * Fast O(1) resident texture check: already-live non-stale textures
         * need zero arena space, avoiding redundant image_detile_bytes() work
         * in pvk_stage_arena_bytes() on every draw.
         */
        if (t->img.base && !t->guard_nonpositive) {
            uint16_t idx = g_tex_hint[tex_hint_idx(vmid, t->tsharp[0], t->kind)];

            if (idx < g_pvk.textures_top &&
                g_pvk.texture_key[idx] == t->tsharp[0]) {
                PvkTexture *c = &g_pvk.textures[idx];

                if (c->live && !c->stale && c->vmid == vmid &&
                    c->image.kind == t->kind &&
                    texture_same(c->tsharp, t->tsharp)) {
                    c->used_by = g_pvk.serial;
                    t->uploaded = true;
                    if (t->img.bc || !res_tex_maybe(t->img.base)) {
                        t->cached_view = c->image.view;
                        t->cached_gen = g_tex_inval_gen;
                    }
                    if (c->phys_len && c->phys_len >= t->span &&
                        !(t->img.compressed && t->img.meta) &&
                        prospero_cp_map_unchanged(cp, vmid, c->phys_stamp)) {
                        t->cached_pa = c->phys_lo;
                        t->cached_len = c->phys_len;
                    }
                }
            }
        }
    }
    vtx_find(cp, vmid, s);
    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].pages && !pages_keep(cp, vmid, s, &s->buf[i])) {
            /* Now, as reading may store what only the host GPU has. */
            g_free(g_pages_copy);
            g_pages_copy = g_malloc0(s->buf[i].bytes);
            s->pages_why = pages_fill(cp, vmid, s->buf[i].pages, g_pages_copy);
        }
    }
    total = pvk_stage_arena_bytes(s);
    if (n == 0) {
        return total;
    }
    if (least < 0) {
        /* PROSPERO_VK_PRELOAD_MIN, for tests: 0 looks at small ones too. */
        const char *e = getenv("PROSPERO_VK_PRELOAD_MIN");

        least = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT32_MAX) : 8 * MiB;
    }
    if (total <= least) {
        return total;
    }
    for (i = 0; i < n; i++) {
        PvkStageImage *t = &s->image[i];

        if (!t->img.base || t->guard_nonpositive || t->uploaded) {
            continue;
        }
        if (t->kind == RDNA_VIEW_2D && !t->img.bc) {
            t->uploaded = (pvk_bind_rt_views &&
                           pvk_draw_resident_hits(&t->img)) ||
                          store_img_view_hits(cp, vmid, &t->img) ||
                          pvk_draw_slot_hits(cp, vmid, &t->img) ||
                          texture_fresh(cp, vmid, t) != NULL;
        } else {
            if (t->kind == RDNA_VIEW_2D_ARRAY && !t->img.bc &&
                !(t->img.compressed && t->img.meta) &&
                t->slices >= 2u && t->slices <= 64u) {
                uint32_t sgen = pvk_draw_slot_gen();
                bool hit = pvk_draw_slot_array_any(cp, vmid, &t->img,
                                                   t->slices);

                t->rt_array_gen = sgen;
                t->rt_array_hit = hit;
                if (hit) {
                    t->uploaded = true;
                    continue;
                }
            }
            t->uploaded = texture_fresh(cp, vmid, t) != NULL;
            if (!t->uploaded && t->kind == RDNA_VIEW_2D_ARRAY) {
                texture_array_state(cp, vmid, t);
            }
        }
    }
    total = pvk_stage_arena_bytes(s);
    if (total <= part) {
        return total;
    }
    for (i = 0; total > part && i < n;) {
        uint8_t todo[RDNA_SPIRV_MAX_IMAGES];
        VkDeviceSize bytes = 0;
        uint32_t ntodo = 0;
        VkCommandBuffer cmd;

        for (; i < n; i++) {
            PvkStageImage *t = &s->image[i];
            VkDeviceSize need;

            if (!t->img.base || !t->img.bc || t->guard_nonpositive ||
                t->uploaded) {
                continue;
            }
            need = stage_image_bytes(t);
            if (ntodo && bytes + need > part) {
                break;
            }
            bytes += need;
            todo[ntodo++] = i;
        }
        if (!ntodo || !pvk_arena_reserve(bytes)) {
            break;
        }
        cmd = pvk_begin();
        for (k = 0; k < ntodo; k++) {
            s->image[todo[k]].uploaded =
                !texture_for(cp, vmid, cmd, &s->image[todo[k]]);
        }
        if (!pvk_submit_wait()) {
            for (k = 0; k < ntodo; k++) {
                s->image[todo[k]].uploaded = false;
            }
            pvk_textures_invalidate();
            break;
        }
    }
    return pvk_stage_arena_bytes(s);
}

void pvk_batch_leaves(void)
{
    if (!g_side_open && g_batch.open) {
        g_batch.leaves = true;
    }
}

static bool range_left(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                       uint64_t len)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    int n;

    if (!len) {
        return false;
    }
    n = prospero_cp_phys_runs(cp, vmid, va, len, run, PVK_RES_RUNS);
    return n <= 0 || runs_pending(run, n);
}

/* True when fill_buffer() will hit a current resident DIRECT/DIRECT2 image. */
static bool store_img_hit_direct(ProsperoGpuCp *cp, uint8_t vmid,
                                 const PvkStageBuffer *buf, bool need_pending)
{
    ProsperoSurfPlane geo;
    PvkStoreImage *e;
    uint32_t kind = 0;

    if (!store_img_enabled() || !buf->span || buf->layers ||
        (!store_img_direct(buf) && !store_img_direct_ext(buf, NULL) &&
         !store_img_direct_byte(buf) && !store_img_direct2(buf, &kind)) ||
        !store_img_plane(&buf->img, &geo)) {
        return false;
    }
    e = store_img_find(vmid, &buf->img, &geo);
    return e && (!need_pending || e->pending) && store_img_current(cp, e);
}

/*
 * True when res_buf_get() for this buffer cannot trigger a side-submit
 * (res_buf_store on a pending/storing slot).
 */
static bool res_buf_check_no_side(ProsperoGpuCp *cp, uint8_t vmid,
                                  const RdnaSpirvBuffer *b,
                                  const PvkStageBuffer *buf,
                                  uint32_t *res_misses,
                                  bool *slots_scanned,
                                  uint32_t *empty_slots,
                                  bool *lru_clean)
{
    PvkResBuf *o = res_ht_find(vmid, buf->base, buf->span, false);

    if (o && (o->valid || o->pending)) {
        if (o->valid && res_buf_current(cp, o) &&
            (!b->written || (o->has_shadow && o->nruns > 0))) {
            return true;
        }
        return !o->pending && !o->storing;
    }
    (*res_misses)++;
    if (!*slots_scanned) {
        const PvkResBuf *lru = NULL;
        uint32_t k, empty = 0;

        for (k = 0; k < PVK_RES_BUFS; k++) {
            const PvkResBuf *r = &g_res[k];

            if (!r->valid && !r->pending && !r->storing) {
                empty++;
                if (empty >= RDNA_SPIRV_MAX_BUFFERS) {
                    break;
                }
            } else if (!empty && (!lru || r->stamp < lru->stamp)) {
                lru = r;
            }
        }
        *empty_slots = empty;
        *lru_clean = !empty && lru && !lru->pending && !lru->storing;
        *slots_scanned = true;
    }
    if (*res_misses <= *empty_slots) {
        return true;
    }
    return *empty_slots == 0 && *res_misses == 1u && *lru_clean;
}

static bool batch_reads_pending(ProsperoGpuCp *cp, uint8_t vmid,
                                const PvkStage *s, bool need_leaves)
{
    uint32_t i, k;

    if (g_side_open || !g_batch.open || (need_leaves && !g_batch.leaves) ||
        !prospero_gpu_pending_hit(0, UINT64_MAX)) {
        return false;
    }
    for (i = 0; i < s->spv.nbuffers; i++) {
        const RdnaSpirvBuffer *sb = &s->spv.buffers[i];
        const PvkStageBuffer *b = &s->buf[i];

        if (!b->res && !b->kept && !b->pages && b->span) {
            if (sb->image) {
                if (g_img_bind && store_img_hit_direct(cp, vmid, b, true)) {
                    continue;
                }
            } else if (!sb->typed && (!sb->raw_ptr || sb->written) &&
                       res_buf_enabled() && b->span <= PVK_RES_MAX) {
                PvkResBuf *o = res_ht_find(vmid, b->base, b->span, false);

                if (o && o->valid) {
                    if (o->pending) {
                        if (res_buf_current(cp, o) &&
                            (!sb->written || (o->has_shadow && o->nruns > 0))) {
                            continue;
                        }
                    } else if (o->nruns > 0 && res_buf_current(cp, o)) {
                        if (!runs_pending(o->run, o->nruns)) {
                            continue;
                        }
                        return true;
                    }
                }
            }
            if (range_left(cp, vmid, b->base, b->span)) {
                return true;
            }
        }
        for (k = 0; b->pages && !b->kept && k < b->pages->len; k++) {
            if (range_left(cp, vmid,
                           (uint64_t)g_array_index(b->pages, uint32_t, k) << 12,
                           4096u)) {
                return true;
            }
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        const PvkStageImage *t = &s->image[i];

        if (!t->img.base || t->guard_nonpositive) {
            continue;
        }
        if (t->cached_len) {
            if (!prospero_gpu_pending_hit(t->cached_pa, t->cached_len)) {
                continue;
            }
        } else if (!range_left(cp, vmid, t->start, t->span) &&
                   !(t->img.compressed && t->img.meta &&
                     range_left(cp, vmid, t->img.meta,
                                prospero_surf_image_key_bytes(&t->img,
                                                              t->span)))) {
            continue;
        }
        /* Those are sampled where they are. */
        if (t->kind == RDNA_VIEW_2D && !t->img.bc &&
            ((pvk_bind_rt_views && pvk_draw_resident_hits(&t->img)) ||
             store_img_view_hits(cp, vmid, &t->img) ||
             pvk_draw_slot_hits(cp, vmid, &t->img))) {
            continue;
        }
        return true;
    }
    return false;
}

bool pvk_batch_reads_left(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s)
{
    return batch_reads_pending(cp, vmid, s, true);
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
    uint64_t clk = s->spv.uses_time
        ? (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10u : 0;
    VkDescriptorBufferInfo ubo = {
        .buffer = bind_buffer(),
        .range = RDNA_SPIRV_UBO_DWORDS * 4u,
    };
    PvkWrites wr = { .nw = 0 };
    const char *why;
    uint8_t *map;
    uint32_t i;

    if (s->spv.nimages > 0) {
        pvk_textures_sync_gen();
    }
    if (prospero_capturing(vmid)) {
        for (i = 0; i < s->spv.nimages; i++) {
            prospero_capture_image(&s->image[i].img, set, false);
        }
        for (i = 0; i < s->spv.nbuffers; i++) {
            const PvkStageBuffer *b = &s->buf[i];

            if (s->spv.buffers[i].image) {
                prospero_capture_image(&b->img, set, true);
            } else {
                prospero_capture_buffer(cp, vmid, set, b->base, b->span,
                                        b->stride, s->spv.buffers[i].written,
                                        !g_img_bind);
            }
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        bool plain = s->image[i].kind == RDNA_VIEW_2D && !s->image[i].img.bc;
        bool guard = s->image[i].guard_nonpositive;
        if (!pvk_bind_rt_views && !guard && s->image[i].cached_view &&
            s->image[i].cached_gen == g_tex_inval_gen &&
            s->image[i].cached_len &&
            !prospero_gpu_pending_hit(s->image[i].cached_pa,
                                      s->image[i].cached_len)) {
            s->image[i].view = s->image[i].cached_view;
            continue;
        }
        if (plain && pvk_bind_rt_views && s->image[i].img.base) {
            /* perf-max: read a resident target from its host image */
            bool matched, owned = false;
            VkImageView v = pvk_draw_resident_view(&s->image[i].img,
                                                   &matched, &owned);
            if (v) {
                s->image[i].own_view = owned ? v : 0;
                s->image[i].view = v;
                if (guard) {
                    return "PS guard needs resident target readback";
                }
                continue;
            }
            if (matched) {
                return "resident target view creation failed";
            }
        }
        if (plain && s->image[i].img.base) {
            /* perf-max: what an earlier dispatch stored, still on the host */
            bool owned = false;
            VkImageView v = store_img_view(cp, vmid, cmd, &s->image[i].img,
                                           &owned);

            if (v) {
                s->image[i].own_view = owned ? v : 0;
                s->image[i].view = v;
                if (guard) {
                    return "PS guard needs stored image readback";
                }
                continue;
            }
        }
        if (plain && s->image[i].img.base) {
            /* perf-max: a parked target, stored to memory or not */
            bool owned = false;
            VkImageView v = pvk_draw_slot_view(cp, vmid, &s->image[i].img,
                                               &owned);

            if (v) {
                s->image[i].own_view = owned ? v : 0;
                s->image[i].view = v;
                if (guard) {
                    return "PS guard needs parked target readback";
                }
                continue;
            }
        }
        if (s->image[i].cached_view &&
            s->image[i].cached_gen == g_tex_inval_gen) {
            s->image[i].view = s->image[i].cached_view;
            continue;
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
    if (!pvk_arena_alloc(RDNA_SPIRV_UBO_DWORDS * 4u, &ubo.offset, &map)) {
        return "arena exhausted";
    }
    {
        uint32_t *um = (uint32_t *)map;

        memcpy(um + RDNA_SPIRV_UBO_USER, s->user, sizeof(s->user));
        for (i = 0; i < s->spv.nbuffers; i++) {
            um[RDNA_SPIRV_UBO_BUFSIZE + i] = s->buf[i].size_word;
        }
        um[RDNA_SPIRV_UBO_TIME] = (uint32_t)clk;
        um[RDNA_SPIRV_UBO_TIME + 1u] = (uint32_t)(clk >> 32);
        um[RDNA_SPIRV_UBO_PC] = (uint32_t)s->pgm_addr;
        um[RDNA_SPIRV_UBO_PC + 1u] = (uint32_t)(s->pgm_addr >> 32);
        if (s->spv.nnodes) {
            memcpy(um + RDNA_SPIRV_UBO_NODES, s->values,
                   s->spv.nnodes * 4u);
        }
        if (prospero_capturing(vmid)) {
            prospero_capture_words("constants", set, um,
                                   RDNA_SPIRV_UBO_NODES + s->spv.nnodes);
        }
    }
    pvk_arena_mirror_add(ubo.offset,
                         ROUND_UP((RDNA_SPIRV_UBO_NODES + s->spv.nnodes) * 4u,
                                  16u),
                         true, false);
    batch_buffer(&wr, set, RDNA_SPIRV_BIND_UBO,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &ubo);

    for (i = 0; i < s->spv.nbuffers; i++) {
        VkDescriptorBufferInfo info = {
            bind_buffer(), s->buf[i].offset, s->buf[i].bytes
        };
        if (s->buf[i].direct) {
            info.buffer = s->buf[i].store->linear.buf;
            info.offset = 0;
        } else if (s->buf[i].res) {
            info.buffer = s->buf[i].res->dev.buf;
            info.offset = 0;
        } else if (s->buf[i].kept) {
            info.buffer = s->buf[i].kept->dev.buf;
            info.offset = 0;
        } else if (s->buf[i].vtx) {
            info.buffer = s->buf[i].vtx->dev.buf;
            info.offset = 0;
        } else {
            pvk_arena_mirror_add(s->buf[i].offset, s->buf[i].bytes,
                                 !s->buf[i].cleared,
                                 s->spv.buffers[i].written &&
                                 !s->buf[i].store);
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
    if (s->spv.has_loop || s->spv.uses_lds || s->spv.uses_pages) {
        VkDeviceSize bytes = s->spv.uses_pages ? RDNA_SPIRV_STATUS_WORDS * 4u
                                               : 16u;
        VkDescriptorBufferInfo info = { bind_buffer(), 0, bytes };
        if (!pvk_arena_alloc(bytes, &info.offset, &map)) {
            return "arena exhausted";
        }
        memset(map, 0, bytes);
        s->status_offset = info.offset;
        pvk_arena_mirror_add(info.offset, bytes, true, true);
        batch_buffer(&wr, set, RDNA_SPIRV_BIND_STATUS,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info);
    }
    g_pvk.update_sets(g_pvk.dev, wr.nw, wr.w, 0, NULL);
    return NULL;
}

void pvk_stage_rebind_buffer(uint32_t set, uint32_t slot,
                             const PvkStageBuffer *like)
{
    VkDescriptorBufferInfo info = { bind_buffer(), like->offset, like->bytes };

    if (like->res) {
        info.buffer = like->res->dev.buf;
        info.offset = 0;
    }
    write_set(set, RDNA_SPIRV_BIND_BUFFER + slot,
              VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &info, NULL);
}

void pvk_stage_reset(PvkStage *s)
{
    s->spv.words = NULL;
    s->spv.count = 0;
    s->spv.capacity = 0;
    s->spv.nnodes = 0;
    s->spv.nguards = 0;
    s->spv.nbuffers = 0;
    s->spv.nimages = 0;
    memset(&s->spv.mrt_written, 0,
           sizeof(s->spv) - offsetof(RdnaSpirvModule, mrt_written));
    s->spv_owner = NULL;
    s->spv_hash = 0;
    s->spv_mod = 0;
    s->pgm_addr = 0;
    memset(s->user, 0, sizeof(s->user));
    s->status_offset = 0;
    s->learned = NULL;
    s->picks = NULL;
    s->pick_key = 0;
    s->pages_why = NULL;
    memset(s->cs_dim, 0, sizeof(s->cs_dim));
    memset(s->cs_local, 0, sizeof(s->cs_local));
}

void pvk_stage_release(PvkStage *s)
{
    uint32_t nb = MIN(s->spv.nbuffers, (uint32_t)RDNA_SPIRV_MAX_BUFFERS);
    uint32_t ni = MIN(s->spv.nimages, (uint32_t)RDNA_SPIRV_MAX_IMAGES);
    uint32_t nn = MIN(s->spv.nnodes, (uint32_t)RDNA_SPIRV_MAX_NODES);
    uint32_t i;

    for (i = 0; i < nb; i++) {
        shadow_put(s->buf[i].shadow);
        s->buf[i].shadow = NULL;
    }
    for (i = 0; i < ni; i++) {
        if (s->image[i].own_view) {
            pvk_view_retire(s->image[i].own_view);
            s->image[i].own_view = 0;
        }
    }
    if (nb) {
        memset(s->buf, 0, nb * sizeof(s->buf[0]));
    }
    if (ni) {
        memset(s->image, 0, ni * sizeof(s->image[0]));
    }
    if (nn) {
        memset(s->node_addr, 0, nn * sizeof(s->node_addr[0]));
    }
    if (s->spv_owner) {
        s->spv_owner->borrowers--;
        s->spv_owner = NULL;
        s->spv.words = NULL;
    } else {
        rdna_spirv_free(&s->spv);
    }
    pvk_stage_reset(s);
}

/* ----------------------------------------------------------------- compute */

typedef struct PvkComputePipeline {
    uint64_t hash;
    uint64_t used;
    VkPipeline pipe;
} PvkComputePipeline;

VkPipeline pvk_compute_build(VkShaderModule mod, bool full_subgroups,
                             VkPipelineCache cache)
{
    ProsperoVkRequiredSubgroupSize size = {
        .sType = 1000225001 /* REQUIRED_SUBGROUP_SIZE_CREATE_INFO */,
        .requiredSubgroupSize = 32,
    };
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

    if (full_subgroups) {
        ci.stage.pNext = &size;
        ci.stage.flags = 2u /* REQUIRE_FULL_SUBGROUPS */;
    }
    return g_pvk.create_compute_pipelines(g_pvk.dev, cache, 1, &ci, NULL,
                                          &pipe) == VK_SUCCESS ? pipe : 0;
}

static VkPipeline compute_pipeline(VkShaderModule mod, uint64_t hash,
                                   const RdnaSpirvModule *spv)
{
    static PvkComputePipeline cache[PVK_MAX_MODULES];
    static uint16_t hint[1024];
    static uint32_t n;
    static uint64_t age;
    uint16_t *h = &hint[(hash ^ (hash >> 32)) & 1023u];
    VkPipeline pipe;
    uint32_t i;

    if (*h < n && cache[*h].hash == hash) {
        cache[*h].used = ++age;
        return cache[*h].pipe;
    }
    for (i = 0; i < n; i++) {
        if (cache[i].hash == hash) {
            *h = (uint16_t)i;
            cache[i].used = ++age;
            return cache[i].pipe;
        }
    }
    pipe = pvk_compute_pipeline(mod, hash, spv);
    if (pipe) {
        uint32_t slot = 0;

        if (n == ARRAY_SIZE(cache)) {
            for (i = 1; i < n; i++) {
                if (cache[i].used < cache[slot].used) {
                    slot = i;
                }
            }
            pvk_pipeline_retire(cache[slot].pipe);
        } else {
            slot = n++;
        }
        cache[slot] = (PvkComputePipeline){ .hash = hash, .used = ++age,
                                           .pipe = pipe };
        *h = (uint16_t)slot;
    }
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
            for (uint32_t k = 0; s->buf[i].pages && k < s->buf[i].pages->len;
                 k++) {
                uint32_t page = g_array_index(s->buf[i].pages, uint32_t, k);

                if (ranges_overlap(out->base, out->span,
                                   (uint64_t)page << 12, 4096u)) {
                    return "written buffer aliases memory read by pointer";
                }
            }
        }
        for (i = 0; i < s->spv.nimages; i++) {
            /*
             * An image worked on in place: textures hold what was there before
             * the dispatch, all that a program loading first can count on.
             */
            if (s->spv.buffers[w].image &&
                !((s->spv.buffers[w].image_reload >> i) & 1u)) {
                continue;
            }
            if (ranges_overlap(out->base, out->span, s->image[i].start,
                               s->image[i].span)) {
                uint64_t start, size, dst, bytes;

                /* The bounding range may include unrelated mip levels. */
                if (s->spv.buffers[w].image &&
                    prospero_surf_image_view_range(&out->img, &dst, &bytes) &&
                    dst == out->base && bytes == out->span &&
                    prospero_surf_image_view_range(&s->image[i].img,
                                                   &start, &size) &&
                    (!ranges_overlap(out->base, out->span, start, size) ||
                     prospero_surf_image_tail_disjoint(&out->img,
                                                       &s->image[i].img))) {
                    continue;
                }
                if (out->layers && s->spv.buffers[w].image &&
                    prospero_surf_levels_disjoint(&out->img,
                                                  &s->image[i].img)) {
                    continue;
                }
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

static bool write_back_typed(ProsperoGpuCp *cp, uint8_t vmid,
                             const RdnaSpirvBuffer *ref,
                             const PvkStageBuffer *b, const uint8_t *rec)
{
    const bool half = format_is_half4(&b->fmt);
    g_autoptr(GByteArray) run = g_byte_array_new();
    uint64_t run_at = 0;
    uint32_t r, i;

    if (ref->image) {
        static unsigned logged;
        uint32_t marked;

        if (!(b->layers ?
              prospero_surf_layers_store_marked(cp, vmid, &b->img, b->layers,
                                                rec,
                                                RDNA_SPIRV_STORE_RECORD_DWORDS,
                                                &marked) :
              prospero_surf_image_store_marked(cp, vmid, &b->img, rec,
                                               b->packed ?
                                               RDNA_SPIRV_IMAGE_PACKED_DWORDS :
                                               RDNA_SPIRV_STORE_RECORD_DWORDS,
                                               &marked))) {
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: image store "
                          "fault at 0x%" PRIx64 "\n", b->base);
            return false;
        } else if (logged < 64u) {
            logged++;
            qemu_log_mask(LOG_UNIMP, "prospero-vk: shader stored %u texels "
                          "of a %ux%u image, format %u mode %u\n", marked,
                          b->img.width, b->img.height, b->img.format,
                          b->img.sw_mode);
        }
        return true;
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
                return false;
            }
        }
        return true;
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
                return false;
            }
        }
        if (!run->len) {
            run_at = at;
        }
        g_byte_array_append(run, raw, b->fmt.bytes);
    }
    return write_back_run(cp, vmid, b, run_at, run);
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

/* Does the CPU have to copy what the shader wrote to this buffer? */
static bool buffer_needs_writeback(const RdnaSpirvBuffer *ref,
                                   const PvkStageBuffer *b)
{
    /* Resident ones are stored when something needs them. */
    return !b->res && !b->store && !b->put && ref->written &&
           (ref->typed_store || b->shadow);
}

/*
 * `arena`: the host arena that holds what the shader left. False when guest
 * memory could not take all of it.
 */
static bool writeback_buffer(ProsperoGpuCp *cp, uint8_t vmid,
                             const RdnaSpirvBuffer *ref,
                             const PvkStageBuffer *b, const uint8_t *arena)
{
    const uint8_t *now = arena + b->offset;
    uint64_t off = 0;

    if (!buffer_needs_writeback(ref, b)) {
        return true;
    }
    if (ref->typed_store) {
        return write_back_typed(cp, vmid, ref, b, now);
    }
    /* The merge works on whole dwords only. */
    if (cs_merge_enabled() && QEMU_IS_ALIGNED(b->base | b->span, 4)) {
        if (!prospero_cp_mem_merge(cp, vmid, b->base, now, b->shadow,
                                   b->span)) {
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: write-back fault"
                          " at 0x%" PRIx64 "\n", b->base);
            return false;
        }
        return true;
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
        if (!prospero_cp_mem_rw(cp, vmid, b->base + off, (void *)(now + off),
                                (unsigned)(run - off), true)) {
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: write-back fault"
                          " at 0x%" PRIx64 "\n", b->base + off);
            return false;
        }
        off = run;
    }
    return true;
}

bool pvk_stage_writeback(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s)
{
    bool ok = true;
    uint32_t w;

    for (w = 0; w < s->spv.nbuffers; w++) {
        ok &= writeback_buffer(cp, vmid, &s->spv.buffers[w], &s->buf[w],
                               g_pvk.arena.map);
    }
    return ok;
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
            VkBufferCopy c = {
                restore ? r->part : 0, restore ? 0 : r->part, r->span
            };

            g_pvk.cmd_copy_buffer(cmd, r->dev.buf, r->dev.buf, 1, &c);
            any = true;
        }
    }
    return any;
}

/*
 * What the program may have written of a buffer: the rest is as it is in
 * memory, and whoever reads that does not have to wait for the program. RE3
 * culls on the host GPU: it counts in 32 bytes of a table that the CP has just
 * written, and the CP needs a pointer from another part of it for the next
 * dispatch. It waited for all the work before, 13 ms a frame (run 521).
 * PROSPERO_VK_STORE_WINDOW=0: all of the buffer.
 */
static void res_buf_newer(PvkResBuf *s, const RdnaSpirvBuffer *b,
                          const PvkStageBuffer *buf)
{
    static int on = -1;
    uint64_t lo = 0, hi = s->span, at = 0;
    int i;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_STORE_WINDOW"), "0") != 0;
    }
    /*
     * With an index there has to be one record alone: any other is out of
     * range, also where the offset wraps, if the stride is a power of two.
     */
    if (on && s->direct && !b->typed && !b->raw_ptr && !b->image && !b->pages &&
        !b->ptr_bytes && !b->store_any && b->store_hi &&
        (!b->store_index || (is_power_of_2(buf->stride) &&
                             s->span <= buf->stride &&
                             b->store_hi <= buf->stride)) &&
        b->store_lo < s->span) {
        lo = b->store_lo;
        hi = MIN(s->span, b->store_hi);
    }
    if (s->pending) {
        lo = MIN(lo, s->new_lo);
        hi = MAX(hi, s->new_hi);
    }
    s->new_lo = lo;
    s->new_hi = hi;
    s->nnew = 0;
    for (i = 0; i < s->nruns; i++) {
        uint64_t len = s->run[i].hi - s->run[i].lo;
        uint64_t a = MAX(lo, at), z = MIN(hi, at + len);

        if (a < z) {
            s->new_run[s->nnew++] = (ProsperoPhysRun){
                s->run[i].lo + a - at, s->run[i].lo + z - at,
            };
        }
        at += len;
    }
}

/* It ran: its written resident buffers are now newer than memory. */
static void res_buf_written(const PvkStage *s)
{
    bool any = false;
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->buf[i].res && s->spv.buffers[i].written) {
            s->buf[i].res->frame_owner = gpu_frame_owner();
            res_buf_newer(s->buf[i].res, &s->spv.buffers[i], &s->buf[i]);
            res_set_pending(s->buf[i].res, true);
            res_set_contents(s->buf[i].res, ++g_res_contents);
            s->buf[i].res->lazy = res_tex_enabled() &&
                                  res_tex_known(s->buf[i].res);
            any = true;
        }
    }
    if (any) {
        pvk_publish_pending();
    }
}

void pvk_stage_kept(const PvkStage *s)
{
    res_buf_written(s);
}

/* Does the CPU have to put something into memory after it? */
bool pvk_stage_needs_writeback(const PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (buffer_needs_writeback(&s->spv.buffers[i], &s->buf[i])) {
            return true;
        }
    }
    return false;
}

static void stage_invalidate_textures(uint8_t vmid,
                                      const RdnaSpirvBuffer *refs,
                                      const PvkStageBuffer *bufs,
                                      uint32_t nbuffers)
{
    uint32_t i;

    for (i = 0; i < nbuffers; i++) {
        const RdnaSpirvBuffer *ref = &refs[i];
        const PvkStageBuffer *b = &bufs[i];

        if (!ref->written) {
            continue;
        }
        if (ref->image && b->img.base && !b->layers) {
            uint64_t start, size;

            prospero_surf_image_range(&b->img, &start, &size);
            pvk_textures_invalidate_range(vmid, start, size);
            if (b->img.compressed && b->img.meta && size) {
                pvk_textures_invalidate_range(
                    vmid, b->img.meta,
                    prospero_surf_image_key_bytes(&b->img, size));
            }
        } else if (b->span) {
            pvk_textures_invalidate_range(vmid, b->base, b->span);
        }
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
/*
 * Programs: the runs that were looked at for nothing, less some for each that
 * was not needed. With too many they are not looked at again: what they store
 * then goes to memory without the CPU. RE3 fills memory with one program, two
 * of whose twelve runs a frame are repeats.
 */
#define CS_SAME_TRIES 16u
#define CS_SAME_GAIN  4u
static GHashTable *g_cs_changes;

static void cs_same_result(const GByteArray *key, bool skipped)
{
    uint64_t hash;
    uint32_t n;

    if (!g_cs_changes) {
        g_cs_changes = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                             g_free, NULL);
    }
    memcpy(&hash, key->data, sizeof(hash));
    n = GPOINTER_TO_UINT(g_hash_table_lookup(g_cs_changes, &hash));
    g_hash_table_replace(g_cs_changes, g_memdup2(&hash, sizeof(hash)),
                         GUINT_TO_POINTER(skipped
                                          ? n - MIN(n, CS_SAME_GAIN)
                                          : MIN(n + 1u, CS_SAME_TRIES)));
}

/* Would looking at the memory of the stage wait for the host GPU? */
static bool cs_same_waits(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s)
{
    ProsperoPhysRun run[PVK_RES_RUNS];
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        int n = !s->buf[i].span ? 0
                : prospero_cp_phys_runs(cp, vmid, s->buf[i].base,
                                        s->buf[i].span, run, PVK_RES_RUNS);

        if (n < 0 || (n && runs_pending(run, n))) {
            return true;
        }
    }
    return false;
}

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
static GByteArray *cs_same_key(ProsperoGpuCp *cp, uint8_t vmid, uint64_t hash,
                               const uint32_t dim[3], const PvkStage *s)
{
    uint64_t total = 0, head[2] = { hash, vmid };
    GByteArray *key;
    uint32_t i;

    if (!cs_same_enabled() || s->spv.nimages || s->spv.uses_time ||
        s->spv.uses_pages ||
        !s->spv.nbuffers) {
        return NULL;
    }
    for (i = 0; i < s->spv.nbuffers; i++) {
        const PvkStageBuffer *b = &s->buf[i];

        /* Reading one that is kept in VRAM would store it. */
        if ((!s->spv.buffers[i].typed && res_buf_enabled() &&
             (b->span >= res_buf_min() ||
              (s->spv.buffers[i].written && res_small_enabled() &&
               pvk_guest_on() && !(b->base & 3u) &&
               b->bytes <= ROUND_UP(b->span, 256u)))) ||
            /* A resident image changes without its memory changing. */
            (s->spv.buffers[i].image && store_img_enabled())) {
            return NULL;
        }
        total += b->span;
    }
    if (!total || total > CS_SAME_MAX ||
        (g_cs_changes &&
         GPOINTER_TO_UINT(g_hash_table_lookup(g_cs_changes, &hash)) >=
         CS_SAME_TRIES) || cs_same_waits(cp, vmid, s)) {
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
                                  const PvkStageBuffer *buf, uint32_t n)
{
    GByteArray *mem = g_byte_array_new();
    uint32_t i;

    for (i = 0; i < n; i++) {
        const PvkStageBuffer *b = &buf[i];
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

/* ------------------------------------------------------ queued dispatches */

/*
 * perf-max: a dispatch is submitted without waiting (a wait per dispatch kept
 * the CPU and the GPU from ever working at once). What the CPU has to copy to
 * guest memory is queued here, and done in submission order before anything
 * reads or writes that memory through the CP (its runs are published as
 * pending, so prospero_cp_* asks first) and before the guest is told that the
 * work finished. So a queued write-back is always newer than the pending
 * targets, buffers and images in the same memory. Under backend_lock.
 */
typedef struct PvkCsJob {
    uint64_t frame_owner;
    uint64_t trusted;           /* the program, if its status is still unread */
    VkDeviceSize status;
    PvkLearned *learned;        /* what it loads through pointers, if so */
    PvkPicks *picks;
    uint64_t learned_pgm, picks_id;
    ProsperoGpuCp *cp;
    uint8_t vmid;
    uint64_t value;             /* the timeline signals it when done */
    const uint8_t *arena;       /* where its results land */
    uint32_t nbuffers;
    RdnaSpirvBuffer ref[RDNA_SPIRV_MAX_BUFFERS];
    PvkStageBuffer buf[RDNA_SPIRV_MAX_BUFFERS];     /* owns the shadows */
    int nruns;                  /* guest-physical memory it has to write */
    ProsperoPhysRun run[PVK_CS_RUNS];
    GByteArray *same_key, *same_mem;    /* cs_same, or NULL */
    /* Not a dispatch, but one of these, copied to `at` in the arena... */
    PvkResBuf *res;
    PvkStoreImage *img;
    struct PvkRtSlot *slot;
    VkDeviceSize at;
    /* ...or what the guest is told once everything before it is done. */
    bool is_signal;
    ProsperoGpuSignal sig;
    /* ...or only that: the host GPU writes to guest memory by itself. */
    bool direct;
} PvkCsJob;

static struct {
    PvkCsJob *job[PVK_CS_JOBS]; /* the first n are queued, oldest first */
    uint32_t n;
    uint32_t non_direct;        /* queued jobs with !job->direct */
    uint64_t unwaited;          /* last dispatch not known done, 0: none */
    bool flushing;
    bool failed;                /* results lost: the next signal must fail */
    bool dropping;              /* a device reset */
} g_cs;

#define PVK_CS_NO_STORE UINT64_MAX      /* `at`: something newer was stored */

static void cs_bump_batch_value(uint64_t old_val, uint64_t new_val)
{
    uint32_t i;

    for (i = 0; i < g_cs.n; i++) {
        if (g_cs.job[i]->value == old_val) {
            g_cs.job[i]->value = new_val;
        }
    }
    if (g_cs.unwaited == old_val) {
        g_cs.unwaited = new_val;
    }
}

static void cs_jobs_init(void)
{
    static PvkCsJob jobs[PVK_CS_JOBS];
    uint32_t i;

    for (i = 0; i < PVK_CS_JOBS && !g_cs.job[i]; i++) {
        g_cs.job[i] = &jobs[i];
    }
}

/* The oldest `count` are done: their places come after the last one's. */
static void cs_jobs_free(uint32_t count)
{
    PvkCsJob *done[PVK_CS_JOBS];
    uint32_t rem = g_cs.n;

    memcpy(done, g_cs.job, count * sizeof(done[0]));
    if (rem) {
        memmove(g_cs.job, g_cs.job + count, rem * sizeof(g_cs.job[0]));
    }
    memcpy(g_cs.job + rem, done, count * sizeof(done[0]));
}

/* The next free job, empty. There must be one. */
static PvkCsJob *cs_job_new(ProsperoGpuCp *cp, uint8_t vmid)
{
    PvkCsJob *job = g_cs.job[g_cs.n];

    job->cp = cp;
    job->vmid = vmid;
    job->trusted = 0;
    job->learned = NULL;
    job->nbuffers = 0;
    job->nruns = 0;
    job->same_key = job->same_mem = NULL;
    job->res = NULL;
    job->img = NULL;
    job->slot = NULL;
    job->at = 0;
    job->is_signal = false;
    job->direct = false;
    return job;
}

static uint32_t cs_queued(void)
{
    return g_cs.n;
}

static bool cs_async_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_ASYNC");
        on = !(e && e[0] == '0');
    }
    /*
     * With PROSPERO_VK_CS_RANGES=0 a dispatch copies the whole arena back,
     * over what the next one's bindings put there.
     */
    return on && g_pvk.timeline && cs_ranges_enabled();
}

/* The CPU may write what this one reads once a signal says it is done. */
static void cs_unwaited(uint64_t value)
{
    g_cs.unwaited = value;
    if (value) {
        qatomic_set(&prospero_gpu_buffers_pending, 1);
    } else {
        pvk_publish_pending();
    }
}

bool pvk_cs_pending(void)
{
    return g_cs.n || g_cs.unwaited || g_cs.failed;
}

int pvk_cs_pending_runs(ProsperoPhysRun *out)
{
    int n = 0;
    uint32_t i;

    for (i = 0; i < g_cs.n; i++) {
        memcpy(out + n, g_cs.job[i]->run,
               g_cs.job[i]->nruns * sizeof(out[0]));
        n += g_cs.job[i]->nruns;
    }
    return n;
}

/*
 * A program with a loop reports whether that ended within the host's budget,
 * and waiting for the answer stalls everything: 100 ms of an RE3 frame. After
 * this many good runs the answer is read when the results are, and the
 * dispatch joins the queue. Should one fail after all, what it stored stays
 * as it is, which the log says, and the program is waited for from then on.
 * PROSPERO_VK_CS_TRUST sets the number; 0 always waits.
 */
static GHashTable *g_cs_good;           /* program: good runs, or -1 */

static bool cs_trusted(uint64_t hash)
{
    static int64_t need = -1;

    if (need < 0) {
        const char *e = getenv("PROSPERO_VK_CS_TRUST");
        need = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT32_MAX) : 32;
    }
    return need && g_cs_good &&
           GPOINTER_TO_INT(g_hash_table_lookup(g_cs_good, &hash)) >= need;
}

static void cs_ran(uint64_t hash, bool good)
{
    int runs;

    if (!g_cs_good) {
        g_cs_good = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                          NULL);
    }
    runs = GPOINTER_TO_INT(g_hash_table_lookup(g_cs_good, &hash));
    if (good && runs == INT32_MAX) {
        return;
    }
    g_hash_table_replace(g_cs_good, g_memdup2(&hash, sizeof(hash)),
                         GINT_TO_POINTER(good ? runs + 1 : 0));
}

static bool cs_wait(uint64_t value)
{
    VkSemaphoreWaitInfo wi;
    VkSemaphore sem[2];
    uint64_t val[2], now;

    if (!value || !g_pvk.ready) {
        return g_pvk.ready;
    }
    if (value <= g_timeline_seen && !qatomic_read(&g_send.failed)) {
        return true;
    }
    if (!g_side_open && g_batch.open && !g_batch.recording &&
        value >= g_batch.value && !pvk_batch_flush()) {
        return false;
    }
    if (pvk_guest_copy_lbl_pending(value)) {
        pvk_guest_copy_lbl_flush();
    }
    now = pvk_timeline_now();
    if (now > g_timeline_seen) {
        g_timeline_seen = now;
    }
    if (value <= g_timeline_seen) {
        return true;
    }
    copies_wait_info(value, &wi, sem, val);
    GPU_FRAME_OWNED(wait_span, "timeline-wait", 0, value);
    VkResult result = !send_wait(value) ? (VkResult)-4 /* DEVICE_LOST */ :
                      g_pvk.wait_semaphores(g_pvk.dev, &wi,
                                            5ULL * NANOSECONDS_PER_SECOND);
    gpu_frame_end(&wait_span);
    if (result != VK_SUCCESS) {
        pvk_lost("queued dispatch failed");
    } else if (value > g_timeline_seen) {
        g_timeline_seen = value;
    }
    return g_pvk.ready;
}

/* Guest-physical memory behind [va, va + len) joins the job's. */
static bool cs_job_cover(PvkCsJob *job, uint64_t va, uint64_t len)
{
    int n;

    if (!len) {
        return true;
    }
    n = prospero_cp_phys_runs(job->cp, job->vmid, va, len,
                              job->run + job->nruns, PVK_CS_RUNS - job->nruns);
    if (n < 0) {
        return false;
    }
    job->nruns += n;
    return true;
}

/*
 * Note what the write-back of `s` will write. False when that memory cannot be
 * described, so nothing could tell when to run it: the dispatch must wait.
 */
static bool cs_job_prepare(ProsperoGpuCp *cp, PvkCsJob *job, uint8_t vmid,
                           const PvkStage *s)
{
    uint32_t i;

    assert(job == g_cs.job[g_cs.n]);
    cs_job_new(cp, vmid);
    for (i = 0; i < s->spv.nbuffers; i++) {
        const RdnaSpirvBuffer *ref = &s->spv.buffers[i];
        const PvkStageBuffer *b = &s->buf[i];

        if (!buffer_needs_writeback(ref, b)) {
            continue;
        }
        if (ref->typed_store && ref->image) {
            uint64_t start, size;

            if (b->layers) {
                start = b->base;
                size = b->span;
            } else {
                prospero_surf_image_range(&b->img, &start, &size);
            }
            if (!cs_job_cover(job, start, size) ||
                (b->img.compressed && b->img.meta &&
                 !cs_job_cover(job, b->img.meta,
                               prospero_surf_image_key_bytes(&b->img, size)))) {
                return false;
            }
        } else if (!cs_job_cover(job, b->base, b->span)) {
            return false;
        }
    }
    return true;
}

/* The dispatch is submitted: typed stores follow it into memory. */
static void cs_put_typed(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s,
                         VkBuffer records)
{
    ProsperoPhysRun run[PVK_CS_RUNS];
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        const RdnaSpirvBuffer *ref = &s->spv.buffers[i];
        PvkStageBuffer *b = &s->buf[i];
        int n;

        if (ref->image && ref->written && b->layers && b->span) {
            n = prospero_cp_phys_runs(cp, vmid, b->base, b->span, run,
                                      PVK_CS_RUNS);
            b->put = n > 0 &&
                     pvk_guest_texels(run, n, b->span, &b->img, b->layers,
                                      b->base, records, b->offset, NULL) != 0;
            continue;
        }
        if (!cs_typed_direct(ref, b)) {
            continue;
        }
        n = prospero_cp_phys_runs(cp, vmid, b->base, b->span, run, PVK_CS_RUNS);
        b->put = n > 0 &&
                 pvk_guest_typed_store(run, n, b->span, &b->fmt, ref->offset,
                                       b->size_word, records, b->offset) != 0;
    }
}

/* The dispatch is submitted: the job takes what its write-back needs. */
static void cs_job_queue(PvkCsJob *job, PvkStage *s, uint64_t trusted,
                         GByteArray *same_key, GByteArray *same_mem)
{
    bool direct = !same_mem;
    uint32_t i;

    job->trusted = trusted;
    job->status = s->status_offset;
    if (trusted && s->learned) {
        job->learned = s->learned;
        job->learned_pgm = s->learned->pgm;
        job->picks = s->picks;
        job->picks_id = s->picks ? s->picks->id : 0;
    }
    job->frame_owner = gpu_frame_owner();
    job->value = pvk_batch_value();
    job->arena = g_pvk.arena.map;
    job->nbuffers = s->spv.nbuffers;
    for (i = 0; i < s->spv.nbuffers; i++) {
        job->ref[i] = s->spv.buffers[i];
        job->buf[i] = s->buf[i];
        if (buffer_needs_writeback(&job->ref[i], &job->buf[i])) {
            const RdnaFormat *f = &job->buf[i].fmt;

            direct = false;
            /* Typed: bytes, components, number and stride of the elements. */
            gpu_frame_mark("cs-out", job->buf[i].base, job->buf[i].span,
                           job->value, job->ref[i].typed_store
                           ? 1u | f->bytes << 4 | f->ncomp << 12 |
                             (uint32_t)f->num << 16 |
                             (uint64_t)job->buf[i].stride << 32 : 0);
            if (job->ref[i].image) {
                const ProsperoImage *m = &job->buf[i].img;

                gpu_frame_mark("cs-out-image", m->base,
                               (uint64_t)m->width << 32 | m->height,
                               (uint64_t)m->depth << 32 |
                               (uint64_t)job->buf[i].layers << 16 |
                               m->base_level << 8 | m->levels,
                               (uint64_t)m->format << 32 | m->type << 8 |
                               m->sw_mode);
            }
        }
        s->buf[i].shadow = NULL;
    }
    job->same_key = same_key;
    job->same_mem = same_mem;
    job->direct = direct;               /* nothing is left for the CPU */
    if (!job->direct) {
        g_cs.non_direct++;
    }
    g_cs.n++;
}

/* The copy of a buffer or an image is there: memory gets it. */
static bool cs_store_run(PvkCsJob *job, bool done)
{
    const PvkResBuf *outer_buf = g_buf_checking;
    const PvkStoreImage *outer_img = g_img_checking;
    uint8_t *map = (uint8_t *)job->arena + job->at;
    PvkStoreImage *e = job->img;
    PvkResBuf *s = job->res;
    bool ok = done;
    int written;

    if (s) {
        s->storing--;
        if (done) {
            g_buf_checking = s;
            ok = res_buf_put(job->cp, s, map);
            g_buf_checking = outer_buf;
        } else {
            s->valid = false;
        }
        return ok;
    }
    e->storing--;
    if (!done) {
        e->valid = false;
        return false;
    }
    g_img_checking = e;
    written = store_img_written(job->cp, e);
    if (written < 0) {
        e->valid = false;               /* remapped */
    } else {
        /* Never one that is `kept`: those are not queued (store_eager()). */
        ok = written ? store_img_merge(job->cp, e, map, NULL)
             : prospero_surf_plane_store(job->cp, e->vmid, &e->plane, map);
        /* One that is newer again keeps the watch: it says what is new. */
        if (!ok || ((written || !e->plane.watch.epoch) && !e->pending)) {
            e->valid = false;
        }
    }
    g_img_checking = outer_img;
    if (written >= 0) {
        store_img_log(e, ok);
    }
    return ok;
}

/* False when the results of the dispatch did not all reach memory. */
static bool cs_job_run(PvkCsJob *job, bool done)
{
    if (job->is_signal) {
        ProsperoSignalEnd end = g_cs.dropping ? PROSPERO_SIGNAL_DROP
                                : done && !g_cs.failed ? PROSPERO_SIGNAL_GIVE
                                : PROSPERO_SIGNAL_FAILED;

        /* Once: the queue this fails stops until it is reset. */
        g_cs.failed = false;
        prospero_gpu_cp_signal_done(job->cp, &job->sig, end);
        return true;
    }
    if (job->at == PVK_CS_NO_STORE) {
        return true;                    /* cs_store_finish() */
    }
    if (done && job->learned &&
        learned_late(job->learned, job->learned_pgm, job->picks,
                     job->picks_id, job->arena + job->status)) {
        /* It had all that it looked for. */
    } else if (done && job->trusted && ldl_le_p(job->arena + job->status)) {
        if (!job->learned) {
            cs_ran(job->trusted, false);
        }
        qemu_log("prospero-vk: program %016" PRIx64 " failed after many good "
                 "runs: the results of one dispatch are incomplete\n",
                 job->trusted);
    }
    if (job->direct) {
        return done;
    }

    GPU_FRAME_OWNED(job_span, done ? "job-store" : "job-discard",
                    job->frame_owner, job->value);
    bool ok = done;
    uint32_t i;

    if (job->res || job->img || job->slot) {
        int64_t t = prospero_gpu_prof_now();

        ok = job->slot ? pvk_draw_slot_put(job->cp, job->slot,
                                           job->arena + job->at, done)
                       : cs_store_run(job, done);
        if (done && job->res) {
            pvk_textures_invalidate_range(job->res->vmid, job->res->base,
                                          job->res->span);
        } else if (done && job->img) {
            pvk_textures_invalidate_range(job->img->vmid,
                                          job->img->plane.base,
                                          job->img->plane.size);
            if (job->img->plane.keys) {
                pvk_textures_invalidate_range(
                    job->img->vmid, job->img->plane.dcc_base,
                    prospero_surf_plane_key_bytes(&job->img->plane));
            }
        }
        prospero_gpu_prof_add(PROSPERO_PROF_CS_STORE, t);
        return ok;
    }
    for (i = 0; done && i < job->nbuffers; i++) {
        ok &= writeback_buffer(job->cp, job->vmid, &job->ref[i], &job->buf[i],
                               job->arena);
    }
    if (done) {
        stage_invalidate_textures(job->vmid, job->ref, job->buf, job->nbuffers);
    }
    if (ok && job->same_mem) {
        g_autoptr(GByteArray) after = cs_same_memory(job->cp, job->vmid,
                                                     job->buf, job->nbuffers);

        cs_same_result(job->same_key, false);
        if (cs_same_bytes(after, job->same_mem)) {
            cs_same_learn(g_steal_pointer(&job->same_key),
                          g_steal_pointer(&job->same_mem));
        }
    }
    g_clear_pointer(&job->same_key, g_byte_array_unref);
    g_clear_pointer(&job->same_mem, g_byte_array_unref);
    for (i = 0; i < job->nbuffers; i++) {
        shadow_put(job->buf[i].shadow);
        job->buf[i].shadow = NULL;
    }
    return ok;
}

/* Complete the first `count` jobs; all of them also ends the waiting. */
static bool cs_complete(uint32_t count)
{
    bool all = count == g_cs.n &&
               !(g_batch.open && g_cs.unwaited >= g_batch.value);
    uint64_t value;
    int64_t t;
    bool done;
    uint32_t i;

    /*
     * The write-backs read and write guest memory, which asks for them again.
     * A side context stores something older than every job: that goes first.
     */
    if (g_cs.flushing || g_side_open || (!g_cs.n && !g_cs.unwaited)) {
        return true;
    }
    g_cs.flushing = true;
    /* `unwaited` is the newest dispatch, so it covers every job. */
    value = all ? g_cs.unwaited : g_cs.job[count - 1u]->value;
    GPU_FRAME_OWNED(batch_span, "batch-retire", 0, value);
    t = prospero_gpu_prof_now();
    done = cs_wait(value);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_GPU, t);
    if (!done && count) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: %u dispatch results lost with "
                      "the host device\n", count);
    }
    t = prospero_gpu_prof_now();
    for (i = 0; i < count; i++) {
        if (!g_cs.job[i]->direct && g_cs.non_direct) {
            g_cs.non_direct--;
        }
        g_cs.failed |= !cs_job_run(g_cs.job[i], done);
    }
    if (count) {
        g_cs.n -= count;
        cs_jobs_free(count);
        prospero_gpu_prof_add(PROSPERO_PROF_CS_WB, t);
    }
    if (all) {
        g_cs.unwaited = 0;
    }
    g_cs.flushing = false;
    pvk_publish_pending();
    return done;
}

/* Complete the jobs up to the submission `value`. */
static bool cs_complete_to(uint64_t value)
{
    uint32_t n = 0;

    if (g_cs.flushing) {
        return false;
    }
    while (n < g_cs.n && g_cs.job[n]->value <= value) {
        n++;
    }
    return !n || cs_complete(n);
}

/*
 * Is there room for a job and the signal after it? Before waiting for all of
 * them, those go that are done already: RE3 has more in a frame than fit.
 */
static bool cs_room(void)
{
    uint64_t now;
    uint32_t n = 0;

    if (g_cs.n + 2u <= PVK_CS_JOBS || g_cs.flushing || g_side_open) {
        return g_cs.n + 2u <= PVK_CS_JOBS;
    }
    now = pvk_timeline_now();
    while (n < g_cs.n && g_cs.job[n]->value <= now) {
        n++;
    }
    if (n) {
        cs_complete(n);
    }
    if (g_cs.n + 2u > PVK_CS_JOBS) {
        /* Retire only a small oldest slice instead of stalling the whole GPU. */
        cs_complete(MIN(g_cs.n, 64u));
    }
    gpu_frame_mark("cs-room", 0, n, g_cs.n, 0);
    return g_cs.n + 2u <= PVK_CS_JOBS;
}

bool pvk_cs_flush(void)
{
    if (!g_side_open && g_batch.open && !g_batch.recording &&
        !pvk_batch_flush()) {
        return false;
    }
    return cs_complete(g_cs.n);
}

/*
 * Before the buffer or image `owner` is stored now, or its slot reused: what
 * is queued of it goes to memory first. In the middle of that only something
 * newer is ever stored, which makes the older copies pointless.
 */
static bool cs_store_finish(const void *owner, bool newer)
{
    uint32_t i;

    if (!g_cs.flushing && !g_side_open) {
        for (i = g_cs.n; i; i--) {
            if (g_cs.job[i - 1u]->res == owner ||
                g_cs.job[i - 1u]->img == owner ||
                g_cs.job[i - 1u]->slot == owner) {
                cs_complete(i);
                break;
            }
        }
        return true;
    }
    if (!newer) {
        return false;
    }
    for (i = 0; i < g_cs.n; i++) {
        PvkCsJob *job = g_cs.job[i];

        if (job->res == owner) {
            job->res->storing = 0;
        } else if (job->img == owner) {
            job->img->storing = 0;
        } else if (job->slot != owner) {
            continue;
        }
        job->res = NULL;
        job->img = NULL;
        job->slot = NULL;
        job->nruns = 0;
        job->at = PVK_CS_NO_STORE;
    }
    return true;
}

/*
 * Copy a pending buffer or image out on the host GPU and let the queue put it
 * into memory. False: it has to be stored now.
 */
typedef struct PvkStoreLater {
    PvkResBuf *res;             /* one of these */
    PvkStoreImage *img;
    struct PvkRtSlot *slot;
    uint8_t vmid;
    const ProsperoPhysRun *run;
    int nruns;
    VkDeviceSize bytes;
    bool *pending;
    uint64_t frame_owner, base;
} PvkStoreLater;

static bool cs_store_queue(ProsperoGpuCp *cp, const PvkStoreLater *a)
{
    const ProsperoPhysRun *run = a->run;
    int nruns = a->nruns, j;
    VkDeviceSize off, bytes = a->bytes;
    VkCommandBuffer cmd;
    PvkCsJob *job;
    uint8_t *map;
    uint32_t i;

    /* One job stays free, for the signal. */
    if (!cs_async_enabled() || !g_pvk.ready || g_side_open || g_cs.flushing ||
        nruns <= 0 || nruns > PVK_CS_RUNS || !cs_room()) {
        return false;
    }
    /* A queued dispatch over the same memory is newer than the image. */
    for (i = 0; !a->res && i < g_cs.n; i++) {
        const PvkCsJob *o = g_cs.job[i];

        j = (a->img && o->img == a->img) || (a->slot && o->slot == a->slot)
            ? 0 : o->nruns;
        if (pvk_runs_overlap(o->run, j, run, nruns)) {
            return false;
        }
    }
    /* This may complete everything queued, which may store it as well. */
    if (!pvk_arena_reserve(bytes + 4096u) || !g_pvk.ready) {
        return false;
    }
    if (!*a->pending) {
        return true;
    }
    if (!pvk_arena_alloc(bytes, &off, &map)) {
        return false;
    }
    GPU_FRAME_OWNED(store_span, "store-later", a->frame_owner, a->base);
    cmd = pvk_begin();
    if (a->slot) {
        pvk_draw_slot_copy(cmd, a->slot, off);
    } else {
        VkBufferCopy c = { 0, off, bytes };

        g_pvk.cmd_copy_buffer(cmd, a->res ? a->res->dev.buf
                                          : a->img->linear.buf,
                              g_pvk.arena.buf, 1, &c);
    }
    if (!submit_slot(NULL, false)) {
        return false;
    }
    g_cs.unwaited = g_pvk.submit_value;
    job = cs_job_new(cp, a->vmid);
    job->frame_owner = a->frame_owner;
    job->value = g_pvk.submit_value;
    job->arena = g_pvk.arena.map;
    job->at = off;
    job->res = a->res;
    job->img = a->img;
    job->slot = a->slot;
    memcpy(job->run, run, nruns * sizeof(run[0]));
    job->nruns = nruns;
    if (a->res) {
        a->res->storing++;
        res_set_pending(a->res, false);
    } else {
        if (a->img) {
            a->img->storing++;
        }
        *a->pending = false;
    }
    g_cs.n++;
    g_cs.non_direct++;
    pvk_publish_pending();
    return true;
}

static bool cs_store_later(ProsperoGpuCp *cp, PvkResBuf *s, PvkStoreImage *e)
{
    PvkStoreLater a = {
        .res = s, .img = e,
        .vmid = s ? s->vmid : e->vmid,
        .run = s ? s->run : e->run,
        .nruns = s ? s->nruns : e->nruns,
        .bytes = s ? s->span : store_img_texels(e) * e->plane.bpe,
        .pending = s ? &s->pending : &e->pending,
        .frame_owner = s ? s->frame_owner : e->frame_owner,
        .base = s ? s->base : e->img.base,
    };

    return cs_store_queue(cp, &a);
}

bool pvk_cs_store_slot(ProsperoGpuCp *cp, struct PvkRtSlot *s, uint8_t vmid,
                       const ProsperoPhysRun *run, int nruns,
                       VkDeviceSize bytes, bool *pending, uint64_t frame_owner,
                       uint64_t base)
{
    PvkStoreLater a = {
        .slot = s, .vmid = vmid, .run = run, .nruns = nruns, .bytes = bytes,
        .pending = pending, .frame_owner = frame_owner, .base = base,
    };

    return cs_store_queue(cp, &a);
}

bool pvk_cs_slot_queued(const struct PvkRtSlot *s)
{
    uint32_t i;

    for (i = 0; i < g_cs.n; i++) {
        if (g_cs.job[i]->slot == s) {
            return true;
        }
    }
    return false;
}

void pvk_cs_store_slot_finish(struct PvkRtSlot *s)
{
    cs_store_finish(s, true);
}

/* Has the host GPU got to `value`? Also when that cannot be known. */
static bool cs_reached(uint64_t value, uint64_t timeout_ns)
{
    VkSemaphoreWaitInfo wi;
    VkSemaphore sem[2];
    uint64_t val[2];

    if (!value || !g_pvk.ready || qatomic_read(&g_send.failed)) {
        return true;
    }
    if (value <= g_timeline_seen) {
        return true;
    }
    if (!g_side_open && g_batch.open && value >= g_batch.value) {
        if (!timeout_ns) {
            return false;
        }
        if (!pvk_batch_flush()) {
            return true;
        }
    }
    if (pvk_guest_copy_lbl_pending(value)) {
        if (!timeout_ns) {
            return false;
        }
        pvk_guest_copy_lbl_flush();
    }
    /* The kernel takes 15 us to say that it is not done yet. */
    if (!timeout_ns) {
        if (pvk_timeline_poll() >= value) {
            return true;
        }
        return !g_pvk.ready;
    }
    {
        uint64_t now = pvk_timeline_now();

        g_timeline_polled_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (now > g_timeline_seen) {
            g_timeline_seen = now;
        }
        if (g_timeline_seen >= value) {
            return true;
        }
    }
    copies_wait_info(value, &wi, sem, val);
    if (g_pvk.wait_semaphores(g_pvk.dev, &wi, timeout_ns) !=
        2 /* VK_TIMEOUT */) {
        if (value > g_timeline_seen) {
            g_timeline_seen = value;
        }
        g_timeline_polled_ns = 0;
        return true;
    }
    return false;
}

/* The number of jobs up to the first signal, 0: there is none. */
static uint32_t cs_first_signal(void)
{
    uint32_t i;

    for (i = 0; i < g_cs.n; i++) {
        if (g_cs.job[i]->is_signal) {
            return i + 1u;
        }
    }
    return 0;
}

/* Give the guest the signals that are due. */
static bool cs_signals_due(void)
{
    uint32_t i, best = 0;

    if (likely(!qatomic_read(&prospero_gpu_signals_pending)) ||
        g_cs.flushing || g_side_open) {
        return false;
    }
    for (i = 0; i < g_cs.n; i++) {
        if (!g_cs.job[i]->is_signal) {
            continue;
        }
        if (cs_reached(g_cs.job[i]->value, 0)) {
            best = i + 1u;
        } else {
            break;
        }
    }
    if (best) {
        cs_complete(best);
        return true;
    }
    return false;
}

bool pvk_timeline_wait(uint64_t value)
{
    return cs_wait(value);
}

uint64_t pvk_timeline_now(void)
{
    uint64_t now = 0;

    if (g_pvk.ready && g_pvk.semaphore_value(g_pvk.dev, g_pvk.timeline,
                                             &now) != VK_SUCCESS) {
        now = 0;
    }
    if (g_pvk.ready && g_pvk.copy_queue) {
        uint64_t copied = pvk_copied_now(), i, first = 0;

        qemu_mutex_lock(&g_copies_lock);
        /* The oldest that is not done, and those done right after `now`. */
        for (i = g_copies.n; i && g_copies.n - i < PVK_COPIES; i--) {
            uint64_t c = g_copies.val[(i - 1u) % PVK_COPIES];

            if (c <= copied) {
                break;
            }
            first = c;
        }
        for (i = g_copies.n > PVK_COPIES ? g_copies.n - PVK_COPIES : 0;
             i < g_copies.n && copied > now; i++) {
            uint64_t c = g_copies.val[i % PVK_COPIES];

            now += c == now + 1u && c <= copied;
        }
        qemu_mutex_unlock(&g_copies_lock);
        now = first ? MIN(now, first - 1u) : now;
    }
    return now;
}

bool pvk_guest_stored(ProsperoGpuCp *cp, uint8_t vmid, uint64_t value,
                      const ProsperoPhysRun *run, int nruns, bool later)
{
    PvkCsJob *job;

    /* One job stays free, for the signal. */
    if (!(later || prospero_gpu_order_only) || g_cs.flushing || g_side_open ||
        nruns <= 0 || nruns > PVK_CS_RUNS || !cs_room()) {
        return cs_wait(value);
    }
    job = cs_job_new(cp, vmid);
    job->direct = true;
    job->frame_owner = gpu_frame_owner();
    job->value = value;
    memcpy(job->run, run, nruns * sizeof(run[0]));
    job->nruns = nruns;
    g_cs.unwaited = value;
    g_cs.n++;
    pvk_publish_pending_add(run, nruns, true);
    return true;
}

/*
 * A label that is still to be written, but whose value is known: who reads it
 * behind that write finds the same dword, without the wait for all the work
 * before it (RE3: 30 ms a frame in run 507, for 4 bytes of a small write that
 * the CP made right before the dispatch). Only from the newest there is for
 * that memory; anything else goes the usual way. What the host GPU was told
 * to read since, submitted or not, changes nothing there. Stores that are not
 * recorded yet are no jobs yet: those have to go first.
 * PROSPERO_VK_LABEL_READS=0 turns it off.
 */
static bool cs_label_dword(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint32_t *out)
{
    static int on = -1;
    ProsperoPhysRun r;
    uint32_t i;
    int j;

    if (likely(!qatomic_read(&prospero_gpu_signals_pending)) || !g_cs.n) {
        return false;
    }
    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_LABEL_READS"), "0") != 0;
    }
    if (!on || (va & 3u) || g_cs.failed || g_cs.flushing || g_cs.dropping ||
        g_side_open || pvk_redo_count || pvk_guest_batch_pending() ||
        !prospero_cp_phys_at(cp, vmid, va, &r.lo) ||
        !prospero_gpu_pending_hit(r.lo, 4u)) {
        return false;
    }
    /* As it is read: its reader then finds the same translation kept. */
    r.hi = r.lo + 4u;
    for (i = g_cs.n; i; i--) {
        const PvkCsJob *job = g_cs.job[i - 1u];
        uint64_t at = 0;

        for (j = 0; j < job->nruns; at += job->run[j].hi - job->run[j].lo,
             j++) {
            uint64_t dword;

            if (job->run[j].lo >= r.hi || r.lo >= job->run[j].hi) {
                continue;
            }
            /* The newest. */
            if (!job->is_signal || r.lo < job->run[j].lo ||
                r.hi > job->run[j].hi || pvk_buf_pending_hit(&r, 1) ||
                pvk_img_pending_hit(&r, 1) || pvk_draw_pending_hit(&r, 1)) {
                return false;
            }
            at += r.lo - job->run[j].lo;
            dword = at / 4u;
            if (at & 3u) {
                return false;
            }
            if (job->sig.data_sel == PROSPERO_SIGNAL_DATA &&
                dword < job->sig.ndata) {
                *out = job->sig.data[dword];
            } else if ((job->sig.data_sel == 1u && !dword) ||
                       (job->sig.data_sel == 2u && dword < 2u)) {
                *out = (uint32_t)(job->sig.val >> (32u * dword));
            } else {
                return false;           /* a clock */
            }
            gpu_frame_mark("label-known", r.lo, *out, job->value, i);
            return true;
        }
    }
    return false;
}

static bool pvk_other_pending_hit(const ProsperoWatchFast *f,
                                  const PvkResBuf *skip_buf,
                                  const PvkStoreImage *skip_img)
{
    ProsperoPhysRun run[PROSPERO_WATCH_FAST_RUNS];
    uint32_t i, w;
    int n, j, k;

    if (!f->nruns || f->nruns > PROSPERO_WATCH_FAST_RUNS) {
        return true;
    }
    if (!prospero_gpu_pending_hit(0, UINT64_MAX)) {
        return false;
    }
    n = (int)f->nruns;
    for (j = 0; j < n; j++) {
        run[j].lo = f->pa[j];
        run[j].hi = f->pa[j] + f->rlen[j];
    }
    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            const PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s != skip_buf && s->pending && res_buf_hits(s, run, n)) {
                return true;
            }
        }
    }
    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        const PvkStoreImage *e = &g_img[i];

        if (e != skip_img && e->pending && store_img_hits(e, run, n)) {
            return true;
        }
    }
    if (g_cs.non_direct) {
        for (i = 0; i < g_cs.n; i++) {
            const PvkCsJob *job = g_cs.job[i];

            if (job->direct) {
                continue;
            }
            for (j = 0; j < job->nruns; j++) {
                for (k = 0; k < n; k++) {
                    if (job->run[j].lo < run[k].hi &&
                        run[k].lo < job->run[j].hi) {
                        return true;
                    }
                }
            }
        }
    }
    return pvk_draw_pending_hit(run, n);
}

bool pvk_non_rt_pending_hit(const ProsperoPhysRun *run, int n)
{
    uint32_t i, w;
    int j, k;

    if (n <= 0) {
        return true;
    }
    if (!prospero_gpu_pending_hit(0, UINT64_MAX)) {
        return false;
    }
    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            const PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (s->pending && res_buf_hits(s, run, n)) {
                return true;
            }
        }
    }
    for (i = 0; i < PVK_STORE_IMAGES; i++) {
        const PvkStoreImage *e = &g_img[i];

        if (e->pending && store_img_hits(e, run, n)) {
            return true;
        }
    }
    if (g_cs.non_direct) {
        for (i = 0; i < g_cs.n; i++) {
            const PvkCsJob *job = g_cs.job[i];

            if (job->direct) {
                continue;
            }
            for (j = 0; j < job->nruns; j++) {
                for (k = 0; k < n; k++) {
                    if (job->run[j].lo < run[k].hi &&
                        run[k].lo < job->run[j].hi) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool pvk_cs_sync_runs(const ProsperoPhysRun *run, int n)
{
    uint32_t i = g_cs.n;
    int j, k;

    if (n <= 0) {
        return pvk_cs_flush();
    }
    if (g_cs.flushing || g_side_open) {
        return true;                    /* see cs_complete() */
    }
    /* Up to the last job that touches the runs: they complete in order. */
    while (i) {
        const PvkCsJob *job = g_cs.job[i - 1u];
        /* It asks about its own memory: that is older than itself. */
        bool own = (job->res && job->res == g_buf_checking) ||
                   (job->img && job->img == g_img_checking) ||
                   (job->slot && job->slot == pvk_slot_checking);

        /* Given to the host GPU: what comes next there comes after it. */
        own |= job->direct && prospero_gpu_order_only;
        for (j = 0; !own && j < job->nruns; j++) {
            for (k = 0; k < n; k++) {
                if (job->run[j].lo < run[k].hi && run[k].lo < job->run[j].hi) {
                    /* Who asks: what it reads, and the job that has it. */
                    gpu_frame_mark("cs-asked", run[k].lo, run[k].hi - run[k].lo,
                                   job->value, job->run[j].lo);
                    pvk_cs_asked += !prospero_gpu_order_only;
                    return cs_complete(i);
                }
            }
        }
        i--;
    }
    return true;
}

static bool cs_sync_runs_with(const ProsperoPhysRun *run, int n, bool order)
{
    bool ok, outer = prospero_gpu_order_only;

    prospero_gpu_order_only = order;
    ok = pvk_cs_sync_runs(run, n);
    prospero_gpu_order_only = outer;
    return ok;
}

bool pvk_cs_order_runs(const ProsperoPhysRun *run, int n)
{
    return cs_sync_runs_with(run, n, true);
}

bool pvk_cs_settle_runs(const ProsperoPhysRun *run, int n)
{
    return cs_sync_runs_with(run, n, false);
}

/* A device reset: the queued results are of work that never happened. */
static void cs_discard(void)
{
    uint32_t i;

    cs_wait(g_cs.unwaited);
    g_cs.dropping = true;
    for (i = 0; i < g_cs.n; i++) {
        cs_job_run(g_cs.job[i], false);
    }
    g_cs.dropping = false;
    g_cs.n = 0;
    g_cs.non_direct = 0;
    g_cs.unwaited = 0;
    g_cs.failed = false;
}

bool pvk_cs_sync_range(uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };

    return pvk_cs_sync_runs(&r, 1);
}

/* The last delay program (delay_shift) that the host GPU ran to its end. */
static struct {
    bool valid;
    uint64_t hash, pgm_addr;
    uint32_t rounds, entry, nnodes;      /* s5, s6 */
    uint32_t values[RDNA_SPIRV_MAX_NODES];
    /* The memory the last one left: `n` dwords that all hold `add`. */
    ProsperoMemWatch watch;
    uint64_t base;
    uint32_t n, add;
    uint8_t vmid;
} g_delay;

/* What decides the delay's jumps: everything resolved except the V#, add (s4)
 * and rounds (s5, checked separately against g_delay.rounds). */
static void delay_values(const PvkStage *s, uint32_t *out)
{
    uint32_t i;

    memcpy(out, s->values, s->spv.nnodes * sizeof(*out));
    for (i = 0; i < 4u; i++) {
        out[s->spv.buffers[0].node[i]] = 0;
    }
    for (i = 0; i < s->spv.nnodes; i++) {
        if (s->spv.nodes[i].kind == RDNA_NODE_USER &&
            (s->spv.nodes[i].value == 4u || s->spv.nodes[i].value == 5u)) {
            out[i] = 0;
        }
    }
}

static bool delay_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_DELAY_SHIFT");
        on = !(e && e[0] == '0');
    }
    return on;
}

static bool delay_candidate(const PvkStage *s, const uint32_t dim[3])
{
    const RdnaSpirvBuffer *ref = &s->spv.buffers[0];
    const PvkStageBuffer *b = &s->buf[0];

    return s->spv.delay_shift && delay_enabled() && dim[1] == 1u &&
           dim[2] == 1u && s->spv.nbuffers == 1u && !s->spv.nimages &&
           ref->typed_store && !ref->image && !ref->offset &&
           b->stride == 4u && !(b->base & 3u) && b->span &&
           (b->dst_sel[0] & 7u) == 4u && format_is_dword(&b->fmt);
}

static void delay_learn(const PvkStage *s, const uint32_t dim[3],
                        uint64_t hash)
{
    if (!delay_candidate(s, dim)) {
        return;
    }
    g_delay.valid = true;
    g_delay.hash = hash;
    g_delay.pgm_addr = s->pgm_addr;
    g_delay.rounds = s->user[5];
    g_delay.entry = s->user[6];
    g_delay.nnodes = s->spv.nnodes;
    delay_values(s, g_delay.values);
}

/*
 * The compositor keeps the GPU busy with this program about eleven times a
 * second, on 3 MiB. Its records are 25 MiB, copied both ways, and the host
 * waits for the status of the delay. Once a run with the same jumps, and at
 * least as many rounds, has ended well, only the store is left to do. It
 * keeps bit 31 and adds a number: on memory it wrote itself, that is a fill,
 * and nothing at all for the same number.
 */
static bool delay_store(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s,
                        const uint32_t dim[3], uint64_t hash, bool *failed)
{
    const PvkStageBuffer *b = &s->buf[0];
    uint32_t values[RDNA_SPIRV_MAX_NODES];
    /* In pieces that stay in the cache: all of it is 3 MiB. */
    enum { PIECE = 16384 };
    static uint32_t mem[PIECE];
    uint32_t add = s->user[4], n, i, at, k;
    bool same, uniform = true;

    if (!g_delay.valid || !delay_candidate(s, dim) || g_delay.hash != hash ||
        g_delay.pgm_addr != s->pgm_addr || s->user[5] > g_delay.rounds ||
        g_delay.entry != s->user[6] || g_delay.nnodes != s->spv.nnodes) {
        return false;
    }
    delay_values(s, values);
    if (memcmp(values, g_delay.values, s->spv.nnodes * sizeof(values[0]))) {
        return false;
    }
    n = MIN(dim[0] * 16u, MIN(b->size_word, (uint32_t)(b->span / 4u)));
    /* The compositor draws over the same memory in between. */
    if (n && pvk_rt_top_bit_add(cp, vmid, b->base, n * 4ull, add)) {
        g_delay.n = 0;
        pvk_textures_invalidate();
        return true;
    }
    same = n && g_delay.n == n && g_delay.base == b->base &&
           g_delay.vmid == vmid && !(g_delay.add >> 31) &&
           prospero_cp_mem_unchanged(cp, vmid, b->base, n * 4u,
                                     &g_delay.watch);
    if (same && add == g_delay.add) {
        return true;
    }
    g_delay.n = 0;
    if (!n) {
        return false;
    }
    for (at = 0; at < n && !*failed; at += k) {
        uint64_t va = b->base + at * 4ull;

        k = MIN(n - at, (uint32_t)PIECE);
        /* The read also completes what is still pending for this memory. */
        if (!same && !prospero_cp_mem_rw(cp, vmid, va, mem, k * 4u, false)) {
            if (!at) {
                return false;
            }
            *failed = true;
            break;
        }
        if (!same || !at) {
            uint32_t high = 0;

            for (i = 0; i < k; i++) {
                uint32_t bit = same ? 0u : mem[i] >> 31;

                high |= bit;
                mem[i] = bit + add;
            }
            uniform &= !high;
        }
        *failed = !prospero_cp_mem_rw(cp, vmid, va, mem, k * 4u, true);
    }
    pvk_textures_invalidate();
    /* Compared after the watch: somebody else may have written meanwhile. */
    if (*failed || !uniform ||
        !prospero_cp_mem_watch(cp, vmid, b->base, n * 4u, &g_delay.watch,
                               NULL)) {
        return true;
    }
    for (i = 0; i < MIN(n, (uint32_t)PIECE); i++) {
        mem[i] = add;
    }
    for (at = 0; at < n && uniform; at += k) {
        k = MIN(n - at, (uint32_t)PIECE);
        uniform = prospero_cp_mem_equal(cp, vmid, b->base + at * 4ull, mem,
                                        k * 4u);
    }
    if (uniform) {
        g_delay.n = n;
        g_delay.base = b->base;
        g_delay.vmid = vmid;
        g_delay.add = add;
    }
    return true;
}

/* PROSPERO_VK_CS_CHECK_ALL=1 also waits for dispatches that cannot fail. */
static bool cs_check_all(void)
{
    static int on = -1;

    if (on < 0) {
        on = !g_strcmp0(getenv("PROSPERO_VK_CS_CHECK_ALL"), "1");
    }
    return on;
}


/*
 * A fill of memory that nothing on the host GPU still writes or reads: done
 * here and now. The keys of a target, which RE3 clears this way, are looked at
 * by the next draw, and a host GPU that is 10 ms behind would have to be
 * waited for to learn what the packet said. PROSPERO_VK_FILL_NOW=0: never.
 */
#define FILL_NOW_MAX (1u * MiB)

static bool cs_fill_now(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                        uint32_t bytes, uint32_t value)
{
    static uint32_t words[16384];
    ProsperoPhysRun run[PVK_RES_RUNS];
    static int on = -1;
    uint32_t i, at, n, wrote = 0;
    int nruns;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_FILL_NOW"), "0") != 0;
    }
    if (!on || bytes > FILL_NOW_MAX) {
        return false;
    }
    nruns = prospero_cp_phys_runs(cp, vmid, base, bytes, run, PVK_RES_RUNS);
    if (nruns <= 0 || runs_pending(run, nruns) ||
        pvk_guest_reading(run, nruns)) {
        return false;
    }
    if (words[0] != value) {
        for (i = 0; i < ARRAY_SIZE(words); i++) {
            words[i] = value;
        }
    }
    for (at = 0; at < bytes; at += n) {
        n = MIN(bytes - at, (uint32_t)sizeof(words));
        /* What is there already stays: copies made of it are still good. */
        if (prospero_cp_mem_equal(cp, vmid, base + at, words, n)) {
            continue;
        }
        if (!prospero_cp_mem_rw(cp, vmid, base + at, words, n, true)) {
            return false;               /* the dispatch reports it */
        }
        wrote += n;
    }
    gpu_frame_mark("fill-now", base, bytes, value, wrote);
    return true;
}

/* A dispatch that fills all of a target's memory: only its image gets it. */
static bool cs_fill_target(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s,
                           const uint32_t dim[3])
{
    const PvkStageBuffer *b = &s->buf[0];
    uint32_t w1, w3;
    uint64_t n;

    if (!s->spv.fill_dwords || dim[1] != 1u || dim[2] != 1u) {
        return false;
    }
    w1 = s->values[s->spv.buffers[0].node[1]];
    w3 = s->values[s->spv.buffers[0].node[3]];
    /* STRIDE, SWIZZLE_ENABLE, ADD_TID_ENABLE */
    if (((w1 >> 16) & 0x3fffu) != 4u || (w1 >> 31) || (w3 & BIT(23)) ||
        (b->base & 3u)) {
        return false;
    }
    n = MIN((uint64_t)dim[0] * s->spv.fill_dwords, b->span / 4u);
    return n && (pvk_rt_fill(cp, vmid, b->base, n * 4u,
                             s->values[s->spv.fill_node]) ||
                 cs_fill_now(cp, vmid, b->base, n * 4u,
                             s->values[s->spv.fill_node]));
}

/*
 * Fast-path for simple buffer-to-buffer copy compute shaders (is_copy()):
 * either a direct vkCmdCopyBuffer between resident g_res buffers inside the
 * open batch, or an immediate RAM copy for small non-resident buffers (<= 4K)
 * when neither side is pending on GPU. Larger copies stay on GPU via g_res so
 * they do not churn texture/res_buf caches or VRAM.
 * PROSPERO_VK_COPY_FAST=0: never.
 */
#define COPY_NOW_MAX 4096u

static bool res_or_vtx_overlaps(uint8_t vmid, uint64_t base, uint32_t bytes,
                                const ProsperoPhysRun *run, int n)
{
    uint32_t i, w;

    for (w = 0; w < ARRAY_SIZE(g_res_ht_mask); w++) {
        uint64_t m = g_res_ht_mask[w] | g_res_pending_mask[w];

        while (m) {
            const PvkResBuf *o = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if ((o->valid || o->pending) && o->nruns > 0 &&
                pvk_runs_overlap(o->run, o->nruns, run, n)) {
                return true;
            }
        }
    }
    for (i = 0; i < VTX_CACHE; i++) {
        const PvkVtxCopy *v = &g_vtx[i];

        if (v->valid && v->key.vmid == vmid &&
            v->key.base < base + bytes && base < v->key.base + v->key.span) {
            return true;
        }
    }
    return false;
}

static bool cs_copy_now(ProsperoGpuCp *cp, uint8_t vmid, uint64_t src_base,
                        uint64_t dst_base, uint32_t bytes, bool *changed)
{
    static uint8_t tmp[COPY_NOW_MAX];
    ProsperoPhysRun src_run[PVK_RES_RUNS], dst_run[PVK_RES_RUNS];
    uint32_t wrote = 0;
    int nsrc, ndst;

    if (bytes > COPY_NOW_MAX) {
        return false;
    }
    nsrc = prospero_cp_phys_runs(cp, vmid, src_base, bytes, src_run,
                                 PVK_RES_RUNS);
    ndst = prospero_cp_phys_runs(cp, vmid, dst_base, bytes, dst_run,
                                 PVK_RES_RUNS);
    if (nsrc <= 0 || ndst <= 0 ||
        runs_pending(src_run, nsrc) || runs_pending(dst_run, ndst) ||
        pvk_guest_reading(src_run, nsrc) || pvk_guest_reading(dst_run, ndst) ||
        pvk_runs_overlap(src_run, nsrc, dst_run, ndst) ||
        res_or_vtx_overlaps(vmid, dst_base, bytes, dst_run, ndst)) {
        return false;
    }
    if (!prospero_cp_mem_rw(cp, vmid, src_base, tmp, bytes, false)) {
        return false;
    }
    if (!prospero_cp_mem_equal(cp, vmid, dst_base, tmp, bytes)) {
        if (!prospero_cp_mem_rw(cp, vmid, dst_base, tmp, bytes, true)) {
            return false;
        }
        wrote = bytes;
    }
    *changed = wrote != 0;
    gpu_frame_mark("copy-now", src_base, dst_base, bytes, wrote);
    return true;
}

static bool cs_copy_res(ProsperoGpuCp *cp, uint8_t vmid,
                        const PvkStageBuffer *b0, const PvkStageBuffer *b1,
                        uint64_t bytes)
{
    static uint8_t tmp[65536];
    ProsperoPhysRun src_run[PVK_RES_RUNS], dst_run[PVK_RES_RUNS];
    ProsperoMemWatch dst_watch;
    PvkResBuf *src, *dst, *found_dst;
    VkCommandBuffer cmd;
    VkBufferCopy c = { 0, 0, bytes };
    uint64_t lo = 0, hi = bytes, at = 0;
    enum { COPY_SRC_RES, COPY_SRC_UPDATE, COPY_SRC_GUEST, COPY_SRC_RT } skind;
    bool alloc_dst = false;
    int nsrc = 0, ndst = 0, i;

    if (!res_buf_enabled() || g_side_open || bytes > PVK_RES_MAX) {
        return false;
    }
    src = res_ht_find(vmid, b0->base, b0->span, true);
    if (src && (!src->valid || src->storing || src->nruns <= 0 ||
                src->dev.cap < bytes || !res_buf_current(cp, src))) {
        src = NULL;
    }
    found_dst = res_ht_find(vmid, b1->base, b1->span, true);
    dst = found_dst;
    if (dst && (!dst->valid || dst->storing || !dst->has_shadow ||
                dst->nruns <= 0 || dst->dev.cap < bytes ||
                !res_buf_current(cp, dst))) {
        dst = NULL;
    }
    /*
     * When `dst` is not already resident & current, allow a write-only
     * full-buffer allocation (`bytes == b1->span > 64 KiB`, 1x need VRAM,
     * zero guest-buf-load, zero old shadow) if no other object holds pending
     * writes to `dst_run`.
     */
    if (!dst) {
        if (bytes != b1->span || bytes <= 65536u || (b1->base & 3u) ||
            !g_pvk.bind_buf) {
            return false;
        }
        ndst = prospero_cp_phys_runs(cp, vmid, b1->base, bytes, dst_run,
                                     PVK_RES_RUNS);
        if (ndst <= 0 || !pvk_guest_buffer_ok(dst_run, ndst, bytes) ||
            pvk_draw_pending_hit(dst_run, ndst)) {
            return false;
        }
        if (pvk_img_pending_hit(dst_run, ndst)) {
            /*
             * Flush overlapping pending stored images (just as cs-same would
             * on the fallback path) so full-buffer GPU copy avoids loading all
             * of `dst` from guest RAM. Only flush if `src` is valid & disjoint.
             */
            if (src) {
                if (pvk_runs_overlap(src->run, src->nruns, dst_run, ndst)) {
                    return false;
                }
            } else {
                int nchk = prospero_cp_phys_runs(cp, vmid, b0->base, bytes,
                                                 src_run, PVK_RES_RUNS);

                if (nchk <= 0 || pvk_runs_overlap(src_run, nchk, dst_run, ndst)) {
                    return false;
                }
            }
            if (!pvk_img_sync_runs(cp, dst_run, ndst) ||
                pvk_img_pending_hit(dst_run, ndst) ||
                pvk_draw_pending_hit(dst_run, ndst)) {
                return false;
            }
            /* Re-validate cached pointers after sync. */
            if (src && (!src->valid || src->storing)) {
                src = NULL;
            }
            found_dst = res_ht_find(vmid, b1->base, b1->span, true);
        }
        /* Flush any unrelated pending resident buffers overlapping dst_run. */
        {
            uint32_t w;
            bool flushed = false;

            for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
                uint64_t m = g_res_pending_mask[w];

                while (m) {
                    PvkResBuf *o = &g_res[(w << 6) + ctz64(m)];

                    m &= m - 1u;
                    if (o == found_dst || !o->pending || o->nnew <= 0 ||
                        !pvk_runs_overlap(o->new_run, o->nnew, dst_run, ndst)) {
                        continue;
                    }
                    if (!flushed) {
                        if (src) {
                            if (pvk_runs_overlap(src->run, src->nruns,
                                                 dst_run, ndst)) {
                                return false;
                            }
                        } else {
                            int nchk = prospero_cp_phys_runs(cp, vmid, b0->base,
                                                             bytes, src_run,
                                                             PVK_RES_RUNS);

                            if (nchk <= 0 ||
                                pvk_runs_overlap(src_run, nchk, dst_run, ndst)) {
                                return false;
                            }
                        }
                        flushed = true;
                    }
                    {
                        bool ok, outer = prospero_gpu_order_only;

                        prospero_gpu_order_only = true;
                        ok = res_buf_store(cp, o);
                        prospero_gpu_order_only = outer;
                        if (!ok) {
                            return false;
                        }
                    }
                }
            }
            if (flushed) {
                if (pvk_draw_pending_hit(dst_run, ndst) ||
                    pvk_img_pending_hit(dst_run, ndst)) {
                    return false;
                }
                if (src && (!src->valid || src->storing)) {
                    src = NULL;
                }
                found_dst = res_ht_find(vmid, b1->base, b1->span, true);
            }
        }
        if (found_dst && !found_dst->storing &&
            found_dst->used_by != g_pvk.serial) {
            dst = found_dst;
        } else {
            for (i = 0; i < (int)PVK_RES_BUFS; i++) {
                PvkResBuf *o = &g_res[i];

                if (o == src || o->used_by == g_pvk.serial || o->storing) {
                    continue;
                }
                if (!o->valid && !o->pending) {
                    dst = o;
                    break;
                }
                if (!o->pending && (!dst || o->stamp < dst->stamp)) {
                    dst = o;
                }
            }
        }
        if (!dst) {
            return false;
        }
        alloc_dst = true;
    }
    if (src == dst) {
        return false;
    }
    if (!alloc_dst) {
        ndst = dst->nruns;
        memcpy(dst_run, dst->run, ndst * sizeof(dst_run[0]));
    }
    if (src) {
        if (pvk_runs_overlap(src->run, src->nruns, dst_run, ndst)) {
            return false;
        }
        skind = COPY_SRC_RES;
    } else {
        nsrc = prospero_cp_phys_runs(cp, vmid, b0->base, bytes, src_run,
                                     PVK_RES_RUNS);
        if (nsrc <= 0 || pvk_runs_overlap(src_run, nsrc, dst_run, ndst)) {
            return false;
        }
        if (bytes == b0->span && bytes >= 65536u &&
            pvk_draw_pending_hit(src_run, nsrc)) {
            skind = COPY_SRC_RT;
        } else if (runs_pending(src_run, nsrc)) {
            if (!pvk_draw_pending_hit(src_run, nsrc) &&
                !pvk_img_pending_hit(src_run, nsrc) &&
                !pvk_buf_pending_hit(src_run, nsrc) &&
                pvk_guest_buffer_ok(src_run, nsrc, bytes)) {
                if (pvk_guest_batch_pending()) {
                    pvk_guest_batch_flush();
                }
                if (!pvk_cs_order_runs(src_run, nsrc)) {
                    return false;
                }
                skind = COPY_SRC_GUEST;
            } else {
                return false;
            }
        } else if (bytes <= sizeof(tmp) && !pvk_guest_reading(src_run, nsrc)) {
            if (!prospero_cp_mem_rw(cp, vmid, b0->base, tmp, (uint32_t)bytes,
                                    false)) {
                return false;
            }
            skind = COPY_SRC_UPDATE;
        } else if (pvk_guest_buffer_ok(src_run, nsrc, bytes)) {
            skind = COPY_SRC_GUEST;
        } else {
            return false;
        }
    }
    if (alloc_dst) {
        VkDeviceSize need = ROUND_UP(bytes, 256u);

        /* Can drop dead pending writes if we are overwriting found_dst 100%. */
        if (dst == found_dst && dst->pending) {
            res_set_pending(dst, false);
            pvk_publish_pending();
        }
        if (!prospero_cp_mem_watch(cp, vmid, b1->base, bytes, &dst_watch,
                                   NULL)) {
            return false;
        }
        res_ht_remove(dst);
        dst->valid = false;
        res_set_contents(dst, 0);
        if (!buffer_fit(&dst->dev, need)) {
            return false;
        }
        dst->direct = true;
        dst->full_written = true;
        dst->has_shadow = true;
        dst->part = need;
        dst->vmid = vmid;
        dst->base = b1->base;
        dst->span = bytes;
        dst->watch = dst_watch;
        dst->fast.round = 0;
        dst->checked_op = g_op_seq;
        dst->nruns = ndst;
        memcpy(dst->run, dst_run, ndst * sizeof(dst_run[0]));
        dst->valid = true;
        res_ht_insert(dst);
    }
    pvk_op_begin();
    pvk_guest_buf_written(dst->dev.buf);
    if (src) {
        src->used_by = g_pvk.serial;
        src->stamp = ++g_res_stamp;
    }
    dst->used_by = g_pvk.serial;
    dst->stamp = ++g_res_stamp;
    pvk_batch_end_pass();
    cmd = pvk_batch_begin();
    if (skind == COPY_SRC_RT) {
        if (!pvk_rt_tiled_to(cp, vmid, cmd, b0->base, bytes, dst->dev.buf)) {
            if (alloc_dst) {
                res_ht_remove(dst);
                dst->valid = false;
            }
            pvk_batch_op_done(NULL, false);
            return false;
        }
    } else if (skind == COPY_SRC_RES) {
        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        g_pvk.cmd_copy_buffer(cmd, src->dev.buf, dst->dev.buf, 1, &c);
    } else if (skind == COPY_SRC_UPDATE) {
        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_WRITE);
        g_pvk.cmd_update_buffer(cmd, dst->dev.buf, 0, bytes, tmp);
    } else {
        pvk_barrier_gpu_only(cmd);
        if (!pvk_guest_buffer_load(cmd, src_run, nsrc, bytes, dst->dev.buf,
                                   0)) {
            if (alloc_dst) {
                res_ht_remove(dst);
                dst->valid = false;
            }
            pvk_batch_op_done(NULL, false);
            return false;
        }
    }
    pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER |
                PVK_STAGE_VERTEX_INPUT | PVK_STAGE_DRAW_INDIRECT,
                PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_INDEX_READ |
                PVK_ACCESS_INDIRECT_READ);
    g_batch.last_was_compute = true;
    pvk_batch_leaves();
    if (!pvk_batch_op_done(NULL, false)) {
        return false;
    }
    g_cs.unwaited = pvk_batch_value();
    if (dst->pending) {
        lo = MIN(lo, dst->new_lo);
        hi = MAX(hi, dst->new_hi);
    }
    dst->new_lo = lo;
    dst->new_hi = hi;
    dst->nnew = 0;
    for (i = 0; i < dst->nruns; i++) {
        uint64_t len = dst->run[i].hi - dst->run[i].lo;
        uint64_t a = MAX(lo, at), z = MIN(hi, at + len);

        if (a < z) {
            dst->new_run[dst->nnew++] = (ProsperoPhysRun){
                dst->run[i].lo + a - at, dst->run[i].lo + z - at,
            };
        }
        at += len;
    }
    dst->frame_owner = gpu_frame_owner();
    res_set_pending(dst, true);
    res_set_contents(dst, ++g_res_contents);
    dst->lazy = res_tex_enabled() && res_tex_known(dst);
    pvk_publish_pending();
    gpu_frame_mark("copy-gpu", b0->base, b1->base, bytes,
                   (uint64_t)skind | (alloc_dst ? 8u : 0u));
    return true;
}

static bool cs_copy_fast(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s,
                         const uint32_t dim[3], bool *changed)
{
    static int on = -1;
    const PvkStageBuffer *b0 = &s->buf[0], *b1 = &s->buf[1];
    uint64_t n, bytes;
    uint32_t k;

    *changed = false;
    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_COPY_FAST"), "0") != 0;
    }
    if (!on || !s->spv.copy_dwords || s->spv.nbuffers != 2u ||
        dim[1] != 1u || dim[2] != 1u) {
        return false;
    }
    for (k = 0; k < 2u; k++) {
        uint32_t w1 = s->values[s->spv.buffers[k].node[1]];
        uint32_t w3 = s->values[s->spv.buffers[k].node[3]];

        /* STRIDE == 4, !SWIZZLE_ENABLE, !ADD_TID_ENABLE, 4-byte aligned */
        if (((w1 >> 16) & 0x3fffu) != 4u || (w1 >> 31) || (w3 & BIT(23)) ||
            (s->buf[k].base & 3u)) {
            return false;
        }
    }
    n = MIN((uint64_t)dim[0] * s->spv.copy_dwords, b1->span / 4u);
    if (!n) {
        return true;
    }
    bytes = n * 4u;
    if (b0->span < bytes) {
        return false;
    }
    if (b0->base == b1->base) {
        return true;
    }
    if (b0->base < b1->base + bytes && b1->base < b0->base + bytes) {
        return false;
    }
    if (cs_copy_res(cp, vmid, b0, b1, bytes)) {
        *changed = true;
        return true;
    }
    return cs_copy_now(cp, vmid, b0->base, b1->base, (uint32_t)bytes, changed);
}

/* Group counts copied from guest memory, one place for each submission. */
#define CS_ARGS_BYTES 65536u
static PvkBuffer g_cs_args;

static bool cs_args_slot(VkDeviceSize *off)
{
    static uint32_t next;

    QEMU_BUILD_BUG_ON(CS_ARGS_BYTES / 16u <= 4u * PVK_SLOTS);
    if (!g_cs_args.buf &&
        !buffer_create(&g_cs_args, CS_ARGS_BYTES,
                       0x02u | 0x100u /* INDIRECT */, true)) {
        return false;
    }
    *off = next;
    next = (next + 16u) % CS_ARGS_BYTES;
    return true;
}

/* Indirect draw arguments / count ring buffer in device-local VRAM. */
#define DRAW_ARGS_BYTES (1024u * KiB)
static PvkBuffer g_draw_args;
static uint32_t g_draw_args_next;

uint64_t pvk_res_buf_span_at(uint8_t vmid, uint64_t va)
{
    uint32_t i;

    for (i = 0; i < PVK_RES_BUFS; i++) {
        const PvkResBuf *s = &g_res[i];

        if ((s->valid || s->pending) && s->vmid == vmid &&
            va >= s->base && va - s->base < s->span) {
            return s->span - (va - s->base);
        }
    }
    return 0;
}

bool pvk_draw_args_need_flush(VkDeviceSize bytes)
{
    VkDeviceSize need = ROUND_UP(MAX(bytes, (VkDeviceSize)16u), 16u);

    return !g_side_open && g_batch.open && g_draw_args.buf &&
           g_draw_args_next + need > DRAW_ARGS_BYTES;
}

VkBuffer pvk_draw_args_alloc(VkDeviceSize bytes, VkDeviceSize *off)
{
    VkDeviceSize need = ROUND_UP(MAX(bytes, (VkDeviceSize)16u), 16u);

    if (need > DRAW_ARGS_BYTES / 2u) {
        return 0;
    }
    if (!g_draw_args.buf &&
        !buffer_create(&g_draw_args, DRAW_ARGS_BYTES,
                       0x02u | 0x20u | 0x100u /* DST | STORAGE | INDIRECT */,
                       true)) {
        return 0;
    }
    if (g_draw_args_next + need > DRAW_ARGS_BYTES) {
        g_draw_args_next = 0;
    }
    *off = g_draw_args_next;
    g_draw_args_next += (uint32_t)need;
    return g_draw_args.buf;
}

/*
 * Clamp an indirect draw count word in g_draw_args to max_count on the GPU.
 * NVIDIA Blackwell (RTX 5060 Ti) faults (DEVICE_LOST: write to 0x0) if
 * vkCmdDrawIndirectCount* sees a count word with bit 31 set (e.g. 0xffff0000).
 */
static const uint32_t g_count_clamp_spv[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x00000020u, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0006000bu, 0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu,
    0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u, 0x0005000fu, 0x00000005u,
    0x00000004u, 0x6e69616du, 0x00000000u, 0x00060010u, 0x00000004u, 0x00000011u,
    0x00000001u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u,
    0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u, 0x00000008u,
    0x00000042u, 0x00040006u, 0x00000008u, 0x00000000u, 0x00000064u, 0x00030005u,
    0x0000000au, 0x00000000u, 0x00030005u, 0x0000000du, 0x00000050u, 0x00040006u,
    0x0000000du, 0x00000000u, 0x00786469u, 0x00040006u, 0x0000000du, 0x00000001u,
    0x00706163u, 0x00030005u, 0x0000000fu, 0x00000070u, 0x00040047u, 0x00000007u,
    0x00000006u, 0x00000004u, 0x00030047u, 0x00000008u, 0x00000003u, 0x00050048u,
    0x00000008u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x0000000au,
    0x00000021u, 0x00000000u, 0x00040047u, 0x0000000au, 0x00000022u, 0x00000000u,
    0x00030047u, 0x0000000du, 0x00000002u, 0x00050048u, 0x0000000du, 0x00000000u,
    0x00000023u, 0x00000000u, 0x00050048u, 0x0000000du, 0x00000001u, 0x00000023u,
    0x00000004u, 0x00040047u, 0x0000001fu, 0x0000000bu, 0x00000019u, 0x00020013u,
    0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u,
    0x00000020u, 0x00000000u, 0x0003001du, 0x00000007u, 0x00000006u, 0x0003001eu,
    0x00000008u, 0x00000007u, 0x00040020u, 0x00000009u, 0x00000002u, 0x00000008u,
    0x0004003bu, 0x00000009u, 0x0000000au, 0x00000002u, 0x00040015u, 0x0000000bu,
    0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000bu, 0x0000000cu, 0x00000000u,
    0x0004001eu, 0x0000000du, 0x00000006u, 0x00000006u, 0x00040020u, 0x0000000eu,
    0x00000009u, 0x0000000du, 0x0004003bu, 0x0000000eu, 0x0000000fu, 0x00000009u,
    0x00040020u, 0x00000010u, 0x00000009u, 0x00000006u, 0x00040020u, 0x00000015u,
    0x00000002u, 0x00000006u, 0x0004002bu, 0x0000000bu, 0x00000018u, 0x00000001u,
    0x00040017u, 0x0000001du, 0x00000006u, 0x00000003u, 0x0004002bu, 0x00000006u,
    0x0000001eu, 0x00000001u, 0x0006002cu, 0x0000001du, 0x0000001fu, 0x0000001eu,
    0x0000001eu, 0x0000001eu, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200f8u, 0x00000005u, 0x00050041u, 0x00000010u, 0x00000011u,
    0x0000000fu, 0x0000000cu, 0x0004003du, 0x00000006u, 0x00000012u, 0x00000011u,
    0x00050041u, 0x00000010u, 0x00000013u, 0x0000000fu, 0x0000000cu, 0x0004003du,
    0x00000006u, 0x00000014u, 0x00000013u, 0x00060041u, 0x00000015u, 0x00000016u,
    0x0000000au, 0x0000000cu, 0x00000014u, 0x0004003du, 0x00000006u, 0x00000017u,
    0x00000016u, 0x00050041u, 0x00000010u, 0x00000019u, 0x0000000fu, 0x00000018u,
    0x0004003du, 0x00000006u, 0x0000001au, 0x00000019u, 0x0007000cu, 0x00000006u,
    0x0000001bu, 0x00000001u, 0x00000026u, 0x00000017u, 0x0000001au, 0x00060041u,
    0x00000015u, 0x0000001cu, 0x0000000au, 0x0000000cu, 0x00000012u, 0x0003003eu,
    0x0000001cu, 0x0000001bu, 0x000100fdu, 0x00010038u,
};

static struct {
    VkDevice dev;
    VkBuffer bound;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline pipe;
} g_count_clamp;

static bool count_clamp_init(void)
{
    if (g_count_clamp.dev == g_pvk.dev && g_count_clamp.pipe) {
        if (g_count_clamp.bound != g_draw_args.buf && g_draw_args.buf) {
            VkDescriptorBufferInfo bi = { g_draw_args.buf, 0, VK_WHOLE_SIZE };
            VkWriteDescriptorSet w = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_count_clamp.set,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &bi,
            };
            g_pvk.update_sets(g_pvk.dev, 1, &w, 0, NULL);
            g_count_clamp.bound = g_draw_args.buf;
        }
        return g_count_clamp.bound != 0;
    }
    memset(&g_count_clamp, 0, sizeof(g_count_clamp));
    if (!g_draw_args.buf) {
        return false;
    }
    VkDescriptorSetLayoutBinding b = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = 0x20u /* COMPUTE */,
    };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &b,
    };
    VkPushConstantRange pcr = {
        .stageFlags = 0x20u /* COMPUTE */,
        .offset = 0,
        .size = 8,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_count_clamp.dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &ps,
    };
    VkShaderModuleCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(g_count_clamp_spv),
        .pCode = g_count_clamp_spv,
    };
    VkShaderModule mod = 0;

    if (g_pvk.create_set_layout(g_pvk.dev, &dci, NULL,
                                &g_count_clamp.dsl) != VK_SUCCESS ||
        g_pvk.create_pipeline_layout(g_pvk.dev, &lci, NULL,
                                     &g_count_clamp.layout) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &pci, NULL,
                                     &g_count_clamp.pool) != VK_SUCCESS) {
        return false;
    }
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_count_clamp.pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &g_count_clamp.dsl,
    };
    if (g_pvk.allocate_sets(g_pvk.dev, &ai, &g_count_clamp.set) != VK_SUCCESS ||
        g_pvk.create_shader_module(g_pvk.dev, &sci, NULL, &mod) != VK_SUCCESS) {
        return false;
    }
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20u /* COMPUTE */,
            .module = mod,
            .pName = "main",
        },
        .layout = g_count_clamp.layout,
    };
    VkResult res = g_pvk.create_compute_pipelines(g_pvk.dev,
                                                  g_pvk.pipeline_cache, 1,
                                                  &cpci, NULL,
                                                  &g_count_clamp.pipe);
    g_pvk.destroy_shader_module(g_pvk.dev, mod, NULL);
    if (res != VK_SUCCESS) {
        g_count_clamp.pipe = 0;
        return false;
    }
    g_count_clamp.dev = g_pvk.dev;
    return count_clamp_init();
}

bool pvk_draw_count_clamp(VkCommandBuffer cmd, VkDeviceSize count_off,
                          uint32_t max_count)
{
    uint32_t pc[2] = { (uint32_t)(count_off >> 2), max_count };

    if (!count_clamp_init()) {
        return false;
    }
    pvk_barrier_transfer_to_compute(cmd);
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_count_clamp.pipe);
    g_pvk.cmd_bind_sets(cmd, 1 /* COMPUTE */, g_count_clamp.layout, 0, 1,
                        &g_count_clamp.set, 0, NULL);
    g_pvk.cmd_push_constants(cmd, g_count_clamp.layout, 0x20u /* COMPUTE */,
                             0, sizeof(pc), pc);
    g_pvk.cmd_dispatch(cmd, 1, 1, 1);
    return true;
}

/*
 * Prepare a GPU-side copy of [va, va + bytes) BEFORE pvk_batch_begin().
 * Only flushes an open batch when the source is pending outside g_res or
 * touched by g_batch.leaves (or when prospero_cp_mem_watch() schedules a
 * copy_queue store that the next batch must wait on).
 */
bool pvk_indirect_copy_prepare(ProsperoGpuCp *cp, uint8_t vmid,
                               uint64_t va, uint64_t bytes,
                               PvkIndirectCopy *out)
{
    ProsperoMemWatch w;
    bool arrived, in_batch;
    uint32_t wi;
    int n;

    memset(out, 0, sizeof(*out));
    if (!bytes || (va & 3u) || (bytes & 3u)) {
        return false;
    }
    for (wi = 0; wi < ARRAY_SIZE(g_res_pending_mask); wi++) {
        uint64_t m = g_res_pending_mask[wi];

        while (m) {
            PvkResBuf *s = &g_res[(wi << 6) + ctz64(m)];

            m &= m - 1u;
            if (s->valid && s->direct && s->vmid == vmid &&
                va >= s->base && va - s->base <= s->span &&
                bytes <= s->span - (va - s->base)) {
                out->valid = true;
                out->res_buf = s->dev.buf;
                out->res_off = va - s->base;
                out->bytes = bytes;
                return true;
            }
        }
    }
    /* Cross-VA alias: match against a pending resident buffer by physical PA. */
    if (bytes <= 4096u && ((va & 4095u) + bytes <= 4096u)) {
        uint64_t pa = 0;

        if (prospero_cp_phys_at(cp, vmid, va, &pa)) {
            ProsperoPhysRun r = { pa, pa + bytes };

            for (wi = 0; wi < ARRAY_SIZE(g_res_pending_mask); wi++) {
                uint64_t m = g_res_pending_mask[wi];

                while (m) {
                    PvkResBuf *s = &g_res[(wi << 6) + ctz64(m)];
                    uint64_t acc = 0;
                    int j;

                    m &= m - 1u;
                    if (!s->valid || !s->direct || s->storing ||
                        !res_buf_hits(s, &r, 1)) {
                        continue;
                    }
                    for (j = 0; j < s->nruns; j++) {
                        uint64_t rlen = s->run[j].hi - s->run[j].lo;
                        if (pa >= s->run[j].lo && r.hi <= s->run[j].hi) {
                            uint64_t off = acc + (pa - s->run[j].lo);
                            if (off + bytes <= s->span) {
                                out->valid = true;
                                out->res_buf = s->dev.buf;
                                out->res_off = off;
                                out->bytes = bytes;
                                return true;
                            }
                        }
                        acc += rlen;
                    }
                }
            }
        }
    }
    arrived = prospero_cp_mem_arrived(cp, vmid, va, bytes, false);
    in_batch = !g_side_open && g_batch.open && g_batch.leaves &&
               range_left(cp, vmid, va, bytes);
    /*
     * Fast-path for small already-arrived host RAM data (e.g. non-pending
     * indirect args/count or small IBs <= 64 KiB): read inline without
     * flushing g_batch or consuming guest-read slots; recorded via
     * vkCmdUpdateBuffer() directly into VRAM.
     */
    if (arrived && !in_batch && bytes <= 64u * KiB) {
        uint8_t *dst = bytes <= sizeof(out->cpu_inline)
                       ? out->cpu_inline : g_malloc(bytes);

        if (prospero_cp_mem_rw(cp, vmid, va, dst, bytes, false)) {
            out->valid = true;
            out->cpu_copy = true;
            out->cpu_data = dst;
            out->bytes = bytes;
            return true;
        }
        if (dst != out->cpu_inline) {
            g_free(dst);
        }
    }
    if ((!arrived || in_batch) && !g_side_open && g_batch.open) {
        pvk_batch_flush();
    }
    if (prospero_cp_mem_watch(cp, vmid, va, bytes, &w, NULL) &&
        (n = prospero_cp_phys_runs(cp, vmid, va, bytes, out->run,
                                   PVK_INDIRECT_RUNS)) > 0 &&
        pvk_guest_buffer_ok(out->run, n, bytes)) {
        if (!g_side_open && g_batch.open && g_copies.before) {
            pvk_batch_flush();
        }
        out->valid = true;
        out->nruns = n;
        out->bytes = bytes;
        return true;
    }
    /* Static / already-arrived host RAM fallback when guest runs exceed cap. */
    if (bytes <= 16u * MiB &&
        prospero_cp_mem_arrived(cp, vmid, va, bytes, false)) {
        uint8_t *buf = bytes <= sizeof(out->cpu_inline)
                       ? out->cpu_inline : g_malloc(bytes);

        if (prospero_cp_mem_rw(cp, vmid, va, buf, bytes, false)) {
            if (!g_side_open && g_batch.open && g_copies.before) {
                pvk_batch_flush();
            }
            out->valid = true;
            out->cpu_copy = true;
            out->cpu_data = buf;
            out->bytes = bytes;
            return true;
        }
        if (buf != out->cpu_inline) {
            g_free(buf);
        }
    }
    return false;
}

bool pvk_indirect_copy_record(VkCommandBuffer cmd,
                              const PvkIndirectCopy *c,
                              VkBuffer dst, VkDeviceSize dst_off)
{
    if (!c || !c->valid) {
        return false;
    }
    pvk_batch_end_pass();
    if (c->res_buf) {
        VkBufferCopy bc = { c->res_off, dst_off, c->bytes };

        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_READ);
        g_pvk.cmd_copy_buffer(cmd, c->res_buf, dst, 1, &bc);
        return true;
    }
    if (c->cpu_copy) {
        if (!c->cpu_data) {
            return false;
        }
        if (c->bytes <= 65536u) {
            g_pvk.cmd_update_buffer(cmd, dst, dst_off, c->bytes, c->cpu_data);
            return true;
        }
        {
            VkDeviceSize stage_off = 0;
            uint8_t *map = NULL;
            VkBufferCopy bc;

            if (!pvk_arena_alloc(c->bytes, &stage_off, &map)) {
                return false;
            }
            memcpy(map, c->cpu_data, c->bytes);
            bc = (VkBufferCopy){ stage_off, dst_off, c->bytes };
            g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, dst, 1, &bc);
            return true;
        }
    }
    pvk_barrier_gpu_only(cmd);
    return pvk_guest_buffer_load(cmd, c->run, c->nruns, c->bytes, dst, dst_off);
}

/* Cache of GPU-resident index buffers for GPU-side indirect draws. */
#define PVK_IDX_CACHE 128u
typedef struct PvkIdxEntry {
    bool valid;
    uint8_t vmid;
    uint32_t used_batch;
    uint64_t va, bytes, stamp;
    PvkBuffer dev;
    ProsperoMemWatch watch;
    ProsperoWatchFast fast;
} PvkIdxEntry;

static PvkIdxEntry g_idx_cache[PVK_IDX_CACHE];
static uint64_t g_idx_clock;

bool pvk_idx_buf_prepare(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         uint64_t bytes, PvkIndirectCopy *copy_out,
                         VkBuffer *cached_buf, VkDeviceSize *cached_off)
{
    uint64_t delta, base_al, copy_bytes;
    uint32_t i;

    memset(copy_out, 0, sizeof(*copy_out));
    *cached_buf = 0;
    *cached_off = 0;
    if (!bytes || (va & 1u) || bytes > 64u * MiB) {
        return false;
    }
    delta = va & 3u;
    for (i = 0; i < PVK_IDX_CACHE; i++) {
        PvkIdxEntry *c = &g_idx_cache[i];

        if (c->valid && c->vmid == vmid && c->va == va && c->bytes == bytes &&
            c->watch.epoch &&
            prospero_cp_mem_arrived(cp, vmid, va, bytes, false) &&
            prospero_cp_mem_unchanged_fast(cp, vmid, va, bytes,
                                           &c->watch, &c->fast)) {
            c->stamp = ++g_idx_clock;
            c->used_batch = pvk_batch_serial();
            *cached_buf = c->dev.buf;
            *cached_off = delta;
            return true;
        }
    }
    base_al = va - delta;
    copy_bytes = ROUND_UP(bytes + delta, 4u);
    return pvk_indirect_copy_prepare(cp, vmid, base_al, copy_bytes, copy_out);
}

bool pvk_idx_buf_record(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                        uint64_t va, uint64_t bytes,
                        const PvkIndirectCopy *copy,
                        VkBuffer *out_buf, VkDeviceSize *out_off)
{
    PvkIdxEntry *e = NULL, *lru = &g_idx_cache[0];
    uint64_t delta = va & 3u;
    uint64_t need = ROUND_UP(bytes + delta, 4u);
    uint32_t cur_batch = pvk_batch_serial();
    ProsperoMemWatch w;
    uint32_t i;

    for (i = 0; i < PVK_IDX_CACHE; i++) {
        PvkIdxEntry *c = &g_idx_cache[i];

        if (c->valid && c->vmid == vmid && c->va == va && c->bytes == bytes) {
            e = c;
            break;
        }
        if (!c->valid || c->stamp < lru->stamp) {
            lru = c;
        }
    }
    if (!e) {
        e = lru;
    }
    e->valid = false;
    e->fast.round = 0;
    if (!e->dev.buf || e->dev.cap < need) {
        if (e->dev.buf) {
            pvk_defer_buffer(&e->dev);
        }
        if (!buffer_create(&e->dev, ROUND_UP(need, 4096u),
                           0x02u | 0x40u /* TRANSFER_DST | INDEX */, true)) {
            return false;
        }
    } else if (cur_batch && e->used_batch == cur_batch) {
        pvk_batch_end_pass();
        pvk_barrier(cmd, PVK_STAGE_VERTEX_INPUT, PVK_STAGE_TRANSFER,
                    PVK_ACCESS_INDEX_READ, PVK_ACCESS_TRANSFER_WRITE);
    }
    if (!pvk_indirect_copy_record(cmd, copy, e->dev.buf, 0)) {
        return false;
    }
    e->vmid = vmid;
    e->va = va;
    e->bytes = bytes;
    e->stamp = ++g_idx_clock;
    e->used_batch = cur_batch;
    if (!copy->res_buf &&
        (copy->cpu_copy || (copy->nruns > 0 &&
                            !runs_pending(copy->run, copy->nruns))) &&
        prospero_cp_mem_watch(cp, vmid, va, bytes, &w, NULL)) {
        e->watch = w;
        prospero_cp_watch_fast_record(cp, vmid, va, bytes, &e->fast);
        e->valid = true;
    } else {
        e->watch.epoch = 0;
        e->valid = false;
    }
    *out_buf = e->dev.buf;
    *out_off = delta;
    return true;
}

/*
 * Targeted small readback (<= 64 bytes) straight from a pending resident
 * compute buffer in VRAM without flushing the entire multi-MB buffer to RAM.
 */
static bool vk_backend_read_small(ProsperoGpuCp *cp, uint64_t pa, void *buf,
                                  uint32_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };
    PvkResBuf *hit = NULL;
    uint64_t hit_off = 0;
    VkDeviceSize off;
    uint8_t *map;
    uint32_t wi;
    int j;

    if (!len || len > 64u || !g_pvk.ready || g_cs.flushing || g_side_open ||
        g_batch.recording || prospero_gpu_order_only) {
        return false;
    }
    if (!pvk_draw_sure(cp) || pvk_draw_pending_hit(&r, 1) ||
        pvk_img_pending_hit(&r, 1)) {
        return false;
    }
    for (wi = 0; wi < ARRAY_SIZE(g_res_pending_mask); wi++) {
        uint64_t m = g_res_pending_mask[wi];

        while (m) {
            PvkResBuf *s = &g_res[(wi << 6) + ctz64(m)];

            m &= m - 1u;
            if (!s->pending || !res_buf_hits(s, &r, 1)) {
                continue;
            }
            if (hit || !s->direct || !s->valid || s->storing ||
                s == g_buf_checking || s->span < MiB) {
                return false;
            }
            uint64_t acc = 0;
            for (j = 0; j < s->nruns; j++) {
                uint64_t rlen = s->run[j].hi - s->run[j].lo;
                if (pa >= s->run[j].lo && r.hi <= s->run[j].hi) {
                    hit = s;
                    hit_off = acc + (pa - s->run[j].lo);
                    break;
                }
                acc += rlen;
            }
            if (!hit || hit_off + len > s->span) {
                return false;
            }
        }
    }
    if (!hit) {
        return false;
    }
    /* Ensure any older GPU job touching [pa, pa + len) has settled first. */
    if (!pvk_cs_sync_range(pa, len)) {
        return false;
    }
    if (!pvk_side_begin()) {
        return false;
    }
    if (!pvk_arena_reserve(4096u) ||
        !pvk_arena_alloc(ROUND_UP(len, 4u), &off, &map)) {
        pvk_side_end();
        return false;
    }
    {
        VkCommandBuffer cmd = pvk_begin();
        VkBufferCopy c = { hit_off, off, len };

        pvk_barrier_gpu_only(cmd);
        g_pvk.cmd_copy_buffer(cmd, hit->dev.buf, g_pvk.arena.buf, 1, &c);
        pvk_barrier_host_read(cmd);
    }
    if (!pvk_submit_wait()) {
        pvk_side_end();
        return false;
    }
    memcpy(buf, map, len);
    pvk_side_end();
    gpu_frame_mark("res-read-small", hit->base, hit_off, len, hit->span);
    return true;
}

/*
 * What a stage may need of the arena is much more than what it does need when
 * its images are on the host GPU already: 677 MB for nothing (run 490). So a
 * dispatch gets a bit more than the ones before it used, and if that is not
 * enough, it starts over with all of it.
 */
typedef struct CsSoft {
    uint64_t pgm;
    uint32_t x, y;
    VkDeviceSize used;
    uint32_t hard;                      /* so often without guessing */
} CsSoft;

static CsSoft g_cs_soft[1024];
static bool g_cs_soft_missed;

static CsSoft *cs_soft_slot(const PvkStage *s, const uint32_t dim[3])
{
    uint64_t h = (s->pgm_addr >> 8) * 0x9e3779b97f4a7c15ULL ^
                 ((uint64_t)dim[0] << 32 | dim[1]) * 0xc2b2ae3d27d4eb4fULL;

    return &g_cs_soft[h >> 54];
}

static VkDeviceSize cs_soft_bytes(const PvkStage *s, const uint32_t dim[3],
                                  VkDeviceSize hard)
{
    /* PROSPERO_VK_ARENA_GUESS=0: all of it; low, for tests: far too little */
    static int guess = -1;
    CsSoft *e = cs_soft_slot(s, dim);
    VkDeviceSize soft;

    if (guess < 0) {
        const char *v = getenv("PROSPERO_VK_ARENA_GUESS");

        guess = !g_strcmp0(v, "0") ? 0 : !g_strcmp0(v, "low") ? 2 : 1;
    }
    if (guess == 2 && arena_ring()) {
        if (g_cs_soft_missed) {
            g_cs_soft_missed = false;
            return hard;
        }
        return MIN(hard, 64u * KiB);
    }
    if (!guess || hard < 32u * MiB || !arena_ring() || e->pgm != s->pgm_addr ||
        e->x != dim[0] || e->y != dim[1]) {
        return hard;
    }
    if (e->hard) {
        e->hard--;
        return hard;
    }
    soft = e->used + e->used / 4u + 8u * MiB;
    return MIN(soft, hard);
}

static void cs_soft_learn(const PvkStage *s, const uint32_t dim[3],
                          VkDeviceSize used, VkDeviceSize hard, bool missed)
{
    CsSoft *e = cs_soft_slot(s, dim);

    g_cs_soft_missed = missed;
    if (hard < 32u * MiB && !missed) {
        return;
    }
    if (e->pgm != s->pgm_addr || e->x != dim[0] || e->y != dim[1]) {
        *e = (CsSoft){ .pgm = s->pgm_addr, .x = dim[0], .y = dim[1] };
    }
    if (missed) {
        e->hard = 16;
    }
    e->used = MAX(used, e->used - e->used / 16u);
    gpu_frame_mark(missed ? "arena-short" : "arena-use", s->pgm_addr, used,
                   hard, e->used);
}

static void film_record(ProsperoGpuCp *cp, uint8_t vmid,
                        const CpPipelineState *st, const uint32_t dim[3],
                        const PvkStage *s)
{
    ProsperoFilmUse use[RDNA_SPIRV_MAX_BUFFERS + RDNA_SPIRV_MAX_IMAGES];
    uint32_t n = 0, i;

    memset(use, 0, sizeof(use));
    for (i = 0; i < s->spv.nbuffers + s->spv.nimages; i++) {
        bool b = i < s->spv.nbuffers;
        const PvkStageBuffer *buf = &s->buf[i];
        const PvkStageImage *im = &s->image[i - (b ? 0 : s->spv.nbuffers)];
        const ProsperoImage *img = b ? &buf->img : &im->img;
        ProsperoFilmUse *u = &use[n++];

        u->base = b ? buf->base : im->start;
        u->span = b ? buf->span : im->span;
        u->written = b && s->spv.buffers[i].written;
        u->image = !b || s->spv.buffers[i].image;
        u->stride = b ? buf->stride : 0;
        u->size_word = b ? buf->size_word : 0;
        if (u->image) {
            u->w = img->width;
            u->h = img->height;
            u->d = img->depth;
            u->pitch = img->pitch;
            u->sw = img->sw_mode;
            u->type = img->type;
            u->format = img->format;
            u->slice = img->base_array;
            u->level = img->base_level;
        }
    }
    prospero_film_rec_dispatch(cp, vmid, st, dim, prospero_film_queue, use, n,
                               s->node_addr, s->spv.nnodes);
}

static const char *try_compute(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpPipelineState *st,
                               const uint32_t dim[3], uint64_t args,
                               PvkStage *s, bool *wb_failed)
{
    ProsperoPhysRun args_run[4];
    VkDeviceSize args_off = 0;
    int nargs = 0;
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS,
        .rsrc2 = st->cs_rsrc2,
    };
    VkShaderModule mod;
    VkPipeline pipe;
    VkCommandBuffer cmd;
    VkBuffer records;
    const char *why;
    uint64_t hash;
    uint32_t i;
    bool mirror, defer, checked, trusted;
    VkDeviceSize hard, soft, arena_from;
    PvkCsJob *job;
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
    uint32_t threads = opt.local[0] * opt.local[1] * opt.local[2];
    if (!(st->cs_dispatch_initiator & (1u << 15))) {
        if (!(threads % 64)) {
            opt.wave64_count = threads / 64;
        } else if (threads > 1 && threads < 64 && (st->cs_rsrc2 >> 15 & 511u)) {
            /*
             * One wave that is not full keeps step just the same, and its
             * lanes pass values through LDS without a barrier: the
             * deblocking of RE3's movies has groups of 63 and 60.
             */
            opt.wave64_count = 1;
        }
    }
    int64_t prof_c;
    typeof(&g_cs_loads[0]) loads = cs_loads_of(vmid, st->cs_pgm_addr, false);

    opt.mrt_mask = loads && !loads->never ? loads->loads : 0;
compile_variant:
    prof_c = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(compile_span, "cs-compile");
    why = pvk_stage_compile_cached(cp, vmid, st->cs_pgm_addr, &opt, s);
    if (why && opt.mrt_mask) {
        loads->never = true;            /* or it is another program now */
        opt.mrt_mask = 0;
        goto compile_variant;
    }
    if (why) {
        return why;
    }
    gpu_frame_end(&compile_span);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_COMPILE, prof_c);
    if (s->spv.split_waves && dim[0] > 65535u / 4u) {
        return "split wave dispatch exceeds host limits";
    }
    if (args && s->spv.split_waves) {
        return "split wave dispatch with unknown group counts";
    }
    prof_c = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(resolve_span, "cs-resolve");
    why = pvk_stage_resolve(cp, vmid, s, st->cs_user_data, CP_CS_USER_DATA);
    gpu_frame_end(&resolve_span);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_RESOLVE, prof_c);
    if (pvk_stage_uint_variant(s, why, &opt)) {
        pvk_stage_release(s);
        goto compile_variant;
    }
    if (why) {
        return why;
    }
    if (s->waited && (loads = cs_loads_of(vmid, st->cs_pgm_addr, true))) {
        gpu_frame_mark("cs-loads", st->cs_pgm_addr, s->waited, loads->loads,
                       loads->never);
        loads->loads |= s->waited;
    }
    prof_c = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(pipe_span, "cs-pipeline");
    mod = s->spv_mod ? s->spv_mod : pvk_module(&s->spv, &hash);
    if (s->spv_mod) {
        hash = s->spv_hash;
    }
    pipe = mod ? compute_pipeline(mod, hash, &s->spv) : 0;
    gpu_frame_end(&pipe_span);
    prospero_gpu_prof_add(PROSPERO_PROF_CS_COMPILE, prof_c);
    if (!pipe) {
        return "host pipeline creation failed";
    }
    gpu_frame_mark("shader", hash, 0, 0, 0);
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
    if (unlikely(prospero_film_recording)) {
        film_record(cp, vmid, st, dim, s);
    }
    int64_t prof_t = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(same_span, "cs-same");
    if (args) {
        ProsperoMemWatch w;

        /* What the host GPU has there goes to guest memory, in order. */
        if (!prospero_cp_mem_watch(cp, vmid, args, 12, &w, NULL) ||
            (nargs = prospero_cp_phys_runs(cp, vmid, args, 12, args_run,
                                           ARRAY_SIZE(args_run))) <= 0 ||
            !pvk_guest_buffer_ok(args_run, nargs, 12) ||
            !cs_args_slot(&args_off)) {
            return "group counts out of the host GPU's reach";
        }
        goto run;
    }
    if (delay_store(cp, vmid, s, dim, hash, wb_failed)) {
        prospero_gpu_prof_add(PROSPERO_PROF_CS_SAME, prof_t);
        return *wb_failed ? "compute write-back failed" : NULL;
    }
    if (cs_fill_target(cp, vmid, s, dim)) {
        prospero_gpu_prof_add(PROSPERO_PROF_CS_SAME, prof_t);
        stage_invalidate_textures(vmid, s->spv.buffers, s->buf,
                                  s->spv.nbuffers);
        return NULL;
    }
    {
        bool copy_changed = false;

        if (cs_copy_fast(cp, vmid, s, dim, &copy_changed)) {
            prospero_gpu_prof_add(PROSPERO_PROF_CS_SAME, prof_t);
            if (copy_changed) {
                stage_invalidate_textures(vmid, s->spv.buffers, s->buf,
                                          s->spv.nbuffers);
            }
            return NULL;
        }
    }
    same_key = cs_same_key(cp, vmid, hash, dim, s);
    same_mem = same_key ? cs_same_memory(cp, vmid, s->buf, s->spv.nbuffers)
               : NULL;
    if (same_mem && cs_same_known(same_key, same_mem)) {
        cs_same_result(same_key, true);
        prospero_gpu_prof_add(PROSPERO_PROF_CS_SAME, prof_t);
        return NULL;
    }
run:
    gpu_frame_end(&same_span);
    if (!cs_room() && !pvk_cs_flush()) {
        *wb_failed = true;
        return "compute write-back failed";
    }
    if (args) {
        memset(s->cs_dim, 0, sizeof(s->cs_dim));
        memset(s->cs_local, 0, sizeof(s->cs_local));
    } else {
        memcpy(s->cs_dim, dim, sizeof(s->cs_dim));
        memcpy(s->cs_local, opt.local, sizeof(s->cs_local));
    }
    pvk_op_begin();
    pvk_vtx_unpin(false);
    pvk_bind_rt_views = cs_keep_rt_enabled();
    hard = pvk_stage_preload(cp, vmid, s);
    pvk_bind_rt_views = false;
    soft = args ? hard : cs_soft_bytes(s, dim, hard);
    /*
     * Flush an open batch before CS bind if this dispatch could trigger a
     * side submission (evicting/syncing a pending res_buf/store_img or waiting
     * on a PvkCsJob queued inside the open batch) or might abort/wait.
     */
    if (soft < hard || s->spv.can_fail || cs_check_all() ||
        (!g_side_open && g_batch.open &&
         (g_batch.used_img_pipe || g_batch.ops > 0))) {
        bool need_flush = soft < hard || cs_check_all() ||
                          g_batch.used_img_pipe;

        if (!need_flush && g_batch.open && g_batch.ops > 0) {
            uint32_t res_misses = 0, empty_slots = 0;
            bool slots_scanned = false, lru_clean = false;

            if (s->spv.can_fail && !(s->learned ? pvk_learned_trusted(s)
                                                : cs_trusted(hash))) {
                need_flush = true;
            }
            if (!need_flush) {
                g_img_bind = true;
                need_flush = batch_reads_pending(cp, vmid, s, false);
                g_img_bind = false;
            }
            for (i = 0; !need_flush && i < s->spv.nbuffers; i++) {
                const RdnaSpirvBuffer *b = &s->spv.buffers[i];
                const PvkStageBuffer *buf = &s->buf[i];

                if (!buf->span || buf->res || buf->kept || buf->vtx) {
                    continue;
                }
                if (b->image) {
                    /* Safe without flush iff resident, current, and DIRECT/DIRECT2. */
                    if (buf->layers || !store_img_hit_direct(cp, vmid, buf, false)) {
                        need_flush = true;
                    }
                    continue;
                }
                if (b->pages) {
                    /* Already preloaded into buf->kept or g_pages_copy. */
                    continue;
                }
                if (b->typed) {
                    if (b->typed_store) {
                        need_flush = true;
                    }
                    continue;
                }
                if ((b->raw_ptr && !b->written) || !res_buf_enabled() ||
                    buf->span > PVK_RES_MAX) {
                    continue;
                }
                if (!res_buf_check_no_side(cp, vmid, b, buf, &res_misses,
                                           &slots_scanned, &empty_slots,
                                           &lru_clean)) {
                    need_flush = true;
                }
            }
        }
        if (need_flush) {
            pvk_batch_flush();
        }
    }
    if (!pvk_arena_reserve(soft)) {
        return "host buffer allocation failed";
    }
    if (s->pages_why) {
        return s->pages_why;
    }
    g_lap.refused = false;
    arena_from = g_pvk.arena_used;
    prof_t = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(bind_span, "cs-bind");
    pvk_batch_end_pass();
    cmd = pvk_batch_begin();
    mirror = pvk_arena_mirror_begin();
    /* Targets still resident here are only sampled (touches_resident). */
    pvk_bind_rt_views = cs_keep_rt_enabled();
    g_img_bind = true;
    g_res_no_small = same_mem != NULL;
    why = pvk_stage_bind(cp, vmid, cmd, s, 0);
    if (soft < hard && (g_lap.refused ||
                        g_pvk.arena_used + 128u * KiB > arena_limit())) {
        why = pvk_arena_short;          /* also what goes on without it */
    }
    if (!args) {
        cs_soft_learn(s, dim, why ? hard : g_pvk.arena_used - arena_from, hard,
                      why == pvk_arena_short);
    }
    g_res_no_small = false;
    g_img_bind = false;
    pvk_bind_rt_views = false;
    gpu_frame_end(&bind_span);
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
    if (g_batch.last_was_compute) {
        /* Cover both prior compute writes and any transfers done during bind. */
        pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_DRAW_INDIRECT | PVK_STAGE_COMPUTE,
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_INDIRECT_READ | PVK_ACCESS_UNIFORM_READ |
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE);
    } else if (!g_side_open && g_batch.open && g_batch.ops > 0) {
        /* A prior draw in this open batch may have written targets/buffers. */
        pvk_barrier_gpu_only(cmd);
    } else if (!mirror) {
        pvk_barrier_transfer_to_compute(cmd);
    }
    if (args) {
        if (!pvk_guest_buffer_load(cmd, args_run, nargs, 12, g_cs_args.buf,
                                   args_off)) {
            pvk_submit_wait();
            pvk_textures_invalidate();
            return "group counts were unmapped while they were read";
        }
        pvk_barrier_transfer_to_compute(cmd);
    }
    checked = s->spv.can_fail || cs_check_all();
    trusted = checked && s->spv.can_fail && !cs_check_all() &&
              cs_async_enabled() &&
              (s->learned ? pvk_learned_trusted(s) : cs_trusted(hash)) &&
              cs_job_prepare(cp, g_cs.job[g_cs.n], vmid, s);
    checked &= !trusted;
    if (checked) {
        for (i = 0; i < s->spv.nbuffers; i++) {
            PvkStoreImage *e = s->buf[i].store;

            if (e && s->buf[i].direct && store_img_ensure_image(e) &&
                e->image_old) {
                store_img_copy(cmd, e, false);
            }
        }
        if (res_buf_backup(cmd, s, false)) {
            pvk_barrier_transfer_to_compute(cmd);
        }
    }
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_pvk.pipeline_layout, 0, 1, &g_pvk.sets[0],
                        0, NULL);
    pvk_checkpoint(cmd, s->pgm_addr | (uint64_t)vmid << 56);
    if (args) {
        gpu_frame_mark("cs-indirect", s->pgm_addr, args, args_run[0].lo, 0);
        g_pvk.cmd_dispatch_indirect(cmd, g_cs_args.buf, args_off);
    } else {
        g_pvk.cmd_dispatch(cmd, dim[0] * (s->spv.split_waves ? 4u : 1u),
                           dim[1], dim[2]);
    }
    g_batch.last_was_compute = true;
    pvk_batch_leaves();
    /* A loop shader may be abandoned: its images change only afterwards. */
    records = mirror ? g_pvk.dev_arena.buf : g_pvk.arena.buf;
    if (stage_has_records(s) && !checked) {
        store_img_resolve(cmd, s, records);
    }
    if (mirror) {
        pvk_arena_mirror_download(cmd);
    }
    if (trusted || checked || pvk_stage_needs_writeback(s)) {
        pvk_batch_mark_host_writes();
    }
    /* A loop shader's status says whether its results count: wait for it. */
    job = g_cs.job[g_cs.n];
    defer = cs_async_enabled() && !checked &&
            cs_job_prepare(cp, job, vmid, s);
    prof_t = prospero_gpu_prof_now();
    if (defer ? !pvk_batch_op_done(NULL, false) : !pvk_submit_wait()) {
        return "host queue submission failed";
    }
    if (defer) {
        cs_put_typed(cp, vmid, s, records);
        g_cs.unwaited = pvk_batch_value();
    } else {
        prospero_gpu_prof_add(PROSPERO_PROF_CS_GPU, prof_t);
    }
    if (prospero_gpu_prof_on()) {
        static unsigned logged_gpu, logged_rare;

        if (logged_gpu++ < 64u || logged_gpu % 64u == 0 ||
            ((rdna_spirv_uint_images(&opt) || s->spv.uses_lds) &&
             logged_rare++ < 1024u)) {
            qemu_log("prospero-prof: cs pgm=0x%" PRIx64 " dim=%ux%ux%u "
                     "local=%ux%ux%u buffers=%u span0=%" PRIu64 " span1=%"
                     PRIu64 " images=%u loop=%d %s=%" PRId64
                     "us\n", st->cs_pgm_addr, dim[0], dim[1], dim[2],
                     opt.local[0], opt.local[1], opt.local[2],
                     s->spv.nbuffers, s->buf[0].span, s->buf[1].span,
                     s->spv.nimages, s->spv.has_loop,
                     defer ? "submit" : "gpu",
                     (prospero_gpu_prof_now() - prof_t) / 1000);
        }
    }
    prof_t = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(wb_span, "cs-wb");
    why = s->learned && !trusted ? pvk_learned_check(cp, vmid, s) : NULL;
    if (why || (checked && ldl_le_p(g_pvk.arena.map + s->status_offset))) {
        /* The next run starts from what was there before. */
        cmd = pvk_begin();
        res_buf_backup(cmd, s, true);
        store_img_undo(cmd, s);
        pvk_submit_wait();
        if (why) {
            return why;
        }
        return s->spv.uses_lds ? "LDS or control flow status failed" :
               "loop exceeded the host iteration budget";
    }
    if (checked && s->spv.can_fail) {
        cs_ran(hash, true);
    }
    if (!args) {
        delay_learn(s, dim, hash);
    }
    if (stage_has_records(s) && checked) {
        store_img_resolve(pvk_begin(), s, records);
        if (!pvk_submit_wait()) {
            return "host queue submission failed";
        }
    }
    if (defer) {
        cs_job_queue(job, s, trusted ? hash : 0, g_steal_pointer(&same_key),
                     g_steal_pointer(&same_mem));
    }
    res_buf_written(s);
    store_img_dispatched(s);
    if (defer) {
        pvk_publish_pending();
    } else {
        if (!pvk_stage_writeback(cp, vmid, s)) {
            *wb_failed = true;
            prospero_gpu_prof_add(PROSPERO_PROF_CS_WB, prof_t);
            pvk_textures_invalidate();
            return "compute write-back failed";
        }
        if (same_mem) {
            g_autoptr(GByteArray) after = cs_same_memory(cp, vmid, s->buf,
                                                         s->spv.nbuffers);

            cs_same_result(same_key, false);
            if (cs_same_bytes(after, same_mem)) {
                cs_same_learn(g_steal_pointer(&same_key),
                              g_steal_pointer(&same_mem));
            }
        }
        prospero_gpu_prof_add(PROSPERO_PROF_CS_WB, prof_t);
    }
    /* The dispatch may have changed texture memory. */
    stage_invalidate_textures(vmid, s->spv.buffers, s->buf, s->spv.nbuffers);
    return NULL;
}

/* ----------------------------------------------------------------- backend */

static bool vk_backend_probe(void)
{
    return pvk_ensure_init();
}

static bool vk_backend_flush(ProsperoGpuCp *cp)
{
    bool ok;

    pvk_guest_copy_lbl_flush();
    ok = pvk_draw_sure(cp) & prospero_gpu_sw_backend.flush(cp);

    /* Also after losing the device: resident pixels are then gone, which has
     * to be reported before software reads the stale guest copy. */
    ok &= pvk_cs_flush();
    ok &= pvk_draw_flush(cp);
    if (g_pvk.ready) {
        pvk_textures_invalidate();
        cache_save_due();
    }
    return ok;
}

/*
 * Before the interpreter runs a program. What it reads or writes through the
 * CP is fetched from the host GPU when it gets there, so finished targets and
 * stored images can stay: one small dispatch in software used to send 14 of
 * them back and forth, 94 ms a frame in RE3. PROSPERO_VK_SW_LAZY=0 stores
 * everything first.
 */
static bool vk_software_begin(ProsperoGpuCp *cp)
{
    static int lazy = -1;

    if (lazy < 0) {
        lazy = g_strcmp0(getenv("PROSPERO_VK_SW_LAZY"), "0") != 0;
    }
    if (!lazy) {
        return vk_backend_flush(cp);
    }
    return prospero_gpu_sw_backend.flush(cp) & pvk_cs_flush() &
           pvk_draw_settle(cp);
}

static bool vk_backend_settle(ProsperoGpuCp *cp)
{
    bool ok = pvk_draw_sure(cp) & prospero_gpu_sw_backend.flush(cp);

    return pvk_draw_settle(cp) && ok;
}

static bool vk_backend_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    bool ok = pvk_draw_sure(cp);

    ok &= pvk_cs_sync_range(pa, len);
    ok &= pvk_buf_sync_range(cp, pa, len);
    ok &= pvk_img_sync_range(cp, pa, len);
    return pvk_draw_sync_range(cp, pa, len) && ok;
}

static bool vk_backend_prepare_checkpoint(ProsperoGpuCp *cp, Error **errp)
{
    if (!pvk_draw_sure(cp) || !g_pvk.ready || !pvk_drain() ||
        !pvk_cs_flush() || !pvk_draw_checkpoint_writeback(cp)) {
        error_setg(errp, "prospero-vk: checkpoint render-target write-back failed");
        return false;
    }
    pvk_textures_invalidate();
    return true;
}

static void vk_backend_finish_draws(void)
{
    pvk_draw_sure(NULL);
    pvk_drain();
}

/* The CPU is about to be told: dispatches first, then what they left. */
static bool vk_backend_store_buffers(ProsperoGpuCp *cp)
{
    bool ok = pvk_draw_sure(cp);

    ok &= pvk_cs_flush();
    ok &= pvk_buf_store_all(cp, false);
    /* Once: the queue this fails stops until it is reset. */
    if (g_cs.failed) {
        g_cs.failed = false;
        pvk_publish_pending();
        ok = false;
    }
    return ok;
}

/*
 * perf-max: the host GPU writes the signal's value to memory itself, so what
 * comes next there may read it without a wait (RE3 keeps one in a buffer that
 * its next dispatch binds: 14 ms a frame in run 489). The guest may see it
 * as soon as it is there, so nothing before it may still need the CPU. That
 * goes for a clock as well: read when all is done, it kept every signal behind
 * it from being written here, 43 ms a frame in run 498. So it is the time at
 * which the work was given to the host GPU: early by what is queued, but never
 * before an older one. PROSPERO_VK_LABELS=0 turns it off.
 */
static bool cs_signal_direct(const ProsperoGpuSignal *sig,
                             const ProsperoPhysRun *run, int nruns,
                             bool in_batch, uint64_t *out_value)
{
    static int on = -1;
    uint32_t le[PROSPERO_SIGNAL_DWORDS], bytes, i;
    uint64_t value;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_LABELS"), "0") != 0;
    }
    if (!on || (sig->data_sel > 4u && sig->data_sel != PROSPERO_SIGNAL_DATA)) {
        return false;
    }
    if (g_cs.non_direct) {
        for (i = 0; i < g_cs.n; i++) {
            const PvkCsJob *o = g_cs.job[i];

            if (!o->direct && o->at != PVK_CS_NO_STORE) {
                /* Which, and what of it is left for the CPU. */
                gpu_frame_mark("label-held", sig->addr, sig->data_sel, o->value,
                               o->is_signal | (o->res != NULL) << 1 |
                               (o->img != NULL) << 2 | (o->slot != NULL) << 3 |
                               (o->same_mem != NULL) << 4);
                return false;
            }
        }
    }
    bytes = prospero_gpu_signal_bytes(sig);
    if (!bytes) {
        return true;
    }
    if (sig->data_sel == PROSPERO_SIGNAL_DATA) {
        for (i = 0; i < sig->ndata; i++) {
            le[i] = cpu_to_le32(sig->data[i]);
        }
    } else {
        value = sig->data_sel > 2u ? prospero_gpu_clock() : sig->val;
        le[0] = cpu_to_le32((uint32_t)value);
        le[1] = cpu_to_le32((uint32_t)(value >> 32));
    }
    if (in_batch && !g_side_open &&
        (g_batch.open || pvk_guest_label_can_record(run, nruns, bytes))) {
        VkCommandBuffer cmd = g_batch.open ? g_pvk.cmd : pvk_batch_begin();

        if (pvk_guest_label_record(cmd, run, nruns, le, bytes)) {
            *out_value = g_cs.unwaited = g_batch.value;
            return true;
        }
    }
    value = pvk_guest_label(run, nruns, le, bytes, sig->int_sel != 0);
    if (!value) {
        return false;
    }
    *out_value = g_cs.unwaited = value;
    return true;
}

/*
 * The guest's signal joins the queue behind everything it stands for. What a
 * CPU may read then is copied out by the host GPU without waiting: the first
 * wait would be for all the work before it, which only moves the stall.
 */
/*
 * Collect up to `max_n` small (< 64 KiB), non-owed, non-overlapping direct
 * eager g_res buffers that can be merged inline into g_batch. Sets *has_rem
 * if any other eager g_res buffers remain for store_eager().
 */
static uint32_t res_buf_eager_inline_collect(PvkResBuf **list, uint32_t max_n,
                                             bool *has_rem)
{
    PvkResBuf *cand[64], *rem[64];
    uint32_t ncand = 0, nrem = 0, n = 0, w, i, j;

    *has_rem = false;
    if (g_side_open || g_cs.flushing) {
        *has_rem = true;
        return 0;
    }
    for (w = 0; w < ARRAY_SIZE(g_res_pending_mask); w++) {
        uint64_t m = g_res_pending_mask[w];

        while (m) {
            PvkResBuf *s = &g_res[(w << 6) + ctz64(m)];

            m &= m - 1u;
            if (!s->pending || s->lazy) {
                continue;
            }
            if (ncand < MIN(max_n, (uint32_t)ARRAY_SIZE(cand)) &&
                g_cs.n + ncand + 3u <= PVK_CS_JOBS &&
                s->direct && !s->storing && !s->full_written &&
                s->dev.cap >= 2u * s->part + s->span &&
                pvk_guest_buf_store_inline_ok(s->new_run, s->nnew,
                                              s->new_hi - s->new_lo)) {
                cand[ncand++] = s;
            } else {
                *has_rem = true;
                if (nrem == ARRAY_SIZE(rem)) {
                    return 0;
                }
                rem[nrem++] = s;
            }
        }
    }
    for (i = 0; i < ncand; i++) {
        bool clash = false;

        for (j = 0; j < nrem && !clash; j++) {
            clash = pvk_runs_overlap(cand[i]->new_run, cand[i]->nnew,
                                     rem[j]->new_run, rem[j]->nnew);
        }
        for (j = 0; j < n && !clash; j++) {
            clash = pvk_runs_overlap(cand[i]->new_run, cand[i]->nnew,
                                     list[j]->new_run, list[j]->nnew);
        }
        if (clash) {
            *has_rem = true;
            if (nrem < ARRAY_SIZE(rem)) {
                rem[nrem++] = cand[i];
            } else {
                return 0;
            }
        } else {
            list[n++] = cand[i];
        }
    }
    return n;
}

/* Record `list[0..n-1]` small eager direct g_res stores inline into g_batch. */
static bool store_eager_inline_list(ProsperoGpuCp *cp, PvkResBuf *const *list,
                                    uint32_t n)
{
    int wr[64];
    uint32_t i;
    VkCommandBuffer cmd;
    uint64_t bval;
    uint32_t expected_epoch;

    if (!n || n > ARRAY_SIZE(wr)) {
        return !n;
    }
    /* Check external writes before modifying g_batch so failures fall back cleanly. */
    {
        ProsperoPhysRun batch_runs[256];
        int nbatch_runs = 0;

        for (i = 0; i < n; i++) {
            PvkResBuf *s = list[i];

            pvk_cs_order_runs(s->new_run, s->nnew);
            if (s->nnew > 0 &&
                nbatch_runs + s->nnew <= (int)ARRAY_SIZE(batch_runs)) {
                memcpy(batch_runs + nbatch_runs, s->new_run,
                       (size_t)s->nnew * sizeof(batch_runs[0]));
                nbatch_runs += s->nnew;
            }
        }
        prospero_cp_exact_batch_begin(cp, batch_runs, nbatch_runs);
        for (i = 0; i < n; i++) {
            PvkResBuf *s = list[i];
            const PvkResBuf *outer = g_buf_checking;

            g_buf_checking = s;
            wr[i] = prospero_cp_phys_written(cp, s->new_run, s->nnew,
                                             s->watch.epoch);
            g_buf_checking = outer;
            if (wr[i] < 0) {
                prospero_cp_exact_batch_end();
                return false;
            }
        }
        prospero_cp_exact_batch_end();
    }
    pvk_batch_end_pass();
    cmd = g_batch.open ? g_pvk.cmd : pvk_batch_begin();
    bval = g_batch.value;
    pvk_barrier_gpu_only(cmd);
    for (i = 0; i < n; i++) {
        PvkResBuf *s = list[i];

        pvk_guest_buf_written(s->dev.buf);
        if (!pvk_guest_buf_store_record(cmd, bval, s->new_run, s->nnew,
                                        s->new_hi - s->new_lo, s->dev.buf,
                                        s->new_lo, 2u * s->part + s->new_lo,
                                        wr[i] > 0)) {
            return false;
        }
    }
    pvk_barrier_compute_to_transfer(cmd);
    for (i = 0; i < n; i++) {
        PvkResBuf *s = list[i];
        VkBufferCopy same = { s->new_lo, 2u * s->part + s->new_lo,
                              s->new_hi - s->new_lo };

        g_pvk.cmd_copy_buffer(cmd, s->dev.buf, s->dev.buf, 1, &same);
    }
    pvk_barrier_gpu_only(cmd);
    pvk_batch_mark_host_writes();
    g_batch.last_was_compute = true;

    for (i = 0; i < n; i++) {
        res_set_pending(list[i], false);
        pvk_guest_mark_wrote(list[i]->new_run, list[i]->nnew);
    }
    expected_epoch = prospero_dirty_ops ? prospero_dirty_ops->now() : 0;
    for (i = 0; i < n; i++) {
        if (wr[i] > 0) {
            list[i]->valid = false;
        } else {
            pvk_res_buf_batch_done(cp, list[i], true, expected_epoch);
        }
    }
    for (i = 0; i < n; i++) {
        PvkResBuf *s = list[i];

        pvk_guest_stored(cp, s->vmid, bval, s->new_run, s->nnew, true);
        gpu_frame_mark("guest-buf-store", s->new_run[0].lo,
                       s->new_hi - s->new_lo, wr[i] > 0, bval);
    }
    pvk_publish_pending();
    return true;
}

static bool vk_backend_signal(ProsperoGpuCp *cp, const ProsperoGpuSignal *sig)
{
    ProsperoPhysRun sig_run[PVK_CS_RUNS];
    PvkResBuf *inline_list[64];
    int sig_nruns = 0;
    uint32_t sig_bytes = prospero_gpu_signal_bytes(sig);
    uint64_t sig_value;
    PvkCsJob *job;
    bool can_inline, inline_bufs = false, direct;

    if (!cs_async_enabled() || !g_pvk.ready || !pvk_draw_sure(cp)) {
        gpu_frame_mark("signal-now", sig->addr, 2, sig->data_sel, g_cs.n);
        return false;
    }
    cs_signals_due();
    /* Behind copies that are on their way it goes through their queue. */
    can_inline = !sig->int_sel && draw_async_enabled() &&
                 (g_batch.open || g_cs.unwaited) &&
                 !pvk_guest_unsubmitted() && !pvk_guest_copying() &&
                 !pvk_draw_eager_pending() && !pvk_img_eager_pending();
    if (can_inline && pvk_buf_eager_pending()) {
        bool has_rem = true;
        uint32_t n_inline = res_buf_eager_inline_collect(inline_list,
                                                         ARRAY_SIZE(inline_list),
                                                         &has_rem);
        if (has_rem || !n_inline ||
            !store_eager_inline_list(cp, inline_list, n_inline)) {
            can_inline = false;
        } else {
            inline_bufs = true;
        }
    }
    if (!can_inline && g_batch.open && !pvk_batch_flush()) {
        return false;
    }
    if (pvk_guest_unsubmitted()) {
        gpu_frame_mark("guest-unsubmitted", sig->addr, 0, 0, 0);
        return false;
    }
    if (!can_inline) {
        pvk_guest_batch_begin();
        if (!store_eager(cp, false, true) || g_cs.failed) {
            pvk_guest_batch_flush();
            gpu_frame_mark("signal-now", sig->addr, 3,
                           g_cs.failed | (g_cs.unwaited ? 0 : 2), g_cs.n);
            return false;
        }
    }
    if (g_cs.n == PVK_CS_JOBS ||
        (!g_cs.unwaited && !pvk_guest_batch_pending())) {
        if (inline_bufs && g_batch.open) {
            pvk_batch_flush();
        }
        pvk_guest_batch_flush();
        gpu_frame_mark("signal-now", sig->addr, 3,
                       g_cs.failed | (g_cs.unwaited ? 0 : 2), g_cs.n);
        return false;
    }
    if (sig_bytes) {
        sig_nruns = prospero_cp_phys_runs(cp, sig->vmid, sig->addr, sig_bytes,
                                          sig_run, PVK_CS_RUNS);
        if (sig_nruns < 0) {
            if (inline_bufs && g_batch.open) {
                pvk_batch_flush();
            }
            pvk_guest_batch_flush();
            gpu_frame_mark("signal-now", sig->addr, 4, 0, g_cs.n);
            return false;
        }
    }
    /* What only the host GPU has there is older, yet stored later. */
    if (sig->data_sel == PROSPERO_SIGNAL_DATA && sig_nruns > 0 &&
        (pvk_buf_pending_hit(sig_run, sig_nruns) ||
         pvk_img_pending_hit(sig_run, sig_nruns) ||
         pvk_draw_pending_hit(sig_run, sig_nruns))) {
        if (inline_bufs && g_batch.open) {
            pvk_batch_flush();
        }
        pvk_guest_batch_flush();
        gpu_frame_mark("signal-now", sig->addr, 4,
                       pvk_buf_pending_hit(sig_run, sig_nruns) |
                       pvk_img_pending_hit(sig_run, sig_nruns) << 1 |
                       pvk_draw_pending_hit(sig_run, sig_nruns) << 2,
                       g_cs.n);
        return false;
    }
    sig_value = g_cs.unwaited;
    /*
     * Run cs_signal_direct() BEFORE cs_job_new(): folding the label into
     * g_guest_batch submits the batched stores and calls pvk_guest_stored(),
     * which appends their PvkCsJobs to g_cs.job[g_cs.n++] first.
     */
    direct = cs_signal_direct(sig, sig_run, sig_nruns, can_inline, &sig_value);
    if (pvk_guest_batch_pending()) {
        pvk_guest_batch_flush();
        if (!direct) {
            sig_value = g_cs.unwaited;
        }
    }
    if (g_cs.n == PVK_CS_JOBS) {
        return false;
    }
    job = cs_job_new(cp, sig->vmid);
    if (sig_nruns > 0) {
        memcpy(job->run, sig_run, sig_nruns * sizeof(sig_run[0]));
        job->nruns = sig_nruns;
    }
    job->frame_owner = gpu_frame_owner();
    job->value = sig_value;
    job->is_signal = true;
    job->sig = *sig;
    job->direct = job->sig.written = direct;
    if (can_inline && direct && g_batch.open) {
        pvk_batch_op_done(NULL, false);
    } else if (can_inline && !direct && g_batch.open) {
        pvk_batch_flush();
    }
    g_cs.n++;
    if (!job->direct) {
        g_cs.non_direct++;
    }
    qatomic_inc(&prospero_gpu_signals_pending);
    pvk_publish_pending_add(sig_run, sig_nruns, true);
    return true;
}

static bool vk_backend_store_soon(ProsperoGpuCp *cp, bool wait)
{
    int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    uint32_t n;

    if (!cs_async_enabled() || !g_pvk.ready || !pvk_draw_sure(cp)) {
        return false;
    }
    if (g_batch.open && !pvk_batch_flush()) {
        return false;
    }
    if (pvk_guest_unsubmitted()) {
        return false;
    }
    pvk_guest_batch_begin();
    if (!store_eager(cp, false, true) || g_cs.failed) {
        pvk_guest_batch_flush();
        return false;
    }
    pvk_guest_batch_flush();
    pvk_guest_copy_lbl_flush();
    /* What is done goes to memory now; no signal may come to do that. */
    for (n = 0; n < g_cs.n && cs_reached(g_cs.job[n]->value, 0); n++) {
    }
    if (n) {
        cs_complete(n);
    }
    if (!wait) {
        return !g_cs.failed;
    }
    GPU_FRAME_OWNED(wait_span, "store-wait", 0, g_cs.unwaited);
    while (!cs_reached(g_cs.unwaited, 200000)) {
        if (prospero_gpu_cp_kicked(cp)) {
            return true;
        }
        if (g_get_monotonic_time() > end) {
            break;                      /* the wait in there reports it */
        }
    }
    return false;
}

/*
 * Copy a parked colour or depth render-target plane directly into a resident
 * buffer on the host GPU (e.g. RE3's depth-expand copy 0x201a8a0000 ->
 * 0x20198b0000), avoiding flushing all sibling MRT planes to guest RAM and
 * letting subsequent texture uploads read it directly via tex-from-buf.
 */
static bool vk_backend_copy_rt_to_res(ProsperoGpuCp *cp, uint8_t vmid,
                                      uint64_t src, uint64_t dst, uint64_t len)
{
    ProsperoPhysRun from[PVK_RES_RUNS], to[PVK_RES_RUNS];
    ProsperoMemWatch dst_watch;
    PvkResBuf *found_dst, *r = NULL;
    VkDeviceSize need;
    VkCommandBuffer cmd;
    bool alloc_dst = false;
    int nfrom, nto, i;

    if (!res_buf_enabled() || len < 4096u || len > PVK_RES_MAX ||
        (len & 3u) || !pvk_rt_has_tiled(vmid, src, len)) {
        return false;
    }
    nfrom = prospero_cp_phys_runs(cp, vmid, src, len, from, PVK_RES_RUNS);
    nto = prospero_cp_phys_runs(cp, vmid, dst, len, to, PVK_RES_RUNS);
    if (nfrom <= 0 || nto <= 0 || pvk_runs_overlap(from, nfrom, to, nto) ||
        pvk_draw_pending_hit(to, nto) || pvk_img_pending_hit(to, nto) ||
        pvk_guest_reading(to, nto)) {
        return false;
    }
    found_dst = res_ht_find(vmid, dst, len, true);
    /* Flush any unrelated resident buffers overlapping dst. */
    {
        bool flushed = false;

        for (i = 0; i < (int)PVK_RES_BUFS; i++) {
            PvkResBuf *o = &g_res[i];

            if (o == found_dst || !o->valid) {
                continue;
            }
            if (pvk_runs_overlap(o->run, o->nruns, to, nto)) {
                if (o->pending) {
                    if (!res_buf_store(cp, o)) {
                        return false;
                    }
                    flushed = true;
                } else {
                    res_ht_remove(o);
                    o->valid = false;
                    res_set_contents(o, 0);
                }
            }
        }
        if (flushed) {
            if (pvk_draw_pending_hit(to, nto) ||
                pvk_img_pending_hit(to, nto) ||
                !pvk_rt_has_tiled(vmid, src, len)) {
                return false;
            }
            found_dst = res_ht_find(vmid, dst, len, true);
        }
    }
    if (!pvk_cs_sync_runs(to, nto) || !pvk_rt_has_tiled(vmid, src, len)) {
        return false;
    }
    if (found_dst && !found_dst->storing &&
        found_dst->used_by != g_pvk.serial) {
        r = found_dst;
    } else {
        for (i = 0; i < (int)PVK_RES_BUFS; i++) {
            PvkResBuf *o = &g_res[i];

            if (o->used_by == g_pvk.serial || o->storing) {
                continue;
            }
            if (!o->valid && !o->pending) {
                r = o;
                break;
            }
            if (!o->pending && (!r || o->stamp < r->stamp)) {
                r = o;
            }
        }
    }
    if (!r) {
        return false;
    }
    need = ROUND_UP(len, 256u);
    /* Flush open batch so g_tile descriptor set for the new ring is free. */
    pvk_batch_flush();
    if (!pvk_arena_reserve(need + 256u * KiB)) {
        return false;
    }
    if (r == found_dst && r->pending) {
        res_set_pending(r, false);
        pvk_publish_pending();
    }
    if (!prospero_cp_mem_watch(cp, vmid, dst, len, &dst_watch, NULL)) {
        return false;
    }
    res_ht_remove(r);
    r->valid = false;
    res_set_contents(r, 0);
    if (!buffer_fit(&r->dev, need)) {
        return false;
    }
    alloc_dst = true;
    r->direct = true;
    r->full_written = true;
    r->has_shadow = true;
    r->part = need;
    r->vmid = vmid;
    r->base = dst;
    r->span = len;
    r->watch = dst_watch;
    r->fast.round = 0;
    r->checked_op = g_op_seq;
    r->nruns = nto;
    memcpy(r->run, to, nto * sizeof(to[0]));
    r->valid = true;
    res_ht_insert(r);

    pvk_op_begin();
    pvk_guest_buf_written(r->dev.buf);
    r->used_by = g_pvk.serial;
    r->stamp = ++g_res_stamp;
    pvk_batch_end_pass();
    cmd = pvk_batch_begin();
    if (!cmd || !pvk_rt_tiled_to(cp, vmid, cmd, src, len, r->dev.buf)) {
        if (alloc_dst) {
            res_ht_remove(r);
            r->valid = false;
        }
        pvk_batch_op_done(NULL, false);
        return false;
    }
    pvk_barrier(cmd, PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER |
                PVK_STAGE_VERTEX_INPUT | PVK_STAGE_DRAW_INDIRECT,
                PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_INDEX_READ |
                PVK_ACCESS_INDIRECT_READ);
    g_batch.last_was_compute = true;
    pvk_batch_leaves();
    if (!pvk_batch_op_done(NULL, false)) {
        return false;
    }
    g_cs.unwaited = pvk_batch_value();
    r->new_lo = 0;
    r->new_hi = len;
    r->nnew = nto;
    memcpy(r->new_run, to, nto * sizeof(to[0]));
    r->frame_owner = gpu_frame_owner();
    res_set_pending(r, true);
    res_set_contents(r, ++g_res_contents);
    r->lazy = res_tex_enabled() && res_tex_known(r);
    pvk_publish_pending();
    pvk_textures_invalidate_range(vmid, dst, len);
    gpu_frame_mark("rt-copy-res", src, dst, len, 0);
    return true;
}

static bool vk_backend_copy(ProsperoGpuCp *cp, uint8_t vmid, uint64_t src,
                            uint64_t dst, uint64_t len)
{
    ProsperoPhysRun from[PVK_RES_RUNS], to[PVK_RES_RUNS];
    ProsperoMemWatch w;
    uint64_t value;
    int nfrom, nto;

    if (!cs_async_enabled() || !g_pvk.ready || !pvk_guest_on() ||
        !pvk_draw_sure(cp) || !pvk_draw_settle(cp)) {
        return false;
    }
    if (vk_backend_copy_rt_to_res(cp, vmid, src, dst, len)) {
        return true;
    }
    nfrom = prospero_cp_phys_runs(cp, vmid, src, len, from, PVK_RES_RUNS);
    nto = prospero_cp_phys_runs(cp, vmid, dst, len, to, PVK_RES_RUNS);
    if (nfrom <= 0 || nto <= 0 || pvk_runs_overlap(from, nfrom, to, nto) ||
        /* What is newer on the host GPU goes to memory first, in order. */
        !prospero_cp_mem_watch(cp, vmid, src, len, &w, NULL) ||
        !prospero_cp_mem_watch(cp, vmid, dst, len, &w, NULL)) {
        return false;
    }
    value = pvk_guest_copy(from, nfrom, to, nto, len);
    if (!value) {
        return false;
    }
    pvk_textures_invalidate_range(vmid, dst, len);
    return pvk_guest_stored(cp, vmid, value, to, nto, true);
}

static bool vk_backend_fill(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, uint32_t dword)
{
    static int on = -1;
    ProsperoPhysRun run[PVK_RES_RUNS];
    ProsperoMemWatch w;
    uint64_t value;
    int n;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_FILL"), "0") != 0;
    }
    if (!on || !cs_async_enabled() || !g_pvk.ready || !pvk_guest_on() ||
        !pvk_draw_sure(cp) || !pvk_draw_settle(cp)) {
        return false;
    }
    /* Clear parked render targets directly in VRAM without tile+fill+detile. */
    if (pvk_rt_fill(cp, vmid, va, len, dword)) {
        pvk_textures_invalidate_range(vmid, va, len);
        return true;
    }
    n = prospero_cp_phys_runs(cp, vmid, va, len, run, PVK_RES_RUNS);
    /* What is newer on the host GPU goes to memory first, in order. */
    if (n <= 0 || !prospero_cp_mem_watch(cp, vmid, va, len, &w, NULL)) {
        return false;
    }
    value = pvk_guest_fill(run, n, dword);
    if (!value) {
        return false;
    }
    pvk_textures_invalidate_range(vmid, va, len);
    return pvk_guest_stored(cp, vmid, value, run, n, true);
}

static bool vk_backend_bound(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                             uint64_t len)
{
    return pvk_draw_bound(vmid, va, len);
}

static bool vk_backend_arrived(ProsperoGpuCp *cp, uint64_t pa, uint64_t len,
                               bool wait)
{
    ProsperoPhysRun r = { pa, pa + len };
    uint32_t i;

    if (g_cs.flushing || g_side_open) {
        return true;                    /* see cs_complete() */
    }
    if (wait) {
        pvk_guest_copy_lbl_flush();
    }
    if (!wait && (pvk_buf_pending_hit(&r, 1) || pvk_img_pending_hit(&r, 1) ||
                  pvk_draw_pending_hit(&r, 1))) {
        return false;
    }
    for (i = g_cs.n; i; i--) {
        const PvkCsJob *job = g_cs.job[i - 1u];

        if (job->nruns > 0 && pvk_runs_overlap(job->run, job->nruns, &r, 1)) {
            return wait ? cs_complete(i) : cs_reached(job->value, 0);
        }
    }
    return true;
}

static void vk_backend_retire(ProsperoGpuCp *cp)
{
    uint32_t lo = 0, hi = g_cs.n;

    if (g_cs.flushing || g_side_open) {
        return;
    }
    while (lo < hi) {                   /* they complete in order */
        uint32_t mid = (lo + hi + 1u) / 2u;

        if (cs_reached(g_cs.job[mid - 1u]->value, 0)) {
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    if (lo) {
        cs_complete(lo);
    }
    pvk_defer_reap();
}

static void vk_backend_signals(ProsperoGpuCp *cp, bool wait)
{
    int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    uint32_t n;

    if (g_batch.open) {
        pvk_batch_flush();
    }
    pvk_guest_copy_lbl_flush();
    if (cs_signals_due() || !wait || !(n = cs_first_signal())) {
        return;
    }
    GPU_FRAME_OWNED(wait_span, "signal-wait", 0, g_cs.job[n - 1u]->value);
    while (!cs_reached(g_cs.job[n - 1u]->value, 200000)) {
        if (prospero_gpu_cp_kicked(cp)) {
            return;
        }
        if (g_get_monotonic_time() > end) {
            break;                      /* the wait in there reports it */
        }
    }
    gpu_frame_end(&wait_span);
    cs_complete(n);
}

/*
 * A device reset: forget what only the host GPU holds. The CPU was told of
 * none of it since it was last stored, and nothing may write it afterwards.
 */
static void vk_backend_discard(void)
{
    uint32_t i;

    if (g_pvk.ready) {
        pvk_drain();
    }
    cs_discard();
    for (i = 0; i < PVK_RES_BUFS; i++) {
        res_set_pending(&g_res[i], false);
        g_res[i].valid = false;
    }
    res_ht_clear();
    g_timeline_seen = 0;
    g_timeline_polled_ns = 0;
    pvk_draw_discard();
    pvk_textures_invalidate();
    pvk_img_forget();
    vtx_forget();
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
    if (!pvk_draw_sure(cp)) {
        snprintf(err, err_len, "drawing again failed");
        return false;
    }
    cs_signals_due();
    if (st->cs_pgm_addr && pvk_ensure_init()) {
        static PvkStage g_cs_stage;
        PvkStage *stage = &g_cs_stage;
        bool wb_failed = false;

        pvk_stage_reset(stage);
        for (unsigned tries = 0; tries < 64u; tries++) {
            why = try_compute(cp, vmid, st, dim, 0, stage, &wb_failed);
            if (wb_failed || !pvk_learned_retry(stage, why)) {
                break;
            }
            /* Each run finds what the pointers it could follow lead to. */
            pvk_stage_release(stage);
        }
        GPU_FRAME_SCOPE(release_span, "cs-release");
        int64_t prof_r = prospero_gpu_prof_now();
        pvk_learned_done(stage);
        pvk_stage_release(stage);
        gpu_frame_end(&release_span);
        prospero_gpu_prof_add(PROSPERO_PROF_CS_RELEASE, prof_r);
        if (!why) {
            cache_save_due();
            return true;
        }
        if (wb_failed) {
            snprintf(err, err_len, "%s", why);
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
    if (!vk_software_begin(cp)) {
        prospero_gpu_prof_wb_site(NULL, 0);
        snprintf(err, err_len, "render target write-back failed");
        return false;
    }
    prospero_gpu_prof_wb_site(NULL, 0);
    {
        int64_t t = prospero_gpu_prof_now();
        bool ok = prospero_gpu_sw_backend.exec_cs(cp, vmid, st, dim_x, dim_y,
                                                  dim_z, err, err_len);
        pvk_textures_invalidate();
        prospero_gpu_prof_add(PROSPERO_PROF_SW_CS, t);
        prospero_sw_tables_done(cp, vmid, st->cs_pgm_addr,
                                t ? prospero_gpu_prof_now() - t : 0);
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

static int vk_backend_exec_cs_indirect(ProsperoGpuCp *cp, uint8_t vmid,
                                       const CpPipelineState *st, uint64_t args,
                                       char *err, size_t err_len)
{
    static const uint32_t dim[3] = { 1, 1, 1 };     /* what is known */
    static PvkStage g_cs_indirect_stage;
    PvkStage *stage = &g_cs_indirect_stage;
    bool wb_failed = false;
    const char *why;

    if (!pvk_draw_sure(cp)) {
        snprintf(err, err_len, "drawing again failed");
        return -1;
    }
    cs_signals_due();
    if (!cs_async_enabled() || !st->cs_pgm_addr || !pvk_ensure_init()) {
        return 0;
    }
    pvk_stage_reset(stage);
    why = try_compute(cp, vmid, st, dim, args, stage, &wb_failed);
    pvk_learned_done(stage);
    pvk_stage_release(stage);
    if (why) {
        gpu_frame_mark("cs-indirect-not", st->cs_pgm_addr, args, 0, 0);
        snprintf(err, err_len, "%s", why);
    }
    return wb_failed ? -1 : !why;
}

static int vk_backend_exec_draw_indirect(ProsperoGpuCp *cp, uint8_t vmid,
                                         const CpPipelineState *st,
                                         const ProsperoDrawIndirect *req,
                                         char *err, size_t err_len)
{
    static int draw_off = -1;
    const char *why = NULL;
    bool wb_failed = false;
    int rc;

    if (draw_off < 0) {
        const char *env = getenv("PROSPERO_VK_DRAW");
        const char *ind = getenv("PROSPERO_VK_DRAW_INDIRECT");

        draw_off = ((env && !strcmp(env, "0")) ||
                    (ind && !strcmp(ind, "0"))) ? 1 : 0;
    }
    if (draw_off || !pvk_ensure_init()) {
        return 0;
    }
    cs_signals_due();
    rc = pvk_try_draw_indirect(cp, vmid, st, req, &why, &wb_failed);
    if (rc > 0) {
        cache_save_due();
        return 1;
    }
    if (wb_failed || rc < 0) {
        snprintf(err, err_len, "%s", why ? why : "indirect draw failed");
        return -1;
    }
    return 0;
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
    cs_signals_due();
    if (!draw_off && pvk_ensure_init()) {
        why = pvk_try_draw(cp, vmid, st, index_count, has_index_buf,
                           index_addr, skip, &writeback_failed);
        if (!why) {
            cache_save_due();
            return true;
        }
    }
    /* The interpreter reads guest memory: resident targets go back first. */
    prospero_gpu_prof_wb_site("sw-draw", 0);
    if (!writeback_failed && (!pvk_draw_sure(cp) || !vk_software_begin(cp))) {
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
        pvk_textures_invalidate();
        prospero_gpu_prof_add(PROSPERO_PROF_SW_DRAW, t);
        prospero_sw_tables_done(cp, vmid, st->ps_pgm_addr,
                                t ? prospero_gpu_prof_now() - t : 0);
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

bool pvk_draw_again(ProsperoGpuCp *cp, uint8_t vmid, const CpPipelineState *st,
                    uint32_t index_count, bool has_index_buf,
                    uint64_t index_addr)
{
    const char *skip = NULL;
    char err[160] = "";

    if (!vk_backend_exec_draw(cp, vmid, st, index_count, has_index_buf,
                              index_addr, &skip, err, sizeof(err)) || skip) {
        qemu_log("prospero-vk: ps=0x%" PRIx64 " was not drawn again: %s\n",
                 st->ps_pgm_addr, skip ? skip : err);
        return false;
    }
    return true;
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
    .retire = vk_backend_retire,
    .arrived = vk_backend_arrived,
    .bound = vk_backend_bound,
    .copy = vk_backend_copy,
    .fill = vk_backend_fill,
    .exec_cs_indirect = vk_backend_exec_cs_indirect,
    .exec_draw_indirect = vk_backend_exec_draw_indirect,
    .read_small = vk_backend_read_small,
    .store_soon = vk_backend_store_soon,
    .store_buffers = vk_backend_store_buffers,
    .signal = vk_backend_signal,
    .signals = vk_backend_signals,
    .share = pvk_guest_share,
    .discard = vk_backend_discard,
    .finish_draws = vk_backend_finish_draws,
    .scanout_image = pvk_draw_scanout_image,
};
