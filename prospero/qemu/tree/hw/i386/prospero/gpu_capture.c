/*
 * One frame of a guest, written down draw by draw: see gpu_capture.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "gpu_capture.h"

#define CAPTURE_WIDTH   640u        /* pictures are thinned out to this */
#define CAPTURE_STORED  16u
#define CAPTURE_ARRAYS  16u
#define CAPTURE_SECONDS 180
#define CAPTURE_HEAD    4096u       /* bytes of each buffer read, */
#define CAPTURE_WHOLE   (4u * MiB)  /* or of one a draw reads */

int prospero_capture_vmid;
bool prospero_capture_new;

static struct {
    FILE *log, *bin;
    bool on, final;                 /* writing; the last target was the final */
    bool have;                      /* st: the targets drawn on last */
    int64_t from;
    uint32_t event;
    CpPipelineState st;
    ProsperoImage stored[CAPTURE_STORED];
    uint32_t nstored;
    bool arrays;                    /* "arrays" in the file: these, too */
    ProsperoImage array[CAPTURE_ARRAYS];
    uint32_t narrays, arrays_done;
    GString *uses;                  /* JSON of what the stages use */
    GHashTable *whole;              /* buffers written down, by address */
} g;

typedef struct CaptureBuffer {
    uint64_t base, span;
    long long at;
    uint32_t n;
} CaptureBuffer;

static const char *capture_dir(void)
{
    static const char *dir;
    static bool read;

    if (!read) {
        read = true;
        dir = getenv("PROSPERO_GPU_CAPTURE");
    }
    return dir;
}

void prospero_capture_poll(void)
{
    static int64_t last;
    int64_t now;
    g_autofree char *go = NULL, *text = NULL;

    if (!capture_dir() || prospero_capture_vmid) {
        return;
    }
    now = g_get_monotonic_time();
    if (now - last < G_USEC_PER_SEC) {
        return;
    }
    last = now;
    go = g_build_filename(capture_dir(), "go", NULL);
    if (!g_file_get_contents(go, &text, NULL, NULL)) {
        return;
    }
    unlink(go);
    memset(&g, 0, sizeof(g));
    g.uses = g_string_new(NULL);
    g.whole = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    g.from = now;
    prospero_capture_vmid = CLAMP(atoi(text), 1, 15);
    prospero_capture_new = strstr(text, "new");
    g.arrays = strstr(text, "arrays");
    qemu_log("prospero-capture: waiting for a frame of vmid %d\n",
             prospero_capture_vmid);
}

static void capture_stop(const char *why)
{
    qemu_log("prospero-capture: %s, %u events in %" PRId64 " ms\n", why,
             g.event, (g_get_monotonic_time() - g.from) / 1000);
    if (g.log) {
        fclose(g.log);
    }
    if (g.bin) {
        fclose(g.bin);
    }
    g_string_free(g.uses, true);
    g_hash_table_destroy(g.whole);
    memset(&g, 0, sizeof(g));
    prospero_capture_vmid = 0;
    prospero_capture_new = false;
}

static void capture_start(void)
{
    g_autofree char *log = g_strdup_printf("%s/%" PRId64 ".jsonl",
                                           capture_dir(),
                                           g_get_real_time() / G_USEC_PER_SEC);
    g_autofree char *bin = g_strdup_printf("%.*s.bin", (int)strlen(log) - 6,
                                           log);

    g.log = fopen(log, "w");
    g.bin = fopen(bin, "wb");
    if (!g.log || !g.bin) {
        capture_stop("cannot write");
        return;
    }
    g.on = true;
    g.from = g_get_monotonic_time();
}

static bool capture_late(void)
{
    if (g_get_monotonic_time() - g.from < CAPTURE_SECONDS * G_USEC_PER_SEC) {
        return false;
    }
    capture_stop(g.on ? "took too long" : "no frame came");
    return true;
}

static bool target_bound(const CpPipelineState *st, uint32_t i)
{
    return st->cb[i].base && ((st->cb_target_mask >> (4u * i)) & 0xfu) &&
           ((st->cb[i].info >> 2) & 0x1fu);
}

