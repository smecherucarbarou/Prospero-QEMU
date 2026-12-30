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
#include "qemu/thread.h"
#include <zlib.h>
#include "gpu_vk_internal.h"
#include "gpu_vk_pipeline_key.h"
#include "gpu_capture.h"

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
    uint64_t frame_owner;       /* latest successful target writer */
    PvkFbKey key;
    PvkTarget color[8];
    ProsperoSurfPlane depth, stencil;
    PvkImage ds;
    VkFramebuffer fb;
    uint32_t fb_pass;
} g_rt;

static void rt_slot_bloom_rebuild(void);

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
    bool planes_used;           /* color/depth/stencil were populated */
    uint32_t db_count_control;
    PvkFbKey fb;
    PvkPipeKey pipe;
    uint32_t *indices;
    uint16_t *indices16;
    bool non_indexed;
    bool idx_u16;
    bool idx_direct;            /* read directly into arena in record_and_run */
    uint64_t pick_key;          /* names the mesh, for PvkPicks */
    uint32_t nindices, instances;
    uint64_t index_start, index_bytes;
    VkViewport viewport;
    VkRect2D scissor;
    uint64_t frame_owner;       /* carried through fast cache reload */
    bool newer;                 /* loaded images are newer than the planes */
    uint32_t hidden;            /* colour targets it writes all over */
    bool probe;                 /* only to see what the pixel shader reads */
    const ProsperoDrawIndirect *indirect;   /* NULL for normal direct draw */
    uint32_t indirect_stride;
    uint32_t indirect_args_bytes;
    uint32_t indirect_idx_size;
    uint64_t indirect_idx_bytes;
    bool indirect_prim_restart;
    ProsperoSurfPlane color[8], depth, stencil;
} PvkDraw;

static struct {
    uint32_t format[8];
    uint32_t z_format, samples;
    VkRenderPass pass;
} g_passes[PVK_MAX_PASSES];
static uint32_t g_npasses;

typedef struct PvkPipeEntry {
    PvkPipeKey key;
    VkPipeline pipe;
    uint64_t used;
} PvkPipeEntry;

static PvkPipeEntry g_pipes[PVK_MAX_PIPELINES];
static GHashTable *g_pipe_index;
static uint64_t g_pipe_clock;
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

/* Samples of the depth target; colour targets have one. */
static uint32_t depth_samples(const PvkFbKey *k)
{
    return k->z_base ? 1u << ((k->z_info >> 2) & 3u) : 1u;
}

static VkDeviceSize host_depth_bytes(const PvkFbKey *k)
{
    uint32_t bpe = k->z_format == PVK_FMT_D16_UNORM ? 2u : 4u;
    return (VkDeviceSize)k->width * k->height * bpe * depth_samples(k);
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
#define PVK_RT_CACHE 64u
#define RT_DEPTH 8u             /* a set's depth and stencil, after its colours */
#define RT_STENCIL 9u           /* a set's stencil plane alone */
#define PVK_RT_RUNS  42
/* Smaller targets are cheap to store (PROSPERO_VK_LAZY_MIN: pixels). */
#define PVK_LAZY_MIN_PIXELS (256u * 1024u)

typedef struct PvkRtSlotPlaneRef {
    uint64_t base;
    uint32_t width, height;
    uint8_t slot, plane, vmid;
} PvkRtSlotPlaneRef;

#define PVK_RT_SLOT_HT 512u     /* power of 2, > 2x active planes */

static uint32_t g_rt_slot_vmid_mask;
static uint32_t g_rt_slot_gen = 1u;
static PvkRtSlotPlaneRef g_rt_slot_planes[PVK_RT_CACHE * 9u];
static uint32_t g_rt_slot_plane_n;
static uint32_t g_rt_slot_vmid_cnt[16];
static uint16_t g_rt_slot_ht[PVK_RT_SLOT_HT];

static inline uint32_t rt_slot_ht_pos(uint8_t vmid, uint64_t base)
{
    uint64_t h = (base >> 8) * 0x9e3779b97f4a7c15ULL ^
                 ((uint64_t)vmid * 0x517cc1b727220a95ULL);

    return (uint32_t)((h ^ (h >> 32)) & (PVK_RT_SLOT_HT - 1u));
}

static inline bool rt_slot_ht_has(uint8_t vm, uint64_t base)
{
    uint32_t pos = rt_slot_ht_pos(vm, base);

    for (; g_rt_slot_ht[pos] != 0xffffu;
         pos = (pos + 1u) & (PVK_RT_SLOT_HT - 1u)) {
        const PvkRtSlotPlaneRef *r = &g_rt_slot_planes[g_rt_slot_ht[pos]];

        if (r->vmid == vm && r->base == base) {
            return true;
        }
    }
    return false;
}

uint32_t pvk_draw_slot_gen(void)
{
    return g_rt_slot_gen;
}

typedef struct PvkRtSlot {
    uint64_t frame_owner;
    bool valid;
    bool pending;
    bool eager;                 /* pending, and small: before a signal */
    bool storing;               /* its copy is on its way (cs_store_queue) */
    int nruns;                  /* guest-physical runs behind the planes */
    ProsperoPhysRun run[PVK_RT_RUNS];
    bool current[PVK_RT_RUNS];  /* memory is up to date though pending */
    ProsperoMapStamp map_stamp;
    uint8_t run_off[10], run_cnt[10];
    uint8_t key_off[10], key_cnt[10];
    uint64_t stamp;
    uint64_t write_seq;
    bool sampled_this_write;
    PvkFbKey key;
    ProsperoSurfPlane color[8], depth, stencil;
    ProsperoWatchFast fast[9], key_fast[9];
    PvkImage color_img[8], ds;
} PvkRtSlot;

static PvkRtSlot g_rt_cache[PVK_RT_CACHE];
static uint64_t g_rt_stamp;

/*
 * A frame of RE3 cycles through 18 sets of targets in its menus and 39 in a
 * level. With fewer slots than that nearly every switch stores one set and
 * loads another: 16 of them cost a level some 300 ms a frame (run 471).
 * PROSPERO_VK_RT_SLOTS sets the number, from 1 to PVK_RT_CACHE: each slot
 * costs host and guest-shadow memory for its planes.
 */
static uint32_t rt_slots(void)
{
    static uint32_t n;

    if (!n) {
        const char *e = getenv("PROSPERO_VK_RT_SLOTS");
        uint64_t v = e && *e ? strtoull(e, NULL, 0) : 48u;

        n = (uint32_t)MAX(1u, MIN(v, (uint64_t)PVK_RT_CACHE));
    }
    return n;
}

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

bool pvk_lazy_enabled(void)
{
    return rt_lazy_enabled();
}

uint64_t pvk_lazy_min(void)
{
    return rt_lazy_min();
}

static int run_order(const void *a, const void *b)
{
    const ProsperoPhysRun *x = a, *y = b;

    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/*
 * The CP's table is a filter in front of sync_range, which checks the exact
 * runs: covering more than is pending only costs a call. Neighbours are
 * joined until the runs fit.
 */
static int coarsen_runs(ProsperoPhysRun *run, int n, int max)
{
    int i, j;

    if (n <= max) {
        return n;
    }
    qsort(run, n, sizeof(*run), run_order);
    while (n > max) {
        for (i = 0, j = 0; i < n; i += 2, j++) {
            ProsperoPhysRun r = run[i];

            if (i + 1 < n) {
                r.hi = MAX(r.hi, run[i + 1].hi);
            }
            run[j] = r;
        }
        n = j;
    }
    return n;
}

void pvk_publish_pending(void)
{
    static ProsperoPhysRun run[PVK_RT_CACHE * PVK_RT_RUNS +
                               PROSPERO_PENDING_BUFFERS +
                               PVK_STORE_IMAGES * PVK_STORE_RUNS +
                               PVK_CS_JOBS * PVK_CS_RUNS];
    int n = 0, buffers;
    uint32_t i;

    for (i = 0; i < rt_slots(); i++) {
        const PvkRtSlot *s = &g_rt_cache[i];
        int j;

        for (j = 0; s->valid && s->pending && j < s->nruns; j++) {
            if (!s->current[j]) {
                run[n++] = s->run[j];
            }
        }
    }
    buffers = pvk_buf_pending_runs(run + n);
    /* All three are completed through store_buffers before the CPU is told. */
    qatomic_set(&prospero_gpu_buffers_pending,
                pvk_buf_eager_pending() || pvk_img_eager_pending() ||
                pvk_draw_eager_pending() ||
                pvk_cs_pending());
    n += buffers;
    n += pvk_img_pending_runs(run + n);
    n += pvk_cs_pending_runs(run + n);
    prospero_gpu_pending_set(run, coarsen_runs(run, n, PROSPERO_PENDING_MAX));
}

void pvk_publish_pending_add(const ProsperoPhysRun *runs, int n,
                             bool mark_buffers)
{
    if (mark_buffers) {
        qatomic_set(&prospero_gpu_buffers_pending, 1);
    }
    if (n > 0 && !prospero_gpu_pending_add(runs, n)) {
        pvk_publish_pending();
    }
}

static void rt_set_resident(bool on)
{
    g_rt.resident = on;
    g_rt.fb = 0;
    qatomic_set(&prospero_gpu_target_resident, on);
}

static void rt_slot_bloom_rebuild(void)
{
    uint32_t vmask = 0;
    uint32_t n, i, total = 0;

    memset(g_rt_slot_vmid_cnt, 0, sizeof(g_rt_slot_vmid_cnt));
    memset(g_rt_slot_ht, 0xff, sizeof(g_rt_slot_ht));
    for (n = 0; n < rt_slots(); n++) {
        const PvkRtSlot *s = &g_rt_cache[n];
        uint8_t vm;

        if (!s->valid) {
            continue;
        }
        vm = (uint8_t)(s->key.vmid & 15u);
        vmask |= 1u << vm;
        for (i = 0; i <= RT_DEPTH; i++) {
            bool z = i == RT_DEPTH;
            const ProsperoSurfPlane *p = z ? &s->depth : &s->color[i];
            uint32_t pos;

            if (z ? !s->key.z_base : !(s->key.color_mask & (1u << i))) {
                continue;
            }
            if (total >= ARRAY_SIZE(g_rt_slot_planes)) {
                break;
            }
            g_rt_slot_planes[total] = (PvkRtSlotPlaneRef){
                .base = p->base,
                .width = s->key.width,
                .height = s->key.height,
                .slot = (uint8_t)n,
                .plane = (uint8_t)i,
                .vmid = vm,
            };
            g_rt_slot_vmid_cnt[vm]++;
            pos = rt_slot_ht_pos(vm, p->base);
            while (g_rt_slot_ht[pos] != 0xffffu) {
                pos = (pos + 1u) & (PVK_RT_SLOT_HT - 1u);
            }
            g_rt_slot_ht[pos] = (uint16_t)total;
            total++;
        }
    }
    g_rt_slot_plane_n = total;
    g_rt_slot_vmid_mask = vmask;
    if (!++g_rt_slot_gen) {
        g_rt_slot_gen = 1u;
    }
}

/* What takes or changes a target first lets its queued copy finish. */
static void rt_slot_stored(PvkRtSlot *s)
{
    if (s->storing) {
        pvk_cs_store_slot_finish(s);
        s->storing = false;
    }
}

static void rt_slot_drop(PvkRtSlot *s)
{
    uint32_t i;

    rt_slot_stored(s);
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
    s->write_seq = 0;
    memset(s->fast, 0, sizeof(s->fast));
    memset(s->key_fast, 0, sizeof(s->key_fast));
    rt_slot_bloom_rebuild();
    for (i = 0; i < 8u; i++) {
        pvk_image_put(&s->color_img[i]);
    }
    pvk_image_put(&s->ds);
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

static bool plane_runs_of(ProsperoGpuCp *cp, uint8_t vmid,
                          ProsperoSurfPlane *p, PvkRtSlot *s, int pidx)
{
    int n;

    n = prospero_cp_phys_runs(cp, vmid, p->base, p->size, s->run + s->nruns,
                              PVK_RT_RUNS - s->nruns);
    if (n < 0) {
        return false;
    }
    if (pidx >= 0 && pidx < 10) {
        s->run_off[pidx] = (uint8_t)s->nruns;
        s->run_cnt[pidx] = (uint8_t)n;
        s->key_off[pidx] = 0;
        s->key_cnt[pidx] = 0;
    }
    memset(s->current + s->nruns, 0, n * sizeof(s->current[0]));
    s->nruns += n;
    if (p->keys) {
        /* Reading final keys needs no store: the compositor converts them
         * for the display after every frame. */
        bool final = prospero_surf_plane_keys_final(p);

        n = prospero_cp_phys_runs(cp, vmid, p->dcc_base,
                                  prospero_surf_plane_key_bytes(p),
                                  s->run + s->nruns, PVK_RT_RUNS - s->nruns);
        if (n < 0) {
            return false;
        }
        if (pidx >= 0 && pidx < 10) {
            s->key_off[pidx] = (uint8_t)s->nruns;
            s->key_cnt[pidx] = (uint8_t)n;
        }
        for (int j = 0; j < n; j++) {
            s->current[s->nruns + j] = final;
        }
        s->nruns += n;
    }
    return true;
}

static bool plane_runs(ProsperoGpuCp *cp, ProsperoSurfPlane *p,
                       PvkRtSlot *s, int pidx)
{
    return plane_runs_of(cp, (uint8_t)g_rt.key.vmid, p, s, pidx);
}

static bool rt_small(const PvkFbKey *k)
{
    return (uint64_t)k->width * k->height < rt_lazy_min();
}

/*
 * The guest CPU may read a small target (an exposure, a picked object) once it
 * is told that the work is done. RE3 makes half of its bloom chain of them,
 * each drawn from the one before: storing one waited for all the work queued
 * so far, some 20 ms a frame. They stay on the host GPU too, and are copied
 * to memory before the next signal. PROSPERO_VK_RT_SMALL=0 stores them as
 * soon as another target is drawn to.
 *
 * No CPU reads single samples of a tiled depth target. Such a set waits until
 * something needs it: RE3's visibility test draws one of 128x64 with four
 * samples twice a frame, and loads it again.
 */
static bool rt_small_later(const PvkFbKey *k)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_RT_SMALL"), "0") != 0;
    }
    return on;
}

#define PVK_RT_SAMPLED 64u

static struct {
    uint64_t base;
    uint8_t vmid;
    uint8_t hits;
} g_rt_sampled[PVK_RT_SAMPLED];
static uint32_t g_rt_sampled_next;

static void rt_sampled_note(uint8_t vmid, uint64_t base)
{
    uint32_t i;

    for (i = 0; i < PVK_RT_SAMPLED; i++) {
        if (g_rt_sampled[i].hits && g_rt_sampled[i].vmid == vmid &&
            g_rt_sampled[i].base == base) {
            if (g_rt_sampled[i].hits < 255u) {
                g_rt_sampled[i].hits++;
            }
            return;
        }
    }
    i = g_rt_sampled_next++ % PVK_RT_SAMPLED;
    g_rt_sampled[i].vmid = vmid;
    g_rt_sampled[i].base = base;
    g_rt_sampled[i].hits = 1u;
}

static bool rt_sampled_gpu_only(const PvkRtSlot *s)
{
    const PvkFbKey *k = &s->key;
    uint32_t i;

    if (!rt_lazy_enabled() || k->color_mask != 1u || k->z_base || k->s_base ||
        !s->color[0].sw_mode) {
        return false;
    }
    for (i = 0; i < PVK_RT_SAMPLED; i++) {
        if (g_rt_sampled[i].hits >= 8u && g_rt_sampled[i].vmid == k->vmid &&
            g_rt_sampled[i].base == k->cb[0].base) {
            return true;
        }
    }
    return false;
}

/* To memory before the next signal? */
static bool rt_eager(const PvkRtSlot *s)
{
    const PvkFbKey *k = &s->key;
    uint32_t samples = depth_samples(k);

    if (rt_sampled_gpu_only(s)) {
        return false;
    }
    return rt_small(k) &&
           (samples == 1u || ((samples == 2u || samples == 4u) && pvk_guest_on()));
}

/* Can guest writes to every plane be told from what was loaded? */
static bool rt_lazy_ok(void)
{
    const PvkFbKey *k = &g_rt.key;
    uint32_t i;

    if (!rt_lazy_enabled() || !rt_cache_enabled() || depth_converted(k) ||
        (rt_small(k) && !rt_small_later(k))) {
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
        memset(runs.run_cnt, 0, sizeof(runs.run_cnt));
        memset(runs.key_cnt, 0, sizeof(runs.key_cnt));
        runs.map_stamp = prospero_cp_map_stamp(cp);
        for (i = 0; i < 8u; i++) {
            if ((k->color_mask & (1u << i)) &&
                !plane_runs(cp, &g_rt.color[i].plane, &runs, (int)i)) {
                return false;
            }
        }
        if ((k->z_base && !plane_runs(cp, &g_rt.depth, &runs, 8)) ||
            (k->s_base && !plane_runs(cp, &g_rt.stencil, &runs, 9))) {
            return false;
        }
        for (i = 0; i < rt_slots(); i++) {
            PvkRtSlot *o = &g_rt_cache[i];

            if (o->valid && (o->nruns <= 0 ||
                             pvk_runs_overlap(o->run, o->nruns, runs.run,
                                          runs.nruns))) {
                /* Loading this set already stored a pending one. */
                rt_slot_drop(o);
            }
        }
    }
    for (i = 0; i < rt_slots() && !s; i++) {
        if (g_rt_cache[i].valid &&
            !memcmp(&g_rt_cache[i].key, &g_rt.key, sizeof(g_rt.key))) {
            s = &g_rt_cache[i];
        }
    }
    for (i = 0; i < rt_slots() && !s; i++) {
        if (!g_rt_cache[i].valid) {
            s = &g_rt_cache[i];
        }
    }
    if (!s) {
        s = &g_rt_cache[0];
        for (i = 1; i < rt_slots(); i++) {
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
        s->map_stamp = runs.map_stamp;
        memcpy(s->run_off, runs.run_off, sizeof(s->run_off));
        memcpy(s->run_cnt, runs.run_cnt, sizeof(s->run_cnt));
        memcpy(s->key_off, runs.key_off, sizeof(s->key_off));
        memcpy(s->key_cnt, runs.key_cnt, sizeof(s->key_cnt));
    } else {
        uint32_t mask = g_rt.key.color_mask;
        bool ok = true;

        s->nruns = 0;
        memset(s->run_cnt, 0, sizeof(s->run_cnt));
        memset(s->key_cnt, 0, sizeof(s->key_cnt));
        s->map_stamp = prospero_cp_map_stamp(cp);
        for (i = 0; ok && i < 8u; i++) {
            ok = !(mask & (1u << i)) ||
                 plane_runs(cp, &g_rt.color[i].plane, s, (int)i);
        }
        ok = ok && (!g_rt.key.z_base || plane_runs(cp, &g_rt.depth, s, 8)) &&
             (!g_rt.key.s_base || plane_runs(cp, &g_rt.stencil, s, 9));
        if (!ok) {
            s->nruns = 0;       /* unknown: treated as overlapping */
            memset(s->run_cnt, 0, sizeof(s->run_cnt));
            memset(s->key_cnt, 0, sizeof(s->key_cnt));
        }
    }
    s->frame_owner = g_rt.frame_owner;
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
    s->write_seq = ++g_rt_stamp;
    s->sampled_this_write = false;
    s->valid = true;
    rt_slot_bloom_rebuild();
    rt_set_resident(false);
    g_rt.drawn = false;
    if (pending) {
        s->pending = true;
        s->eager = rt_eager(s);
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
    for (i = 0; i < rt_slots(); i++) {
        if (g_rt_cache[i].valid &&
            !memcmp(&g_rt_cache[i].key, k, sizeof(*k))) {
            return &g_rt_cache[i];
        }
    }
    return NULL;
}

static void plane_take(ProsperoSurfPlane *dst, ProsperoSurfPlane *src)
{
    prospero_surf_buf_free(dst->tiled);
    prospero_surf_buf_free(dst->linear);
    g_free(dst->keys);
    dst->tiled = src->tiled;
    dst->linear = src->linear;
    dst->shadow_later = src->shadow_later;
    dst->tiled_later = src->tiled_later;
    dst->cleared = src->cleared;
    dst->clear_value = src->clear_value;
    dst->keys = src->keys;
    dst->nkeys = src->nkeys;
    dst->keys_final = src->keys_final;
    dst->pad_fill = src->pad_fill;
    dst->pad_value = src->pad_value;
    src->tiled = NULL;
    src->linear = NULL;
    src->keys = NULL;
}

/* Lock-free check that a parked plane matches `fresh` and was not written. */
static bool rt_plane_fast_same(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoSurfPlane *cached,
                               const ProsperoSurfPlane *fresh,
                               ProsperoWatchFast *fast,
                               ProsperoWatchFast *key_fast, bool has_rt)
{
    if ((!cached->tiled && !cached->tiled_later) ||
        cached->size != fresh->size ||
        cached->dcc_rx32 != fresh->dcc_rx32 ||
        (fresh->dcc_rx32 && (cached->pitch != fresh->pitch ||
                             cached->width != fresh->width ||
                             cached->height != fresh->height)) ||
        cached->base != fresh->base || cached->dcc_base != fresh->dcc_base ||
        cached->bpe != fresh->bpe || cached->pbx != fresh->pbx ||
        cached->pipe_aligned != fresh->pipe_aligned || !fresh->size ||
        (!cached->keys != !(fresh->dcc_base && has_rt)) ||
        !cached->watch.epoch) {
        return false;
    }
    if (!prospero_cp_mem_unchanged_fast(cp, vmid, cached->base, cached->size,
                                        &cached->watch, fast)) {
        return false;
    }
    if (cached->keys &&
        (!cached->key_watch.epoch ||
         !prospero_cp_mem_unchanged_fast(cp, vmid, cached->dcc_base,
                                         prospero_surf_plane_key_bytes(cached),
                                         &cached->key_watch, key_fast))) {
        return false;
    }
    return true;
}

static bool rt_slot_fast_same(ProsperoGpuCp *cp, uint8_t vmid, PvkRtSlot *s,
                              const PvkDraw *d)
{
    const PvkFbKey *k = &d->fb;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if ((k->color_mask & (1u << i)) &&
            !rt_plane_fast_same(cp, vmid, &s->color[i], &d->color[i],
                                &s->fast[i], &s->key_fast[i], true)) {
            return false;
        }
    }
    if (k->z_base &&
        !rt_plane_fast_same(cp, vmid, &s->depth, &d->depth, &s->fast[8], NULL,
                            false)) {
        return false;
    }
    if (k->s_base &&
        !rt_plane_fast_same(cp, vmid, &s->stencil, &d->stencil, &s->key_fast[8],
                            NULL, false)) {
        return false;
    }
    return true;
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
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        if (rt_plane_fast_same(cp, vmid, &s->color[i], &d->color[i],
                               &s->fast[i], &s->key_fast[i], true)) {
            d->color[i].watch = s->color[i].watch;
            d->color[i].key_watch = s->color[i].key_watch;
            continue;
        }
        if (!prospero_surf_plane_guest_same(cp, vmid, &s->color[i],
                                            &d->color[i], &k->cb[i])) {
            return false;
        }
    }
    if (k->z_base) {
        if (rt_plane_fast_same(cp, vmid, &s->depth, &d->depth, &s->fast[8],
                               NULL, false)) {
            d->depth.watch = s->depth.watch;
            d->depth.key_watch = s->depth.key_watch;
        } else if (!prospero_surf_plane_guest_same(cp, vmid, &s->depth,
                                                   &d->depth, NULL)) {
            return false;
        }
    }
    if (k->s_base) {
        if (rt_plane_fast_same(cp, vmid, &s->stencil, &d->stencil,
                               &s->key_fast[8], NULL, false)) {
            d->stencil.watch = s->stencil.watch;
            d->stencil.key_watch = s->stencil.key_watch;
        } else if (!prospero_surf_plane_guest_same(cp, vmid, &s->stencil,
                                                   &d->stencil, NULL)) {
            return false;
        }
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
            prospero_surf_buf_free(d->color[i].linear);
            d->color[i].linear = s->color[i].linear;
            d->color[i].shadow_later = s->color[i].shadow_later;
            s->color[i].linear = NULL;
            image_swap(&s->color_img[i], &g_rt.color[i].image);
        }
    }
    if (k->z_base) {
        prospero_surf_buf_free(d->depth.linear);
        d->depth.linear = s->depth.linear;
        d->depth.shadow_later = s->depth.shadow_later;
        s->depth.linear = NULL;
    }
    if (k->s_base) {
        prospero_surf_buf_free(d->stencil.linear);
        d->stencil.linear = s->stencil.linear;
        d->stencil.shadow_later = s->stencil.shadow_later;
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

#define TILE_SETS (8u + PVK_SLOTS)

static struct {
    VkDevice dev;
    VkPipeline pipe;
    VkDescriptorPool pool;
    /* One per colour target of a store, then one per ring slot. */
    VkDescriptorSet sets[TILE_SETS];
    uint64_t used[PVK_SLOTS];           /* g_pvk.serial of its last use */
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
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, TILE_SETS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          TILE_SETS * (RDNA_SPIRV_MAX_BUFFERS + 1) },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          TILE_SETS * RDNA_SPIRV_MAX_IMAGES },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = TILE_SETS,
        .poolSizeCount = ARRAY_SIZE(sizes),
        .pPoolSizes = sizes,
    };
    VkDescriptorSetLayout layouts[TILE_SETS];
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = TILE_SETS,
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
    for (i = 0; i < TILE_SETS; i++) {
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
 * linear copy at `lin_off` in `lin` (the device-local arena for a target). Everything the shader
 * touches lives in VRAM (parameters and table are uploaded here); only the
 * tiled result comes back, as one DMA copy (tile_dispatch). False: the CPU
 * tiles this target from a linear copy in the host arena, as before.
 */
static bool tile_prepare(VkCommandBuffer cmd, uint32_t slot,
                         const ProsperoSurfPlane *p, VkBuffer lin,
                         VkDeviceSize lin_off, VkBuffer to,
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
        p->size > UINT32_MAX || (!p->tiled && !p->tiled_later) ||
        !g_pvk.dev_arena.buf ||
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
    if (!to && !pvk_arena_alloc(ROUND_UP(p->size, 4u), tiled_off, NULL)) {
        return false;
    }
    up[0] = (VkBufferCopy){ par_off, par_off, sizeof(par) };
    up[1] = (VkBufferCopy){ tab_off, tab_off, (VkDeviceSize)wi.tw * wi.th * 4u };
    g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, g_pvk.dev_arena.buf, 2, up);
    info[0] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, par_off,
                                        sizeof(par) };
    info[1] = (VkDescriptorBufferInfo){ lin, lin_off,
                                        pixels * p->bpe };
    info[2] = (VkDescriptorBufferInfo){ g_pvk.dev_arena.buf, tab_off,
                                        (VkDeviceSize)wi.tw * wi.th * 4u };
    info[3] = (VkDescriptorBufferInfo){ to ? to : g_pvk.dev_arena.buf,
                                        to ? 0 : *tiled_off,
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
    pvk_checkpoint(cmd, PVK_AT_TILE);
    g_pvk.cmd_dispatch(cmd, DIV_ROUND_UP(p->width, 64u),
                       DIV_ROUND_UP(p->height, 4u), 1);
}

/*
 * The tiled bytes of plane `p`, whose rows are in `lin`, at *tiled_off in the
 * host arena once `cmd` has completed. Submitted and waited for before the
 * next target or image is stored: they share the descriptors.
 */
