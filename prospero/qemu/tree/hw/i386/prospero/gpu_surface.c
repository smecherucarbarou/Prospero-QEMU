/*
 * Prospero GPU surface formats, GFX10 swizzle addressing (Oberon
 * GB_ADDR_CONFIG=0x44: 16 pipes, 256B interleave), mip layout, DCC
 * fast-clear metadata and texture sampling.
 *
 * The in-block swizzle equations and the DCC key addressing are
 * approximations of AddrLib that have not been checked against hardware.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include <math.h>
#include "gpu_surface.h"

uint32_t prospero_surf_cpp(uint32_t cb_fmt)
{
    RdnaFormat f;

    return rdna_format_from_cb(cb_fmt, 0, &f) ? f.bytes : 4u;
}

void prospero_surf_tile_dims(uint32_t cpp, uint32_t sw_mode,
                             uint32_t *tile_w, uint32_t *tile_h,
                             uint32_t *tile_bytes)
{
    if (sw_mode == 0) {
        *tile_w = MAX(1u, 256u / MAX(1u, cpp));
        *tile_h = 1u;
        *tile_bytes = 256u;
        return;
    }
    bool is_256 = (sw_mode >= 1u && sw_mode <= 3u);
    bool is_4k = (sw_mode >= 4u && sw_mode <= 7u) ||
                 (sw_mode >= 20u && sw_mode <= 23u);
    uint32_t tb = is_256 ? 256u : (is_4k ? 4096u : 65536u);
    uint32_t tw, th;

    if (is_256) {
        if (cpp == 1u) { tw = 16u; th = 16u; }
        else if (cpp == 2u) { tw = 16u; th = 8u; }
        else if (cpp == 4u) { tw = 8u; th = 8u; }
        else if (cpp == 8u) { tw = 8u; th = 4u; }
        else { tw = 4u; th = 4u; }
    } else if (is_4k) {
        if (cpp == 1u) { tw = 64u; th = 64u; }
        else if (cpp == 2u) { tw = 64u; th = 32u; }
        else if (cpp == 4u) { tw = 32u; th = 32u; }
        else if (cpp == 8u) { tw = 32u; th = 16u; }
        else { tw = 16u; th = 16u; }
    } else {
        if (cpp == 1u) { tw = 256u; th = 256u; }
        else if (cpp == 2u) { tw = 256u; th = 128u; }
        else if (cpp == 4u) { tw = 128u; th = 128u; }
        else if (cpp == 8u) { tw = 128u; th = 64u; }
        else { tw = 64u; th = 64u; }
    }
    *tile_w = tw;
    *tile_h = th;
    *tile_bytes = tb;
}

/*
 * GFX10 AddrLib bit-equation evaluator (Oberon GB_ADDR_CONFIG=0x44:
 * num_pipes=16, pipe_interleave=256B):
 * - Low bits [log2(cpp)-1:0] = 0
 * - 256B micro-block bits [7:log2(cpp)]:
 *   - _S (mod 4 == 1): (x0, y0, x1, y1, ...)
 *   - _D (mod 4 == 2): displayable (x0, x1, y0, y1, x2, y2, ...)
 *   - _Z (mod 4 == 0): depth/Z-order (y0, x0, y1, x1, ...)
 * - Macro-block bits [11:8] (4KB) or [15:8] (64KB): continue alternating (x, y)
 * - _X (sw_mode >= 20): XOR pipe bits [11:8] and bank bits [15:12] with
 *   folded upper coordinate bits and pipe_bank_xor.
 */
static uint32_t gfx10_eval_in_tile(uint32_t lx, uint32_t ly, uint32_t cpp,
                                   uint32_t sw_mode, uint32_t tile_bytes,
                                   uint32_t pipe_bank_xor)
{
    uint32_t bpp_log2 = ctz32(MAX(1u, cpp));
    uint32_t tb_log2 = ctz32(tile_bytes);
    uint32_t kind = sw_mode & 3u; /* 0=_Z, 1=_S, 2=_D, 3=_R */
    uint32_t off = 0;
    uint32_t xb = 0, yb = 0;

    if (kind == 2u /* _D */ && bpp_log2 <= 2u) {
        /* 256B displayable micro-block: x0, x1, y0, y1, then x2, y2... */
        uint32_t bit = bpp_log2;
        if (bit < 8u) { off |= ((lx >> xb++) & 1u) << bit++; }
        if (bit < 8u) { off |= ((lx >> xb++) & 1u) << bit++; }
        if (bit < 8u) { off |= ((ly >> yb++) & 1u) << bit++; }
        if (bit < 8u) { off |= ((ly >> yb++) & 1u) << bit++; }
        while (bit < 8u) {
            off |= ((lx >> xb++) & 1u) << bit++;
            if (bit < 8u) { off |= ((ly >> yb++) & 1u) << bit++; }
        }
        for (uint32_t b = 8u; b < tb_log2; b++) {
            if ((b & 1u) == 0u) { off |= ((lx >> xb++) & 1u) << b; }
            else { off |= ((ly >> yb++) & 1u) << b; }
        }
    } else if (kind == 0u /* _Z */) {
        for (uint32_t b = bpp_log2; b < tb_log2; b++) {
            if (((b - bpp_log2) & 1u) == 0u) { off |= ((ly >> yb++) & 1u) << b; }
            else { off |= ((lx >> xb++) & 1u) << b; }
        }
    } else { /* _S / _R */
        for (uint32_t b = bpp_log2; b < tb_log2; b++) {
            if (((b - bpp_log2) & 1u) == 0u) { off |= ((lx >> xb++) & 1u) << b; }
            else { off |= ((ly >> yb++) & 1u) << b; }
        }
    }

    if (sw_mode >= 20u && tb_log2 >= 12u) {
        /* GFX10 16-pipe/bank XOR over bits [15:8] (or [11:8] for 4KB) */
        uint32_t pbx = pipe_bank_xor & 0xffu;
        uint32_t x_hi = lx >> (xb > 4u ? xb - 4u : 0u);
        uint32_t y_hi = ly >> (yb > 4u ? yb - 4u : 0u);
        uint32_t pipe_xor = (((x_hi >> 2) ^ y_hi ^ pbx) & 1u) |
                            ((((x_hi >> 3) ^ (y_hi >> 1) ^ (pbx >> 1)) & 1u) << 1) |
                            (((x_hi ^ (y_hi >> 2) ^ (pbx >> 2)) & 1u) << 2) |
                            ((((x_hi >> 1) ^ (y_hi >> 3) ^ (pbx >> 3)) & 1u) << 3);
        off ^= (pipe_xor << 8);
        if (tb_log2 >= 16u) {
            uint32_t bank_xor = ((((x_hi >> 3) ^ (y_hi >> 1) ^ (pbx >> 4)) & 1u)) |
                                ((((x_hi >> 2) ^ y_hi ^ (pbx >> 5)) & 1u) << 1) |
                                ((((x_hi >> 1) ^ (y_hi >> 3) ^ (pbx >> 6)) & 1u) << 2) |
                                (((x_hi ^ (y_hi >> 2) ^ (pbx >> 7)) & 1u) << 3);
            off ^= (bank_xor << 12);
        }
    }
    return off & (tile_bytes - 1u);
}