static bool same_targets(const CpPipelineState *a, const CpPipelineState *b)
{
    if (a->db_z_write_base != b->db_z_write_base ||
        a->db_depth_view != b->db_depth_view) {
        return false;
    }
    for (uint32_t i = 0; i < 8u; i++) {
        bool on = target_bound(a, i);

        if (on != target_bound(b, i) ||
            (on && (a->cb[i].base != b->cb[i].base ||
                    a->cb[i].view != b->cb[i].view))) {
            return false;
        }
    }
    return true;
}

static uint32_t target_width(const CpColorTarget *rt)
{
    return ((rt->attrib2 >> 14) & 0x3fffu) + 1u;
}

static bool target_final(const CpPipelineState *st)
{
    return target_bound(st, 0) && target_width(&st->cb[0]) == 3840u &&
           ((st->cb[0].info >> 2) & 0x1fu) == PS_FMT_2_10_10_10;
}

static void hex(const char *name, const uint32_t *w, uint32_t n)
{
    fprintf(g.log, ",\"%s\":\"", name);
    for (uint32_t i = 0; i < n; i++) {
        fprintf(g.log, "%s%x", i ? " " : "", w[i]);
    }
    fputc('"', g.log);
}

static void picture_line(const char *what, uint32_t index, uint64_t base,
                         uint32_t w, uint32_t h, uint32_t step,
                         const RdnaFormat *fmt, uint32_t sw, long long at,
                         bool ok)
{
    fprintf(g.log, "{\"e\":%u,\"t\":\"%s\",\"i\":%u,\"base\":\"%" PRIx64
            "\",\"w\":%u,\"h\":%u,\"step\":%u,\"bits\":[%u,%u,%u,%u],"
            "\"num\":%u,\"sw\":%u,\"at\":%lld,\"ok\":%d}\n", g.event++, what,
            index, base, w, h, step, fmt->bits[0], fmt->bits[1], fmt->bits[2],
            fmt->bits[3], fmt->num, sw, at, ok);
}

static uint32_t picture_step(uint32_t width)
{
    return MAX(1u, width / CAPTURE_WIDTH);
}

static void capture_picture(ProsperoGpuCp *cp, uint8_t vmid,
                            const ProsperoImage *img, const char *what,
                            uint32_t index)
{
    uint32_t level = img->base_level;
    uint32_t w = MAX(1u, img->width >> level), h = MAX(1u, img->height >> level);
    uint32_t step = picture_step(w), x, y;
    long long at = ftello(g.bin);
    bool ok = true;

    for (y = 0; y < h && ok; y += step) {
        for (x = 0; x < w && ok; x += step) {
            uint32_t v[4];

            ok = prospero_surf_image_load(cp, vmid, img, x, y,
                                          img->base_array, level, v);
            fwrite(v, sizeof(v), 1, g.bin);
        }
    }
    picture_line(what, index, img->base, w, h, step, &img->fmt, img->sw_mode,
                 at, ok);
}

static void capture_target(ProsperoGpuCp *cp, uint8_t vmid, uint32_t i)
{
    const CpColorTarget *rt = &g.st.cb[i];
    uint32_t w = target_width(rt), h = (rt->attrib2 & 0x3fffu) + 1u;
    uint32_t mip = (rt->view >> 26) & 0xfu, step, x, y;
    RdnaFormat fmt = { 0 };
    long long at = ftello(g.bin);
    bool ok = true;

    w = MAX(1u, w >> mip);
    h = MAX(1u, h >> mip);
    step = picture_step(w);
    rdna_format_from_cb((rt->info >> 2) & 0x1fu, (rt->info >> 8) & 7u, &fmt);
    for (y = 0; y < h && ok; y += step) {
        for (x = 0; x < w && ok; x += step) {
            uint32_t v[4] = { 0 };

            ok = prospero_surf_read_pixel(cp, vmid, rt, x, y, v);
            fwrite(v, sizeof(v), 1, g.bin);
        }
    }
    picture_line("target", i, rt->base, w, h, step, &fmt,
                 (rt->attrib3 >> 14) & 0x1fu, at, ok);
}