bool pvk_tile_linear(VkCommandBuffer cmd, const ProsperoSurfPlane *p,
                     VkBuffer lin, VkDeviceSize *tiled_off)
{
    VkBufferCopy down;

    if (!tile_prepare(cmd, 0, p, lin, 0, 0, tiled_off)) {
        return false;
    }
    pvk_barrier_transfer_to_compute(cmd);
    tile_dispatch(cmd, 0, p);
    pvk_barrier_compute_to_transfer(cmd);
    down = (VkBufferCopy){ *tiled_off, *tiled_off, ROUND_UP(p->size, 4u) };
    g_pvk.cmd_copy_buffer(cmd, g_pvk.dev_arena.buf, g_pvk.arena.buf, 1, &down);
    pvk_barrier_host_read(cmd);
    return true;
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

    GPU_FRAME_OWNED(rt_span, "rt-writeback", g_rt.frame_owner,
                    (k->color_mask & 1u) ? k->cb[0].base : 0);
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
        tiled_ok[i] = tile_prepare(cmd, i, &g_rt.color[i].plane,
                                   g_pvk.dev_arena.buf, color_off[i], 0,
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
        if (depth_samples(k) == 1u) {
            g_pvk.cmd_image_to_buffer(cmd, g_rt.ds.img,
                                      VK_IMAGE_LAYOUT_GENERAL,
                                      g_pvk.arena.buf, 1, &region);
        } else if (!pvk_ms_depth_store(cmd, &g_rt.ds,
                                       k->z_format == PVK_FMT_D16_UNORM,
                                       z_off)) {
            pvk_submit_wait();
            return false;
        }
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
        pvk_barrier_transfer_to_compute(cmd);
        for (i = 0; i < 8u; i++) {
            if (tiled_ok[i]) {
                tile_dispatch(cmd, i, &g_rt.color[i].plane);
            }
        }
        pvk_barrier_compute_to_transfer(cmd);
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
        pvk_barrier_host_read(cmd);
    }
    {
        int64_t t = prospero_gpu_prof_now();
        bool done = pvk_submit_wait();

        prospero_gpu_prof_add(PROSPERO_PROF_RT_GPU, t);
        if (!done) {
            return false;
        }
    }

    GPU_FRAME_SCOPE(store_span, "rt-store");
    int64_t store_t = prospero_gpu_prof_now();
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            /* Small grid on completed FP11/11/10 transfers. Keep the 10:10:10:2
             * DCN counter separate so existing display reports stay comparable. */
            if (k->vmid == 1 && i == 0 &&
                k->format[i] == PVK_FMT_B10G11R11_UFLOAT && k->height >= 1080 &&
                g_strcmp0(getenv("PROSPERO_ALPHA_PROBE"), "1") == 0) {
                const ProsperoSurfPlane *p = &g_rt.color[i].plane;
                const uint8_t *buf = g_pvk.arena.map +
                    (tiled_ok[i] ? tiled_off[i] : color_off[i]);
                uint64_t size = tiled_ok[i] ? p->size : pixels * 4;
                uint32_t nz = 0, sampled = 0, first = 0;

                for (uint32_t y = 0; y < 19; y++) {
                    uint32_t sy = y * (k->height - 1) / 18;

                    for (uint32_t x = 0; x < 33; x++) {
                        uint32_t sx = x * (k->width - 1) / 32;
                        uint64_t off = tiled_ok[i] ?
                            prospero_surf_pixel_offset_pbx(sx, sy, p->pitch,
                                                           4, p->sw_mode, p->pbx) :
                            ((uint64_t)sy * k->width + sx) * 4;

                        if (off < size && size - off >= 4) {
                            uint32_t v = ldl_le_p(buf + off);

                            sampled++;
                            nz += v != 0;
                            if (!first && v) {
                                first = v;
                            }
                        }
                    }
                }
                qemu_log("prospero-alpha-rt: vmid=%u serial=%" PRIu64
                         " base=0x%" PRIx64 " %ux%u rgb=%u/%u first=0x%08x\n",
                         k->vmid, g_pvk.serial, p->base, k->width, k->height,
                         nz, sampled, first);
            }
            /* Observe the completed readback before guest writes. The tiled
             * path leaves its linear copy in device-local memory. */
            if ((k->format[i] == PVK_FMT_A2RGB10_UNORM ||
                 k->format[i] == PVK_FMT_A2BGR10_UNORM) &&
                g_strcmp0(getenv("PROSPERO_DCN_PROBE"), "1") == 0) {
                const ProsperoSurfPlane *p = &g_rt.color[i].plane;
                const uint8_t *buf = g_pvk.arena.map +
                    (tiled_ok[i] ? tiled_off[i] : color_off[i]);
                uint64_t size = tiled_ok[i] ? p->size : pixels * 4;
                unsigned n = 0, rgb = 0;

                for (unsigned y = 0; y < 19; y++) {
                    uint32_t sy = y * (k->height - 1) / 18;

                    for (unsigned x = 0; x < 33; x++) {
                        uint32_t sx = x * (k->width - 1) / 32;
                        uint64_t off = tiled_ok[i] ?
                            prospero_surf_pixel_offset_pbx(sx, sy, p->pitch,
                                                           4, p->sw_mode, p->pbx) :
                            ((uint64_t)sy * k->width + sx) * 4;

                        if (off < size && size - off >= 4) {
                            rgb += (ldl_le_p(buf + off) & 0x3fffffffu) != 0;
                            n++;
                        }
                    }
                }
                if (k->vmid == 1 && i == 0 && k->width == 3840 &&
                    k->height == 2160 && k->format[i] == PVK_FMT_A2RGB10_UNORM) {
                    gpu_frame_mark("vm1-cb0-4k-f58", p->base, rgb, n,
                                   g_pvk.submit_value);
                }
                qemu_log_mask(LOG_UNIMP, "prospero-vk-probe: vmid=%u cb%u"
                              " base=0x%" PRIx64 " %ux%u fmt=%u tiled=%u"
                              " rgb=%u/%u\n", k->vmid, i, p->base, k->width,
                              k->height, k->format[i], tiled_ok[i], rgb, n);
            }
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
    gpu_frame_end(&store_span);
    prospero_gpu_prof_add(PROSPERO_PROF_RT_STORE, store_t);
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "prospero-vk: render target write-back fault\n");
    }
    prospero_gpu_prof_add(PROSPERO_PROF_RT_WRITEBACK, prof_t);
    return ok;
}

static void slot_invalidate_textures(const PvkRtSlot *s)
{
    const PvkFbKey *k = &s->key;
    uint8_t vmid = (uint8_t)k->vmid;
    uint32_t i;

    for (i = 0; i < 10u; i++) {
        const ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                            : i == 8u ? &s->depth : &s->stencil;
        bool used = i < 8u ? (k->color_mask & (1u << i)) != 0
                           : (i == 8u ? k->z_base : k->s_base) != 0;

        if (!used) {
            continue;
        }
        pvk_textures_invalidate_range(vmid, p->base, p->size);
        if (p->keys) {
            pvk_textures_invalidate_range(vmid, p->dcc_base,
                                          prospero_surf_plane_key_bytes(p));
        }
    }
}

/* The set's planes, by the host GPU alone (gpu_vk_guest.c). */
static uint64_t slot_store_guest(ProsperoGpuCp *cp, PvkRtSlot *s,
                                 bool runs_fresh)
{
    const PvkFbKey *k = &s->key;
    PvkGuestPlane g[PVK_GUEST_PLANES];
    uint32_t samples = depth_samples(k);
    uint64_t value;
    uint32_t i, n = 0;

    if (s->nruns <= 0 || depth_converted(k) ||
        (samples != 1u && samples != 2u && samples != 4u)) {
        return 0;
    }
    for (i = 0; i < 10u; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;
        const ProsperoPhysRun *prun = (runs_fresh && s->run_cnt[i] > 0)
                                      ? s->run + s->run_off[i] : NULL;
        int pnruns = prun ? (int)s->run_cnt[i] : 0;
        const ProsperoPhysRun *krun = (runs_fresh && p->keys &&
                                       s->key_cnt[i] > 0 &&
                                       p->nkeys ==
                                       prospero_surf_plane_key_bytes(p))
                                      ? s->run + s->key_off[i] : NULL;
        int knruns = krun ? (int)s->key_cnt[i] : 0;

        if (!(i < 8u ? (k->color_mask & (1u << i)) != 0
                     : (i == 8u ? k->z_base : k->s_base) != 0)) {
            continue;
        }
        if (p->width != k->width || p->height != k->height) {
            return 0;
        }
        if (i == 8u && samples != 1u) {
            g[n++] = (PvkGuestPlane){
                .plane = p,
                .ms_depth = &s->ds,
                .ms_z16 = k->z_format == PVK_FMT_D16_UNORM,
                .run = prun, .nruns = pnruns,
                .key_run = krun, .nkey_runs = knruns,
            };
        } else {
            g[n++] = (PvkGuestPlane){
                .plane = p,
                .img = i < 8u ? s->color_img[i].img : s->ds.img,
                .aspect = i < 8u ? PVK_ASPECT_COLOR
                          : i == 8u ? PVK_ASPECT_DEPTH : PVK_ASPECT_STENCIL,
                .run = prun, .nruns = pnruns,
                .key_run = krun, .nkey_runs = knruns,
            };
        }
    }
    value = pvk_guest_store(cp, (uint8_t)k->vmid, g, n);
    if (value && k->vmid == 1 && (k->color_mask & 1u) && k->width == 3840 &&
        k->height == 2160 && k->format[0] == PVK_FMT_A2RGB10_UNORM) {
        /* Its texels are not looked at here: 1 of 0. */
        gpu_frame_mark("vm1-cb0-4k-f58", s->color[0].base, 1, 0, value);
    }
    return value;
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
    bool outer_order = prospero_gpu_order_only;
    uint64_t pages = (((p->base & 4095u) + p->size) >> 12) + 2u;
    int st;

    prospero_gpu_order_only = false;
    *map = bitmap_new(pages);
    st = prospero_cp_mem_written(cp, vmid, p->base, p->size, &p->watch, *map);
    if (st > 0) {
        p->skip = *map;
    }
    if (st >= 0 && p->keys) {
        int ks = prospero_cp_mem_written(cp, vmid, p->dcc_base,
                                         prospero_surf_plane_key_bytes(p),
                                         &p->key_watch, NULL);

        if (ks > 0) {
            /* New keys (a clear) redefine the blocks that they clear. */
            p->skip = *map;
            if (!prospero_surf_plane_keys_newer(cp, vmid, p)) {
                bitmap_fill(*map, pages);
            }
        }
        st = ks < 0 ? ks : MAX(st, ks);
    }
    prospero_gpu_order_only = outer_order;
    return st;
}

/*
 * What dispatches left over the memory of a set, and pending buffers and
 * images there, are newer than it: in memory, or for the host GPU to put there
 * before what is submitted next. The watches know of it either way, so nobody
 * who only asks them has to wait.
 */
static bool newer_ordered(ProsperoGpuCp *cp, const PvkRtSlot *s, bool images)
{
    bool ok, outer = prospero_gpu_order_only;

    prospero_gpu_order_only = true;
    ok = pvk_cs_sync_runs(s->run, s->nruns) &&
         pvk_buf_sync_runs(cp, s->run, s->nruns) &&
         (!images || pvk_img_sync_runs(cp, s->run, s->nruns));
    prospero_gpu_order_only = outer;
    return ok;
}

/* Store a pending slot; pages the guest wrote meanwhile are left alone. */
static bool rt_slot_store(ProsperoGpuCp *cp, PvkRtSlot *s, bool later)
{
    unsigned long *map[10] = { NULL };
    uint64_t value;
    const PvkFbKey *k = &s->key;
    int64_t t = prospero_gpu_prof_now();
    bool ok = true, partial = false, gone = false;
    uint32_t i;
    typeof(g_rt) saved;

    if (!s->valid || !s->pending) {
        return true;
    }
    GPU_FRAME_OWNED(fetch_span, "rt-fetch", s->frame_owner,
                    (k->color_mask & 1u) ? k->cb[0].base : 0);
    /*
     * A queued dispatch over the same memory is newer than the target: its
     * write-back stores the target first, then writes. What the host GPU
     * puts there by itself comes before this anyway.
     */
    pvk_cs_order_runs(s->run, s->nruns);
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
    bool runs_fresh = s->nruns > 0 &&
                      prospero_cp_map_unchanged(cp, (uint8_t)k->vmid,
                                                s->map_stamp);
    if (runs_fresh && s->nruns > 1) {
        prospero_cp_exact_batch_begin(cp, s->run, s->nruns);
    }
    for (i = 0; i < 10u && !gone; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;
        bool used = i < 8u ? (k->color_mask & (1u << i)) != 0
                           : (i == 8u ? k->z_base : k->s_base) != 0;
        int st = 0;

        if (used) {
            if (runs_fresh && s->run_cnt[i] > 0 && p->watch.epoch &&
                (!p->keys || (s->key_cnt[i] > 0 && p->key_watch.epoch))) {
                bool outer_order = prospero_gpu_order_only;
                int pst, kst = 0;

                prospero_gpu_order_only = false;
                pst = prospero_cp_phys_written(cp, s->run + s->run_off[i],
                                               s->run_cnt[i], p->watch.epoch);
                if (pst == 0 && p->keys) {
                    kst = prospero_cp_phys_written(cp, s->run + s->key_off[i],
                                                   s->key_cnt[i],
                                                   p->key_watch.epoch);
                }
                prospero_gpu_order_only = outer_order;
                if (pst == 0 && kst == 0) {
                    st = 0;
                } else {
                    st = plane_written(cp, (uint8_t)k->vmid, p, &map[i]);
                }
            } else {
                st = plane_written(cp, (uint8_t)k->vmid, p, &map[i]);
            }
        }
        partial |= st > 0;
        gone = st < 0;
    }
    if (runs_fresh && s->nruns > 1) {
        prospero_cp_exact_batch_end();
    }
    if (gone) {
        /* Its memory was unmapped or given to something else. */
        static unsigned logged;

        if (logged++ < 32u) {
            qemu_log("prospero-vk: pending target 0x%" PRIx64 " vmid=%u "
                     "dropped: memory remapped\n", k->cb[0].base, k->vmid);
        }
    } else if (!partial && (value = slot_store_guest(cp, s, runs_fresh))) {
        ok = pvk_guest_stored(cp, (uint8_t)k->vmid, value, s->run, s->nruns,
                              later);
        slot_invalidate_textures(s);
    } else if (!pvk_cs_settle_runs(s->run, s->nruns) || !pvk_side_begin()) {
        ok = false;
    } else {
        /* CPU fallback: must NOT skip sync via prospero_gpu_order_only. */
        bool outer_order = prospero_gpu_order_only;

        prospero_gpu_order_only = false;
        /* Why the CPU does it: 1 some pages are newer, 2 depth of another
         * format, 4 samples, 8 stencil, then the colours, their keys. */
        uint32_t keys = 0;

        for (i = 0; i < 8u; i++) {
            keys |= s->color[i].keys ? 1u << i : 0u;
        }
        gpu_frame_mark("slot-cpu", s->color[0].base, k->z_base,
                       partial | depth_converted(k) << 1 |
                       (depth_samples(k) != 1u) << 2 |
                       (k->s_base != 0) << 3 | k->color_mask << 8 |
                       keys << 16, (uint64_t)k->width << 32 | k->height);
        saved = g_rt;
        memset(&g_rt, 0, sizeof(g_rt));
        g_rt.frame_owner = s->frame_owner;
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
            s->color[i].skip_cleared = false;
        }
        s->depth = g_rt.depth;
        s->stencil = g_rt.stencil;
        s->depth.skip = s->stencil.skip = NULL;
        g_rt = saved;
        prospero_gpu_order_only = outer_order;
        pvk_side_end();
        slot_invalidate_textures(s);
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

/* The runs of a set without one of its planes. */
static bool rt_runs_without(ProsperoGpuCp *cp, PvkRtSlot *s, uint32_t gone,
                            PvkRtSlot *out)
{
    const PvkFbKey *k = &s->key;
    uint8_t vmid = (uint8_t)k->vmid;
    uint32_t i;

    out->nruns = 0;
    memset(out->run_cnt, 0, sizeof(out->run_cnt));
    memset(out->key_cnt, 0, sizeof(out->key_cnt));
    out->map_stamp = prospero_cp_map_stamp(cp);
    for (i = 0; i < 8u; i++) {
        if (i != gone && (k->color_mask & (1u << i)) &&
            !plane_runs_of(cp, vmid, &s->color[i], out, (int)i)) {
            return false;
        }
    }
    return gone == RT_DEPTH ||
           ((!k->z_base || plane_runs_of(cp, vmid, &s->depth, out, 8)) &&
            (gone == RT_STENCIL || !k->s_base ||
             plane_runs_of(cp, vmid, &s->stencil, out, 9)));
}

/* Forget plane `gone`, whose image and shadow have been taken. The rest of the
 * set stays parked with `runs`, from rt_runs_without(). */
static void rt_slot_remove(PvkRtSlot *s, uint32_t gone, const PvkRtSlot *runs)
{
    PvkFbKey *k = &s->key;

    if (gone == RT_DEPTH) {
        prospero_surf_plane_free(&s->depth);
        prospero_surf_plane_free(&s->stencil);
        pvk_image_put(&s->ds);
        k->z_base = k->s_base = 0;
        k->z_info = k->s_info = k->size_xy = k->z_format = 0;
    } else if (gone == RT_STENCIL) {
        prospero_surf_plane_free(&s->stencil);
        k->s_base = 0;
        k->s_info = 0;
        if (!k->z_base) {
            pvk_image_put(&s->ds);
            k->z_info = k->size_xy = k->z_format = 0;
        }
    } else {
        prospero_surf_plane_free(&s->color[gone]);
        pvk_image_put(&s->color_img[gone]);
        k->color_mask &= ~(1u << gone);
        k->format[gone] = 0;
        memset(&k->cb[gone], 0, sizeof(k->cb[gone]));
    }
    if (!k->color_mask && !k->z_format) {
        rt_slot_drop(s);
        return;
    }
    s->nruns = runs->nruns;
    memcpy(s->run, runs->run, runs->nruns * sizeof(runs->run[0]));
    memcpy(s->current, runs->current, sizeof(s->current));
    s->map_stamp = runs->map_stamp;
    memcpy(s->run_off, runs->run_off, sizeof(s->run_off));
    memcpy(s->run_cnt, runs->run_cnt, sizeof(s->run_cnt));
    memcpy(s->key_off, runs->key_off, sizeof(s->key_off));
    memcpy(s->key_cnt, runs->key_cnt, sizeof(s->key_cnt));
    if (s->pending) {
        pvk_publish_pending();
    }
}

/*
 * Give the parked target that is exactly the plane `geo` to a stored image:
 * its texels go to `to`, its record of what memory holds to *plane. The other
 * planes of the set stay parked.
 */
bool pvk_rt_give(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                 const ProsperoSurfPlane *geo, VkBuffer to,
                 ProsperoSurfPlane *plane, bool *newer)
{
    static PvkRtSlot runs;      /* only .run and .nruns are used */
    uint32_t n, i;

    if (!pvk_hand_over_enabled()) {
        return false;
    }
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *k = &s->key;
        VkBufferImageCopy region;
        ProsperoSurfPlane *p;
        bool pending = s->pending, ok;

        if (!s->valid || k->vmid != vmid) {
            continue;
        }
        bool is_depth = false;

        for (i = 0; i < 8u; i++) {
            p = &s->color[i];
            if ((k->color_mask & (1u << i)) && p->base == geo->base &&
                p->size == geo->size && p->width == geo->width &&
                p->height == geo->height && p->pitch == geo->pitch &&
                p->bpe == geo->bpe && p->sw_mode == geo->sw_mode &&
                p->pbx == geo->pbx && !p->keys && !p->dcc_base &&
                p->watch.epoch) {
                break;
            }
        }
        if (i == 8u && k->z_base && !k->s_base && !depth_converted(k) &&
            depth_samples(k) == 1u) {
            p = &s->depth;
            if (p->base == geo->base && p->size == geo->size &&
                p->width == geo->width && p->height == geo->height &&
                p->pitch == geo->pitch && p->bpe == geo->bpe &&
                p->sw_mode == geo->sw_mode && p->pbx == geo->pbx &&
                p->watch.epoch) {
                i = RT_DEPTH;
                is_depth = true;
            }
        }
        if (i == 8u && !is_depth) {
            continue;
        }
        if (s->storing) {
            rt_slot_stored(s);
            if (!s->valid ||
                (is_depth ? !k->z_base : !(k->color_mask & (1u << i))) ||
                (!p->tiled && !p->tiled_later)) {
                return false;
            }
        }
        /* Queued dispatches and pending buffers over it are newer. */
        if (pending && (!newer_ordered(cp, s, false) ||
                        !s->valid || !s->pending)) {
            return false;
        }
        prospero_gpu_pending_bypass(true);
        ok = prospero_cp_mem_changed(cp, vmid, p->base, p->size, &p->watch,
                                     NULL) == 0;
        prospero_gpu_pending_bypass(false);
        if (!ok || !rt_runs_without(cp, s, i, &runs)) {
            continue;
        }
        region = copy_region(k, is_depth ? PVK_ASPECT_DEPTH
                                         : PVK_ASPECT_COLOR, 0);
        pvk_barrier_att_to_read(cmd);
        g_pvk.cmd_image_to_buffer(cmd,
                                  is_depth ? s->ds.img
                                           : s->color_img[i].img,
                                  VK_IMAGE_LAYOUT_GENERAL, to, 1, &region);
        *plane = *p;
        plane->skip = NULL;
        *newer = pending;
        memset(p, 0, sizeof(*p));
        rt_slot_remove(s, i, &runs);
        return true;
    }
    return false;
}

bool pvk_rt_has_tiled(uint8_t vmid, uint64_t base, uint64_t span)
{
    uint32_t n, i;

    for (n = 0; n < rt_slots(); n++) {
        const PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *k = &s->key;

        if (!s->valid || !s->pending || k->vmid != vmid) {
            continue;
        }
        for (i = 0; i < 8u; i++) {
            const ProsperoSurfPlane *p = &s->color[i];

            if ((k->color_mask & (1u << i)) && p->base == base &&
                p->size == span && !p->keys && !p->dcc_base && p->watch.epoch) {
                return true;
            }
        }
        if (k->z_base && !depth_converted(k) && depth_samples(k) == 1u &&
            s->depth.base == base && s->depth.size == span &&
            s->depth.watch.epoch) {
            return true;
        }
    }
    return false;
}

/*
 * The bytes that memory would hold at [base, base + span) had the target there
 * been stored, written to `to` by `cmd`. For a dispatch that copies a target
 * as a buffer: RE3 does so with two of 33 MB a frame, and each went to guest
 * memory and back for it. The target stays as it is.
 */
bool pvk_rt_tiled_to(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                     uint64_t base, uint64_t span, VkBuffer to)
{
    static int on = -1;
    uint32_t ring = pvk_ring_slot(), n, i;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_RT_AS_BUF"), "0") != 0;
    }
    if (!on || g_tile.used[ring] == g_pvk.serial) {
        return false;
    }
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *k = &s->key;
        const ProsperoSurfPlane *p = NULL;
        bool is_depth = false;
        VkBufferImageCopy region;
        VkDeviceSize lin;
        bool same;

        if (!s->valid || !s->pending || k->vmid != vmid) {
            continue;
        }
        for (i = 0; i < 8u && !p; i++) {
            if ((k->color_mask & (1u << i)) && s->color[i].base == base) {
                p = &s->color[i];
            }
        }
        if (p) {
            i--;
        } else if (k->z_base && !depth_converted(k) &&
                   depth_samples(k) == 1u && s->depth.base == base) {
            p = &s->depth;
            is_depth = true;
        }
        if (!p) {
            continue;
        }
        if (p->size != span || p->keys || p->dcc_base || !p->watch.epoch) {
            return false;
        }
        /* Queued dispatches and pending buffers over it are newer. */
        if (!newer_ordered(cp, s, false) || !s->valid || !s->pending) {
            return false;
        }
        prospero_gpu_pending_bypass(true);
        same = prospero_cp_mem_changed(cp, vmid, p->base, p->size, &p->watch,
                                       NULL) == 0;
        prospero_gpu_pending_bypass(false);
        if (!same || !pvk_arena_alloc((uint64_t)k->width * k->height * p->bpe,
                                      &lin, NULL) ||
            !tile_prepare(cmd, 8u + ring, p, g_pvk.dev_arena.buf, lin, to,
                          NULL)) {
            return false;
        }
        g_tile.used[ring] = g_pvk.serial;
        region = copy_region(k, is_depth ? PVK_ASPECT_DEPTH : PVK_ASPECT_COLOR,
                             lin);
        /* No pixel reaches the padding of the last tiles. */
        g_pvk.cmd_fill_buffer(cmd, to, 0, ROUND_UP(span, 256u),
                              p->pad_fill ? p->pad_value : 0);
        pvk_barrier_att_to_read(cmd);
        g_pvk.cmd_image_to_buffer(cmd,
                                  is_depth ? s->ds.img : s->color_img[i].img,
                                  VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.dev_arena.buf, 1, &region);
        pvk_barrier_transfer_to_compute(cmd);
        tile_dispatch(cmd, 8u + ring, p);
        pvk_barrier_compute_to_compute(cmd);
        gpu_frame_mark("buf-from-target", base, span, is_depth ? 1u : 0u, 0);
        return true;
    }
    return false;
}

#include "shaders/top_bit_add.spv.h"

static struct {
    VkDevice dev;
    bool failed;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    PvkBuffer buf;
} g_top_bit;

/* The pipeline, and a buffer of at least `bytes` bound to it. */
static bool top_bit_ready(VkDeviceSize bytes)
{
    VkShaderModuleCreateInfo mci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(pvk_top_bit_add_spv),
        .pCode = pvk_top_bit_add_spv,
    };
    VkDescriptorSetLayoutBinding binding = {
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = 0x20 /* COMPUTE */,
    };
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkPushConstantRange range = { .stageFlags = 0x20, .size = 8 };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_top_bit.set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &size,
    };
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pSetLayouts = &g_top_bit.set_layout,
    };
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20 /* COMPUTE */,
            .pName = "main",
        },
    };

    if (g_top_bit.dev != g_pvk.dev) {
        /* After a device loss the old handles died with their device. */
        memset(&g_top_bit, 0, sizeof(g_top_bit));
        g_top_bit.dev = g_pvk.dev;
        g_top_bit.failed =
            g_pvk.create_set_layout(g_pvk.dev, &dli, NULL,
                                    &g_top_bit.set_layout) != VK_SUCCESS ||
            g_pvk.create_pipeline_layout(g_pvk.dev, &pli, NULL,
                                         &g_top_bit.layout) != VK_SUCCESS ||
            g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                         &g_top_bit.pool) != VK_SUCCESS ||
            g_pvk.create_shader_module(g_pvk.dev, &mci, NULL,
                                       &ci.stage.module) != VK_SUCCESS;
        if (!g_top_bit.failed) {
            dsi.descriptorPool = g_top_bit.pool;
            ci.layout = g_top_bit.layout;
            g_top_bit.failed =
                g_pvk.allocate_sets(g_pvk.dev, &dsi,
                                    &g_top_bit.set) != VK_SUCCESS ||
                g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache,
                                               1, &ci, NULL,
                                               &g_top_bit.pipe) != VK_SUCCESS;
        }
    }
    if (g_top_bit.failed) {
        return false;
    }
    if (g_top_bit.buf.cap < bytes) {
        VkDescriptorBufferInfo info = { .range = bytes };
        VkWriteDescriptorSet w = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = g_top_bit.set,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &info,
        };

        if (g_top_bit.buf.buf && !pvk_drain()) {
            return false;
        }
        if (!pvk_device_buffer(&g_top_bit.buf, bytes)) {
            return false;
        }
        info.buffer = g_top_bit.buf.buf;
        g_pvk.update_sets(g_pvk.dev, 1, &w, 0, NULL);
    }
    return true;
}

