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
    PvkFbKey fb;
    PvkPipeKey pipe;
    ProsperoSurfPlane color[8], depth, stencil;
    uint32_t *indices;
    uint32_t nindices, instances;
    uint64_t index_start, index_bytes;
    VkViewport viewport;
    VkRect2D scissor;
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

static void release_residency(void)
{
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        prospero_surf_plane_free(&g_rt.color[i].plane);
    }
    prospero_surf_plane_free(&g_rt.depth);
    prospero_surf_plane_free(&g_rt.stencil);
    g_rt.resident = false;
}

void pvk_draw_flush(ProsperoGpuCp *cp)
{
    const PvkFbKey *k = &g_rt.key;
    VkDeviceSize color_off[8] = { 0 }, z_off = 0, s_off = 0, total = 0;
    VkCommandBuffer cmd;
    VkBufferImageCopy region;
    uint64_t pixels;
    uint32_t i;
    bool ok = true;

    if (!g_rt.resident) {
        return;
    }
    pixels = (uint64_t)k->width * k->height;
    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            total += pixels * g_rt.color[i].plane.bpe + 256u;
        }
    }
    total += host_depth_bytes(k) + pixels + 1024u;
    if (!pvk_arena_reserve(total)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vk: render target write-back lost "
                      "(no memory)\n");
        release_residency();
        return;
    }
    cmd = pvk_begin();
    for (i = 0; i < 8u; i++) {
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        pvk_arena_alloc(pixels * g_rt.color[i].plane.bpe, &color_off[i], NULL);
        region = copy_region(k, PVK_ASPECT_COLOR, color_off[i]);
        g_pvk.cmd_image_to_buffer(cmd, g_rt.color[i].image.img,
                                  VK_IMAGE_LAYOUT_GENERAL, g_pvk.arena.buf,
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
    if (!pvk_submit_wait()) {
        release_residency();
        return;
    }

    for (i = 0; i < 8u; i++) {
        if (k->color_mask & (1u << i)) {
            ok &= prospero_surf_plane_store(cp, (uint8_t)k->vmid,
                                            &g_rt.color[i].plane,
                                            g_pvk.arena.map + color_off[i]);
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
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "prospero-vk: render target write-back fault\n");
    }
    release_residency();
    pvk_textures_invalidate();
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

static const char *plan_attachments(const CpPipelineState *st, PvkDraw *d,
                                    uint32_t cb_mode)
{
    PvkFbKey *k = &d->fb;
    uint32_t zfmt = st->db_z_info & 3u;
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
            return "colour target format";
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
        return "draw without attachments";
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
    g_autofree uint32_t *code = g_new0(uint32_t, 8192);
    static char why[160];
    int n = prospero_gpu_load_shader(cp, vmid, addr, code, 8192);

    if (n <= 0) {
        return "shader fetch failed";
    }
    RdnaSpirvOptions o = *opt;
    o.pgm_addr = addr;
    if (!rdna_spirv_compile(code, (uint32_t)n, &o, &out->spv, why,
                            sizeof(why))) {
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
        /* Submissions are synchronous, so nothing still uses these. */
        for (i = 0; i < g_npipes; i++) {
            g_pvk.destroy_pipeline(g_pvk.dev, g_pipes[i].pipe, NULL);
        }
        g_npipes = 0;
    }
    if (g_pvk.create_graphics_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1,
                                        &ci, NULL, &pipe) != VK_SUCCESS) {
        return 0;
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

    for (i = 0; i < 8u; i++) {
        if (!(k->color_mask & (1u << i))) {
            continue;
        }
        if (!pvk_image_create(&g_rt.color[i].image, k->width, k->height, 1,
                              k->format[i],
                              PVK_USAGE_COLOR | PVK_USAGE_TRANSFER_SRC |
                              PVK_USAGE_TRANSFER_DST, PVK_ASPECT_COLOR,
                              NULL) ||
            !pvk_arena_alloc(pixels * d->color[i].bpe, &off, &map) ||
            !prospero_surf_plane_load(cp, vmid, &d->color[i], &k->cb[i],
                                      map)) {
            return "colour target load failed";
        }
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
        if (!prospero_surf_plane_load(cp, vmid, &d->depth, NULL, dst)) {
            return "depth load failed";
        }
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
        if (!pvk_arena_alloc(pixels, &off, &map) ||
            !prospero_surf_plane_load(cp, vmid, &d->stencil, NULL, map)) {
            return "stencil load failed";
        }
        region = copy_region(k, PVK_ASPECT_STENCIL, off);
        g_pvk.cmd_buffer_to_image(cmd, g_pvk.arena.buf, g_rt.ds.img,
                                  VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    return NULL;
}

static void make_resident(PvkDraw *d)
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
    g_rt.resident = true;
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
    uint64_t samples = 0, pixels = (uint64_t)k->width * k->height;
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
    why = pvk_stage_bind(cp, vmid, cmd, &d->vs, 0);
    if (!why && d->has_ps) {
        why = pvk_stage_bind(cp, vmid, cmd, &d->ps, 1);
    }
    if (!why && !resident) {
        why = load_attachments(cp, vmid, cmd, d);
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
        if (g_pvk.create_framebuffer(g_pvk.dev, &fci, NULL,
                                     &fb) != VK_SUCCESS) {
            why = "framebuffer creation failed";
        }
    }
    if (why) {
        /* Close the command buffer; nothing has been drawn. */
        pvk_submit_wait();
        pvk_textures_invalidate();
        return why;
    }

    memcpy(map, d->indices, (size_t)d->nindices * 4u);
    rbi.framebuffer = fb;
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
    if (!pvk_submit_wait()) {
        g_pvk.destroy_framebuffer(g_pvk.dev, fb, NULL);
        return "host queue submission failed";
    }
    g_pvk.destroy_framebuffer(g_pvk.dev, fb, NULL);
    /* 64-bit result, wait */
    if (g_pvk.get_query_results(g_pvk.dev, g_pvk.query, 0, 1, sizeof(samples),
                                &samples, sizeof(samples),
                                0x1u | 0x2u) == VK_SUCCESS) {
        prospero_cp_zpass_add(cp, samples);
    }
    if (!resident) {
        make_resident(d);
    }
    return NULL;
}

static const char *prepare_and_run(ProsperoGpuCp *cp, uint8_t vmid,
                                   const CpPipelineState *st, PvkDraw *d,
                                   uint32_t index_count, bool has_index_buf,
                                   uint64_t index_addr)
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
        return NULL;
    }
    d->scissor = (VkRect2D){ { (int32_t)x0, (int32_t)y0 },
                             { x1 - x0, y1 - y0 } };
    why = viewport_state(st, d);
    if (!why) {
        why = depth_stencil_state(st, d);
    }
    if (!why) {
        why = compile_shaders(cp, vmid, st, d, prim);
    }
    if (!why) {
        why = build_indices(cp, vmid, st, d, prim, index_count, has_index_buf,
                            index_addr);
    }
    if (why) {
        return why;
    }
    if (!d->nindices) {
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

    vs = pvk_module(&d->vs.spv, &d->pipe.vs_hash);
    if (d->has_ps) {
        ps = pvk_module(&d->ps.spv, &d->pipe.ps_hash);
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

            pvk_draw_flush(cp);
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
    return record_and_run(cp, vmid, d, resident, vs, ps, gs);
}

const char *pvk_try_draw(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, uint32_t index_count,
                         bool has_index_buf, uint64_t index_addr)
{
    PvkDraw *d = g_new0(PvkDraw, 1);
    const char *why;
    uint32_t i;

    why = prepare_and_run(cp, vmid, st, d, index_count, has_index_buf,
                          index_addr);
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
