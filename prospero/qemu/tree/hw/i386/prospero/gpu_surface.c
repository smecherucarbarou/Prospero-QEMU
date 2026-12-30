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
#if defined(__SSE2__) && !HOST_BIG_ENDIAN
#include <emmintrin.h>
#endif
#include "gpu_surface.h"
#include "gpu_swizzle.h"

/*
 * Buffers for whole planes, kept for the next plane. The host gives and takes
 * back a buffer of 33 MB page by page: that cost more than to fill it. At most
 * SURF_POOL_IDLE bytes wait here unused.
 */
#define SURF_POOL_MIN   (1u << 20)
#define SURF_POOL_IDLE  (256ull << 20)

static struct {
    GMutex lock;
    struct {
        void *ptr;
        size_t cap;
        uint64_t stamp;         /* when it was given back; 0: in use */
    } buf[96];
    uint64_t clock, idle;
} surf_pool;

void *prospero_surf_buf_new(size_t bytes)
{
    size_t cap = ROUND_UP(bytes, SURF_POOL_MIN);
    int best = -1, empty = -1;
    void *p;

    if (bytes < SURF_POOL_MIN) {
        return g_try_malloc(bytes);
    }
    g_mutex_lock(&surf_pool.lock);
    for (int i = 0; i < (int)ARRAY_SIZE(surf_pool.buf); i++) {
        if (!surf_pool.buf[i].ptr) {
            empty = empty < 0 ? i : empty;
        } else if (surf_pool.buf[i].stamp && surf_pool.buf[i].cap >= bytes &&
                   surf_pool.buf[i].cap <= cap + cap / 4u &&
                   (best < 0 || surf_pool.buf[i].cap < surf_pool.buf[best].cap)) {
            best = i;
        }
    }
    if (best >= 0) {
        surf_pool.buf[best].stamp = 0;
        surf_pool.idle -= surf_pool.buf[best].cap;
        p = surf_pool.buf[best].ptr;
    } else {
        p = g_try_malloc(cap);
        if (p && empty >= 0) {
            surf_pool.buf[empty].ptr = p;
            surf_pool.buf[empty].cap = cap;
            surf_pool.buf[empty].stamp = 0;
        }
    }
    g_mutex_unlock(&surf_pool.lock);
    return p;
}

/* Also for a buffer from g_malloc(). */
void prospero_surf_buf_free(void *ptr)
{
    void *gone[ARRAY_SIZE(surf_pool.buf)];
    int ngone = 0, at = -1;

    if (!ptr) {
        return;
    }
    g_mutex_lock(&surf_pool.lock);
    for (int i = 0; i < (int)ARRAY_SIZE(surf_pool.buf) && at < 0; i++) {
        at = surf_pool.buf[i].ptr == ptr ? i : -1;
    }
    if (at >= 0) {
        surf_pool.buf[at].stamp = ++surf_pool.clock;
        surf_pool.idle += surf_pool.buf[at].cap;
    }
    while (surf_pool.idle > SURF_POOL_IDLE) {
        int old = -1;

        for (int i = 0; i < (int)ARRAY_SIZE(surf_pool.buf); i++) {
            if (surf_pool.buf[i].ptr && surf_pool.buf[i].stamp &&
                (old < 0 || surf_pool.buf[i].stamp < surf_pool.buf[old].stamp)) {
                old = i;
            }
        }
        gone[ngone++] = surf_pool.buf[old].ptr;
        surf_pool.idle -= surf_pool.buf[old].cap;
        surf_pool.buf[old].ptr = NULL;
    }
    g_mutex_unlock(&surf_pool.lock);
    if (at < 0) {
        g_free(ptr);
    }
    while (ngone) {
        g_free(gone[--ngone]);
    }
}

/*
 * Row-parallel conversions. A 4K surface converted texel by texel on the
 * command processor's thread takes 50..260 ms, several times per frame. The
 * callbacks below only touch host copies: guest memory is still accessed by
 * the calling thread alone, before or after.
 *
 * PROSPERO_SURF_THREADS: threads per conversion with the caller (default: half
 * of the host's, at most 8). 1 converts on the calling thread; 0 also turns
 * the format-specific packers off.
 */
typedef void SurfRowsFn(void *opaque, uint32_t from, uint32_t to);

typedef struct SurfJob {
    SurfRowsFn *fn;
    void *opaque;               /* the caller's: valid while rows are left */
    uint32_t n, grain;
    uint32_t next, done;        /* atomic */
    GMutex lock;
    GCond cond;
} SurfJob;

static int g_surf_threads = -1;

static int surf_threads(void)
{
    int n = qatomic_read(&g_surf_threads);

    if (n < 0) {
        const char *e = getenv("PROSPERO_SURF_THREADS");

        n = e && *e ? atoi(e) : MIN(8, (int)g_get_num_processors() / 2);
        n = MAX(0, MIN(n, 32));
        qatomic_set(&g_surf_threads, n);
    }
    return n;
}

static void surf_job_clear(void *data)
{
    SurfJob *job = data;

    g_mutex_clear(&job->lock);
    g_cond_clear(&job->cond);
}

static void surf_job_run(SurfJob *job)
{
    for (;;) {
        uint32_t from = qatomic_fetch_add(&job->next, job->grain), to;

        /* A helper that comes late must not touch `opaque`. */
        if (from >= job->n) {
            return;
        }
        to = MIN(job->n, from + job->grain);
        job->fn(job->opaque, from, to);
        if (qatomic_add_fetch(&job->done, to - from) == job->n) {
            g_mutex_lock(&job->lock);
            g_cond_signal(&job->cond);
            g_mutex_unlock(&job->lock);
        }
    }
}

static void surf_job_helper(gpointer data, gpointer unused)
{
    surf_job_run(data);
    g_atomic_rc_box_release_full(data, surf_job_clear);
}

/*
 * Call fn for all of [0, n), split in pieces. Pieces run at the same time, so
 * they must not write to the same bytes. `texels`: small work stays here.
 */
static void surf_parallel(uint32_t n, uint64_t texels, SurfRowsFn *fn,
                          void *opaque)
{
    static GThreadPool *pool;
    static gsize once;
    int threads = surf_threads(), i;
    SurfJob *job;

    if (threads < 2 || n < 2u || texels < 128u * 1024u) {
        if (n) {
            fn(opaque, 0, n);
        }
        return;
    }
    if (g_once_init_enter(&once)) {
        pool = g_thread_pool_new(surf_job_helper, NULL, threads - 1, false,
                                 NULL);
        g_once_init_leave(&once, 1);
    }
    job = g_atomic_rc_box_new0(SurfJob);
    job->fn = fn;
    job->opaque = opaque;
    job->n = n;
    job->grain = MAX(1u, n / (threads * 4u));
    g_mutex_init(&job->lock);
    g_cond_init(&job->cond);
    for (i = 1; i < threads && (uint32_t)i < n; i++) {
        g_thread_pool_push(pool, g_atomic_rc_box_acquire(job), NULL);
    }
    surf_job_run(job);
    g_mutex_lock(&job->lock);
    while (qatomic_read(&job->done) != n) {
        g_cond_wait(&job->cond, &job->lock);
    }
    g_mutex_unlock(&job->lock);
    /* The pieces' writes come before their addition to `done`. */
    smp_mb();
    g_atomic_rc_box_release_full(job, surf_job_clear);
}

void prospero_surf_parallel(uint32_t n, uint64_t texels,
                            void (*fn)(void *opaque, uint32_t from,
                                       uint32_t to),
                            void *opaque)
{
    surf_parallel(n, texels, fn, opaque);
}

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
 *   - _Z (mod 4 == 0): depth/Z-order (x0, y0, x1, y1, ...)
 * - Macro-block bits [11:8] (4KB) or [15:8] (64KB): continue alternating (x, y)
 * - _X and _T: gpu_swizzle.h.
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

static uint64_t thin_rx32_offset(uint32_t x, uint32_t y, uint32_t pitch,
                                 uint32_t mask)
{
    uint64_t block = (uint64_t)(y >> 7) * DIV_ROUND_UP(pitch, 128u) + (x >> 7);
    uint32_t low = ((x & 3) << 2) | ((y & 7) << 4) | ((x & 4) << 5);
    uint32_t pipe = (((x ^ y) & 24) << 5) | ((((x >> 1) ^ y) & 32) << 5) |
                    ((((x << 1) ^ y) & 64) << 5);
    uint32_t high = ((y & 8) << 9) | ((x & 16) << 9) |
                    ((y & 64) << 8) | ((x & 64) << 9);

    return (block << 16) + ((low | pipe | high) ^ mask);
}

/* The row of gfx10_xor_pattern for a mode, or -1. */
static int gfx10_xor_row(uint32_t sw_mode)
{
    static const uint8_t modes[] = { 17, 18, 21, 22, 24, 25, 26, 27 };

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(modes) != ARRAY_SIZE(gfx10_xor_pattern));
    for (int i = 0; i < (int)ARRAY_SIZE(modes); i++) {
        if (modes[i] == sw_mode) {
            return i;
        }
    }
    return -1;
}

static uint32_t gfx10_equation(uint32_t lx, uint32_t ly, uint32_t cpp,
                               uint32_t sw_mode, uint32_t tile_bytes,
                               uint32_t pipe_bank_xor)
{
    uint32_t bpp_log2 = ctz32(MAX(1u, cpp));
    uint32_t tb_log2 = ctz32(tile_bytes);
    uint32_t kind = sw_mode & 3u; /* 0=_Z, 1=_S, 2=_D, 3=_R */
    uint32_t off = 0;
    uint32_t xb = 0, yb = 0;

    if (sw_mode == 27u && cpp == 4 && tile_bytes == 65536u) {
        return thin_rx32_offset(lx, ly, 128, (pipe_bank_xor & 0xcfu) << 8);
    }
    if (bpp_log2 <= 4u && gfx10_xor_row(sw_mode) >= 0) {
        const uint32_t *bits = gfx10_xor_pattern[gfx10_xor_row(sw_mode)]
                                                [bpp_log2];

        for (uint32_t b = bpp_log2; b < tb_log2; b++) {
            off |= (ctpop32((lx | ly << 16) & bits[b]) & 1u) << b;
        }
        /* 16 pipes, and two bank bits above two column bits. */
        return (off ^ (pipe_bank_xor & 0xcfu) << 8) & (tile_bytes - 1u);
    }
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
            if (((b - bpp_log2) & 1u) == 0u) { off |= ((lx >> xb++) & 1u) << b; }
            else { off |= ((ly >> yb++) & 1u) << b; }
        }
    } else { /* _S / _R */
        for (uint32_t b = bpp_log2; b < tb_log2; b++) {
            if (((b - bpp_log2) & 1u) == 0u) { off |= ((lx >> xb++) & 1u) << b; }
            else { off |= ((ly >> yb++) & 1u) << b; }
        }
    }

    if (sw_mode >= 20u) {
        off ^= (pipe_bank_xor & 0xcfu) << 8;    /* a mode AddrLib lacks */
    }
    return off & (tile_bytes - 1u);
}