bool pvk_rt_top_bit_add(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                        uint64_t bytes, uint32_t add)
{
    uint32_t par[2] = { (uint32_t)(bytes / 4u), add };
    uint32_t n, i;

    if (!pvk_hand_over_enabled() || par[0] > 65535u * 64u) {
        return false;
    }
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *k = &s->key;
        ProsperoSurfPlane *p;
        VkBufferImageCopy region;
        VkCommandBuffer cmd;
        bool same;

        if (!s->valid || !s->pending || k->vmid != vmid || k->z_format ||
            !is_power_of_2(k->color_mask)) {
            continue;
        }
        i = ctz32(k->color_mask);
        p = &s->color[i];
        /* No padding: the order of the texels in memory is then the same. */
        if (p->base != base || p->size != bytes || p->bpe != 4u ||
            (uint64_t)p->width * p->height * 4u != bytes ||
            p->keys || p->dcc_base || !p->watch.epoch) {
            continue;
        }
        /* Queued dispatches and pending buffers over it are newer. */
        if (!newer_ordered(cp, s, false) || !s->valid || !s->pending) {
            return false;
        }
        prospero_gpu_pending_bypass(true);
        same = prospero_cp_mem_unchanged_fast(cp, vmid, p->base, p->size,
                                              &p->watch, &s->fast[i]) ||
               prospero_cp_mem_changed(cp, vmid, p->base, p->size, &p->watch,
                                       NULL) == 0;
        prospero_gpu_pending_bypass(false);
        if (!same || !top_bit_ready(bytes)) {
            return false;
        }
        region = copy_region(k, PVK_ASPECT_COLOR, 0);
        pvk_batch_end_pass();
        cmd = pvk_batch_begin();
        if (!cmd) {
            return false;
        }
        pvk_barrier(cmd, PVK_STAGE_ALL_GFX | PVK_STAGE_COMPUTE |
                         PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_COLOR_WRITE | PVK_ACCESS_DEPTH_WRITE |
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        g_pvk.cmd_image_to_buffer(cmd, s->color_img[i].img,
                                  VK_IMAGE_LAYOUT_GENERAL, g_top_bit.buf.buf,
                                  1, &region);
        pvk_barrier_transfer_to_compute(cmd);
        g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_top_bit.pipe);
        g_pvk.cmd_bind_sets(cmd, 1, g_top_bit.layout, 0, 1, &g_top_bit.set,
                            0, NULL);
        g_pvk.cmd_push_constants(cmd, g_top_bit.layout, 0x20 /* COMPUTE */, 0,
                                 sizeof(par), par);
        pvk_checkpoint(cmd, PVK_AT_TOP_BIT);
        g_pvk.cmd_dispatch(cmd, DIV_ROUND_UP(par[0], 64u), 1, 1);
        pvk_barrier_compute_to_transfer(cmd);
        g_pvk.cmd_buffer_to_image(cmd, g_top_bit.buf.buf, s->color_img[i].img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                    PVK_STAGE_ALL_GFX | PVK_STAGE_COMPUTE |
                    PVK_STAGE_TRANSFER,
                    PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_COLOR_READ | PVK_ACCESS_COLOR_WRITE |
                    PVK_ACCESS_DEPTH_READ | PVK_ACCESS_DEPTH_WRITE |
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        pvk_batch_leaves();
        /* What was stored of the target meanwhile is old again. */
        memset(s->current, 0, sizeof(s->current));
        s->stamp = ++g_rt_stamp;
        pvk_publish_pending();
        gpu_frame_mark("target-top-bit", base, bytes, add, 0);
        /* A lost device is found, and reported, by the next user of it. */
        pvk_batch_op_done(NULL, false);
        return true;
    }
    return false;
}

const PvkRtSlot *pvk_slot_checking;

bool pvk_draw_eager_pending(void)
{
    uint32_t i;

    for (i = 0; i < rt_slots(); i++) {
        const PvkRtSlot *s = &g_rt_cache[i];

        if (s->valid && s->pending && s->eager) {
            return true;
        }
    }
    return false;
}

/* Where each plane is in a queued copy. The bytes of all of them. */
static VkDeviceSize slot_copy_layout(const PvkRtSlot *s, VkDeviceSize color[8],
                                     VkDeviceSize *z, VkDeviceSize *stencil)
{
    const PvkFbKey *k = &s->key;
    VkDeviceSize pixels = (VkDeviceSize)k->width * k->height, n = 0;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        color[i] = n;
        if (k->color_mask & (1u << i)) {
            n += ROUND_UP(pixels * s->color[i].bpe, 256u);
        }
    }
    *z = n;
    n += k->z_base ? ROUND_UP(host_depth_bytes(k), 256u) : 0;
    *stencil = n;
    return n + (k->s_base ? ROUND_UP(pixels, 256u) : 0);
}

void pvk_draw_slot_copy(VkCommandBuffer cmd, PvkRtSlot *s, VkDeviceSize off)
{
    const PvkFbKey *k = &s->key;
    VkDeviceSize color[8], z, stencil;
    VkBufferImageCopy region;
    uint32_t i;

    slot_copy_layout(s, color, &z, &stencil);
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            region = copy_region(k, PVK_ASPECT_COLOR, off + color[i]);
            g_pvk.cmd_image_to_buffer(cmd, s->color_img[i].img,
                                      VK_IMAGE_LAYOUT_GENERAL,
                                      g_pvk.arena.buf, 1, &region);
        }
    }
    if (k->z_base) {
        region = copy_region(k, PVK_ASPECT_DEPTH, off + z);
        g_pvk.cmd_image_to_buffer(cmd, s->ds.img, VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.arena.buf, 1, &region);
    }
    if (k->s_base) {
        region = copy_region(k, PVK_ASPECT_STENCIL, off + stencil);
        g_pvk.cmd_image_to_buffer(cmd, s->ds.img, VK_IMAGE_LAYOUT_GENERAL,
                                  g_pvk.arena.buf, 1, &region);
    }
}

static bool rt_slot_sync(ProsperoGpuCp *cp, PvkRtSlot *s)
{
    return rt_slot_store(cp, s, false);
}

/* As rt_slot_sync() does, with the bytes already there. */
bool pvk_draw_slot_put(ProsperoGpuCp *cp, PvkRtSlot *s, const uint8_t *map,
                       bool done)
{
    const PvkFbKey *k = &s->key;
    uint8_t vmid = (uint8_t)k->vmid;
    unsigned long *written[10] = { NULL };
    const uint8_t *from[10];
    VkDeviceSize color[8], z, stencil;
    bool ok = done, partial = false;
    uint32_t i;

    s->storing = false;
    if (!done) {
        rt_slot_drop(s);
        return false;
    }
    slot_copy_layout(s, color, &z, &stencil);
    /* All of them first: planes may share a page, which a store writes. */
    for (i = 0; i < 10u; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;
        bool used = i < 8u ? (k->color_mask & (1u << i)) != 0
                           : (i == 8u ? k->z_base : k->s_base) != 0;
        int st = used ? plane_written(cp, vmid, p, &written[i]) : 0;

        partial |= st != 0;
        /* Below 0: unmapped, or something else by now. */
        from[i] = !used || st < 0 ? NULL
                  : map + (i < 8u ? color[i] : i == 8u ? z : stencil);
    }
    for (i = 0; i < 10u; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;

        if (from[i]) {
            ok &= prospero_surf_plane_store(cp, vmid, p, from[i]);
        }
        p->skip = NULL;
        p->skip_cleared = false;
    }
    for (i = 0; i < 10u; i++) {
        g_free(written[i]);
    }
    slot_invalidate_textures(s);
    if (partial || !ok) {
        rt_slot_drop(s);
    }
    return ok;
}

bool pvk_draw_store_eager(ProsperoGpuCp *cp, bool later)
{
    VkDeviceSize color[8], z, stencil;
    bool ok = true;
    uint32_t i;

    for (i = 0; i < rt_slots(); i++) {
        PvkRtSlot *s = &g_rt_cache[i];
        const PvkFbKey *k = &s->key;

        if (!s->valid || !s->pending || !s->eager) {
            continue;
        }
        if (later && s->nruns > 0 && !pvk_guest_on() &&
            pvk_cs_store_slot(cp, s, (uint8_t)k->vmid, s->run, s->nruns,
                              slot_copy_layout(s, color, &z, &stencil),
                              &s->pending, s->frame_owner, k->cb[0].base)) {
            /* Making room for it may have stored it instead. */
            s->storing = pvk_cs_slot_queued(s);
            continue;
        }
        ok &= rt_slot_store(cp, s, later);
    }
    return ok;
}

/* Can what the host GPU holds of a parked set be the newest there is? */
static bool slot_lazy_ok(const PvkRtSlot *s)
{
    const PvkFbKey *k = &s->key;
    uint32_t samples = depth_samples(k);
    uint32_t i;

    if (!rt_lazy_enabled() || s->nruns <= 0 || depth_converted(k) ||
        (samples != 1u && !((samples == 2u || samples == 4u) && pvk_guest_on())) ||
        (rt_small(k) && !rt_small_later(k))) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        const ProsperoSurfPlane *p = &s->color[i];

        if ((k->color_mask & (1u << i)) &&
            (!p->watch.epoch || (p->keys && !p->key_watch.epoch))) {
            return false;
        }
    }
    return (!k->z_base || s->depth.watch.epoch) &&
           (!k->s_base || s->stencil.watch.epoch);
}

/* The plane at exactly [base, base + bytes): 0-7 colour, 8 depth, 9 stencil. */
static ProsperoSurfPlane *slot_plane_at(PvkRtSlot *s, uint64_t base,
                                        uint64_t bytes, uint32_t *which)
{
    const PvkFbKey *k = &s->key;
    uint32_t i;

    for (i = 0; i < 10u; i++) {
        ProsperoSurfPlane *p = i < 8u ? &s->color[i]
                                      : i == 8u ? &s->depth : &s->stencil;

        if ((i < 8u ? (k->color_mask & (1u << i)) != 0
                    : (i == 8u ? k->z_base : k->s_base) != 0) &&
            p->base == base && p->size == bytes) {
            *which = i;
            return p;
        }
    }
    return NULL;
}

/*
 * A dispatch is about to fill [base, base + bytes) with clear keys: what the
 * targets hold whose keys all lie there is never seen again. RE3 clears two
 * so each frame, and storing them first took the CPU 12 ms (run 483). The
 * other planes of a set stay parked.
 */
static void rt_drop_cleared(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                            uint64_t bytes, uint32_t value)
{
    static PvkRtSlot runs;      /* only .run and .nruns are used */
    uint32_t n, i;

    if (!prospero_surf_keys_clear(value)) {
        return;
    }
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        PvkFbKey *k = &s->key;

        for (i = 0; i < 8u && s->valid && k->vmid == vmid; i++) {
            const ProsperoSurfPlane *p = &s->color[i];
            uint64_t keys;

            if (!(k->color_mask & (1u << i)) || !p->keys ||
                p->dcc_base < base) {
                continue;
            }
            keys = prospero_surf_plane_key_bytes(p);
            if (keys > bytes || p->dcc_base - base > bytes - keys) {
                continue;
            }
            if (s->storing) {
                rt_slot_stored(s);
                if (!s->valid || !(k->color_mask & (1u << i)) || !p->keys) {
                    continue;
                }
            }
            gpu_frame_mark("target-cleared", p->base, p->dcc_base, s->pending,
                           i);
            if (k->color_mask == (1u << i) && !k->z_base && !k->s_base) {
                rt_slot_drop(s);
            } else if (rt_runs_without(cp, s, i, &runs)) {
                rt_slot_remove(s, i, &runs);
            }
        }
    }
}

bool pvk_rt_fill(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                 uint64_t bytes, uint32_t value)
{
    static PvkRtSlot runs;      /* only .run and .nruns are used */
    static int on = -1;
    VkDeviceSize texels;
    VkBufferImageCopy region;
    VkCommandBuffer cmd;
    ProsperoSurfPlane *p = NULL;
    PvkRtSlot *s = NULL;
    uint32_t n, i = 0;
    int why = 1;
    bool same;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_RT_FILL"), "0") != 0;
    }
    if (!on || !g_pvk.ready) {
        return false;
    }
    rt_drop_cleared(cp, vmid, base, bytes, value);
    for (n = 0; n < rt_slots() && !p; n++) {
        s = &g_rt_cache[n];
        if (s->valid && s->key.vmid == vmid && slot_lazy_ok(s)) {
            p = slot_plane_at(s, base, bytes, &i);
        }
    }
    /* Queued dispatches, pending buffers and stored images are older now, but
     * they may hold more than this plane. */
    if (!p || !newer_ordered(cp, s, true) || !s->valid ||
        slot_plane_at(s, base, bytes, &i) != p) {
        why = p ? 2 : 1;
        goto no;
    }
    /* Its record of what memory holds has to be right: a store writes what
     * differs from it, and leaves pages alone that were written since. */
    prospero_gpu_pending_bypass(true);
    same = prospero_cp_mem_written(cp, vmid, p->base, p->size, &p->watch,
                                   NULL) == 0;
    prospero_gpu_pending_bypass(false);
    why = same ? 0 : 3;
    runs.nruns = 0;
    texels = (VkDeviceSize)s->key.width * s->key.height * p->bpe;
    if (i == 8u && p->bpe == 4u && !(f32(value) >= 0.0f && f32(value) <= 1.0f)) {
        why = 4;                        /* no depth the host can hold */
    }
    /* Another set may be newer than this one; its other planes stay. */
    for (n = 0; n < rt_slots(); n++) {
        const PvkRtSlot *o = &g_rt_cache[n];

        if (o != s && o->valid && o->pending &&
            pvk_runs_overlap(o->run, o->nruns, s->run, s->nruns)) {
            why = 5;
        }
    }
    if (!why && (!plane_runs_of(cp, vmid, p, &runs, -1) ||
                 !top_bit_ready(ROUND_UP(texels, 4u)))) {
        why = 6;
    }
    if (!why && !prospero_surf_plane_fill(p, value)) {
        why = 7;
    }
    if (why) {
        goto no;
    }
    region = copy_region(&s->key, i < 8u ? PVK_ASPECT_COLOR
                                  : i == 8u ? PVK_ASPECT_DEPTH
                                  : PVK_ASPECT_STENCIL, 0);
    pvk_batch_end_pass();
    cmd = pvk_batch_begin();
    if (!cmd) {
        why = 8;
        goto no;
    }
    pvk_barrier(cmd, PVK_STAGE_ALL_GFX | PVK_STAGE_COMPUTE |
                     PVK_STAGE_TRANSFER,
                PVK_STAGE_TRANSFER,
                PVK_ACCESS_COLOR_WRITE | PVK_ACCESS_DEPTH_WRITE |
                PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
    g_pvk.cmd_fill_buffer(cmd, g_top_bit.buf.buf, 0, ROUND_UP(texels, 4u),
                          value);
    pvk_barrier_transfer_to_transfer(cmd);
    g_pvk.cmd_buffer_to_image(cmd, g_top_bit.buf.buf,
                              i < 8u ? s->color_img[i].img : s->ds.img,
                              VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                PVK_STAGE_ALL_GFX | PVK_STAGE_COMPUTE |
                PVK_STAGE_TRANSFER,
                PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_COLOR_READ | PVK_ACCESS_COLOR_WRITE |
                PVK_ACCESS_DEPTH_READ | PVK_ACCESS_DEPTH_WRITE |
                PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
    pvk_batch_leaves();
    /* A set kept since memory had the same would now be taken for current. */
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *o = &g_rt_cache[n];

        if (o != s && o->valid &&
            (o->nruns <= 0 || pvk_runs_overlap(o->run, o->nruns, runs.run,
                                               runs.nruns))) {
            rt_slot_drop(o);
        }
    }
    memset(s->current, 0, sizeof(s->current));
    s->pending = true;
    s->eager = rt_eager(s);
    s->stamp = ++g_rt_stamp;
    s->write_seq = ++g_rt_stamp;
    pvk_publish_pending();
    gpu_frame_mark("target-fill", base, bytes, value, i);
    /* A lost device is found, and reported, by the next user of it. */
    pvk_batch_op_done(NULL, false);
    return true;
no:
    gpu_frame_mark("fill-stored", base, bytes, value, why);
    return false;
}

static bool rt_sync_all(ProsperoGpuCp *cp)
{
    bool ok = true;
    uint32_t i;

    for (i = 0; i < rt_slots(); i++) {
        ok &= rt_slot_sync(cp, &g_rt_cache[i]);
    }
    return ok;
}

/* The slot whose image is being shown: asking whether the guest wrote over it
 * must not store it, which is what showing the image avoids. */
static const PvkRtSlot *g_rt_shown;

bool pvk_draw_pending_hit(const ProsperoPhysRun *run, int n)
{
    uint32_t i;
    int j;

    for (i = 0; i < rt_slots(); i++) {
        const PvkRtSlot *s = &g_rt_cache[i];

        for (j = 0; s->valid && s->pending && j < s->nruns; j++) {
            if (!s->current[j] && pvk_runs_overlap(&s->run[j], 1, run, n)) {
                return true;
            }
        }
    }
    return false;
}

bool pvk_draw_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    ProsperoPhysRun r = { pa, len > UINT64_MAX - pa ? UINT64_MAX : pa + len };
    bool ok = true;
    uint32_t i;

    for (i = 0; i < rt_slots(); i++) {
        PvkRtSlot *s = &g_rt_cache[i];
        bool hit = false;
        int j;

        for (j = 0; s != g_rt_shown && s->valid && s->pending && !hit &&
             j < s->nruns; j++) {
            hit = !s->current[j] && pvk_runs_overlap(&s->run[j], 1, &r, 1);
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

int pvk_draw_scanout_image(ProsperoGpuCp *cp, const ProsperoScanoutReq *req,
                           uint32_t *dst)
{
    static struct {
        VkDevice dev;
        PvkImage out;
        PvkBuffer buf[2];
        VkCommandBuffer cmd[2];
        uint64_t val[2], stamp[2], pa[2];
        uint32_t w[2], h[2];
        int fmt[2];
        uint32_t next;
    } g_sc;
    VkDeviceSize bytes = (VkDeviceSize)req->out_w * req->out_h * 4u;
    PvkRtSlot *s = NULL;
    int64_t t = prospero_gpu_prof_now();
    int format, written;
    int ret = -1;
    uint32_t i, idx;

    if (!g_pvk.ready || !g_pvk.cmd_blit) {
        return -1;
    }
    for (i = 0; i < rt_slots(); i++) {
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
        return -1;
    }
    g_rt_shown = s;
    written = prospero_cp_mem_unchanged_fast(cp, (uint8_t)s->key.vmid,
                                             s->color[0].base,
                                             s->color[0].size,
                                             &s->color[0].watch,
                                             &s->fast[0])
              ? 0
              : prospero_cp_mem_written(cp, (uint8_t)s->key.vmid,
                                        s->color[0].base, s->color[0].size,
                                        &s->color[0].watch, NULL);
    if (!written && s->color[0].keys) {
        /* New DCC keys alone (a clear) change the picture too. */
        uint64_t kbytes = prospero_surf_plane_key_bytes(&s->color[0]);

        written = prospero_cp_mem_unchanged_fast(cp, (uint8_t)s->key.vmid,
                                                 s->color[0].dcc_base, kbytes,
                                                 &s->color[0].key_watch,
                                                 &s->key_fast[0])
                  ? 0
                  : prospero_cp_mem_written(cp, (uint8_t)s->key.vmid,
                                            s->color[0].dcc_base, kbytes,
                                            &s->color[0].key_watch, NULL);
    }
    g_rt_shown = NULL;
    if (written) {
        return -1;
    }
    if (g_sc.dev != g_pvk.dev) {
        VkCommandBufferAllocateInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_pvk.pool,
            .commandBufferCount = 2,
        };

        memset(&g_sc, 0, sizeof(g_sc));
        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           g_sc.cmd) != VK_SUCCESS) {
            return -1;
        }
        g_sc.dev = g_pvk.dev;
    }
    /* Same target stamp already blitted or in-flight: never block lane 8. */
    for (i = 0; i < 2u; i++) {
        if (g_sc.val[i] && g_sc.stamp[i] == s->stamp &&
            g_sc.pa[i] == req->pa && g_sc.w[i] == req->out_w &&
            g_sc.h[i] == req->out_h && g_sc.fmt[i] == format &&
            g_sc.buf[i].map) {
            if (pvk_timeline_now() >= g_sc.val[i]) {
                memcpy(dst, g_sc.buf[i].map, bytes);
                prospero_gpu_prof_add(PROSPERO_PROF_SCANOUT, t);
                return 1;
            }
            prospero_gpu_prof_add(PROSPERO_PROF_SCANOUT, t);
            return 0;
        }
    }
    idx = g_sc.next ^ 1u;
    if (g_sc.val[idx] && g_sc.val[idx] > pvk_timeline_now()) {
        prospero_gpu_prof_add(PROSPERO_PROF_SCANOUT, t);
        return 0;
    }
    if (!pvk_batch_flush()) {
        return -1;
    }
    if (pvk_host_buffer(&g_sc.buf[idx], bytes) &&
        pvk_image_create(&g_sc.out, req->out_w, req->out_h, 1, format,
                         PVK_USAGE_TRANSFER_SRC | PVK_USAGE_TRANSFER_DST |
                         PVK_USAGE_SAMPLED, PVK_ASPECT_COLOR, NULL)) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = 1u /* ONE_TIME_SUBMIT */,
        };
        VkImageBlit b = {
            .srcSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 },
                            { (int32_t)req->w, (int32_t)req->h, 1 } },
            .dstSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 },
                            { (int32_t)req->out_w, (int32_t)req->out_h, 1 } },
        };
        VkBufferImageCopy r = {
            .bufferOffset = 0,
            .imageSubresource = { PVK_ASPECT_COLOR, 0, 0, 1 },
            .imageExtent = { req->out_w, req->out_h, 1 },
        };
        VkCommandBuffer cmd = g_sc.cmd[idx];
        uint64_t val = 0;

        if (g_pvk.begin_command_buffer(cmd, &bi) == VK_SUCCESS) {
            pvk_barrier_gpu_only(cmd);
            pvk_image_prepare(cmd, &g_sc.out, PVK_ASPECT_COLOR);
            g_pvk.cmd_blit(cmd, s->color_img[0].img, VK_IMAGE_LAYOUT_GENERAL,
                           g_sc.out.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                           1 /* LINEAR */);
            pvk_barrier_transfer_to_transfer(cmd);
            g_pvk.cmd_image_to_buffer(cmd, g_sc.out.img,
                                      VK_IMAGE_LAYOUT_GENERAL,
                                      g_sc.buf[idx].buf, 1, &r);
            val = pvk_submit_beside(cmd);
        }
        if (val) {
            g_sc.val[idx] = val;
            g_sc.stamp[idx] = s->stamp;
            g_sc.pa[idx] = req->pa;
            g_sc.w[idx] = req->out_w;
            g_sc.h[idx] = req->out_h;
            g_sc.fmt[idx] = format;
            g_sc.next = idx;
            if (pvk_timeline_now() >= val) {
                memcpy(dst, g_sc.buf[idx].map, bytes);
                ret = 1;
            } else {
                ret = 0;
            }
        }
    }
    prospero_gpu_prof_add(PROSPERO_PROF_SCANOUT, t);
    return ret;
}

bool pvk_draw_settle(ProsperoGpuCp *cp)
{
    pvk_batch_end_pass();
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
    ok &= pvk_img_store_all(cp);
    return pvk_buf_store_all(cp, true) && ok;
}

void pvk_draw_discard(void)
{
    uint32_t i;

    pvk_redo_count = false;         /* nothing is drawn again */
    for (i = 0; i < rt_slots(); i++) {
        rt_slot_drop(&g_rt_cache[i]);
    }
    if (g_rt.resident) {
        release_residency();
    }
}