uint64_t prospero_surf_pixel_offset_pbx(uint32_t x, uint32_t y,
                                        uint32_t pitch_px, uint32_t cpp,
                                        uint32_t sw_mode,
                                        uint32_t pipe_bank_xor)
{
    if (sw_mode == 0) {
        return ((uint64_t)y * pitch_px + x) * cpp;
    }

    uint32_t tile_w, tile_h, tile_bytes;
    prospero_surf_tile_dims(cpp, sw_mode, &tile_w, &tile_h, &tile_bytes);

    uint32_t tiles_per_row = MAX(1u, (pitch_px + tile_w - 1u) / tile_w);
    uint32_t tx = x / tile_w;
    uint32_t ty = y / tile_h;
    uint32_t lx = x % tile_w;
    uint32_t ly = y % tile_h;

    uint32_t in_tile = gfx10_eval_in_tile(lx, ly, cpp, sw_mode, tile_bytes,
                                          pipe_bank_xor);
    return ((uint64_t)ty * tiles_per_row + tx) * tile_bytes + in_tile;
}

uint64_t prospero_surf_pixel_offset(uint32_t x, uint32_t y, uint32_t pitch_px,
                                    uint32_t cpp, uint32_t sw_mode)
{
    return prospero_surf_pixel_offset_pbx(x, y, pitch_px, cpp, sw_mode, 0);
}

/*
 * Byte offset of a mip level inside one array slice, and the slice size.
 * GFX10 stores the chain smallest-first: the mip tail occupies the first
 * block and mip 0 comes last. Levels inside the tail are not laid out
 * individually here; *level is clamped to the smallest full level.
 */
static uint64_t mip_layout(const ProsperoSurfDesc *d, uint32_t *level,
                           uint64_t *slice_bytes)
{
    uint32_t levels = MIN(MAX(1u, d->levels), 16u);
    uint32_t blk = MAX(1u, d->block);
    uint32_t tile_w, tile_h, tile_bytes, i, first_tail = levels;
    uint64_t off = 0, wanted = 0;

    prospero_surf_tile_dims(d->cpp, d->sw_mode, &tile_w, &tile_h, &tile_bytes);
    if (d->sw_mode != 0 && levels > 1u) {
        for (i = 1; i < levels; i++) {
            if (DIV_ROUND_UP(MAX(1u, d->width >> i), blk) <= tile_w / 2u &&
                DIV_ROUND_UP(MAX(1u, d->height >> i), blk) <= tile_h) {
                first_tail = i;
                break;
            }
        }
    }
    if (*level >= first_tail) {
        *level = first_tail - 1u;
    }
    if (first_tail < levels) {
        off = tile_bytes;
    }
    for (i = first_tail; i-- > 0; ) {
        uint32_t w = DIV_ROUND_UP(
            MAX(1u, (i ? d->width : MAX(d->width, d->pitch_px)) >> i), blk);
        uint32_t h = DIV_ROUND_UP(MAX(1u, d->height >> i), blk);
        uint64_t size;
        if (d->sw_mode == 0) {
            uint32_t align = MAX(1u, 256u / d->cpp);
            size = (uint64_t)QEMU_ALIGN_UP(w, align) * h * d->cpp;
        } else {
            size = (uint64_t)ROUND_UP(w, tile_w) * ROUND_UP(h, tile_h) * d->cpp;
        }
        if (i == *level) {
            wanted = off;
        }
        off += size;
    }
    *slice_bytes = off;
    return wanted;
}

static uint32_t level_pitch(const ProsperoSurfDesc *d, uint32_t level)
{
    uint32_t w = DIV_ROUND_UP(level ? MAX(1u, d->width >> level)
                                    : MAX(d->width, d->pitch_px),
                              MAX(1u, d->block));

    if (d->sw_mode == 0) {
        return QEMU_ALIGN_UP(w, MAX(1u, 256u / d->cpp));
    }
    return w;
}

uint64_t prospero_surf_addr_2d(const ProsperoSurfDesc *d, uint32_t x, uint32_t y,
                               uint32_t slice, uint32_t mip)
{
    uint64_t slice_bytes = 0;
    uint64_t off = mip_layout(d, &mip, &slice_bytes);

    return d->base + (uint64_t)slice * slice_bytes + off +
           prospero_surf_pixel_offset_pbx(x, y, level_pitch(d, mip), d->cpp,
                                          d->sw_mode, d->pipe_bank_xor);
}

uint64_t prospero_surf_dcc_offset(uint64_t surf_off, uint32_t pipe_bank_xor,
                                  bool pipe_aligned)
{
    uint64_t dcc_idx = surf_off >> 8;
    if (!pipe_aligned) {
        return dcc_idx;
    }
    /* Pipe-aligned DCC folds pipe_bank_xor into low DCC interleave bits */
    return dcc_idx ^ (pipe_bank_xor & 0xfu);
}

/* XOR swizzle modes carry the pipe/bank XOR in the low base address bits. */
static uint32_t split_pipe_bank_xor(uint64_t *base, uint32_t cpp,
                                    uint32_t sw_mode)
{
    uint32_t tile_w, tile_h, tile_bytes, pbx;

    if (sw_mode < 20u) {
        return 0;
    }
    prospero_surf_tile_dims(cpp, sw_mode, &tile_w, &tile_h, &tile_bytes);
    pbx = (uint32_t)((*base & (tile_bytes - 1u)) >> 8);
    *base &= ~(uint64_t)(tile_bytes - 1u);
    return pbx;
}

/* ------------------------------------------------------------ color buffer */

typedef struct CbView {
    RdnaFormat fmt;
    uint64_t base;
    uint32_t pitch, sw_mode, pbx;
    uint8_t chan[4];            /* memory component n holds RGBA chan[n] */
    bool dcc, pipe_aligned;
    uint64_t dcc_skip;          /* DCC keys ahead of the selected level */
} CbView;

