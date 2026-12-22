/*
 * Vulkan graphics path of the Prospero GPU backend.
 *
 * Guest render targets are resident in host images across consecutive draws and
 * copied back ("flushed") before anything else can observe them: a change of
 * attachment set, a draw that reads their memory, a dispatch, a software draw,
 * or a command processor synchronisation point. Attachments are loaded from
 * guest memory with fast clears expanded and only changed elements are written
 * back, so colour, depth and stencil contents outside a draw are preserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "gpu_vk_internal.h"

#define PVK_MAX_INDICES     (1u << 22)
#define PVK_MAX_PIPELINES   256u
#define PVK_MAX_PASSES      32u
#define PVK_UNUSED          (~0u)

/* Identity of an attachment set. Zeroed before filling; compared bytewise. */
typedef struct PvkFbKey {
    uint64_t z_base, s_base;
    CpColorTarget cb[8];
    uint32_t vmid;
    uint32_t width, height;
    uint32_t color_mask;
    uint32_t z_info, s_info, size_xy;
    uint32_t format[8];
    uint32_t z_format;          /* host format of the depth/stencil image */
} PvkFbKey;

typedef struct PvkTarget {
    ProsperoSurfPlane plane;
    PvkImage image;
} PvkTarget;

static struct {
    bool resident;
    /* perf-max: a draw rendered into the targets since they were loaded or
     * written back; without one the images equal the planes' bytes. */
    bool drawn;
    PvkFbKey key;
    PvkTarget color[8];
    ProsperoSurfPlane depth, stencil;
    PvkImage ds;
} g_rt;

typedef struct PvkPipeKey {
    uint64_t vs_hash, ps_hash, gs_hash;
    uint32_t pass;
    uint32_t topology, cull, front_face;
    uint32_t depth_test, depth_write, depth_func, stencil_test;
    VkStencilOpState stencil_front, stencil_back;
    uint32_t ncolor;
    VkPipelineColorBlendAttachmentState blend[8];
    float constants[4];
} PvkPipeKey;

typedef struct PvkDraw {
    PvkStage vs, ps;
    RdnaSpirvModule gs;
    bool has_ps, has_gs;
    uint32_t db_count_control;
    PvkFbKey fb;
    PvkPipeKey pipe;
    ProsperoSurfPlane color[8], depth, stencil;
    uint32_t *indices;
    uint32_t nindices, instances;
    uint64_t index_start, index_bytes;
    VkViewport viewport;
    VkRect2D scissor;
    bool newer;                 /* loaded images are newer than the planes */
} PvkDraw;

static struct {
    uint32_t format[8];
    uint32_t z_format;
    VkRenderPass pass;
} g_passes[PVK_MAX_PASSES];
static uint32_t g_npasses;

static struct {
    PvkPipeKey key;
    VkPipeline pipe;
} g_pipes[PVK_MAX_PIPELINES];
static uint32_t g_npipes;

static float f32(uint32_t bits)
{
    union { uint32_t u; float f; } v = { .u = bits };
    return v.f;
}

static uint32_t u32(float f)
{
    union { float f; uint32_t u; } v = { .f = f };
    return v.u;
}

/* ------------------------------------------------------------- write-back */

/* Z16 surfaces held in a D32_SFLOAT_S8_UINT image need conversion. */
static bool depth_converted(const PvkFbKey *k)
{
    return k->z_base && (k->z_info & 3u) == 1u && k->z_format == PVK_FMT_D32_S8;
}

static VkDeviceSize host_depth_bytes(const PvkFbKey *k)
{
    uint32_t bpe = k->z_format == PVK_FMT_D16_UNORM ? 2u : 4u;
    return (VkDeviceSize)k->width * k->height * bpe;
}

static VkBufferImageCopy copy_region(const PvkFbKey *k, uint32_t aspect,
                                     VkDeviceSize offset)
{
    VkBufferImageCopy r = {
        .bufferOffset = offset,
        .imageSubresource = { aspect, 0, 0, 1 },
        .imageExtent = { k->width, k->height, 1 },
    };
    return r;
}


/*
 * perf-max: render-target residency cache. The VSH alternates between a few
 * 4K targets, and every switch used to write the old target back, then read,
 * detile and upload the next one again (33 MB each way). A target that was
 * written back is parked here with its host images and the exact bytes the
 * write-back left in guest memory (p->tiled, fast clears expanded). When the
 * same attachment set comes back, the guest bytes are fetched as before and
 * compared: if they are byte-identical, the host images still hold exactly
 * what a fresh load would produce (raw copies in both directions), so the
 * detile, shadow copy and upload are skipped. Any guest change (CPU, DMA,
 * another target) makes the compare fail and the normal load runs. Targets
 * whose depth is converted (D16 <-> D32F) are never parked, because that
 * conversion is lossy. PROSPERO_VK_RT_CACHE=0 disables it.
 */
/*
 * A slot can also be `pending`: its images are newer than guest memory, which
 * still holds the planes' bytes. Nothing is stored until something reads that
 * memory (prospero_cp_* asks through sync_range) or the slot is needed; until
 * then the target is sampled and rendered to again without leaving the host
 * GPU. Pages the guest wrote in the meantime are newer still and are kept.
 * Parking a pending slot drops every other slot in the same memory, so at
 * most one image is the newest for any page. Guest CPU reads cannot be
 * trapped: they see the previous contents. PROSPERO_VK_LAZY_WB=0 disables it,
 * =fence stores everything before a fence is signalled.
 */
#define PVK_RT_CACHE 6u
#define PVK_RT_RUNS  (PROSPERO_PENDING_TARGETS / PVK_RT_CACHE)
/* Smaller targets are cheap to store (PROSPERO_VK_LAZY_MIN: pixels). */
#define PVK_LAZY_MIN_PIXELS (256u * 1024u)

typedef struct PvkRtSlot {
    bool valid;
    bool pending;
    int nruns;                  /* guest-physical runs behind the planes */
    ProsperoPhysRun run[PVK_RT_RUNS];
    bool current[PVK_RT_RUNS];  /* memory is up to date though pending */
    uint64_t stamp;
    PvkFbKey key;
    ProsperoSurfPlane color[8], depth, stencil;
    PvkImage color_img[8], ds;  /* spare images when !valid */
} PvkRtSlot;

static PvkRtSlot g_rt_cache[PVK_RT_CACHE];
static uint64_t g_rt_stamp;

static bool rt_cache_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_RT_CACHE");
        on = !(e && !strcmp(e, "0"));
    }
    return on && g_pvk.ready;
}

static bool rt_lazy_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_LAZY_WB");
        on = !(e && !strcmp(e, "0"));
    }
    return on && prospero_dirty_ops;
}

static uint64_t rt_lazy_min(void)
{
    static int64_t min = -1;

    if (min < 0) {
        const char *e = getenv("PROSPERO_VK_LAZY_MIN");
        min = e && *e ? (int64_t)(strtoull(e, NULL, 0) & INT64_MAX)
                      : PVK_LAZY_MIN_PIXELS;
    }
    return min;
}

void pvk_publish_pending(void)
{
    ProsperoPhysRun run[PROSPERO_PENDING_MAX];
    int n = 0;
    uint32_t i;

    for (i = 0; i < PVK_RT_CACHE; i++) {
        const PvkRtSlot *s = &g_rt_cache[i];
        int j;

        for (j = 0; s->valid && s->pending && j < s->nruns; j++) {
            if (!s->current[j]) {
                run[n++] = s->run[j];
            }
        }
    }
    i = pvk_buf_pending_runs(run + n);
    qatomic_set(&prospero_gpu_buffers_pending, i != 0);
    prospero_gpu_pending_set(run, n + i);
}

static void rt_set_resident(bool on)
{
    g_rt.resident = on;
    qatomic_set(&prospero_gpu_target_resident, on);
}

static void rt_slot_drop(PvkRtSlot *s)
{
    uint32_t i;

    if (s->pending) {
        s->pending = false;
        pvk_publish_pending();
    }
    for (i = 0; i < 8u; i++) {
        prospero_surf_plane_free(&s->color[i]);
    }
    prospero_surf_plane_free(&s->depth);
    prospero_surf_plane_free(&s->stencil);
    s->valid = false;
}

static void image_swap(PvkImage *a, PvkImage *b)
{
    PvkImage t = *a;

    *a = *b;
    *b = t;
}

static void release_residency(void)
{
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        prospero_surf_plane_free(&g_rt.color[i].plane);
    }
    prospero_surf_plane_free(&g_rt.depth);
    prospero_surf_plane_free(&g_rt.stencil);
    rt_set_resident(false);
    g_rt.drawn = false;
}

static bool rt_slot_sync(ProsperoGpuCp *cp, PvkRtSlot *s);

static bool runs_overlap(const ProsperoPhysRun *a, int na,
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

static bool plane_runs(ProsperoGpuCp *cp, ProsperoSurfPlane *p,
                       PvkRtSlot *s)
{
    uint8_t vmid = (uint8_t)g_rt.key.vmid;
    int n;

    n = prospero_cp_phys_runs(cp, vmid, p->base, p->size, s->run + s->nruns,
                              PVK_RT_RUNS - s->nruns);
    if (n < 0) {
        return false;
    }
    memset(s->current + s->nruns, 0, n * sizeof(s->current[0]));
    s->nruns += n;
    if (p->keys) {
        /* Reading final keys needs no store: the compositor converts them
         * for the display after every frame. */
        bool final = prospero_surf_plane_keys_final(p);

        n = prospero_cp_phys_runs(cp, vmid, p->dcc_base,
                                  ROUND_UP(p->size >> 8, 16),
                                  s->run + s->nruns, PVK_RT_RUNS - s->nruns);
        if (n < 0) {
            return false;
        }
        for (int j = 0; j < n; j++) {
            s->current[s->nruns + j] = final;
        }
        s->nruns += n;
    }
    return true;
}

/* Can guest writes to every plane be told from what was loaded? */
static bool rt_lazy_ok(void)
{
    const PvkFbKey *k = &g_rt.key;
    uint32_t i;

    if (!rt_lazy_enabled() || !rt_cache_enabled() || depth_converted(k) ||
        (uint64_t)k->width * k->height < rt_lazy_min()) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        const ProsperoSurfPlane *p = &g_rt.color[i].plane;

        if ((k->color_mask & (1u << i)) &&
            (!p->watch.epoch || (p->keys && !p->key_watch.epoch))) {
            return false;
        }
    }
    return (!k->z_base || g_rt.depth.watch.epoch) &&
           (!k->s_base || g_rt.stencil.watch.epoch);
}

/*
 * Park the resident set (see PvkRtSlot): just written back, or `pending`.
 */
static bool rt_park(ProsperoGpuCp *cp, bool pending)
{
    static PvkRtSlot runs;      /* only .run and .nruns are used */
    PvkRtSlot *s = NULL;
    uint32_t i;

    if (!rt_cache_enabled() || depth_converted(&g_rt.key)) {
        return false;
    }
    if (pending) {
        const PvkFbKey *k = &g_rt.key;

        runs.nruns = 0;
        for (i = 0; i < 8u; i++) {
            if ((k->color_mask & (1u << i)) &&
                !plane_runs(cp, &g_rt.color[i].plane, &runs)) {
                return false;
            }
        }
        if ((k->z_base && !plane_runs(cp, &g_rt.depth, &runs)) ||
            (k->s_base && !plane_runs(cp, &g_rt.stencil, &runs))) {
            return false;
        }
        for (i = 0; i < PVK_RT_CACHE; i++) {
            PvkRtSlot *o = &g_rt_cache[i];

            if (o->valid && (o->nruns <= 0 ||
                             runs_overlap(o->run, o->nruns, runs.run,
                                          runs.nruns))) {
                /* Loading this set already stored a pending one. */
                rt_slot_drop(o);
            }
        }
    }
    for (i = 0; i < PVK_RT_CACHE && !s; i++) {
        if (g_rt_cache[i].valid &&
            !memcmp(&g_rt_cache[i].key, &g_rt.key, sizeof(g_rt.key))) {
            s = &g_rt_cache[i];
        }
    }
    for (i = 0; i < PVK_RT_CACHE && !s; i++) {
        if (!g_rt_cache[i].valid) {
            s = &g_rt_cache[i];
        }
    }
    if (!s) {
        s = &g_rt_cache[0];
        for (i = 1; i < PVK_RT_CACHE; i++) {
            if (g_rt_cache[i].stamp < s->stamp) {
                s = &g_rt_cache[i];
            }
        }
    }
    if (s->valid && s->pending && !rt_slot_sync(cp, s)) {
        return false;
    }
    rt_slot_drop(s);
    if (pending) {
        s->nruns = runs.nruns;
        memcpy(s->run, runs.run, runs.nruns * sizeof(runs.run[0]));
        memcpy(s->current, runs.current, sizeof(s->current));
    } else {
        uint32_t mask = g_rt.key.color_mask;
        bool ok = true;

        s->nruns = 0;
        for (i = 0; ok && i < 8u; i++) {
            ok = !(mask & (1u << i)) ||
                 plane_runs(cp, &g_rt.color[i].plane, s);
        }
        ok = ok && (!g_rt.key.z_base || plane_runs(cp, &g_rt.depth, s)) &&
             (!g_rt.key.s_base || plane_runs(cp, &g_rt.stencil, s));
        if (!ok) {
            s->nruns = 0;       /* unknown: treated as overlapping */
        }
    }
    s->key = g_rt.key;
    for (i = 0; i < 8u; i++) {
        s->color[i] = g_rt.color[i].plane;
        memset(&g_rt.color[i].plane, 0, sizeof(g_rt.color[i].plane));
        image_swap(&s->color_img[i], &g_rt.color[i].image);
    }
    s->depth = g_rt.depth;
    s->stencil = g_rt.stencil;
    memset(&g_rt.depth, 0, sizeof(g_rt.depth));
    memset(&g_rt.stencil, 0, sizeof(g_rt.stencil));
    image_swap(&s->ds, &g_rt.ds);
    s->stamp = ++g_rt_stamp;
    s->valid = true;
    rt_set_resident(false);
    g_rt.drawn = false;
    if (pending) {
        s->pending = true;
        pvk_publish_pending();
        prospero_gpu_prof_add(PROSPERO_PROF_RT_LAZY, prospero_gpu_prof_now());
    }
    return true;
}