bool pvk_draw_checkpoint_writeback(ProsperoGpuCp *cp)
{
    bool ok = pvk_draw_writeback(cp, true);

    ok &= rt_sync_all(cp);
    ok &= pvk_img_store_all(cp);
    pvk_img_forget();
    return pvk_buf_store_all(cp, true) && ok;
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
        return fp ? PVK_FMT_RGBA16_SFLOAT : unorm ? PVK_FMT_RGBA16_UNORM :
               number == 1u ? PVK_FMT_RGBA16_SNORM : 0;
    case PS_FMT_32_32_32_32:
        return fp ? PVK_FMT_RGBA32_SFLOAT : 0;
    case PS_FMT_32:
        return fp ? PVK_FMT_R32_SFLOAT : 0;
    case PS_FMT_16_16:
        return fp ? PVK_FMT_RG16_SFLOAT : unorm ? PVK_FMT_RG16_UNORM :
               number == 1u ? PVK_FMT_RG16_SNORM : 0;
    case PS_FMT_16:
        return fp ? PVK_FMT_R16_SFLOAT : unorm ? PVK_FMT_R16_UNORM :
               number == 1u ? PVK_FMT_R16_SNORM : 0;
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
            ranges_overlap(p->dcc_base, prospero_surf_plane_key_bytes(p), start,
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

/* Guest pages that the stage is given a copy of */
static bool stage_pages_overlap(const PvkStage *s,
                                const ProsperoSurfPlane *color[8],
                                const ProsperoSurfPlane *z,
                                const ProsperoSurfPlane *st)
{
    for (uint32_t i = 0; i < s->spv.nbuffers; i++) {
        const GArray *page = s->buf[i].pages;

        for (uint32_t k = 0; page && k < page->len; k++) {
            if (set_overlaps(color, z, st,
                             (uint64_t)g_array_index(page, uint32_t, k) << 12,
                             4096u)) {
                return true;
            }
        }
    }
    return false;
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
    return stage_pages_overlap(s, color, z, st);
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
static const char *target_image_why(const ProsperoImage *img,
                                    const PvkFbKey *k, uint32_t i,
                                    const ProsperoSurfPlane *p,
                                    const PvkImage *host, uint8_t swz[4])
{
    RdnaFormat f;
    uint8_t chan[4];
    uint32_t sw, pbx, j;

    if (!rt_views_enabled() || !img->base || !(k->color_mask & (1u << i))) {
        return "no target";
    }
    if (img->bc || img->samples_log2 || img->type != 9u || img->base_array) {
        return "image type";
    }
    /* A mip chain may place level zero after the tail. */
    if (img->base_level || img->levels != 1u) {
        return "levels";
    }
    if (img->width != k->width || img->height != k->height) {
        return "extent";
    }
    if (p->pbx != img->pipe_bank_xor || p->pitch != img->pitch) {
        return "pitch or pipe bank xor";
    }
    if (!host->img || !(host->usage & PVK_USAGE_SAMPLED)) {
        return "host image";
    }
    if (!prospero_surf_cb_layout(&k->cb[i], &f, chan, &sw, &pbx) ||
        sw != img->sw_mode) {
        return "swizzle";
    }
    if (f.bytes != img->fmt.bytes || f.ncomp != img->fmt.ncomp ||
        f.num != img->fmt.num ||
        memcmp(f.bits, img->fmt.bits, sizeof(f.bits))) {
        return "format";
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
    return NULL;
}

/* The same for the depth plane of a set, sampled as its one component. */
static const char *depth_image_why(const ProsperoImage *img,
                                   const PvkFbKey *k,
                                   const ProsperoSurfPlane *p,
                                   const PvkImage *host, uint8_t swz[4])
{
    bool z16 = (k->z_info & 3u) == 1u;
    uint32_t j;

    if (!rt_views_enabled() || !img->base || !k->z_base) {
        return "no depth";
    }
    if (depth_samples(k) != 1u) {
        return "samples";
    }
    if (img->bc || img->samples_log2 || img->type != 9u || img->base_array) {
        return "image type";
    }
    if (img->base_level || img->levels != 1u) {
        return "levels";
    }
    if (img->width != k->width || img->height != k->height) {
        return "extent";
    }
    if (p->pbx != img->pipe_bank_xor || p->pitch != img->pitch ||
        p->sw_mode != img->sw_mode) {
        return "layout";
    }
    if (!host->img || !(host->usage & PVK_USAGE_SAMPLED) ||
        depth_converted(k)) {
        return "host image";
    }
    if (img->fmt.ncomp != 1u || img->fmt.bytes != (z16 ? 2u : 4u) ||
        img->fmt.num != (z16 ? RDNA_NUM_UNORM : RDNA_NUM_FLOAT)) {
        return "format";
    }
    for (j = 0; j < 4u; j++) {
        uint8_t sel = img->dst_sel[j] & 7u;

        swz[j] = sel == 4u ? 3u : sel == 1u || sel == 7u ? 2u : 1u;
    }
    return NULL;
}

static bool rt_image_match(const ProsperoImage *img, uint32_t *idx,
                           uint8_t swz[4])
{
    ProsperoImage one;
    uint32_t i;

    /* A pass that blurs or shrinks reads one level of a chain as targets. */
    if (prospero_surf_image_one_level(img, &one)) {
        img = &one;
    }
    for (i = 0; g_rt.resident && i < 8u; i++) {
        if ((g_rt.key.color_mask & (1u << i)) &&
            g_rt.color[i].plane.base == img->base) {
            *idx = i;
            return !target_image_why(img, &g_rt.key, i, &g_rt.color[i].plane,
                                     &g_rt.color[i].image, swz);
        }
    }
    if (g_rt.resident && g_rt.key.z_base && g_rt.depth.base == img->base) {
        *idx = RT_DEPTH;
        return !depth_image_why(img, &g_rt.key, &g_rt.depth, &g_rt.ds, swz);
    }
    return false;
}

static VkImageView aspect_view(PvkImage *image, const uint8_t swz[4],
                               uint32_t aspect, bool *owned)
{
    VkImageView view = pvk_image_view_for(image, swz, aspect, owned);

    if (view) {
        prospero_gpu_prof_add(PROSPERO_PROF_RT_VIEW, prospero_gpu_prof_now());
    }
    return view;
}

static VkImageView target_view(PvkImage *image, const uint8_t swz[4],
                               bool *owned)
{
    return aspect_view(image, swz, PVK_ASPECT_COLOR, owned);
}

/* The set being drawn to while its stages are bound: never sampled as such. */
static const PvkFbKey *g_bind_target;

/*
 * perf-max: a sampled image that is exactly a parked colour target reads the
 * host image. The image's own translation must lead to the memory the target
 * was loaded from (any VMID), unwritten since: then its newest contents are
 * the host image, pending or not.
 */
/* Why the last image looked up in pvk_draw_slot_view was not read there. */
static struct {
    uint64_t base;
    const char *why;
    uint32_t slots;             /* sets that hold a target at this address */
    uint32_t width, height, info;
} g_slot_miss;

/* An image is uploaded: say once per address and reason why no target served. */
void pvk_draw_log_slot_miss(const ProsperoImage *img)
{
    static struct { uint64_t base; const char *why; } seen[64];
    static uint32_t nseen;
    uint32_t i;

    if (g_slot_miss.base == img->base && !g_slot_miss.slots &&
        img->compressed && img->height >= 1080u) {
        g_slot_miss.why = "none kept";
    }
    if (g_slot_miss.base != img->base || !g_slot_miss.why ||
        nseen == ARRAY_SIZE(seen)) {
        return;
    }
    for (i = 0; i < nseen; i++) {
        if (seen[i].base == img->base && seen[i].why == g_slot_miss.why) {
            return;
        }
    }
    seen[nseen].base = img->base;
    seen[nseen++].why = g_slot_miss.why;
    qemu_log_mask(LOG_UNIMP, "prospero-vk: texture 0x%" PRIx64 " %ux%u fmt=%u "
                  "uploaded although a target is kept: %s (sets=%u target "
                  "%ux%u info=0x%x)\n", img->base, img->width, img->height,
                  img->format, g_slot_miss.why, g_slot_miss.slots,
                  g_slot_miss.width, g_slot_miss.height, g_slot_miss.info);
}

VkImageView pvk_draw_slot_view(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, bool *owned)
{
    ProsperoImage one;
    uint32_t i, n;
    uint8_t vm = vmid & 15u;

    *owned = false;
    if (img->levels == 1u && !gpu_frame_tracing() &&
        (!g_rt_slot_plane_n ||
         (g_rt_slot_vmid_cnt[vm] == g_rt_slot_plane_n &&
          !rt_slot_ht_has(vm, img->base)))) {
        return 0;
    }
    memset(&g_slot_miss, 0, sizeof(g_slot_miss));
    g_slot_miss.base = img->base;
    if (prospero_surf_image_one_level(img, &one)) {
        img = &one;
    }
    if (!g_rt_slot_plane_n ||
        (g_rt_slot_vmid_cnt[vm] == g_rt_slot_plane_n &&
         !rt_slot_ht_has(vm, img->base))) {
        return 0;
    }

    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];

        if (!s->valid) {
            continue;
        }
        for (i = 0; i <= RT_DEPTH; i++) {
            bool z = i == RT_DEPTH;           /* the depth plane comes last */
            ProsperoSurfPlane *p = z ? &s->depth : &s->color[i];
            PvkImage *host = z ? &s->ds : &s->color_img[i];
            ProsperoMemWatch now = { 0 };
            uint8_t swz[4];
            const char *why;
            /* Another VMID may map the memory at another address. */
            bool same, here = p->base == img->base;

            if (z ? !s->key.z_base : !(s->key.color_mask & (1u << i))) {
                continue;
            }
            if (s->key.vmid == vmid && !here) {
                continue;
            }
            why = g_bind_target && !memcmp(&s->key, g_bind_target,
                                           sizeof(s->key)) ? "being drawn to"
                  : !p->watch.epoch ? "memory not watched"
                  : z ? depth_image_why(img, &s->key, p, host, swz)
                  : target_image_why(img, &s->key, i, p, host, swz);
            /* SAMPLED_IMAGE_FILTER_LINEAR */
            if (!why && !pvk_format_has(host->format, 0x1u | 0x1000u)) {
                why = "no linear filter";
            }
            if (here) {
                g_slot_miss.slots++;
                g_slot_miss.width = s->key.width;
                g_slot_miss.height = s->key.height;
                g_slot_miss.info = z ? s->key.z_info : s->key.cb[i].info;
                g_slot_miss.why = why;
            }
            if (why) {
                continue;
            }
            /*
             * The check below does not fetch pending copies; a pending buffer
             * or stored image over this memory is newer than the target.
             */
            pvk_slot_checking = s;      /* its own copy may stay queued */
            same = pvk_cs_order_runs(s->run, s->nruns);
            pvk_slot_checking = NULL;
            if (!same || !newer_ordered(cp, s, true)) {
                break;
            }
            prospero_gpu_pending_bypass(true);
            if (s->key.vmid == vmid) {
                same = prospero_cp_mem_unchanged_fast(cp, vmid, p->base,
                                                      p->size, &p->watch,
                                                      &s->fast[i]) &&
                       (!p->keys ||
                        prospero_cp_mem_unchanged_fast(
                            cp, vmid, p->dcc_base,
                            prospero_surf_plane_key_bytes(p),
                            &p->key_watch, &s->key_fast[i]));
            } else {
                same = prospero_cp_mem_watch(cp, vmid, img->base, p->size,
                                             &now, NULL) &&
                       now.map == p->watch.map && now.epoch == p->watch.epoch &&
                       (!p->keys ||
                        prospero_cp_mem_unchanged(
                            cp, (uint8_t)s->key.vmid, p->dcc_base,
                            prospero_surf_plane_key_bytes(p), &p->key_watch));
            }
            prospero_gpu_pending_bypass(false);
            if (same) {
                s->stamp = ++g_rt_stamp;
                if (!z && !s->sampled_this_write && s->key.color_mask == 1u &&
                    !s->key.z_base && !s->key.s_base &&
                    s->color[0].sw_mode && rt_small(&s->key)) {
                    s->sampled_this_write = true;
                    rt_sampled_note((uint8_t)s->key.vmid, p->base);
                }
                return aspect_view(host, swz, z ? PVK_ASPECT_DEPTH
                                                : PVK_ASPECT_COLOR, owned);
            }
            if (here) {
                g_slot_miss.why =
                    now.map != p->watch.map ? "memory remapped"
                    : now.epoch != p->watch.epoch ? "memory written"
                    : "compression keys written";
            }
        }
    }
    return 0;
}

static bool rt_slot_plane_hits(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint32_t n, uint32_t i)
{
    PvkRtSlot *s = &g_rt_cache[n];
    bool z = i == RT_DEPTH;
    ProsperoSurfPlane *p = z ? &s->depth : &s->color[i];
    const PvkImage *host = z ? &s->ds : &s->color_img[i];
    ProsperoMemWatch now = { 0 };
    uint8_t swz[4];
    const char *why;
    bool same;

    if (!s->valid ||
        (g_bind_target && !memcmp(&s->key, g_bind_target, sizeof(s->key)))) {
        return false;
    }
    why = !p->watch.epoch ? "memory not watched"
          : z ? depth_image_why(img, &s->key, p, host, swz)
          : target_image_why(img, &s->key, i, p, host, swz);
    if (why || !pvk_format_has(host->format, 0x1u | 0x1000u)) {
        return false;
    }
    prospero_gpu_pending_bypass(true);
    if (s->key.vmid == vmid) {
        same = prospero_cp_mem_unchanged_fast(cp, vmid, p->base,
                                              p->size, &p->watch,
                                              &s->fast[i]) &&
               (!p->keys ||
                prospero_cp_mem_unchanged_fast(
                    cp, vmid, p->dcc_base,
                    prospero_surf_plane_key_bytes(p),
                    &p->key_watch, &s->key_fast[i]));
    } else {
        same = prospero_cp_mem_watch(cp, vmid, img->base, p->size,
                                     &now, NULL) &&
               now.map == p->watch.map && now.epoch == p->watch.epoch &&
               (!p->keys ||
                prospero_cp_mem_unchanged(
                    cp, (uint8_t)s->key.vmid, p->dcc_base,
                    prospero_surf_plane_key_bytes(p), &p->key_watch));
    }
    prospero_gpu_pending_bypass(false);
    return same;
}

bool pvk_draw_slot_hits(ProsperoGpuCp *cp, uint8_t vmid,
                        const ProsperoImage *img)
{
    ProsperoImage one;
    uint32_t pos, k;
    uint8_t vm = vmid & 15u;

    if (prospero_surf_image_one_level(img, &one)) {
        img = &one;
    }
    if (!g_rt_slot_plane_n) {
        return false;
    }
    /* Exact O(1) lookup for same-VMID planes. */
    pos = rt_slot_ht_pos(vm, img->base);
    for (; g_rt_slot_ht[pos] != 0xffffu;
         pos = (pos + 1u) & (PVK_RT_SLOT_HT - 1u)) {
        const PvkRtSlotPlaneRef *r = &g_rt_slot_planes[g_rt_slot_ht[pos]];

        if (r->vmid == vm && r->base == img->base &&
            rt_slot_plane_hits(cp, vmid, img, r->slot, r->plane)) {
            return true;
        }
    }
    /* Only scan cross-VMID planes if another VMID owns cached slots. */
    if (g_rt_slot_vmid_cnt[vm] < g_rt_slot_plane_n) {
        for (k = 0; k < g_rt_slot_plane_n; k++) {
            const PvkRtSlotPlaneRef *r = &g_rt_slot_planes[k];

            if (r->vmid != vm && r->width == img->width &&
                r->height == img->height &&
                rt_slot_plane_hits(cp, vmid, img, r->slot, r->plane)) {
                return true;
            }
        }
    }
    return false;
}

static bool rt_slot_plane_slice_copy(ProsperoGpuCp *cp, uint8_t vmid,
                                     VkCommandBuffer cmd, VkImage dst_img,
                                     uint32_t dst_mip, uint32_t dst_layer,
                                     int dst_fmt, const ProsperoImage *one,
                                     uint64_t va, uint32_t n, uint32_t i,
                                     uint64_t *seq_io, bool *copied_out)
{
    PvkRtSlot *s = &g_rt_cache[n];
    bool z = i == RT_DEPTH;
    ProsperoSurfPlane *p = z ? &s->depth : &s->color[i];
    PvkImage *host = z ? &s->ds : &s->color_img[i];
    ProsperoMemWatch now = { 0 };
    uint8_t swz[4];
    const char *why;
    bool same;

    if (!s->valid || !p->watch.epoch ||
        (g_bind_target && !memcmp(&s->key, g_bind_target, sizeof(s->key)))) {
        return false;
    }
    if (z) {
        bool z16 = (s->key.z_info & 3u) == 1u;
        int want_fmt = z16 ? PVK_FMT_R16_UNORM : PVK_FMT_R32_SFLOAT;

        if (dst_fmt && dst_fmt != want_fmt) {
            return false;
        }
        why = depth_image_why(one, &s->key, p, host, swz);
    } else {
        RdnaFormat cf;
        uint8_t chan[4];
        uint32_t csw, cpbx, cj;

        if (dst_fmt && host->format != dst_fmt) {
            return false;
        }
        why = target_image_why(one, &s->key, i, p, host, swz);
        if (!why &&
            (!prospero_surf_cb_layout(&s->key.cb[i], &cf, chan, &csw,
                                      &cpbx))) {
            why = "layout";
        }
        for (cj = 0; !why && cj < cf.ncomp; cj++) {
            if (chan[cj] != cj) {
                why = "swizzle";
            }
        }
    }
    if (why) {
        return false;
    }
    pvk_slot_checking = s;
    same = pvk_cs_order_runs(s->run, s->nruns);
    pvk_slot_checking = NULL;
    if (!same || !newer_ordered(cp, s, true)) {
        return false;
    }
    prospero_gpu_pending_bypass(true);
    if (s->key.vmid == vmid) {
        same = prospero_cp_mem_unchanged_fast(cp, vmid, p->base,
                                              p->size, &p->watch,
                                              &s->fast[i]) &&
               (!p->keys ||
                prospero_cp_mem_unchanged_fast(
                    cp, vmid, p->dcc_base,
                    prospero_surf_plane_key_bytes(p),
                    &p->key_watch, &s->key_fast[i]));
    } else {
        same = prospero_cp_mem_watch(cp, vmid, va, p->size, &now,
                                     NULL) &&
               now.map == p->watch.map && now.epoch == p->watch.epoch &&
               (!p->keys ||
                prospero_cp_mem_unchanged(
                    cp, (uint8_t)s->key.vmid, p->dcc_base,
                    prospero_surf_plane_key_bytes(p), &p->key_watch));
    }
    prospero_gpu_pending_bypass(false);
    if (!same) {
        return false;
    }
    s->stamp = ++g_rt_stamp;
    if (seq_io && *seq_io && *seq_io == s->write_seq) {
        return true;
    }
    if (!cmd) {
        if (copied_out) {
            *copied_out = true;
        }
        return true;
    }
    {
        VkDeviceSize bytes = (VkDeviceSize)s->key.width *
                             s->key.height * p->bpe;
        VkBufferImageCopy src_r = copy_region(
            &s->key, z ? PVK_ASPECT_DEPTH : PVK_ASPECT_COLOR, 0);
        VkBufferImageCopy dst_r = {
            .imageSubresource = { PVK_ASPECT_COLOR, dst_mip,
                                  dst_layer, 1 },
            .imageExtent = { s->key.width, s->key.height, 1 },
        };

        if (!top_bit_ready(ROUND_UP(bytes, 4u))) {
            return false;
        }
        pvk_barrier_gpu_only(cmd);
        g_pvk.cmd_image_to_buffer(cmd, host->img,
                                  VK_IMAGE_LAYOUT_GENERAL,
                                  g_top_bit.buf.buf, 1, &src_r);
        pvk_barrier_transfer_to_transfer(cmd);
        g_pvk.cmd_buffer_to_image(cmd, g_top_bit.buf.buf, dst_img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &dst_r);
        pvk_barrier_gpu_only(cmd);
        if (seq_io) {
            *seq_io = s->write_seq;
        }
        if (copied_out) {
            *copied_out = true;
        }
        gpu_frame_mark("rt-slice-copy", va, dst_layer, s->key.width,
                       s->key.height);
        return true;
    }
}

bool pvk_draw_slot_slice_copy(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, VkImage dst_img,
                              uint32_t dst_mip, uint32_t dst_layer,
                              int dst_fmt, const ProsperoImage *img,
                              uint32_t slice_idx, uint64_t *seq_io,
                              bool *copied_out)
{
    ProsperoImage one;
    uint64_t va = 0, len = 0;
    uint32_t pos, k;
    uint8_t vm = vmid & 15u;

    if (copied_out) {
        *copied_out = false;
    }
    if (!rt_views_enabled() || !g_rt_slot_plane_n ||
        !prospero_surf_image_slice_range(img, slice_idx, &va, &len) || !va) {
        return false;
    }
    one = *img;
    one.base = va;
    one.type = 9u;
    one.levels = 1u;
    one.base_level = 0;
    one.last_level = 0;
    one.base_array = 0;
    one.depth = 1u;
    /* Exact O(1) lookup for same-VMID planes. */
    pos = rt_slot_ht_pos(vm, va);
    for (; g_rt_slot_ht[pos] != 0xffffu;
         pos = (pos + 1u) & (PVK_RT_SLOT_HT - 1u)) {
        const PvkRtSlotPlaneRef *r = &g_rt_slot_planes[g_rt_slot_ht[pos]];

        if (r->vmid == vm && r->base == va &&
            rt_slot_plane_slice_copy(cp, vmid, cmd, dst_img, dst_mip,
                                     dst_layer, dst_fmt, &one, va,
                                     r->slot, r->plane, seq_io, copied_out)) {
            return true;
        }
    }
    /* Cross-VMID scan only when another VMID holds cached slots of same dims. */
    if (g_rt_slot_vmid_cnt[vm] < g_rt_slot_plane_n) {
        for (k = 0; k < g_rt_slot_plane_n; k++) {
            const PvkRtSlotPlaneRef *r = &g_rt_slot_planes[k];

            if (r->vmid != vm && r->width == one.width &&
                r->height == one.height &&
                rt_slot_plane_slice_copy(cp, vmid, cmd, dst_img, dst_mip,
                                         dst_layer, dst_fmt, &one, va,
                                         r->slot, r->plane, seq_io,
                                         copied_out)) {
                return true;
            }
        }
    }
    return false;
}

bool pvk_draw_slot_array_any(ProsperoGpuCp *cp, uint8_t vmid,
                             const ProsperoImage *img, uint32_t slices)
{
    uint32_t z;

    if (!rt_views_enabled() || !g_rt_slot_vmid_mask || slices > 64u) {
        return false;
    }
    for (z = 0; z < slices; z++) {
        if (pvk_draw_slot_slice_copy(cp, vmid, 0, 0, 0, z, 0, img,
                                     img->base_array + z, NULL, NULL)) {
            return true;
        }
    }
    return false;
}

bool pvk_draw_resident_hits(const ProsperoImage *img)
{
    uint8_t swz[4];
    uint32_t i;

    return rt_image_match(img, &i, swz);
}

/*
 * A view of resident colour target for a sampled image (rt_image_match), or
 * 0. *matched tells whether the image is such a target (then 0 means the
 * view could not be created and guest memory is stale). When *owned is true,
 * the caller destroys the view once the work using it has completed.
 */
VkImageView pvk_draw_resident_view(const ProsperoImage *img, bool *matched,
                                   bool *owned)
{
    uint8_t swz[4];
    uint32_t i;

    *owned = false;
    *matched = rt_image_match(img, &i, swz);
    if (!*matched) {
        return 0;
    }
    if (i == RT_DEPTH) {
        return aspect_view(&g_rt.ds, swz, PVK_ASPECT_DEPTH, owned);
    }
    return target_view(&g_rt.color[i].image, swz, owned);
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
            (s->image[i].kind != RDNA_VIEW_2D ||
             !rt_image_match(&s->image[i].img, &idx, swz))) {
            return true;
        }
    }
    for (i = 0; i < s->spv.nnodes; i++) {
        if (s->node_addr[i] &&
            set_overlaps(color, z, st, s->node_addr[i], 4)) {
            return true;
        }
    }
    return stage_pages_overlap(s, color, z, st);
}

bool pvk_draw_bound(uint8_t vmid, uint64_t va, uint64_t len)
{
    const ProsperoSurfPlane *color[8] = { NULL };
    uint32_t i;

    if (!g_rt.resident) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if (g_rt.key.color_mask & (1u << i)) {
            color[i] = &g_rt.color[i].plane;
        }
    }
    return g_rt.key.vmid != vmid ||
           set_overlaps(color, g_rt.key.z_base ? &g_rt.depth : NULL,
                        g_rt.key.s_base ? &g_rt.stencil : NULL, va, len);
}

/*
 * How well a set of targets on the host GPU serves for the depth of `k`:
 * 0 not at all, 1 kept, 2 newer than memory, 3 in use.
 */
static uint32_t depth_held(const PvkFbKey *k)
{
    uint32_t i, best = 0;

    for (i = 0; i <= rt_slots(); i++) {
        bool used = i == rt_slots();
        const PvkFbKey *o = used ? &g_rt.key : &g_rt_cache[i].key;

        if ((used ? g_rt.resident : g_rt_cache[i].valid) &&
            o->z_format == k->z_format && o->z_base == k->z_base &&
            o->s_base == k->s_base && o->z_info == k->z_info &&
            o->s_info == k->s_info && o->size_xy == k->size_xy &&
            o->vmid == k->vmid && o->width == k->width &&
            o->height == k->height) {
            best = MAX(best, used ? 3u : g_rt_cache[i].pending ? 2u : 1u);
        }
    }
    return best;
}

/*
 * perf-max: a draw that tests depth alone, with a stencil surface bound but
 * unused. Host depth with and without stencil are different images: RE3's
 * depth went through guest memory twice a frame between them, for 47 ms and
 * more. If the newest depth is held with that stencil, the draw takes both.
 * PROSPERO_VK_RT_STENCIL=0 turns this off.
 */