static void cb_comp_swap(unsigned ncomp, unsigned swap, uint8_t chan[4])
{
    static const uint8_t table[4][4][4] = {
        /* STD,           ALT,            STD_REV,        ALT_REV */
        { { 0 },          { 1 },          { 2 },          { 3 } },
        { { 0, 1 },       { 0, 3 },       { 1, 0 },       { 3, 0 } },
        { { 0, 1, 2 },    { 0, 1, 3 },    { 2, 1, 0 },    { 3, 1, 0 } },
        { { 0, 1, 2, 3 }, { 2, 1, 0, 3 }, { 3, 2, 1, 0 }, { 3, 0, 1, 2 } },
    };

    memcpy(chan, table[(ncomp - 1u) & 3u][swap & 3u], 4);
}

static bool cb_view(const CpColorTarget *rt, CbView *v)
{
    uint32_t width;

    v->dcc_skip = 0;
    if (!rt->base ||
        !rdna_format_from_cb((rt->info >> 2) & 0x1fu, (rt->info >> 8) & 7u,
                             &v->fmt)) {
        return false;
    }
    cb_comp_swap(v->fmt.ncomp, (rt->info >> 11) & 3u, v->chan);
    v->sw_mode = (rt->attrib3 >> 14) & 0x1fu;
    v->pipe_aligned = (rt->attrib3 >> 30) & 1u;
    v->base = rt->base;
    v->pbx = split_pipe_bank_xor(&v->base, v->fmt.bytes, v->sw_mode);
    v->dcc = (rt->info & BIT(28)) && rt->dcc_base;
    if (rt->attrib2) {
        width = ((rt->attrib2 >> 14) & 0x3fffu) + 1u;
    } else {
        width = rt->pitch ? ((rt->pitch & 0x7ffu) + 1u) * 8u : 1920u;
    }
    v->pitch = (v->sw_mode == 0)
               ? QEMU_ALIGN_UP(width, MAX(1u, 256u / v->fmt.bytes)) : width;
    /* CB_COLOR_VIEW: SLICE_START[12:0], MIP_LEVEL[29:26] */
    if (rt->view & 0x3c001fffu) {
        ProsperoSurfDesc d = {
            .width = width,
            .height = (rt->attrib2 & 0x3fffu) + 1u,
            .cpp = v->fmt.bytes,
            .sw_mode = v->sw_mode,
            .levels = (rt->attrib2 >> 28) + 1u,
        };
        uint32_t mip = (rt->view >> 26) & 0xfu;
        uint64_t slice_bytes = 0;
        uint64_t off = mip_layout(&d, &mip, &slice_bytes);
        uint64_t level_off = (uint64_t)(rt->view & 0x1fffu) * slice_bytes +
                             off;

        v->base += level_off;
        v->pitch = level_pitch(&d, mip);
        if (v->dcc) {
            v->dcc_skip = level_off >> 8;
        }
    }
    return true;
}

bool prospero_surf_cb_supported(const CpColorTarget *rt)
{
    CbView v;

    return cb_view(rt, &v);
}

/* Register values for a DCC clear code, in RGBA order. */
static bool dcc_clear_value(uint8_t code, const CpColorTarget *rt,
                            const CbView *v, uint32_t rgba[4])
{
    bool integer = v->fmt.num == RDNA_NUM_UINT || v->fmt.num == RDNA_NUM_SINT;
    uint32_t one = integer ? 1u : 0x3f800000u;
    uint32_t mem[4], i;
    uint8_t raw[16] = { 0 };

    switch (code) {
    case PS_DCC_CLEAR_0000:
    case PS_DCC_CLEAR_0001:
    case PS_DCC_CLEAR_1110:
    case PS_DCC_CLEAR_1111:
        rgba[0] = rgba[1] = rgba[2] = (code & 0x80u) ? one : 0;
        rgba[3] = (code & 0x40u) ? one : 0;
        return true;
    case PS_DCC_CLEAR_REG:
        stl_le_p(raw, rt->clear_word0);
        stl_le_p(raw + 4, rt->clear_word1);
        rdna_format_unpack(&v->fmt, raw, mem);
        rgba[0] = rgba[1] = rgba[2] = 0;
        rgba[3] = one;
        for (i = 0; i < v->fmt.ncomp; i++) {
            rgba[v->chan[i]] = mem[i];
        }
        return true;
    default:
        return false;
    }
}

static void cb_pack(const CbView *v, const uint32_t rgba[4], uint8_t *raw)
{
    uint32_t mem[4] = { 0 }, i;

    for (i = 0; i < v->fmt.ncomp; i++) {
        mem[i] = rgba[v->chan[i]];
    }
    rdna_format_pack(&v->fmt, mem, raw);
}

static bool dcc_key(ProsperoGpuCp *cp, uint8_t vmid, const CpColorTarget *rt,
                    const CbView *v, uint64_t off, uint64_t *addr,
                    uint8_t *key)
{
    *addr = rt->dcc_base + v->dcc_skip +
            prospero_surf_dcc_offset(off, v->pbx, v->pipe_aligned);
    return prospero_cp_mem_rw(cp, vmid, *addr, key, 1, false);
}

static void warn_dcc_code(uint8_t key)
{
    static unsigned warned;

    if (warned < 8u) {
        warned++;
        qemu_log_mask(LOG_UNIMP,
                      "prospero-gpu-surface: DCC key 0x%02x treated as "
                      "uncompressed\n", key);
    }
}

/* Write the clear value over a cleared 256B block and mark it uncompressed. */
static bool dcc_materialise(ProsperoGpuCp *cp, uint8_t vmid,
                            const CpColorTarget *rt, const CbView *v,
                            uint64_t off)
{
    uint64_t key_addr;
    uint8_t key = PS_DCC_UNCOMPRESSED;
    uint32_t rgba[4];

    if (!dcc_key(cp, vmid, rt, v, off, &key_addr, &key)) {
        return false;
    }
    if (key == PS_DCC_UNCOMPRESSED) {
        return true;
    }
    if (dcc_clear_value(key, rt, v, rgba)) {
        uint8_t block[256], elem[16];
        unsigned i;
        cb_pack(v, rgba, elem);
        for (i = 0; i + v->fmt.bytes <= sizeof(block); i += v->fmt.bytes) {
            memcpy(block + i, elem, v->fmt.bytes);
        }
        if (!prospero_cp_mem_rw(cp, vmid, v->base + (off & ~255ULL), block,
                                sizeof(block), true)) {
            return false;
        }
    } else {
        warn_dcc_code(key);
    }
    key = PS_DCC_UNCOMPRESSED;
    return prospero_cp_mem_rw(cp, vmid, key_addr, &key, 1, true);
}