static bool plane_same(const ProsperoSurfPlane *cached,
                       const ProsperoSurfPlane *fresh)
{
    return cached->tiled && fresh->tiled &&
           cached->size == fresh->size &&
           !memcmp(cached->tiled, fresh->tiled, fresh->size);
}

static PvkRtSlot *rt_cache_find(const PvkFbKey *k)
{
    uint32_t i;

    if (!rt_cache_enabled()) {
        return NULL;
    }
    for (i = 0; i < PVK_RT_CACHE; i++) {
        if (g_rt_cache[i].valid &&
            !memcmp(&g_rt_cache[i].key, k, sizeof(*k))) {
            return &g_rt_cache[i];
        }
    }
    return NULL;
}

static void plane_take(ProsperoSurfPlane *dst, ProsperoSurfPlane *src)
{
    g_free(dst->tiled);
    g_free(dst->linear);
    g_free(dst->keys);
    dst->tiled = src->tiled;
    dst->linear = src->linear;
    dst->keys = src->keys;
    dst->nkeys = src->nkeys;
    dst->keys_final = src->keys_final;
    src->tiled = NULL;
    src->linear = NULL;
    src->keys = NULL;
}

/*
 * Fast hit without fetching: guest bytes (and DCC keys) of every plane are
 * compared in place with the parked copy, which then becomes the plane.
 */
static bool rt_cache_try_fast(ProsperoGpuCp *cp, uint8_t vmid, PvkRtSlot *s,
                              PvkDraw *d)
{
    const PvkFbKey *k = &d->fb;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if ((k->color_mask & (1u << i)) &&
            !prospero_surf_plane_guest_same(cp, vmid, &s->color[i],
                                            &d->color[i], &k->cb[i])) {
            return false;
        }
    }
    if ((k->z_base && !prospero_surf_plane_guest_same(cp, vmid, &s->depth,
                                                      &d->depth, NULL)) ||
        (k->s_base && !prospero_surf_plane_guest_same(cp, vmid, &s->stencil,
                                                      &d->stencil, NULL))) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            plane_take(&d->color[i], &s->color[i]);
            image_swap(&s->color_img[i], &g_rt.color[i].image);
        }
    }
    if (k->z_base) {
        plane_take(&d->depth, &s->depth);
    }
    if (k->s_base) {
        plane_take(&d->stencil, &s->stencil);
    }
    if (k->z_format) {
        image_swap(&s->ds, &g_rt.ds);
    }
    rt_slot_drop(s);
    return true;
}

/* Fetched planes in d match the parked copy: take its images and shadows. */
static bool rt_cache_adopt(PvkRtSlot *s, PvkDraw *d)
{
    const PvkFbKey *k = &d->fb;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if ((k->color_mask & (1u << i)) &&
            !plane_same(&s->color[i], &d->color[i])) {
            return false;
        }
    }
    if ((k->z_base && !plane_same(&s->depth, &d->depth)) ||
        (k->s_base && !plane_same(&s->stencil, &d->stencil))) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            g_free(d->color[i].linear);
            d->color[i].linear = s->color[i].linear;
            s->color[i].linear = NULL;
            image_swap(&s->color_img[i], &g_rt.color[i].image);
        }
    }
    if (k->z_base) {
        g_free(d->depth.linear);
        d->depth.linear = s->depth.linear;
        s->depth.linear = NULL;
    }
    if (k->s_base) {
        g_free(d->stencil.linear);
        d->stencil.linear = s->stencil.linear;
        s->stencil.linear = NULL;
    }
    if (k->z_format) {
        image_swap(&s->ds, &g_rt.ds);
    }
    rt_slot_drop(s);
    return true;
}

/*
 * perf-max: tiling of written-back colour targets on the host GPU
 * (shaders/rt_tile_store.comp). The CPU then compares and copies whole
 * 64 KiB tiles instead of placing every pixel through the offset table.
 * PROSPERO_VK_GPU_TILE=0 keeps the CPU walk.
 */
#include "shaders/rt_tile_store.spv.h"

static struct {
    VkDevice dev;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet sets[8];
} g_tile;

static bool gpu_tile_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_GPU_TILE");
        on = !(e && e[0] == '0');
    }
    return on;
}

static bool tile_pipeline(void)
{
    VkShaderModuleCreateInfo mci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(pvk_rt_tile_store_spv),
        .pCode = pvk_rt_tile_store_spv,
    };
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8 * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          8 * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 8,
        .poolSizeCount = ARRAY_SIZE(sizes),
        .pPoolSizes = sizes,
    };
    VkDescriptorSetLayout layouts[8];
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 8,
        .pSetLayouts = layouts,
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

    if (g_tile.pipe && g_tile.dev == g_pvk.dev) {
        return true;
    }
    if (failed) {
        return false;
    }
    /* After a device loss the old handles died with their device. */
    memset(&g_tile, 0, sizeof(g_tile));
    for (i = 0; i < 8u; i++) {
        layouts[i] = g_pvk.set_layout;
    }
    if (g_pvk.create_shader_module(g_pvk.dev, &mci, NULL, &mod) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_tile.pool) != VK_SUCCESS) {
        goto fail;
    }
    dsi.descriptorPool = g_tile.pool;
    ci.stage.module = mod;
    if (g_pvk.allocate_sets(g_pvk.dev, &dsi, g_tile.sets) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_tile.pipe) != VK_SUCCESS) {
        goto fail;
    }
    g_tile.dev = g_pvk.dev;
    return true;

fail:
    failed = true;
    g_tile.pipe = 0;
    qemu_log_mask(LOG_UNIMP, "prospero-vk: GPU tiling unavailable, the CPU "
                  "tiles render targets\n");
    return false;
}

/*
 * Prepare the tiling of colour target `slot`: arena ranges for parameters,
 * offset table and the tiled result (*tiled_off), and descriptors for a
 * linear copy at `lin_off` in the device-local arena. Everything the shader
 * touches lives in VRAM (parameters and table are uploaded here); only the
 * tiled result comes back, as one DMA copy (tile_dispatch). False: the CPU
 * tiles this target from a linear copy in the host arena, as before.
 */
static bool tile_prepare(VkCommandBuffer cmd, uint32_t slot,
                         const ProsperoSurfPlane *p, VkDeviceSize lin_off,
                         VkDeviceSize *tiled_off)
{
    VkBufferCopy up[2];
    g_auto(ProsperoSurfWalkInfo) wi = { 0 };
    VkDescriptorBufferInfo info[4];
    VkWriteDescriptorSet w[4];
    VkDeviceSize par_off, tab_off;
    uint64_t pixels = (uint64_t)p->width * p->height;
    uint8_t *map;
    uint32_t par[16] = { 0 }, i;

    if (!gpu_tile_enabled() || (p->bpe != 4u && p->bpe != 8u &&
                                p->bpe != 16u) ||
        p->size > UINT32_MAX || !p->tiled || !g_pvk.dev_arena.buf ||
        g_pvk.dev_arena.cap < g_pvk.arena.cap ||
        !prospero_surf_plane_walk_info(p, &wi) || !tile_pipeline()) {
        return false;
    }
    par[0] = p->width;
    par[1] = p->height;
    par[2] = wi.tpr;
    par[3] = wi.tw_shift;
    par[4] = wi.tw_mask;
    par[5] = wi.th_shift;
    par[6] = wi.th_mask;
    par[7] = wi.tb;
    par[8] = p->bpe / 4u;
    par[9] = (uint32_t)(p->size / 4u);
    if (!pvk_arena_alloc(sizeof(par), &par_off, &map)) {
        return false;
    }
    memcpy(map, par, sizeof(par));
    if (!pvk_arena_alloc((VkDeviceSize)wi.tw * wi.th * 4u, &tab_off, &map)) {
        return false;
    }
    memcpy(map, wi.tab, (size_t)wi.tw * wi.th * 4u);
    if (!pvk_arena_alloc(ROUND_UP(p->size, 4u), tiled_off, NULL)) {
        return false;
    }
    up[0] = (VkBufferCopy){ par_off, par_off, sizeof(par) };
    up[1] = (VkBufferCopy){ tab_off, tab_off, (VkDeviceSize)wi.tw * wi.th * 4u };
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, g_pvk.dev_arena.buf, 2, up);
    info[0] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, par_off,
                                        sizeof(par) };
    info[1] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, lin_off,
                                        pixels * p->bpe };
    info[2] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, tab_off,
                                        (VkDeviceSize)wi.tw * wi.th * 4u };
    info[3] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, *tiled_off,
                                        ROUND_UP(p->size, 4u) };
    for (i = 0; i < 4u; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = g_tile.sets[slot],
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &info[i],
        };
    }
    g_pvk.update_sets(g_pvk.dev, 4, w, 0, NULL);
    return true;
}

static void tile_dispatch(VkCommandBuffer cmd, uint32_t slot,
                          const ProsperoSurfPlane *p)
{
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_tile.pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_pvk.pipeline_layout, 0, 1,
                        &g_tile.sets[slot], 0, NULL);
    g_pvk.cmd_dispatch(cmd, DIV_ROUND_UP(p->width, 64u),
                       DIV_ROUND_UP(p->height, 4u), 1);
}

