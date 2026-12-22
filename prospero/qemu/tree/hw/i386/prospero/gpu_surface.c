/*
 * Prospero GPU surface formats, GFX10 swizzle addressing (Oberon
 * GB_ADDR_CONFIG=0x44: 16 pipes, 256B interleave), mip layout, DCC
 * fast-clear metadata and texture sampling.
 *
 * The non-XOR modes 1/2/5/6/9/10 use AddrLib's exact Navi1x bit equations.
 * The _X/_T in-block equations and the DCC key addressing remain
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
/*
 * Exact GFX10 (Navi1x, which includes Oberon) bit equations of the non-XOR
 * standard and displayable modes SW_256B_S/D, SW_4KB_S/D and SW_64KB_S/D.
 * They are pipe independent. Encoded from the public AddrLib
 * GFX10_SW_PATTERN_NIBBLE01/NIBBLE2/NIBBLE3 tables selected by
 * GFX10_SW_{256,4K,64K}_{S,D}_PATINFO: entry = 0x00|n for Xn, 0x10|n for Yn,
 * 0xff for a byte-within-element bit. Guest software tiles CPU-written
 * textures (glyph atlases, image assets) with exactly these equations.
 */
#define PX(n) (n)
#define PY(n) (0x10 | (n))
#define P0 0xff
static const uint8_t gfx10_nibble01[8][8] = {
    { PX(0), PX(1), PX(2), PX(3), PY(0), PY(1), PY(2), PY(3) },
    { P0,    PX(0), PX(1), PX(2), PY(0), PY(1), PY(2), PX(3) },
    { P0,    P0,    PX(0), PX(1), PY(0), PY(1), PY(2), PX(2) },
    { P0,    P0,    P0,    PX(0), PY(0), PY(1), PX(1), PX(2) },
    { P0,    P0,    P0,    P0,    PY(0), PY(1), PX(0), PX(1) },
    { PX(0), PX(1), PX(2), PY(1), PY(0), PY(2), PX(3), PY(3) },
    { P0,    P0,    P0,    PX(0), PY(0), PX(1), PX(2), PY(1) },
    { P0,    P0,    P0,    P0,    PX(0), PY(0), PX(1), PY(1) },
};
/* NIBBLE2 and NIBBLE3 entries 1..5, indexed by log2(bytes per element). */
static const uint8_t gfx10_nibble2[5][4] = {
    { PY(4), PX(4), PY(5), PX(5) }, { PY(3), PX(4), PY(4), PX(5) },
    { PY(3), PX(3), PY(4), PX(4) }, { PY(2), PX(3), PY(3), PX(4) },
    { PY(2), PX(2), PY(3), PX(3) },
};
static const uint8_t gfx10_nibble3[5][4] = {
    { PY(6), PX(6), PY(7), PX(7) }, { PY(5), PX(6), PY(6), PX(7) },
    { PY(5), PX(5), PY(6), PX(6) }, { PY(4), PX(5), PY(5), PX(6) },
    { PY(4), PX(4), PY(5), PX(5) },
};
#undef PX
#undef PY

static inline uint32_t gfx10_pattern_bit(uint8_t e, uint32_t lx, uint32_t ly)
{
    if (e == P0) {
        return 0;
    }
    return ((e & 0x10u) ? (ly >> (e & 0xfu)) : (lx >> (e & 0xfu))) & 1u;
}

/* True for SW_256B_S/D, SW_4KB_S/D and SW_64KB_S/D. */
static bool gfx10_exact_mode(uint32_t sw_mode)
{
    return sw_mode == 1u || sw_mode == 2u || sw_mode == 5u ||
           sw_mode == 6u || sw_mode == 9u || sw_mode == 10u;
}

static uint32_t gfx10_exact_in_tile(uint32_t lx, uint32_t ly, uint32_t bpp_log2,
                                    uint32_t sw_mode, uint32_t tb_log2)
{
    static const uint8_t d01[5] = { 5, 1, 2, 6, 7 };   /* Navi1x _D */
    const uint8_t *n01 = gfx10_nibble01[(sw_mode & 3u) == 2u ? d01[bpp_log2]
                                                             : bpp_log2];
    uint32_t off = 0;

    for (uint32_t b = 0; b < 8u; b++) {
        off |= gfx10_pattern_bit(n01[b], lx, ly) << b;
    }
    for (uint32_t b = 8u; b < tb_log2 && b < 12u; b++) {
        off |= gfx10_pattern_bit(gfx10_nibble2[bpp_log2][b - 8u], lx, ly) << b;
    }
    for (uint32_t b = 12u; b < tb_log2 && b < 16u; b++) {
        off |= gfx10_pattern_bit(gfx10_nibble3[bpp_log2][b - 12u], lx, ly) << b;
    }
    return off;
}
#undef P0