bool prospero_surf_read_pixel(ProsperoGpuCp *cp, uint8_t vmid,
                              const CpColorTarget *rt,
                              uint32_t x, uint32_t y, uint32_t rgba[4])
{
    CbView v;
    uint64_t off, key_addr;
    uint32_t mem[4], i;
    uint8_t raw[16];

    if (!cb_view(rt, &v)) {
        return false;
    }
    off = prospero_surf_pixel_offset_pbx(x, y, v.pitch, v.fmt.bytes,
                                         v.sw_mode, v.pbx);
    if (v.dcc) {
        uint8_t key = PS_DCC_UNCOMPRESSED;
        if (!dcc_key(cp, vmid, rt, &v, off, &key_addr, &key)) {
            return false;
        }
        if (key != PS_DCC_UNCOMPRESSED) {
            if (dcc_clear_value(key, rt, &v, rgba)) {
                return true;
            }
            warn_dcc_code(key);
        }
    }
    if (!prospero_cp_mem_rw(cp, vmid, v.base + off, raw, v.fmt.bytes, false)) {
        return false;
    }
    rdna_format_unpack(&v.fmt, raw, mem);
    rgba[0] = rgba[1] = rgba[2] = 0;
    rgba[3] = (v.fmt.num == RDNA_NUM_UINT || v.fmt.num == RDNA_NUM_SINT)
              ? 1u : 0x3f800000u;
    for (i = 0; i < v.fmt.ncomp; i++) {
        rgba[v.chan[i]] = mem[i];
    }
    return true;
}

bool prospero_surf_write_pixel(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpColorTarget *rt,
                               uint32_t x, uint32_t y, const uint32_t rgba[4],
                               uint32_t chan_mask)
{
    CbView v;
    uint64_t off;
    uint32_t merged[4], i;
    uint8_t raw[16];

    if (!cb_view(rt, &v)) {
        return false;
    }
    if (!(chan_mask & 0xfu)) {
        return true;
    }
    off = prospero_surf_pixel_offset_pbx(x, y, v.pitch, v.fmt.bytes,
                                         v.sw_mode, v.pbx);
    if (v.dcc && !dcc_materialise(cp, vmid, rt, &v, off)) {
        return false;
    }
    memcpy(merged, rgba, sizeof(merged));
    if ((chan_mask & 0xfu) != 0xfu) {
        uint32_t old[4];
        if (!prospero_surf_read_pixel(cp, vmid, rt, x, y, old)) {
            return false;
        }
        for (i = 0; i < 4u; i++) {
            if (!(chan_mask & (1u << i))) {
                merged[i] = old[i];
            }
        }
    }
    cb_pack(&v, merged, raw);
    return prospero_cp_mem_rw(cp, vmid, v.base + off, raw, v.fmt.bytes, true);
}

bool prospero_surf_resolve_clear(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpColorTarget *rt,
                                 uint32_t x, uint32_t y)
{
    CbView v;
    uint64_t off;

    if (!cb_view(rt, &v)) {
        return false;
    }
    if (!v.dcc) {
        return true;
    }
    off = prospero_surf_pixel_offset_pbx(x, y, v.pitch, v.fmt.bytes,
                                         v.sw_mode, v.pbx);
    return dcc_materialise(cp, vmid, rt, &v, off);
}

/* ------------------------------------------------------------ bulk planes */

#define PLANE_MAX_BYTES (256u * MiB)

bool prospero_surf_linear_plane(uint64_t base, uint32_t width, uint32_t height,
                                uint32_t pitch, uint32_t bpe, uint32_t sw_mode,
                                ProsperoSurfPlane *plane)
{
    uint32_t tile_w, tile_h, tile_bytes;
    uint64_t size;

    memset(plane, 0, sizeof(*plane));
    if (!base || !width || !height || !bpe || pitch < width) {
        return false;
    }
    if (sw_mode == 0) {
        size = ROUND_UP((uint64_t)pitch * height * bpe, 256u);
    } else {
        prospero_surf_tile_dims(bpe, sw_mode, &tile_w, &tile_h, &tile_bytes);
        size = (uint64_t)DIV_ROUND_UP(pitch, tile_w) *
               DIV_ROUND_UP(height, tile_h) * tile_bytes;
    }
    if (size > PLANE_MAX_BYTES) {
        return false;
    }
    plane->base = base;
    plane->width = width;
    plane->height = height;
    plane->pitch = pitch;
    plane->bpe = bpe;
    plane->sw_mode = sw_mode;
    plane->size = size;
    return true;
}

bool prospero_surf_cb_plane(const CpColorTarget *rt, uint32_t width,
                            uint32_t height, ProsperoSurfPlane *plane,
                            RdnaFormat *fmt, uint32_t *swap)
{
    CbView v;

    if (!cb_view(rt, &v) ||
        !prospero_surf_linear_plane(v.base, width, height,
                                    MAX(v.pitch, width), v.fmt.bytes,
                                    v.sw_mode, plane)) {
        return false;
    }
    plane->pbx = v.pbx;
    if (v.dcc) {
        plane->dcc_base = rt->dcc_base + v.dcc_skip;
        plane->pipe_aligned = v.pipe_aligned;
    }
    *fmt = v.fmt;
    *swap = (rt->info >> 11) & 3u;
    return true;
}

static uint64_t plane_offset(const ProsperoSurfPlane *p, uint32_t x, uint32_t y)
{
    return prospero_surf_pixel_offset_pbx(x, y, p->pitch, p->bpe, p->sw_mode,
                                          p->pbx);
}

bool prospero_surf_plane_load(ProsperoGpuCp *cp, uint8_t vmid,
                              ProsperoSurfPlane *p, const CpColorTarget *rt,
                              uint8_t *linear)
{
    uint64_t b;
    uint32_t x, y;

    g_free(p->tiled);
    g_free(p->keys);
    p->keys = NULL;
    p->tiled = g_try_malloc(p->size);
    if (!p->tiled ||
        !prospero_cp_mem_rw(cp, vmid, p->base, p->tiled, p->size, false)) {
        return false;
    }
    if (p->dcc_base && rt) {
        CbView v;

        if (!cb_view(rt, &v)) {
            return false;
        }
        p->nkeys = ROUND_UP(p->size >> 8, 16);
        p->keys = g_malloc(p->nkeys);
        if (!prospero_cp_mem_rw(cp, vmid, p->dcc_base, p->keys, p->nkeys,
                                false)) {
            return false;
        }
        for (b = 0; b < p->size >> 8; b++) {
            uint64_t k = prospero_surf_dcc_offset(b << 8, p->pbx,
                                                  p->pipe_aligned);
            uint32_t rgba[4], i;
            uint8_t elem[16];

            if (k >= p->nkeys || p->keys[k] == PS_DCC_UNCOMPRESSED) {
                continue;
            }
            if (!dcc_clear_value(p->keys[k], rt, &v, rgba)) {
                warn_dcc_code(p->keys[k]);
                continue;
            }
            cb_pack(&v, rgba, elem);
            for (i = 0; i + p->bpe <= 256u; i += p->bpe) {
                memcpy(p->tiled + (b << 8) + i, elem, p->bpe);
            }
        }
    }
    for (y = 0; y < p->height; y++) {
        for (x = 0; x < p->width; x++) {
            uint64_t off = plane_offset(p, x, y);
            uint8_t *dst = linear + ((size_t)y * p->width + x) * p->bpe;

            if (off + p->bpe <= p->size) {
                memcpy(dst, p->tiled + off, p->bpe);
            } else {
                memset(dst, 0, p->bpe);
            }
        }
    }
    return true;
}