static bool rt_skip_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_RT_SKIP");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Store g_rt's images to guest memory. */
static bool rt_store(ProsperoGpuCp *cp)
{
    const PvkFbKey *k = &g_rt.key;
    VkDeviceSize color_off[8] = { 0 }, z_off = 0, s_off = 0, total = 0;
    VkDeviceSize tiled_off[8] = { 0 };
    bool tiled_ok[8] = { false }, any_tiled = false;
    VkCommandBuffer cmd;
    VkBufferImageCopy region;
    uint64_t pixels;
    uint32_t i;
    bool ok = true;

    int64_t prof_t;

    prof_t = prospero_gpu_prof_now();
    pixels = (uint64_t)k->width * k->height;
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            /* Linear copy, then tiled copy, offset table and parameters. */
            total += pixels * g_rt.color[i].plane.bpe + 256u;
            total += g_rt.color[i].plane.size + 65536u + 1024u;
        }
    }
    total += host_depth_bytes(k) + pixels + 1024u;
    if (!pvk_arena_reserve(total)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: render target write-back lost "
                      "(no memory)\n");
        return false;
    }
    cmd = pvk_begin();
    if (!g_pvk.ready) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        pvk_arena_alloc(pixels * g_rt.color[i].plane.bpe, &color_off[i], NULL);
        /* perf-max: a target tiled on the GPU is copied to VRAM only. */
        tiled_ok[i] = tile_prepare(cmd, i, &g_rt.color[i].plane, color_off[i],
                                   &tiled_off[i]);
        any_tiled |= tiled_ok[i];
        region = copy_region(k, PVK_ASPECT_COLOR, color_off[i]);
        g_pvk.cmd_image_to_buffer(cmd, g_rt.color[i].image.img,
                                  VK_IMAGE_LAYOUT_GENERAL,
                                  tiled_ok[i] ? g_pvk.dev_arena.buf
                                              : g_pvk.arena.buf,
                                  1, &region);
    }
    if (k->z_base) {
        pvk_arena_alloc(host_depth_bytes(k), &z_off, NULL);
        region = copy_region(k, PVK_ASPECT_DEPTH, z_off);
        g_pvk.cmd_image_to_buffer(cmd, g_rt.ds.img, VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.arena.buf, 1, &region);
    }
    if (k->s_base) {
        pvk_arena_alloc(pixels, &s_off, NULL);
        region = copy_region(k, PVK_ASPECT_STENCIL, s_off);
        g_pvk.cmd_image_to_buffer(cmd, g_rt.ds.img, VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.arena.buf, 1, &region);
    }
    if (any_tiled) {
        /* Copies complete before the tiling reads them, and it before the
         * host reads its result. */
        pvk_full_barrier(cmd);
        for (i = 0; i < 8u; i++) {
            if (tiled_ok[i]) {
                tile_dispatch(cmd, i, &g_rt.color[i].plane);
            }
        }
        pvk_full_barrier(cmd);
        for (i = 0; i < 8u; i++) {
            if (tiled_ok[i]) {
                VkBufferCopy down = {
                    tiled_off[i], tiled_off[i],
                    ROUND_UP(g_rt.color[i].plane.size, 4u)
                };
                g_pvk.cmd_copy_buffer(cmd, g_pvk.dev_arena.buf,
                                      g_pvk.arena.buf, 1, &down);
            }
        }
        pvk_full_barrier(cmd);
    }
    {
        int64_t t = prospero_gpu_prof_now();
        bool done = pvk_submit_wait();

        prospero_gpu_prof_add(PROSPERO_PROF_RT_GPU, t);
        if (!done) {
            return false;
        }
    }

    int64_t store_t = prospero_gpu_prof_now();
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            /* The linear copy of a GPU-tiled target is in VRAM only. */
            if (prospero_gpu_prof_on() && !tiled_ok[i]) {
                static struct {
                    uint64_t base;
                    uint32_t vmid, w, h, sw, bpe;
                    uint8_t flags;
                    uint32_t max_rgb;
                } rt_seen[128];
                static unsigned rt_nseen, rt_wb_count;
                const uint8_t *buf = g_pvk.arena.map + color_off[i];
                uint32_t bpe = g_rt.color[i].plane.bpe;
                uint64_t step = pixels > 4096u ? 257u : 1u;
                uint64_t p;
                uint32_t nz_raw = 0, nz_rgb = 0, max_rgb = 0, first_px = 0;
                for (p = 0; p < pixels; p += step) {
                    const uint8_t *q = buf + p * bpe;
                    uint32_t px = (bpe >= 4u) ? ldl_le_p(q) :
                                  (bpe == 2u ? lduw_le_p(q) : q[0]);
                    if (px) {
                        if (!nz_raw) {
                            first_px = px;
                        }
                        nz_raw++;
                    }
                    if (bpe == 4u) {
                        uint32_t m = MAX(q[0], MAX(q[1], q[2]));
                        if (m) {
                            nz_rgb++;
                            if (m > max_rgb) {
                                max_rgb = m;
                            }
                            if ((first_px & 0xffffffu) == 0u) {
                                first_px = px;
                            }
                        }
                    } else if (px) {
                        nz_rgb++;
                        if (q[0] > max_rgb) {
                            max_rgb = q[0];
                        }
                    }
                }
                uint8_t fl = (nz_raw ? 1u : 0u) | (nz_rgb ? 2u : 0u);
                bool found = false;
                bool grew = false;
                for (unsigned s = 0; s < rt_nseen; s++) {
                    if (rt_seen[s].base == g_rt.color[i].plane.base &&
                        rt_seen[s].vmid == k->vmid &&
                        rt_seen[s].w == k->width &&
                        rt_seen[s].h == k->height &&
                        rt_seen[s].sw == g_rt.color[i].plane.sw_mode &&
                        rt_seen[s].bpe == bpe &&
                        rt_seen[s].flags == fl) {
                        found = true;
                        if (max_rgb > rt_seen[s].max_rgb) {
                            rt_seen[s].max_rgb = max_rgb;
                            grew = true;
                        }
                        break;
                    }
                }
                rt_wb_count++;
                if ((!found && rt_nseen < G_N_ELEMENTS(rt_seen)) || grew ||
                    (rt_wb_count % 100u == 0u)) {
                    if (!found && rt_nseen < G_N_ELEMENTS(rt_seen)) {
                        rt_seen[rt_nseen].base = g_rt.color[i].plane.base;
                        rt_seen[rt_nseen].vmid = k->vmid;
                        rt_seen[rt_nseen].w = k->width;
                        rt_seen[rt_nseen].h = k->height;
                        rt_seen[rt_nseen].sw = g_rt.color[i].plane.sw_mode;
                        rt_seen[rt_nseen].bpe = bpe;
                        rt_seen[rt_nseen].flags = fl;
                        rt_seen[rt_nseen].max_rgb = max_rgb;
                        rt_nseen++;
                    }
                    qemu_log_mask(LOG_UNIMP,
                        "prospero-vk-rt: wb=%u cb%u vmid=%u base=0x%" PRIx64
                        " %ux%u bpe=%u sw=%u dcc=0x%" PRIx64
                        " nz_raw=%u nz_rgb=%u max_rgb=%u first=0x%08x\n",
                        rt_wb_count, i, k->vmid, g_rt.color[i].plane.base,
                        k->width, k->height, bpe, g_rt.color[i].plane.sw_mode,
                        g_rt.color[i].plane.dcc_base,
                        nz_raw, nz_rgb, max_rgb, first_px);
                }
            }
            if (tiled_ok[i]) {
                ok &= prospero_surf_plane_store_tiled(
                    cp, (uint8_t)k->vmid, &g_rt.color[i].plane,
                    g_pvk.arena.map + tiled_off[i]);
            } else {
                ok &= prospero_surf_plane_store(cp, (uint8_t)k->vmid,
                                                &g_rt.color[i].plane,
                                                g_pvk.arena.map + color_off[i]);
            }
        }
    }
    if (k->z_base) {
        const uint8_t *src = g_pvk.arena.map + z_off;
        g_autofree uint8_t *z16 = NULL;

        if (depth_converted(k)) {
            uint64_t p;
            z16 = g_malloc(pixels * 2u);
            for (p = 0; p < pixels; p++) {
                float z = f32(ldl_le_p(src + p * 4u));
                z = (z > 0.0f) ? MIN(z, 1.0f) : 0.0f;
                stw_le_p(z16 + p * 2u, (uint16_t)(z * 65535.0f + 0.5f));
            }
            src = z16;
        }
        ok &= prospero_surf_plane_store(cp, (uint8_t)k->vmid, &g_rt.depth,
                                        src);
    }
    if (k->s_base) {
        ok &= prospero_surf_plane_store(cp, (uint8_t)k->vmid, &g_rt.stencil,
                                        g_pvk.arena.map + s_off);
    }
    prospero_gpu_prof_add(PROSPERO_PROF_RT_STORE, store_t);
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "prospero-vk: render target write-back fault\n");
    }
    prospero_gpu_prof_add(PROSPERO_PROF_RT_WRITEBACK, prof_t);
    return ok;
}

static bool pvk_draw_writeback(ProsperoGpuCp *cp, bool retain_on_failure)
{
    bool ok;

    if (!g_rt.resident) {
        return true;
    }
    prospero_gpu_prof_wb_note();
    if (!g_rt.drawn && g_pvk.ready && rt_skip_enabled()) {
        /*
         * perf-max: nothing rendered since the planes matched the images
         * (load or last write-back): the store would write nothing.
         */
        prospero_gpu_prof_add(PROSPERO_PROF_RT_SKIP, prospero_gpu_prof_now());
        pvk_textures_invalidate();
        if (rt_park(cp, false)) {
            return true;
        }
        release_residency();
        return true;
    }
    if (!g_pvk.ready) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: render targets lost with the "
                      "host device\n");
        ok = false;
    } else {
        ok = rt_store(cp);
        pvk_textures_invalidate();
    }
    if (ok && rt_park(cp, false)) {
        return true;
    }
    if (ok || !retain_on_failure) {
        release_residency();
    }
    return ok;
}

/* A bitmap of the pages of a plane that were written since it was loaded. */
static int plane_written(ProsperoGpuCp *cp, uint8_t vmid, ProsperoSurfPlane *p,
                         unsigned long **map)
{
    uint64_t pages = (((p->base & 4095u) + p->size) >> 12) + 2u;
    int st;

    *map = bitmap_new(pages);
    st = prospero_cp_mem_written(cp, vmid, p->base, p->size, &p->watch, *map);
    if (st > 0) {
        p->skip = *map;
    }
    if (st >= 0 && p->keys) {
        int ks = prospero_cp_mem_written(cp, vmid, p->dcc_base,
                                         ROUND_UP(p->size >> 8, 16),
                                         &p->key_watch, NULL);

        if (ks > 0) {
            /* New keys (a clear) redefine all blocks: nothing to store. */
            bitmap_fill(*map, pages);
            p->skip = *map;
        }
        st = ks < 0 ? ks : MAX(st, ks);
    }
    return st;
}

/* Store a pending slot; pages the guest wrote meanwhile are left alone. */
static bool rt_slot_sync(ProsperoGpuCp *cp, PvkRtSlot *s)
{
    unsigned long *map[10] = { NULL };
    const PvkFbKey *k = &s->key;
    int64_t t = prospero_gpu_prof_now();
    bool ok = true, partial = false, gone = false;
    uint32_t i;
    typeof(g_rt) saved;

    if (!s->valid || !s->pending) {
        return true;
    }
    /* First, so the accesses below do not come back here. */
    s->pending = false;
    pvk_publish_pending();
    if (!g_pvk.ready) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: pending render target lost "
                      "with the host device\n");
        rt_slot_drop(s);
        return false;
    }
    for (i = 0; i < 10u && !gone; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;
        bool used = i < 8u ? (k->color_mask & (1u << i)) != 0
                           : (i == 8u ? k->z_base : k->s_base) != 0;
        int st = used ? plane_written(cp, (uint8_t)k->vmid, p, &map[i]) : 0;

        partial |= st > 0;
        gone = st < 0;
    }
    if (gone) {
        /* Its memory was unmapped or given to something else. */
        static unsigned logged;

        if (logged++ < 32u) {
            qemu_log("prospero-vk: pending target 0x%" PRIx64 " vmid=%u "
                     "dropped: memory remapped\n", k->cb[0].base, k->vmid);
        }
    } else if (!pvk_side_begin()) {
        ok = false;
    } else {
        saved = g_rt;
        memset(&g_rt, 0, sizeof(g_rt));
        g_rt.key = *k;
        for (i = 0; i < 8u; i++) {
            g_rt.color[i].plane = s->color[i];
            g_rt.color[i].image = s->color_img[i];
        }
        g_rt.depth = s->depth;
        g_rt.stencil = s->stencil;
        g_rt.ds = s->ds;
        ok = rt_store(cp);
        for (i = 0; i < 8u; i++) {
            s->color[i] = g_rt.color[i].plane;
            s->color[i].skip = NULL;
        }
        s->depth = g_rt.depth;
        s->stencil = g_rt.stencil;
        s->depth.skip = s->stencil.skip = NULL;
        g_rt = saved;
        pvk_side_end();
        pvk_textures_invalidate();
    }
    for (i = 0; i < 10u; i++) {
        g_free(map[i]);
    }
    if (gone || partial || !ok) {
        rt_slot_drop(s);
    }
    prospero_gpu_prof_add(PROSPERO_PROF_RT_FETCH, t);
    return ok;
}

static bool rt_sync_all(ProsperoGpuCp *cp)
{
    bool ok = true;
    uint32_t i;

    for (i = 0; i < PVK_RT_CACHE; i++) {
        ok &= rt_slot_sync(cp, &g_rt_cache[i]);
    }
    return ok;
}

/* The slot whose image is being shown: asking whether the guest wrote over it
 * must not store it, which is what showing the image avoids. */
static const PvkRtSlot *g_rt_shown;

bool pvk_draw_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };
    bool ok = true;
    uint32_t i;

    for (i = 0; i < PVK_RT_CACHE; i++) {
        PvkRtSlot *s = &g_rt_cache[i];
        bool hit = false;
        int j;

        for (j = 0; s != g_rt_shown && s->valid && s->pending && !hit &&
             j < s->nruns; j++) {
            hit = !s->current[j] && runs_overlap(&s->run[j], 1, &r, 1);
        }
        if (hit) {
            ok &= rt_slot_sync(cp, s);
        }
    }
    return ok;
}

/*
 * Pixels as the panel shows them: the stored bytes, so an sRGB target is
 * blitted to an sRGB image (filtered in linear light, encoded again).
 */
static int scanout_format(uint32_t format, const ProsperoScanoutReq *req)
{
    if (req->fmt == 8u) {
        if (format == (req->swap_rb ? PVK_FMT_RGBA8_UNORM
                                    : PVK_FMT_BGRA8_UNORM)) {
            return PVK_FMT_BGRA8_UNORM;
        }
        if (format == (req->swap_rb ? PVK_FMT_RGBA8_SRGB
                                    : PVK_FMT_BGRA8_SRGB)) {
            return PVK_FMT_BGRA8_SRGB;
        }
    }
    if (req->fmt == 10u && format == (req->swap_rb ? PVK_FMT_A2BGR10_UNORM
                                                   : PVK_FMT_A2RGB10_UNORM)) {
        return PVK_FMT_BGRA8_UNORM;
    }
    return 0;
}