void prospero_capture_pass(ProsperoGpuCp *cp, uint8_t vmid)
{
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        if (target_bound(&g.st, i)) {
            capture_target(cp, vmid, i);
        }
    }
    if (g.st.db_z_write_base && (g.st.db_z_info & 3u) &&
        g.st.db_depth_size_xy) {
        bool half = (g.st.db_z_info & 3u) == 1u;
        ProsperoImage z = {
            .base = g.st.db_z_write_base,
            .width = (g.st.db_depth_size_xy & 0x3fffu) + 1u,
            .height = ((g.st.db_depth_size_xy >> 16) & 0x3fffu) + 1u,
            .depth = 1, .levels = 1, .type = 9,
            .sw_mode = (g.st.db_z_info >> 4) & 0x1fu,
            .dst_sel = { 4, 5, 6, 7 },
        };

        z.pitch = z.width;
        if (rdna_format_from_cb(half ? PS_FMT_16 : PS_FMT_32, half ? 0u : 7u,
                                &z.fmt)) {
            capture_picture(cp, vmid, &z, "depth", 0);
        }
    }
}

bool prospero_capture_draw_begin(const CpPipelineState *st, uint32_t count,
                                 bool indexed)
{
    bool final = target_final(st), edge = g.final && !final, change;

    if (capture_late()) {
        return false;
    }
    g.final = final;
    if (!g.on) {
        if (edge) {
            capture_start();
            g.final = false;
        }
        if (g.on) {
            g.st = *st;
            g.have = true;
        }
        return false;
    }
    change = g.have && !same_targets(&g.st, st);
    if (change && edge) {
        /* the caller stores the last pass, and nothing after it */
        g.have = false;
    }
    return change;
}

void prospero_capture_draw_end(const CpPipelineState *st, const char *result)
{
    CpVertexStage vs;

    if (!g.on) {
        return;
    }
    if (!g.have && g.event) {
        capture_stop("done");
        return;
    }
    g.st = *st;
    g.have = true;
    prospero_cp_vertex_stage(st, &vs);
    fprintf(g.log, "{\"e\":%u,\"t\":\"draw\",\"result\":\"%s\",\"inst\":%u,"
            "\"prim\":%u,\"base_vertex\":%u,\"start_inst\":%u,"
            "\"vs\":\"%" PRIx64 "\",\"ps\":\"%" PRIx64 "\",\"hs\":\"%" PRIx64
            "\",\"stages\":%u,\"mask\":%u,\"z\":\"%" PRIx64
            "\",\"zread\":\"%" PRIx64 "\",\"zctl\":%u,"
            "\"zclear\":%u,\"cull\":%u,\"clip\":%u,\"cbctl\":%u,\"targets\":[",
            g.event++, result, st->num_instances, st->vgt_prim_type,
            st->draw_base_vertex, st->draw_start_instance, vs.pgm_addr,
            prospero_cp_ps_addr(st), st->hs_pgm_addr,
            st->vgt_shader_stages_en, st->cb_target_mask, st->db_z_write_base,
            st->db_z_read_base, st->db_depth_control, st->db_render_control, st->pa_su_sc_mode_cntl,
            st->pa_cl_clip_cntl, st->cb_color_control);
    for (uint32_t i = 0; i < 8u; i++) {
        fprintf(g.log, "%s\"%" PRIx64 "\"", i ? "," : "",
                target_bound(st, i) ? st->cb[i].base : 0);
    }
    fputc(']', g.log);
    hex("vport", st->vport, 6);
    hex("blend", st->cb_blend_control, 8);
    hex("vsuser", vs.user_data, CP_GFX_USER_DATA);
    hex("psuser", st->ps_user_data, CP_GFX_USER_DATA);
    fprintf(g.log, ",\"uses\":[%s]}\n", g.uses->str);
    g_string_truncate(g.uses, 0);
    g.nstored = 0;
}

void prospero_capture_args(uint64_t va, const uint32_t *a, uint32_t n)
{
    if (!g.on) {
        return;
    }
    fprintf(g.log, "{\"e\":%u,\"t\":\"args\",\"va\":\"%" PRIx64 "\"",
            g.event++, va);
    hex("a", a, n);
    fputs("}\n", g.log);
}