bool prospero_surf_plane_store(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const uint8_t *linear)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u), b;
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    uint32_t x, y;

    if (!p->tiled) {
        return false;
    }
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    for (y = 0; y < p->height; y++) {
        for (x = 0; x < p->width; x++) {
            uint64_t off = plane_offset(p, x, y);
            const uint8_t *src = linear + ((size_t)y * p->width + x) * p->bpe;

            if (off + p->bpe > p->size ||
                !memcmp(p->tiled + off, src, p->bpe)) {
                continue;
            }
            memcpy(p->tiled + off, src, p->bpe);
            b = off >> 8;
            lo[b] = MIN(lo[b], (uint16_t)(off & 255u));
            hi[b] = MAX(hi[b], (uint16_t)((off & 255u) + p->bpe));
        }
    }
    for (b = 0; b < nblocks; b++) {
        uint32_t from = lo[b], to = hi[b];

        if (!to) {
            continue;
        }
        if (p->keys) {
            uint64_t k = prospero_surf_dcc_offset(b << 8, p->pbx,
                                                  p->pipe_aligned);
            if (k < p->nkeys && p->keys[k] != PS_DCC_UNCOMPRESSED) {
                /* The rest of a cleared block must reach memory too. */
                from = 0;
                to = (uint32_t)MIN(256u, p->size - (b << 8));
                p->keys[k] = PS_DCC_UNCOMPRESSED;
                if (!prospero_cp_mem_rw(cp, vmid, p->dcc_base + k,
                                        &p->keys[k], 1, true)) {
                    return false;
                }
            }
        }
        if (!prospero_cp_mem_rw(cp, vmid, p->base + (b << 8) + from,
                                p->tiled + (b << 8) + from, to - from, true)) {
            return false;
        }
    }
    return true;
}

void prospero_surf_plane_free(ProsperoSurfPlane *p)
{
    g_free(p->tiled);
    g_free(p->keys);
    memset(p, 0, sizeof(*p));
}

/* ------------------------------------------------------------------- MSAA */

uint32_t prospero_surf_cb_samples(const CpColorTarget *rt)
{
    /* CB_COLOR_ATTRIB.NUM_FRAGMENTS[16:15] */
    return 1u << ((rt->attrib >> 15) & 3u);
}

bool prospero_surf_cb_sample(const CpColorTarget *rt, uint32_t height,
                             uint32_t sample, CpColorTarget *out)
{
    ProsperoSurfPlane p;
    RdnaFormat fmt;
    uint32_t width, swap;

    *out = *rt;
    if (!sample) {
        return true;
    }
    width = ((rt->attrib2 >> 14) & 0x3fffu) + 1u;
    if (!prospero_surf_cb_plane(rt, width, height, &p, &fmt, &swap)) {
        return false;
    }
    /* A whole number of tiles, so the XOR bits in the base survive. */
    out->base = rt->base + (uint64_t)sample * p.size;
    if (rt->dcc_base) {
        out->dcc_base = rt->dcc_base + (uint64_t)sample *
                        ROUND_UP(p.size >> 8, 16);
    }
    return true;
}

/* ------------------------------------------------------------------ images */

/*
 * GFX10 block-compressed image format numbers, from the public driver tables.
 * Not yet checked against a guest descriptor.
 */
#define GFX10_IMG_BC1_UNORM 169u
#define GFX10_IMG_BC7_SRGB  182u

static void bc_format(ProsperoImage *img)
{
    static const struct {
        uint8_t bc, bytes, num;
    } table[] = {
        { 1, 8, RDNA_NUM_UNORM }, { 1, 8, RDNA_NUM_SRGB },
        { 2, 16, RDNA_NUM_UNORM }, { 2, 16, RDNA_NUM_SRGB },
        { 3, 16, RDNA_NUM_UNORM }, { 3, 16, RDNA_NUM_SRGB },
        { 4, 8, RDNA_NUM_UNORM }, { 4, 8, RDNA_NUM_SNORM },
        { 5, 16, RDNA_NUM_UNORM }, { 5, 16, RDNA_NUM_SNORM },
        { 6, 16, RDNA_NUM_USCALED }, { 6, 16, RDNA_NUM_FLOAT },
        { 7, 16, RDNA_NUM_UNORM }, { 7, 16, RDNA_NUM_SRGB },
    };
    uint32_t i = img->format - GFX10_IMG_BC1_UNORM;

    img->bc = table[i].bc;
    img->fmt.bytes = table[i].bytes;
    img->fmt.num = table[i].num;    /* BC6 UFLOAT is marked USCALED */
    img->fmt.ncomp = 4;
}