static uint32_t gfx10_eval_in_tile(uint32_t lx, uint32_t ly, uint32_t cpp,
                                   uint32_t sw_mode, uint32_t tile_bytes,
                                   uint32_t pipe_bank_xor)
{
    uint32_t bpp_log2 = ctz32(MAX(1u, cpp));
    uint32_t tb_log2 = ctz32(tile_bytes);
    uint32_t kind = sw_mode & 3u; /* 0=_Z, 1=_S, 2=_D, 3=_R */
    uint32_t off = 0;
    uint32_t xb = 0, yb = 0;

    if (gfx10_exact_mode(sw_mode) && bpp_log2 <= 4u) {
        return gfx10_exact_in_tile(lx, ly, bpp_log2, sw_mode, tb_log2) &
               (tile_bytes - 1u);
    }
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

/*
 * perf-max: memory layout of a colour target as a texture would see it:
 * element format, which RGBA channel memory component n holds, swizzle mode
 * and pipe/bank XOR. False for targets with a mip/slice view.
 */
bool prospero_surf_cb_layout(const CpColorTarget *rt, RdnaFormat *fmt,
                             uint8_t chan[4], uint32_t *sw_mode,
                             uint32_t *pbx)
{
    CbView v;

    if ((rt->view & 0x3c001fffu) || !cb_view(rt, &v)) {
        return false;
    }
    *fmt = v.fmt;
    memcpy(chan, v.chan, 4);
    *sw_mode = v.sw_mode;
    *pbx = v.pbx;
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

/*
 * Swizzle walker for whole planes. The in-tile offset depends only on the
 * position inside the tile (plus element size, mode and pipe/bank XOR), so
 * it is cached per (bpe, sw_mode, pbx) and reused across loads/stores/textures;
 * the result is identical to prospero_surf_pixel_offset_pbx().
 */
typedef struct PlaneWalk {
    uint32_t tw, th, tb, tpr;
    uint32_t tw_shift, tw_mask, th_shift, th_mask;
    uint32_t *tab;              /* NULL for linear planes; a reference */
} PlaneWalk;

static void plane_walk_clear(PlaneWalk *w)
{
    g_clear_pointer(&w->tab, g_atomic_rc_box_release);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(PlaneWalk, plane_walk_clear)

#define PLANE_WALK_CACHE_SIZE 64u

static struct {
    bool valid;
    uint32_t bpe, sw_mode, pbx;
    uint32_t *tab;              /* reference counted: walks may outlive it */
    uint64_t stamp;
} g_pw_cache[PLANE_WALK_CACHE_SIZE];
static uint64_t g_pw_stamp;
static volatile int g_pw_spin;

static inline void pw_lock(void)
{
    while (__atomic_test_and_set(&g_pw_spin, __ATOMIC_ACQUIRE)) {
        /* spin */
    }
}

static inline void pw_unlock(void)
{
    __atomic_clear(&g_pw_spin, __ATOMIC_RELEASE);
}

/* A new reference to the cached table of a plane, or NULL. Lock held. */
static uint32_t *pw_lookup(const ProsperoSurfPlane *p)
{
    uint32_t i;

    for (i = 0; i < PLANE_WALK_CACHE_SIZE; i++) {
        if (g_pw_cache[i].valid &&
            g_pw_cache[i].bpe == p->bpe &&
            g_pw_cache[i].sw_mode == p->sw_mode &&
            g_pw_cache[i].pbx == p->pbx) {
            g_pw_cache[i].stamp = ++g_pw_stamp;
            return g_atomic_rc_box_acquire(g_pw_cache[i].tab);
        }
    }
    return NULL;
}

/* `w` must be empty: it receives a reference (see plane_walk_clear). */
static void plane_walk_init(const ProsperoSurfPlane *p, PlaneWalk *w)
{
    uint32_t lx, ly, i, slot = 0;
    uint32_t tw, th, tb;
    uint32_t *tab, *old = NULL;

    memset(w, 0, sizeof(*w));
    if (p->sw_mode == 0) {
        return;
    }
    prospero_surf_tile_dims(p->bpe, p->sw_mode, &tw, &th, &tb);
    w->tw = tw;
    w->th = th;
    w->tb = tb;
    w->tw_shift = ctz32(tw);
    w->tw_mask = tw - 1u;
    w->th_shift = ctz32(th);
    w->th_mask = th - 1u;
    w->tpr = MAX(1u, (p->pitch + tw - 1u) / tw);

    pw_lock();
    w->tab = pw_lookup(p);
    pw_unlock();
    if (w->tab) {
        return;
    }

    tab = g_atomic_rc_box_alloc((size_t)tw * th * sizeof(*tab));
    for (ly = 0; ly < th; ly++) {
        for (lx = 0; lx < tw; lx++) {
            tab[ly * tw + lx] =
                gfx10_eval_in_tile(lx, ly, p->bpe, p->sw_mode, tb, p->pbx);
        }
    }

    pw_lock();
    w->tab = pw_lookup(p);
    if (w->tab) {
        /* Another thread was faster. */
        old = tab;
    } else {
        for (i = 1; i < PLANE_WALK_CACHE_SIZE; i++) {
            if (g_pw_cache[i].stamp < g_pw_cache[slot].stamp) {
                slot = i;
            }
        }
        old = g_pw_cache[slot].tab;
        g_pw_cache[slot].bpe = p->bpe;
        g_pw_cache[slot].sw_mode = p->sw_mode;
        g_pw_cache[slot].pbx = p->pbx;
        g_pw_cache[slot].tab = tab;
        g_pw_cache[slot].stamp = ++g_pw_stamp;
        g_pw_cache[slot].valid = true;
        w->tab = g_atomic_rc_box_acquire(tab);
    }
    pw_unlock();
    g_clear_pointer(&old, g_atomic_rc_box_release);
}

/* Tiled byte offsets of pixels [0, width) of row y. */
static void plane_walk_row(const ProsperoSurfPlane *p, const PlaneWalk *w,
                           uint32_t y, uint64_t *offs)
{
    uint32_t x;

    if (!w->tab) {
        uint64_t base = (uint64_t)y * p->pitch * p->bpe;
        for (x = 0; x < p->width; x++) {
            offs[x] = base + (uint64_t)x * p->bpe;
        }
        return;
    }

    const uint32_t *row = w->tab + (size_t)(y & w->th_mask) * w->tw;
    uint64_t trow = (uint64_t)(y >> w->th_shift) * w->tpr;
    uint32_t tw_shift = w->tw_shift;
    uint32_t tw_mask = w->tw_mask;
    uint64_t tb = w->tb;

    for (x = 0; x < p->width; x++) {
        offs[x] = (trow + (x >> tw_shift)) * tb + row[x & tw_mask];
    }
}

/*
 * Tile-major walkers (perf-max). The row-major walk scattered every pixel of
 * a 3840-wide row over 30 different 64 KiB tiles, so each row of a 4K target
 * touched ~2 MiB of tiled memory with no locality. Walking one tile at a
 * time keeps the tiled side inside a 64 KiB window (L2 resident) and the
 * linear side in tw-pixel runs; it also lets the store skip unchanged
 * tw-pixel segments instead of whole rows. Results are byte-identical to the
 * row-major walk: same offsets, same bounds checks, same dirty ranges.
 */
static inline void plane_px_copy(uint8_t *d, const uint8_t *s, uint32_t bpe)
{
    switch (bpe) {
    case 1: *d = *s; break;
    case 2: memcpy(d, s, 2); break;
    case 4: memcpy(d, s, 4); break;
    case 8: memcpy(d, s, 8); break;
    case 16: memcpy(d, s, 16); break;
    default: memcpy(d, s, bpe); break;
    }
}

static void plane_gather_tiled(const ProsperoSurfPlane *p, const PlaneWalk *w,
                               uint8_t *linear)
{
    const uint32_t bpe = p->bpe, tw = w->tw, th = w->th;
    uint32_t tx, ty, lx, ly;

    for (ty = 0; ty * th < p->height; ty++) {
        uint32_t y0 = ty * th, ny = MIN(th, p->height - y0);

        for (tx = 0; tx * tw < p->width; tx++) {
            uint32_t x0 = tx * tw, nx = MIN(tw, p->width - x0);
            uint64_t tbase = ((uint64_t)ty * w->tpr + tx) * w->tb;
            const uint8_t *tile = p->tiled + tbase;
            bool full = tbase + w->tb <= p->size;

            for (ly = 0; ly < ny; ly++) {
                const uint32_t *row = w->tab + (size_t)ly * tw;
                uint8_t *dst = linear +
                               ((size_t)(y0 + ly) * p->width + x0) * bpe;

                if (full && bpe == 4u) {
                    for (lx = 0; lx < nx; lx++) {
                        memcpy(dst + lx * 4u, tile + row[lx], 4);
                    }
                } else if (full) {
                    for (lx = 0; lx < nx; lx++) {
                        plane_px_copy(dst + (size_t)lx * bpe, tile + row[lx],
                                      bpe);
                    }
                } else {
                    for (lx = 0; lx < nx; lx++) {
                        uint64_t off = tbase + row[lx];

                        if (off + bpe > p->size) {
                            memset(dst + (size_t)lx * bpe, 0, bpe);
                        } else {
                            plane_px_copy(dst + (size_t)lx * bpe,
                                          p->tiled + off, bpe);
                        }
                    }
                }
            }
        }
    }
}

/* Scatter one changed tw-pixel segment; updates per-256B dirty ranges. */
static inline void plane_scatter_seg(ProsperoSurfPlane *p, uint64_t tbase,
                                     bool full, const uint32_t *row,
                                     const uint8_t *src, uint32_t nx,
                                     uint16_t *lo, uint16_t *hi)
{
    const uint32_t bpe = p->bpe;
    uint32_t lx;

    for (lx = 0; lx < nx; lx++, src += bpe) {
        uint64_t off = tbase + row[lx], b;

        if (!full && off + bpe > p->size) {
            continue;
        }
        if (bpe == 4u) {
            uint32_t v = ldl_he_p(src);

            if (ldl_he_p(p->tiled + off) == v) {
                continue;
            }
            stl_he_p(p->tiled + off, v);
        } else {
            if (!memcmp(p->tiled + off, src, bpe)) {
                continue;
            }
            memcpy(p->tiled + off, src, bpe);
        }
        b = off >> 8;
        lo[b] = MIN(lo[b], (uint16_t)(off & 255u));
        hi[b] = MAX(hi[b], (uint16_t)((off & 255u) + bpe));
    }
}

static void plane_scatter_tiled(ProsperoSurfPlane *p, const PlaneWalk *w,
                                const uint8_t *linear, const uint8_t *rowdirty,
                                uint16_t *lo, uint16_t *hi)
{
    const uint32_t bpe = p->bpe, tw = w->tw, th = w->th;
    const size_t row_bytes = (size_t)p->width * bpe;
    uint32_t tx, ty, ly;

    for (ty = 0; ty * th < p->height; ty++) {
        uint32_t y0 = ty * th, ny = MIN(th, p->height - y0);
        bool any = false;

        for (ly = 0; ly < ny && !any; ly++) {
            any = rowdirty[y0 + ly];
        }
        if (!any) {
            continue;
        }
        for (tx = 0; tx * tw < p->width; tx++) {
            uint32_t x0 = tx * tw, nx = MIN(tw, p->width - x0);
            uint64_t tbase = ((uint64_t)ty * w->tpr + tx) * w->tb;
            bool full = tbase + w->tb <= p->size;
            size_t seg = (size_t)nx * bpe;
            bool tile_dirty = !p->linear;

            for (ly = 0; ly < ny && !tile_dirty; ly++) {
                size_t lin = (size_t)(y0 + ly) * row_bytes + (size_t)x0 * bpe;

                tile_dirty = rowdirty[y0 + ly] &&
                             memcmp(p->linear + lin, linear + lin, seg);
            }
            if (!tile_dirty) {
                continue;
            }
            if (!full) {
                /* Edge tile past the end of the plane: exact per-pixel path. */
                for (ly = 0; ly < ny; ly++) {
                    size_t lin = (size_t)(y0 + ly) * row_bytes +
                                 (size_t)x0 * bpe;

                    plane_scatter_seg(p, tbase, false,
                                      w->tab + (size_t)ly * tw, linear + lin,
                                      nx, lo, hi);
                    if (p->linear) {
                        memcpy(p->linear + lin, linear + lin, seg);
                    }
                }
                continue;
            }
            /*
             * perf-max: a changed tile is rewritten whole and written back as
             * one contiguous 4/64 KiB range. Comparing every pixel and
             * tracking sub-block byte ranges split a fully redrawn 4K target
             * into ~95k separate guest writes (20 ms) and made the walk
             * branch-bound (55 ms). Bytes that did not change are written
             * back with the value memory already holds; DCC keys of the
             * tile's blocks become "uncompressed", and p->tiled holds their
             * expanded clear colour, so the decoded image is unchanged.
             */
            for (ly = 0; ly < ny; ly++) {
                const uint32_t *row = w->tab + (size_t)ly * tw;
                size_t lin = (size_t)(y0 + ly) * row_bytes + (size_t)x0 * bpe;
                const uint8_t *src = linear + lin;
                uint8_t *tile = p->tiled + tbase;
                uint32_t lx;

                if (bpe == 4u) {
                    for (lx = 0; lx < nx; lx++) {
                        memcpy(tile + row[lx], src + lx * 4u, 4);
                    }
                } else {
                    for (lx = 0; lx < nx; lx++) {
                        plane_px_copy(tile + row[lx], src + (size_t)lx * bpe,
                                      bpe);
                    }
                }
                if (p->linear) {
                    memcpy(p->linear + lin, src, seg);
                }
            }
            for (uint64_t b = tbase >> 8; b < (tbase + w->tb) >> 8; b++) {
                lo[b] = 0;
                hi[b] = 256u;
            }
        }
    }
}

/*
 * perf-max: write tracking of a plane (gpu_dirty.h). Watch before reading, so
 * a write racing with the read only costs a later compare.
 */
static void plane_watch(ProsperoGpuCp *cp, uint8_t vmid, ProsperoSurfPlane *p,
                        bool keys, bool *guest)
{
    p->key_watch.epoch = 0;
    if (prospero_cp_mem_watch(cp, vmid, p->base, p->size, &p->watch, guest) &&
        keys &&
        !prospero_cp_mem_watch(cp, vmid, p->dcc_base,
                               ROUND_UP(p->size >> 8, 16), &p->key_watch,
                               guest)) {
        p->watch.epoch = 0;
    }
}

static bool plane_unwritten(ProsperoGpuCp *cp, uint8_t vmid,
                            const ProsperoSurfPlane *p, bool keys)
{
    return prospero_cp_mem_unchanged(cp, vmid, p->base, p->size, &p->watch) &&
           (!keys ||
            prospero_cp_mem_unchanged(cp, vmid, p->dcc_base,
                                      ROUND_UP(p->size >> 8, 16),
                                      &p->key_watch));
}

/*
 * perf-max: plane_load split in two so a caller can compare the fetched
 * guest bytes with a cached copy before paying for the detile and upload.
 * Fetch: guest bytes into p->tiled with fast clears expanded (and p->keys).
 */
bool prospero_surf_plane_fetch(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const CpColorTarget *rt)
{
    uint64_t b;

    g_free(p->tiled);
    g_free(p->linear);
    g_free(p->keys);
    p->linear = NULL;
    p->keys = NULL;
    p->keys_final = 0;
    p->tiled = g_try_malloc(p->size);
    plane_watch(cp, vmid, p, p->dcc_base && rt, NULL);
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
    return true;
}

/*
 * perf-max: would prospero_surf_plane_fetch(fresh, rt) produce exactly
 * cached->tiled (and cached->keys)? Answered without fetching: the DCC keys
 * are read (size/256 bytes) and compared, blocks with an uncompressed key are
 * compared in place in guest memory, and fast-cleared blocks are compared
 * with the clear element they would expand to under `rt`.
 */
bool prospero_surf_plane_guest_same(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoSurfPlane *cached,
                                    ProsperoSurfPlane *fresh,
                                    const CpColorTarget *rt)
{
    g_autofree uint8_t *keys = NULL;
    uint64_t nblocks, nkeys, b, run_from = 0, run_to = 0;
    CbView v;

    /* perf-max: the linear shadow is optional (GPU-tiled stores drop it). */
    if (!cached->tiled || cached->size != fresh->size ||
        cached->base != fresh->base || cached->dcc_base != fresh->dcc_base ||
        cached->bpe != fresh->bpe || cached->pbx != fresh->pbx ||
        cached->pipe_aligned != fresh->pipe_aligned || !fresh->size) {
        return false;
    }
    /*
     * Not written since cached->tiled/keys were last known to match guest
     * memory. The clear words that expand DCC keys are part of `rt`, which
     * the caller has already matched with the cached target's.
     */
    if (!cached->keys == !(fresh->dcc_base && rt) &&
        plane_unwritten(cp, vmid, cached, cached->keys != NULL)) {
        fresh->watch = cached->watch;
        fresh->key_watch = cached->key_watch;
        return true;
    }
    plane_watch(cp, vmid, fresh, fresh->dcc_base && rt, NULL);
    if (!fresh->dcc_base || !rt) {
        /* fetch ignores DCC here too: the raw bytes are the plane */
        return !cached->keys &&
               prospero_cp_mem_equal(cp, vmid, fresh->base, cached->tiled,
                                     fresh->size);
    }
    nkeys = ROUND_UP(fresh->size >> 8, 16);
    if (!cached->keys || cached->nkeys != nkeys || !cb_view(rt, &v)) {
        return false;
    }
    keys = g_try_malloc(nkeys);
    if (!keys ||
        !prospero_cp_mem_rw(cp, vmid, fresh->dcc_base, keys, nkeys, false) ||
        memcmp(keys, cached->keys, nkeys)) {
        return false;
    }
    nblocks = DIV_ROUND_UP(fresh->size, 256u);
    for (b = 0; b < nblocks; b++) {
        uint64_t from = b << 8, to = MIN(from + 256u, fresh->size);
        uint64_t k = prospero_surf_dcc_offset(from, fresh->pbx,
                                              fresh->pipe_aligned);
        uint32_t rgba[4], i;
        uint8_t elem[16];

        if (k < nkeys && keys[k] != PS_DCC_UNCOMPRESSED &&
            (fresh->size >> 8) > b && dcc_clear_value(keys[k], rt, &v, rgba)) {
            /* expanded on fetch: compare with the clear element on the host */
            cb_pack(&v, rgba, elem);
            for (i = 0; i + fresh->bpe <= 256u; i += fresh->bpe) {
                if (memcmp(cached->tiled + from + i, elem, fresh->bpe)) {
                    return false;
                }
            }
            continue;
        }
        if (run_to == from) {
            run_to = to;
            continue;
        }
        if (run_to > run_from &&
            !prospero_cp_mem_equal(cp, vmid, fresh->base + run_from,
                                   cached->tiled + run_from,
                                   run_to - run_from)) {
            return false;
        }
        run_from = from;
        run_to = to;
    }
    return run_to <= run_from ||
           prospero_cp_mem_equal(cp, vmid, fresh->base + run_from,
                                 cached->tiled + run_from, run_to - run_from);
}

/* Detile p->tiled into `linear` and keep a linear shadow for the store. */
void prospero_surf_plane_detile(ProsperoSurfPlane *p, uint8_t *linear)
{
    g_auto(PlaneWalk) w = { 0 };
    g_autofree uint64_t *offs = NULL;
    uint32_t x, y;

    g_free(p->linear);
    p->linear = NULL;
    plane_walk_init(p, &w);
    if (w.tab) {
        plane_gather_tiled(p, &w, linear);
    } else {
        offs = g_new(uint64_t, MAX(1u, p->width));
        for (y = 0; y < p->height; y++) {
            uint8_t *dst = linear + (size_t)y * p->width * p->bpe;

            plane_walk_row(p, &w, y, offs);
            for (x = 0; x < p->width; x++, dst += p->bpe) {
                uint64_t off = offs[x];

                if (off + p->bpe > p->size) {
                    memset(dst, 0, p->bpe);
                } else {
                    memcpy(dst, p->tiled + off, p->bpe);
                }
            }
        }
    }
    {
        size_t linear_bytes = (size_t)p->width * p->bpe * p->height;
        if (linear_bytes) {
            p->linear = g_try_malloc(linear_bytes);
            if (p->linear) {
                memcpy(p->linear, linear, linear_bytes);
            }
        }
    }
}

bool prospero_surf_plane_load(ProsperoGpuCp *cp, uint8_t vmid,
                              ProsperoSurfPlane *p, const CpColorTarget *rt,
                              uint8_t *linear)
{
    if (!prospero_surf_plane_fetch(cp, vmid, p, rt)) {
        return false;
    }
    prospero_surf_plane_detile(p, linear);
    return true;
}

static bool plane_store_ranges(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const uint16_t *lo,
                               const uint16_t *hi, int64_t t0, int64_t t1);

void prospero_surf_walk_info_clear(ProsperoSurfWalkInfo *wi)
{
    g_clear_pointer(&wi->tab, g_atomic_rc_box_release);
}

bool prospero_surf_plane_walk_info(const ProsperoSurfPlane *p,
                                   ProsperoSurfWalkInfo *wi)
{
    g_auto(PlaneWalk) w = { 0 };

    plane_walk_init(p, &w);
    if (!w.tab) {
        return false;
    }
    wi->tw = w.tw;
    wi->th = w.th;
    wi->tb = w.tb;
    wi->tpr = w.tpr;
    wi->tw_shift = w.tw_shift;
    wi->tw_mask = w.tw_mask;
    wi->th_shift = w.th_shift;
    wi->th_mask = w.th_mask;
    wi->tab = g_steal_pointer(&w.tab);
    return true;
}

bool prospero_surf_plane_keys_final(ProsperoSurfPlane *p)
{
    g_autofree uint32_t *min_x = NULL, *min_y = NULL;
    uint64_t b;
    g_auto(PlaneWalk) w = { 0 };
    uint32_t x, y, per_tile;

    if (!p->keys) {
        return false;
    }
    if (p->keys_final) {
        return p->keys_final > 0;
    }
    p->keys_final = -1;
    plane_walk_init(p, &w);
    if (!w.tab || w.tb < 256u) {
        return false;
    }
    /* The top left pixel of each 256-byte block (a rectangle) in a tile. */
    per_tile = w.tb >> 8;
    min_x = g_new(uint32_t, per_tile);
    min_y = g_new(uint32_t, per_tile);
    memset(min_x, 0xff, per_tile * sizeof(*min_x));
    memset(min_y, 0xff, per_tile * sizeof(*min_y));
    for (y = 0; y < w.th; y++) {
        for (x = 0; x < w.tw; x++) {
            uint32_t i = w.tab[(size_t)y * w.tw + x] >> 8;

            min_x[i] = MIN(min_x[i], x);
            min_y[i] = MIN(min_y[i], y);
        }
    }
    for (b = 0; b < DIV_ROUND_UP(p->size, 256u); b++) {
        uint64_t k = prospero_surf_dcc_offset(b << 8, p->pbx, p->pipe_aligned);
        uint64_t tile = b / per_tile;
        uint32_t i = b % per_tile;

        if (k < p->nkeys && p->keys[k] != PS_DCC_UNCOMPRESSED &&
            (tile % w.tpr) * w.tw + min_x[i] < p->width &&
            (tile / w.tpr) * w.th + min_y[i] < p->height) {
            return false;
        }
    }
    p->keys_final = 1;
    return true;
}

/*
 * perf-max: store from pixels already laid out in tiled order (`tiled`, as
 * plane_walk places them; bytes of pixels outside the image undefined).
 * Tiles wholly inside the image are compared with p->tiled and copied whole
 * when they differ; in edge tiles only the image's own pixels are compared.
 * Guest memory decodes to the same image prospero_surf_plane_store() leaves
 * (without DCC: the same bytes; with it, unchanged fast-cleared blocks stay
 * cleared). The linear shadow is dropped: tiles are compared in tiled space.
 */
bool prospero_surf_plane_store_tiled(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const uint8_t *tiled)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u);
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    g_auto(PlaneWalk) w = { 0 };
    uint32_t tx, ty, ly;
    int64_t t0, t1;

    if (!p->tiled) {
        return false;
    }
    t0 = prospero_gpu_prof_now();
    plane_walk_init(p, &w);
    if (!w.tab) {
        return false;
    }
    g_free(p->linear);
    p->linear = NULL;
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    for (ty = 0; ty * w.th < p->height; ty++) {
        uint32_t y0 = ty * w.th, ny = MIN(w.th, p->height - y0);

        for (tx = 0; tx * w.tw < p->width; tx++) {
            uint32_t x0 = tx * w.tw, nx = MIN(w.tw, p->width - x0);
            uint64_t tbase = ((uint64_t)ty * w.tpr + tx) * w.tb;
            bool full = tbase + w.tb <= p->size;

            if (full && nx == w.tw && ny == w.th) {
                if (!memcmp(p->tiled + tbase, tiled + tbase, w.tb)) {
                    continue;
                }
                memcpy(p->tiled + tbase, tiled + tbase, w.tb);
                for (uint64_t b = tbase >> 8; b < (tbase + w.tb) >> 8; b++) {
                    lo[b] = 0;
                    hi[b] = 256u;
                }
                continue;
            }
            /* Edge tile: only the image's own pixels, compared in place. */
            for (ly = 0; ly < ny; ly++) {
                const uint32_t *row = w.tab + (size_t)ly * w.tw;
                uint32_t lx;

                for (lx = 0; lx < nx; lx++) {
                    uint64_t off = tbase + row[lx], b;

                    if ((!full && off + p->bpe > p->size) ||
                        !memcmp(p->tiled + off, tiled + off, p->bpe)) {
                        continue;
                    }
                    memcpy(p->tiled + off, tiled + off, p->bpe);
                    b = off >> 8;
                    lo[b] = MIN(lo[b], (uint16_t)(off & 255u));
                    hi[b] = MAX(hi[b], (uint16_t)((off & 255u) + p->bpe));
                }
            }
        }
    }
    t1 = prospero_gpu_prof_now();
    return plane_store_ranges(cp, vmid, p, lo, hi, t0, t1);
}

bool prospero_surf_plane_store(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const uint8_t *linear)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u), b;
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    g_autofree uint64_t *offs = NULL;
    g_auto(PlaneWalk) w = { 0 };
    bool walk_ready = false;
    size_t row_bytes = (size_t)p->width * p->bpe;
    uint32_t x, y;
    int64_t t0, t1;

    if (!p->tiled) {
        return false;
    }
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    t0 = prospero_gpu_prof_now();
    plane_walk_init(p, &w);
    if (w.tab) {
        /* Row pre-pass: sequential compare against the shadow. */
        g_autofree uint8_t *rowdirty = g_malloc(MAX(1u, p->height));
        bool any = false;

        for (y = 0; y < p->height; y++) {
            rowdirty[y] = !p->linear ||
                          memcmp(p->linear + (size_t)y * row_bytes,
                                 linear + (size_t)y * row_bytes, row_bytes);
            any |= rowdirty[y];
        }
        if (any) {
            plane_scatter_tiled(p, &w, linear, rowdirty, lo, hi);
        }
        goto dirty_ranges;
    }
    offs = g_new(uint64_t, MAX(1u, p->width));
    for (y = 0; y < p->height; y++) {
        const uint8_t *row_src = linear + (size_t)y * row_bytes;
        const uint8_t *src = row_src;
        uint8_t *shadow = p->linear ? p->linear + (size_t)y * row_bytes : NULL;

        if (shadow && !memcmp(shadow, row_src, row_bytes)) {
            continue;
        }
        if (!walk_ready) {
            plane_walk_init(p, &w);
            walk_ready = true;
        }
        plane_walk_row(p, &w, y, offs);
        if (p->bpe == 4u) {
            for (x = 0; x < p->width; x++, src += 4u) {
                uint64_t off = offs[x];
                uint32_t v;

                if (off + 4u > p->size) {
                    continue;
                }
                v = ldl_he_p(src);
                if (ldl_he_p(p->tiled + off) == v) {
                    continue;
                }
                stl_he_p(p->tiled + off, v);
                b = off >> 8;
                lo[b] = MIN(lo[b], (uint16_t)(off & 255u));
                hi[b] = MAX(hi[b], (uint16_t)((off & 255u) + 4u));
            }
        } else {
            for (x = 0; x < p->width; x++, src += p->bpe) {
                uint64_t off = offs[x];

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
        if (shadow) {
            memcpy(shadow, row_src, row_bytes);
        }
    }
dirty_ranges:
    t1 = prospero_gpu_prof_now();
    return plane_store_ranges(cp, vmid, p, lo, hi, t0, t1);
}

/*
 * Dirty byte ranges per 256B block, merged where they abut. DCC keys of
 * blocks that become uncompressed are written back as one range.
 */
static bool plane_store_ranges(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const uint16_t *lo,
                               const uint16_t *hi, int64_t t0, int64_t t1)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u), b;
    uint64_t run_from = 0, run_to = 0;
    uint64_t key_lo = UINT64_MAX, key_hi = 0, ndirty = 0, nruns = 0, nkeys = 0;
    /* Only blocks that changed are stored: the others must still match. */
    bool known = plane_unwritten(cp, vmid, p, p->keys != NULL), guest = false;

    for (b = 0; b < nblocks; b++) {
        uint64_t from = lo[b], to = hi[b];

        if (!to || (p->skip && test_bit(((p->base & 4095u) + (b << 8)) >> 12,
                                        p->skip))) {
            continue;
        }
        ndirty++;
        if (p->keys) {
            uint64_t k = prospero_surf_dcc_offset(b << 8, p->pbx,
                                                  p->pipe_aligned);
            if (k < p->nkeys && p->keys[k] != PS_DCC_UNCOMPRESSED) {
                /* The rest of a cleared block must reach memory too. */
                from = 0;
                to = MIN(256u, p->size - (b << 8));
                p->keys[k] = PS_DCC_UNCOMPRESSED;
                key_lo = MIN(key_lo, k);
                key_hi = MAX(key_hi, k + 1u);
                nkeys++;
            }
        }
        from += b << 8;
        to += b << 8;
        if (run_to && run_to == from) {
            run_to = to;
            continue;
        }
        if (run_to &&
            !prospero_cp_mem_rw(cp, vmid, p->base + run_from,
                                p->tiled + run_from, run_to - run_from,
                                true)) {
            return false;
        }
        run_from = from;
        run_to = to;
        nruns++;
    }
    if (run_to &&
        !prospero_cp_mem_rw(cp, vmid, p->base + run_from, p->tiled + run_from,
                            run_to - run_from, true)) {
        return false;
    }
    if (key_hi &&
        !prospero_cp_mem_rw(cp, vmid, p->dcc_base + key_lo, p->keys + key_lo,
                            key_hi - key_lo, true)) {
        return false;
    }
    if (nkeys) {
        p->keys_final = 0;
    }
    /* Our own writes are part of p->tiled now; a vCPU's are not. */
    plane_watch(cp, vmid, p, p->keys != NULL, &guest);
    if (!known || guest) {
        p->watch.epoch = 0;
    }
    if (prospero_gpu_prof_on()) {
        qemu_log("prospero-prof: rt-store %ux%u bpe=%u sw=%u blocks=%" PRIu64
                 " dirty=%" PRIu64 " runs=%" PRIu64 " dcc-resets=%" PRIu64
                 " walk=%" PRId64 "ms mem=%" PRId64 "ms\n",
                 p->width, p->height, p->bpe, p->sw_mode, nblocks,
                 ndirty, nruns, nkeys, (t1 - t0) / 1000000,
                 (prospero_gpu_prof_now() - t1) / 1000000);
    }
    return true;
}