bool prospero_capture_dispatch(const CpPipelineState *st,
                               const uint32_t dim[3])
{
    if (!g.on) {
        return false;
    }
    fprintf(g.log, "{\"e\":%u,\"t\":\"cs\",\"cs\":\"%" PRIx64
            "\",\"dim\":[%u,%u,%u]", g.event++, st->cs_pgm_addr, dim[0],
            dim[1], dim[2]);
    hex("user", st->cs_user_data, CP_CS_USER_DATA);
    fprintf(g.log, ",\"uses\":[%s]}\n", g.uses->str);
    g_string_truncate(g.uses, 0);
    return g.nstored;
}

void prospero_capture_stored(ProsperoGpuCp *cp, uint8_t vmid)
{
    for (uint32_t i = 0; i < g.nstored; i++) {
        capture_picture(cp, vmid, &g.stored[i], "stored", i);
    }
    g.nstored = 0;
    /* Every level of every slice, once: what was made long before. */
    for (; g.arrays_done < g.narrays; g.arrays_done++) {
        ProsperoImage img = g.array[g.arrays_done];
        uint32_t slice, level;

        for (slice = 0; slice < MIN(img.depth, 64u); slice++) {
            for (level = 0; level <= MIN(img.last_level, 14u); level++) {
                img.base_array = slice;
                img.base_level = level;
                capture_picture(cp, vmid, &img, "array", slice << 4 | level);
            }
        }
    }
}

void prospero_capture_image(const ProsperoImage *img, uint32_t set, bool stored)
{
    if (!g.on) {
        return;
    }
    g_string_append_printf(g.uses, "%s{\"set\":%u,\"%s\":\"%" PRIx64
                           "\",\"w\":%u,\"h\":%u,\"d\":%u,\"type\":%u,"
                           "\"format\":%u,\"sw\":%u,\"level\":%u,\"last\":%u,"
                           "\"slice\":%u,\"dcc\":%d}", g.uses->len ? "," : "",
                           set, stored ? "store" : "image", img->base,
                           img->width, img->height, img->depth, img->type,
                           img->format, img->sw_mode, img->base_level,
                           img->last_level, img->base_array, img->compressed);
    if (g.arrays && !stored && img->base && img->depth > 1u &&
        img->last_level && (img->type == 13u || img->type == 11u) &&
        g.narrays < CAPTURE_ARRAYS) {
        uint32_t i;

        for (i = 0; i < g.narrays && g.array[i].base != img->base; i++) {
        }
        if (i == g.narrays) {
            g.array[g.narrays++] = *img;
        }
    }
    if (stored && img->base && g.nstored < CAPTURE_STORED) {
        g.stored[g.nstored++] = *img;
    }
}

void prospero_capture_words(const char *name, uint32_t set,
                            const uint32_t *w, uint32_t n)
{
    if (!g.on) {
        return;
    }
    g_string_append_printf(g.uses, "%s{\"set\":%u,\"%s\":%u,\"at\":%lld}",
                           g.uses->len ? "," : "", set, name, n,
                           (long long)ftello(g.bin));
    fwrite(w, 4, n, g.bin);
}

void prospero_capture_buffer(ProsperoGpuCp *cp, uint8_t vmid, uint32_t set,
                             uint64_t base, uint64_t span, uint32_t stride,
                             bool written, bool draw)
{
    uint32_t n = MIN(span, draw ? CAPTURE_WHOLE : CAPTURE_HEAD);
    CaptureBuffer *b;
    long long at = -1;

    if (!g.on) {
        return;
    }
    if (written) {
        g_hash_table_remove_all(g.whole);
    }
    b = g_hash_table_lookup(g.whole, &base);
    if (b && b->span == span && b->n >= n) {
        at = b->at;
        n = b->n;
    } else if (!written && base && n) {
        g_autofree uint8_t *data = g_malloc(n);

        if (prospero_cp_mem_rw(cp, vmid, base, data, n, false)) {
            at = ftello(g.bin);
            fwrite(data, n, 1, g.bin);
            b = g_new(CaptureBuffer, 1);
            *b = (CaptureBuffer){ base, span, at, n };
            g_hash_table_replace(g.whole, &b->base, b);
        }
    }
    g_string_append_printf(g.uses, "%s{\"set\":%u,\"%s\":\"%" PRIx64
                           "\",\"span\":%" PRIu64 ",\"stride\":%u,\"at\":%lld,"
                           "\"n\":%u}", g.uses->len ? "," : "", set,
                           written ? "write" : "read", base, span, stride, at,
                           n);
}