static float bc_srgb(float v)
{
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

/* The 565 colour block shared by BC1, BC2 and BC3. */
static void bc_color(const uint8_t *b, uint32_t texel, bool punch, float c[4])
{
    uint32_t e0 = lduw_le_p(b), e1 = lduw_le_p(b + 2);
    uint32_t sel = (ldl_le_p(b + 4) >> (texel * 2u)) & 3u;
    float p0[3] = { (e0 >> 11) / 31.0f, ((e0 >> 5) & 63u) / 63.0f,
                    (e0 & 31u) / 31.0f };
    float p1[3] = { (e1 >> 11) / 31.0f, ((e1 >> 5) & 63u) / 63.0f,
                    (e1 & 31u) / 31.0f };
    bool three = punch && e0 <= e1;
    unsigned i;

    c[3] = (three && sel == 3u) ? 0.0f : 1.0f;
    for (i = 0; i < 3u; i++) {
        if (sel == 0u) {
            c[i] = p0[i];
        } else if (sel == 1u) {
            c[i] = p1[i];
        } else if (three) {
            c[i] = sel == 2u ? (p0[i] + p1[i]) / 2.0f : 0.0f;
        } else {
            c[i] = sel == 2u ? (2.0f * p0[i] + p1[i]) / 3.0f
                             : (p0[i] + 2.0f * p1[i]) / 3.0f;
        }
    }
}

/* The interpolated single-channel block of BC3 alpha, BC4 and BC5. */
static float bc_channel(const uint8_t *b, uint32_t texel, bool snorm)
{
    int e0 = snorm ? (int8_t)b[0] : b[0];
    int e1 = snorm ? (int8_t)b[1] : b[1];
    float scale = snorm ? 127.0f : 255.0f;
    float a0 = MAX(e0 / scale, -1.0f), a1 = MAX(e1 / scale, -1.0f);
    uint64_t bits = ldq_le_p(b) >> 16;
    uint32_t sel = (uint32_t)(bits >> (texel * 3u)) & 7u;

    if (sel == 0u) {
        return a0;
    }
    if (sel == 1u) {
        return a1;
    }
    if (e0 > e1) {
        return ((8u - sel) * a0 + (sel - 1u) * a1) / 7.0f;
    }
    if (sel == 6u) {
        return snorm ? -1.0f : 0.0f;
    }
    if (sel == 7u) {
        return 1.0f;
    }
    return ((6u - sel) * a0 + (sel - 1u) * a1) / 5.0f;
}

/* Decode one texel of a BC1..BC5 block; BC6H and BC7 are host GPU only. */
static bool bc_decode(const ProsperoImage *img, const uint8_t *block,
                      uint32_t texel, uint32_t out[4])
{
    bool snorm = img->fmt.num == RDNA_NUM_SNORM;
    float c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    unsigned i;

    switch (img->bc) {
    case 1:
        bc_color(block, texel, true, c);
        break;
    case 2:
        bc_color(block + 8, texel, false, c);
        c[3] = ((ldq_le_p(block) >> (texel * 4u)) & 15u) / 15.0f;
        break;
    case 3:
        bc_color(block + 8, texel, false, c);
        c[3] = bc_channel(block, texel, false);
        break;
    case 4:
        c[0] = bc_channel(block, texel, snorm);
        break;
    case 5:
        c[0] = bc_channel(block, texel, snorm);
        c[1] = bc_channel(block + 8, texel, snorm);
        break;
    default:
        return false;
    }
    for (i = 0; i < 4u; i++) {
        float v = (img->fmt.num == RDNA_NUM_SRGB && i < 3u) ? bc_srgb(c[i])
                                                            : c[i];
        memcpy(&out[i], &v, 4);
    }
    return true;
}

bool prospero_surf_parse_image(const uint32_t t[8], ProsperoImage *img)
{
    uint32_t i;

    memset(img, 0, sizeof(*img));
    img->base = (((uint64_t)(t[1] & 0xffu) << 32) | t[0]) << 8;
    img->format = (t[1] >> 20) & 0x1ffu;
    img->width = ((((t[2] & 0xfffu) << 2) | (t[1] >> 30)) + 1u);
    img->height = ((t[2] >> 14) & 0x3fffu) + 1u;
    for (i = 0; i < 4u; i++) {
        img->dst_sel[i] = (t[3] >> (i * 3u)) & 7u;
    }
    img->base_level = (t[3] >> 12) & 0xfu;
    img->last_level = (t[3] >> 16) & 0xfu;
    img->sw_mode = (t[3] >> 20) & 0x1fu;
    img->type = (t[3] >> 28) & 0xfu;
    img->depth = (t[4] & 0x1fffu) + 1u;
    img->base_array = (t[4] >> 16) & 0x1fffu;
    img->levels = ((t[5] >> 4) & 0xfu) + 1u;
    img->meta_pipe_aligned = (t[6] >> 19) & 1u;
    img->compressed = (t[6] >> 21) & 1u;
    img->meta = ((uint64_t)t[7] << 16) | ((uint64_t)(t[6] >> 24) << 8);
    if (!img->base) {
        return true;            /* null descriptor */
    }
    if (img->type < 8u) {
        return false;
    }
    if (img->format >= GFX10_IMG_BC1_UNORM &&
        img->format <= GFX10_IMG_BC7_SRGB) {
        bc_format(img);
    } else if (!rdna_format_from_unified(img->format, &img->fmt)) {
        return false;
    }
    if (img->type >= 14u) {         /* MSAA: LAST_LEVEL is log2(samples) */
        img->samples_log2 = img->last_level & 3u;
        img->base_level = 0;
        img->last_level = 0;
        img->levels = 1;
    } else if (img->levels <= img->last_level && img->last_level < 15u) {
        img->levels = img->last_level + 1u;
    }
    img->pipe_bank_xor = split_pipe_bank_xor(&img->base, img->fmt.bytes,
                                             img->sw_mode);
    img->pitch = img->width;
    /* Linear single-level 2D images may carry a custom pitch in DEPTH. */
    if (img->sw_mode == 0 && img->type == 9u && img->depth > img->width) {
        img->pitch = img->depth;
        img->depth = 1;
    }
    return true;
}

static uint64_t image_addr(const ProsperoImage *img, uint32_t x, uint32_t y,
                           uint32_t slice, uint32_t mip)
{
    ProsperoSurfDesc d = {
        .base = img->base,
        .width = img->width,
        .height = img->height,
        .pitch_px = img->pitch,
        .cpp = img->fmt.bytes,
        .sw_mode = img->sw_mode,
        .pipe_bank_xor = img->pipe_bank_xor,
        .levels = img->levels,
        .block = img->bc ? 4u : 1u,
    };

    return prospero_surf_addr_2d(&d, x / d.block, y / d.block, slice, mip);
}

static bool image_in_bounds(const ProsperoImage *img, uint32_t x, uint32_t y,
                            uint32_t slice, uint32_t mip)
{
    uint32_t layers = (img->type == 10u || img->type == 12u ||
                       img->type == 13u || img->type == 11u ||
                       img->type == 15u)
                      ? MAX(img->depth, img->base_array + 1u) : 1u;

    if (img->type == 11u) {
        layers = MAX(layers, 6u);
    }
    return mip < img->levels && x < MAX(1u, img->width >> mip) &&
           y < MAX(1u, img->height >> mip) && slice < layers;
}

static void store_texel(ProsperoTexelKind kind, const uint32_t v[4],
                        uint8_t *out, size_t index)
{
    unsigned i;

    if (kind == PROSPERO_TEXEL_RGBA32F) {
        memcpy(out + index * 16u, v, 16);
        return;
    }
    for (i = 0; i < 4u; i++) {
        float f;
        memcpy(&f, &v[i], 4);
        f = f > 0.0f ? MIN(f, 1.0f) : 0.0f;
        out[index * 4u + i] = (uint8_t)(f * 255.0f + 0.5f);
    }
}

static void apply_dst_sel(const ProsperoImage *img, const uint32_t in[4],
                          uint32_t out[4])
{
    uint32_t one = (img->fmt.num == RDNA_NUM_UINT ||
                    img->fmt.num == RDNA_NUM_SINT) ? 1u : 0x3f800000u;
    unsigned i;

    for (i = 0; i < 4u; i++) {
        switch (img->dst_sel[i]) {
        case 1: out[i] = one; break;
        case 4: case 5: case 6: case 7: out[i] = in[img->dst_sel[i] - 4u]; break;
        default: out[i] = 0; break;
        }
    }
}

bool prospero_surf_image_load(ProsperoGpuCp *cp, uint8_t vmid,
                              const ProsperoImage *img, uint32_t x,
                              uint32_t y, uint32_t slice, uint32_t mip,
                              uint32_t out[4])
{
    uint32_t mem[4];
    uint8_t raw[16];
    uint64_t addr;

    out[0] = out[1] = out[2] = out[3] = 0;
    if (!img->base || !image_in_bounds(img, x, y, slice, mip)) {
        return true;
    }
    addr = image_addr(img, x, y, slice, mip);
    if (img->compressed && img->meta) {
        uint8_t key = PS_DCC_UNCOMPRESSED;
        uint64_t key_addr = img->meta +
            prospero_surf_dcc_offset(addr - img->base, img->pipe_bank_xor,
                                     img->meta_pipe_aligned);
        if (!prospero_cp_mem_rw(cp, vmid, key_addr, &key, 1, false)) {
            return false;
        }
        if (key == PS_DCC_CLEAR_0000 || key == PS_DCC_CLEAR_0001 ||
            key == PS_DCC_CLEAR_1110 || key == PS_DCC_CLEAR_1111) {
            bool integer = img->fmt.num == RDNA_NUM_UINT ||
                           img->fmt.num == RDNA_NUM_SINT;
            uint32_t one = integer ? 1u : 0x3f800000u;
            mem[0] = mem[1] = mem[2] = (key & 0x80u) ? one : 0;
            mem[3] = (key & 0x40u) ? one : 0;
            apply_dst_sel(img, mem, out);
            return true;
        }
        if (key != PS_DCC_UNCOMPRESSED) {
            /* A register clear needs CB state a T# does not carry. */
            warn_dcc_code(key);
        }
    }
    if (!prospero_cp_mem_rw(cp, vmid, addr, raw, img->fmt.bytes, false)) {
        return false;
    }
    if (img->bc) {
        if (!bc_decode(img, raw, (y % 4u) * 4u + x % 4u, mem)) {
            return false;
        }
    } else {
        rdna_format_unpack(&img->fmt, raw, mem);
    }
    apply_dst_sel(img, mem, out);
    return true;
}

bool prospero_surf_image_store(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint32_t x,
                               uint32_t y, uint32_t slice, uint32_t mip,
                               const uint32_t in[4])
{
    uint32_t mem[4] = { 0 };
    uint8_t raw[16];
    uint64_t addr;
    unsigned i;

    if (!img->base || !image_in_bounds(img, x, y, slice, mip)) {
        return true;
    }
    if (img->bc) {
        return false;           /* shaders cannot write compressed images */
    }
    /* dst_sel names the source of each shader channel; invert it. */
    for (i = 0; i < 4u; i++) {
        if (img->dst_sel[i] >= 4u) {
            mem[img->dst_sel[i] - 4u] = in[i];
        }
    }
    addr = image_addr(img, x, y, slice, mip);
    rdna_format_pack(&img->fmt, mem, raw);
    if (!prospero_cp_mem_rw(cp, vmid, addr, raw, img->fmt.bytes, true)) {
        return false;
    }
    if (img->compressed && img->meta) {
        uint8_t key = PS_DCC_UNCOMPRESSED;
        uint64_t key_addr = img->meta +
            prospero_surf_dcc_offset(addr - img->base, img->pipe_bank_xor,
                                     img->meta_pipe_aligned);
        return prospero_cp_mem_rw(cp, vmid, key_addr, &key, 1, true);
    }
    return true;
}

static uint64_t image_slice_bytes(const ProsperoImage *img, uint32_t *level,
                                  uint64_t *level_off, uint32_t *pitch)
{
    ProsperoSurfDesc d = {
        .base = img->base,
        .width = img->width,
        .height = img->height,
        .pitch_px = img->pitch,
        .cpp = img->fmt.bytes,
        .sw_mode = img->sw_mode,
        .levels = img->levels,
        .block = img->bc ? 4u : 1u,
    };
    uint64_t slice_bytes = 0;

    *level_off = mip_layout(&d, level, &slice_bytes);
    if (pitch) {
        *pitch = level_pitch(&d, *level);
    }
    return slice_bytes;
}

void prospero_surf_image_range(const ProsperoImage *img, uint64_t *start,
                               uint64_t *size)
{
    uint32_t level = 0;
    uint64_t off, slice_bytes;

    *start = img->base;
    *size = 0;
    if (img->base) {
        slice_bytes = image_slice_bytes(img, &level, &off, NULL);
        *size = slice_bytes * ((uint64_t)img->base_array + 1u) *
                (1u << img->samples_log2);
    }
}

void prospero_surf_image_sample_plane(const ProsperoImage *img,
                                      uint32_t sample, ProsperoImage *out)
{
    ProsperoSurfPlane p;

    *out = *img;
    if (sample &&
        prospero_surf_linear_plane(img->base, img->width, img->height,
                                   MAX(img->pitch, img->width),
                                   img->fmt.bytes, img->sw_mode, &p)) {
        out->base = img->base + (uint64_t)sample * p.size;
    }
}

bool prospero_surf_image_read_level(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoImage *img, uint32_t level,
                                    uint32_t slice, ProsperoTexelKind kind,
                                    uint8_t *out)
{
    uint32_t w = MAX(1u, img->width >> level);
    uint32_t h = MAX(1u, img->height >> level);
    uint32_t blk = img->bc ? 4u : 1u;
    uint32_t ew = DIV_ROUND_UP(w, blk), eh = DIV_ROUND_UP(h, blk);
    uint32_t mip = level, pitch = 0, x, y, i;
    uint64_t level_off, slice_bytes, base, end, need;
    g_autofree uint8_t *raw = NULL;

    slice_bytes = image_slice_bytes(img, &mip, &level_off, &pitch);
    base = img->base + (uint64_t)slice * slice_bytes + level_off;
    {
        ProsperoSurfPlane p;
        if (!prospero_surf_linear_plane(base, MIN(ew, pitch), eh, pitch,
                                        img->fmt.bytes, img->sw_mode, &p)) {
            return false;
        }
        need = p.size;
    }
    end = img->base + (uint64_t)(slice + 1u) * slice_bytes;
    if (img->compressed && img->meta) {
        /* DCC keys are consulted per texel. */
        if (kind == PROSPERO_TEXEL_BLOCKS) {
            return false;
        }
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                uint32_t v[4];
                if (!prospero_surf_image_load(cp, vmid, img, x, y, slice,
                                              level, v)) {
                    return false;
                }
                store_texel(kind, v, out, (size_t)y * w + x);
            }
        }
        return true;
    }
    need = MIN(need, end > base ? end - base : need);
    raw = g_try_malloc0(need);
    if (!raw || !prospero_cp_mem_rw(cp, vmid, base, raw, need, false)) {
        return false;
    }
    for (y = 0; y < eh; y++) {
        for (x = 0; x < ew; x++) {
            uint64_t off = prospero_surf_pixel_offset_pbx(
                x, y, pitch, img->fmt.bytes, img->sw_mode, img->pipe_bank_xor);
            uint32_t mem[4], v[4];

            if (kind == PROSPERO_TEXEL_BLOCKS) {
                uint8_t *dst = out + ((size_t)y * ew + x) * img->fmt.bytes;
                if (off + img->fmt.bytes <= need) {
                    memcpy(dst, raw + off, img->fmt.bytes);
                } else {
                    memset(dst, 0, img->fmt.bytes);
                }
                continue;
            }
            if (img->bc) {
                for (i = 0; i < 16u; i++) {
                    uint32_t tx = x * 4u + i % 4u, ty = y * 4u + i / 4u;
                    if (tx >= w || ty >= h) {
                        continue;
                    }
                    memset(mem, 0, sizeof(mem));
                    if (off + img->fmt.bytes <= need &&
                        !bc_decode(img, raw + off, i, mem)) {
                        return false;
                    }
                    apply_dst_sel(img, mem, v);
                    store_texel(kind, v, out, (size_t)ty * w + tx);
                }
                continue;
            }
            memset(mem, 0, sizeof(mem));
            if (off + img->fmt.bytes <= need) {
                rdna_format_unpack(&img->fmt, raw + off, mem);
            }
            apply_dst_sel(img, mem, v);
            store_texel(kind, v, out, (size_t)y * w + x);
        }
    }
    return true;
}