bool pvk_draw_scanout_image(ProsperoGpuCp *cp, const ProsperoScanoutReq *req,
                            uint32_t *dst)
{
    static PvkImage out;        /* replaced when size or format change */
    VkDeviceSize bytes = (VkDeviceSize)req->out_w * req->out_h * 4u, off;
    PvkRtSlot *s = NULL;
    VkCommandBuffer cmd;
    uint8_t *map;
    int64_t t = prospero_gpu_prof_now();
    int format, written;
    bool ok = false;
    uint32_t i;

    if (!g_pvk.ready || !g_pvk.cmd_blit) {
        return false;
    }
    for (i = 0; i < PVK_RT_CACHE; i++) {
        PvkRtSlot *c = &g_rt_cache[i];

        /* Colour target 0 comes first in the runs. */
        if (c->valid && c->pending && c->nruns && c->run[0].lo == req->pa &&
            c->key.color_mask == 1u) {
            s = c;
        }
    }
    if (!s || s->key.width != req->w || s->key.height < req->h ||
        s->color[0].pitch != req->pitch ||
        s->color[0].sw_mode != req->sw_mode ||
        !(format = scanout_format(s->key.format[0], req)) ||
        /* BLIT_SRC, FILTER_LINEAR; BLIT_DST */
        !pvk_format_has(s->key.format[0], 0x400u | 0x1000u) ||
        !pvk_format_has(format, 0x800u)) {
        return false;
    }
    g_rt_shown = s;
    written = prospero_cp_mem_written(cp, (uint8_t)s->key.vmid,
                                      s->color[0].base, s->color[0].size,
                                      &s->color[0].watch, NULL);
    if (!written && s->color[0].keys) {
        /* New DCC keys alone (a clear) change the picture too. */
        written = prospero_cp_mem_written(cp, (uint8_t)s->key.vmid,
                                          s->color[0].dcc_base,
                                          ROUND_UP(s->color[0].size >> 8, 16),
                                          &s->color[0].key_watch, NULL);
    }
    g_rt_shown = NULL;
    if (written) {
        return false;
    }
    if (!pvk_side_begin()) {
        return false;
    }
    if (pvk_arena_reserve(bytes + 4096u) &&
        pvk_arena_alloc(bytes, &off, &map) &&
        pvk_image_create(&out, req->out_w, req->out_h, 1, format,
                         PVK_USAGE_TRANSFER_SRC | PVK_USAGE_TRANSFER_DST |
                         PVK_USAGE_SAMPLED, PVK_ASPECT_COLOR, NULL)) {
        VkImageBlit b = {
            .srcSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 },
                            { (int32_t)req->w, (int32_t)req->h, 1 } },
            .dstSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 },
                            { (int32_t)req->out_w, (int32_t)req->out_h, 1 } },
        };
        VkBufferImageCopy r = {
            .bufferOffset = off,
            .imageSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .imageExtent = { req->out_w, req->out_h, 1 },
        };

        cmd = pvk_begin();
        pvk_image_prepare(cmd, &out, PVK_ASPECT_COLOR);
        g_pvk.cmd_blit(cmd, s->color_img[0].img, VK_IMAGE_LAYOUT_GENERAL,
                       out.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                       1 /* LINEAR */);
        pvk_full_barrier(cmd);
        g_pvk.cmd_image_to_buffer(cmd, out.img, VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.arena.buf, 1, &r);
        ok = pvk_submit_wait();
        if (ok) {
            memcpy(dst, map, bytes);
        }
    }
    pvk_side_end();
    prospero_gpu_prof_add(PROSPERO_PROF_SCANOUT, t);
    return ok;
}

bool pvk_draw_settle(ProsperoGpuCp *cp)
{
    if (g_rt.resident && g_rt.drawn && g_pvk.ready && rt_lazy_ok() &&
        rt_park(cp, true)) {
        pvk_textures_invalidate();
        return true;
    }
    return pvk_draw_writeback(cp, false);
}

bool pvk_draw_flush(ProsperoGpuCp *cp)
{
    bool ok = pvk_draw_writeback(cp, false);

    ok &= rt_sync_all(cp);
    return pvk_buf_store_all(cp) && ok;
}

bool pvk_draw_checkpoint_writeback(ProsperoGpuCp *cp)
{
    bool ok = pvk_draw_writeback(cp, true);

    ok &= rt_sync_all(cp);
    return pvk_buf_store_all(cp) && ok;
}

/* ------------------------------------------------------------ attachments */

static uint32_t color_format(uint32_t info)
{
    uint32_t fmt = (info >> 2) & 0x1fu;
    uint32_t number = (info >> 8) & 7u;
    uint32_t swap = (info >> 11) & 3u;
    bool unorm = number == 0u, srgb = number == 6u, fp = number == 7u;

    switch (fmt) {
    case PS_FMT_8_8_8_8:
        if (swap == 0u) {
            return unorm ? PVK_FMT_RGBA8_UNORM : srgb ? PVK_FMT_RGBA8_SRGB : 0;
        }
        if (swap == 1u) {
            return unorm ? PVK_FMT_BGRA8_UNORM : srgb ? PVK_FMT_BGRA8_SRGB : 0;
        }
        return 0;
    case PS_FMT_2_10_10_10:
        if (unorm && swap <= 1u) {
            return swap ? PVK_FMT_A2RGB10_UNORM : PVK_FMT_A2BGR10_UNORM;
        }
        return 0;
    default:
        break;
    }
    if (swap != 0u) {
        return 0;
    }
    switch (fmt) {
    case PS_FMT_16_16_16_16:
        return fp ? PVK_FMT_RGBA16_SFLOAT : unorm ? PVK_FMT_RGBA16_UNORM : 0;
    case PS_FMT_32_32_32_32:
        return fp ? PVK_FMT_RGBA32_SFLOAT : 0;
    case PS_FMT_32:
        return fp ? PVK_FMT_R32_SFLOAT : 0;
    case PS_FMT_16_16:
        return fp ? PVK_FMT_RG16_SFLOAT : 0;
    case PS_FMT_10_11_11:
        return fp ? PVK_FMT_B10G11R11_UFLOAT : 0;
    case PS_FMT_8:
        return unorm ? PVK_FMT_R8_UNORM : 0;
    case PS_FMT_8_8:
        return unorm ? PVK_FMT_R8G8_UNORM : 0;
    default:
        return 0;
    }
}

static bool ranges_overlap(uint64_t a, uint64_t na, uint64_t b, uint64_t nb)
{
    return na && nb && a < b + nb && b < a + na;
}

static bool plane_overlaps(const ProsperoSurfPlane *p, uint64_t start,
                           uint64_t size)
{
    return ranges_overlap(p->base, p->size, start, size) ||
           (p->dcc_base &&
            ranges_overlap(p->dcc_base, ROUND_UP(p->size >> 8, 16), start,
                           size));
}

/* Does [start, start+size) touch any attachment of this set? */
static bool set_overlaps(const ProsperoSurfPlane *color[8],
                         const ProsperoSurfPlane *z,
                         const ProsperoSurfPlane *s, uint64_t start,
                         uint64_t size)
{
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if (color[i] && plane_overlaps(color[i], start, size)) {
            return true;
        }
    }
    return (z && plane_overlaps(z, start, size)) ||
           (s && plane_overlaps(s, start, size));
}

static bool stage_reads_resident(const PvkStage *s,
                                 const ProsperoSurfPlane *color[8],
                                 const ProsperoSurfPlane *z,
                                 const ProsperoSurfPlane *st)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (set_overlaps(color, z, st, s->buf[i].base, s->buf[i].span)) {
            return true;
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        if (set_overlaps(color, z, st, s->image[i].start, s->image[i].span)) {
            return true;
        }
    }
    for (i = 0; i < s->spv.nnodes; i++) {
        if (s->node_addr[i] &&
            set_overlaps(color, z, st, s->node_addr[i], 4)) {
            return true;
        }
    }
    return false;
}

static bool rt_views_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_RT_VIEWS");
        on = !(e && e[0] == '0');
    }
    return on;
}

/*
 * perf-max: can a sampled image read resident colour target `*idx` straight
 * from its host image? Same memory, swizzle, element layout and number
 * format, one level, one layer, one sample, same extent. `swz` receives the
 * VkComponentSwizzle that maps the T#'s DST_SEL onto the host image's RGBA
 * channels (memory component n of the target holds RGBA channel chan[n]).
 */
static bool target_image_match(const ProsperoImage *img, const PvkFbKey *k,
                               uint32_t i, const ProsperoSurfPlane *p,
                               const PvkImage *host, uint8_t swz[4])
{
    RdnaFormat f;
    uint8_t chan[4];
    uint32_t sw, pbx, j;

    if (!rt_views_enabled() || !img->base || img->bc || img->samples_log2 ||
        img->type != 9u || img->base_array || img->base_level ||
        MIN(img->last_level, img->levels - 1u) != 0 ||
        img->width != k->width || img->height != k->height ||
        !(k->color_mask & (1u << i)) ||
        p->pbx != img->pipe_bank_xor || p->pitch != img->pitch ||
        !host->img || !(host->usage & PVK_USAGE_SAMPLED) ||
        !prospero_surf_cb_layout(&k->cb[i], &f, chan, &sw, &pbx) ||
        sw != img->sw_mode || f.bytes != img->fmt.bytes ||
        f.ncomp != img->fmt.ncomp || f.num != img->fmt.num ||
        memcmp(f.bits, img->fmt.bits, sizeof(f.bits))) {
        return false;
    }
    for (j = 0; j < 4u; j++) {
        uint8_t sel = img->dst_sel[j] & 7u;

        if (sel >= 4u && sel - 4u < f.ncomp) {
            swz[j] = 3u + chan[sel - 4u];               /* R + channel */
        } else if (sel == 1u || sel == 7u) {
            swz[j] = 2u;                                /* ONE */
        } else {
            swz[j] = 1u;                                /* ZERO */
        }
    }
    return true;
}

static bool rt_image_match(const ProsperoImage *img, uint32_t *idx,
                           uint8_t swz[4])
{
    uint32_t i;

    for (i = 0; g_rt.resident && i < 8u; i++) {
        if ((g_rt.key.color_mask & (1u << i)) &&
            g_rt.color[i].plane.base == img->base) {
            *idx = i;
            return target_image_match(img, &g_rt.key, i, &g_rt.color[i].plane,
                                      &g_rt.color[i].image, swz);
        }
    }
    return false;
}

static VkImageView target_view(const PvkImage *image, const uint8_t swz[4])
{
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image->img,
        .viewType = 1 /* 2D */,
        .format = image->format,
        .components = { swz[0], swz[1], swz[2], swz[3] },
        .subresourceRange = { PVK_ASPECT_COLOR, 0, 1, 0, 1 },
    };
    VkImageView view = 0;

    if (g_pvk.create_view(g_pvk.dev, &ci, NULL, &view) != VK_SUCCESS) {
        return 0;
    }
    prospero_gpu_prof_add(PROSPERO_PROF_RT_VIEW, prospero_gpu_prof_now());
    return view;
}

/* The set being drawn to while its stages are bound: never sampled as such. */
static const PvkFbKey *g_bind_target;

/*
 * perf-max: a sampled image that is exactly a parked colour target reads the
 * host image. The image's own translation must lead to the memory the target
 * was loaded from (any VMID), unwritten since: then its newest contents are
 * the host image, pending or not.
 */
VkImageView pvk_draw_slot_view(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img)
{
    uint32_t i, n;

    for (n = 0; n < PVK_RT_CACHE; n++) {
        PvkRtSlot *s = &g_rt_cache[n];

        if (!s->valid || (g_bind_target && !memcmp(&s->key, g_bind_target,
                                                   sizeof(s->key)))) {
            continue;
        }
        for (i = 0; i < 8u; i++) {
            ProsperoSurfPlane *p = &s->color[i];
            ProsperoMemWatch now;
            uint8_t swz[4];
            bool same;

            if (!p->watch.epoch ||
                !target_image_match(img, &s->key, i, p, &s->color_img[i],
                                    swz) ||
                /* SAMPLED_IMAGE_FILTER_LINEAR */
                !pvk_format_has(s->color_img[i].format, 0x1u | 0x1000u)) {
                continue;
            }
            /*
             * The check below does not fetch pending copies; a pending buffer
             * over this memory is newer than the target.
             */
            if (!pvk_buf_sync_runs(cp, s->run, s->nruns)) {
                break;
            }
            prospero_gpu_pending_bypass(true);
            same = prospero_cp_mem_watch(cp, vmid, img->base, p->size, &now,
                                         NULL) &&
                   now.map == p->watch.map && now.epoch == p->watch.epoch &&
                   (!p->keys ||
                    prospero_cp_mem_unchanged(cp, (uint8_t)s->key.vmid,
                                              p->dcc_base,
                                              ROUND_UP(p->size >> 8, 16),
                                              &p->key_watch));
            prospero_gpu_pending_bypass(false);
            if (same) {
                s->stamp = ++g_rt_stamp;
                return target_view(&s->color_img[i], swz);
            }
        }
    }
    return 0;
}

/*
 * A view of resident colour target for a sampled image (rt_image_match), or
 * 0. *matched tells whether the image is such a target (then 0 means the
 * view could not be created and guest memory is stale). The caller destroys
 * the view once the work using it has completed.
 */
VkImageView pvk_draw_resident_view(const ProsperoImage *img, bool *matched)
{
    uint8_t swz[4];
    uint32_t i;

    *matched = rt_image_match(img, &i, swz);
    if (!*matched) {
        return 0;
    }
    return target_view(&g_rt.color[i].image, swz);
}

/*
 * perf-max: does a (compute) stage touch the resident targets? When it does
 * not, a dispatch can run without writing them back first, exactly as a draw
 * with the same attachments keeps them resident (pvk_try_draw). Sampled
 * images that read a resident colour target through pvk_draw_resident_view
 * do not count: their texels come from the host image itself.
 */