static void keep_stencil(const CpPipelineState *st, PvkFbKey *k)
{
    static int on = -1;
    PvkFbKey both = *k;
    uint32_t held;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_RT_STENCIL");
        on = !(e && e[0] == '0');
    }
    if (!on || !k->z_base || k->s_base || !(st->db_stencil_info & 1u) ||
        ((k->z_info >> 2) & 3u) || !st->db_stencil_read_base ||
        st->db_stencil_read_base != st->db_stencil_write_base) {
        return;
    }
    both.s_base = st->db_stencil_read_base;
    both.z_format = PVK_FMT_D32_S8;
    held = depth_held(&both);
    if (held && held >= depth_held(k)) {
        *k = both;
    }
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
        uint32_t log2 = (st->db_z_info >> 2) & 3u;

        /* 2 or 4 samples, alone: their positions are Vulkan's standard ones. */
        if (log2 && (k->color_mask || k->s_base || log2 > 2u ||
                     !prospero_surf_samples_adjoin(zfmt == 1u ? 2u : 4u,
                                                   (st->db_z_info >> 4) & 0x1fu,
                                                   log2))) {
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
    keep_stencil(st, k);

    /* Fast path: when matching the currently resident target set, layouts and
     * alias checks were already validated on load and d->color/depth/stencil
     * are not read (except check_stage_writes which reads g_rt directly). */
    if (g_rt.resident && !memcmp(&g_rt.key, k, sizeof(*k))) {
        return NULL;
    }

    d->planes_used = true;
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
                                        (zfmt == 1u ? 2u : 4u) *
                                        depth_samples(k),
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
        0, 1, 2, 2, 2, 3, 4, 5, 6, 7, -1, -1, -1, -1, -1, -1,
    };
    uint32_t amd[3] = { ops & 0xfu, (ops >> 4) & 0xfu, (ops >> 8) & 0xfu };
    uint32_t ref = refmask & 0xffu, write = (refmask >> 16) & 0xffu;
    /* The bits of the reference the comparison looks at (not NEVER, ALWAYS). */
    uint32_t fixed = func == 0u || func == 7u ? 0 : (refmask >> 8) & 0xffu;
    int vk[3];
    uint32_t i;

    /*
     * ONES, REPLACE_TEST and REPLACE_OP write 0xff, the reference and
     * STENCILOPVAL; Vulkan has one REPLACE, by the reference. Bits that are
     * written but not compared can be changed to suit.
     */
    for (i = 0; i < 3u; i++) {
        uint32_t value = amd[i] == 2u ? 0xffu
                         : amd[i] == 3u ? refmask & 0xffu : refmask >> 24;

        if (amd[i] < 2u || amd[i] > 4u) {
            continue;
        }
        if ((ref ^ value) & write & fixed) {
            return false;
        }
        ref = (ref & ~write) | (value & write);
        fixed |= write;
    }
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
    out->reference = ref;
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
    if (!d->fb.s_base || !((dc & BIT(0)) || s_clear)) {
        return NULL;            /* none, or only there: keep_stencil() */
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
                                 PvkStage *out, const uint32_t *user,
                                 uint64_t pick_key)
{
    RdnaSpirvOptions o = *opt;
    const char *why = pvk_stage_compile_cached(cp, vmid, addr, &o, out);

    if (why) {
        return why;
    }
    out->pick_key = pick_key;
    why = pvk_stage_resolve(cp, vmid, out, user, CP_GFX_USER_DATA);
    if (pvk_stage_uint_variant(out, why, &o)) {
        pvk_stage_release(out);
        why = pvk_stage_compile_cached(cp, vmid, addr, &o, out);
        if (!why) {
            why = pvk_stage_resolve(cp, vmid, out, user, CP_GFX_USER_DATA);
        }
    }
    return why;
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
    if (d->indirect && g_pvk.has_draw_params) {
        const ProsperoDrawIndirect *req = d->indirect;
        uint32_t vs_base = vstage.ngg ? 0x2c8cu : 0x2c4cu;
        uint32_t vs_nuser = ((vstage.rsrc2 >> 1) & 0x1fu) |
                            (((vstage.rsrc2 >> 27) & 1u) << 5);
        uint32_t vtx_u = 0, inst_u = 0, draw_u = 0;
        uint32_t off;

        vs_nuser = MIN(vs_nuser, (uint32_t)RDNA_SPIRV_MAX_USER);
        off = req->vtx_loc & 0xffffu;
        if (off && 0x2c00u + off >= vs_base &&
            0x2c00u + off < vs_base + vs_nuser) {
            vtx_u = (0x2c00u + off - vs_base) + 1u;
        }
        off = req->inst_loc & 0xffffu;
        if (off && 0x2c00u + off >= vs_base &&
            0x2c00u + off < vs_base + vs_nuser) {
            inst_u = (0x2c00u + off - vs_base) + 1u;
        }
        off = req->draw_loc & 0xffffu;
        if (off && 0x2c00u + off >= vs_base &&
            0x2c00u + off < vs_base + vs_nuser) {
            draw_u = (0x2c00u + off - vs_base) + 1u;
        }
        opt.host_views |= RDNA_HOST_DRAW_PARAMS;
        opt.ps_input_addr = vtx_u | (inst_u << 8) | (draw_u << 16);
    }
    why = compile_stage(cp, vmid, vstage.pgm_addr, &opt, &d->vs,
                        vstage.user_data, d->pick_key);
    if (why) {
        return why;
    }
    if (prospero_cp_ps_addr(st)) {
        opt.host_views = 0;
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
                            st->ps_user_data, d->pick_key);
        if (why) {
            return why;
        }
        d->has_ps = true;
        /*
         * The host tests before such a shader. The guest does too, unless
         * DB_SHADER_CONTROL has an export for a test, or Z_ORDER LATE_Z
         * without DEPTH_BEFORE_SHADER.
         */
        if (d->ps.spv.early_tests && (st->db_depth_control & 3u) &&
            ((st->db_shader_control & 0x107u) ||
             !(st->db_shader_control & (3u << 4 | 1u << 12)))) {
            static char why_late[80];

            snprintf(why_late, sizeof(why_late), "pixel shader stores with "
                     "late tests (control=0x%x)", st->db_shader_control);
            return why_late;
        }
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

/*
 * The same primitives without restart indices. Lists drop the incomplete
 * primitive before each one. Strips are joined by triangles of no area, so
 * that every strip begins at an even place and keeps its winding.
 */
static uint32_t *join_restarts(const uint32_t *ids, uint32_t *count,
                               uint32_t prim, uint32_t restart)
{
    uint32_t unit = prim == 19u ? 4u : 3u;
    uint32_t *out;
    uint32_t from, to, k, n = 0;

    if (prim == 5u) {
        return NULL;
    }
    out = g_new(uint32_t, (size_t)*count * 2u + 1u);
    for (from = 0; from < *count; from = to + 1u) {
        for (to = from; to < *count && ids[to] != restart; to++) {
        }
        k = to - from;
        if (prim != 6u) {
            k -= k % unit;
        } else if (k < 3u) {
            continue;
        } else if (n) {
            uint32_t last = out[n - 1u];

            if (n & 1u) {
                out[n++] = last;
            }
            out[n++] = last;
            out[n++] = ids[from];
        }
        memcpy(out + n, ids + from, k * sizeof(*ids));
        n += k;
    }
    *count = n;
    return out;
}

static const char *build_indices(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpPipelineState *st, PvkDraw *d,
                                 uint32_t prim, uint32_t count,
                                 bool has_index_buf, uint64_t addr)
{
    uint32_t size = prospero_cp_index_size(st);
    g_autofree uint8_t *raw = NULL;
    g_autofree uint32_t *ids = NULL;
    uint32_t i, n = 0, restart;
    bool has_restart;

    d->non_indexed = false;
    d->idx_u16 = false;
    d->idx_direct = false;
    /* Fast path 1: non-indexed non-quad draw -> vkCmdDraw directly. */
    if (!has_index_buf && prim != 19u && !prospero_capturing(vmid)) {
        d->non_indexed = true;
        d->nindices = count;
        return NULL;
    }
    has_restart = has_index_buf && prospero_cp_restart_index(st, &restart);
    /* Fast path 1b: direct guest-RAM -> arena read without heap bounce/memcpy. */
    if (has_index_buf && (size == 2u || size == 4u) && prim != 19u &&
        !has_restart && !prospero_capturing(vmid) && count > 3u &&
        prospero_cp_mem_no_pending(cp, vmid, addr, (uint64_t)count * size)) {
        d->idx_direct = true;
        d->idx_u16 = (size == 2u);
        d->nindices = count;
        d->index_start = addr;
        d->index_bytes = (uint64_t)count * size;
        return NULL;
    }
    /* Fast path 2: 16-bit indexed draw without restart indices -> UINT16. */
    if (has_index_buf && size == 2u && prim != 19u &&
        !prospero_capturing(vmid)) {
        uint16_t *u16 = g_malloc((size_t)count * 2u);

        if (!prospero_cp_mem_rw(cp, vmid, addr, u16, count * 2u, false)) {
            g_free(u16);
            return "index buffer read fault";
        }
        d->index_start = addr;
        d->index_bytes = (uint64_t)count * 2u;
        if (!has_restart) {
            d->indices16 = u16;
            d->idx_u16 = true;
            d->nindices = count;
            return NULL;
        }
        for (i = 0; i < count && lduw_le_p(u16 + i) != restart; i++) {
        }
        if (i == count) {
            d->indices16 = u16;
            d->idx_u16 = true;
            d->nindices = count;
            return NULL;
        }
        /* Restart index present: widen to u32 and join strips/lists. */
        ids = g_new(uint32_t, count);
        for (i = 0; i < count; i++) {
            ids[i] = lduw_le_p(u16 + i);
        }
        g_free(u16);
        {
            uint32_t *joined = join_restarts(ids, &count, prim, restart);

            if (!joined) {
                return "primitive restart in a fan";
            }
            d->indices = joined;
            d->nindices = count;
            return NULL;
        }
    }

    /* Fast path 3: 32-bit indexed draw -> read straight into ids (1 alloc). */
    if (has_index_buf && size == 4u && prim != 19u &&
        !prospero_capturing(vmid)) {
        ids = g_new(uint32_t, count);
        if (!prospero_cp_mem_rw(cp, vmid, addr, ids, count * 4u, false)) {
            return "index buffer read fault";
        }
        d->index_start = addr;
        d->index_bytes = (uint64_t)count * 4u;
        if (!has_restart) {
            d->indices = g_steal_pointer(&ids);
            d->nindices = count;
            return NULL;
        }
        for (i = 0; i < count && ids[i] != restart; i++) {
        }
        if (i == count) {
            d->indices = g_steal_pointer(&ids);
            d->nindices = count;
            return NULL;
        }
        {
            uint32_t *joined = join_restarts(ids, &count, prim, restart);

            if (!joined) {
                return "primitive restart in a fan";
            }
            d->indices = joined;
            d->nindices = count;
            return NULL;
        }
    }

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
    if (has_restart) {
        for (i = 0; i < count && ids[i] != restart; i++) {
        }
        if (i < count) {
            uint32_t *joined = join_restarts(ids, &count, prim, restart);

            if (!joined) {
                return "primitive restart in a fan";
            }
            g_free(ids);
            ids = joined;
        }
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
    static uint32_t last_pass;
    uint32_t i, n = 0, count = 0;

    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            count = i + 1u;
        }
    }
    *ncolor = count;
    if (last_pass < g_npasses &&
        g_passes[last_pass].z_format == k->z_format &&
        g_passes[last_pass].samples == depth_samples(k) &&
        !memcmp(g_passes[last_pass].format, k->format, sizeof(k->format))) {
        return last_pass;
    }
    for (i = 0; i < g_npasses; i++) {
        if (g_passes[i].z_format == k->z_format &&
            g_passes[i].samples == depth_samples(k) &&
            !memcmp(g_passes[i].format, k->format, sizeof(k->format))) {
            last_pass = i;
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
        att[n].samples = depth_samples(k);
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
    g_passes[g_npasses].samples = depth_samples(k);
    memcpy(g_passes[g_npasses].format, k->format, sizeof(k->format));
    return g_npasses++;
}

/* May run on a thread of its own: it uses no state that changes. */
static VkPipeline pipeline_build(const PvkPipeKey *k, VkRenderPass pass,
                                 VkShaderModule vs, VkShaderModule ps,
                                 VkShaderModule gs, uint32_t samples,
                                 VkPipelineCache cache)
{
    static const int dynamic[2] = { 0 /* VIEWPORT */, 1 /* SCISSOR */ };
    int64_t t;
    VkPipelineShaderStageCreateInfo stages[3];
    VkPipelineVertexInputStateCreateInfo vin = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = k->topology & 0x7fffffffu,
        .primitiveRestartEnable = (k->topology >> 31) & 1u,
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
        .rasterizationSamples = samples,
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
        .renderPass = pass,
    };
    const struct { int stage; VkShaderModule mod; } list[3] = {
        { 0x01 /* VERTEX */, vs },
        { 0x08 /* GEOMETRY */, gs },
        { 0x10 /* FRAGMENT */, ps },
    };
    uint32_t i, n = 0;
    VkPipeline pipe = 0;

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
    t = g_get_monotonic_time();
    if (g_pvk.create_graphics_pipelines(g_pvk.dev, cache, 1,
                                        &ci, NULL, &pipe) != VK_SUCCESS) {
        return 0;
    }
    t = (g_get_monotonic_time() - t) / 1000;
    if (t >= 50) {
        qemu_log("prospero-vk: SLOW host pipeline %" PRId64 "ms vs=%016" PRIx64
                 " ps=%016" PRIx64 "\n", t, k->vs_hash, k->ps_hash);
    }
    return pipe;
}

/* Only preselect a bucket here. Every field still participates in equality. */
static guint pipe_hash(gconstpointer p)
{
    const PvkPipeKey *k = p;
    uint64_t h = k->vs_hash * 31 + k->ps_hash * 17 + k->gs_hash;

    return (guint)(h ^ (h >> 32)) ^ (k->pass << 16) ^ (k->topology << 8) ^
           k->blend[0].colorWriteMask ^ (k->blend[0].blendEnable << 4);
}

static gboolean pipe_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(PvkPipeKey));
}

static PvkPipeEntry *g_last_pipe;

static VkPipeline pipeline_find(const PvkPipeKey *k)
{
    PvkPipeEntry *e = g_last_pipe;

    if (e && !memcmp(&e->key, k, sizeof(PvkPipeKey))) {
        e->used = ++g_pipe_clock;
        return e->pipe;
    }
    e = g_pipe_index ? g_hash_table_lookup(g_pipe_index, k) : NULL;

    if (!e) {
        return 0;
    }
    g_last_pipe = e;
    e->used = ++g_pipe_clock;
    return e->pipe;
}

static void pipeline_keep(const PvkPipeKey *k, VkPipeline pipe)
{
    PvkPipeEntry *e;
    uint32_t i;

    if (!g_pipe_index) {
        g_pipe_index = g_hash_table_new(pipe_hash, pipe_equal);
    }
    e = g_hash_table_lookup(g_pipe_index, k);
    if (e) {
        if (e->pipe != pipe) {
            pvk_pipeline_retire(e->pipe);
            e->pipe = pipe;
        }
        e->used = ++g_pipe_clock;
        g_last_pipe = e;
        return;
    }
    if (g_npipes == PVK_MAX_PIPELINES) {
        e = g_pipes;
        for (i = 1; i < g_npipes; i++) {
            if (g_pipes[i].used < e->used) {
                e = &g_pipes[i];
            }
        }
        if (g_last_pipe == e) {
            g_last_pipe = NULL;
        }
        g_hash_table_remove(g_pipe_index, &e->key);
        pvk_pipeline_retire(e->pipe);
    } else {
        e = &g_pipes[g_npipes++];
    }
    memcpy(&e->key, k, sizeof(*k));
    e->pipe = pipe;
    e->used = ++g_pipe_clock;
    g_last_pipe = e;
    g_hash_table_insert(g_pipe_index, &e->key, e);
}

/*
 * Host drivers need seconds for some programs. A draw is never left out for
 * that: many are drawn once only (RE3's reflection cube lost its smaller
 * levels for good, and its room was white). prospero_gpu_stall_begin() holds
 * the guest instead, which would reset a GPU that is busy for that long.
 * What is known from earlier runs is built on threads at the start.
 */
/* A build that takes this long is remembered for the next run (ms). */
#define PVK_WARM_MS 30

enum { JOB_FREE, JOB_QUEUED, JOB_BUILDING, JOB_DONE };

typedef struct PvkPipeJob {
    int state;
    PvkPipeKey key;             /* pass PVK_UNUSED: a compute pipeline */
    VkDevice dev;
    VkRenderPass pass;
    uint32_t samples;
    VkShaderModule vs, ps, gs;  /* vs: also the compute program */
    bool full_subgroups;
    VkPipeline pipe;
} PvkPipeJob;

/* Pipelines of earlier runs. */
#define PVK_WARM_JOBS 256u
static PvkPipeJob g_pipe_jobs[PVK_WARM_JOBS];

/* Only the GPU worker fills and reuses jobs. Builders publish JOB_DONE
 * after the Vulkan creation call has returned and released its modules. */
bool pvk_module_busy(VkShaderModule mod)
{
    for (unsigned i = 0; i < ARRAY_SIZE(g_pipe_jobs); i++) {
        PvkPipeJob *j = &g_pipe_jobs[i];
        int state = qatomic_load_acquire(&j->state);

        if ((state == JOB_QUEUED || state == JOB_BUILDING) &&
            j->dev == g_pvk.dev &&
            (j->vs == mod || j->ps == mod || j->gs == mod)) {
            return true;
        }
    }
    return false;
}

static void pipeline_job_run(PvkPipeJob *j)
{
    int64_t t;

    if (qatomic_cmpxchg(&j->state, JOB_QUEUED, JOB_BUILDING) != JOB_QUEUED) {
        return;                 /* a draw was faster */
    }
    t = g_get_monotonic_time();
    /* No shared cache: it could make other pipelines wait for this one. */
    j->pipe = j->key.pass == PVK_UNUSED
        ? pvk_compute_build(j->vs, j->full_subgroups, 0)
        : pipeline_build(&j->key, j->pass, j->vs, j->ps, j->gs, j->samples, 0);
    t = (g_get_monotonic_time() - t) / 1000;
    if (j->key.pass == PVK_UNUSED && t >= 1000) {
        qemu_log("prospero-vk: compute pipeline cs=%016" PRIx64 " took %" PRId64
                 "ms in the background\n", j->key.vs_hash, t);
    }
    qatomic_store_release(&j->state, JOB_DONE);
}

static void *pipeline_warm_fn(void *opaque)
{
    uint32_t i;

    for (i = 0; i < PVK_WARM_JOBS; i++) {
        pipeline_job_run(&g_pipe_jobs[i]);
    }
    return NULL;
}

/*
 * The pipeline a job built for this key, or 0. One that is being built is
 * waited for. One that no thread has begun is left to the caller.
 */
static VkPipeline pipeline_job_take(const PvkPipeKey *key)
{
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(g_pipe_jobs); i++) {
        PvkPipeJob *j = &g_pipe_jobs[i];
        int state = qatomic_load_acquire(&j->state);
        VkPipeline pipe;

        if (state == JOB_FREE || j->dev != g_pvk.dev ||
            memcmp(&j->key, key, sizeof(*key))) {
            continue;
        }
        if (qatomic_cmpxchg(&j->state, JOB_QUEUED, JOB_FREE) == JOB_QUEUED) {
            return 0;
        }
        while (qatomic_load_acquire(&j->state) != JOB_DONE) {
            g_usleep(500);
        }
        pipe = j->pipe;
        qatomic_set(&j->state, JOB_FREE);
        if (pipe) {
            qemu_log("prospero-vk: pipeline vs=%016" PRIx64 " built in the"
                     " background\n", key->vs_hash);
        }
        return pipe;
    }
    return 0;
}

static void pipeline_job_fill(PvkPipeJob *j, const PvkPipeKey *key,
                              VkShaderModule vs, VkShaderModule ps,
                              VkShaderModule gs)
{
    j->key = *key;
    j->dev = g_pvk.dev;
    j->pass = key->pass == PVK_UNUSED ? 0 : g_passes[key->pass].pass;
    j->samples = key->pass == PVK_UNUSED ? 1u : g_passes[key->pass].samples;
    j->vs = vs;
    j->ps = ps;
    j->gs = gs;
    j->full_subgroups = key->pass == PVK_UNUSED && pvk_module_full(vs);
    j->pipe = 0;
    qatomic_store_release(&j->state, JOB_QUEUED);
}

/*
 * The stable key (gpu_vk_pipeline_key.h) of a pipeline that the table holds
 * under `k`: the render pass is named by its formats, not by its index.
 */
static uint64_t pipeline_key(const PvkPipeKey *k, uint32_t color_mask,
                             const uint32_t format[8], uint32_t z_format)
{
    PvkPipelineState s = {
        .vs_hash = k->vs_hash, .ps_hash = k->ps_hash, .gs_hash = k->gs_hash,
        .compute = k->pass == PVK_UNUSED,
        .color_mask = color_mask, .depth_format = z_format,
        .topology = k->topology, .cull = k->cull, .front_face = k->front_face,
        .depth_test = k->depth_test, .depth_write = k->depth_write,
        .depth_func = k->depth_func, .stencil_test = k->stencil_test,
        .ncolor = k->ncolor,
    };

    QEMU_BUILD_BUG_ON(sizeof(k->stencil_front) != sizeof(s.stencil_front));
    QEMU_BUILD_BUG_ON(sizeof(k->blend) != sizeof(s.blend));
    QEMU_BUILD_BUG_ON(sizeof(k->constants) != sizeof(s.constants));
    memcpy(s.color_format, format, sizeof(s.color_format));
    memcpy(s.stencil_front, &k->stencil_front, sizeof(s.stencil_front));
    memcpy(s.stencil_back, &k->stencil_back, sizeof(s.stencil_back));
    memcpy(s.blend, k->blend, sizeof(s.blend));
    memcpy(s.constants, k->constants, sizeof(s.constants));
    return pvk_pipeline_key(&s);
}

/*
 * Pipelines that took long in earlier runs, in the directory PROSPERO_VK_WARM.
 * Threads build them as soon as the host device is there, long before the
 * guest needs them. The host driver has a cache too, but it is empty on a new
 * PC and for every new name of this program.
 */
#define PVK_WARM_MAGIC 0x33575650u          /* "PVW3" */

typedef struct PvkWarmHead {
    uint32_t magic, size;
    uint32_t key_version;       /* PVK_KEY_VERSION: of the file's name */
    uint32_t vs_words, ps_words;
    uint32_t color_mask, z_format, format[8];
    PvkPipeKey key;
} PvkWarmHead;

static const char *warm_dir(void)
{
    const char *dir = getenv("PROSPERO_VK_WARM");

    return dir && *dir && !getenv("PROSPERO_VK_COLD") ? dir : NULL;
}

static void warm_write(PvkWarmHead *h, const RdnaSpirvModule *vs,
                       const RdnaSpirvModule *ps)
{
    const char *dir = warm_dir();
    g_autofree char *path = NULL;
    g_autoptr(GByteArray) file = NULL;

    if (!dir) {
        return;
    }
    h->magic = PVK_WARM_MAGIC;
    h->size = sizeof(*h);
    h->key_version = PVK_KEY_VERSION;
    h->vs_words = vs->count;
    h->ps_words = ps ? ps->count : 0u;
    path = g_strdup_printf("%s/%016" PRIx64 ".pipe", dir,
                           pipeline_key(&h->key, h->color_mask, h->format,
                                        h->z_format));
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        return;
    }
    file = g_byte_array_new();
    g_byte_array_append(file, (const uint8_t *)h, sizeof(*h));
    g_byte_array_append(file, (const uint8_t *)vs->words, vs->count * 4u);
    if (ps) {
        g_byte_array_append(file, (const uint8_t *)ps->words, ps->count * 4u);
    }
    g_mkdir_with_parents(dir, 0755);
    g_file_set_contents(path, (const char *)file->data, file->len, NULL);
}

static void warm_save(const PvkDraw *d)
{
    PvkWarmHead h;

    if (d->has_gs || depth_samples(&d->fb) != 1u) {
        return;                 /* the file has no field for it */
    }
    memset(&h, 0, sizeof(h));
    h.color_mask = d->fb.color_mask;
    h.z_format = d->fb.z_format;
    memcpy(h.format, d->fb.format, sizeof(h.format));
    h.key = d->pipe;
    warm_write(&h, &d->vs.spv, d->has_ps ? &d->ps.spv : NULL);
}

static bool warm_load(PvkPipeJob *j, const char *path)
{
    g_autofree char *data = NULL;
    gsize len = 0;
    PvkWarmHead h;
    PvkFbKey fb;
    RdnaSpirvModule spv;
    VkShaderModule vs, ps = 0;
    uint64_t hash = 0;
    uint32_t ncolor;

    if (!g_file_get_contents(path, &data, &len, NULL) || len < sizeof(h)) {
        return false;
    }
    memcpy(&h, data, sizeof(h));
    if (h.magic != PVK_WARM_MAGIC || h.size != sizeof(h) || !h.vs_words ||
        h.key_version != PVK_KEY_VERSION ||
        len != sizeof(h) + ((uint64_t)h.vs_words + h.ps_words) * 4u) {
        return false;
    }
    if (h.key.pass != PVK_UNUSED) {
        memset(&fb, 0, sizeof(fb));
        fb.color_mask = h.color_mask;
        fb.z_format = h.z_format;
        memcpy(fb.format, h.format, sizeof(h.format));
        /* A saved pass may come from a different host. */
        for (unsigned i = 0; i < ARRAY_SIZE(fb.format); i++) {
            uint32_t need = h.key.blend[i].blendEnable ? 0x180u : 0x80u;

            if ((fb.color_mask & (1u << i)) &&
                !pvk_format_has(fb.format[i], need)) {
                return false;
            }
        }
        h.key.pass = render_pass_for(&fb, &ncolor);
        if (h.key.pass == PVK_UNUSED || ncolor != h.key.ncolor) {
            return false;
        }
    }
    memset(&spv, 0, sizeof(spv));
    spv.words = (uint32_t *)(data + sizeof(h));
    spv.count = h.vs_words;
    vs = pvk_module(&spv, &hash);
    if (!vs || hash != h.key.vs_hash) {
        return false;
    }
    if (h.ps_words) {
        spv.words += h.vs_words;
        spv.count = h.ps_words;
        ps = pvk_module(&spv, &hash);
        if (!ps || hash != h.key.ps_hash) {
            return false;
        }
    }
    pipeline_job_fill(j, &h.key, vs, ps, 0);
    return true;
}

void pvk_draw_warm(void)
{
    const char *dir = warm_dir(), *name;
    GDir *list = dir ? g_dir_open(dir, 0, NULL) : NULL;
    uint32_t i, n = 0;
    const char *cs = getenv("PROSPERO_VK_PRECOMPILE");
    GDir *inputs = cs && *cs && !getenv("PROSPERO_VK_COLD")
        ? g_dir_open(cs, 0, NULL) : NULL;
    unsigned tried = 0;

    while (inputs && n < PVK_WARM_JOBS && tried < PVK_WARM_JOBS &&
           (name = g_dir_read_name(inputs))) {
        PvkPipeKey k = { 0 };
        VkShaderModule mod;

        if (!g_str_has_suffix(name, ".rdna") || strlen(name) != 21 ||
            g_pipe_jobs[n].state != JOB_FREE) {
            continue;
        }
        tried++;
        k.pass = PVK_UNUSED;
        mod = pvk_precompile_cs(cs, name, &k.vs_hash);
        if (!mod) {
            continue;
        }
        for (i = 0; i < n && g_pipe_jobs[i].key.vs_hash != k.vs_hash; i++) {
        }
        if (i == n) {
            pipeline_job_fill(&g_pipe_jobs[n++], &k, mod, 0, 0);
        }
    }
    if (inputs) {
        g_dir_close(inputs);
        qemu_log("prospero-vk: precompile tried=%u queued=%u\n", tried, n);
    }

    while (list && n < PVK_WARM_JOBS && (name = g_dir_read_name(list))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);

        if (g_str_has_suffix(name, ".pipe") &&
            g_pipe_jobs[n].state == JOB_FREE &&
            warm_load(&g_pipe_jobs[n], path)) {
            for (i = 0; i < n; i++) {
                if (!memcmp(&g_pipe_jobs[i].key, &g_pipe_jobs[n].key,
                            sizeof(PvkPipeKey))) {
                    break;
                }
            }
            if (i < n) {
                qatomic_set(&g_pipe_jobs[n].state, JOB_FREE);
                continue;
            }
            n++;
        }
    }
    if (list) {
        g_dir_close(list);
    }
    for (i = 0; i < MIN(n, 3u); i++) {
        QemuThread th;

        qemu_thread_create(&th, "prospero-warm", pipeline_warm_fn, NULL,
                           QEMU_THREAD_DETACHED);
    }
    if (n) {
        qemu_log("prospero-vk: building %u pipelines that took long in "
                 "earlier runs\n", n);
    }
}

VkPipeline pvk_compute_pipeline(VkShaderModule mod, uint64_t hash,
                                const RdnaSpirvModule *spv)
{
    PvkWarmHead h;
    VkPipeline pipe;
    int64_t t;

    memset(&h, 0, sizeof(h));
    h.key.vs_hash = hash;
    h.key.pass = PVK_UNUSED;
    prospero_gpu_stall_begin();
    pipe = pipeline_job_take(&h.key);
    if (pipe) {
        prospero_gpu_stall_end();
        return pipe;
    }
    t = g_get_monotonic_time();
    pipe = pvk_compute_build(mod, pvk_module_full(mod), g_pvk.pipeline_cache);
    prospero_gpu_stall_end();
    if (pipe) {
        pvk_cache_dirty();
    }
    t = (g_get_monotonic_time() - t) / 1000;
    if (pipe && t >= PVK_WARM_MS) {
        qemu_log("prospero-vk: SLOW host compute pipeline %" PRId64 "ms cs=%016"
                 PRIx64 "\n", t, hash);
        warm_write(&h, spv, NULL);
    }
    return pipe;
}

static VkPipeline pipeline_for(const PvkDraw *d, VkShaderModule vs,
                               VkShaderModule ps, VkShaderModule gs)
{
    const PvkPipeKey *k = &d->pipe;
    VkPipeline pipe = pipeline_find(k);

    if (!pipe) {
        prospero_gpu_stall_begin();
        pipe = pipeline_job_take(k);
        if (!pipe) {
            int64_t t = g_get_monotonic_time();

            pipe = pipeline_build(k, g_passes[k->pass].pass, vs, ps, gs,
                                  g_passes[k->pass].samples,
                                  g_pvk.pipeline_cache);
            if (pipe) {
                pvk_cache_dirty();
            }
            if (pipe && g_get_monotonic_time() - t >= PVK_WARM_MS * 1000) {
                warm_save(d);
            }
        }
        prospero_gpu_stall_end();
        if (pipe) {
            pipeline_keep(k, pipe);
        }
    }
    return pipe;
}

/* ------------------------------------------------------------------- draw */

/* Copy the planned attachments from guest memory into host images. */
/*
 * The job that detiles a fetched plane on the host GPU.
 * False: the plane is not tiled.
 */
bool pvk_plane_detile_job(const ProsperoSurfPlane *p, bool to_float,
                          ProsperoSurfWalkInfo *walk, PvkDetileJob *job)
{
    *job = (PvkDetileJob){
        .walk = walk,
        .width = p->width,
        .height = p->height,
        .bpe = p->bpe,
        .src_bytes = p->size,
        .mode = to_float ? PVK_DETILE_UNORM16 : PVK_DETILE_COPY,
    };
    return p->size <= UINT32_MAX && prospero_surf_plane_walk_info(p, walk);
}

/* What it takes from the arena on top of the linear plane. */
VkDeviceSize pvk_plane_detile_bytes(const ProsperoSurfPlane *p)
{
    uint32_t tw, th, tb;

    if (!p->sw_mode || !p->bpe) {
        return 0;
    }
    prospero_surf_tile_dims(p->bpe, p->sw_mode, &tw, &th, &tb);
    return p->size + (VkDeviceSize)tw * th * 4u + 3u * PVK_ALIGN;
}

/* Has a plane of it no bytes here, for the changed memory to be compared with? */
static bool slot_left_in_memory(const PvkRtSlot *s)
{
    bool left = (s->key.z_base && !s->depth.tiled && s->depth.tiled_later) ||
                (s->key.s_base && !s->stencil.tiled && s->stencil.tiled_later);
    uint32_t i;

    for (i = 0; i < 8u && !left; i++) {
        left = (s->key.color_mask & (1u << i)) && !s->color[i].tiled &&
               s->color[i].tiled_later;
    }
    return left;
}

/* The planes of a set that no slot has. */
static bool plane_fetch(ProsperoGpuCp *cp, uint8_t vmid, ProsperoSurfPlane *p,
                        const CpColorTarget *rt, bool later)
{
    return (later && pvk_guest_fetch(cp, vmid, p, rt)) ||
           prospero_surf_plane_fetch(cp, vmid, p, rt);
}

/* True if any physical page of `s` has an in-flight GPU write pending. */
static bool rt_slot_has_pending(const PvkRtSlot *s)
{
    int r;

    if (!s || !s->valid) {
        return false;
    }
    for (r = 0; r < s->nruns; r++) {
        if (prospero_gpu_pending_hit(s->run[r].lo,
                                     s->run[r].hi - s->run[r].lo)) {
            return true;
        }
    }
    return false;
}

/*
 * A fetched plane into `img`, detiled (or copied linearly) by the host GPU.
 * Returns: 1 = loaded on GPU, 0 = fall back to CPU (tiled bytes fetched),
 * -1 = arena smaller than needed (caller returns pvk_arena_short without
 * stalling the GPU on prospero_surf_plane_tiled_now).
 */