/* Returns the texel index, or -1 for a border texel. */
static int32_t wrap_coord(int32_t c, int32_t size, uint32_t mode)
{
    int32_t m;

    switch (mode) {
    case 0:                                     /* repeat */
        m = c % size;
        return m < 0 ? m + size : m;
    case 1:                                     /* mirrored repeat */
        m = c % (2 * size);
        m = m < 0 ? m + 2 * size : m;
        return m < size ? m : 2 * size - 1 - m;
    case 3: case 5: case 7:                     /* mirror once */
        c = c < 0 ? -1 - c : c;
        if (mode == 7u && c >= size) {
            return -1;
        }
        return MIN(c, size - 1);
    case 6:                                     /* clamp to border */
        return (c < 0 || c >= size) ? -1 : c;
    default:                                    /* clamp to edge */
        return MAX(0, MIN(c, size - 1));
    }
}

static bool fetch_filtered_texel(ProsperoGpuCp *cp, uint8_t vmid,
                                 const ProsperoImage *img,
                                 const uint32_t ssharp[4], int32_t x,
                                 int32_t y, uint32_t slice, uint32_t mip,
                                 uint32_t out[4])
{
    if (x < 0 || y < 0) {
        uint32_t type = ssharp[3] >> 30;
        uint32_t rgb = (type == 2u) ? 0x3f800000u : 0;
        out[0] = out[1] = out[2] = rgb;
        out[3] = (type == 1u || type == 2u) ? 0x3f800000u : 0;
        return true;
    }
    return prospero_surf_image_load(cp, vmid, img, (uint32_t)x, (uint32_t)y,
                                    slice, mip, out);
}