bool pvk_draw_stage_touches_resident(const PvkStage *s)
{
    const ProsperoSurfPlane *color[8] = { NULL };
    const ProsperoSurfPlane *z, *st;
    uint8_t swz[4];
    uint32_t i, idx;

    if (!g_rt.resident) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if (g_rt.key.color_mask & (1u << i)) {
            color[i] = &g_rt.color[i].plane;
        }
    }
    z = g_rt.key.z_base ? &g_rt.depth : NULL;
    st = g_rt.key.s_base ? &g_rt.stencil : NULL;
    for (i = 0; i < s->spv.nbuffers; i++) {
        if (set_overlaps(color, z, st, s->buf[i].base, s->buf[i].span)) {
            return true;
        }
    }
    for (i = 0; i < s->spv.nimages; i++) {
        if (set_overlaps(color, z, st, s->image[i].start, s->image[i].span) &&
            !rt_image_match(&s->image[i].img, &idx, swz)) {
            return true;
        }
    }
    for (i = 0; i < s->spv.nnodes; i++) {
        if (s->node_addr[i] &&
            set_overlaps(color, z, st, s->node_addr[i], 4)) {
            return true;
        }
    }
    return false;
}

static const char *plan_attachments(const CpPipelineState *st, PvkDraw *d,
                                    uint32_t cb_mode)
{
    PvkFbKey *k = &d->fb;
    uint32_t zfmt = st->db_z_info & 3u;

    d->db_count_control = st->db_count_control;
    bool z_use = (st->db_depth_control & BIT(1)) ||
                 (st->db_render_control & BIT(0));
    bool s_use = (st->db_depth_control & BIT(0)) ||
                 (st->db_render_control & BIT(1));
    uint32_t width = 0, height = 0, pitch, i, j;
    const ProsperoSurfPlane *all[10] = { NULL };
    uint32_t nall = 0;

    for (i = 0; i < 8u; i++) {
        uint32_t w, h;

        if (cb_mode == 0u || !st->cb[i].base ||
            !((st->cb_target_mask >> (i * 4u)) & 0xfu) ||
            !((st->cb_shader_mask >> (i * 4u)) & 0xfu)) {
            continue;
        }
        if (prospero_surf_cb_samples(&st->cb[i]) > 1u) {
            return "multisampled colour target";
        }
        k->format[i] = color_format(st->cb[i].info);
        if (!k->format[i]) {
            static char fmt_err[80];
            uint32_t info = st->cb[i].info;
            snprintf(fmt_err, sizeof(fmt_err),
                     "colour target format (fmt=%u num=%u swap=%u info=0x%x)",
                     (info >> 2) & 0x1fu, (info >> 8) & 7u,
                     (info >> 11) & 3u, info);
            return fmt_err;
        }
        k->color_mask |= 1u << i;
        k->cb[i] = st->cb[i];
        prospero_cp_cb_extent(st, i, &w, &h);
        width = width ? MIN(width, w) : w;
        height = height ? MIN(height, h) : h;
    }

    if (zfmt && z_use) {
        bool write = (st->db_depth_control & BIT(2)) ||
                     (st->db_render_control & BIT(0));
        k->z_base = write && st->db_z_write_base ? st->db_z_write_base
                                                 : st->db_z_read_base;
        if (write && (st->db_depth_control & BIT(1)) &&
            st->db_z_read_base != st->db_z_write_base) {
            return "separate depth read and write surfaces";
        }
    }
    if ((st->db_stencil_info & 1u) && s_use) {
        if ((st->db_depth_control & BIT(0)) &&
            st->db_stencil_read_base != st->db_stencil_write_base) {
            return "separate stencil read and write surfaces";
        }
        k->s_base = st->db_stencil_write_base ? st->db_stencil_write_base
                                              : st->db_stencil_read_base;
    }
    if (k->z_base || k->s_base) {
        if ((st->db_z_info >> 2) & 3u) {
            return "multisampled depth target";
        }
        if (k->z_base && zfmt != 1u && zfmt != 3u) {
            return "depth format";
        }
        k->z_info = st->db_z_info;
        k->s_info = st->db_stencil_info;
        k->size_xy = st->db_depth_size_xy;
        k->z_format = k->s_base ? PVK_FMT_D32_S8
                      : zfmt == 1u ? PVK_FMT_D16_UNORM : PVK_FMT_D32_SFLOAT;
        if (!k->color_mask) {
            width = (st->db_depth_size_xy & 0x3fffu) + 1u;
            height = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
        }
    }
    if (!k->color_mask && !k->z_format) {
        /*
         * Only the shaders' memory writes and the occlusion count remain (the
         * shell's particles at power off). The software renderer rasterizes
         * such a draw into the depth surface's extent too.
         */
        width = (st->db_depth_size_xy & 0x3fffu) + 1u;
        height = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    }
    if (!width || !height || width > 16384u || height > 16384u) {
        return "render target extent";
    }
    k->width = width;
    k->height = height;

    for (i = 0; i < 8u; i++) {
        RdnaFormat fmt;
        uint32_t swap;

        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        if (!prospero_surf_cb_plane(&k->cb[i], width, height, &d->color[i],
                                    &fmt, &swap)) {
            return "colour surface layout";
        }
        all[nall++] = &d->color[i];
    }
    pitch = k->size_xy ? (k->size_xy & 0x3fffu) + 1u : width;
    if (k->z_base) {
        if (!prospero_surf_linear_plane(k->z_base, width, height, pitch,
                                        zfmt == 1u ? 2u : 4u,
                                        (k->z_info >> 4) & 0x1fu, &d->depth)) {
            return "depth surface layout";
        }
        all[nall++] = &d->depth;
    }
    if (k->s_base) {
        if (!prospero_surf_linear_plane(k->s_base, width, height, pitch, 1u,
                                        (k->s_info >> 4) & 0x1fu,
                                        &d->stencil)) {
            return "stencil surface layout";
        }
        all[nall++] = &d->stencil;
    }
    for (i = 0; i < nall; i++) {
        for (j = i + 1u; j < nall; j++) {
            if (plane_overlaps(all[i], all[j]->base, all[j]->size)) {
                return "attachments alias each other";
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ fixed state */

static const char *blend_state(const CpPipelineState *st, uint32_t slot,
                               VkPipelineColorBlendAttachmentState *a)
{
    /* CB_BLENDn_CONTROL factors and combine functions to Vulkan */
    static const int8_t factor[32] = {
        0, 1, 2, 3, 6, 7, 8, 9, 4, 5, 14, -1, -1, 10, 11, -1,
        -1, -1, -1, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    };
    static const int8_t op[8] = { 0, 1, 3, 4, 2, -1, -1, -1 };
    uint32_t bc = st->cb_blend_control[slot];
    bool separate = bc & BIT(29);
    int sf, df, fn, asf, adf, afn;

    if (!(bc & BIT(30))) {
        return NULL;
    }
    sf = factor[bc & 0x1fu];
    fn = op[(bc >> 5) & 7u];
    df = factor[(bc >> 8) & 0x1fu];
    asf = separate ? factor[(bc >> 16) & 0x1fu] : sf;
    afn = separate ? op[(bc >> 21) & 7u] : fn;
    adf = separate ? factor[(bc >> 24) & 0x1fu] : df;
    if (sf < 0 || df < 0 || fn < 0 || asf < 0 || adf < 0 || afn < 0) {
        return "dual-source or unknown blend factor";
    }
    a->blendEnable = 1;
    a->srcColorBlendFactor = sf;
    a->dstColorBlendFactor = df;
    a->colorBlendOp = fn;
    a->srcAlphaBlendFactor = asf;
    a->dstAlphaBlendFactor = adf;
    a->alphaBlendOp = afn;
    return NULL;
}

static bool stencil_face(uint32_t ops, uint32_t func, uint32_t refmask,
                         VkStencilOpState *out)
{
    /* DB_STENCIL_CONTROL op values to VkStencilOp */
    static const int8_t map[16] = {
        0, 1, -1, 2, -1, 3, 4, 5, 6, 7, -1, -1, -1, -1, -1, -1,
    };
    uint32_t amd[3] = { ops & 0xfu, (ops >> 4) & 0xfu, (ops >> 8) & 0xfu };
    int vk[3];
    uint32_t i;

    for (i = 0; i < 3u; i++) {
        vk[i] = map[amd[i]];
        /* ADD/SUB step by STENCILOPVAL; Vulkan only steps by one. */
        if (vk[i] < 0 ||
            ((amd[i] == 5u || amd[i] == 6u || amd[i] >= 8u) &&
             (refmask >> 24) != 1u)) {
            return false;
        }
    }
    out->failOp = vk[0];
    out->passOp = vk[1];
    out->depthFailOp = vk[2];
    out->compareOp = func;
    out->compareMask = (refmask >> 8) & 0xffu;
    out->writeMask = (refmask >> 16) & 0xffu;
    out->reference = refmask & 0xffu;
    return true;
}

static const char *depth_stencil_state(const CpPipelineState *st, PvkDraw *d)
{
    PvkPipeKey *k = &d->pipe;
    uint32_t dc = st->db_depth_control;
    bool z_clear = d->fb.z_base && (st->db_render_control & BIT(0));
    bool s_clear = d->fb.s_base && (st->db_render_control & BIT(1));

    if (d->fb.z_base) {
        k->depth_test = (dc & BIT(1)) || z_clear;
        k->depth_write = z_clear || (dc & BIT(2));
        k->depth_func = z_clear ? 7u /* ALWAYS */ : (dc >> 4) & 7u;
    }
    if (!d->fb.s_base) {
        return NULL;
    }
    k->stencil_test = 1;
    if (s_clear) {
        VkStencilOpState clear = {
            .failOp = 2, .passOp = 2, .depthFailOp = 2, .compareOp = 7,
            .compareMask = 0xff, .writeMask = 0xff,
            .reference = st->db_stencil_clear & 0xffu,
        };
        k->stencil_front = k->stencil_back = clear;
        return NULL;
    }
    if (!stencil_face(st->db_stencil_control, (dc >> 8) & 7u,
                      st->db_stencil_refmask, &k->stencil_front)) {
        return "stencil operation";
    }
    if (!(dc & BIT(7))) {                               /* BACKFACE_ENABLE */
        k->stencil_back = k->stencil_front;
    } else if (!stencil_face(st->db_stencil_control >> 12, (dc >> 20) & 7u,
                             st->db_stencil_refmask_bf, &k->stencil_back)) {
        return "stencil operation";
    }
    return NULL;
}

/* Same transform the software rasteriser applies, expressed as a viewport. */
static const char *viewport_state(const CpPipelineState *st, PvkDraw *d)
{
    uint32_t vte = st->pa_cl_vte_cntl;
    bool have = st->vport[0] || st->vport[2];
    float scale[3], off[3], zmin = 0.0f, zmax = 1.0f;
    uint32_t i;

    if (vte & (BIT(8) | BIT(9))) {
        return "positions are already divided by W";
    }
    for (i = 0; i < 3u; i++) {
        scale[i] = f32(st->vport[i * 2u]);
        off[i] = f32(st->vport[i * 2u + 1u]);
        if (vte & 0x3fu) {
            if (!(vte & BIT(i * 2u))) {
                if (i < 2u) {
                    return "viewport scale disabled";
                }
                scale[i] = 1.0f;
            }
            if (!(vte & BIT(i * 2u + 1u))) {
                off[i] = 0.0f;
            }
        } else if (vte) {
            return "screen-space positions";
        } else if (!have) {
            scale[i] = i == 0u ? d->fb.width * 0.5f
                       : i == 1u ? d->fb.height * -0.5f : 1.0f;
            off[i] = i == 0u ? d->fb.width * 0.5f
                     : i == 1u ? d->fb.height * 0.5f : 0.0f;
        }
    }
    if (!(scale[0] > 0.0f && scale[0] <= 16384.0f &&
          fabsf(scale[1]) > 0.0f && fabsf(scale[1]) <= 16384.0f &&
          fabsf(off[0]) <= 32768.0f && fabsf(off[1]) <= 32768.0f)) {
        return "viewport outside host limits";
    }
    if (d->fb.z_base) {
        if (st->db_render_control & BIT(0)) {
            zmin = zmax = f32(st->db_depth_clear);
        } else {
            /* OpenGL clip space puts the near plane below the range. */
            if (!(st->pa_cl_clip_cntl & BIT(19)) && off[2] != 0.0f) {
                return "OpenGL clip space depth";
            }
            zmin = off[2];
            zmax = off[2] + scale[2];
        }
        if (!(zmin >= 0.0f && zmin <= 1.0f && zmax >= 0.0f && zmax <= 1.0f)) {
            return "depth range outside [0,1]";
        }
    }
    d->viewport = (VkViewport){
        .x = off[0] - scale[0], .y = off[1] - scale[1],
        .width = 2.0f * scale[0], .height = 2.0f * scale[1],
        .minDepth = zmin, .maxDepth = zmax,
    };
    return NULL;
}

/* ---------------------------------------------------------------- shaders */

static const char *compile_stage(ProsperoGpuCp *cp, uint8_t vmid,
                                 uint64_t addr, const RdnaSpirvOptions *opt,
                                 PvkStage *out, const uint32_t *user)
{
    const char *why = pvk_stage_compile_cached(cp, vmid, addr, opt, out);

    if (why) {
        return why;
    }
    return pvk_stage_resolve(cp, vmid, out, user, CP_GFX_USER_DATA);
}

static const char *compile_shaders(ProsperoGpuCp *cp, uint8_t vmid,
                                   const CpPipelineState *st, PvkDraw *d,
                                   uint32_t prim)
{
    CpVertexStage vstage;
    RdnaSpirvOptions opt = { 0 };
    const char *why;

    prospero_cp_vertex_stage(st, &vstage);
    if (!vstage.pgm_addr) {
        return "no vertex shader";
    }
    opt.stage = PROSPERO_STAGE_VS;
    opt.rsrc2 = vstage.rsrc2;
    opt.set = 0;
    opt.ngg = vstage.ngg;
    opt.nparams = MIN(32u, ((st->spi_vs_out_config >> 1) & 0x1fu) + 1u);
    why = compile_stage(cp, vmid, vstage.pgm_addr, &opt, &d->vs,
                        vstage.user_data);
    if (why) {
        return why;
    }
    if (st->ps_pgm_addr) {
        opt.stage = PROSPERO_STAGE_PS;
        opt.rsrc2 = st->ps_rsrc2;
        opt.set = 1;
        opt.ngg = false;
        opt.mrt_mask = d->fb.color_mask;
        opt.col_format = st->spi_shader_col_format;
        opt.ps_input_addr = st->spi_ps_input_addr ? st->spi_ps_input_addr
                                                  : st->spi_ps_input_ena;
        memcpy(opt.ps_input_cntl, st->spi_ps_input_cntl,
               sizeof(opt.ps_input_cntl));
        why = compile_stage(cp, vmid, st->ps_pgm_addr, &opt, &d->ps,
                            st->ps_user_data);
        if (why) {
            return why;
        }
        d->has_ps = true;
        if (d->ps.spv.flat_mask && (st->pa_su_sc_mode_cntl & BIT(19))) {
            return "last-vertex flat shading";
        }
    }
    if (prim == 17u) {
        if (!g_pvk.features[PVK_FEAT_GEOMETRY]) {
            return "no host geometry shaders";
        }
        if (!rdna_spirv_rect_gs(opt.nparams,
                                d->has_ps ? d->ps.spv.flat_mask : 0, &d->gs)) {
            return "rectangle list shader";
        }
        d->has_gs = true;
    }
    return NULL;
}

/* ---------------------------------------------------------------- indices */

static const char *build_indices(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpPipelineState *st, PvkDraw *d,
                                 uint32_t prim, uint32_t count,
                                 bool has_index_buf, uint64_t addr)
{
    uint32_t type = st->vgt_index_type & 3u;
    uint32_t size = type == 1u ? 4u : (type == 2u ? 1u : 2u);
    g_autofree uint8_t *raw = NULL;
    g_autofree uint32_t *ids = NULL;
    uint32_t i, n = 0;

    ids = g_new(uint32_t, count);
    if (has_index_buf) {
        raw = g_malloc((size_t)count * size);
        if (!prospero_cp_mem_rw(cp, vmid, addr, raw, count * size, false)) {
            return "index buffer read fault";
        }
        d->index_start = addr;
        d->index_bytes = (uint64_t)count * size;
    }
    for (i = 0; i < count; i++) {
        ids[i] = !has_index_buf ? i
                 : size == 4u ? ldl_le_p(raw + i * 4u)
                 : size == 2u ? lduw_le_p(raw + i * 2u) : raw[i];
    }
    if (prim != 19u) {
        d->indices = g_steal_pointer(&ids);
        d->nindices = count;
        return NULL;
    }
    d->indices = g_new(uint32_t, (size_t)count / 4u * 6u + 1u);
    for (i = 0; i + 3u < count; i += 4u) {
        d->indices[n++] = ids[i];
        d->indices[n++] = ids[i + 1u];
        d->indices[n++] = ids[i + 2u];
        d->indices[n++] = ids[i];
        d->indices[n++] = ids[i + 2u];
        d->indices[n++] = ids[i + 3u];
    }
    d->nindices = n;
    return NULL;
}

/* ---------------------------------------------------------------- objects */

static uint32_t render_pass_for(const PvkFbKey *k, uint32_t *ncolor)
{
    VkAttachmentDescription att[9];
    VkAttachmentReference color_ref[8], z_ref;
    VkSubpassDescription sub = { .pipelineBindPoint = 0 /* GRAPHICS */ };
    VkRenderPassCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .pAttachments = att,
        .subpassCount = 1,
        .pSubpasses = &sub,
    };
    uint32_t i, n = 0, count = 0;

    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            count = i + 1u;
        }
    }
    *ncolor = count;
    for (i = 0; i < g_npasses; i++) {
        if (g_passes[i].z_format == k->z_format &&
            !memcmp(g_passes[i].format, k->format, sizeof(k->format))) {
            return i;
        }
    }
    if (g_npasses == PVK_MAX_PASSES) {
        return PVK_UNUSED;
    }
    memset(att, 0, sizeof(att));
    for (i = 0; i < count; i++) {
        color_ref[i].attachment = PVK_UNUSED;
        color_ref[i].layout = VK_IMAGE_LAYOUT_GENERAL;
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        color_ref[i].attachment = n;
        att[n].format = k->format[i];
        att[n].samples = 1;
        att[n].stencilLoadOp = 2;           /* DONT_CARE */
        att[n].stencilStoreOp = 1;          /* DONT_CARE */
        att[n].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
        att[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        n++;                                /* loadOp LOAD, storeOp STORE */
    }
    if (k->z_format) {
        att[n].format = k->z_format;
        att[n].samples = 1;
        att[n].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
        att[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        z_ref.attachment = n++;
        z_ref.layout = VK_IMAGE_LAYOUT_GENERAL;
        sub.pDepthStencilAttachment = &z_ref;
    }
    sub.colorAttachmentCount = count;
    sub.pColorAttachments = color_ref;
    ci.attachmentCount = n;
    if (g_pvk.create_render_pass(g_pvk.dev, &ci, NULL,
                                 &g_passes[g_npasses].pass) != VK_SUCCESS) {
        return PVK_UNUSED;
    }
    g_passes[g_npasses].z_format = k->z_format;
    memcpy(g_passes[g_npasses].format, k->format, sizeof(k->format));
    return g_npasses++;
}

static VkPipeline pipeline_for(const PvkPipeKey *k, VkShaderModule vs,
                               VkShaderModule ps, VkShaderModule gs)
{
    static const int dynamic[2] = { 0 /* VIEWPORT */, 1 /* SCISSOR */ };
    int64_t t;
    VkPipelineShaderStageCreateInfo stages[3];
    VkPipelineVertexInputStateCreateInfo vin = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = k->topology,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = 1,
        .cullMode = k->cull,
        .frontFace = k->front_face,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = 1,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = k->depth_test,
        .depthWriteEnable = k->depth_write,
        .depthCompareOp = k->depth_func,
        .stencilTestEnable = k->stencil_test,
        .front = k->stencil_front,
        .back = k->stencil_back,
        .maxDepthBounds = 1.0f,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = k->ncolor,
        .pAttachments = k->blend,
    };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = (const void *)dynamic,
    };
    VkGraphicsPipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pStages = stages,
        .pVertexInputState = &vin,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = g_pvk.pipeline_layout,
        .renderPass = g_passes[k->pass].pass,
    };
    const struct { int stage; VkShaderModule mod; } list[3] = {
        { 0x01 /* VERTEX */, vs },
        { 0x08 /* GEOMETRY */, gs },
        { 0x10 /* FRAGMENT */, ps },
    };
    uint32_t i, n = 0;
    VkPipeline pipe = 0;

    for (i = 0; i < g_npipes; i++) {
        if (!memcmp(&g_pipes[i].key, k, sizeof(*k))) {
            return g_pipes[i].pipe;
        }
    }
    memset(stages, 0, sizeof(stages));
    for (i = 0; i < 3u; i++) {
        if (!list[i].mod) {
            continue;
        }
        stages[n].sType =
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[n].stage = list[i].stage;
        stages[n].module = list[i].mod;
        stages[n].pName = "main";
        n++;
    }
    ci.stageCount = n;
    memcpy(cb.blendConstants, k->constants, sizeof(cb.blendConstants));
    if (g_npipes == PVK_MAX_PIPELINES) {
        pvk_drain();
        for (i = 0; i < g_npipes; i++) {
            g_pvk.destroy_pipeline(g_pvk.dev, g_pipes[i].pipe, NULL);
        }
        g_npipes = 0;
    }
    t = g_get_monotonic_time();
    if (g_pvk.create_graphics_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1,
                                        &ci, NULL, &pipe) != VK_SUCCESS) {
        return 0;
    }
    t = (g_get_monotonic_time() - t) / 1000;
    if (t >= 200) {
        qemu_log("prospero-vk: SLOW host pipeline %" PRId64 "ms vs=%016" PRIx64
                 " ps=%016" PRIx64 "\n", t, k->vs_hash, k->ps_hash);
    }
    memcpy(&g_pipes[g_npipes].key, k, sizeof(*k));
    g_pipes[g_npipes].pipe = pipe;
    g_npipes++;
    return pipe;
}