static int load_plane_gpu(ProsperoGpuCp *cp, VkCommandBuffer cmd,
                          const PvkFbKey *k, VkImage img,
                          uint32_t aspect, ProsperoSurfPlane *p,
                          bool to_float)
{
    g_auto(ProsperoSurfWalkInfo) walk = { 0 };
    PvkDetileJob job;
    VkBufferImageCopy region;
    VkBuffer out;
    uint8_t *map;

    if (!pvk_plane_detile_job(p, to_float, &walk, &job)) {
        if (!p->tiled && !p->sw_mode && !to_float && p->size > 0 &&
            p->size <= UINT32_MAX && p->bpe > 0 && p->pitch >= p->width &&
            pvk_guest_on()) {
            VkDeviceSize off;
            VkBuffer dst = (g_pvk.dev_arena.buf &&
                            g_pvk.dev_arena.cap >= g_pvk.arena.cap)
                           ? g_pvk.dev_arena.buf : g_pvk.arena.buf;

            if (!pvk_arena_alloc(ROUND_UP(p->size, 4u), &off, NULL)) {
                if (pvk_arena_refused()) {
                    return -1;
                }
            } else {
                pvk_batch_end_pass();
                pvk_barrier_gpu_only(cmd);
                if (pvk_guest_load(cp, (uint8_t)k->vmid, cmd, p, dst, off)) {
                    pvk_barrier(cmd, PVK_STAGE_TRANSFER, PVK_STAGE_TRANSFER,
                                PVK_ACCESS_TRANSFER_WRITE,
                                PVK_ACCESS_TRANSFER_READ);
                    region = copy_region(k, aspect, off);
                    region.bufferRowLength = p->pitch;
                    g_pvk.cmd_buffer_to_image(cmd, dst, img,
                                              VK_IMAGE_LAYOUT_GENERAL, 1,
                                              &region);
                    return 1;
                }
            }
        }
        prospero_surf_plane_tiled_now(cp, (uint8_t)k->vmid, p);
        return 0;
    }
    if (!p->tiled) {
        job.guest = p;
        job.cp = cp;
        job.vmid = (uint8_t)k->vmid;
    }
    if (!pvk_detile_possible(&job)) {
        prospero_surf_plane_tiled_now(cp, (uint8_t)k->vmid, p);
        return 0;
    }
    if (!pvk_detile_stage(&job, &map)) {
        if (pvk_arena_refused()) {
            return -1;
        }
        prospero_surf_plane_tiled_now(cp, (uint8_t)k->vmid, p);
        return 0;
    }
    if (p->tiled) {
        memcpy(map, p->tiled, p->size);
    }
    out = pvk_detile_record(cmd, &job);
    region = copy_region(k, aspect, job.out_off);
    g_pvk.cmd_buffer_to_image(cmd, out, img, VK_IMAGE_LAYOUT_GENERAL, 1,
                              &region);
    /* A store of this plane still compares with what was loaded. */
    if (p->tiled) {
        prospero_surf_plane_shadow_later(p);
    }
    return 1;
}

/* `gift`: colour planes that a stored image hands over. */
/*
 * Planes that a parked set holds for another set. A game draws to the same
 * depth, or the same colour target, in several combinations: each used to
 * store one set and load the next, although only the company had changed. The
 * plane moves with its host image, the rest of the set stays parked without it.
 * PROSPERO_VK_RT_MOVE=0 turns this off.
 */
typedef struct PvkPlanePick {
    PvkRtSlot *slot;
    uint32_t from;              /* its place in that set */
    bool depth_copy;            /* copy DEPTH aspect across D32 <-> D32_S8 */
} PvkPlanePick;

static bool rt_move_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_RT_MOVE");
        on = !(e && e[0] == '0');
    }
    return on && rt_cache_enabled();
}

static bool plane_same_layout(const ProsperoSurfPlane *a,
                              const ProsperoSurfPlane *b)
{
    return a->base == b->base && a->size == b->size && a->width == b->width &&
           a->height == b->height && a->pitch == b->pitch &&
           a->bpe == b->bpe && a->sw_mode == b->sw_mode && a->pbx == b->pbx &&
           a->dcc_base == b->dcc_base;
}

/* The parked set with plane `i` of the draw's targets, or .slot NULL. */
static PvkPlanePick rt_pick_find(const PvkDraw *d, uint32_t i)
{
    const PvkFbKey *k = &d->fb;
    uint32_t n, j;

    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *o = &s->key;

        if (!s->valid || o->vmid != k->vmid || o->width != k->width ||
            o->height != k->height) {
            continue;
        }
        if (i == RT_DEPTH) {
            if (o->z_format == k->z_format && o->z_base == k->z_base &&
                o->s_base == k->s_base && o->z_info == k->z_info &&
                o->s_info == k->s_info && o->size_xy == k->size_xy &&
                (!k->z_base || plane_same_layout(&s->depth, &d->depth)) &&
                (!k->s_base || plane_same_layout(&s->stencil, &d->stencil))) {
                return (PvkPlanePick){ s, i, false };
            }
            if (k->z_base && o->z_base == k->z_base &&
                !depth_converted(o) && !depth_converted(k) &&
                depth_samples(o) == 1u && depth_samples(k) == 1u &&
                ((o->z_format == PVK_FMT_D32_SFLOAT &&
                  k->z_format == PVK_FMT_D32_S8) ||
                 (o->z_format == PVK_FMT_D32_S8 &&
                  k->z_format == PVK_FMT_D32_SFLOAT)) &&
                (!o->s_base || !s->pending) &&
                plane_same_layout(&s->depth, &d->depth)) {
                return (PvkPlanePick){ s, i, true };
            }
            continue;
        }
        for (j = 0; j < 8u; j++) {
            /* The clear words of a target with DCC are part of its texels. */
            if ((o->color_mask & (1u << j)) && o->format[j] == k->format[i] &&
                plane_same_layout(&s->color[j], &d->color[i]) &&
                (!d->color[i].dcc_base ||
                 !memcmp(&o->cb[j], &k->cb[i], sizeof(o->cb[j])))) {
                return (PvkPlanePick){ s, j, false };
            }
        }
    }
    return (PvkPlanePick){ NULL, 0, false };
}

/* Does the pick still hold the newest texels? Then the draw's plane takes
 * over what is known about its memory, as in rt_cache_try_fast(). */
static bool rt_pick_valid(ProsperoGpuCp *cp, uint8_t vmid, PvkDraw *d,
                          uint32_t i, const PvkPlanePick *pick)
{
    PvkRtSlot *s = pick->slot;
    bool ok;

    prospero_gpu_pending_bypass(true);
    if (i == RT_DEPTH) {
        ok = (!d->fb.z_base ||
              prospero_surf_plane_guest_same(cp, vmid, &s->depth, &d->depth,
                                             NULL)) &&
             (pick->depth_copy || !d->fb.s_base ||
              prospero_surf_plane_guest_same(cp, vmid, &s->stencil,
                                             &d->stencil, NULL));
    } else {
        ok = prospero_surf_plane_guest_same(cp, vmid, &s->color[pick->from],
                                            &d->color[i], &d->fb.cb[i]);
    }
    prospero_gpu_pending_bypass(false);
    return ok;
}

/* A set that holds plane `i` and can go on without it. */
static bool rt_pick(ProsperoGpuCp *cp, uint8_t vmid, PvkDraw *d, uint32_t i,
                    PvkPlanePick *pick)
{
    static PvkRtSlot runs;      /* only .run and .nruns are used */
    PvkPlanePick p = rt_pick_find(d, i);

    /* Queued dispatches, pending buffers and stored images are newer. */
    if (!p.slot || !newer_ordered(cp, p.slot, true)) {
        return false;
    }
    *pick = rt_pick_find(d, i);
    return pick->slot && pick->slot->nruns > 0 &&
           rt_runs_without(cp, pick->slot, pick->from, &runs) &&
           rt_pick_valid(cp, vmid, d, i, pick);
}

/* Parked set holding stencil plane matching d->stencil, excluding `skip`. */
static PvkRtSlot *rt_pick_stencil_find(const PvkDraw *d,
                                       const PvkRtSlot *skip)
{
    const PvkFbKey *k = &d->fb;
    uint32_t n;

    if (!k->s_base || depth_samples(k) != 1u) {
        return NULL;
    }
    for (n = 0; n < rt_slots(); n++) {
        PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *o = &s->key;

        if (s == skip || !s->valid || o->vmid != k->vmid ||
            o->width != k->width || o->height != k->height ||
            !o->s_base || o->s_base != k->s_base || o->s_info != k->s_info ||
            o->size_xy != k->size_xy || depth_samples(o) != 1u ||
            !plane_same_layout(&s->stencil, &d->stencil)) {
            continue;
        }
        return s;
    }
    return NULL;
}

static bool rt_pick_stencil_valid(ProsperoGpuCp *cp, uint8_t vmid, PvkDraw *d,
                                  PvkRtSlot *s)
{
    bool ok;

    prospero_gpu_pending_bypass(true);
    ok = prospero_surf_plane_guest_same(cp, vmid, &s->stencil, &d->stencil,
                                        NULL);
    prospero_gpu_pending_bypass(false);
    return ok;
}

static bool rt_pick_stencil(ProsperoGpuCp *cp, uint8_t vmid, PvkDraw *d,
                            const PvkRtSlot *skip, PvkRtSlot **out)
{
    static PvkRtSlot runs;
    PvkRtSlot *s = rt_pick_stencil_find(d, skip);

    if (!s || !newer_ordered(cp, s, true)) {
        return false;
    }
    s = rt_pick_stencil_find(d, skip);
    if (!s || s->nruns <= 0 || !rt_runs_without(cp, s, RT_STENCIL, &runs) ||
        !rt_pick_stencil_valid(cp, vmid, d, s)) {
        return false;
    }
    *out = s;
    return true;
}

static bool rt_pick_stencil_take(ProsperoGpuCp *cp, PvkDraw *d, PvkRtSlot *s)
{
    static PvkRtSlot runs;

    if (!rt_runs_without(cp, s, RT_STENCIL, &runs)) {
        return false;
    }
    if (s->pending) {
        d->newer = true;
        d->frame_owner = s->frame_owner;
    }
    gpu_frame_mark("target-move", d->stencil.base, RT_STENCIL, RT_STENCIL,
                   s->pending);
    plane_take(&d->stencil, &s->stencil);
    rt_slot_remove(s, RT_STENCIL, &runs);
    return true;
}

/* Move a valid pick into the resident set that is being put together. */
/*
 * For the trace: plane i of a draw comes from guest memory. If a set on the
 * host has something newer there, what kept it from being taken? Formats
 * (parked << 32 | wanted), then sizes, then parked plane << 8 | its reasons.
 */
static void rt_pick_missed(const PvkDraw *d, uint32_t i)
{
    const PvkFbKey *k = &d->fb;
    const ProsperoSurfPlane *q = i == RT_DEPTH ? &d->depth : &d->color[i];
    uint64_t base = i == RT_DEPTH ? k->z_base : k->cb[i].base;
    uint32_t n, j;

    for (n = 0; gpu_frame_tracing() && n < rt_slots(); n++) {
        const PvkRtSlot *s = &g_rt_cache[n];
        const PvkFbKey *o = &s->key;

        for (j = 0; s->valid && s->pending && j <= RT_DEPTH; j++) {
            const ProsperoSurfPlane *p = j < 8u ? &s->color[j] : &s->depth;
            uint32_t why;

            if ((j < 8u ? !(o->color_mask & (1u << j)) : !o->z_base) ||
                p->base > base || p->base + p->size <= base) {
                continue;
            }
            why = (p->base != base) | (o->vmid != k->vmid) << 1 |
                  (o->width != k->width || o->height != k->height) << 2 |
                  ((i == RT_DEPTH) != (j == RT_DEPTH)) << 3 |
                  !plane_same_layout(p, q) << 4;
            if (i == RT_DEPTH && j == RT_DEPTH) {
                why |= (o->z_format != k->z_format) << 5 |
                       (o->s_base != k->s_base) << 6 |
                       (o->z_info != k->z_info) << 7 |
                       (o->s_info != k->s_info) << 8 |
                       (o->size_xy != k->size_xy) << 9;
            } else if (i < 8u && j < 8u) {
                why |= (o->format[j] != k->format[i]) << 5 |
                       (q->dcc_base && memcmp(&o->cb[j], &k->cb[i],
                                              sizeof(o->cb[j]))) << 6;
            }
            gpu_frame_mark("target-missed", base,
                           (uint64_t)(j < 8u ? o->format[j] : o->z_format) << 32 |
                           (i < 8u ? k->format[i] : k->z_format),
                           (uint64_t)o->width << 32 | o->height,
                           (uint64_t)j << 32 | why);
        }
    }
}

static bool rt_pick_take(ProsperoGpuCp *cp, PvkDraw *d, uint32_t i,
                         const PvkPlanePick *pick)
{
    static PvkRtSlot runs;
    PvkRtSlot *s = pick->slot;
    uint32_t j = pick->from;

    if (!rt_runs_without(cp, s, j, &runs)) {
        return false;
    }
    if (s->pending) {
        d->newer = true;
        d->frame_owner = s->frame_owner;
    }
    gpu_frame_mark("target-move",
                   i == RT_DEPTH ? d->depth.base : d->color[i].base,
                   i, j, s->pending);
    if (i == RT_DEPTH) {
        if (d->fb.z_base) {
            plane_take(&d->depth, &s->depth);
        }
        if (!pick->depth_copy) {
            if (d->fb.s_base) {
                plane_take(&d->stencil, &s->stencil);
            }
            image_swap(&s->ds, &g_rt.ds);
        }
    } else {
        plane_take(&d->color[i], &s->color[j]);
        image_swap(&s->color_img[j], &g_rt.color[i].image);
    }
    rt_slot_remove(s, j, &runs);
    return true;
}

static VkFramebuffer fb_cache_get(const VkFramebufferCreateInfo *fci);

/* The fetched rows of a multisampled depth plane into its host image. */
static const char *load_depth_samples(VkCommandBuffer cmd, PvkDraw *d)
{
    const PvkFbKey *k = &d->fb;
    VkRenderPass pass = g_passes[d->pipe.pass].pass;    /* depth alone */
    VkFramebufferCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = pass,
        .attachmentCount = 1,
        .pAttachments = &g_rt.ds.view,
        .width = k->width,
        .height = k->height,
        .layers = 1,
    };
    VkFramebuffer fb = fb_cache_get(&fci);
    VkDeviceSize off;
    uint8_t *map;

    if (!fb || !pvk_arena_alloc(host_depth_bytes(k), &off, &map)) {
        return "depth samples load failed";
    }
    prospero_surf_plane_detile(&d->depth, map);
    return pvk_ms_depth_load(cmd, &g_rt.ds, pass, fb,
                             k->z_format == PVK_FMT_D16_UNORM, off)
           ? NULL : "depth samples load failed";
}