bool prospero_surf_sample(ProsperoGpuCp *cp, uint8_t vmid,
                          const ProsperoImage *img, const uint32_t ssharp[4],
                          float u, float v, uint32_t slice, float lod,
                          uint32_t out[4])
{
    uint32_t clamp_x = ssharp[0] & 7u;
    uint32_t clamp_y = (ssharp[0] >> 3) & 7u;
    bool unnormalised = (ssharp[0] >> 15) & 1u;
    uint32_t filter = (lod > 0.0f) ? (ssharp[2] >> 22) & 3u
                                   : (ssharp[2] >> 20) & 3u;
    uint32_t mip, t[4][4], i, k;
    int32_t w, h, x0, y0, xs[2], ys[2];
    float fx, fy, tx, ty;
    bool integer;

    out[0] = out[1] = out[2] = out[3] = 0;
    if (!img->base) {
        return true;
    }
    lod = (lod > 0.0f) ? MIN(lod, 15.0f) : 0.0f;
    mip = MIN(img->base_level + (uint32_t)(lod + 0.5f),
              MIN(img->last_level, img->levels - 1u));
    w = (int32_t)MAX(1u, img->width >> mip);
    h = (int32_t)MAX(1u, img->height >> mip);
    if (!unnormalised) {
        u *= (float)w;
        v *= (float)h;
    }
    if (!(u > -1e9f && u < 1e9f) || !(v > -1e9f && v < 1e9f)) {
        u = v = 0.0f;
    }
    integer = img->fmt.num == RDNA_NUM_UINT || img->fmt.num == RDNA_NUM_SINT;
    if (!(filter & 1u) || integer) {            /* point sampling */
        return fetch_filtered_texel(cp, vmid, img, ssharp,
                                    wrap_coord((int32_t)floorf(u), w, clamp_x),
                                    wrap_coord((int32_t)floorf(v), h, clamp_y),
                                    slice, mip, out);
    }
    fx = u - 0.5f;
    fy = v - 0.5f;
    x0 = (int32_t)floorf(fx);
    y0 = (int32_t)floorf(fy);
    tx = fx - (float)x0;
    ty = fy - (float)y0;
    xs[0] = wrap_coord(x0, w, clamp_x);
    xs[1] = wrap_coord(x0 + 1, w, clamp_x);
    ys[0] = wrap_coord(y0, h, clamp_y);
    ys[1] = wrap_coord(y0 + 1, h, clamp_y);
    for (k = 0; k < 4u; k++) {
        if (!fetch_filtered_texel(cp, vmid, img, ssharp, xs[k & 1u],
                                  ys[k >> 1], slice, mip, t[k])) {
            return false;
        }
    }
    for (i = 0; i < 4u; i++) {
        float c[4], top, bot, res;
        for (k = 0; k < 4u; k++) {
            memcpy(&c[k], &t[k][i], 4);
        }
        top = c[0] * (1.0f - tx) + c[1] * tx;
        bot = c[2] * (1.0f - tx) + c[3] * tx;
        res = top * (1.0f - ty) + bot * ty;
        memcpy(&out[i], &res, 4);
    }
    return true;
}