/* `pipe_bank_xor` as in ProsperoSurfPlane. */
static uint32_t gfx10_eval_in_tile(uint32_t lx, uint32_t ly, uint32_t cpp,
                                   uint32_t sw_mode, uint32_t tile_bytes,
                                   uint32_t pipe_bank_xor)
{
    return gfx10_equation(lx, ly, cpp, sw_mode, tile_bytes,
                          pipe_bank_xor & 0xffu) ^
           (pipe_bank_xor & 0xff00u & (tile_bytes - 1u));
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

/* Where a mip level lies inside one array slice. */
typedef struct MipPlace {
    uint64_t off;
    uint32_t pitch;             /* in elements */
    bool tail;                  /* packed with others into the first tile */
    uint32_t tx, ty;            /* then: its first element in that tile */
} MipPlace;

/*
 * First level that is packed into the mip tail, or `levels`. As AddrLib's
 * IsInMipTail(): from the first level that fits half a tile on, unless too
 * many follow. That can be level 0. 256 byte tiles have no tail.
 */
static uint32_t mip_first_tail(const ProsperoSurfDesc *d, uint32_t levels,
                               uint32_t tile_w, uint32_t tile_h,
                               uint32_t tile_bytes)
{
    uint32_t blk = MAX(1u, d->block), i;

    if (d->sw_mode == 0 || levels <= 1u || tile_bytes < 4096u) {
        return levels;
    }
    for (i = 0; i < levels; i++) {
        if (DIV_ROUND_UP(MAX(1u, d->width >> i), blk) <= tile_w / 2u &&
            DIV_ROUND_UP(MAX(1u, d->height >> i), blk) <= tile_h &&
            levels - i <= ctz32(tile_bytes) - 4u) {
            return i;
        }
    }
    return levels;
}

/*
 * Origin of the nth level of a mip tail, in elements. As AddrLib: levels
 * halve the rest of the tile, and the last seven get 256 bytes each. The
 * coordinates are of 256 byte blocks, whose number is the Morton code of them.
 */
static void mip_tail_origin(uint32_t cpp, uint32_t tile_bytes, uint32_t nth,
                            uint32_t *tx, uint32_t *ty)
{
    static const uint8_t blk[5][2] = {
        { 16, 16 }, { 16, 8 }, { 8, 8 }, { 8, 4 }, { 4, 4 },
    };
    uint32_t m = ctz32(tile_bytes) - 5u - nth, bit, x = 0, y = 0;
    uint32_t block = (m > 6u ? 16u << m : m << 8) >> 8;

    for (bit = 0; bit < 6u; bit++) {
        y |= ((block >> (2u * bit)) & 1u) << bit;
        x |= ((block >> (2u * bit + 1u)) & 1u) << bit;
    }
    *tx = x * blk[ctz32(cpp) & 7u][0];
    *ty = y * blk[ctz32(cpp) & 7u][1];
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

/*
 * Place of a mip level inside one array slice, and the slice size. GFX10
 * stores the chain smallest-first: the mip tail occupies the first tile and
 * mip 0 comes last.
 */
static MipPlace mip_layout(const ProsperoSurfDesc *d, uint32_t level,
                           uint64_t *slice_bytes)
{
    uint32_t levels = MIN(MAX(1u, d->levels), 16u);
    uint32_t blk = MAX(1u, d->block);
    uint32_t tile_w, tile_h, tile_bytes, i, first_tail;
    MipPlace place = { 0 };
    uint64_t off = 0;

    prospero_surf_tile_dims(d->cpp, d->sw_mode, &tile_w, &tile_h, &tile_bytes);
    first_tail = mip_first_tail(d, levels, tile_w, tile_h, tile_bytes);
    level = MIN(level, levels - 1u);
    place.pitch = level_pitch(d, level);
    if (level >= first_tail) {
        place.tail = true;
        place.pitch = tile_w;
        mip_tail_origin(d->cpp, tile_bytes, level - first_tail, &place.tx,
                        &place.ty);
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
        if (i == level) {
            place.off = off;
        }
        off += size;
    }
    *slice_bytes = off;
    return place;
}

bool prospero_surf_depth_view(uint32_t width, uint32_t height, uint32_t bpe,
                              uint32_t sw_mode, uint32_t levels, uint32_t level,
                              uint32_t slice, uint64_t *off)
{
    ProsperoSurfDesc d = {
        .width = width, .height = height, .pitch_px = width, .cpp = bpe,
        .sw_mode = sw_mode, .levels = levels,
    };
    uint64_t slice_bytes;
    MipPlace at;

    if (level >= levels) {
        return false;
    }
    at = mip_layout(&d, level, &slice_bytes);
    *off = slice * slice_bytes + at.off;
    return !at.tail;
}

uint64_t prospero_surf_addr_2d(const ProsperoSurfDesc *d, uint32_t x, uint32_t y,
                               uint32_t slice, uint32_t mip)
{
    uint64_t slice_bytes = 0;
    MipPlace at = mip_layout(d, mip, &slice_bytes);

    return d->base + (uint64_t)slice * slice_bytes + at.off +
           prospero_surf_pixel_offset_pbx(x + at.tx, y + at.ty, at.pitch,
                                          d->cpp, d->sw_mode,
                                          d->pipe_bank_xor);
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

/*
 * GFX10 16-pipe 64K_R_X, 4 Bpe, one sample, slice zero, no base XOR.
 * Each 512x512 metadata region holds one byte per 8x8 color block. Invert
 * thin_rx32_offset's byte bits 8..15 to recover the block coordinates,
 * then apply the PA or UA DCC equation (AddrLib patterns 25 and 2).
 */
uint64_t prospero_surf_rx32_key_bytes(uint32_t pitch, uint32_t height)
{
    return (uint64_t)DIV_ROUND_UP(pitch, 512u) *
           DIV_ROUND_UP(height, 512u) * 4096u;
}

uint64_t prospero_surf_rx32_key(uint64_t off, uint32_t pitch, bool aligned)
{
    uint32_t tile = off >> 16;
    uint32_t tpr = DIV_ROUND_UP(pitch, 128u);
    uint32_t tx = tile % tpr, ty = tile / tpr;
    uint32_t b = (off >> 8) & 255u;
    uint32_t x = ((b ^ (b >> 4)) & 1u) | ((b >> 4) & 2u) |
                 (((b >> 1) ^ (b >> 4)) & 4u) | ((b >> 4) & 8u);
    uint32_t y = ((b >> 4) & 1u) | ((b ^ (b >> 4)) & 2u) |
                 ((b ^ (b >> 5)) & 4u) | ((b >> 3) & 8u);
    uint32_t local = ((tx & 1u) << 4) | ((ty & 1u) << 5) |
                     ((tx & 2u) << 5) | ((ty & 2u) << 6);
    uint64_t region = (uint64_t)(ty >> 2) * DIV_ROUND_UP(tpr, 4u) + (tx >> 2);

    if (aligned) {
        local |= (x & 1u) | (y & 2u) | ((x & 8u) >> 1) | (y & 8u) |
                 ((b & 15u) << 8);
    } else {
        /* Interleave x[3:0], y[3:0]. The tile contributes bits 8..11. */
        local <<= 4;
        local |= (x & 1u) | ((y & 1u) << 1) |
                 ((x & 2u) << 1) | ((y & 2u) << 2) |
                 ((x & 4u) << 2) | ((y & 4u) << 3) |
                 ((x & 8u) << 3) | ((y & 8u) << 4);
    }
    return region * 4096u + local;
}

uint64_t prospero_surf_plane_key_bytes(const ProsperoSurfPlane *p)
{
    return p->dcc_rx32 ? prospero_surf_rx32_key_bytes(p->pitch, p->height) :
                         ROUND_UP(p->size >> 8, 16);
}

static uint64_t plane_key(const ProsperoSurfPlane *p, uint64_t off)
{
    return p->dcc_rx32 ? prospero_surf_rx32_key(off, p->pitch, p->pipe_aligned) :
           prospero_surf_dcc_offset(off, p->pbx, p->pipe_aligned);
}

/* ------------------------------------------------------------ color buffer */

typedef struct CbView {
    RdnaFormat fmt;
    uint64_t base;
    uint32_t pitch, sw_mode, pbx;
    uint8_t chan[4];            /* memory component n holds RGBA chan[n] */
    bool dcc, pipe_aligned, dcc_rx32;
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

/*
 * The pipe bits of the address that an array slice inverts in 64K_R_X with 4
 * bytes per element (16 pipes): its low four bits in reverse order.
 */
static uint32_t rx32_slice_xor(uint32_t slice)
{
    return (((slice & 1u) << 3) | ((slice & 2u) << 1) |
            ((slice & 4u) >> 1) | ((slice & 8u) >> 3)) << 8;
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
    /* RESOURCE_TYPE 1 = 2D. No depth, mip, slice, samples or fragments. */
    v->dcc_rx32 = v->dcc && v->sw_mode == 27u && v->fmt.bytes == 4u &&
                  !v->pbx && rt->attrib2 && !(rt->attrib2 >> 28) &&
                  ((rt->attrib3 >> 24) & 3u) == 1u &&
                  !(rt->attrib3 & 0x1fffu) && !(rt->view & 0x3fffffffu) &&
                  !(rt->attrib & (31u << 12));
    if (rt->attrib2) {
        width = ((rt->attrib2 >> 14) & 0x3fffu) + 1u;
    } else {
        width = rt->pitch ? ((rt->pitch & 0x7ffu) + 1u) * 8u : 1920u;
    }
    v->pitch = (v->sw_mode == 0)
               ? QEMU_ALIGN_UP(width, MAX(1u, 256u / v->fmt.bytes)) : width;
    /* CB_COLOR_VIEW: SLICE_START[12:0], MIP_LEVEL[29:26] */
    if ((rt->view & 0x3c001fffu) ||
        (v->sw_mode == 27u && v->fmt.bytes == 4u && (rt->attrib2 >> 28))) {
        ProsperoSurfDesc d = {
            .width = width,
            .height = (rt->attrib2 & 0x3fffu) + 1u,
            .cpp = v->fmt.bytes,
            .sw_mode = v->sw_mode,
            .levels = (rt->attrib2 >> 28) + 1u,
        };
        uint32_t mip = (rt->view >> 26) & 0xfu;
        uint64_t slice_bytes = 0;
        MipPlace at = mip_layout(&d, mip, &slice_bytes);
        uint64_t level_off = (uint64_t)(rt->view & 0x1fffu) * slice_bytes +
                             at.off;

        if (mip >= d.levels || (at.tail && v->dcc)) {
            return false;
        }
        if (at.tail) {
            /*
             * The equations are linear, and the level does not reach the bits
             * of its origin in the tile. So the origin is one more XOR.
             */
            uint64_t origin = prospero_surf_pixel_offset(at.tx, at.ty, at.pitch,
                                                         v->fmt.bytes,
                                                         v->sw_mode);

            if (origin & ~0xff00ULL) {
                return false;
            }
            v->pbx ^= (uint32_t)origin;
        }
        if (v->sw_mode == 27u && v->fmt.bytes == 4u) {
            v->pbx ^= rx32_slice_xor(rt->view & 0x1fffu);
        }

        v->base += level_off;
        v->pitch = at.pitch;
        if (v->dcc) {
            v->dcc_skip = level_off >> 8;
        }
    }
    return true;
}

/*
 * perf-max: memory layout of a colour target as a texture would see it:
 * element format, which RGBA channel memory component n holds, swizzle mode
 * and pipe/bank XOR. Of a mip or slice view, that of the level or slice: its
 * plane has the base and the pitch.
 */
bool prospero_surf_cb_layout(const CpColorTarget *rt, RdnaFormat *fmt,
                             uint8_t chan[4], uint32_t *sw_mode,
                             uint32_t *pbx)
{
    CbView v;

    if (!cb_view(rt, &v)) {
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
            (v->dcc_rx32 ? prospero_surf_rx32_key(off, v->pitch, v->pipe_aligned) :
             prospero_surf_dcc_offset(off, v->pbx, v->pipe_aligned));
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
        plane->dcc_rx32 = v.dcc_rx32;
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

/* The arguments of a walker, for its tile rows. */
typedef struct PlaneRows {
    ProsperoSurfPlane *p;
    const ProsperoSurfPlane *cp;
    const PlaneWalk *w;
    uint8_t *out;
    const uint8_t *in;
    uint8_t *rowdirty;
    uint16_t *lo, *hi;
} PlaneRows;

static void plane_gather_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    const ProsperoSurfPlane *p = r->cp;
    const PlaneWalk *w = r->w;
    uint8_t *linear = r->out;
    const uint32_t bpe = p->bpe, tw = w->tw, th = w->th;
    uint32_t tx, ty, lx, ly;

    for (ty = from; ty < to; ty++) {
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

static void plane_gather_tiled(const ProsperoSurfPlane *p, const PlaneWalk *w,
                               uint8_t *linear)
{
    PlaneRows r = { .cp = p, .w = w, .out = linear };

    surf_parallel(DIV_ROUND_UP(p->height, w->th),
                  (uint64_t)p->width * p->height, plane_gather_rows, &r);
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

/* Tile rows share neither linear rows nor 256B blocks. */
static void plane_scatter_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    ProsperoSurfPlane *p = r->p;
    const PlaneWalk *w = r->w;
    const uint8_t *linear = r->in;
    uint8_t *rowdirty = r->rowdirty;
    uint16_t *lo = r->lo, *hi = r->hi;
    const uint32_t bpe = p->bpe, tw = w->tw, th = w->th;
    const size_t row_bytes = (size_t)p->width * bpe;
    uint32_t tx, ty, ly;

    for (ty = from; ty < to; ty++) {
        uint32_t y0 = ty * th, ny = MIN(th, p->height - y0);
        bool any = false;

        /* Row pre-pass: sequential compare against the shadow. */
        for (ly = 0; ly < ny; ly++) {
            size_t at = (size_t)(y0 + ly) * row_bytes;

            rowdirty[y0 + ly] = !p->linear ||
                                memcmp(p->linear + at, linear + at, row_bytes);
            any |= rowdirty[y0 + ly];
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
            if (!full || (p->dcc_rx32 && (nx != tw || ny != th))) {
                /* Keep metadata for padding outside a partial RX32 tile. */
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

static void plane_scatter_tiled(ProsperoSurfPlane *p, const PlaneWalk *w,
                                const uint8_t *linear, uint16_t *lo,
                                uint16_t *hi)
{
    g_autofree uint8_t *rowdirty = g_malloc(MAX(1u, p->height));
    PlaneRows r = { .p = p, .w = w, .in = linear, .rowdirty = rowdirty,
                    .lo = lo, .hi = hi };

    surf_parallel(DIV_ROUND_UP(p->height, w->th),
                  (uint64_t)p->width * p->height, plane_scatter_rows, &r);
}

/*
 * Row group size whose byte stride is a multiple of 256 B, so worker threads
 * operating on disjoint row groups never share a 256 B dirty-tracking block.
 */
static uint32_t linear_row_group(const ProsperoSurfPlane *p)
{
    uint64_t row_bytes, row_stride;
    uint32_t low, g;

    if (!p->width || !p->height || !p->bpe) {
        return p->height;
    }
    row_bytes = (uint64_t)p->width * p->bpe;
    row_stride = (uint64_t)p->pitch * p->bpe;
    if (row_stride < row_bytes) {
        return p->height;
    }
    low = (uint32_t)(row_stride & 255u);
    g = low ? (low & (~low + 1u)) : 256u;
    return 256u / g;
}

static void plane_gather_linear_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    const ProsperoSurfPlane *p = r->cp;
    const uint32_t bpe = p->bpe;
    const size_t row_bytes = (size_t)p->width * bpe;
    const uint64_t row_stride = (uint64_t)p->pitch * bpe;
    uint32_t y;

    for (y = from; y < to; y++) {
        uint8_t *dst = r->out + (size_t)y * row_bytes;
        uint64_t base = (uint64_t)y * row_stride;

        if (base + row_bytes <= p->size) {
            memcpy(dst, p->tiled + base, row_bytes);
        } else if (base >= p->size) {
            memset(dst, 0, row_bytes);
        } else {
            size_t avail = (size_t)(((p->size - base) / bpe) * bpe);

            if (avail) {
                memcpy(dst, p->tiled + base, avail);
            }
            memset(dst + avail, 0, row_bytes - avail);
        }
    }
}

static void plane_gather_linear(const ProsperoSurfPlane *p, uint8_t *linear)
{
    PlaneRows r = { .cp = p, .out = linear };

    if (!p->width || !p->height || !p->bpe) {
        return;
    }
    surf_parallel(p->height, (uint64_t)p->width * p->height,
                  plane_gather_linear_rows, &r);
}

static void plane_scatter_linear_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    ProsperoSurfPlane *p = r->p;
    const uint8_t *linear = r->in;
    uint16_t *lo = r->lo, *hi = r->hi;
    const uint32_t bpe = p->bpe;
    const uint32_t group = r->w->th;
    const size_t row_bytes = (size_t)p->width * bpe;
    const uint64_t row_stride = (uint64_t)p->pitch * bpe;
    uint32_t y0 = from * group;
    uint32_t y1 = MIN(p->height, to * group);
    uint32_t y;

    for (y = y0; y < y1; y++) {
        const uint8_t *row_src = linear + (size_t)y * row_bytes;
        uint8_t *shadow = p->linear ? p->linear + (size_t)y * row_bytes : NULL;
        uint64_t base = (uint64_t)y * row_stride;
        size_t avail, rem;
        const uint8_t *sp;
        uint64_t off;

        if (shadow && !memcmp(shadow, row_src, row_bytes)) {
            continue;
        }
        if (base >= p->size) {
            avail = 0;
        } else if (base + row_bytes <= p->size) {
            avail = row_bytes;
        } else {
            avail = (size_t)(((p->size - base) / bpe) * bpe);
        }
        off = base;
        sp = row_src;
        rem = avail;
        while (rem) {
            uint64_t b = off >> 8;
            uint16_t in_blk = (uint16_t)(off & 255u);
            size_t chunk = MIN(rem, (size_t)(256u - in_blk));

            if (memcmp(p->tiled + off, sp, chunk)) {
                memcpy(p->tiled + off, sp, chunk);
                lo[b] = MIN(lo[b], in_blk);
                hi[b] = MAX(hi[b], (uint16_t)(in_blk + chunk));
            }
            off += chunk;
            sp += chunk;
            rem -= chunk;
        }
        if (shadow) {
            memcpy(shadow, row_src, row_bytes);
        }
    }
}

static void plane_scatter_linear(ProsperoSurfPlane *p, const uint8_t *linear,
                                 uint16_t *lo, uint16_t *hi)
{
    uint32_t group;
    PlaneWalk lw = { 0 };
    PlaneRows r;

    if (!p->width || !p->height || !p->bpe) {
        return;
    }
    group = linear_row_group(p);
    lw.th = group;
    r = (PlaneRows){ .p = p, .w = &lw, .in = linear, .lo = lo, .hi = hi };
    surf_parallel(DIV_ROUND_UP(p->height, group),
                  (uint64_t)p->width * p->height, plane_scatter_linear_rows,
                  &r);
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
                               prospero_surf_plane_key_bytes(p), &p->key_watch,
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
                                      prospero_surf_plane_key_bytes(p),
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

    prospero_surf_buf_free(p->tiled);
    prospero_surf_buf_free(p->linear);
    g_free(p->keys);
    p->linear = NULL;
    p->shadow_later = false;
    p->tiled_later = false;
    p->cleared = false;
    p->pad_fill = false;
    p->keys = NULL;
    p->keys_final = 0;
    p->tiled = prospero_surf_buf_new(p->size);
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
        p->nkeys = prospero_surf_plane_key_bytes(p);
        p->keys = g_malloc(p->nkeys);
        if (!prospero_cp_mem_rw(cp, vmid, p->dcc_base, p->keys, p->nkeys,
                                false)) {
            return false;
        }
        for (b = 0; b < p->size >> 8; b++) {
            uint64_t k = plane_key(p, b << 8);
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
    if ((!cached->tiled && !cached->tiled_later) ||
        cached->size != fresh->size ||
        cached->dcc_rx32 != fresh->dcc_rx32 ||
        (fresh->dcc_rx32 && (cached->pitch != fresh->pitch ||
                             cached->width != fresh->width ||
                             cached->height != fresh->height)) ||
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
    if (!cached->tiled && !cached->keys) {
        return false;                   /* nothing to compare with */
    }
    plane_watch(cp, vmid, fresh, fresh->dcc_base && rt, NULL);
    if (!fresh->dcc_base || !rt) {
        /* fetch ignores DCC here too: the raw bytes are the plane. The host
         * GPU may still be writing them: then they are others. */
        return !cached->keys &&
               prospero_cp_mem_arrived(cp, vmid, fresh->base, fresh->size,
                                       false) &&
               prospero_cp_mem_equal(cp, vmid, fresh->base, cached->tiled,
                                     fresh->size);
    }
    nkeys = prospero_surf_plane_key_bytes(fresh);
    if (!cached->keys || cached->nkeys != nkeys || !cb_view(rt, &v)) {
        return false;
    }
    /*
     * The callers ask with prospero_gpu_pending_bypass(): what a dispatch has
     * just cleared the keys to may still be on its way, and the target stayed
     * as it was before the clear. Finishing it may drop the cached one.
     */
    keys = g_try_malloc(nkeys);
    if (!keys ||
        !prospero_cp_mem_arrived(cp, vmid, fresh->dcc_base, nkeys, true) ||
        !cached->keys || cached->nkeys != nkeys ||
        !prospero_cp_mem_rw(cp, vmid, fresh->dcc_base, keys, nkeys, false) ||
        memcmp(keys, cached->keys, nkeys)) {
        return false;
    }
    /* Keys written again as they were (a clear, every frame): nothing else. */
    if (fresh->watch.epoch && cached->watch.epoch == fresh->watch.epoch &&
        cached->watch.map == fresh->watch.map) {
        return true;
    }
    if (!cached->tiled ||
        !prospero_cp_mem_arrived(cp, vmid, fresh->base, fresh->size, false)) {
        return false;
    }
    /* Memory was written, or it cannot be told: all of it is looked at. */
    GPU_FRAME_OWNED(same_span, "plane-compare", vmid, cached->base);
    nblocks = DIV_ROUND_UP(fresh->size, 256u);
    for (b = 0; b < nblocks; b++) {
        uint64_t from = b << 8, to = MIN(from + 256u, fresh->size);
        uint64_t k = plane_key(fresh, from);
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
static void plane_copy_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    size_t row = (size_t)r->cp->width * r->cp->bpe;

    memcpy(r->out + from * row, r->in + from * row, (to - from) * row);
}

void prospero_surf_plane_detile(ProsperoSurfPlane *p, uint8_t *linear)
{
    g_auto(PlaneWalk) w = { 0 };

    prospero_surf_buf_free(p->linear);
    p->linear = NULL;
    p->shadow_later = false;
    plane_walk_init(p, &w);
    if (w.tab) {
        plane_gather_tiled(p, &w, linear);
    } else {
        plane_gather_linear(p, linear);
    }
    {
        size_t linear_bytes = (size_t)p->width * p->bpe * p->height;
        if (linear_bytes) {
            p->linear = prospero_surf_buf_new(linear_bytes);
            if (p->linear) {
                PlaneRows r = { .cp = p, .out = p->linear, .in = linear };

                surf_parallel(p->height, (uint64_t)p->width * p->height,
                              plane_copy_rows, &r);
            }
        }
    }
}

void prospero_surf_plane_shadow_later(ProsperoSurfPlane *p)
{
    g_clear_pointer(&p->linear, prospero_surf_buf_free);
    p->shadow_later = true;
}

/* The linear shadow of p->tiled, if a load left it for the first store. */
void prospero_surf_plane_shadow_now(ProsperoSurfPlane *p)
{
    uint8_t *linear;

    if (p->linear || !p->shadow_later || !p->tiled) {
        return;
    }
    p->shadow_later = false;
    linear = prospero_surf_buf_new((size_t)p->width * p->bpe * p->height);
    if (linear) {
        prospero_surf_plane_detile(p, linear);
        prospero_surf_buf_free(linear);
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

static bool buffer_is_all(const uint8_t *buf, size_t n, uint8_t v)
{
    return buf[0] == v && !memcmp(buf, buf + 1, n - 1u);
}

bool prospero_surf_keys_clear(uint32_t keys)
{
    uint32_t key = keys & 0xffu;

    return keys == key * 0x01010101u &&
           (key == PS_DCC_CLEAR_0000 || key == PS_DCC_CLEAR_0001 ||
            key == PS_DCC_CLEAR_1110 || key == PS_DCC_CLEAR_1111 ||
            key == PS_DCC_CLEAR_REG);
}

/* Check or mark all 256 DCC keys belonging to one RX32 128x128 tile.
 * Returns true if all keys in the tile were already PS_DCC_UNCOMPRESSED
 * (when out == NULL), or marks them uncompressed (when out != NULL). */
static inline bool rx32_tile_keys(const ProsperoSurfPlane *p, uint32_t tx,
                                  uint32_t ty, uint32_t tpr, uint8_t *out)
{
    uint64_t region = (uint64_t)(ty >> 2) * DIV_ROUND_UP(tpr, 4u) + (tx >> 2);
    uint32_t tloc = ((tx & 1u) << 4) | ((ty & 1u) << 5) |
                    ((tx & 2u) << 5) | ((ty & 2u) << 6);
    uint64_t rbase = region * 4096u;

    if (!p->pipe_aligned) {
        uint64_t k0 = rbase + ((uint64_t)tloc << 4);

        if (k0 < p->nkeys) {
            uint64_t n = MIN(256u, p->nkeys - k0);

            if (!out) {
                return buffer_is_all(p->keys + k0, n, PS_DCC_UNCOMPRESSED);
            }
            memset(out + k0, PS_DCC_UNCOMPRESSED, n);
        }
        return true;
    }
    for (uint32_t lo = 0; lo < 16u; lo++) {
        uint64_t k0 = rbase + ((uint64_t)lo << 8) + tloc;

        if (k0 < p->nkeys) {
            uint64_t n = MIN(16u, p->nkeys - k0);

            if (!out) {
                if (!buffer_is_all(p->keys + k0, n, PS_DCC_UNCOMPRESSED)) {
                    return false;
                }
            } else {
                memset(out + k0, PS_DCC_UNCOMPRESSED, n);
            }
        }
    }
    return true;
}

/* Are all blocks with image pixels marked "uncompressed"? With `out`, mark
 * them there instead; then false is for want of a tile layout. */
static bool plane_keys_seen(const ProsperoSurfPlane *p, uint8_t *out,
                            GArray *edge)
{
    uint32_t stack_min_x[256], stack_min_y[256], stack_max_x[256], stack_max_y[256];
    g_autofree uint32_t *heap_bounds = NULL;
    uint32_t *min_x = NULL, *min_y = NULL, *max_x = NULL, *max_y = NULL;
    g_auto(PlaneWalk) w = { 0 };
    uint32_t per_tile, full_tx, full_ty, vis_tx, vis_ty;
    uint64_t total_blocks, total_tiles, tile;
    bool rx32_fast, linear_fast, bounds_ready = false;

    plane_walk_init(p, &w);
    if (!w.tab || w.tb < 256u) {
        return false;
    }
    per_tile = w.tb >> 8;
    full_tx = p->width / w.tw;
    full_ty = p->height / w.th;
    vis_tx = DIV_ROUND_UP(p->width, w.tw);
    vis_ty = DIV_ROUND_UP(p->height, w.th);
    total_blocks = DIV_ROUND_UP(p->size, 256u);
    total_tiles = DIV_ROUND_UP(total_blocks, per_tile);
    rx32_fast = p->dcc_rx32 && per_tile == 256u && w.tw == 128u &&
                w.th == 128u && w.tpr == DIV_ROUND_UP(p->pitch, 128u);
    linear_fast = !p->dcc_rx32 && (!p->pipe_aligned || (per_tile & 15u) == 0);

    for (tile = 0; tile < total_tiles; tile++) {
        uint32_t tx = (uint32_t)(tile % w.tpr);
        uint32_t ty = (uint32_t)(tile / w.tpr);
        uint64_t b0 = tile * per_tile;
        uint64_t b_cnt = MIN((uint64_t)per_tile, total_blocks - b0);

        if (ty >= vis_ty) {
            break;
        }
        if (tx >= vis_tx) {
            continue;
        }
        if (tx < full_tx && ty < full_ty && b_cnt == per_tile) {
            if (rx32_fast) {
                if (!rx32_tile_keys(p, tx, ty, w.tpr, out)) {
                    return false;
                }
                continue;
            }
            if (linear_fast) {
                if (b0 < p->nkeys) {
                    uint64_t n = MIN((uint64_t)per_tile, p->nkeys - b0);

                    if (!out) {
                        if (!buffer_is_all(p->keys + b0, n,
                                           PS_DCC_UNCOMPRESSED)) {
                            return false;
                        }
                    } else {
                        memset(out + b0, PS_DCC_UNCOMPRESSED, n);
                    }
                }
                continue;
            }
        }
        /* Edge tile (or unusual layout): skip completely if all its keys
         * are already uncompressed. */
        if (b_cnt == per_tile) {
            if (rx32_fast && rx32_tile_keys(p, tx, ty, w.tpr, NULL)) {
                continue;
            }
            if (linear_fast && b0 < p->nkeys &&
                buffer_is_all(p->keys + b0,
                              MIN((uint64_t)per_tile, p->nkeys - b0),
                              PS_DCC_UNCOMPRESSED)) {
                continue;
            }
        }
        if (!bounds_ready) {
            uint32_t x, y;

            if (per_tile <= 256u) {
                min_x = stack_min_x;
                min_y = stack_min_y;
                max_x = stack_max_x;
                max_y = stack_max_y;
            } else {
                heap_bounds = g_new(uint32_t, (size_t)per_tile * 4u);
                min_x = heap_bounds;
                min_y = heap_bounds + per_tile;
                max_x = heap_bounds + (size_t)per_tile * 2u;
                max_y = heap_bounds + (size_t)per_tile * 3u;
            }
            memset(min_x, 0xff, per_tile * sizeof(*min_x));
            memset(min_y, 0xff, per_tile * sizeof(*min_y));
            memset(max_x, 0, per_tile * sizeof(*max_x));
            memset(max_y, 0, per_tile * sizeof(*max_y));
            for (y = 0; y < w.th; y++) {
                for (x = 0; x < w.tw; x++) {
                    uint32_t i = w.tab[(size_t)y * w.tw + x] >> 8;

                    min_x[i] = MIN(min_x[i], x);
                    min_y[i] = MIN(min_y[i], y);
                    max_x[i] = MAX(max_x[i], x);
                    max_y[i] = MAX(max_y[i], y);
                }
            }
            bounds_ready = true;
        }
        for (uint32_t i = 0; i < b_cnt; i++) {
            uint64_t b = b0 + i;
            uint64_t k = plane_key(p, b << 8);

            if (k < p->nkeys && p->keys[k] != PS_DCC_UNCOMPRESSED &&
                tx * w.tw + min_x[i] < p->width &&
                ty * w.th + min_y[i] < p->height) {
                if (!out) {
                    return false;
                }
                if (tx * w.tw + max_x[i] >= p->width ||
                    ty * w.th + max_y[i] >= p->height) {
                    uint64_t off = b << 8;

                    g_array_append_val(edge, off);
                }
                out[k] = PS_DCC_UNCOMPRESSED;
            }
        }
    }
    return true;
}

bool prospero_surf_plane_keys_final(ProsperoSurfPlane *p)
{
    if (!p->keys) {
        return false;
    }
    if (!p->keys_final) {
        p->keys_final = (p->nkeys && buffer_is_all(p->keys, p->nkeys,
                                                   PS_DCC_UNCOMPRESSED)) ||
                        plane_keys_seen(p, NULL, NULL) ? 1 : -1;
    }
    return p->keys_final > 0;
}

bool prospero_surf_plane_keys_stored(ProsperoSurfPlane *p, uint8_t **keys,
                                     GArray *edge)
{
    if (!p->keys || !p->nkeys) {
        return false;
    }
    *keys = g_memdup2(p->keys, p->nkeys);
    if (!plane_keys_seen(p, *keys, edge)) {
        g_clear_pointer(keys, g_free);
        return false;
    }
    return true;
}

bool prospero_surf_plane_keys_newer(ProsperoGpuCp *cp, uint8_t vmid,
                                    ProsperoSurfPlane *p)
{
    p->skip_cleared = true;
    p->keys_final = 0;
    return prospero_cp_mem_rw(cp, vmid, p->dcc_base, p->keys, p->nkeys, false);
}

void prospero_surf_plane_keys_take(ProsperoSurfPlane *p, const uint8_t *keys)
{
    memcpy(p->keys, keys, p->nkeys);
    p->keys_final = 1;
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
static void plane_store_tiled_rows(void *opaque, uint32_t from, uint32_t to)
{
    const PlaneRows *r = opaque;
    ProsperoSurfPlane *p = r->p;
    const PlaneWalk w = *r->w;
    const uint8_t *tiled = r->in;
    uint16_t *lo = r->lo, *hi = r->hi;
    uint32_t tx, ty, ly;

    for (ty = from; ty < to; ty++) {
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
}

static void plane_mark(uint16_t *lo, uint16_t *hi, uint64_t off, uint32_t n)
{
    uint64_t b = off >> 8;

    lo[b] = MIN(lo[b], (uint16_t)(off & 255u));
    hi[b] = MAX(hi[b], (uint16_t)((off & 255u) + n));
}

/* The bytes of edge tiles outside the image, after prospero_surf_plane_fill. */
static void plane_store_pad(ProsperoSurfPlane *p, const PlaneWalk *w,
                            uint16_t *lo, uint16_t *hi)
{
    uint32_t tx, ty, lx, ly, i;
    uint64_t base;

    for (base = 0; p->pad_fill && base + w->tb <= p->size; base += w->tb) {
        uint64_t tile = base / w->tb;
        uint32_t nx, ny;

        tx = tile % w->tpr;
        ty = tile / w->tpr;
        nx = tx * w->tw < p->width ? p->width - tx * w->tw : 0;
        ny = ty * w->th < p->height ? p->height - ty * w->th : 0;
        if (nx >= w->tw && ny >= w->th) {
            continue;
        }
        for (ly = 0; ly < w->th; ly++) {
            for (lx = ly < ny ? nx : 0; lx < w->tw; lx++) {
                uint64_t off = base + w->tab[(size_t)ly * w->tw + lx];
                uint8_t v[16];

                for (i = 0; i < p->bpe; i++) {
                    v[i] = p->pad_value >> (((off + i) & 3u) * 8u);
                }
                if (memcmp(p->tiled + off, v, p->bpe)) {
                    memcpy(p->tiled + off, v, p->bpe);
                    plane_mark(lo, hi, off, p->bpe);
                }
            }
        }
    }
    p->pad_fill = false;
}

bool prospero_surf_plane_fill(ProsperoSurfPlane *p, uint32_t value)
{
    g_auto(PlaneWalk) w = { 0 };
    bool same = value == (value & 0xffu) * 0x01010101u;

    /* Whole tiles, each byte of which some pixel of them has. */
    if ((!p->tiled && !p->tiled_later) || p->keys || p->dcc_base ||
        p->bpe > 16u ||
        (p->bpe < 4u && !same)) {
        return false;
    }
    plane_walk_init(p, &w);
    if (!w.tab || !w.tb || p->size % w.tb ||
        (uint64_t)w.tw * w.th * p->bpe != w.tb) {
        return false;
    }
    p->pad_fill = true;
    p->pad_value = value;
    return true;
}

void prospero_surf_plane_stored(ProsperoGpuCp *cp, uint8_t vmid,
                                ProsperoSurfPlane *p)
{
    g_clear_pointer(&p->tiled, prospero_surf_buf_free);
    g_clear_pointer(&p->linear, prospero_surf_buf_free);
    p->shadow_later = false;
    p->tiled_later = true;
    p->cleared = false;
    p->pad_fill = false;
    plane_watch(cp, vmid, p, p->keys != NULL, NULL);
}

/* Do the keys clear all of the plane to a value that repeats every dword? */
static void plane_find_clear(ProsperoSurfPlane *p, const CpColorTarget *rt)
{
    uint32_t rgba[4], word[4], i;
    CbView v;

    if (!p->keys || !p->nkeys || p->keys[0] == PS_DCC_UNCOMPRESSED ||
        !buffer_is_all(p->keys, p->nkeys, p->keys[0]) || !cb_view(rt, &v) ||
        !dcc_clear_value(p->keys[0], rt, &v, rgba) || p->bpe > 16u ||
        (p->size & 255u) || p->bpe != v.fmt.bytes || (p->bpe & (p->bpe - 1u))) {
        return;
    }
    memset(word, 0, sizeof(word));
    cb_pack(&v, rgba, (uint8_t *)word);
    for (i = p->bpe; i < 16u; i++) {
        ((uint8_t *)word)[i] = ((uint8_t *)word)[i - p->bpe];
    }
    p->cleared = word[0] == word[1] && word[0] == word[2] && word[0] == word[3];
    p->clear_value = word[0];
}

bool prospero_surf_plane_fetch_later(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const CpColorTarget *rt)
{
    g_clear_pointer(&p->keys, g_free);
    p->keys_final = 0;
    if (p->dcc_base && rt) {
        p->nkeys = prospero_surf_plane_key_bytes(p);
        p->keys = g_malloc(p->nkeys);
    }
    /* Take the watches before anything reads the keys; nothing reads pixels. */
    g_clear_pointer(&p->tiled, prospero_surf_buf_free);
    g_clear_pointer(&p->linear, prospero_surf_buf_free);
    p->shadow_later = false;
    p->tiled_later = true;
    p->cleared = false;
    p->pad_fill = false;
    p->key_watch.epoch = 0;
    if (prospero_cp_mem_watch(cp, vmid, p->base, p->size, &p->watch, NULL) &&
        p->keys &&
        !prospero_cp_mem_watch(cp, vmid, p->dcc_base,
                               prospero_surf_plane_key_bytes(p),
                               &p->key_watch, NULL)) {
        p->watch.epoch = 0;
    }
    if (!p->watch.epoch ||
        (p->keys &&
         (!p->key_watch.epoch ||
          !prospero_cp_mem_rw(cp, vmid, p->dcc_base, p->keys, p->nkeys,
                              false)))) {
        return false;
    }
    plane_find_clear(p, rt);
    return true;
}

/* What a store compares with and changes. */
bool prospero_surf_plane_tiled_now(ProsperoGpuCp *cp, uint8_t vmid,
                                   ProsperoSurfPlane *p)
{
    if (p->tiled || !p->tiled_later) {
        return p->tiled != NULL;
    }
    p->tiled = prospero_surf_buf_new(p->size);
    if (p->tiled && p->cleared) {
        uint64_t i;

        for (i = 0; i < p->size / 4u; i++) {
            ((uint32_t *)p->tiled)[i] = p->clear_value;
        }
    } else if (!p->tiled ||
               !prospero_cp_mem_rw(cp, vmid, p->base, p->tiled, p->size,
                                   false)) {
        g_clear_pointer(&p->tiled, prospero_surf_buf_free);
        return false;
    }
    p->tiled_later = p->cleared = false;
    return true;
}

bool prospero_surf_plane_store_tiled(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const uint8_t *tiled)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u);
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    g_auto(PlaneWalk) w = { 0 };
    int64_t t0, t1;

    if (!prospero_surf_plane_tiled_now(cp, vmid, p)) {
        return false;
    }
    t0 = prospero_gpu_prof_now();
    plane_walk_init(p, &w);
    if (!w.tab) {
        return false;
    }
    prospero_surf_buf_free(p->linear);
    p->linear = NULL;
    p->shadow_later = false;
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    {
        PlaneRows r = { .p = p, .w = &w, .in = tiled, .lo = lo, .hi = hi };

        surf_parallel(DIV_ROUND_UP(p->height, w.th),
                      (uint64_t)p->width * p->height, plane_store_tiled_rows,
                      &r);
    }
    plane_store_pad(p, &w, lo, hi);
    t1 = prospero_gpu_prof_now();
    return plane_store_ranges(cp, vmid, p, lo, hi, t0, t1);
}

bool prospero_surf_plane_store(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const uint8_t *linear)
{
    uint64_t nblocks = DIV_ROUND_UP(p->size, 256u);
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    g_auto(PlaneWalk) w = { 0 };
    int64_t t0, t1;

    if (!prospero_surf_plane_tiled_now(cp, vmid, p)) {
        return false;
    }
    prospero_surf_plane_shadow_now(p);
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    t0 = prospero_gpu_prof_now();
    plane_walk_init(p, &w);
    if (w.tab) {
        plane_scatter_tiled(p, &w, linear, lo, hi);
        plane_store_pad(p, &w, lo, hi);
    } else {
        plane_scatter_linear(p, linear, lo, hi);
    }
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
            uint64_t k = plane_key(p, b << 8);
            if (k < p->nkeys && p->keys[k] != PS_DCC_UNCOMPRESSED) {
                if (p->skip_cleared) {
                    ndirty--;
                    continue;
                }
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
    prospero_surf_buf_free(p->tiled);
    prospero_surf_buf_free(p->linear);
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
    img->min_lod = (t[1] >> 8) & 0xfffu;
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

bool prospero_surf_image_thick_volume(const ProsperoImage *img)
{
    return img->type == 10u && img->sw_mode == 9u &&
           is_power_of_2(img->fmt.bytes) && img->fmt.bytes <= 16u &&
           img->levels == 1u && !img->base_level && !img->last_level &&
           !img->base_array && !img->samples_log2 &&
           !img->compressed && !img->meta && !img->pipe_bank_xor &&
           img->width && img->height && img->depth && img->pitch == img->width;
}

/*
 * GFX10 SW_64KB_S of a volume (S3 in AddrLib's gfx10SwizzlePattern.h): a 64 KiB
 * tile is a box of elements, an element being a texel or a compressed block.
 * For every element size: the box, and the address bits from the first above
 * the element's own bytes, axis and bit of the coordinate.
 */
typedef struct ThickTile {
    uint8_t w, h, d;
    char bits[33];
} ThickTile;

static const ThickTile thick_tiles[5] = {
    { 64, 32, 32, "X0X1Z0Y0Z1Y1X2Z2Y2X3Z3Y3X4Z4Y4X5" },
    { 32, 32, 32, "X0Z0Y0Z1Y1X1Z2Y2X2Z3Y3X3Z4Y4X4" },
    { 32, 32, 16, "X0Y0Z0Y1X1Z1Y2X2Z2Y3X3Z3Y4X4" },
    { 32, 16, 16, "X0Z0Y0X1Z1Y1X2Z2Y2X3Z3Y3X4" },
    { 16, 16, 16, "Z0Y0X0Z1Y1X1Z2Y2X2Z3Y3X3" },
};

static const ThickTile *thick_tile(const ProsperoImage *img)
{
    return &thick_tiles[ctz32(img->fmt.bytes)];
}

/* Of element x, y in slice z. */
static uint32_t thick_offset(const ProsperoImage *img, uint32_t x, uint32_t y,
                             uint32_t z)
{
    const char *bits = thick_tile(img)->bits;
    uint32_t off = 0, i;

    for (i = 0; bits[2u * i]; i++) {
        uint32_t v = bits[2u * i] == 'X' ? x : bits[2u * i] == 'Y' ? y : z;

        off |= ((v >> (bits[2u * i + 1u] - '0')) & 1u) << i;
    }
    return off * img->fmt.bytes;
}

/* Its size in elements. */
static uint32_t thick_extent(const ProsperoImage *img, uint32_t *h)
{
    uint32_t block = img->bc ? 4u : 1u;

    *h = DIV_ROUND_UP(img->height, block);
    return DIV_ROUND_UP(img->width, block);
}

static uint64_t thick_slab_size(const ProsperoImage *img)
{
    const ThickTile *t = thick_tile(img);
    uint32_t h, w = thick_extent(img, &h);

    return (uint64_t)DIV_ROUND_UP(w, t->w) * DIV_ROUND_UP(h, t->h) * (64 * KiB);
}

/* Thin 64K_R_X, four bytes per texel. Restrict packed tails to the
 * first three coordinates of a power-of-two square chain. The view may begin
 * at any level: RE3 stores its reflection maps level by level. */
bool prospero_surf_layered_mips(const ProsperoImage *img)
{
    return (img->type == 11u || img->type == 13u) &&
           img->sw_mode == 27u && img->fmt.bytes == 4u &&
           !img->bc && !img->compressed &&
           img->width == img->height && img->pitch == img->width &&
           (img->width == 256u || img->width == 512u) &&
           img->levels > 1u && img->levels <= 5u &&
           img->last_level < img->levels;
}

/* The XOR modes also fold the slice number into the address. */
bool prospero_surf_array_mips(const ProsperoImage *img)
{
    return prospero_surf_layered_mips(img) ||
           ((img->type == 11u || img->type == 13u) && !img->compressed &&
            (!img->sw_mode || gfx10_exact_mode(img->sw_mode)));
}

static bool image_thin_rx32(const ProsperoImage *img)
{
    return prospero_surf_layered_mips(img) ||
           (img->type == 10u && img->sw_mode == 27u && img->levels == 1u &&
            img->fmt.bytes == 4u && !img->bc && !img->compressed);
}

/* GFX10 AddrLib 16-pipe 64K_R_X 1xaa, equation nibbles 2/74/31.
 * The low four slice bits participate in pipe selection in reverse
 * order. A tail coordinate XORs the same bits at every texel. */
static uint32_t thin_rx32_xor(const ProsperoImage *img, uint32_t level,
                              uint32_t slice)
{
    uint32_t mask = rx32_slice_xor(slice) ^
                    ((img->pipe_bank_xor & 0xcfu) << 8);

    if (img->levels > 1u) {
        switch (img->width >> level) {
        case 64: return mask ^ 0x8400u; /* (64, 0) */
        case 32: return mask ^ 0x4800u; /* (0, 64) */
        case 16: return mask ^ 0x0800u; /* (32, 0) */
        }
    }
    return mask;
}

/* GFX10 Thin64KB 32 bpp, first seven packed positions in texels.
 * The first tail level is relative to the original extent. In particular
 * 960x1080 starts at 60x67, so a switch on mip width does not suffice.
 * Slot zero is the ordinary (non-tail) case. */
static const struct { uint8_t x, y; } rx32_tail[] = {
    { 0, 0 }, { 64, 0 }, { 0, 64 }, { 32, 0 }, { 0, 32 },
    { 16, 0 }, { 8, 16 }, { 0, 24 },
};

static MipPlace image_mip(const ProsperoImage *img, uint32_t level,
                          uint64_t *slice_bytes);

static unsigned image_tail_2d(const ProsperoImage *img, uint32_t level)
{
    uint64_t slice_bytes;
    MipPlace at;
    unsigned i;

    if (img->type != 9u || img->sw_mode != 27u || img->fmt.bytes != 4u ||
        img->bc || img->samples_log2 || img->depth != 1u || img->base_array ||
        img->compressed || img->meta || img->pitch != img->width ||
        !img->base || (img->base & 0xffffu) || img->base >= (1ULL << 48) ||
        level >= img->levels || img->last_level >= img->levels) {
        return 0;
    }
    if (img->tail_slot) {
        unsigned slot = img->tail_slot;

        return img->levels == 1 && slot < ARRAY_SIZE(rx32_tail) &&
               img->width && img->width <= 128u - rx32_tail[slot].x &&
               img->height && img->height <= 128u - rx32_tail[slot].y ?
               slot : 0;
    }
    at = image_mip(img, level, &slice_bytes);
    for (i = 1; at.tail && i < ARRAY_SIZE(rx32_tail); i++) {
        if (at.tx == rx32_tail[i].x && at.ty == rx32_tail[i].y) {
            return i;
        }
    }
    return 0;
}

static uint64_t image_addr(const ProsperoImage *img, uint32_t x, uint32_t y,
                           uint32_t slice, uint32_t mip)
{
    unsigned slot = image_tail_2d(img, mip);

    if (slot) {
        return img->base + thin_rx32_offset(x + rx32_tail[slot].x,
                                             y + rx32_tail[slot].y, 128,
                                             (img->pipe_bank_xor & 0xcfu) << 8);
    }
    if (prospero_surf_image_thick_volume(img)) {
        const ThickTile *t = thick_tile(img);
        uint32_t h, w = thick_extent(img, &h), block = img->bc ? 4u : 1u;
        uint64_t tile;

        x /= block;
        y /= block;
        tile = (uint64_t)(y / t->h) * DIV_ROUND_UP(w, t->w) + x / t->w;
        return img->base + (slice / t->d) * thick_slab_size(img) +
               tile * (64 * KiB) + thick_offset(img, x, y, slice);
    }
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

    if (image_thin_rx32(img)) {
        uint64_t stride;
        MipPlace at = mip_layout(&d, mip, &stride);

        /* thin_rx32_xor() moves to the level within the tail */
        return d.base + slice * stride + at.off +
               thin_rx32_offset(x, y, at.pitch,
                                thin_rx32_xor(img, mip, slice));
    }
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

static bool image_dcc_rx32(const ProsperoImage *img)
{
    return img->compressed && img->meta && img->type == 9u &&
           img->sw_mode == 27u && img->fmt.bytes == 4u && !img->bc &&
           !img->pipe_bank_xor && !img->samples_log2 && img->depth == 1u &&
           !img->base_array && img->levels == 1u && !img->base_level &&
           !img->last_level && img->pitch && img->pitch == img->width &&
           img->height && !(img->base & 0xffffu);
}

uint64_t prospero_surf_image_key_bytes(const ProsperoImage *img, uint64_t size)
{
    return image_dcc_rx32(img) ?
           prospero_surf_rx32_key_bytes(img->pitch, img->height) :
           ROUND_UP(size >> 8, 16);
}

static uint64_t image_key(const ProsperoImage *img, uint64_t off)
{
    return image_dcc_rx32(img) ?
           prospero_surf_rx32_key(off, img->pitch, img->meta_pipe_aligned) :
           prospero_surf_dcc_offset(off, img->pipe_bank_xor, img->meta_pipe_aligned);
}

/* A T# does not carry the CB state needed for a register clear. */
static bool image_dcc_clear(const ProsperoImage *img, uint8_t key,
                            uint32_t mem[4])
{
    if (key == PS_DCC_CLEAR_0000 || key == PS_DCC_CLEAR_0001 ||
        key == PS_DCC_CLEAR_1110 || key == PS_DCC_CLEAR_1111) {
        bool integer = img->fmt.num == RDNA_NUM_UINT ||
                       img->fmt.num == RDNA_NUM_SINT;
        uint32_t one = integer ? 1u : 0x3f800000u;

        mem[0] = mem[1] = mem[2] = (key & 0x80u) ? one : 0;
        mem[3] = (key & 0x40u) ? one : 0;
        return true;
    }
    if (key != PS_DCC_UNCOMPRESSED) {
        warn_dcc_code(key);
    }
    return false;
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
        uint64_t key_addr = img->meta + image_key(img, addr - img->base);
        if (!prospero_cp_mem_rw(cp, vmid, key_addr, &key, 1, false)) {
            return false;
        }
        if (image_dcc_clear(img, key, mem)) {
            apply_dst_sel(img, mem, out);
            return true;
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

/*
 * A clear code names all four channels. Written out as texels it is the same
 * only if DST_SEL picks no channel that the format lacks.
 */
bool prospero_surf_image_clear_exact(const ProsperoImage *img)
{
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t sel = img->dst_sel[i] & 7u;

        if (sel >= 4u && sel - 4u >= img->fmt.ncomp) {
            return false;
        }
    }
    return true;
}

/* A DCC key covers a whole 256-byte block. A partial write that retires
 * the clear must preserve the clear value in the other texels. */
static bool image_expand_clear(const ProsperoImage *img, uint8_t key,
                               uint8_t *block, uint32_t size)
{
    uint32_t rgba[4], bpe = img->fmt.bytes;
    uint8_t pixel[16];

    if (!bpe || bpe > sizeof(pixel) || (bpe & (bpe - 1u)) ||
        !image_dcc_clear(img, key, rgba)) {
        return false;
    }
    rdna_format_pack(&img->fmt, rgba, pixel);
    for (uint32_t off = 0; off + bpe <= size; off += bpe) {
        memcpy(block + off, pixel, bpe);
    }
    return true;
}

/*
 * Read `n` raw bytes at `va` of an image. In a compressed one the blocks with
 * a clear code get the clear value: what is left is an uncompressed image.
 * The memory of cleared blocks need not be mapped.
 */
bool prospero_surf_image_fetch(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint64_t va,
                               uint8_t *raw, uint64_t n)
{
    g_autofree uint8_t *keys = NULL;
    uint8_t clear[4][256];
    bool made[4] = { false }, whole;
    uint64_t off = va - img->base, nkeys, b, run = 0;

    if (!img->compressed || !img->meta) {
        return prospero_cp_mem_rw(cp, vmid, va, raw, n, false);
    }
    if ((off & 255u) || img->bc || !n) {
        return false;
    }
    nkeys = prospero_surf_image_key_bytes(img, ROUND_UP(off + n, 256));
    keys = g_try_malloc(nkeys);
    if (!keys ||
        !prospero_cp_mem_rw(cp, vmid, img->meta, keys, nkeys, false)) {
        return false;
    }
    whole = prospero_cp_mem_rw(cp, vmid, va, raw, n, false);
    for (b = 0; b < n; b += 256) {
        uint64_t k = image_key(img, off + b);
        uint32_t code;

        if (k >= nkeys) {
            return false;
        }
        if (keys[k] == PS_DCC_UNCOMPRESSED) {
            continue;
        }
        code = keys[k] >> 6;
        if (!made[code] || (keys[k] & 63u)) {
            if (!image_expand_clear(img, keys[k], clear[code], 256)) {
                made[code] = false;
                continue;                       /* stored as it is */
            }
            made[code] = true;
        }
        if (!whole && b > run &&
            !prospero_cp_mem_rw(cp, vmid, va + run, raw + run, b - run,
                                false)) {
            return false;
        }
        run = b + 256;
        memcpy(raw + b, clear[code], MIN(256, n - b));
    }
    return whole || run >= n ||
           prospero_cp_mem_rw(cp, vmid, va + run, raw + run, n - run, false);
}

/* The same for the elements of a level alone, as linear rows. */
static bool image_read_dcc_elements(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoImage *img, uint32_t level,
                                    uint32_t slice, uint8_t *out)
{
    uint32_t w = MAX(1u, img->width >> level);
    uint32_t h = MAX(1u, img->height >> level), bpe = img->fmt.bytes, x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++, out += bpe) {
            uint64_t addr = image_addr(img, x, y, slice, level);
            uint8_t key;

            if (!prospero_cp_mem_rw(cp, vmid, img->meta +
                                    image_key(img, addr - img->base),
                                    &key, 1, false) ||
                (!image_expand_clear(img, key, out, bpe) &&
                 !prospero_cp_mem_rw(cp, vmid, addr, out, bpe, false))) {
                return false;
            }
        }
    }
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
    if (img->compressed && img->meta && img->sw_mode) {
        uint64_t off = addr - img->base;
        uint64_t k = img->meta + image_key(img, off);
        uint8_t key, block[256];

        if (!prospero_cp_mem_rw(cp, vmid, k, &key, 1, false)) {
            return false;
        }
        if (key != PS_DCC_UNCOMPRESSED && (off & 255u) + img->fmt.bytes <= 256u &&
            image_expand_clear(img, key, block, sizeof(block))) {
            memcpy(block + (off & 255u), raw, img->fmt.bytes);
            if (!prospero_cp_mem_rw(cp, vmid, img->base + (off & ~255ULL),
                                    block, sizeof(block), true)) {
                return false;
            }
            key = PS_DCC_UNCOMPRESSED;
            return prospero_cp_mem_rw(cp, vmid, k, &key, 1, true);
        }
    }
    if (!prospero_cp_mem_rw(cp, vmid, addr, raw, img->fmt.bytes, true)) {
        return false;
    }
    if (img->compressed && img->meta) {
        uint8_t key = PS_DCC_UNCOMPRESSED;
        uint64_t key_addr = img->meta + image_key(img, addr - img->base);
        return prospero_cp_mem_rw(cp, vmid, key_addr, &key, 1, true);
    }
    return true;
}

/*
 * A level in the mip tail as a plane: the 64 KiB tile that it shares with the
 * others, where its place is one more XOR. The address is a XOR of coordinate
 * bits, and those of the place are above those of the level.
 */
static bool image_tail_plane(const ProsperoImage *img, ProsperoSurfPlane *p)
{
    unsigned slot = image_tail_2d(img, 0);
    uint32_t x = rx32_tail[slot].x, y = rx32_tail[slot].y;

    if (!slot || (x && img->width > (x & -x)) ||
        (y && img->height > (y & -y)) ||
        !prospero_surf_linear_plane(img->base, img->width, img->height, 128u,
                                    img->fmt.bytes, img->sw_mode, p)) {
        return false;
    }
    p->pbx = thin_rx32_offset(x, y, 128u, (img->pipe_bank_xor & 0xcfu) << 8);
    return true;
}

bool prospero_surf_image_plane(const ProsperoImage *img, ProsperoSurfPlane *p)
{
    uint64_t slice_bytes;
    MipPlace at;

    memset(p, 0, sizeof(*p));
    if (!img->base) {
        return false;
    }
    if (img->tail_slot) {
        return image_tail_plane(img, p);
    }
    at = image_mip(img, 0, &slice_bytes);
    if (img->levels != 1u || img->base_array || img->type != 9u || at.off ||
        !prospero_surf_linear_plane(img->base, img->width, img->height,
                                    at.pitch, img->fmt.bytes, img->sw_mode,
                                    p)) {
        return false;
    }
    p->pbx = img->pipe_bank_xor;
    return true;
}

/* How a marked record becomes an element. */
typedef enum StorePack {
    STORE_ANY,                  /* rdna_format_pack */
    STORE_RAW32,                /* the element itself, in dword 0 */
    STORE_UNORM8,               /* one float, in dword 0 */
    STORE_UNORM16X4, STORE_SNORM16X4,
} StorePack;

typedef struct StoreRows {
    const ProsperoImage *img;
    ProsperoSurfPlane *p;
    const PlaneWalk *w;
    const uint8_t *rec;
    uint32_t dwords;
    StorePack pack;
    uint16_t *lo, *hi;
    uint32_t stored;            /* atomic */
} StoreRows;

static StorePack store_pack(const ProsperoImage *img, uint32_t dwords)
{
    const RdnaFormat *f = &img->fmt;
    bool straight = true;
    uint32_t i;

    if (dwords == 2u) {
        return img->format != 1u ? STORE_RAW32 :
               surf_threads() ? STORE_UNORM8 : STORE_ANY;
    }
    if (!surf_threads()) {
        return STORE_ANY;
    }
    if (f->ncomp == 1u && f->bits[0] == 32u && f->bytes == 4u &&
        (f->num == RDNA_NUM_UINT || f->num == RDNA_NUM_FLOAT) &&
        img->dst_sel[0] == 4u && img->dst_sel[1] != 4u &&
        img->dst_sel[2] != 4u && img->dst_sel[3] != 4u) {
        return STORE_RAW32;
    }
#if defined(__SSE2__) && !HOST_BIG_ENDIAN
    for (i = 0; i < 4u; i++) {
        straight &= img->dst_sel[i] == 4u + i && f->bits[i] == 16u;
    }
    if (straight && f->ncomp == 4u && f->bytes == 8u) {
        return f->num == RDNA_NUM_UNORM ? STORE_UNORM16X4 :
               f->num == RDNA_NUM_SNORM ? STORE_SNORM16X4 : STORE_ANY;
    }
#else
    (void)straight;
    (void)i;
#endif
    return STORE_ANY;
}

/* Exactly what rdna_format_pack() makes of the record. */
static inline QEMU_ALWAYS_INLINE void store_element(const ProsperoImage *img,
                                                    const uint8_t *rec,
                                                    uint32_t dwords,
                                                    StorePack pack,
                                                    uint8_t *dst)
{
    uint32_t in[4] = { 0 }, mem[4] = { 0 }, i;

    switch (pack) {
    case STORE_RAW32:
        memcpy(dst, rec, 4);
        return;
    case STORE_UNORM8: {
        float v;

        in[0] = ldl_le_p(rec);
        memcpy(&v, &in[0], 4);
        v = v > 0.0f ? MIN(v, 1.0f) : 0.0f;
        *dst = (uint8_t)(uint32_t)(v * 255.0f + 0.5f);
        return;
    }
#if defined(__SSE2__) && !HOST_BIG_ENDIAN
    case STORE_UNORM16X4: {
        /* max: a NaN gives the second operand, zero. */
        __m128 v = _mm_min_ps(_mm_max_ps(_mm_loadu_ps((const float *)rec),
                                         _mm_setzero_ps()), _mm_set1_ps(1.0f));
        __m128i u = _mm_cvttps_epi32(_mm_add_ps(
                        _mm_mul_ps(v, _mm_set1_ps(65535.0f)),
                        _mm_set1_ps(0.5f)));

        /* No unsigned saturation in SSE2: shift the range and back. */
        u = _mm_sub_epi32(u, _mm_set1_epi32(32768));
        u = _mm_xor_si128(_mm_packs_epi32(u, u), _mm_set1_epi16(INT16_MIN));
        _mm_storel_epi64((__m128i *)dst, u);
        return;
    }
    case STORE_SNORM16X4: {
        __m128 v = _mm_loadu_ps((const float *)rec);
        __m128i u;

        v = _mm_and_ps(v, _mm_cmpord_ps(v, v));
        v = _mm_min_ps(_mm_max_ps(v, _mm_set1_ps(-1.0f)), _mm_set1_ps(1.0f));
        /* Rounds like rintf(): to nearest even. */
        u = _mm_cvtps_epi32(_mm_mul_ps(v, _mm_set1_ps(32767.0f)));
        _mm_storel_epi64((__m128i *)dst, _mm_packs_epi32(u, u));
        return;
    }
#endif
    default:
        break;
    }
    if (dwords == 2u) {
        mem[0] = ldl_le_p(rec);
    } else {
        memcpy(in, rec, sizeof(in));
        for (i = 0; i < 4u; i++) {
            if (img->dst_sel[i] >= 4u) {
                mem[img->dst_sel[i] - 4u] = in[i];
            }
        }
    }
    rdna_format_pack(&img->fmt, mem, dst);
}

static inline QEMU_ALWAYS_INLINE void store_rows_as(StoreRows *r,
                                                    uint32_t from, uint32_t to,
                                                    StorePack pack)
{
    ProsperoSurfPlane *p = r->p;
    const PlaneWalk *w = r->w;
    const uint32_t bpe = p->bpe, mark = r->dwords == 2u ? 4u : 16u;
    const size_t stride = r->dwords * 4u;
    /* A linear plane is grouped into 256B-aligned row bands so workers don't collide on lo/hi. */
    const uint32_t th = w->tab ? w->th : linear_row_group(p);
    const uint32_t tw = w->tab ? w->tw : p->width;
    uint32_t ty, y, x0, lx, stored = 0;

    for (ty = from; ty < to; ty++) {
        for (y = ty * th; y < MIN(p->height, (ty + 1u) * th); y++) {
            const uint32_t *row = w->tab ? w->tab + (size_t)(y - ty * th) * tw
                                         : NULL;
            const uint8_t *rec = r->rec + (size_t)y * p->width * stride;

            for (x0 = 0; x0 < p->width; x0 += tw) {
                uint32_t nx = MIN(tw, p->width - x0);
                uint64_t tbase = row ? ((uint64_t)ty * w->tpr + x0 / tw) * w->tb
                                     : (uint64_t)y * p->pitch * bpe;

                for (lx = 0; lx < nx; lx++, rec += stride) {
                    uint64_t off, b;

                    if (!ldl_le_p(rec + mark)) {
                        continue;
                    }
                    off = tbase + (row ? row[lx] : (uint64_t)lx * bpe);
                    if (off + bpe > p->size) {
                        continue;
                    }
                    store_element(r->img, rec, r->dwords, pack,
                                  p->tiled + off);
                    b = off >> 8;
                    r->lo[b] = MIN(r->lo[b], (uint16_t)(off & 255u));
                    r->hi[b] = MAX(r->hi[b], (uint16_t)((off & 255u) + bpe));
                    stored++;
                }
            }
        }
    }
    qatomic_add(&r->stored, stored);
}

/* Tile rows share neither records nor 256B blocks. */
static void store_rows(void *opaque, uint32_t from, uint32_t to)
{
    StoreRows *r = opaque;

    switch (r->pack) {
    case STORE_RAW32: store_rows_as(r, from, to, STORE_RAW32); break;
    case STORE_UNORM8: store_rows_as(r, from, to, STORE_UNORM8); break;
    case STORE_UNORM16X4: store_rows_as(r, from, to, STORE_UNORM16X4); break;
    case STORE_SNORM16X4: store_rows_as(r, from, to, STORE_SNORM16X4); break;
    default: store_rows_as(r, from, to, STORE_ANY); break;
    }
}

static bool image_level_place(const ProsperoImage *img, uint32_t level,
                              uint32_t slice, ProsperoSurfPlane *p,
                              uint64_t *need, uint32_t *ew, uint32_t *eh,
                              MipPlace *place);

/* One slice of one level as a plane of its own, where image_addr() has it. */
static bool image_slice_plane(const ProsperoImage *img, uint32_t level,
                              uint32_t slice, ProsperoSurfPlane *p)
{
    uint64_t need;
    uint32_t w, h;
    MipPlace at;

    if (!img->base || img->bc || img->samples_log2 ||
        (img->compressed && img->meta) || image_tail_2d(img, level) ||
        prospero_surf_image_thick_volume(img) ||
        !image_level_place(img, level, slice, p, &need, &w, &h, &at) ||
        at.tail || at.tx || at.ty || need < p->size) {
        return false;
    }
    if (image_thin_rx32(img)) {
        p->pbx = thin_rx32_xor(img, level, slice);
    }
    return true;
}

/*
 * Whole images, or with `slice_of` one slice of its base level, go through a
 * tiled copy.
 */
static bool image_store_plane(ProsperoGpuCp *cp, uint8_t vmid,
                              const ProsperoImage *img,
                              const ProsperoSurfPlane *slice_of,
                              const uint8_t *rec,
                              uint32_t dwords, uint32_t *stored, bool *done)
{
    ProsperoSurfPlane p;
    g_autofree uint16_t *lo = NULL, *hi = NULL;
    g_auto(PlaneWalk) w = { 0 };
    int64_t t0 = prospero_gpu_prof_now();
    uint64_t nblocks;
    StoreRows r;
    bool ok;

    *done = false;
    if (slice_of) {
        p = *slice_of;
    } else if ((dwords == 2u && img->fmt.bytes != 4u && img->format != 1u) ||
               !prospero_surf_image_plane(img, &p)) {
        return true;
    }
    if (!prospero_surf_plane_fetch(cp, vmid, &p, NULL)) {
        prospero_surf_plane_free(&p);
        return true;            /* a hole: texel by texel, up to the fault */
    }
    if (img->compressed && img->meta) {
        /* plane_store_ranges marks the blocks that it stores uncompressed. */
        p.dcc_base = img->meta;
        p.pipe_aligned = img->meta_pipe_aligned;
        p.dcc_rx32 = image_dcc_rx32(img);
        p.nkeys = p.dcc_rx32 ? prospero_surf_plane_key_bytes(&p) :
                  ROUND_UP(DIV_ROUND_UP(p.size, 256u), 16);
        p.keys = g_malloc(p.nkeys);
        if (!prospero_cp_mem_rw(cp, vmid, p.dcc_base, p.keys, p.nkeys, false)) {
            prospero_surf_plane_free(&p);
            return true;
        }
        for (uint64_t off = 0; off < p.size; off += 256) {
            uint64_t k = plane_key(&p, off);

            if (k < p.nkeys && p.keys[k] != PS_DCC_UNCOMPRESSED) {
                image_expand_clear(img, p.keys[k], p.tiled + off,
                                   MIN(p.size - off, 256u));
            }
        }
    }
    nblocks = DIV_ROUND_UP(p.size, 256u);
    lo = g_new(uint16_t, nblocks);
    hi = g_new0(uint16_t, nblocks);
    memset(lo, 0xff, nblocks * sizeof(*lo));
    plane_walk_init(&p, &w);
    r = (StoreRows){
        .img = img, .p = &p, .w = &w, .rec = rec, .dwords = dwords,
        .pack = store_pack(img, dwords), .lo = lo, .hi = hi,
    };
    {
        uint32_t th = w.tab ? w.th : linear_row_group(&p);

        surf_parallel(th ? DIV_ROUND_UP(p.height, th) : 0u,
                      (uint64_t)p.width * p.height, store_rows, &r);
    }
    *stored += r.stored;
    *done = true;
    ok = plane_store_ranges(cp, vmid, &p, lo, hi, t0, prospero_gpu_prof_now());
    prospero_surf_plane_free(&p);
    return ok;
}

bool prospero_surf_image_store_marked(ProsperoGpuCp *cp, uint8_t vmid,
                                      const ProsperoImage *img,
                                      const uint8_t *rec, uint32_t dwords,
                                      uint32_t *stored)
{
    uint32_t x, y;
    bool done, ok;

    *stored = 0;
    if (!img->base) {
        return true;
    }
    if (img->bc) {
        return false;
    }
    ok = image_store_plane(cp, vmid, img, NULL, rec, dwords, stored, &done);
    if (done || !ok) {
        return ok;
    }
    for (y = 0; y < img->height; y++) {
        for (x = 0; x < img->width; x++, rec += dwords * 4u) {
            uint32_t in[4];

            if (!ldl_le_p(rec + (dwords == 2u ? 4 : 16))) {
                continue;
            }
            if (img->tail_slot && dwords == 2u) {
                /* Already packed. Preserve the bits, including NaNs, and
                 * never write padding or the other mips sharing this tile. */
                uint64_t addr = image_addr(img, x, y, 0, 0);
                uint8_t raw[4];

                memcpy(raw, rec, sizeof(raw));
                if (!prospero_cp_mem_rw(cp, vmid, addr, raw, sizeof(raw), true)) {
                    return false;
                }
                ++*stored;
                continue;
            }
            if (dwords == 2u && img->format == 1u) {
                in[0] = ldl_le_p(rec);
                in[1] = in[2] = in[3] = 0;
            } else if (dwords == 2u) {
                rdna_format_unpack(&img->fmt, rec, in);
            } else {
                memcpy(in, rec, sizeof(in));
            }
            if (!prospero_surf_image_store(cp, vmid, img, x, y,
                                           img->base_array, 0, in)) {
                return false;
            }
            ++*stored;
        }
    }
    return true;
}

uint32_t prospero_surf_store_layers(const ProsperoImage *img, bool sliced)
{
    uint32_t layers = 1;

    if (img->bc || img->samples_log2 || img->base_level >= img->levels ||
        img->type < 9u || img->type == 12u || img->type > 13u) {
        return 0;
    }
    if (sliced && img->type != 9u) {
        layers = MAX(img->depth, img->base_array + 1u);
        if (img->type == 11u) {
            layers = MAX(layers, 6u);
        }
        layers -= img->base_array;
    }
    /* The slices of a volume get fewer with its levels. */
    return img->type == 10u && (img->base_level || img->base_array) ? 0 : layers;
}

/*
 * A store that reaches one slice of an array without levels is one to a 2D
 * image: RE3 copies its shadow maps into such an array, one at a time. Its
 * program is one for 2D images; one that is not `sliced` stays in one slice.
 */
bool prospero_surf_store_slice(ProsperoImage *img, bool sliced)
{
    ProsperoImage flat = *img;
    ProsperoSurfPlane p, q;

    if ((img->type != 11u && img->type != 13u) || img->levels != 1u ||
        img->base_level || (img->compressed && img->meta) ||
        prospero_surf_store_layers(img, sliced) != 1u ||
        !image_slice_plane(img, 0, img->base_array, &p)) {
        return false;
    }
    flat.type = 9u;
    flat.base = p.base;
    flat.depth = 1u;
    flat.base_array = 0;
    /* A slice with an XOR of its own is no 2D image. */
    if (!prospero_surf_image_plane(&flat, &q) || q.base != p.base ||
        q.size != p.size || q.pitch != p.pitch || q.pbx != p.pbx) {
        return false;
    }
    *img = flat;
    return true;
}

bool prospero_surf_layers_table(const ProsperoImage *img, uint32_t layers,
                                uint64_t base, uint64_t span, uint32_t *tab)
{
    uint32_t level = img->base_level, x, y, z;
    uint32_t w = MAX(1u, img->width >> level);
    uint32_t h = MAX(1u, img->height >> level);

    if (!img->base || img->bc || img->samples_log2 || (img->fmt.bytes & 3u) ||
        (img->compressed && img->meta) || span > UINT32_MAX) {
        return false;
    }
    for (z = 0; z < layers; z++) {
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                uint64_t at;

                if (!image_in_bounds(img, x, y, img->base_array + z, level)) {
                    return false;
                }
                at = image_addr(img, x, y, img->base_array + z, level) - base;
                if (at > span || img->fmt.bytes > span - at || (at & 3u)) {
                    return false;
                }
                *tab++ = at / 4u;
            }
        }
    }
    return true;
}

void prospero_surf_layers_range(const ProsperoImage *img, uint32_t layers,
                                uint64_t *start, uint64_t *size)
{
    ProsperoImage last = *img;

    last.base_array += layers - 1u;
    prospero_surf_image_range(&last, start, size);
}

bool prospero_surf_levels_disjoint(const ProsperoImage *store,
                                   const ProsperoImage *read)
{
    return store->base == read->base && store->type == read->type &&
           store->width == read->width && store->height == read->height &&
           store->depth == read->depth && store->pitch == read->pitch &&
           store->sw_mode == read->sw_mode && store->levels == read->levels &&
           store->pipe_bank_xor == read->pipe_bank_xor &&
           store->fmt.bytes == read->fmt.bytes && !store->bc && !read->bc &&
           store->samples_log2 == read->samples_log2 &&
           !(store->compressed && store->meta) &&
           !(read->compressed && read->meta) &&
           !store->tail_slot && !read->tail_slot &&
           (store->base_level < read->base_level ||
            store->base_level > read->last_level);
}

typedef struct MarkedRows {
    const uint8_t *rec;
    uint32_t width, stride;
    bool any;                   /* atomic */
} MarkedRows;

static void marked_rows(void *opaque, uint32_t from, uint32_t to)
{
    MarkedRows *m = opaque;
    const uint8_t *p = m->rec + (size_t)from * m->width * m->stride + 16;
    size_t n = (size_t)(to - from) * m->width;

    for (; n && !qatomic_read(&m->any); ) {
        size_t k = MIN(n, 1024u);

        for (n -= k; k; k--, p += m->stride) {
            if (ldl_le_p(p)) {
                qatomic_set(&m->any, true);
                return;
            }
        }
    }
}

/*
 * RE3 copies its cached shadow maps into one slice of a view over all: the
 * others have no marks.
 */
bool prospero_surf_layers_store_marked(ProsperoGpuCp *cp, uint8_t vmid,
                                       const ProsperoImage *img,
                                       uint32_t layers, const uint8_t *rec,
                                       uint32_t dwords, uint32_t *stored)
{
    uint32_t level = img->base_level, z, y, x;
    uint32_t w = MAX(1u, img->width >> level);
    uint32_t h = MAX(1u, img->height >> level);

    *stored = 0;
    for (z = 0; z < layers; z++) {
        MarkedRows m = { .rec = rec, .width = w, .stride = dwords * 4u };
        ProsperoSurfPlane plane;
        bool done = false;

        surf_parallel(h, (uint64_t)w * h, marked_rows, &m);
        if (!m.any) {
            rec += (size_t)w * h * dwords * 4u;
            continue;
        }
        if (image_slice_plane(img, level, img->base_array + z, &plane)) {
            if (!image_store_plane(cp, vmid, img, &plane, rec, dwords, stored,
                                   &done)) {
                return false;
            }
            if (done) {
                rec += (size_t)w * h * dwords * 4u;
                continue;
            }
        }
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++, rec += dwords * 4u) {
                uint32_t in[4];

                if (!ldl_le_p(rec + 16)) {
                    continue;
                }
                memcpy(in, rec, sizeof(in));
                if (!prospero_surf_image_store(cp, vmid, img, x, y,
                                               img->base_array + z, level,
                                               in)) {
                    return false;
                }
                ++*stored;
            }
        }
    }
    return true;
}

static MipPlace image_mip(const ProsperoImage *img, uint32_t level,
                          uint64_t *slice_bytes)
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

    return mip_layout(&d, level, slice_bytes);
}

bool prospero_surf_store_level(ProsperoImage *img)
{
    uint32_t level = img->base_level;
    uint64_t slice_bytes;
    MipPlace at;

    if (img->type != 9u || img->bc || img->samples_log2 ||
        level >= img->levels || level > img->last_level) {
        return false;
    }
    if (img->levels == 1) {
        return true;
    }
    if (img->base_array || (img->compressed && img->meta)) {
        return false;
    }
    at = image_mip(img, level, &slice_bytes);
    if (at.tail) {
        unsigned slot = image_tail_2d(img, level);

        if (level != img->last_level || !slot) {
            return false;
        }
        img->tail_slot = slot;
        at.pitch = MAX(1u, img->width >> level);
    }
    /* Keep the original pipe/bank XOR. It was split out of the T# base. */
    img->base += at.off;
    img->width = MAX(1u, img->width >> level);
    img->height = MAX(1u, img->height >> level);
    img->pitch = at.pitch;
    img->levels = 1;
    img->base_level = img->last_level = 0;
    return true;
}

bool prospero_surf_image_one_level(const ProsperoImage *img,
                                   ProsperoImage *one)
{
    uint32_t level = img->base_level;
    uint64_t slice_bytes, origin;
    MipPlace at;

    if (img->type != 9u || img->bc || img->samples_log2 || img->base_array ||
        img->tail_slot || level != img->last_level || level >= img->levels ||
        (img->levels != 1u && img->compressed && img->meta)) {
        return false;
    }
    *one = *img;
    if (img->levels == 1u) {
        return true;
    }
    at = image_mip(img, level, &slice_bytes);
    if (at.tail) {
        origin = prospero_surf_pixel_offset(at.tx, at.ty, at.pitch,
                                            img->fmt.bytes, img->sw_mode);
        if (origin & ~0xff00ULL) {
            return false;
        }
        one->pipe_bank_xor ^= (uint32_t)origin;
    }
    one->base += at.off;
    one->width = MAX(1u, img->width >> level);
    one->height = MAX(1u, img->height >> level);
    one->pitch = at.pitch;
    one->levels = 1;
    one->base_level = one->last_level = 0;
    return true;
}

bool prospero_surf_image_view_range(const ProsperoImage *img, uint64_t *start,
                                    uint64_t *size)
{
    ProsperoImage view = *img;
    ProsperoSurfPlane p;
    RdnaFormat fmt;

    /*
     * Only the 64 KiB R_X, four-byte layout. Pipe/bank XOR changes
     * offsets within tiles, so include even the padding of the edge tiles.
     * Require exactly one uploaded level and no separate metadata.
     */
    if (!img->base || img->base >= (1ULL << 48) || (img->base & 0xffffu) ||
        img->sw_mode != 27u || img->fmt.bytes != 4u ||
        !rdna_format_from_unified(img->format, &fmt) ||
        memcmp(&fmt, &img->fmt, sizeof(fmt)) ||
        img->depth != 1u || img->base_array || img->compressed || img->meta ||
        !img->width || !img->height || img->pitch != img->width ||
        img->levels > 16u || img->base_level != img->last_level) {
        return false;
    }

    if (!prospero_surf_store_level(&view)) {
        return false;
    }
    if (image_tail_2d(&view, 0)) {
        *start = view.base;
        *size = 64 * KiB;
        return true;
    }
    if (!prospero_surf_image_plane(&view, &p) ||
        p.base > (1ULL << 48) - p.size) {
        return false;
    }
    *start = p.base;
    *size = p.size;
    return true;
}

bool prospero_surf_image_tail_disjoint(const ProsperoImage *store,
                                       const ProsperoImage *read)
{
    unsigned a = image_tail_2d(store, 0);
    unsigned b = image_tail_2d(read, read->base_level);
    uint32_t w, h;

    if (!a || !b || store->levels != 1u || store->base_level ||
        read->base_level != read->last_level ||
        store->base != read->base ||
        store->pipe_bank_xor != read->pipe_bank_xor) {
        return false;
    }
    w = MAX(1u, read->width >> read->base_level);
    h = MAX(1u, read->height >> read->base_level);
    /* With identical XOR the tile equation permutes the same 128x128
     * texel grid. A shared tile alone does not imply shared texels. */
    return rx32_tail[a].x + store->width <= rx32_tail[b].x ||
           rx32_tail[b].x + w <= rx32_tail[a].x ||
           rx32_tail[a].y + store->height <= rx32_tail[b].y ||
           rx32_tail[b].y + h <= rx32_tail[a].y;
}

bool prospero_surf_image_slice_range(const ProsperoImage *img, uint32_t slice,
                                     uint64_t *start, uint64_t *size)
{
    if (!img->base || (img->compressed && img->meta)) {
        return false;           /* the DCC metadata lies elsewhere */
    }
    if (prospero_surf_image_thick_volume(img)) {
        if (slice >= img->depth) {
            return false;
        }
        *size = thick_slab_size(img);
        *start = img->base + (slice / thick_tile(img)->d) * *size;
        return true;
    }
    image_mip(img, 0, size);
    *start = img->base + (uint64_t)slice * *size;
    return *size != 0;
}

void prospero_surf_image_range(const ProsperoImage *img, uint64_t *start,
                               uint64_t *size)
{
    uint64_t slice_bytes;

    *start = img->base;
    *size = 0;
    if (img->base && prospero_surf_image_thick_volume(img)) {
        *size = thick_slab_size(img) *
                DIV_ROUND_UP(img->depth, thick_tile(img)->d);
    } else if (img->base && !img->base_array &&
               prospero_surf_samples_adjoin(img->fmt.bytes, img->sw_mode,
                                            img->samples_log2)) {
        ProsperoSurfPlane p;

        *size = prospero_surf_linear_plane(img->base, img->width, img->height,
                                           MAX(img->pitch, img->width),
                                           img->fmt.bytes << img->samples_log2,
                                           img->sw_mode, &p) ? p.size : 0;
    } else if (img->base) {
        image_mip(img, 0, &slice_bytes);
        *size = slice_bytes * ((uint64_t)img->base_array + 1u) *
                (1u << img->samples_log2);
    }
}

/*
 * The samples of a depth or stencil element adjoin in the Z swizzles: together
 * they are laid out as one element of their total size.
 */
bool prospero_surf_samples_adjoin(uint32_t cpp, uint32_t sw_mode,
                                  uint32_t samples_log2)
{
    return samples_log2 && sw_mode && !(sw_mode & 3u) &&
           (cpp << samples_log2) <= 16u;
}

bool prospero_surf_image_load_sample(ProsperoGpuCp *cp, uint8_t vmid,
                                     const ProsperoImage *img, uint32_t x,
                                     uint32_t y, uint32_t sample,
                                     uint32_t out[4])
{
    uint32_t bytes = img->fmt.bytes, pitch = MAX(img->pitch, img->width);
    ProsperoImage plane = *img;
    ProsperoSurfPlane p;
    uint32_t mem[4];
    uint8_t raw[16];

    if (prospero_surf_samples_adjoin(bytes, img->sw_mode, img->samples_log2)) {
        out[0] = out[1] = out[2] = out[3] = 0;
        if (!img->base || !image_in_bounds(img, x, y, 0, 0)) {
            return true;
        }
        if (!prospero_cp_mem_rw(cp, vmid, img->base + sample * bytes +
                                prospero_surf_pixel_offset_pbx(
                                    x, y, pitch, bytes << img->samples_log2,
                                    img->sw_mode, img->pipe_bank_xor),
                                raw, bytes, false)) {
            return false;
        }
        rdna_format_unpack(&img->fmt, raw, mem);
        apply_dst_sel(img, mem, out);
        return true;
    }
    if (sample && prospero_surf_linear_plane(img->base, img->width, img->height,
                                             pitch, bytes, img->sw_mode, &p)) {
        plane.base = img->base + (uint64_t)sample * p.size;
    }
    return prospero_surf_image_load(cp, vmid, &plane, x, y, 0, 0, out);
}

/*
 * Where one level of one slice lies: the plane of its elements (width in
 * elements is `ew`) and how many bytes of it may be read. A level in the mip
 * tail begins at (tx, ty) of the plane, which is the whole first tile.
 */
static bool image_level_place(const ProsperoImage *img, uint32_t level,
                              uint32_t slice, ProsperoSurfPlane *p,
                              uint64_t *need, uint32_t *ew, uint32_t *eh,
                              MipPlace *place)
{
    uint32_t blk = img->bc ? 4u : 1u;
    uint64_t slice_bytes, base, end;
    MipPlace at;

    *ew = DIV_ROUND_UP(MAX(1u, img->width >> level), blk);
    *eh = DIV_ROUND_UP(MAX(1u, img->height >> level), blk);
    at = image_mip(img, level, &slice_bytes);
    if (img->tail_slot) {               /* one level cut out of its chain */
        at = (MipPlace) { .pitch = 128u, .tail = true };
    }
    *place = at;
    base = img->base + (uint64_t)slice * slice_bytes + at.off;
    if (!prospero_surf_linear_plane(base, MIN(*ew, at.pitch), *eh, at.pitch,
                                    img->fmt.bytes, img->sw_mode, p)) {
        return false;
    }
    end = img->base + (uint64_t)(slice + 1u) * slice_bytes;
    *need = MIN(p->size, end > base ? end - base : p->size);
    p->width = *ew;
    p->pitch = at.pitch;
    p->pbx = img->pipe_bank_xor;
    return true;
}

bool prospero_surf_image_levels_range(const ProsperoImage *img, uint32_t level,
                                      uint32_t slice, uint64_t *start,
                                      uint64_t *size)
{
    uint64_t need, slice_bytes;
    uint32_t ew, eh;
    ProsperoSurfPlane p;
    MipPlace at;

    if (!img->base || prospero_surf_image_thick_volume(img) ||
        !image_level_place(img, level, slice, &p, &need, &ew, &eh, &at)) {
        return false;
    }
    image_mip(img, 0, &slice_bytes);
    *start = img->base + slice * slice_bytes;
    *size = at.off + need;              /* the smaller levels come first */
    return true;
}

void prospero_surf_sampler_min_lod(const ProsperoImage *img,
                                   uint32_t ssharp[4])
{
    uint32_t base = img->base_level << 8;
    uint32_t low = img->min_lod > base ? img->min_lod - base : 0;

    low = MIN(ROUND_UP(low, 16u), 0xfffu);      /* fewer host samplers */
    if (!low) {
        return;
    }
    if (!((ssharp[2] >> 26) & 3u)) {    /* no mip filter: that level only */
        ssharp[2] |= 1u << 26;
        ssharp[1] = (ssharp[1] & ~0xffffffu) | low << 12 | low;
        return;
    }
    low = MAX(low, ssharp[1] & 0xfffu);
    ssharp[1] = (ssharp[1] & ~0xffffffu) | low |
                MAX(low, (ssharp[1] >> 12) & 0xfffu) << 12;
}

/*
 * 8-bit UNORM textures (R8, RG8, RGBA8, BGRA8 etc.) become RGBA8 by picking
 * bytes: channel i is byte ch_src[i] of the element, or ch_const[i] where
 * ch_src[i] is negative.
 */
static bool image_rgba8_select(const ProsperoImage *img, int8_t ch_src[4],
                               uint8_t ch_const[4])
{
    uint32_t i;

    if (img->bc || img->fmt.num != RDNA_NUM_UNORM || img->fmt.ncomp < 1u ||
        img->fmt.ncomp > 4u || img->fmt.bytes != img->fmt.ncomp) {
        return false;
    }
    for (i = 0; i < img->fmt.ncomp; i++) {
        if (img->fmt.bits[i] != 8u) {
            return false;
        }
    }
    for (i = 0; i < 4u; i++) {
        uint8_t sel = img->dst_sel[i];

        ch_src[i] = -1;
        ch_const[i] = 0u;
        if (sel == 1u) {
            ch_const[i] = 255u;
        } else if (sel >= 4u && sel <= 7u) {
            uint8_t c = sel - 4u;

            if (c < img->fmt.ncomp) {
                ch_src[i] = (int8_t)c;
            } else {
                ch_const[i] = (c == 3u) ? 255u : 0u;
            }
        }
    }
    return true;
}

bool prospero_surf_image_level_tiled(const ProsperoImage *img, uint32_t level,
                                     uint32_t slice, ProsperoTexelKind kind,
                                     ProsperoSurfLevel *out,
                                     ProsperoSurfWalkInfo *walk)
{
    ProsperoSurfPlane p;
    int8_t ch_src[4];
    uint8_t ch_const[4];
    uint64_t need;
    uint32_t i;
    MipPlace at;

    memset(out, 0, sizeof(*out));
    if (image_tail_2d(img, level) || prospero_surf_image_thick_volume(img) ||
        image_thin_rx32(img) ||
        (img->compressed && img->meta &&
         !prospero_surf_image_clear_exact(img)) ||
        !image_level_place(img, level, slice, &p, &need, &out->width,
                           &out->height, &at) ||
        at.tail || need > UINT32_MAX) {
        return false;
    }
    if (kind == PROSPERO_TEXEL_RGBA8 &&
        image_rgba8_select(img, ch_src, ch_const)) {
        out->rgba8 = true;
        for (i = 0; i < 4u; i++) {
            uint32_t sel = ch_src[i] >= 0 ? (uint32_t)ch_src[i]
                                          : ch_const[i] ? 5u : 4u;

            out->sel |= sel << (i * 8u);
        }
    } else if (kind != PROSPERO_TEXEL_BLOCKS) {
        return false;
    }
    out->addr = p.base;
    out->bytes = need;
    out->bpe = img->fmt.bytes;
    return prospero_surf_plane_walk_info(&p, walk);
}

/*
 * One 64 KiB tile has 256 keys. Pipe alignment only permutes their low
 * four index bits. Fetch runs of raw blocks, leaving cleared blocks and
 * unused parts of edge tiles alone: their payload need not be mapped.
 */
static bool image_read_dcc_tile(ProsperoGpuCp *cp, uint8_t vmid,
                                const ProsperoImage *img, const PlaneWalk *w,
                                uint64_t off, uint32_t nx, uint32_t ny,
                                uint8_t *tile, uint8_t *r8_keys,
                                const uint8_t *meta)
{
    uint8_t keys[256], used[256];
    uint32_t x, y, b, run = 0;

    if (!meta && !prospero_cp_mem_rw(cp, vmid, img->meta + (off >> 8), keys,
                            sizeof(keys), false)) {
        return false;
    }
    if (nx == w->tw && ny == w->th) {
        memset(used, 1, sizeof(used));
    } else {
        memset(used, 0, sizeof(used));
        for (y = 0; y < ny; y++) {
            for (x = 0; x < nx; x++) {
                used[w->tab[y * w->tw + x] >> 8] = 1;
            }
        }
    }
    for (b = 0; b <= ARRAY_SIZE(keys); b++) {
        if (b < ARRAY_SIZE(keys) && used[b]) {
            uint8_t key = meta ?
                meta[prospero_surf_rx32_key(off + (b << 8), img->pitch,
                                            img->meta_pipe_aligned)] :
                keys[prospero_surf_dcc_offset(b << 8, img->pipe_bank_xor,
                                              img->meta_pipe_aligned)];
            uint32_t mem[4], elem;

            bool clear = image_dcc_clear(img, key, mem);

            if (r8_keys) {
                r8_keys[b] = clear ? key : PS_DCC_UNCOMPRESSED;
            }
            if (!clear) {
                continue;
            }
            if (!r8_keys) {
                /* The four-channel formats encode the clears exactly. */
                rdna_format_pack(&img->fmt, mem, (uint8_t *)&elem);
                for (x = 0; x < 256; x += 4) {
                    stl_he_p(tile + (b << 8) + x, elem);
                }
            }
        }
        if (b > run &&
            !prospero_cp_mem_rw(cp, vmid, img->base + off + (run << 8),
                                tile + (run << 8), (b - run) << 8, false)) {
            return false;
        }
        run = b + 1;
    }
    return true;
}

/* Decoding of the fetched 64 KiB tiles, by tile rows. */
typedef struct DccRows {
    const ProsperoImage *img;
    const ProsperoSurfPlane *p;
    const PlaneWalk *w;
    const uint8_t *tiles, *keys;    /* one key per 256B block */
    const uint32_t *table, *extra;
    uint32_t bits;
    uint8_t *out;
} DccRows;

/* Room for the tiles of a plane, those at its edges whole. */
static uint64_t dcc_tiles_bytes(const ProsperoSurfPlane *p, const PlaneWalk *w)
{
    return (uint64_t)DIV_ROUND_UP(p->height, w->th) * w->tpr * w->tb;
}

static void dcc_r8_rows(void *opaque, uint32_t from, uint32_t to)
{
    const DccRows *r = opaque;
    const PlaneWalk w = *r->w;
    const uint32_t width = r->p->width;

    for (uint32_t y = from * w.th; y < MIN(r->p->height, to * w.th); y++) {
        const uint32_t *row = w.tab + (size_t)(y & w.th_mask) * w.tw;
        uint8_t *dst = r->out + (size_t)y * width * 4;

        for (uint32_t x = 0; x < width; x++, dst += 4) {
            uint64_t off = ((uint64_t)(y >> w.th_shift) * w.tpr +
                            (x >> w.tw_shift)) * w.tb + row[x & w.tw_mask];
            uint8_t key = r->keys[off >> 8];

            stl_he_p(dst, key == PS_DCC_UNCOMPRESSED ? r->table[r->tiles[off]]
                                                     : r->extra[key >> 6]);
        }
    }
}

/* Keep clear colors separate from R8 payload. DST_SEL can name an absent
 * channel whose value differs between a fast clear and an unpacked red. */
static bool image_read_dcc_r8(ProsperoGpuCp *cp, uint8_t vmid,
                              const ProsperoImage *img,
                              const ProsperoSurfPlane *p, uint8_t *out)
{
    g_auto(PlaneWalk) w = { 0 };
    g_autofree uint8_t *tiles = NULL, *keys = NULL;
    uint32_t raw[256], clears[4];
    DccRows r;

    for (uint32_t i = 0; i < 260; i++) {
        uint32_t mem[4], v[4];
        uint8_t red = i;
        uint32_t *pixel = i < 256 ? &raw[i] : &clears[i - 256];

        if (i < 256) {
            rdna_format_unpack(&img->fmt, &red, mem);
        } else {
            image_dcc_clear(img, (i - 256) << 6, mem);
        }
        apply_dst_sel(img, mem, v);
        store_texel(PROSPERO_TEXEL_RGBA8, v, (uint8_t *)pixel, 0);
    }
    plane_walk_init(p, &w);
    tiles = g_try_malloc(dcc_tiles_bytes(p, &w));
    keys = g_try_malloc(dcc_tiles_bytes(p, &w) >> 8);
    if (!tiles || !keys) {
        return false;
    }
    for (uint32_t y = 0; y < p->height; y += w.th) {
        uint32_t ny = MIN(w.th, p->height - y);
        for (uint32_t x = 0; x < p->width; x += w.tw) {
            uint32_t nx = MIN(w.tw, p->width - x);
            uint64_t off = ((uint64_t)(y / w.th) * w.tpr + x / w.tw) * w.tb;

            if (!image_read_dcc_tile(cp, vmid, img, &w, off, nx, ny,
                                     tiles + off, keys + (off >> 8), NULL)) {
                return false;
            }
        }
    }
    r = (DccRows){ .img = img, .p = p, .w = &w, .tiles = tiles, .keys = keys,
                   .table = raw, .extra = clears, .out = out };
    surf_parallel(DIV_ROUND_UP(p->height, w.th),
                  (uint64_t)p->width * p->height, dcc_r8_rows, &r);
    return true;
}

/* Diagnostic only. Count visible 10:10:10:2 texels after DCC expansion,
 * using the staging tile already being uploaded. No extra guest reads. */
typedef struct RxAlphaProbe {
    uint32_t alpha[4], rgb[4];
    uint32_t zero, raw, other;
} RxAlphaProbe;

static void rx_alpha_tile(RxAlphaProbe *a, const PlaneWalk *w, uint64_t off,
                          uint32_t pitch, bool aligned, const uint8_t *meta,
                          const uint8_t *tile, uint32_t nx, uint32_t ny)
{
    for (uint32_t y = 0; y < ny; y++) {
        for (uint32_t x = 0; x < nx; x++) {
            uint32_t pos = w->tab[y * w->tw + x];
            uint32_t pixel = ldl_le_p(tile + pos);
            uint32_t code = pixel >> 30;

            a->alpha[code]++;
            a->rgb[code] += (pixel & 0x3fffffffu) != 0;
            if (((x | y) & 7u) == 0) {
                uint8_t k = meta[prospero_surf_rx32_key(off + pos, pitch,
                                                        aligned)];

                if (k == PS_DCC_CLEAR_0000) {
                    a->zero++;
                } else if (k == PS_DCC_UNCOMPRESSED) {
                    a->raw++;
                } else {
                    a->other++;
                }
            }
        }
    }
}

static void dcc_rgba32f_rows(void *opaque, uint32_t from, uint32_t to)
{
    const DccRows *r = opaque;
    const PlaneWalk w = *r->w;
    const ProsperoImage *img = r->img;
    const uint32_t width = r->p->width, bits = r->bits;
    const uint32_t mask = (1u << bits) - 1u;
    const uint32_t *rgb = r->table, *alpha = r->extra;
    const bool straight = img->dst_sel[0] == 4u && img->dst_sel[1] == 5u &&
                          img->dst_sel[2] == 6u && img->dst_sel[3] == 7u;

    for (uint32_t y = from * w.th; y < MIN(r->p->height, to * w.th); y++) {
        const uint32_t *row = w.tab + (size_t)(y & w.th_mask) * w.tw;
        uint8_t *dst = r->out + (size_t)y * width * 16;

        for (uint32_t x = 0; x < width; x++, dst += 16) {
            uint64_t off = ((uint64_t)(y >> w.th_shift) * w.tpr +
                            (x >> w.tw_shift)) * w.tb + row[x & w.tw_mask];
            uint32_t u = ldl_le_p(r->tiles + off);
            uint32_t mem[4] = { rgb[u & mask], rgb[(u >> bits) & mask],
                                rgb[(u >> (2 * bits)) & mask],
                                alpha[u >> (3 * bits)] };
            uint32_t v[4];

            if (straight) {
                memcpy(dst, mem, sizeof(mem));
            } else {
                apply_dst_sel(img, mem, v);
                memcpy(dst, v, sizeof(v));
            }
        }
    }
}

/* R11G11B10_FLOAT has no alpha bits: as in R8, a fast clear keeps its own. */
static void dcc_r11g11b10_rows(void *opaque, uint32_t from, uint32_t to)
{
    const DccRows *r = opaque;
    const PlaneWalk w = *r->w;
    const uint32_t width = r->p->width;
    const uint32_t *red = r->table, *blue = red + 2048, *clears = r->extra;

    for (uint32_t y = from * w.th; y < MIN(r->p->height, to * w.th); y++) {
        const uint32_t *row = w.tab + (size_t)(y & w.th_mask) * w.tw;
        uint8_t *dst = r->out + (size_t)y * width * 16;

        for (uint32_t x = 0; x < width; x++, dst += 16) {
            uint64_t off = ((uint64_t)(y >> w.th_shift) * w.tpr +
                            (x >> w.tw_shift)) * w.tb + row[x & w.tw_mask];
            uint8_t key = r->keys[off >> 8];
            uint32_t u, v[4];

            if (key != PS_DCC_UNCOMPRESSED) {
                memcpy(dst, clears + (key >> 6) * 4u, sizeof(v));
                continue;
            }
            u = ldl_le_p(r->tiles + off);
            apply_dst_sel(r->img, (const uint32_t[4]) {
                              red[u & 0x7ffu], red[(u >> 11) & 0x7ffu],
                              blue[u >> 22], r->bits }, v);
            memcpy(dst, v, sizeof(v));
        }
    }
}

/* R10G10B10A2_UNORM and RGBA8_SRGB have three identical colour channels
 * and a linear alpha. Use the normal unpacker to tabulate each conversion,
 * including the exact sRGB curve, once per upload. */
static bool image_read_dcc_rgba32f(ProsperoGpuCp *cp, uint8_t vmid,
                                   const ProsperoImage *img,
                                   const ProsperoSurfPlane *p, uint8_t *out)
{
    g_auto(PlaneWalk) w = { 0 };
    g_autofree uint8_t *tiles = NULL;
    g_autofree uint8_t *keys = NULL;
    g_autofree uint32_t *rgb = g_try_new(uint32_t, 2048 + 1024 + 16);
    const bool r11 = img->format == 36u;
    uint32_t bits = img->format == 50u ? 10u : 8u;
    uint32_t mask = (1u << bits) - 1u;
    uint32_t *alpha, i, x, y;
    static unsigned alpha_uploads;
    RxAlphaProbe a = { 0 };
    bool probe = false;
    g_autofree uint8_t *meta = NULL;
    DccRows r;

    if (image_dcc_rx32(img)) {
        uint64_t n = prospero_surf_image_key_bytes(img, p->size);

        meta = g_try_malloc(n);
        if (!meta || !prospero_cp_mem_rw(cp, vmid, img->meta, meta, n, false)) {
            return false;
        }
    }
    if (!rgb) {
        return false;
    }
    if (meta && vmid == 1 && img->format == 50 && img->height > img->width &&
        img->dst_sel[0] == 4 && img->dst_sel[1] == 5 &&
        img->dst_sel[2] == 6 && img->dst_sel[3] == 7 &&
        g_strcmp0(getenv("PROSPERO_ALPHA_PROBE"), "1") == 0) {
        probe = qatomic_fetch_inc(&alpha_uploads) < 4;
    }
    alpha = rgb + (r11 ? 3072 : 1024);
    for (i = 0; r11 && i < 2048u; i++) {
        uint8_t elem[4];
        uint32_t v[4];

        stl_le_p(elem, i | (i << 22));
        rdna_format_unpack(&img->fmt, elem, v);
        rgb[i] = v[0];
        if (i < 1024u) {
            rgb[2048u + i] = v[2];
        }
        bits = v[3];    /* the value of the absent alpha */
    }
    for (i = 0; r11 && i < 4u; i++) {
        uint32_t v[4];

        image_dcc_clear(img, i << 6, v);
        apply_dst_sel(img, v, alpha + i * 4u);
    }
    for (i = 0; !r11 && i <= mask; i++) {
        uint8_t elem[4];
        uint32_t v[4];

        stl_le_p(elem, i | (i << (3 * bits)));
        rdna_format_unpack(&img->fmt, elem, v);
        rgb[i] = v[0];
        if (i <= (UINT32_MAX >> (3 * bits))) {
            alpha[i] = v[3];
        }
    }
    plane_walk_init(p, &w);
    tiles = g_try_malloc(dcc_tiles_bytes(p, &w));
    if (r11) {
        keys = g_try_malloc(dcc_tiles_bytes(p, &w) >> 8);
    }
    if (!tiles || (r11 && !keys)) {
        return false;
    }
    for (y = 0; y < p->height; y += w.th) {
        uint32_t ny = MIN(w.th, p->height - y);
        for (x = 0; x < p->width; x += w.tw) {
            uint32_t nx = MIN(w.tw, p->width - x);
            uint64_t off = ((uint64_t)(y / w.th) * w.tpr + x / w.tw) * w.tb;

            if (!image_read_dcc_tile(cp, vmid, img, &w, off, nx, ny,
                                     tiles + off, keys ? keys + (off >> 8) : NULL,
                                     meta)) {
                return false;
            }
            if (probe) {
                rx_alpha_tile(&a, &w, off, img->pitch, img->meta_pipe_aligned,
                              meta, tiles + off, nx, ny);
            }
        }
    }
    r = (DccRows){ .img = img, .p = p, .w = &w, .tiles = tiles, .keys = keys,
                   .table = rgb,
                   .extra = alpha, .bits = bits, .out = out };
    surf_parallel(DIV_ROUND_UP(p->height, w.th),
                  (uint64_t)p->width * p->height,
                  r11 ? dcc_r11g11b10_rows : dcc_rgba32f_rows, &r);
    if (probe) {
        qemu_log("prospero-alpha: vmid=%u base=0x%" PRIx64 " meta=0x%" PRIx64
                 " %ux%u pa=%u key_zero_raw_other=%u/%u/%u"
                 " alpha=%u/%u/%u/%u rgb_by_alpha=%u/%u/%u/%u\n",
                 vmid, img->base, img->meta, p->width, p->height,
                 (unsigned)img->meta_pipe_aligned, a.zero, a.raw, a.other,
                 a.alpha[0], a.alpha[1], a.alpha[2], a.alpha[3],
                 a.rgb[0], a.rgb[1], a.rgb[2], a.rgb[3]);
    }
    return true;
}

static bool image_read_thick_slice(ProsperoGpuCp *cp, uint8_t vmid,
                                   const ProsperoImage *img, uint32_t z,
                                   ProsperoTexelKind kind, uint8_t *out)
{
    const ThickTile *t = thick_tile(img);
    uint32_t bytes = img->fmt.bytes, eh, ew = thick_extent(img, &eh);
    uint64_t addr, size;
    g_autofree uint8_t *tile = g_try_malloc(64 * KiB);

    if (!tile || !prospero_surf_image_slice_range(img, z, &addr, &size) ||
        addr >= (1ULL << 48) || size > (1ULL << 48) - addr) {
        return false;
    }
    if (img->bc && kind != PROSPERO_TEXEL_BLOCKS) {
        for (uint32_t y = 0; y < img->height; y++) {
            for (uint32_t x = 0; x < img->width; x++) {
                uint32_t v[4];

                if (!prospero_surf_image_load(cp, vmid, img, x, y, z, 0, v)) {
                    return false;
                }
                store_texel(kind, v, out, (size_t)y * img->width + x);
            }
        }
        return true;
    }
    for (uint32_t y = 0; y < eh; y += t->h) {
        for (uint32_t x = 0; x < ew; x += t->w, addr += 64 * KiB) {
            if (!prospero_cp_mem_rw(cp, vmid, addr, tile, 64 * KiB, false)) {
                return false;
            }
            for (uint32_t j = 0; j < MIN(t->h, eh - y); j++) {
                size_t row = (size_t)(y + j) * ew + x;

                for (uint32_t i = 0; i < MIN(t->w, ew - x); i++) {
                    const uint8_t *src = tile + thick_offset(img, i, j, z);

                    if (kind == PROSPERO_TEXEL_BLOCKS) {
                        memcpy(out + (row + i) * bytes, src, bytes);
                    } else {
                        uint32_t mem[4], v[4];

                        rdna_format_unpack(&img->fmt, src, mem);
                        apply_dst_sel(img, mem, v);
                        store_texel(kind, v, out, row + i);
                    }
                }
            }
        }
    }
    return true;
}

/* Rows of a level that is not tiled. */
typedef struct LinearRows {
    const uint8_t *raw;
    uint8_t *out;
    uint64_t need;              /* bytes at `raw` */
    uint64_t stride;
    uint32_t width, bytes;
    const RdnaRows *rows;       /* NULL: the elements as they are */
    uint32_t none[4];           /* a texel behind the end */
} LinearRows;

static void linear_rows(void *opaque, uint32_t from, uint32_t to)
{
    const LinearRows *l = opaque;
    uint32_t dst = l->rows ? 16u : l->bytes, x, y;

    for (y = from; y < to; y++) {
        uint8_t *out = l->out + (size_t)y * l->width * dst;
        uint64_t at = y * l->stride;
        uint32_t n = at < l->need ? MIN(l->width, (l->need - at) / l->bytes) : 0;

        if (!l->rows) {
            if (n) {
                memcpy(out, l->raw + at, (size_t)n * dst);
            }
            memset(out + (size_t)n * dst, 0, (size_t)(l->width - n) * dst);
            continue;
        }
        if (n) {
            rdna_format_unpack_rows(l->rows, l->raw + at, l->bytes, n, out);
        }
        for (x = n; x < l->width; x++) {
            memcpy(out + (size_t)x * 16u, l->none, 16);
        }
    }
}

bool prospero_surf_image_read_level(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoImage *img, uint32_t level,
                                    uint32_t slice, ProsperoTexelKind kind,
                                    uint8_t *out)
{
    uint32_t w, h, ew, eh, x, y, i;
    unsigned slot = image_tail_2d(img, level);
    uint64_t need;
    g_autofree uint8_t *raw = NULL;
    g_autofree uint64_t *offs = NULL;
    ProsperoSurfPlane p;
    MipPlace at;
    g_auto(PlaneWalk) walk = { 0 };

    if (prospero_surf_image_thick_volume(img)) {
        return !level && image_read_thick_slice(cp, vmid, img, slice, kind, out);
    }
    if (level >= 32u) {
        return false;
    }
    w = MAX(1u, img->width >> level);
    h = MAX(1u, img->height >> level);
    if (!image_level_place(img, level, slice, &p, &need, &ew, &eh, &at)) {
        return false;
    }
    if (img->compressed && img->meta) {
        if (img->type == 9u && img->sw_mode == 27u && !img->bc &&
            !img->samples_log2 && img->depth == 1u && !img->base_array &&
            img->levels == 1u && !img->base_level && !img->last_level &&
            !level && !slice && img->pitch == w && img->width && img->height &&
            !(img->base & 0xffffu) && !(img->meta & 255u) &&
            need == p.size && p.base == img->base) {
            if (kind == PROSPERO_TEXEL_RGBA32F && img->fmt.bytes == 4u &&
                (img->format == 36u || img->format == 50u ||
                 img->format == 130u)) {
                return image_read_dcc_rgba32f(cp, vmid, img, &p, out);
            }
            if (kind == PROSPERO_TEXEL_RGBA8 && img->format == 1u &&
                img->fmt.bytes == 1u && img->fmt.num == RDNA_NUM_UNORM) {
                return image_read_dcc_r8(cp, vmid, img, &p, out);
            }
        }
    }
    raw = g_try_malloc0(need);
    if (!raw) {
        return false;
    }
    if ((img->compressed && img->meta && kind != PROSPERO_TEXEL_BLOCKS &&
         !prospero_surf_image_clear_exact(img)) ||
        !prospero_surf_image_fetch(cp, vmid, img, p.base, raw, need)) {
        if (!img->compressed || !img->meta || img->bc) {
            return false;
        }
        if (kind == PROSPERO_TEXEL_BLOCKS) {
            return image_read_dcc_elements(cp, vmid, img, level, slice, out);
        }
        /* Unused parts of the edge tiles need not be mapped: per texel. */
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
    if (slot || image_thin_rx32(img)) {
        uint32_t mask = slot ? (img->pipe_bank_xor & 0xcfu) << 8 :
                               thin_rx32_xor(img, level, slice);

        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                uint64_t pos = thin_rx32_offset(x + rx32_tail[slot].x,
                                                y + rx32_tail[slot].y,
                                                p.pitch, mask);
                size_t index = (size_t)y * w + x;
                uint32_t mem[4], v[4];

                if (pos + 4 > need) {
                    return false;
                }
                if (kind == PROSPERO_TEXEL_BLOCKS) {
                    memcpy(out + index * 4, raw + pos, 4);
                } else {
                    rdna_format_unpack(&img->fmt, raw + pos, mem);
                    apply_dst_sel(img, mem, v);
                    store_texel(kind, v, out, index);
                }
            }
        }
        return true;
    }
    if (at.tail) {
        uint32_t bpe = img->fmt.bytes;

        for (y = 0; y < eh; y++) {
            for (x = 0; x < ew; x++) {
                uint64_t pos = prospero_surf_pixel_offset_pbx(
                    x + at.tx, y + at.ty, at.pitch, bpe, img->sw_mode,
                    img->pipe_bank_xor);
                size_t index = (size_t)y * ew + x;
                uint32_t mem[4], v[4];

                if (pos + bpe > need) {
                    return false;
                }
                if (kind == PROSPERO_TEXEL_BLOCKS) {
                    memcpy(out + index * bpe, raw + pos, bpe);
                } else {
                    rdna_format_unpack(&img->fmt, raw + pos, mem);
                    apply_dst_sel(img, mem, v);
                    store_texel(kind, v, out, index);
                }
            }
        }
        return true;
    }
    /* Same offsets as prospero_surf_pixel_offset_pbx(), cached table. */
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
    if (!p.sw_mode && (kind == PROSPERO_TEXEL_BLOCKS ||
                       (kind == PROSPERO_TEXEL_RGBA32F && !img->bc))) {
        /* A film decoder's planes: 25 ns a texel one by one. */
        LinearRows l = {
            .raw = raw, .out = out, .need = need,
            .stride = (uint64_t)p.pitch * p.bpe,
            .width = ew, .bytes = img->fmt.bytes,
        };
        uint32_t zero[4] = { 0 };
        RdnaRows rows;

        if (kind == PROSPERO_TEXEL_RGBA32F) {
            rdna_format_rows(&rows, &img->fmt, img->dst_sel);
            l.rows = &rows;
            apply_dst_sel(img, zero, l.none);
        }
        surf_parallel(eh, (uint64_t)ew * eh, linear_rows, &l);
        return true;
    }
    offs = g_new(uint64_t, MAX(1u, ew));

    /*
     * Fast integer path for 8-bit UNORM textures (R8, RG8, RGBA8, BGRA8 etc.):
     * avoids float unpack + float->u8 repack per texel (~10x faster for UI).
     */
    int8_t ch_src[4];
    uint8_t ch_const[4];

    if (kind == PROSPERO_TEXEL_RGBA8 &&
        image_rgba8_select(img, ch_src, ch_const)) {
        uint8_t bpe = img->fmt.bytes;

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
    uint64_t h = 14695981039346656037ULL;
    uint64_t total = 0;
    g_autofree uint8_t *raw = NULL;
    size_t raw_cap = 0;
    uint32_t i;

    if (!img->base || (img->compressed && img->meta) ||
        prospero_surf_image_thick_volume(img)) {
        return false;
    }
    for (i = 0; i < levels; i++) {
        uint32_t level = first + i;
        uint32_t ew, eh;
        uint64_t need;
        ProsperoSurfPlane p;
        MipPlace at;

        if (level >= 32u ||
            !image_level_place(img, level, slice, &p, &need, &ew, &eh, &at)) {
            return false;
        }
        if (need > raw_cap) {
            g_free(raw);
            raw = g_try_malloc(need);
            if (!raw) {
                return false;
            }
            raw_cap = (size_t)need;
        }
        if (need && !prospero_cp_mem_rw(cp, vmid, p.base, raw, need, false)) {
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