/* ------------------------------------------------------------------- draw */

/* Copy the planned attachments from guest memory into host images. */
static const char *load_attachments(ProsperoGpuCp *cp, uint8_t vmid,
                                    VkCommandBuffer cmd, PvkDraw *d)
{
    const PvkFbKey *k = &d->fb;
    uint64_t pixels = (uint64_t)k->width * k->height;
    VkBufferImageCopy region;
    VkDeviceSize off;
    uint8_t *map;
    uint32_t i;
    PvkRtSlot *slot = rt_cache_find(k);

    if (slot) {
        bool newer = slot->pending, hit;

        /*
         * Its memory still holds what the planes hold, unless written. The
         * check does not fetch pending copies, and a pending buffer over this
         * memory is newer than the target.
         */
        if (!pvk_buf_sync_runs(cp, slot->run, slot->nruns)) {
            return "pending buffer store failed";
        }
        prospero_gpu_pending_bypass(true);
        hit = rt_cache_try_fast(cp, vmid, slot, d);
        prospero_gpu_pending_bypass(false);
        if (hit) {
            d->newer = newer;
            prospero_gpu_prof_add(PROSPERO_PROF_RT_HIT,
                                  prospero_gpu_prof_now());
            return NULL;
        }
        if (!rt_slot_sync(cp, slot)) {
            return "pending target store failed";
        }
        if (!slot->valid) {
            slot = NULL;
        }
    }
    /* Fetch guest bytes first, so a parked copy can be validated. */
    for (i = 0; i < 8u; i++) {
        if ((k->color_mask & (1u << i)) &&
            !prospero_surf_plane_fetch(cp, vmid, &d->color[i], &k->cb[i])) {
            return "colour target load failed";
        }
    }
    if (k->z_format && k->z_base &&
        !prospero_surf_plane_fetch(cp, vmid, &d->depth, NULL)) {
        return "depth load failed";
    }
    if (k->z_format && k->s_base &&
        !prospero_surf_plane_fetch(cp, vmid, &d->stencil, NULL)) {
        return "stencil load failed";
    }
    if (slot) {
        if (rt_cache_adopt(slot, d)) {
            prospero_gpu_prof_add(PROSPERO_PROF_RT_HIT,
                                  prospero_gpu_prof_now());
            return NULL;
        }
        rt_slot_drop(slot);
    }

    for (i = 0; i < 8u; i++) {
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        /* perf-max: SAMPLED lets compute read it (pvk_draw_resident_view) */
        if (!pvk_image_create(&g_rt.color[i].image, k->width, k->height, 1,
                              k->format[i],
                              PVK_USAGE_COLOR | PVK_USAGE_TRANSFER_SRC |
                              PVK_USAGE_TRANSFER_DST |
                              (pvk_format_has(k->format[i], 0x1u)
                               ? PVK_USAGE_SAMPLED : 0u),
                              PVK_ASPECT_COLOR, NULL) ||
            !pvk_arena_alloc(pixels * d->color[i].bpe, &off, &map)) {
            return "colour target load failed";
        }
        prospero_surf_plane_detile(&d->color[i], map);
        pvk_image_prepare(cmd, &g_rt.color[i].image, PVK_ASPECT_COLOR);
        region = copy_region(k, PVK_ASPECT_COLOR, off);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf,
                                  g_rt.color[i].image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    if (!k->z_format) {
        return NULL;
    }
    i = k->z_format == PVK_FMT_D32_S8 ? PVK_ASPECT_DEPTH | PVK_ASPECT_STENCIL
                                      : PVK_ASPECT_DEPTH;
    if (!pvk_image_create(&g_rt.ds, k->width, k->height, 1, k->z_format,
                          PVK_USAGE_DEPTH | PVK_USAGE_TRANSFER_SRC |
                          PVK_USAGE_TRANSFER_DST, i, NULL)) {
        return "depth image allocation failed";
    }
    pvk_image_prepare(cmd, &g_rt.ds, i);
    if (k->z_base) {
        g_autofree uint8_t *z16 = NULL;
        uint8_t *dst;

        if (!pvk_arena_alloc(host_depth_bytes(k), &off, &map)) {
            return "arena exhausted";
        }
        dst = map;
        if (depth_converted(k)) {
            dst = z16 = g_malloc(pixels * 2u);
        }
        prospero_surf_plane_detile(&d->depth, dst);
        if (z16) {
            uint64_t p;
            for (p = 0; p < pixels; p++) {
                stl_le_p(map + p * 4u,
                         u32(lduw_le_p(z16 + p * 2u) / 65535.0f));
            }
        }
        region = copy_region(k, PVK_ASPECT_DEPTH, off);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, g_rt.ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    if (k->s_base) {
        if (!pvk_arena_alloc(pixels, &off, &map)) {
            return "stencil load failed";
        }
        prospero_surf_plane_detile(&d->stencil, map);
        region = copy_region(k, PVK_ASPECT_STENCIL, off);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, g_rt.ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    return NULL;
}

static bool stencil_writes(const VkStencilOpState *s)
{
    return s->writeMask != 0u &&
           (s->failOp != 0u || s->passOp != 0u || s->depthFailOp != 0u);
}

static bool draw_can_write_targets(const PvkDraw *d)
{
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if ((d->fb.color_mask & (1u << i)) && d->pipe.blend[i].colorWriteMask) {
            return true;
        }
    }
    if (d->fb.z_base && d->pipe.depth_write) {
        return true;
    }
    if (d->fb.s_base && d->pipe.stencil_test &&
        (stencil_writes(&d->pipe.stencil_front) ||
         stencil_writes(&d->pipe.stencil_back))) {
        return true;
    }
    return false;
}

static void make_resident(PvkDraw *d, bool drawn)
{
    uint32_t i;

    g_rt.key = d->fb;
    for (i = 0; i < 8u; i++) {
        g_rt.color[i].plane = d->color[i];
        memset(&d->color[i], 0, sizeof(d->color[i]));
    }
    g_rt.depth = d->depth;
    g_rt.stencil = d->stencil;
    memset(&d->depth, 0, sizeof(d->depth));
    memset(&d->stencil, 0, sizeof(d->stencil));
    rt_set_resident(true);
    g_rt.drawn = drawn || d->newer;
}

static bool stage_has_writes(const PvkStage *s)
{
    uint32_t i;

    for (i = 0; i < s->spv.nbuffers; i++) {
        if (s->spv.buffers[i].written) {
            return true;
        }
    }
    return false;
}

static const char *check_vs_writes(const PvkDraw *d)
{
    const ProsperoSurfPlane *att[8] = { NULL };
    const ProsperoSurfPlane *z = d->fb.z_base ? &d->depth : NULL;
    const ProsperoSurfPlane *st = d->fb.s_base ? &d->stencil : NULL;
    const char *why;
    uint32_t w, i;

    if (!stage_has_writes(&d->vs)) {
        return NULL;
    }
    if (!g_pvk.features[PVK_FEAT_VERTEX_STORES]) {
        return "no host vertex pipeline stores";
    }
    why = pvk_stage_check_aliasing(&d->vs);
    if (why) {
        return why;
    }
    for (i = 0; i < 8u; i++) {
        if (d->fb.color_mask & (1u << i)) {
            att[i] = &d->color[i];
        }
    }
    for (w = 0; w < d->vs.spv.nbuffers; w++) {
        const PvkStageBuffer *out = &d->vs.buf[w];

        if (!d->vs.spv.buffers[w].written) {
            continue;
        }
        if (set_overlaps(att, z, st, out->base, out->span)) {
            return "written VS buffer aliases an attachment";
        }
        if (ranges_overlap(out->base, out->span, d->index_start,
                           d->index_bytes)) {
            return "written VS buffer aliases index buffer";
        }
        if (d->has_ps) {
            for (i = 0; i < d->ps.spv.nbuffers; i++) {
                if (!ranges_overlap(out->base, out->span, d->ps.buf[i].base,
                                    d->ps.buf[i].span)) {
                    continue;
                }
                if (!d->vs.spv.buffers[w].typed &&
                    !d->ps.spv.buffers[i].typed &&
                    !d->ps.spv.buffers[i].raw_ptr &&
                    out->base == d->ps.buf[i].base &&
                    out->span == d->ps.buf[i].span) {
                    continue;
                }
                {
                    static char amsg[128];
                    snprintf(amsg, sizeof(amsg),
                             "written VS buffer aliases a PS buffer "
                             "(vs=%u 0x%" PRIx64 "+0x%" PRIx64
                             " ps=%u raw=%u 0x%" PRIx64 "+0x%" PRIx64 ")",
                             w, out->base, out->span, i,
                             d->ps.spv.buffers[i].raw_ptr ? 1u : 0u,
                             d->ps.buf[i].base, d->ps.buf[i].span);
                    return amsg;
                }
            }
            for (i = 0; i < d->ps.spv.nimages; i++) {
                if (ranges_overlap(out->base, out->span, d->ps.image[i].start,
                                   d->ps.image[i].span)) {
                    return "written VS buffer aliases a PS texture";
                }
            }
            for (i = 0; i < d->ps.spv.nnodes; i++) {
                if (d->ps.node_addr[i] &&
                    ranges_overlap(out->base, out->span, d->ps.node_addr[i],
                                   4)) {
                    return "written VS buffer aliases PS descriptors";
                }
            }
        }
    }
    return NULL;
}

#define PVK_FB_CACHE 16

typedef struct PvkFbEntry {
    VkFramebuffer fb;
    VkRenderPass pass;
    uint32_t nviews, width, height;
    VkImageView views[9];
} PvkFbEntry;

static PvkFbEntry g_fbs[PVK_FB_CACHE];
static uint32_t g_fb_next;

void pvk_fb_cache_flush(void)
{
    uint32_t i;

    for (i = 0; i < PVK_FB_CACHE; i++) {
        if (g_fbs[i].fb) {
            if (g_pvk.dev && g_pvk.destroy_framebuffer) {
                pvk_drain();
                g_pvk.destroy_framebuffer(g_pvk.dev, g_fbs[i].fb, NULL);
            }
            memset(&g_fbs[i], 0, sizeof(g_fbs[i]));
        }
    }
    g_fb_next = 0;
}

static VkFramebuffer fb_cache_get(const VkFramebufferCreateInfo *fci)
{
    PvkFbEntry *e;
    uint32_t i;

    for (i = 0; i < PVK_FB_CACHE; i++) {
        e = &g_fbs[i];
        if (e->fb && e->pass == fci->renderPass &&
            e->nviews == fci->attachmentCount && e->width == fci->width &&
            e->height == fci->height &&
            !memcmp(e->views, fci->pAttachments,
                    fci->attachmentCount * sizeof(VkImageView))) {
            return e->fb;
        }
    }
    e = &g_fbs[g_fb_next];
    g_fb_next = (g_fb_next + 1) % PVK_FB_CACHE;
    if (e->fb) {
        pvk_drain();
        g_pvk.destroy_framebuffer(g_pvk.dev, e->fb, NULL);
        memset(e, 0, sizeof(*e));
    }
    if (g_pvk.create_framebuffer(g_pvk.dev, fci, NULL, &e->fb) != VK_SUCCESS) {
        e->fb = 0;
        return 0;
    }
    e->pass = fci->renderPass;
    e->nviews = fci->attachmentCount;
    e->width = fci->width;
    e->height = fci->height;
    memcpy(e->views, fci->pAttachments,
           fci->attachmentCount * sizeof(VkImageView));
    return e->fb;
}

static const char *record_and_run(ProsperoGpuCp *cp, uint8_t vmid, PvkDraw *d,
                                  bool resident, VkShaderModule vs,
                                  VkShaderModule ps, VkShaderModule gs)
{
    const PvkFbKey *k = &d->fb;
    VkImageView views[9];
    VkFramebufferCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = g_passes[d->pipe.pass].pass,
        .pAttachments = views,
        .width = k->width,
        .height = k->height,
        .layers = 1,
    };
    VkRenderPassBeginInfo rbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = g_passes[d->pipe.pass].pass,
        .renderArea = { { 0, 0 }, { k->width, k->height } },
    };
    VkDeviceSize total, index_off = 0;
    VkFramebuffer fb = 0;
    VkPipeline pipe;
    VkCommandBuffer cmd;
    uint64_t pixels = (uint64_t)k->width * k->height;
    bool vs_writes = stage_has_writes(&d->vs);
    const char *why;
    uint8_t *map = NULL;
    uint32_t i, n = 0;

    pipe = pipeline_for(&d->pipe, vs, ps, gs);
    if (!pipe) {
        return "host pipeline creation failed";
    }
    total = pvk_stage_arena_bytes(&d->vs) +
            (d->has_ps ? pvk_stage_arena_bytes(&d->ps) : 0) +
            (VkDeviceSize)d->nindices * 4u + 4096u;
    if (!resident) {
        for (i = 0; i < 8u; i++) {
            total += pixels * d->color[i].bpe + 256u;
        }
        total += host_depth_bytes(k) + pixels + 512u;
    }
    if (!pvk_arena_reserve(total)) {
        return "host buffer allocation failed";
    }

    cmd = pvk_begin();
    g_bind_target = k;
    int64_t bind_t = prospero_gpu_prof_now();
    why = pvk_stage_bind(cp, vmid, cmd, &d->vs, 0);
    if (!why && d->has_ps) {
        why = pvk_stage_bind(cp, vmid, cmd, &d->ps, 1);
    }
    g_bind_target = NULL;
    prospero_gpu_prof_add(PROSPERO_PROF_DRAW_BIND, bind_t);
    if (!why && vs_writes && d->has_ps) {
        uint32_t w;
        for (w = 0; w < d->vs.spv.nbuffers; w++) {
            if (!d->vs.spv.buffers[w].written || d->vs.spv.buffers[w].typed) {
                continue;
            }
            for (i = 0; i < d->ps.spv.nbuffers; i++) {
                if (!d->ps.spv.buffers[i].typed &&
                    !d->ps.spv.buffers[i].raw_ptr &&
                    d->vs.buf[w].base == d->ps.buf[i].base &&
                    d->vs.buf[w].span == d->ps.buf[i].span) {
                    pvk_stage_rebind_buffer(1, i, d->vs.buf[w].offset,
                                            d->vs.buf[w].bytes);
                }
            }
        }
    }
    if (!why && !resident) {
        int64_t load_t = prospero_gpu_prof_now();

        why = load_attachments(cp, vmid, cmd, d);
        prospero_gpu_prof_add(PROSPERO_PROF_RT_LOAD, load_t);
    }
    if (!why && !pvk_arena_alloc((VkDeviceSize)d->nindices * 4u, &index_off,
                                 &map)) {
        why = "arena exhausted";
    }
    if (!why) {
        for (i = 0; i < 8u; i++) {
            if (k->color_mask & (1u << i)) {
                views[n++] = g_rt.color[i].image.view;
            }
        }
        if (k->z_format) {
            views[n++] = g_rt.ds.view;
        }
        fci.attachmentCount = n;
        fb = fb_cache_get(&fci);
        if (!fb) {
            why = "framebuffer creation failed";
        }
    }
    if (why) {
        /* Close the command buffer; nothing has been drawn. */
        pvk_submit_wait();
        pvk_textures_invalidate();
        if (d->newer) {
            make_resident(d, true);     /* only copy of a pending target */
        }
        return why;
    }

    bool writes_rt = draw_can_write_targets(d);

    memcpy(map, d->indices, (size_t)d->nindices * 4u);
    rbi.framebuffer = fb;
    if (resident && writes_rt) {
        g_rt.drawn = true;
    }
    pvk_full_barrier(cmd);
    g_pvk.cmd_reset_query(cmd, g_pvk.query, 0, 1);
    g_pvk.cmd_begin_pass(cmd, &rbi, 0 /* INLINE */);
    g_pvk.cmd_bind_pipeline(cmd, 0 /* GRAPHICS */, pipe);
    g_pvk.cmd_bind_sets(cmd, 0, g_pvk.pipeline_layout, 0, 1, &g_pvk.sets[0],
                        0, NULL);
    if (d->has_ps) {
        g_pvk.cmd_bind_sets(cmd, 0, g_pvk.pipeline_layout, 1, 1,
                            &g_pvk.sets[1], 0, NULL);
    }
    g_pvk.cmd_set_viewport(cmd, 0, 1, &d->viewport);
    g_pvk.cmd_set_scissor(cmd, 0, 1, &d->scissor);
    g_pvk.cmd_bind_index(cmd, g_pvk.arena.buf, index_off, 1 /* UINT32 */);
    g_pvk.cmd_begin_query(cmd, g_pvk.query, 0,
                          g_pvk.features[PVK_FEAT_PRECISE_QUERY] ? 1u : 0u);
    g_pvk.cmd_draw_indexed(cmd, d->nindices, d->instances, 0, 0, 0);
    g_pvk.cmd_end_query(cmd, g_pvk.query, 0);
    g_pvk.cmd_end_pass(cmd);
    if (vs_writes) {
        pvk_full_barrier(cmd);
    }
    int64_t gpu_t = prospero_gpu_prof_now();
    /* DB_COUNT_CONTROL bit 0: ZPASS_INCREMENT_DISABLE */
    bool submitted = pvk_submit_defer(d->db_count_control & 1u ? NULL : cp);
    if (submitted && vs_writes) {
        submitted = pvk_drain();        /* read back below */
    }
    prospero_gpu_prof_add(PROSPERO_PROF_DRAW_GPU, gpu_t);
    if (!submitted) {
        pvk_fb_cache_flush();
        if (d->newer) {
            make_resident(d, true);     /* reported when written back */
        }
        return "host queue submission failed";
    }
    if (vs_writes) {
        int64_t t = g_get_monotonic_time();

        pvk_stage_writeback(cp, vmid, &d->vs);
        t = (g_get_monotonic_time() - t) / 1000;
        if (t >= 50) {
            qemu_log("prospero-vk: SLOW store of a vertex shader's memory "
                     "%" PRId64 "ms\n", t);
        }
        pvk_textures_invalidate();
    }
    if (!resident) {
        make_resident(d, writes_rt);
    }
    return NULL;
}