static const char *load_planes(ProsperoGpuCp *cp, uint8_t vmid,
                               VkCommandBuffer cmd, PvkDraw *d,
                               PvkImgGift gift[8], PvkImgGift *depth_gift)
{
    const PvkFbKey *k = &d->fb;
    uint64_t pixels = (uint64_t)k->width * k->height;
    VkBufferImageCopy region;
    VkDeviceSize off;
    uint8_t *map;
    uint32_t i;
    PvkRtSlot *slot = rt_cache_find(k);
    PvkPlanePick pick[9] = { { NULL } };
    PvkRtSlot *stencil_slot = NULL;
    uint32_t given = 0, moved = 0, last;
    bool depth_given = depth_gift && depth_gift->from != NULL;
    bool stencil_moved = false;

    if (slot && slot->storing) {
        rt_slot_stored(slot);
        slot = rt_cache_find(k);
    }
    for (i = 0; i < 8u; i++) {
        given |= gift[i].from ? 1u << i : 0u;
    }
    if (slot && depth_given) {
        rt_slot_drop(slot);
        slot = NULL;
    }
    if (slot && given && k->z_format) {
        /* The kept set gets the newer planes, for the sake of the others. */
        pvk_barrier_gpu_only(cmd);
        for (i = 0; i < 8u; i++) {
            if (given & (1u << i)) {
                region = copy_region(k, PVK_ASPECT_COLOR, 0);
                g_pvk.cmd_buffer_to_image(cmd, gift[i].buf,
                                          slot->color_img[i].img,
                                          VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                prospero_surf_plane_free(&slot->color[i]);
                slot->color[i] = gift[i].plane;
            }
        }
        prospero_gpu_pending_bypass(true);
        if (rt_cache_try_fast(cp, vmid, slot, d)) {
            prospero_gpu_pending_bypass(false);
            pvk_barrier_transfer_to_gfx(cmd);
            prospero_gpu_prof_add(PROSPERO_PROF_RT_HIT,
                                  prospero_gpu_prof_now());
            return NULL;
        }
        prospero_gpu_pending_bypass(false);
        for (i = 0; i < 8u; i++) {
            if (given & (1u << i)) {
                memset(&slot->color[i], 0, sizeof(slot->color[i]));
            }
        }
        rt_slot_drop(slot);
        slot = NULL;
    } else if (slot && given) {
        rt_slot_drop(slot);
        slot = NULL;
    }
    if (slot) {
        uint64_t previous_owner = slot->frame_owner;
        bool newer = slot->pending, hit;

        /*
         * Its memory still holds what the planes hold, unless written. The
         * check does not fetch pending copies, and a pending buffer or stored
         * image over this memory is newer than the target.
         */
        if (!newer_ordered(cp, slot, true)) {
            return "pending buffer or image store failed";
        }
        prospero_gpu_pending_bypass(true);
        hit = rt_cache_try_fast(cp, vmid, slot, d);
        prospero_gpu_pending_bypass(false);
        if (hit) {
            d->frame_owner = newer ? previous_owner : 0;
            d->newer = newer;
            prospero_gpu_prof_add(PROSPERO_PROF_RT_HIT,
                                  prospero_gpu_prof_now());
            return NULL;
        }
        {
            bool outer_order = prospero_gpu_order_only;

            if (pvk_guest_on()) {
                prospero_gpu_order_only = true;
            }
            if (!rt_slot_sync(cp, slot)) {
                prospero_gpu_order_only = outer_order;
                return "pending target store failed";
            }
            prospero_gpu_order_only = outer_order;
        }
        if (slot->valid && (slot_left_in_memory(slot) ||
                            rt_slot_has_pending(slot))) {
            /*
             * Either rt_cache_adopt() cannot compare against CPU shadow, or
             * an in-flight GPU write just modified this target's pages: drop
             * the stale cache entry so plane_fetch() uses pvk_guest_fetch()
             * instead of stalling the host GPU on a CPU readback.
             */
            rt_slot_drop(slot);
        }
        if (!slot->valid) {
            slot = NULL;
        }
    }
    for (i = 0; !slot && rt_move_enabled() && i <= RT_DEPTH; i++) {
        if ((i == RT_DEPTH ? (k->z_format != 0 && !depth_given)
                                : (k->color_mask & ~given & (1u << i)) != 0) &&
            rt_pick(cp, vmid, d, i, &pick[i])) {
            moved |= 1u << i;
        } else if (i == RT_DEPTH ? (k->z_format != 0 && !depth_given)
                                 : (k->color_mask & ~given & (1u << i)) != 0) {
            rt_pick_missed(d, i);
        }
    }
    if (!slot && rt_move_enabled() && k->z_format && k->s_base &&
        (!(moved & (1u << RT_DEPTH)) || pick[RT_DEPTH].depth_copy)) {
        const PvkRtSlot *skip = (moved & (1u << RT_DEPTH))
                                ? pick[RT_DEPTH].slot : NULL;

        stencil_moved = rt_pick_stencil(cp, vmid, d, skip, &stencil_slot);
    }
    /* Fetch guest bytes first, so a parked copy can be validated. */
    for (i = 0; i < 8u; i++) {
        if (given & (1u << i)) {
            d->color[i] = gift[i].plane;
        } else if ((k->color_mask & ~moved & (1u << i)) &&
                   !plane_fetch(cp, vmid, &d->color[i], &k->cb[i], !slot)) {
            return "colour target load failed";
        }
    }
    if (depth_given) {
        d->depth = depth_gift->plane;
    } else if (k->z_format && k->z_base && !(moved & (1u << RT_DEPTH)) &&
               !plane_fetch(cp, vmid, &d->depth, NULL,
                            !slot && depth_samples(k) == 1u)) {
        return "depth load failed";
    }
    if (k->z_format && k->s_base && !stencil_moved &&
        (!(moved & (1u << RT_DEPTH)) || pick[RT_DEPTH].depth_copy) &&
        !plane_fetch(cp, vmid, &d->stencil, NULL,
                     !slot && depth_samples(k) == 1u)) {
        return "stencil load failed";
    }
    /* Fetching or choosing one may have stored the set of another. */
    do {
        bool last_s = stencil_moved;
        last = moved;
        for (i = 0; i <= RT_DEPTH; i++) {
            PvkPlanePick p;

            if (!(moved & (1u << i))) {
                continue;
            }
            p = rt_pick_find(d, i);
            if (p.slot && p.slot == pick[i].slot && p.from == pick[i].from &&
                p.depth_copy == pick[i].depth_copy &&
                rt_pick_valid(cp, vmid, d, i, &p)) {
                continue;
            }
            moved &= ~(1u << i);
            if (i < 8u ? !prospero_surf_plane_fetch(cp, vmid, &d->color[i],
                                                    &k->cb[i])
                       : ((k->z_base &&
                           !prospero_surf_plane_fetch(cp, vmid, &d->depth,
                                                      NULL)) ||
                          (!pick[i].depth_copy && k->s_base &&
                           !prospero_surf_plane_fetch(cp, vmid, &d->stencil,
                                                      NULL)))) {
                return "target load failed";
            }
        }
        if (stencil_moved) {
            const PvkRtSlot *skip = (moved & (1u << RT_DEPTH))
                                    ? pick[RT_DEPTH].slot : NULL;
            PvkRtSlot *cur = rt_pick_stencil_find(d, skip);

            if (cur != stencil_slot ||
                !rt_pick_stencil_valid(cp, vmid, d, stencil_slot)) {
                stencil_moved = false;
                stencil_slot = NULL;
                if (!prospero_surf_plane_fetch(cp, vmid, &d->stencil, NULL)) {
                    return "stencil load failed";
                }
            }
        }
        if (moved == last && stencil_moved == last_s) {
            break;
        }
    } while (true);
    if (slot) {
        if (rt_cache_adopt(slot, d)) {
            prospero_gpu_prof_add(PROSPERO_PROF_RT_HIT,
                                  prospero_gpu_prof_now());
            return NULL;
        }
        rt_slot_drop(slot);
    }

    for (i = 0; i < 8u; i++) {
        if (!(k->color_mask & ~moved & (1u << i))) {
            continue;
        }
        /* perf-max: SAMPLED lets compute read it (pvk_draw_resident_view) */
        if (!pvk_image_create(&g_rt.color[i].image, k->width, k->height, 1,
                              k->format[i],
                              PVK_USAGE_COLOR | PVK_USAGE_TRANSFER_SRC |
                              PVK_USAGE_TRANSFER_DST |
                              (pvk_format_has(k->format[i], 0x1u)
                               ? PVK_USAGE_SAMPLED : 0u),
                              PVK_ASPECT_COLOR, NULL)) {
            return "colour target load failed";
        }
        pvk_image_prepare(cmd, &g_rt.color[i].image, PVK_ASPECT_COLOR);
        if (given & (1u << i)) {
            region = copy_region(k, PVK_ASPECT_COLOR, 0);
            pvk_barrier_compute_to_transfer(cmd);
            g_pvk.cmd_buffer_to_image(cmd, gift[i].buf,
                                      g_rt.color[i].image.img,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            continue;
        }
        if (d->hidden & (1u << i)) {
            /* Only a store needs what was there, to write what differs. */
            prospero_surf_plane_shadow_later(&d->color[i]);
            gpu_frame_mark("rt-hidden", d->color[i].base, k->width, k->height,
                           d->color[i].bpe);
            continue;
        }
        {
            int lg = load_plane_gpu(cp, cmd, k, g_rt.color[i].image.img,
                                    PVK_ASPECT_COLOR, &d->color[i], false);
            if (lg < 0) {
                return pvk_arena_short;
            }
            if (lg > 0) {
                continue;
            }
        }
        if (!pvk_arena_alloc(pixels * d->color[i].bpe, &off, &map)) {
            return "colour target load failed";
        }
        prospero_surf_plane_detile(&d->color[i], map);
        region = copy_region(k, PVK_ASPECT_COLOR, off);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf,
                                  g_rt.color[i].image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    if (!k->z_format ||
        ((moved & (1u << RT_DEPTH)) && !pick[RT_DEPTH].depth_copy)) {
        goto take;
    }
    i = k->z_format == PVK_FMT_D32_S8 ? PVK_ASPECT_DEPTH | PVK_ASPECT_STENCIL
                                      : PVK_ASPECT_DEPTH;
    if (!pvk_image_create_ms(&g_rt.ds, k->width, k->height, depth_samples(k),
                             k->z_format,
                             PVK_USAGE_DEPTH | PVK_USAGE_TRANSFER_SRC |
                             PVK_USAGE_TRANSFER_DST |
                             (pvk_format_has(k->z_format, 0x1u)
                              ? PVK_USAGE_SAMPLED : 0u), i)) {
        return "depth image allocation failed";
    }
    pvk_image_prepare(cmd, &g_rt.ds, i);
    if ((moved & (1u << RT_DEPTH)) && pick[RT_DEPTH].depth_copy) {
        if (!top_bit_ready(ROUND_UP(pixels * 4u, 4u))) {
            return "depth move staging failed";
        }
        region = copy_region(k, PVK_ASPECT_DEPTH, 0);
        pvk_barrier_gpu_only(cmd);
        g_pvk.cmd_image_to_buffer(cmd, pick[RT_DEPTH].slot->ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, g_top_bit.buf.buf,
                                  1, &region);
        pvk_barrier_transfer_to_transfer(cmd);
        g_pvk.cmd_buffer_to_image(cmd, g_top_bit.buf.buf, g_rt.ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        pvk_barrier_transfer_to_gfx(cmd);
    } else if (depth_given) {
        region = copy_region(k, PVK_ASPECT_DEPTH, 0);
        pvk_barrier_compute_to_transfer(cmd);
        g_pvk.cmd_buffer_to_image(cmd, depth_gift->buf, g_rt.ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    } else if (depth_samples(k) != 1u) {
        const char *why = load_depth_samples(cmd, d);

        if (why) {
            return why;
        }
    } else if (k->z_base) {
        int lg = load_plane_gpu(cp, cmd, k, g_rt.ds.img, PVK_ASPECT_DEPTH,
                                &d->depth, depth_converted(k));
        if (lg < 0) {
            return pvk_arena_short;
        }
        if (lg == 0) {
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
    }
    if (k->s_base) {
        if (stencil_moved) {
            if (!top_bit_ready(ROUND_UP(pixels, 4u))) {
                return "stencil move staging failed";
            }
            region = copy_region(k, PVK_ASPECT_STENCIL, 0);
            pvk_barrier_gpu_only(cmd);
            g_pvk.cmd_image_to_buffer(cmd, stencil_slot->ds.img,
                                      VK_IMAGE_LAYOUT_GENERAL,
                                      g_top_bit.buf.buf, 1, &region);
            pvk_barrier_transfer_to_transfer(cmd);
            g_pvk.cmd_buffer_to_image(cmd, g_top_bit.buf.buf, g_rt.ds.img,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            pvk_barrier_transfer_to_gfx(cmd);
        } else {
            int lg = load_plane_gpu(cp, cmd, k, g_rt.ds.img, PVK_ASPECT_STENCIL,
                                    &d->stencil, false);
            if (lg < 0) {
                return pvk_arena_short;
            }
            if (lg == 0) {
                if (!pvk_arena_alloc(pixels, &off, &map)) {
                    return "stencil load failed";
                }
                prospero_surf_plane_detile(&d->stencil, map);
                region = copy_region(k, PVK_ASPECT_STENCIL, off);
                g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, g_rt.ds.img,
                                          VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            }
        }
    }
take:
    /* Last, as a plane must not be left without a set. */
    for (i = 0; i <= RT_DEPTH; i++) {
        if ((moved & (1u << i)) && !rt_pick_take(cp, d, i, &pick[i])) {
            return "target move failed";
        }
    }
    if (stencil_moved && !rt_pick_stencil_take(cp, d, stencil_slot)) {
        return "stencil target move failed";
    }
    return NULL;
}

static const char *load_attachments(ProsperoGpuCp *cp, uint8_t vmid,
                                    VkCommandBuffer cmd, PvkDraw *d)
{
    PvkImgGift gift[8] = { { 0 } };
    PvkImgGift depth_gift = { 0 };
    ProsperoSurfPlane geo[8];
    ProsperoSurfPlane depth_geo = d->depth;
    const PvkRtSlot *slot = rt_cache_find(&d->fb);
    const char *why;
    uint64_t owner = 0;
    bool any = false;
    uint32_t i;

    if (gpu_frame_tracing()) {
        uint32_t used = 0;

        for (i = 0; i < rt_slots(); i++) {
            used += g_rt_cache[i].valid;
        }
        /* The set of targets, and whether a slot has it: 1, or pending 3. */
        gpu_frame_mark("rt-set",
                       d->fb.color_mask ? d->fb.cb[ctz32(d->fb.color_mask)].base
                                        : 0,
                       d->fb.z_base, (uint64_t)d->fb.width << 32 | d->fb.height,
                       used << 8 | (slot ? 1u | slot->pending << 1 : 0u));
    }
    for (i = 0; i < 8u; i++) {
        geo[i] = d->color[i];
        if ((d->fb.color_mask & (1u << i)) && !(slot && slot->pending) &&
            pvk_img_give(cp, vmid, &d->color[i], &gift[i])) {
            any = true;
            owner = gift[i].frame_owner;
        }
    }
    if (d->fb.z_base && !depth_converted(&d->fb) &&
        depth_samples(&d->fb) == 1u && !(slot && slot->pending) &&
        pvk_img_give(cp, vmid, &d->depth, &depth_gift)) {
        any = true;
        owner = depth_gift.frame_owner;
    }
    why = load_planes(cp, vmid, cmd, d, gift, &depth_gift);
    for (i = 0; i < 8u; i++) {
        if (gift[i].from && why) {
            d->color[i] = geo[i];       /* nothing of it but the geometry */
        }
        pvk_img_given(&gift[i], !why);
    }
    if (depth_gift.from && why) {
        d->depth = depth_geo;
    }
    pvk_img_given(&depth_gift, !why);
    if (any && !why) {
        d->newer = true;
        d->frame_owner = owner;
    }
    return why;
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

    g_rt.frame_owner = d->frame_owner;
    g_rt.key = d->fb;
    for (i = 0; i < 8u; i++) {
        g_rt.color[i].plane = d->color[i];
        memset(&d->color[i], 0, sizeof(d->color[i]));
    }
    g_rt.depth = d->depth;
    g_rt.stencil = d->stencil;
    memset(&d->depth, 0, sizeof(d->depth));
    memset(&d->stencil, 0, sizeof(d->stencil));
    /* What earlier targets left where this one has none. */
    for (i = 0; i < 8u; i++) {
        if (!(g_rt.key.color_mask & (1u << i))) {
            pvk_image_put(&g_rt.color[i].image);
        }
    }
    if (!g_rt.key.z_format) {
        pvk_image_put(&g_rt.ds);
    }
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

/*
 * The same buffer in both stages, stored to by the VS and perhaps by the PS:
 * the PS is bound to the VS's copy. Its own then stays as loaded, so that the
 * PS's write-back finds nothing to store.
 */
static bool stages_share_buffer(const PvkDraw *d, uint32_t vs, uint32_t ps)
{
    const RdnaSpirvBuffer *v = &d->vs.spv.buffers[vs];
    const RdnaSpirvBuffer *p = &d->ps.spv.buffers[ps];

    return v->written && !v->typed && !p->typed && !p->raw_ptr &&
           d->vs.buf[vs].base == d->ps.buf[ps].base &&
           d->vs.buf[vs].span == d->ps.buf[ps].span;
}

/* What a stage stores must not be anything else the draw uses. */
static const char *check_stage_writes(const PvkDraw *d, const PvkStage *s,
                                      const PvkStage *other)
{
    const ProsperoSurfPlane *att[8] = { NULL };
    bool use_rt = g_rt.resident && !memcmp(&g_rt.key, &d->fb, sizeof(d->fb));
    const ProsperoSurfPlane *z = d->fb.z_base ? (use_rt ? &g_rt.depth
                                                        : &d->depth) : NULL;
    const ProsperoSurfPlane *st = d->fb.s_base ? (use_rt ? &g_rt.stencil
                                                         : &d->stencil) : NULL;
    const char *why;
    uint32_t w, i;

    if (!stage_has_writes(s)) {
        return NULL;
    }
    if (!g_pvk.features[s == &d->ps ? PVK_FEAT_FRAGMENT_STORES
                                    : PVK_FEAT_VERTEX_STORES]) {
        return "no host stores from this graphics stage";
    }
    why = pvk_stage_check_aliasing(s);
    if (why) {
        return why;
    }
    for (i = 0; i < 8u; i++) {
        if (d->fb.color_mask & (1u << i)) {
            att[i] = use_rt ? &g_rt.color[i].plane : &d->color[i];
        }
    }
    for (w = 0; w < s->spv.nbuffers; w++) {
        const PvkStageBuffer *out = &s->buf[w];

        if (!s->spv.buffers[w].written) {
            continue;
        }
        if (set_overlaps(att, z, st, out->base, out->span)) {
            return "written buffer aliases an attachment";
        }
        if (ranges_overlap(out->base, out->span, d->index_start,
                           d->index_bytes)) {
            return "written buffer aliases index buffer";
        }
        for (i = 0; other && i < other->spv.nbuffers; i++) {
            static char amsg[128];

            if (!ranges_overlap(out->base, out->span, other->buf[i].base,
                                other->buf[i].span)) {
                continue;
            }
            if (s == &d->vs ? stages_share_buffer(d, w, i)
                            : stages_share_buffer(d, i, w)) {
                continue;
            }
            snprintf(amsg, sizeof(amsg), "written %s buffer aliases another "
                     "stage's (%u 0x%" PRIx64 "+0x%" PRIx64
                     ", %u raw=%u 0x%" PRIx64 "+0x%" PRIx64 ")",
                     s == &d->vs ? "VS" : "PS", w, out->base, out->span, i,
                     other->spv.buffers[i].raw_ptr ? 1u : 0u,
                     other->buf[i].base, other->buf[i].span);
            return amsg;
        }
        for (i = 0; other && i < other->spv.nimages; i++) {
            if (ranges_overlap(out->base, out->span, other->image[i].start,
                               other->image[i].span)) {
                return "written buffer aliases another stage's texture";
            }
        }
        for (i = 0; other && i < other->spv.nnodes; i++) {
            if (other->node_addr[i] &&
                ranges_overlap(out->base, out->span, other->node_addr[i], 4)) {
                return "written buffer aliases another stage's descriptors";
            }
        }
    }
    return NULL;
}

static const char *check_writes(const PvkDraw *d)
{
    const char *why = check_stage_writes(d, &d->vs, d->has_ps ? &d->ps : NULL);

    return why || !d->has_ps ? why : check_stage_writes(d, &d->ps, &d->vs);
}

#define PVK_FB_CACHE 256        /* replacing one waits for the host GPU */

typedef struct PvkFbEntry {
    VkFramebuffer fb;
    VkRenderPass pass;
    uint32_t nviews, width, height;
    VkImageView views[9];
} PvkFbEntry;

static PvkFbEntry g_fbs[PVK_FB_CACHE];
static uint16_t g_fb_hint[512];
static uint32_t g_fb_next;

static inline uint32_t fb_hint_idx(const VkFramebufferCreateInfo *fci)
{
    uint64_t h = (uint64_t)(uintptr_t)fci->renderPass * 0x9e3779b97f4a7c15ULL ^
                 (uint64_t)(uintptr_t)(fci->attachmentCount ?
                                       fci->pAttachments[0] : 0) *
                 0xc2b2ae3d27d4eb4fULL ^
                 (((uint64_t)fci->width << 32) | ((uint64_t)fci->height << 8) |
                  fci->attachmentCount);
    return (uint32_t)(h >> 55);
}

void pvk_fb_cache_drop(VkImageView view)
{
    uint32_t i, k;

    for (i = 0; i < PVK_FB_CACHE; i++) {
        for (k = 0; view && k < g_fbs[i].nviews; k++) {
            if (g_fbs[i].views[k] == view) {
                break;
            }
        }
        if (g_fbs[i].fb && (!view || k < g_fbs[i].nviews)) {
            pvk_defer_fb(g_fbs[i].fb);
            memset(&g_fbs[i], 0, sizeof(g_fbs[i]));
        }
    }
}

static VkFramebuffer fb_cache_get(const VkFramebufferCreateInfo *fci)
{
    static uint32_t last_fb;
    uint16_t *fh;
    PvkFbEntry *e;
    uint32_t i;

    if (last_fb < PVK_FB_CACHE) {
        e = &g_fbs[last_fb];
        if (e->fb && e->pass == fci->renderPass &&
            e->nviews == fci->attachmentCount && e->width == fci->width &&
            e->height == fci->height &&
            !memcmp(e->views, fci->pAttachments,
                    fci->attachmentCount * sizeof(VkImageView))) {
            return e->fb;
        }
    }
    fh = &g_fb_hint[fb_hint_idx(fci)];
    if (*fh < PVK_FB_CACHE) {
        e = &g_fbs[*fh];
        if (e->fb && e->pass == fci->renderPass &&
            e->nviews == fci->attachmentCount && e->width == fci->width &&
            e->height == fci->height &&
            !memcmp(e->views, fci->pAttachments,
                    fci->attachmentCount * sizeof(VkImageView))) {
            last_fb = *fh;
            return e->fb;
        }
    }
    for (i = 0; i < PVK_FB_CACHE; i++) {
        e = &g_fbs[i];
        if (e->fb && e->pass == fci->renderPass &&
            e->nviews == fci->attachmentCount && e->width == fci->width &&
            e->height == fci->height &&
            !memcmp(e->views, fci->pAttachments,
                    fci->attachmentCount * sizeof(VkImageView))) {
            *fh = (uint16_t)i;
            last_fb = i;
            return e->fb;
        }
    }
    i = g_fb_next;
    e = &g_fbs[i];
    g_fb_next = (g_fb_next + 1) % PVK_FB_CACHE;
    if (e->fb) {
        pvk_defer_fb(e->fb);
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
    *fh = (uint16_t)i;
    return e->fb;
}

typedef struct DrawSoft {
    uint64_t vs_pgm, ps_pgm;
    uint32_t width, height;
    bool resident;
    VkDeviceSize used;
    uint32_t hard;
} DrawSoft;

static DrawSoft g_draw_soft[1024];
static bool g_draw_soft_missed;

static DrawSoft *draw_soft_slot(const PvkDraw *d, bool resident)
{
    uint64_t ps = d->has_ps ? d->ps.pgm_addr : 0;
    uint64_t h = (d->vs.pgm_addr >> 8) * 0x9e3779b97f4a7c15ULL ^
                 (ps >> 8) * 0xc2b2ae3d27d4eb4fULL ^
                 (((uint64_t)d->fb.width << 32) |
                  ((uint64_t)d->fb.height << 1) | (uint64_t)resident) *
                 0x94d049bb133111ebULL;

    return &g_draw_soft[h >> 54];
}

static VkDeviceSize draw_soft_bytes(const PvkDraw *d, bool resident,
                                    VkDeviceSize est, VkDeviceSize hard)
{
    static int guess = -1;
    uint64_t ps = d->has_ps ? d->ps.pgm_addr : 0;
    DrawSoft *e = draw_soft_slot(d, resident);
    VkDeviceSize soft;

    if (guess < 0) {
        const char *v = getenv("PROSPERO_VK_ARENA_GUESS");

        guess = !g_strcmp0(v, "0") ? 0 : !g_strcmp0(v, "low") ? 2 : 1;
    }
    if (guess == 2 && pvk_arena_ring_on()) {
        if (g_draw_soft_missed) {
            g_draw_soft_missed = false;
            return hard;
        }
        return MIN(est, (VkDeviceSize)(64u << 10));
    }
    if (g_draw_soft_missed) {
        g_draw_soft_missed = false;
        return hard;
    }
    if (!guess || est < (VkDeviceSize)(32u << 20) || !pvk_arena_ring_on() ||
        e->vs_pgm != d->vs.pgm_addr || e->ps_pgm != ps ||
        e->width != d->fb.width || e->height != d->fb.height ||
        e->resident != resident) {
        return est;
    }
    if (e->hard) {
        e->hard--;
        return hard;
    }
    soft = e->used + e->used / 4u + (VkDeviceSize)(8u << 20);
    return MIN(soft, est);
}

static void draw_soft_learn(const PvkDraw *d, bool resident,
                            VkDeviceSize used, VkDeviceSize hard, bool missed)
{
    uint64_t ps = d->has_ps ? d->ps.pgm_addr : 0;
    DrawSoft *e = draw_soft_slot(d, resident);

    g_draw_soft_missed = missed;
    if (hard < (VkDeviceSize)(32u << 20) && !missed) {
        return;
    }
    if (e->vs_pgm != d->vs.pgm_addr || e->ps_pgm != ps ||
        e->width != d->fb.width || e->height != d->fb.height ||
        e->resident != resident) {
        *e = (DrawSoft){
            .vs_pgm = d->vs.pgm_addr,
            .ps_pgm = ps,
            .width = d->fb.width,
            .height = d->fb.height,
            .resident = resident,
        };
    }
    if (missed) {
        e->hard = 16;
    }
    e->used = MAX(used, e->used - e->used / 16u);
    gpu_frame_mark(missed ? "arena-short" : "arena-use", d->vs.pgm_addr, used,
                   hard, e->used);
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
    VkDeviceSize total, hard, soft, att_bytes = 0, index_off = 0;
    VkBuffer ind_args_buf = 0, ind_ib_buf = 0;
    VkDeviceSize ind_args_off = 0, ind_count_off = 0, ind_ib_off = 0;
    PvkIndirectCopy ind_args_copy = { 0 }, ind_count_copy = { 0 };
    PvkIndirectCopy ind_ib_copy = { 0 };
    VkFramebuffer fb = 0;
    VkPipeline pipe;
    VkCommandBuffer cmd;
    uint64_t pixels = (uint64_t)k->width * k->height;
    bool vs_writes = stage_has_writes(&d->vs);
    bool ps_writes = d->has_ps && stage_has_writes(&d->ps);
    bool want_query = !(d->db_count_control & 1u) && !d->probe;
    bool sync_after = false;
    bool was_missed = g_draw_soft_missed;
    PvkRtSlot *rt_hit = NULL;
    bool rt_hit_clean = false;
    VkDeviceSize arena_from;
    const char *why;
    uint8_t *map = NULL;
    uint32_t i, n = 0;

    VkDeviceSize idx_bytes = (d->non_indexed || d->indirect) ? 0
                             : (VkDeviceSize)d->nindices *
                               (d->idx_u16 ? 2u : 4u);

    pipe = pipeline_for(d, vs, ps, gs);
    if (!pipe) {
        return "host pipeline creation failed";
    }
    GPU_FRAME_SCOPE(preload_span, "draw-preload");
    pvk_op_begin();
    pvk_vtx_unpin(true);
    g_bind_target = k;
    total = pvk_stage_preload(cp, vmid, &d->vs) +
            (d->has_ps ? pvk_stage_preload(cp, vmid, &d->ps) : 0) +
            idx_bytes + 4096u;
    g_bind_target = NULL;
    if (d->has_ps && d->ps.pages_why) {
        return d->ps.pages_why;
    }
    if (!resident) {
        for (i = 0; i < 8u; i++) {
            if (!(k->color_mask & (1u << i)) || (d->hidden & (1u << i))) {
                continue;
            }
            att_bytes += pixels * d->color[i].bpe + 256u +
                         (d->color[i].sw_mode
                          ? pvk_plane_detile_bytes(&d->color[i])
                          : ROUND_UP(d->color[i].size, 4u) + PVK_ALIGN);
        }
        if (k->z_base) {
            att_bytes += host_depth_bytes(k) + 256u +
                         (d->depth.sw_mode
                          ? pvk_plane_detile_bytes(&d->depth)
                          : ROUND_UP(d->depth.size, 4u) + PVK_ALIGN);
        }
        if (k->s_base) {
            att_bytes += pixels + 256u +
                         (d->stencil.sw_mode
                          ? pvk_plane_detile_bytes(&d->stencil)
                          : ROUND_UP(d->stencil.size, 4u) + PVK_ALIGN);
        }
    }
    hard = total + att_bytes;
    if (!resident) {
        rt_hit = rt_cache_find(k);
        if (rt_hit && !rt_hit->storing && rt_hit->nruns > 0) {
            rt_hit_clean = !rt_hit->pending
                           ? !rt_slot_has_pending(rt_hit)
                           : !pvk_non_rt_pending_hit(rt_hit->run,
                                                     rt_hit->nruns);
        }
        if (!rt_hit_clean) {
            total = hard;
        }
    }
    soft = draw_soft_bytes(d, resident, total, hard);
    if (d->indirect) {
        const ProsperoDrawIndirect *req = d->indirect;

        /*
         * Keep the open batch intact when args/count/IB come from g_res,
         * g_idx_cache, or already-arrived host RAM (ordered by barriers inside
         * the same CB). Flush only if g_draw_args would wrap in-batch, or if
         * prepare triggers a pending RT/buffer sync (handled inside prepare).
         */
        if (pvk_draw_args_need_flush(d->indirect_args_bytes + 32u)) {
            pvk_batch_flush();
        }
        if (!pvk_indirect_copy_prepare(cp, vmid, req->args_va,
                                       d->indirect_args_bytes,
                                       &ind_args_copy)) {
            return "indirect draw args prepare failed";
        }
        if (req->count_va &&
            !pvk_indirect_copy_prepare(cp, vmid, req->count_va, 4,
                                       &ind_count_copy)) {
            pvk_indirect_copy_free(&ind_args_copy);
            return "indirect draw count prepare failed";
        }
        if (req->indexed &&
            !pvk_idx_buf_prepare(cp, vmid, d->index_start,
                                 d->indirect_idx_bytes, &ind_ib_copy,
                                 &ind_ib_buf, &ind_ib_off)) {
            pvk_indirect_copy_free(&ind_args_copy);
            pvk_indirect_copy_free(&ind_count_copy);
            return "indirect index buffer prepare failed";
        }
        {
            VkDeviceSize ind_cpu = 0;

            if (ind_args_copy.cpu_copy && ind_args_copy.bytes > 65536u) {
                ind_cpu += ind_args_copy.bytes + PVK_ALIGN;
            }
            if (ind_count_copy.cpu_copy && ind_count_copy.bytes > 65536u) {
                ind_cpu += ind_count_copy.bytes + PVK_ALIGN;
            }
            if (!ind_ib_buf && ind_ib_copy.cpu_copy &&
                ind_ib_copy.bytes > 65536u) {
                ind_cpu += ind_ib_copy.bytes + PVK_ALIGN;
            }
            if (ind_cpu) {
                hard += ind_cpu;
                soft = MAX(soft + ind_cpu, hard);
            }
        }
    }
    /*
     * Flush open batch before any draw that might abort (soft < hard),
     * switch targets (!resident, unless a clean cached RT hit needs no side
     * submits), write storage buffers, need one more occlusion query than
     * there are, or read what a dispatch in that batch leaves.
     */
    {
        bool rt_flush = !resident;

        if (rt_flush && !g_rt.resident) {
            PvkRtSlot *hit = rt_hit;
            bool clean = rt_hit_clean;

            if (d->indirect) {
                /* Indirect prepare may have synced or flushed RT state. */
                hit = rt_cache_find(k);
                clean = hit && !hit->storing && hit->nruns > 0 &&
                        (!hit->pending
                         ? !rt_slot_has_pending(hit)
                         : !pvk_non_rt_pending_hit(hit->run, hit->nruns));
            }
            if (clean) {
                if (!hit->pending) {
                    rt_flush = false;
                } else {
                    prospero_gpu_pending_bypass(true);
                    if (rt_slot_fast_same(cp, vmid, hit, d)) {
                        rt_flush = false;
                    }
                    prospero_gpu_pending_bypass(false);
                }
            }
        }
        if (rt_flush || vs_writes || ps_writes || soft < hard ||
            (want_query && pvk_batch_zpass_full()) ||
            pvk_batch_reads_left(cp, vmid, &d->vs) ||
            (d->has_ps && pvk_batch_reads_left(cp, vmid, &d->ps))) {
            pvk_batch_flush();
        }
    }
    if (!resident && k->z_format && depth_samples(k) != 1u) {
        pvk_batch_need_ms();
    }
    if (!resident || d->probe) {
        pvk_batch_end_pass();
    }
    if (!pvk_arena_reserve(soft)) {
        static char why_mem[80];

        pvk_indirect_copy_free(&ind_args_copy);
        pvk_indirect_copy_free(&ind_count_copy);
        pvk_indirect_copy_free(&ind_ib_copy);
        snprintf(why_mem, sizeof(why_mem), "host buffer allocation failed (%"
                 PRIu64 " MiB)", (uint64_t)soft >> 20);
        return why_mem;
    }
    gpu_frame_end(&preload_span);
    pvk_arena_refused_clear();
    arena_from = g_pvk.arena_used;

    cmd = pvk_batch_begin();
    g_bind_target = k;
    int64_t bind_t = prospero_gpu_prof_now();
    GPU_FRAME_SCOPE(bind_span, "draw-bind");
    why = pvk_stage_bind(cp, vmid, cmd, &d->vs, 0);
    if (!why && d->has_ps) {
        why = pvk_stage_bind(cp, vmid, cmd, &d->ps, 1);
    }
    g_bind_target = NULL;
    gpu_frame_end(&bind_span);
    prospero_gpu_prof_add(PROSPERO_PROF_DRAW_BIND, bind_t);
    if (!why && vs_writes && d->has_ps) {
        uint32_t w;
        for (w = 0; w < d->vs.spv.nbuffers; w++) {
            for (i = 0; i < d->ps.spv.nbuffers; i++) {
                if (stages_share_buffer(d, w, i)) {
                    pvk_stage_rebind_buffer(1, i, &d->vs.buf[w]);
                }
            }
        }
    }
    if (!why && idx_bytes) {
        if (!pvk_arena_alloc(idx_bytes, &index_off, &map)) {
            why = "arena exhausted";
        } else if (d->idx_direct &&
                   !prospero_cp_mem_rw(cp, vmid, d->index_start, map,
                                       idx_bytes, false)) {
            why = "index buffer read fault";
        }
    }
    if (!why && !resident) {
        GPU_FRAME_SCOPE(load_span, "rt-load");
        int64_t load_t = prospero_gpu_prof_now();

        why = load_attachments(cp, vmid, cmd, d);
        prospero_gpu_prof_add(PROSPERO_PROF_RT_LOAD, load_t);
    }
    if (!why && d->indirect) {
        const ProsperoDrawIndirect *req = d->indirect;

        ind_args_buf = pvk_draw_args_alloc(d->indirect_args_bytes,
                                           &ind_args_off);
        if (!ind_args_buf ||
            !pvk_indirect_copy_record(cmd, &ind_args_copy, ind_args_buf,
                                      ind_args_off)) {
            why = "indirect draw args copy failed";
        } else if (req->count_va) {
            VkBuffer cbuf = pvk_draw_args_alloc(4, &ind_count_off);
            if (!cbuf || cbuf != ind_args_buf ||
                !pvk_indirect_copy_record(cmd, &ind_count_copy, cbuf,
                                          ind_count_off) ||
                !pvk_draw_count_clamp(cmd, ind_count_off, req->max_count)) {
                why = "indirect draw count copy failed";
            }
        }
        if (!why && req->indexed && !ind_ib_buf &&
            !pvk_idx_buf_record(cp, vmid, cmd, d->index_start,
                                d->indirect_idx_bytes, &ind_ib_copy,
                                &ind_ib_buf, &ind_ib_off)) {
            why = "indirect index buffer bind failed";
        }
        if (!why) {
            pvk_barrier(cmd, PVK_STAGE_TRANSFER | PVK_STAGE_COMPUTE,
                        PVK_STAGE_DRAW_INDIRECT | PVK_STAGE_VERTEX_INPUT,
                        PVK_ACCESS_TRANSFER_WRITE | PVK_ACCESS_SHADER_WRITE,
                        PVK_ACCESS_INDIRECT_READ | PVK_ACCESS_INDEX_READ);
        }
    }
    pvk_indirect_copy_free(&ind_args_copy);
    pvk_indirect_copy_free(&ind_count_copy);
    pvk_indirect_copy_free(&ind_ib_copy);
    if (why && pvk_arena_refused() && (soft < hard || !was_missed)) {
        why = pvk_arena_short;
    }
    draw_soft_learn(d, resident, why ? hard : g_pvk.arena_used - arena_from,
                    hard, why == pvk_arena_short);
    if (hard >= 32u << 20) {
        gpu_frame_mark("arena-draw", d->vs.pgm_addr,
                       g_pvk.arena_used - arena_from, soft, hard);
    }
    if (!why) {
        if (resident && g_rt.fb && g_rt.fb_pass == d->pipe.pass) {
            fb = g_rt.fb;
        } else {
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
            } else if (resident) {
                g_rt.fb = fb;
                g_rt.fb_pass = d->pipe.pass;
            }
        }
    }
    if (why == pvk_arena_short) {
        /* Abort before emitting GPU side effects; reset CB without waiting. */
        pvk_abort_cmd(arena_from);
        if (!resident) {
            if (d->newer) {
                make_resident(d, true);
            } else {
                for (i = 0; i < 8u; i++) {
                    if ((k->color_mask & (1u << i)) &&
                        g_rt.color[i].image.img) {
                        g_rt.color[i].image.undefined = true;
                    }
                }
                if (k->z_format && g_rt.ds.img) {
                    g_rt.ds.undefined = true;
                }
            }
        }
        return why;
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
    sync_after = d->probe ||
                 (vs_writes && pvk_stage_needs_writeback(&d->vs)) ||
                 (ps_writes && pvk_stage_needs_writeback(&d->ps));

    if (prospero_capturing(vmid)) {
        prospero_capture_words("indices", 0, d->indices, d->nindices);
    }
    if (idx_bytes && !d->idx_direct) {
        memcpy(map, d->idx_u16 ? (const void *)d->indices16
                               : (const void *)d->indices, idx_bytes);
    }
    rbi.framebuffer = fb;
    if (resident && writes_rt) {
        g_rt.drawn = true;
    }
    if (pvk_batch_pass_open() && !pvk_batch_pass_matches(fb, d->pipe.pass)) {
        pvk_batch_end_pass();
    }
    if (!pvk_batch_pass_open()) {
        if (!resident || pvk_batch_consume_compute()) {
            pvk_barrier_gpu_only(cmd);
        } else {
            pvk_barrier_transfer_to_gfx(cmd);
        }
        g_pvk.cmd_begin_pass(cmd, &rbi, 0 /* INLINE */);
        pvk_batch_pass_opened(fb, d->pipe.pass);
    }
    pvk_batch_bind_gfx_state(cmd, pipe, &d->viewport, &d->scissor);
    g_pvk.cmd_bind_sets(cmd, 0, g_pvk.pipeline_layout, 0, 1, &g_pvk.sets[0],
                        0, NULL);
    if (d->has_ps) {
        g_pvk.cmd_bind_sets(cmd, 0, g_pvk.pipeline_layout, 1, 1,
                            &g_pvk.sets[1], 0, NULL);
    }
    if (d->indirect) {
        if (d->indirect->indexed) {
            g_pvk.cmd_bind_index(cmd, ind_ib_buf, ind_ib_off,
                                 d->idx_u16 ? 0 /* UINT16 */ : 1 /* UINT32 */);
        }
    } else if (!d->non_indexed) {
        g_pvk.cmd_bind_index(cmd, g_pvk.arena.buf, index_off,
                             d->idx_u16 ? 0 /* UINT16 */ : 1 /* UINT32 */);
    }
    if (want_query) {
        g_pvk.cmd_begin_query(cmd, g_pvk.query, g_pvk.nqueries,
                              g_pvk.features[PVK_FEAT_PRECISE_QUERY] ? 1u : 0u);
    }
    pvk_checkpoint(cmd, (d->has_ps ? &d->ps : &d->vs)->pgm_addr |
                        (uint64_t)vmid << 56);
    if (d->indirect) {
        const ProsperoDrawIndirect *req = d->indirect;

        gpu_frame_mark("draw-indirect", d->vs.pgm_addr, req->args_va,
                       req->count_va, req->max_count);
        if (req->count_va) {
            if (req->indexed) {
                g_pvk.cmd_draw_indexed_indirect_count(cmd, ind_args_buf,
                                                      ind_args_off,
                                                      ind_args_buf,
                                                      ind_count_off,
                                                      req->max_count,
                                                      d->indirect_stride);
            } else {
                g_pvk.cmd_draw_indirect_count(cmd, ind_args_buf, ind_args_off,
                                              ind_args_buf, ind_count_off,
                                              req->max_count,
                                              d->indirect_stride);
            }
        } else if (req->indexed) {
            g_pvk.cmd_draw_indexed_indirect(cmd, ind_args_buf, ind_args_off,
                                            req->max_count, d->indirect_stride);
        } else {
            g_pvk.cmd_draw_indirect(cmd, ind_args_buf, ind_args_off,
                                    req->max_count, d->indirect_stride);
        }
    } else if (d->non_indexed) {
        g_pvk.cmd_draw(cmd, d->nindices, d->instances, 0, 0);
    } else {
        g_pvk.cmd_draw_indexed(cmd, d->nindices, d->instances, 0, 0, 0);
    }
    if (want_query) {
        g_pvk.cmd_end_query(cmd, g_pvk.query, g_pvk.nqueries++);
    }
    if (vs_writes || ps_writes || sync_after ||
        !pvk_batch_is_open()) {
        if (pvk_batch_pass_open()) {
            pvk_batch_end_pass();
        } else if (!pvk_batch_is_open()) {
            g_pvk.cmd_end_pass(cmd);
        }
    }
    if (vs_writes || ps_writes) {
        pvk_barrier_gpu_only(cmd);
        pvk_batch_leaves();
        if (sync_after) {
            pvk_batch_mark_host_writes();
        }
    }
    if (d->has_ps && d->ps.learned && !d->probe) {
        pvk_learned_later(&d->ps);
    }
    int64_t gpu_t = prospero_gpu_prof_now();
    /* DB_COUNT_CONTROL bit 0: ZPASS_INCREMENT_DISABLE */
    bool submitted = pvk_batch_op_done(want_query ? cp : NULL, sync_after);
    if (submitted && sync_after) {
        submitted = pvk_drain();        /* read back below */
    }
    prospero_gpu_prof_add(PROSPERO_PROF_DRAW_GPU, gpu_t);
    if (!submitted) {
        pvk_fb_cache_drop(0);
        if (d->newer) {
            make_resident(d, true);     /* reported when written back */
        }
        return "host queue submission failed";
    }
    if (writes_rt) {
        d->frame_owner = gpu_frame_owner();
        if (resident) {
            g_rt.frame_owner = d->frame_owner;
        }
    }
    if (vs_writes || ps_writes) {
        int64_t t = g_get_monotonic_time();

        if (vs_writes) {
            pvk_stage_kept(&d->vs);
            pvk_stage_writeback(cp, vmid, &d->vs);
        }
        if (ps_writes) {
            pvk_stage_kept(&d->ps);
            pvk_stage_writeback(cp, vmid, &d->ps);
        }
        t = (g_get_monotonic_time() - t) / 1000;
        if (t >= 50) {
            qemu_log("prospero-vk: SLOW store of a draw's memory "
                     "%" PRId64 "ms\n", t);
        }
        pvk_textures_invalidate();
    }
    if (!resident) {
        make_resident(d, writes_rt);
    }
    return d->probe ? pvk_learned_check(cp, vmid, &d->ps) : NULL;
}

/*
 * perf-max: draws that did not ask their pixels first (pvk_learned_trusted)
 * and those that followed in the same targets. A pixel that missed something
 * left nothing. pvk_draw_sure() waits once for all of them, before anything
 * else sees the targets or changes memory; if one missed something, all are
 * drawn again in the same order, asking first. redo_exact() says of which
 * draws that gives exactly the picture it would have been.
 */
#define PVK_REDO 64u

typedef struct PvkRedo {
    CpPipelineState st;
    uint64_t index_addr;
    uint32_t index_count;
    uint8_t vmid;
    bool has_index_buf;
} PvkRedo;

static struct {
    PvkRedo *draw;
    uint32_t n;
    ProsperoGpuCp *cp;
    PvkFbKey fb;
    PvkPipeKey pipe;            /* only what redo_same() compares */
    uint32_t mrt;
    bool drawing;               /* inside pvk_try_draw() */
    bool again;                 /* repeating: every draw asks */
} g_redo;

static const char pvk_redo_first[] = "earlier draws have to be repeated first";

/*
 * Without blending the last draw that passes in a pixel decides. Drawn again,
 * it passes again where the depth test lets equal depths pass, and the
 * earlier ones that it hid fail or are drawn over again.
 */
static bool redo_exact(const PvkDraw *d)
{
    const PvkPipeKey *k = &d->pipe;
    const VkStencilOpState *s[2] = { &k->stencil_front, &k->stencil_back };
    uint32_t i;

    if (!d->has_ps || stage_has_writes(&d->vs) || stage_has_writes(&d->ps)) {
        return false;
    }
    for (i = 0; i < 8u; i++) {
        if ((d->fb.color_mask & (1u << i)) && k->blend[i].blendEnable) {
            return false;
        }
    }
    if (k->depth_test && k->depth_write && k->depth_func != 2u /* EQUAL */ &&
        k->depth_func != 3u /* LESS_OR_EQUAL */ &&
        k->depth_func != 6u /* GREATER_OR_EQUAL */) {
        return false;
    }
    for (i = 0; k->stencil_test && i < 2u; i++) {
        /* KEEP, ZERO, REPLACE, and only where the pixel shows */
        if (s[i]->writeMask && (s[i]->compareOp != 7u || s[i]->passOp > 2u ||
                                s[i]->depthFailOp)) {
            return false;
        }
    }
    return true;
}

/* Does this draw change the same things in the same way as the others? */
static bool redo_same(const PvkDraw *d)
{
    const PvkPipeKey *k = &d->pipe, *o = &g_redo.pipe;

    return g_redo.n < PVK_REDO && redo_exact(d) &&
           !memcmp(&d->fb, &g_redo.fb, sizeof(d->fb)) &&
           (d->fb.color_mask & d->ps.spv.mrt_all) == g_redo.mrt &&
           k->depth_test == o->depth_test && k->depth_write == o->depth_write &&
           k->depth_func == o->depth_func &&
           k->stencil_test == o->stencil_test &&
           !memcmp(&k->stencil_front, &o->stencil_front,
                   sizeof(k->stencil_front)) &&
           !memcmp(&k->stencil_back, &o->stencil_back,
                   sizeof(k->stencil_back)) &&
           !memcmp(k->blend, o->blend, sizeof(k->blend));
}

/* The first of them is about to be drawn. */
static void redo_open(ProsperoGpuCp *cp, const PvkDraw *d)
{
    if (!g_redo.draw) {
        g_redo.draw = g_new(PvkRedo, PVK_REDO);
    }
    g_redo.n = 0;
    g_redo.cp = cp;
    g_redo.fb = d->fb;
    g_redo.pipe = d->pipe;
    g_redo.mrt = d->fb.color_mask & d->ps.spv.mrt_all;
    pvk_learned_missed = false;
    pvk_redo_samples = 0;
    pvk_redo_count = true;
}

/* Waits. True: they were all right, and are forgotten. */
static bool redo_right(void)
{
    GPU_FRAME_SCOPE(sure_span, "draw-sure");

    /* A lost device is reported by whoever needs the targets. */
    if (pvk_drain() && pvk_learned_missed) {
        return false;
    }
    pvk_redo_count = false;
    return true;
}

bool pvk_draw_sure(ProsperoGpuCp *cp)
{
    uint32_t i, n = g_redo.n;
    bool ok = true;

    /*
     * A draw being prepared settles this itself, at a point where it can
     * start over: it only reads targets here that are none of these.
     */
    if (likely(!pvk_redo_count) || g_redo.drawing || g_redo.again ||
        redo_right()) {
        return true;
    }
    cp = g_redo.cp;
    prospero_cp_zpass_add(cp, -pvk_redo_samples);
    pvk_redo_count = false;
    gpu_frame_mark("draw-again", n, g_redo.fb.color_mask, g_redo.fb.width,
                   g_redo.fb.cb[0].base);
    g_redo.again = true;
    for (i = 0; i < n; i++) {
        const PvkRedo *r = &g_redo.draw[i];

        ok &= pvk_draw_again(cp, r->vmid, &r->st, r->index_count,
                             r->has_index_buf, r->index_addr);
    }
    g_redo.again = false;
    return ok;
}

/* The same draw without a trace in any target */
static PvkPipeKey probe_pipe(const PvkPipeKey *k)
{
    PvkPipeKey p = *k;
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(p.blend); i++) {
        p.blend[i].colorWriteMask = 0;
    }
    p.depth_write = 0;
    p.stencil_front.writeMask = p.stencil_back.writeMask = 0;
    return p;
}

/*
 * The colour targets of which this draw leaves nothing: one triangle over all
 * of the viewport, the viewport and the scissor over all of the target, and
 * no test, blending or mask that keeps what was there. RE3 loaded 4K targets
 * for such passes only to draw over them.
 */
static inline uint32_t draw_index_at(const PvkDraw *d, uint32_t i)
{
    return d->non_indexed ? i
           : d->idx_u16 ? (uint32_t)lduw_le_p(d->indices16 + i)
           : d->indices[i];
}

static uint32_t hidden_targets(const CpPipelineState *st, const PvkDraw *d,
                               uint32_t prim)
{
    const PvkPipeKey *k = &d->pipe;
    const VkViewport *v = &d->viewport;
    float y0 = MIN(v->y, v->y + v->height), y1 = MAX(v->y, v->y + v->height);
    uint32_t i, mask = 0;

    if (prim != 4u || d->nindices != 3u || d->instances != 1u || d->has_gs ||
        !d->has_ps || d->probe || d->ps.learned || !d->vs.spv.covers ||
        k->cull || draw_index_at(d, 0) != 0 || draw_index_at(d, 1) != 1u ||
        draw_index_at(d, 2) != 2u || depth_samples(&d->fb) != 1u) {
        return 0;
    }
    if (v->x > 0.0f || y0 > 0.0f || v->x + v->width < (float)d->fb.width ||
        y1 < (float)d->fb.height || d->scissor.offset.x || d->scissor.offset.y ||
        d->scissor.extent.width != d->fb.width ||
        d->scissor.extent.height != d->fb.height) {
        return 0;
    }
    if ((k->depth_test && k->depth_func != 7u /* ALWAYS */) ||
        (k->stencil_test && (k->stencil_front.compareOp != 7u ||
                             k->stencil_back.compareOp != 7u)) ||
        (st->db_shader_control & (1u << 8))) {
        return 0;               /* exports a mask of samples */
    }
    for (i = 0; i < 8u; i++) {
        if ((d->fb.color_mask & d->ps.spv.mrt_all & (1u << i)) &&
            !k->blend[i].blendEnable && k->blend[i].colorWriteMask == 0xfu) {
            mask |= 1u << i;
        }
    }
    return mask;
}

static bool indirect_loc_used(const PvkDraw *d, const CpPipelineState *st,
                              uint32_t loc)
{
    uint32_t off = loc & 0xffffu;
    uint32_t reg, ps_nuser;

    if (!off) {
        return false;
    }
    reg = 0x2c00u + off;
    if (!g_pvk.has_draw_params) {
        CpVertexStage vs;
        uint32_t vs_base, vs_nuser;

        prospero_cp_vertex_stage(st, &vs);
        vs_base = vs.ngg ? 0x2c8cu : 0x2c4cu;
        vs_nuser = ((vs.rsrc2 >> 1) & 0x1fu) | (((vs.rsrc2 >> 27) & 1u) << 5);
        vs_nuser = MIN(vs_nuser, (uint32_t)RDNA_SPIRV_MAX_USER);
        if (reg >= vs_base && reg < vs_base + vs_nuser) {
            return true;
        }
    }
    if (d->has_ps) {
        ps_nuser = ((st->ps_rsrc2 >> 1) & 0x1fu) |
                   (((st->ps_rsrc2 >> 27) & 1u) << 5);
        ps_nuser = MIN(ps_nuser, (uint32_t)RDNA_SPIRV_MAX_USER);
        if (reg >= 0x2c0cu && reg < 0x2c0cu + ps_nuser) {
            return true;
        }
    }
    return false;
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
    bool resident, trusted;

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
    if (d->indirect && prim == 19u) {
        return "indirect quad list";
    }
    if (((su >> 3) & 3u) &&
        (((su >> 5) & 7u) != 2u || ((su >> 8) & 7u) != 2u)) {
        return "point or line polygon mode";
    }
    d->instances = MAX(1u, st->num_instances);
    if (!d->indirect) {
        if (index_count > PVK_MAX_INDICES ||
            (uint64_t)index_count * d->instances > PVK_MAX_INDICES) {
            return "draw exceeds the vertex cap";
        }
        if (index_count < 3u) {
            *skip = "short-draw";
            return NULL;
        }
    }
    if (!g_pvk.features[PVK_FEAT_DEPTH_CLAMP]) {
        return "no host depth clamp";
    }

    d->fb.vmid = vmid;
    if (has_index_buf) {
        d->pick_key = index_addr ^ (uint64_t)st->draw_base_vertex << 40;
    }
    why = plan_attachments(st, d, cb_mode);
    if (why) {
        return why;
    }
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
        GPU_FRAME_SCOPE(compile_span, "draw-compile");
        int64_t comp_t = prospero_gpu_prof_now();

        why = compile_shaders(cp, vmid, st, d, prim);
        prospero_gpu_prof_add(PROSPERO_PROF_DRAW_COMPILE, comp_t);
    }
    if (!why && d->indirect) {
        const ProsperoDrawIndirect *req = d->indirect;

        if (indirect_loc_used(d, st, req->vtx_loc) ||
            indirect_loc_used(d, st, req->inst_loc) ||
            indirect_loc_used(d, st, req->draw_loc)) {
            return "indirect draw uses user SGPR";
        }
        d->non_indexed = !req->indexed;
        d->idx_u16 = (d->indirect_idx_size == 2u);
        d->index_start = req->indexed ? st->index_base : 0;
        d->index_bytes = req->indexed ? d->indirect_idx_bytes : 0;
        d->nindices = 3u;
    } else if (!why) {
        GPU_FRAME_SCOPE(index_span, "draw-indices");

        why = build_indices(cp, vmid, st, d, prim, index_count, has_index_buf,
                            index_addr);
    }
    if (why) {
        return why;
    }
    if (!d->indirect && !d->nindices) {
        *skip = "empty-indices";
        return NULL;
    }

    d->pipe.topology = (prim == 6u ? 4u : prim == 5u ? 5u : 3u) |
                       (d->indirect_prim_restart ? 0x80000000u : 0u);
    d->pipe.cull = prim == 17u ? 0u : su & 3u;
    d->pipe.front_face = (su >> 2) & 1u;
    /* Check active attachments before creating a pass on the host. */
    for (i = 0; i < ARRAY_SIZE(d->fb.format); i++) {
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
    d->hidden = d->indirect ? 0 : hidden_targets(st, d, prim);
    d->pipe.pass = render_pass_for(&d->fb, &d->pipe.ncolor);
    if (d->pipe.pass == PVK_UNUSED) {
        return "render pass creation failed";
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
    gpu_frame_mark("shader", d->pipe.ps_hash, d->pipe.vs_hash,
                   d->pipe.gs_hash, (d->fb.color_mask & 1u) ?
                   d->fb.cb[0].base : 0);
    if (d->has_ps && d->ps.learned) {
        if (!g_pvk.features[PVK_FEAT_FRAGMENT_STORES] ||
            stage_has_writes(&d->vs) || stage_has_writes(&d->ps)) {
            return "textures or pointers chosen per pixel, and stores";
        }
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
    }
    if (pvk_redo_count &&
        (!resident || !redo_same(d) ||
         stage_reads_resident(&d->vs, old, old_z, old_s) ||
         stage_reads_resident(&d->ps, old, old_z, old_s) ||
         set_overlaps(old, old_z, old_s, d->index_start, d->index_bytes)) &&
        !redo_right()) {
        return pvk_redo_first;
    }
    if (d->indirect && pvk_redo_count) {
        return "indirect draw during redo";
    }
    if (g_rt.resident) {
        bool ind_overlaps = d->indirect &&
            (set_overlaps(old, old_z, old_s, d->indirect->args_va,
                          d->indirect_args_bytes) ||
             (d->indirect->count_va &&
              set_overlaps(old, old_z, old_s, d->indirect->count_va, 4)));
        if (!resident || ind_overlaps ||
            stage_reads_resident(&d->vs, old, old_z, old_s) ||
            (d->has_ps && stage_reads_resident(&d->ps, old, old_z, old_s)) ||
            set_overlaps(old, old_z, old_s, d->index_start, d->index_bytes)) {
            uint64_t start = d->index_start, bytes = d->index_bytes;
            bool flushed;
            GPU_FRAME_SCOPE(settle_span, "draw-settle");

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
            if (!why && !d->indirect && bytes) {
                g_free(d->indices);
                g_free(d->indices16);
                d->indices = NULL;
                d->indices16 = NULL;
                d->non_indexed = false;
                d->idx_u16 = false;
                why = build_indices(cp, vmid, st, d, prim, index_count,
                                    has_index_buf, start);
            }
            if (why) {
                return why;
            }
        }
    }
    why = check_writes(d);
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
    trusted = d->has_ps && d->ps.learned && !g_redo.again &&
              pvk_learned_trusted(&d->ps) && redo_exact(d);
    if (d->has_ps && d->ps.learned && !trusted) {
        if (d->indirect) {
            return "indirect draw needs probe";
        }
        PvkPipeKey real = d->pipe;

        /*
         * Pixels say which textures and pages they need, until they have them
         * all. With the depth test as it is but nothing written, these are the
         * pixels of the draw and maybe some that it hides itself. A program
         * that keeps having them is drawn at once and asked later, see g_redo:
         * RE3 asked 36 times a frame and never learned a thing, for 65 ms.
         */
        d->pipe = probe_pipe(&real);
        d->probe = true;
        why = record_and_run(cp, vmid, d, resident, vs, ps, gs);
        d->pipe = real;
        d->probe = false;
        if (why) {
            return why;
        }
        resident = g_rt.resident && !memcmp(&g_rt.key, &d->fb, sizeof(d->fb));
    }
    if (trusted && !pvk_redo_count && !pvk_learned_sure(&d->ps)) {
        if (d->indirect) {
            return "indirect draw needs redo";
        }
        redo_open(cp, d);
    }
    why = record_and_run(cp, vmid, d, resident, vs, ps, gs);
    if (!why && pvk_redo_count) {
        PvkRedo *r = &g_redo.draw[g_redo.n++];

        r->st = *st;
        r->vmid = vmid;
        r->index_count = index_count;
        r->has_index_buf = has_index_buf;
        r->index_addr = index_addr;
    }
    return why;
}

static PvkDraw g_draw_pool[2];
static uint32_t g_draw_pool_depth;

static void draw_reset_header(PvkDraw *d)
{
    /* Only zero the ~100 KiB RdnaSpirvModule gs when a prior draw used GS. */
    if (d->has_gs) {
        memset(&d->gs, 0, sizeof(d->gs));
    }
    if (d->planes_used) {
        memset(d->color, 0, sizeof(d->color));
        memset(&d->depth, 0, sizeof(d->depth));
        memset(&d->stencil, 0, sizeof(d->stencil));
    }
    memset(&d->has_ps, 0,
           offsetof(PvkDraw, color) - offsetof(PvkDraw, has_ps));
    pvk_stage_reset(&d->vs);
    pvk_stage_reset(&d->ps);
}

static void indirect_log_reject(const char *why,
                                const ProsperoDrawIndirect *req,
                                const CpPipelineState *st)
{
    static const char *logged[16];
    static uint32_t nlogged;
    uint32_t li;

    for (li = 0; li < nlogged && logged[li] != why; li++) {
    }
    if (li == nlogged && nlogged < ARRAY_SIZE(logged)) {
        logged[nlogged++] = why;
        qemu_log("prospero-vk: DRAW_INDIRECT fallback (idx=%d cnt=%d max=%u "
                 "stride=%u vtx=0x%x inst=0x%x draw=0x%x ib_sz=%u "
                 "reset=0x%x prim=%u): %s\n", (int)req->indexed,
                 (int)(req->count_va != 0), req->max_count, req->stride,
                 req->vtx_loc, req->inst_loc, req->draw_loc,
                 st->index_buffer_size, st->vgt_reset_en,
                 st->vgt_prim_type & 0x3fu, why);
    }
}

int pvk_try_draw_indirect(ProsperoGpuCp *cp, uint8_t vmid,
                          const CpPipelineState *st,
                          const ProsperoDrawIndirect *req,
                          const char **why_out, bool *writeback_failed)
{
    uint32_t min_stride = req->indexed ? 20u : 16u;
    uint32_t stride, restart, idx_size = 0;
    uint64_t args_bytes, idx_bytes = 0;
    bool prim_restart = false;
    const char *why = NULL, *skip = NULL;
    bool pooled, again;
    PvkDraw *d;

    if (!req->max_count) {
        return 1;
    }
    if (!g_pvk.cmd_draw_indirect || !g_pvk.cmd_draw_indexed_indirect ||
        !g_pvk.features[PVK_FEAT_DRAW_INDIRECT_FIRST_INST]) {
        indirect_log_reject("no host draw indirect", req, st);
        return 0;
    }
    if (req->count_va &&
        (!g_pvk.has_draw_indirect_count || !g_pvk.cmd_draw_indirect_count ||
         !g_pvk.cmd_draw_indexed_indirect_count)) {
        indirect_log_reject("no host draw indirect count", req, st);
        return 0;
    }
    if (req->max_count > 1u && !g_pvk.features[PVK_FEAT_MULTI_DRAW_INDIRECT]) {
        indirect_log_reject("no host multi draw indirect", req, st);
        return 0;
    }
    stride = req->max_count > 1u ? req->stride : min_stride;
    if ((req->args_va & 3u) || (req->count_va & 3u) || stride < min_stride ||
        (stride & 3u) || req->max_count > 4096u) {
        indirect_log_reject("alignment or stride", req, st);
        return 0;
    }
    args_bytes = (uint64_t)(req->max_count - 1u) * stride + min_stride;
    if (args_bytes > (256u << 10)) {
        indirect_log_reject("args exceed 256 KiB", req, st);
        return 0;
    }
    if (req->indexed) {
        uint32_t prim = st->vgt_prim_type & 0x3fu;

        idx_size = prospero_cp_index_size(st);
        if ((idx_size != 2u && idx_size != 4u) ||
            !st->index_base || (st->index_base & (idx_size - 1u))) {
            indirect_log_reject("index format or alignment", req, st);
            return 0;
        }
        if (prospero_cp_restart_index(st, &restart)) {
            uint32_t max_idx = idx_size == 2u ? 0xffffu : 0xffffffffu;

            if (restart == max_idx &&
                (prim == 6u || prim == 5u ||
                 (prim == 4u && g_pvk.has_list_restart))) {
                prim_restart = true;
            } else {
                indirect_log_reject("custom restart index", req, st);
                return 0;
            }
        }
        if (st->index_buffer_size) {
            idx_bytes = (uint64_t)st->index_buffer_size * idx_size;
        } else {
            idx_bytes = pvk_res_buf_span_at(vmid, st->index_base);
        }
        if (!idx_bytes || idx_bytes > (64u << 20)) {
            indirect_log_reject("index buffer size", req, st);
            return 0;
        }
    }
    pooled = g_draw_pool_depth < ARRAY_SIZE(g_draw_pool);
    d = pooled ? &g_draw_pool[g_draw_pool_depth++] : g_new0(PvkDraw, 1);
    for (uint32_t tries = 1;; tries++) {
        draw_reset_header(d);
        d->indirect = req;
        d->indirect_stride = stride;
        d->indirect_args_bytes = (uint32_t)args_bytes;
        d->indirect_idx_size = idx_size;
        d->indirect_idx_bytes = idx_bytes;
        d->indirect_prim_restart = prim_restart;
        g_redo.drawing = true;
        why = prepare_and_run(cp, vmid, st, d, 0, req->indexed,
                              req->indexed ? st->index_base : 0,
                              &skip, writeback_failed);
        g_redo.drawing = false;
        again = tries < 8u && !*writeback_failed && why == pvk_arena_short;
        if (d->planes_used) {
            for (uint32_t i = 0; i < 8u; i++) {
                prospero_surf_plane_free(&d->color[i]);
            }
            prospero_surf_plane_free(&d->depth);
            prospero_surf_plane_free(&d->stencil);
        }
        pvk_stage_release(&d->vs);
        pvk_stage_release(&d->ps);
        rdna_spirv_free(&d->gs);
        g_free(d->indices);
        g_free(d->indices16);
        d->indices = NULL;
        d->indices16 = NULL;
        d->indirect = NULL;
        if (!again) {
            if (pooled) {
                g_draw_pool_depth--;
            } else {
                g_free(d);
            }
            if (why_out) {
                *why_out = why;
            }
            if (!why && !*writeback_failed) {
                static bool logged_ok;
                if (!logged_ok) {
                    logged_ok = true;
                    qemu_log("prospero-vk: DRAW_INDIRECT running on GPU "
                             "(idx=%d cnt=%d max=%u stride=%u vtx=0x%x "
                             "inst=0x%x draw=0x%x restart=%d)\n",
                             (int)req->indexed, (int)(req->count_va != 0),
                             req->max_count, stride, req->vtx_loc,
                             req->inst_loc, req->draw_loc, (int)prim_restart);
                }
            }
            if (why && !*writeback_failed) {
                indirect_log_reject(why, req, st);
            }
            return *writeback_failed ? -1 : (!why ? 1 : 0);
        }
    }
}

const char *pvk_try_draw(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, uint32_t index_count,
                         bool has_index_buf, uint64_t index_addr,
                         const char **skip, bool *writeback_failed)
{
    const char *why;
    bool again;
    bool pooled = g_draw_pool_depth < ARRAY_SIZE(g_draw_pool);
    PvkDraw *d = pooled ? &g_draw_pool[g_draw_pool_depth++] : g_new0(PvkDraw, 1);

    for (uint32_t tries = 1;; tries++) {
        draw_reset_header(d);
        g_redo.drawing = true;
        why = prepare_and_run(cp, vmid, st, d, index_count, has_index_buf,
                              index_addr, skip, writeback_failed);
        g_redo.drawing = false;
        again = tries < 64u && !*writeback_failed &&
                (why == pvk_redo_first || pvk_learned_retry(&d->ps, why));
        if (!again) {
            pvk_learned_done(&d->ps);
        }
        if (d->planes_used) {
            for (uint32_t i = 0; i < 8u; i++) {
                prospero_surf_plane_free(&d->color[i]);
            }
            prospero_surf_plane_free(&d->depth);
            prospero_surf_plane_free(&d->stencil);
        }
        pvk_stage_release(&d->vs);
        pvk_stage_release(&d->ps);
        rdna_spirv_free(&d->gs);
        g_free(d->indices);
        g_free(d->indices16);
        d->indices = NULL;
        d->indices16 = NULL;
        if (!again) {
            if (pooled) {
                g_draw_pool_depth--;
            } else {
                g_free(d);
            }
            return why;
        }
        if (why == pvk_redo_first && !pvk_draw_sure(cp)) {
            if (pooled) {
                g_draw_pool_depth--;
            } else {
                g_free(d);
            }
            *writeback_failed = true;
            return why;
        }
    }
}