void prospero_surf_plane_free(ProsperoSurfPlane *p)
{
    g_free(p->tiled);
    g_free(p->linear);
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

bool prospero_surf_image_slice_range(const ProsperoImage *img, uint32_t slice,
                                     uint64_t *start, uint64_t *size)
{
    uint32_t level = 0;
    uint64_t off;

    if (!img->base || (img->compressed && img->meta)) {
        return false;           /* the DCC metadata lies elsewhere */
    }
    *size = image_slice_bytes(img, &level, &off, NULL);
    *start = img->base + (uint64_t)slice * *size;
    return *size != 0;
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
    g_autofree uint64_t *offs = NULL;
    ProsperoSurfPlane p;
    g_auto(PlaneWalk) walk = { 0 };

    slice_bytes = image_slice_bytes(img, &mip, &level_off, &pitch);
    base = img->base + (uint64_t)slice * slice_bytes + level_off;
    if (!prospero_surf_linear_plane(base, MIN(ew, pitch), eh, pitch,
                                    img->fmt.bytes, img->sw_mode, &p)) {
        return false;
    }
    need = p.size;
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
    /* Same offsets as prospero_surf_pixel_offset_pbx(), cached table. */
    p.width = ew;
    p.pitch = pitch;
    p.bpe = img->fmt.bytes;
    p.sw_mode = img->sw_mode;
    p.pbx = img->pipe_bank_xor;
    plane_walk_init(&p, &walk);
    if (kind == PROSPERO_TEXEL_BLOCKS && walk.tab) {
        /* perf-max: raw elements (BCn or native host format), tile-major. */
        p.height = eh;
        p.tiled = raw;
        p.size = need;
        plane_gather_tiled(&p, &walk, out);
        p.tiled = NULL;
        return true;
    }
    offs = g_new(uint64_t, MAX(1u, ew));

    /*
     * Fast integer path for 8-bit UNORM textures (R8, RG8, RGBA8, BGRA8 etc.):
     * avoids float unpack + float->u8 repack per texel (~10x faster for UI).
     */
    bool fast_u8 = (kind == PROSPERO_TEXEL_RGBA8 && !img->bc &&
                    img->fmt.num == RDNA_NUM_UNORM &&
                    img->fmt.ncomp >= 1u && img->fmt.ncomp <= 4u &&
                    img->fmt.bytes == img->fmt.ncomp);
    if (fast_u8) {
        for (i = 0; i < img->fmt.ncomp; i++) {
            if (img->fmt.bits[i] != 8u) {
                fast_u8 = false;
                break;
            }
        }
    }
    if (fast_u8) {
        int8_t ch_src[4];
        uint8_t ch_const[4];
        uint8_t bpe = img->fmt.bytes;

        for (i = 0; i < 4u; i++) {
            uint8_t sel = img->dst_sel[i];
            if (sel == 1u) {
                ch_src[i] = -1;
                ch_const[i] = 255u;
            } else if (sel >= 4u && sel <= 7u) {
                uint8_t c = sel - 4u;
                if (c < img->fmt.ncomp) {
                    ch_src[i] = (int8_t)c;
                    ch_const[i] = 0u;
                } else {
                    ch_src[i] = -1;
                    ch_const[i] = (c == 3u) ? 255u : 0u;
                }
            } else {
                ch_src[i] = -1;
                ch_const[i] = 0u;
            }
        }
        bool identity_rgba8 = (bpe == 4u && ch_src[0] == 0 && ch_src[1] == 1 &&
                               ch_src[2] == 2 && ch_src[3] == 3);
        for (y = 0; y < eh; y++) {
            uint8_t *dst_row = out + (size_t)y * w * 4u;
            plane_walk_row(&p, &walk, y, offs);
            if (identity_rgba8) {
                for (x = 0; x < ew; x++, dst_row += 4u) {
                    uint64_t off = offs[x];
                    if (off + 4u <= need) {
                        stl_he_p(dst_row, ldl_he_p(raw + off));
                    } else {
                        stl_he_p(dst_row, 0);
                    }
                }
            } else {
                for (x = 0; x < ew; x++, dst_row += 4u) {
                    uint64_t off = offs[x];
                    if (off + bpe <= need) {
                        const uint8_t *sp = raw + off;
                        dst_row[0] = ch_src[0] >= 0 ? sp[ch_src[0]] : ch_const[0];
                        dst_row[1] = ch_src[1] >= 0 ? sp[ch_src[1]] : ch_const[1];
                        dst_row[2] = ch_src[2] >= 0 ? sp[ch_src[2]] : ch_const[2];
                        dst_row[3] = ch_src[3] >= 0 ? sp[ch_src[3]] : ch_const[3];
                    } else {
                        dst_row[0] = ch_src[0] >= 0 ? 0u : ch_const[0];
                        dst_row[1] = ch_src[1] >= 0 ? 0u : ch_const[1];
                        dst_row[2] = ch_src[2] >= 0 ? 0u : ch_const[2];
                        dst_row[3] = ch_src[3] >= 0 ? 0u : ch_const[3];
                    }
                }
            }
        }
        return true;
    }

    for (y = 0; y < eh; y++) {
        plane_walk_row(&p, &walk, y, offs);
        for (x = 0; x < ew; x++) {
            uint64_t off = offs[x];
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

static inline uint64_t hash_mix_bytes(uint64_t h, const uint8_t *data, size_t n)
{
    size_t i = 0;

    /*
     * perf-max: four independent lanes over 32-byte blocks. The single
     * multiply chain was latency bound (~2 GB/s); a 4K texture or target is
     * 33 MB and is re-hashed on every flush-level revalidation. Only used as
     * an in-memory cache key, so the value may change between builds.
     */
    if (n >= 64u) {
        uint64_t a = h, b = h ^ 0x6a09e667f3bcc909ULL;
        uint64_t c = h ^ 0xbb67ae8584caa73bULL, d = h ^ 0x3c6ef372fe94f82bULL;

        while (i + 32u <= n) {
            a = (a ^ ldq_he_p(data + i)) * 0x9e3779b97f4a7c15ULL;
            b = (b ^ ldq_he_p(data + i + 8u)) * 0xc2b2ae3d27d4eb4fULL;
            c = (c ^ ldq_he_p(data + i + 16u)) * 0x165667b19e3779f9ULL;
            d = (d ^ ldq_he_p(data + i + 24u)) * 0x27d4eb2f165667c5ULL;
            a ^= a >> 29;
            b ^= b >> 31;
            c ^= c >> 27;
            d ^= d >> 33;
            i += 32u;
        }
        h = (a * 0x9e3779b97f4a7c15ULL) ^ (b * 0xc2b2ae3d27d4eb4fULL) ^
            (c * 0x165667b19e3779f9ULL) ^ (d * 0x27d4eb2f165667c5ULL) ^ n;
    }
    while (i + 8u <= n) {
        uint64_t v = ldq_he_p(data + i);
        h ^= v;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
        i += 8u;
    }
    while (i < n) {
        h = (h ^ data[i++]) * 1099511628211ULL;
    }
    return h;
}

bool prospero_surf_image_raw_hash(ProsperoGpuCp *cp, uint8_t vmid,
                                  const ProsperoImage *img, uint32_t first,
                                  uint32_t levels, uint32_t slice,
                                  uint64_t *hash_out, uint64_t *len_out)
{
    uint32_t blk = img->bc ? 4u : 1u;
    uint64_t h = 14695981039346656037ULL;
    uint64_t total = 0;
    g_autofree uint8_t *raw = NULL;
    size_t raw_cap = 0;
    uint32_t i;

    if (!img->base || (img->compressed && img->meta)) {
        return false;
    }
    for (i = 0; i < levels; i++) {
        uint32_t level = first + i;
        uint32_t w = MAX(1u, img->width >> level);
        uint32_t h_px = MAX(1u, img->height >> level);
        uint32_t ew = DIV_ROUND_UP(w, blk), eh = DIV_ROUND_UP(h_px, blk);
        uint32_t mip = level, pitch = 0;
        uint64_t level_off, slice_bytes, base, end, need;
        ProsperoSurfPlane p;

        slice_bytes = image_slice_bytes(img, &mip, &level_off, &pitch);
        base = img->base + (uint64_t)slice * slice_bytes + level_off;
        if (!prospero_surf_linear_plane(base, MIN(ew, pitch), eh, pitch,
                                        img->fmt.bytes, img->sw_mode, &p)) {
            return false;
        }
        end = img->base + (uint64_t)(slice + 1u) * slice_bytes;
        need = MIN(p.size, end > base ? end - base : p.size);
        if (need > raw_cap) {
            g_free(raw);
            raw = g_try_malloc(need);
            if (!raw) {
                return false;
            }
            raw_cap = (size_t)need;
        }
        if (need && !prospero_cp_mem_rw(cp, vmid, base, raw, need, false)) {
            return false;
        }
        h = hash_mix_bytes(h, raw, (size_t)need);
        total += need;
    }
    *hash_out = h;
    *len_out = total;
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