static const char *prepare_and_run(ProsperoGpuCp *cp, uint8_t vmid,
                                   const CpPipelineState *st, PvkDraw *d,
                                   uint32_t index_count, bool has_index_buf,
                                   uint64_t index_addr, const char **skip,
                                   bool *writeback_failed)
{
    uint32_t cb_mode = (st->cb_color_control >> 4) & 7u;
    uint32_t prim = st->vgt_prim_type & 0x3fu;
    uint32_t su = st->pa_su_sc_mode_cntl;
    uint32_t x0, y0, x1, y1, i;
    const ProsperoSurfPlane *old[8] = { NULL };
    const ProsperoSurfPlane *old_z = NULL, *old_s = NULL;
    VkShaderModule vs, ps = 0, gs = 0;
    const char *why;
    bool resident;

    if (cb_mode > 1u) {
        return "colour metadata or resolve pass";
    }
    if (cb_mode == 1u && ((st->cb_color_control >> 16) & 0xffu) != 0xccu) {
        return "logic operation";
    }
    if ((st->vgt_shader_stages_en & BIT(2)) ||
        ((st->vgt_shader_stages_en & BIT(5)) &&
         !(st->vgt_shader_stages_en & BIT(13)))) {
        return "tessellation or legacy geometry shader";
    }
    if (prim != 4u && prim != 5u && prim != 6u && prim != 17u && prim != 19u) {
        return "primitive type";
    }
    if (((su >> 3) & 3u) &&
        (((su >> 5) & 7u) != 2u || ((su >> 8) & 7u) != 2u)) {
        return "point or line polygon mode";
    }
    d->instances = MAX(1u, st->num_instances);
    if (index_count > PVK_MAX_INDICES ||
        (uint64_t)index_count * d->instances > PVK_MAX_INDICES) {
        return "draw exceeds the vertex cap";
    }
    if (index_count < 3u) {
        *skip = "short-draw";
        return NULL;
    }
    if (!g_pvk.features[PVK_FEAT_DEPTH_CLAMP]) {
        return "no host depth clamp";
    }

    why = plan_attachments(st, d, cb_mode);
    if (why) {
        return why;
    }
    d->fb.vmid = vmid;
    if (!prospero_cp_scissor(st, d->fb.width, d->fb.height, &x0, &y0, &x1,
                             &y1) || x1 <= x0 || y1 <= y0) {
        *skip = "empty-scissor";
        return NULL;
    }
    d->scissor = (VkRect2D){ { (int32_t)x0, (int32_t)y0 },
                             { x1 - x0, y1 - y0 } };
    why = viewport_state(st, d);
    if (!why) {
        why = depth_stencil_state(st, d);
    }
    if (!why) {
        int64_t comp_t = prospero_gpu_prof_now();

        why = compile_shaders(cp, vmid, st, d, prim);
        prospero_gpu_prof_add(PROSPERO_PROF_DRAW_COMPILE, comp_t);
    }
    if (!why) {
        why = build_indices(cp, vmid, st, d, prim, index_count, has_index_buf,
                            index_addr);
    }
    if (why) {
        return why;
    }
    if (!d->nindices) {
        *skip = "empty-indices";
        return NULL;
    }

    d->pipe.pass = render_pass_for(&d->fb, &d->pipe.ncolor);
    if (d->pipe.pass == PVK_UNUSED) {
        return "render pass creation failed";
    }
    d->pipe.topology = prim == 6u ? 4u : prim == 5u ? 5u : 3u;
    d->pipe.cull = prim == 17u ? 0u : su & 3u;
    d->pipe.front_face = (su >> 2) & 1u;
    for (i = 0; i < d->pipe.ncolor; i++) {
        VkPipelineColorBlendAttachmentState *a = &d->pipe.blend[i];
        uint32_t need = 0x80u;              /* COLOR_ATTACHMENT */

        if (!(d->fb.color_mask & (1u << i))) {
            continue;
        }
        why = blend_state(st, i, a);
        if (why) {
            return why;
        }
        a->colorWriteMask = (d->has_ps && (d->ps.spv.mrt_written & (1u << i)))
                            ? (st->cb_target_mask >> (i * 4u)) & 0xfu : 0;
        if (a->blendEnable) {
            need |= 0x100u;                 /* COLOR_ATTACHMENT_BLEND */
        }
        if (!pvk_format_has(d->fb.format[i], need)) {
            return "host colour format";
        }
    }
    for (i = 1; i < d->pipe.ncolor; i++) {
        if (!g_pvk.features[PVK_FEAT_INDEP_BLEND] &&
            memcmp(&d->pipe.blend[i], &d->pipe.blend[0],
                   sizeof(d->pipe.blend[0]))) {
            return "no host independent blend";
        }
    }
    if (d->fb.z_format && !pvk_format_has(d->fb.z_format, 0x200u)) {
        return "host depth format";
    }
    for (i = 0; i < 4u; i++) {
        d->pipe.constants[i] = f32(st->cb_blend_color[i]);
    }

    if (d->vs.spv_mod) {
        vs = d->vs.spv_mod;
        d->pipe.vs_hash = d->vs.spv_hash;
    } else {
        vs = pvk_module(&d->vs.spv, &d->pipe.vs_hash);
    }
    if (d->has_ps) {
        if (d->ps.spv_mod) {
            ps = d->ps.spv_mod;
            d->pipe.ps_hash = d->ps.spv_hash;
        } else {
            ps = pvk_module(&d->ps.spv, &d->pipe.ps_hash);
        }
    }
    if (d->has_gs) {
        gs = pvk_module(&d->gs, &d->pipe.gs_hash);
    }
    if (!vs || (d->has_ps && !ps) || (d->has_gs && !gs)) {
        return "host shader module creation failed";
    }

    /* Anything this draw reads must already be back in guest memory. */
    resident = g_rt.resident &&
               !memcmp(&g_rt.key, &d->fb, sizeof(d->fb));
    if (g_rt.resident) {
        for (i = 0; i < 8u; i++) {
            if (g_rt.key.color_mask & (1u << i)) {
                old[i] = &g_rt.color[i].plane;
            }
        }
        old_z = g_rt.key.z_base ? &g_rt.depth : NULL;
        old_s = g_rt.key.s_base ? &g_rt.stencil : NULL;
        if (!resident ||
            stage_reads_resident(&d->vs, old, old_z, old_s) ||
            (d->has_ps && stage_reads_resident(&d->ps, old, old_z, old_s)) ||
            set_overlaps(old, old_z, old_s, d->index_start, d->index_bytes)) {
            uint64_t start = d->index_start, bytes = d->index_bytes;
            bool flushed;

            prospero_gpu_prof_wb_site(resident ? "draw-reads-target"
                                               : "draw-switch-target", 0);
            flushed = pvk_draw_settle(cp);
            prospero_gpu_prof_wb_site(NULL, 0);
            if (!flushed) {
                *writeback_failed = true;
                return "render target write-back failed";
            }
            resident = false;
            /* Descriptors and indices may have lived in a target. */
            why = pvk_stage_resolve(cp, vmid, &d->vs, d->vs.user,
                                    RDNA_SPIRV_MAX_USER);
            if (!why && d->has_ps) {
                why = pvk_stage_resolve(cp, vmid, &d->ps, d->ps.user,
                                        RDNA_SPIRV_MAX_USER);
            }
            if (!why && bytes) {
                g_free(d->indices);
                d->indices = NULL;
                why = build_indices(cp, vmid, st, d, prim, index_count,
                                    has_index_buf, start);
            }
            if (why) {
                return why;
            }
        }
    }
    why = check_vs_writes(d);
    if (why) {
        return why;
    }
    if (prospero_gpu_prof_on()) {
        static struct {
            uint64_t vs, ps, cb0, img0, img1, img2;
            uint32_t vmid, w, h, fmt0;
        } draw_seen[128];
        static unsigned draw_nseen;
        uint64_t vsa = st->es_pgm_addr ? st->es_pgm_addr : st->vs_pgm_addr;
        uint64_t psa = d->has_ps ? st->ps_pgm_addr : 0;
        uint64_t cb0 = (d->fb.color_mask & 1u) ? d->fb.cb[0].base : 0;
        uint32_t nimg = d->has_ps ? d->ps.spv.nimages : 0u;
        uint64_t img0 = nimg > 0 ? d->ps.image[0].img.base : 0;
        uint64_t img1 = nimg > 1 ? d->ps.image[1].img.base : 0;
        uint64_t img2 = nimg > 2 ? d->ps.image[2].img.base : 0;
        bool seen = false;

        for (unsigned s = 0; s < draw_nseen; s++) {
            if (draw_seen[s].vmid == vmid && draw_seen[s].vs == vsa &&
                draw_seen[s].ps == psa && draw_seen[s].cb0 == cb0 &&
                draw_seen[s].img0 == img0 && draw_seen[s].img1 == img1 &&
                draw_seen[s].img2 == img2 && draw_seen[s].w == d->fb.width &&
                draw_seen[s].h == d->fb.height &&
                draw_seen[s].fmt0 == d->fb.format[0]) {
                seen = true;
                break;
            }
        }
        if (!seen && draw_nseen < G_N_ELEMENTS(draw_seen)) {
            draw_seen[draw_nseen].vmid = vmid;
            draw_seen[draw_nseen].vs = vsa;
            draw_seen[draw_nseen].ps = psa;
            draw_seen[draw_nseen].cb0 = cb0;
            draw_seen[draw_nseen].img0 = img0;
            draw_seen[draw_nseen].img1 = img1;
            draw_seen[draw_nseen].img2 = img2;
            draw_seen[draw_nseen].w = d->fb.width;
            draw_seen[draw_nseen].h = d->fb.height;
            draw_seen[draw_nseen].fmt0 = d->fb.format[0];
            draw_nseen++;
            qemu_log_mask(LOG_UNIMP,
                "prospero-vk-draw: #%u vmid=%u vs=0x%" PRIx64 " ps=0x%" PRIx64
                " idx=%u cb0=0x%" PRIx64 " (%ux%u vkfmt=%u cmask=0x%x)"
                " nimg=%u img0=0x%" PRIx64 " (%ux%u fmt=%u)"
                " img1=0x%" PRIx64 " (%ux%u fmt=%u)"
                " img2=0x%" PRIx64 " (%ux%u fmt=%u) blend=%u\n",
                draw_nseen, vmid, vsa, psa, index_count, cb0,
                d->fb.width, d->fb.height, d->fb.format[0], d->fb.color_mask,
                nimg,
                img0, img0 ? d->ps.image[0].img.width : 0u,
                img0 ? d->ps.image[0].img.height : 0u,
                img0 ? d->ps.image[0].img.format : 0u,
                img1, img1 ? d->ps.image[1].img.width : 0u,
                img1 ? d->ps.image[1].img.height : 0u,
                img1 ? d->ps.image[1].img.format : 0u,
                img2, img2 ? d->ps.image[2].img.width : 0u,
                img2 ? d->ps.image[2].img.height : 0u,
                img2 ? d->ps.image[2].img.format : 0u,
                d->pipe.blend[0].blendEnable);
        }
    }
    return record_and_run(cp, vmid, d, resident, vs, ps, gs);
}

const char *pvk_try_draw(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, uint32_t index_count,
                         bool has_index_buf, uint64_t index_addr,
                         const char **skip, bool *writeback_failed)
{
    PvkDraw *d = g_new0(PvkDraw, 1);
    const char *why;
    uint32_t i;

    why = prepare_and_run(cp, vmid, st, d, index_count, has_index_buf,
                          index_addr, skip, writeback_failed);
    for (i = 0; i < 8u; i++) {
        prospero_surf_plane_free(&d->color[i]);
    }
    prospero_surf_plane_free(&d->depth);
    prospero_surf_plane_free(&d->stencil);
    pvk_stage_release(&d->vs);
    pvk_stage_release(&d->ps);
    rdna_spirv_free(&d->gs);
    g_free(d->indices);
    g_free(d);
    return why;
}
