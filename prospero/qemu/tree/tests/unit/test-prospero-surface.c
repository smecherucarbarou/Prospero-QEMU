/*
 * Focused unit tests for Prospero surface plane load/store linear shadow
 * row-skip optimization and write tracking. Built and run by
 * scripts/run-unit-tests.py.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "../../hw/i386/prospero/gpu_surface.c"

#define MOCK_BASE  0x10000000ULL
#define MOCK_SIZE  (512u * 1024u)

static uint8_t mock_ram[MOCK_SIZE];
static uint64_t mock_write_calls;
static uint64_t mock_write_bytes;
static uint64_t mock_read_calls;
static uint64_t mock_equal_calls;

/*
 * Mock write tracker: a last-written epoch per 4 KiB page of mock_ram. Off by
 * default, because most tests poke mock_ram directly.
 */
#define MOCK_PAGES (MOCK_SIZE / 4096u)

static bool mock_tracking;
static uint64_t mock_epoch;
static uint64_t mock_page_epoch[MOCK_PAGES];
static bool mock_page_guest[MOCK_PAGES];   /* vCPU write not yet drained */
/* A vCPU write that lands in the middle of the next host write. */
static bool mock_race_armed;
static uint64_t mock_race_off;
static uint8_t mock_race_value;

static void mock_mark(uint64_t off, uint64_t len, bool guest)
{
    uint64_t page;

    mock_epoch++;
    for (page = off >> 12; page <= (off + len - 1) >> 12; page++) {
        mock_page_epoch[page] = mock_epoch;
        mock_page_guest[page] |= guest;
    }
}

static void mock_guest_write(uint64_t off, uint8_t value)
{
    g_assert_cmpuint(off, <, MOCK_SIZE);
    mock_ram[off] = value;
    mock_mark(off, 1, true);
}

static void mock_tracking_set(bool on)
{
    mock_tracking = on;
    mock_race_armed = false;
    mock_epoch = 1;
    memset(mock_page_epoch, 0, sizeof(mock_page_epoch));
    memset(mock_page_guest, 0, sizeof(mock_page_guest));
}

bool prospero_cp_mem_watch(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint64_t len, ProsperoMemWatch *w, bool *guest)
{
    uint64_t off = va - MOCK_BASE, page, newest = 1;

    w->epoch = 0;
    if (!mock_tracking || !len || va < MOCK_BASE || off + len > MOCK_SIZE) {
        return false;
    }
    for (page = off >> 12; page <= (off + len - 1) >> 12; page++) {
        newest = MAX(newest, mock_page_epoch[page]);
        if (guest) {
            *guest |= mock_page_guest[page];
        }
        /* As the real tracker: any look consumes the vCPU flag. */
        mock_page_guest[page] = false;
    }
    w->map = va * 31u + len;
    w->epoch = newest;
    return true;
}

bool prospero_cp_mem_unchanged(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                               uint64_t len, const ProsperoMemWatch *w)
{
    ProsperoMemWatch now;

    return w->epoch && prospero_cp_mem_watch(cp, vmid, va, len, &now, NULL) &&
           now.map == w->map && now.epoch == w->epoch;
}

/* Bits of the pages written after the watch, counted from va's page. */
int prospero_cp_mem_written(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, const ProsperoMemWatch *w,
                            unsigned long *written)
{
    ProsperoMemWatch now;
    uint64_t first = (va - MOCK_BASE) >> 12, page;

    if (!w->epoch || !prospero_cp_mem_watch(cp, vmid, va, len, &now, NULL) ||
        now.map != w->map) {
        return -1;
    }
    for (page = first; page <= (va - MOCK_BASE + len - 1) >> 12; page++) {
        if (written && mock_page_epoch[page] > w->epoch) {
            set_bit(page - first, written);
        }
    }
    return now.epoch != w->epoch;
}

bool prospero_cp_mem_rw(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                        void *buf, uint32_t len, bool write)
{
    if (addr < MOCK_BASE || addr - MOCK_BASE + len > MOCK_SIZE) {
        return false;
    }
    uint64_t off = addr - MOCK_BASE;
    if (write) {
        memcpy(mock_ram + off, buf, len);
        mock_write_calls++;
        mock_write_bytes += len;
        mock_mark(off, len, false);
        if (mock_race_armed) {
            mock_race_armed = false;
            mock_guest_write(mock_race_off, mock_race_value);
        }
    } else {
        memcpy(buf, mock_ram + off, len);
        mock_read_calls++;
    }
    return true;
}

bool prospero_cp_mem_equal(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           const void *buf, uint64_t len)
{
    mock_equal_calls++;
    if (va < MOCK_BASE || va - MOCK_BASE + len > MOCK_SIZE) {
        return false;
    }
    return !memcmp(mock_ram + (va - MOCK_BASE), buf, len);
}

bool prospero_gpu_prof_on(void)
{
    return false;
}

int64_t prospero_gpu_prof_now(void)
{
    return 0;
}

static void verify_tiled_ram(const uint8_t *ram, const uint8_t *linear,
                             uint32_t w, uint32_t h, uint32_t bpe,
                             uint32_t sw_mode)
{
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = prospero_surf_pixel_offset_pbx(x, y, w, bpe,
                                                          sw_mode, 0);
            const uint8_t *exp = linear + ((size_t)y * w + x) * bpe;
            g_assert_cmpint(memcmp(ram + off, exp, bpe), ==, 0);
        }
    }
}

static void test_surf_plane_store_row_skip(void)
{
    ProsperoSurfPlane p = { 0 };
    const uint32_t w = 256, h = 256, bpe = 4, sw_mode = 27;
    size_t total = (size_t)w * h * bpe;
    g_autofree uint8_t *linear = g_malloc(total);

    for (size_t i = 0; i < total; i++) {
        mock_ram[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    }
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, w, bpe, sw_mode,
                                             &p));
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, NULL, linear));
    g_assert_nonnull(p.linear);
    g_assert_cmpint(memcmp(p.linear, linear, total), ==, 0);
    verify_tiled_ram(mock_ram, linear, w, h, bpe, sw_mode);

    /* Modify only 2 rows -> store must match full tiled RAM bit-for-bit */
    mock_write_calls = 0;
    mock_write_bytes = 0;
    /* Left half of two rows: touches 2 of the 4 64 KiB tiles. perf-max
     * writes a changed tile back whole, so at most half the plane. */
    for (uint32_t x = 0; x < w / 2u; x++) {
        stl_le_p(linear + ((size_t)5 * w + x) * bpe, 0xaa000000u | x);
        stl_le_p(linear + ((size_t)137 * w + x) * bpe, 0xbb000000u | (x * 3u));
    }
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear));
    g_assert_cmpuint(mock_write_calls, >, 0);
    g_assert_cmpuint(mock_write_bytes, <=, total / 2u);
    verify_tiled_ram(mock_ram, linear, w, h, bpe, sw_mode);

    /* Zero-change store -> must perform 0 memory writes */
    mock_write_calls = 0;
    mock_write_bytes = 0;
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear));
    g_assert_cmpuint(mock_write_calls, ==, 0);
    verify_tiled_ram(mock_ram, linear, w, h, bpe, sw_mode);

    /* Re-modify a previously dirty row (137) plus rows 0 and 255 */
    for (uint32_t x = 0; x < w; x++) {
        stl_le_p(linear + ((size_t)0 * w + x) * bpe, 0xcc000000u | x);
        stl_le_p(linear + ((size_t)137 * w + x) * bpe, 0xdd000000u | x);
        stl_le_p(linear + ((size_t)255 * w + x) * bpe, 0xee000000u | x);
    }
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear));
    verify_tiled_ram(mock_ram, linear, w, h, bpe, sw_mode);

    prospero_surf_plane_free(&p);
    g_assert_null(p.linear);

    /* Exercise non-4-byte (bpe=2) path on 128x128 tiled surface */
    const uint32_t w2 = 128, h2 = 128, bpe2 = 2;
    size_t total2 = (size_t)w2 * h2 * bpe2;
    g_autofree uint8_t *linear2 = g_malloc(total2);
    for (size_t i = 0; i < total2; i++) {
        mock_ram[i] = (uint8_t)((i * 19u + 7u) & 0xffu);
    }
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w2, h2, w2, bpe2,
                                             sw_mode, &p));
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, NULL, linear2));
    g_assert_nonnull(p.linear);
    for (uint32_t x = 0; x < w2; x++) {
        stw_le_p(linear2 + ((size_t)42 * w2 + x) * bpe2,
                 (uint16_t)(0x5500u | x));
    }
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear2));
    verify_tiled_ram(mock_ram, linear2, w2, h2, bpe2, sw_mode);
    prospero_surf_plane_free(&p);
    g_assert_null(p.linear);
}

static void check_image_read_matches_ref(const ProsperoImage *img)
{
    uint32_t w = img->width, h = img->height;
    g_autofree uint8_t *got = g_malloc0((size_t)w * h * 4u);
    g_autofree uint8_t *ref = g_malloc0((size_t)w * h * 4u);

    g_assert_true(prospero_surf_image_read_level(NULL, 0, img, 0, 0,
                                                 PROSPERO_TEXEL_RGBA8, got));
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v[4];
            g_assert_true(prospero_surf_image_load(NULL, 0, img, x, y, 0, 0, v));
            store_texel(PROSPERO_TEXEL_RGBA8, v, ref, (size_t)y * w + x);
        }
    }
    g_assert_cmpint(memcmp(got, ref, (size_t)w * h * 4u), ==, 0);
}

static void test_image_fast_u8_and_raw_hash(void)
{
    ProsperoImage img = { 0 };
    uint64_t h1 = 0, l1 = 0, h2 = 0, l2 = 0, h3 = 0, l3 = 0;

    for (size_t i = 0; i < 65536; i++) {
        mock_ram[i] = (uint8_t)((i * 53u + 11u) & 0xffu);
    }

    img.base = MOCK_BASE;
    img.width = 64;
    img.height = 64;
    img.pitch = 64;
    img.depth = 1;
    img.levels = 1;
    img.type = 9;
    img.sw_mode = 9; /* SW_64KB_S */
    img.fmt.bytes = 4;
    img.fmt.ncomp = 4;
    img.fmt.bits[0] = img.fmt.bits[1] = img.fmt.bits[2] = img.fmt.bits[3] = 8;
    img.fmt.num = RDNA_NUM_UNORM;

    /* 1. RGBA8 identity */
    img.dst_sel[0] = 4; img.dst_sel[1] = 5; img.dst_sel[2] = 6; img.dst_sel[3] = 7;
    check_image_read_matches_ref(&img);

    /* 2. BGRA8 with constant alpha=1 */
    img.dst_sel[0] = 6; img.dst_sel[1] = 5; img.dst_sel[2] = 4; img.dst_sel[3] = 1;
    check_image_read_matches_ref(&img);

    /* 3. R8 glyph atlas with absent channels (ch1->0, ch3->255) */
    img.fmt.bytes = 1;
    img.fmt.ncomp = 1;
    img.fmt.bits[0] = 8; img.fmt.bits[1] = img.fmt.bits[2] = img.fmt.bits[3] = 0;
    img.dst_sel[0] = 4; img.dst_sel[1] = 5; img.dst_sel[2] = 0; img.dst_sel[3] = 7;
    check_image_read_matches_ref(&img);

    /* 4. Content hash detects single-byte mutation */
    g_assert_true(prospero_surf_image_raw_hash(NULL, 0, &img, 0, 1, 0, &h1, &l1));
    g_assert_true(prospero_surf_image_raw_hash(NULL, 0, &img, 0, 1, 0, &h2, &l2));
    g_assert_cmpuint(h1, ==, h2);
    g_assert_cmpuint(l1, ==, l2);
    g_assert_cmpuint(l1, >, 0);

    mock_ram[1234] ^= 0x01u;
    g_assert_true(prospero_surf_image_raw_hash(NULL, 0, &img, 0, 1, 0, &h3, &l3));
    g_assert_cmpuint(h3, !=, h1);
}

/* perf-max: raw (native host format) texel read equals per-pixel offsets. */
static void check_raw_read(uint32_t w, uint32_t h, uint32_t bpe,
                           uint32_t sw_mode)
{
    ProsperoImage img = { 0 };
    g_autofree uint8_t *got = g_malloc0((size_t)w * h * bpe);

    for (size_t i = 0; i < MOCK_SIZE; i++) {
        mock_ram[i] = (uint8_t)((i * 29u + 5u) & 0xffu);
    }
    img.base = MOCK_BASE;
    img.width = w;
    img.height = h;
    img.pitch = w;
    img.depth = 1;
    img.levels = 1;
    img.type = 9;
    img.sw_mode = sw_mode;
    img.fmt.bytes = bpe;
    img.fmt.ncomp = 4;
    img.fmt.num = RDNA_NUM_FLOAT;
    g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                                 PROSPERO_TEXEL_BLOCKS, got));
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = prospero_surf_pixel_offset_pbx(x, y, w, bpe,
                                                          sw_mode, 0);
            const uint8_t *g = got + ((size_t)y * w + x) * bpe;
            if (off + bpe <= MOCK_SIZE) {
                g_assert_cmpint(memcmp(g, mock_ram + off, bpe), ==, 0);
            }
        }
    }
}

static void test_image_raw_blocks(void)
{
    check_raw_read(100, 70, 4, 27);
    check_raw_read(130, 50, 8, 9);
    check_raw_read(37, 29, 16, 27);
    check_raw_read(64, 64, 4, 0);
}

/* perf-max: in-place validation of a parked DCC plane against guest memory. */
static void test_plane_guest_same_dcc(void)
{
    const uint32_t w = 256, h = 256, bpe = 4;
    CpColorTarget rt = { 0 };
    ProsperoSurfPlane p = { 0 }, f;
    g_autofree uint8_t *linear = g_malloc((size_t)w * h * bpe);
    uint64_t k5, k7;
    uint8_t *keys;

    for (size_t i = 0; i < MOCK_SIZE; i++) {
        mock_ram[i] = (uint8_t)((i * 41u + 3u) & 0xffu);
    }
    rt.base = MOCK_BASE;
    rt.info = (10u << 2) | BIT(28);             /* 8_8_8_8 UNORM, DCC on */
    rt.attrib2 = ((w - 1u) << 14) | (h - 1u);
    rt.attrib3 = 27u << 14;
    rt.dcc_base = MOCK_BASE + 0x40000u;
    keys = mock_ram + 0x40000u;
    memset(keys, PS_DCC_UNCOMPRESSED, (w * h * bpe) >> 8);
    k5 = prospero_surf_dcc_offset(5u << 8, 0, false);
    k7 = prospero_surf_dcc_offset(7u << 8, 0, false);
    keys[k5] = PS_DCC_CLEAR_0000;

    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, w, bpe, 27, &p));
    p.dcc_base = rt.dcc_base;
    g_assert_true(prospero_surf_plane_fetch(NULL, 0, &p, &rt));
    prospero_surf_plane_detile(&p, linear);
    f = p;
    f.tiled = f.linear = f.keys = NULL;

    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    /* raw bytes under a fast-cleared block are not part of the image */
    mock_ram[(5u << 8) + 9u] ^= 0x5au;
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    /* an uncompressed block changed */
    mock_ram[(7u << 8) + 1u] ^= 0x01u;
    g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_ram[(7u << 8) + 1u] ^= 0x01u;
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    /* a key changed */
    keys[k7] = PS_DCC_CLEAR_1111;
    g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    keys[k7] = PS_DCC_UNCOMPRESSED;
    /* last byte of the plane */
    mock_ram[w * h * bpe - 1u] ^= 0x80u;
    g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_ram[w * h * bpe - 1u] ^= 0x80u;
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    prospero_surf_plane_free(&p);
}

/*
 * perf-max: the tile-major walkers must produce exactly the offsets of
 * prospero_surf_pixel_offset_pbx() for partial edge tiles, pitch > width,
 * every element size and pipe/bank XOR, and the store must only touch the
 * pixels that changed.
 */
static void check_tile_major(uint32_t w, uint32_t h, uint32_t pitch,
                             uint32_t bpe, uint32_t sw, uint32_t pbx)
{
    ProsperoSurfPlane p = { 0 };
    size_t total = (size_t)w * h * bpe;
    g_autofree uint8_t *lin = g_malloc(total);
    g_autofree uint8_t *ref = NULL;
    uint32_t x, y, seed = w * 31u + h * 7u + bpe + sw * 13u + pbx;

    for (size_t i = 0; i < MOCK_SIZE; i++) {
        seed = seed * 1103515245u + 12345u;
        mock_ram[i] = (uint8_t)(seed >> 16);
    }
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, pitch, bpe, sw,
                                             &p));
    g_assert_cmpuint(p.size, <=, MOCK_SIZE);
    p.pbx = pbx;
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, NULL, lin));
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint64_t off = prospero_surf_pixel_offset_pbx(x, y, pitch, bpe,
                                                          sw, pbx);
            g_assert_cmpint(memcmp(lin + ((size_t)y * w + x) * bpe,
                                   mock_ram + off, bpe), ==, 0);
        }
    }
    /* Change a scattered subset of pixels, then store. */
    ref = g_memdup2(mock_ram, MOCK_SIZE);
    for (y = 0; y < h; y += 3) {
        for (x = y % 5; x < w; x += 7) {
            uint8_t *px = lin + ((size_t)y * w + x) * bpe;
            uint64_t off = prospero_surf_pixel_offset_pbx(x, y, pitch, bpe,
                                                          sw, pbx);
            for (uint32_t b = 0; b < bpe; b++) {
                px[b] ^= (uint8_t)(0x5a + b);
            }
            memcpy(ref + off, px, bpe);
        }
    }
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, lin));
    g_assert_cmpint(memcmp(mock_ram, ref, MOCK_SIZE), ==, 0);
    /* Unchanged store writes nothing. */
    mock_write_calls = 0;
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, lin));
    g_assert_cmpuint(mock_write_calls, ==, 0);
    prospero_surf_plane_free(&p);
}

static void test_surf_tile_major(void)
{
    check_tile_major(300, 200, 300, 4, 27, 0);   /* 64KB_R_X, edge tiles */
    check_tile_major(300, 200, 320, 4, 27, 5);   /* pitch > width, pbx */
    check_tile_major(200, 100, 200, 8, 27, 3);
    check_tile_major(300, 70, 300, 1, 27, 1);
    check_tile_major(130, 40, 130, 2, 5, 0);     /* 4KB */
    check_tile_major(70, 33, 72, 16, 9, 0);      /* 64KB_S, 16-byte texels */
    check_tile_major(37, 29, 37, 4, 1, 0);       /* 256B */
    check_tile_major(100, 50, 128, 4, 0, 0);     /* linear */
}

/*
 * perf-max: a store from GPU-tiled pixels (rt_tile_store.comp, emulated
 * here; bytes outside the image are garbage) must leave guest memory exactly
 * as the CPU store does, and write nothing when nothing changed.
 */
static void check_store_tiled(uint32_t w, uint32_t h, uint32_t pitch,
                              uint32_t bpe, uint32_t sw, uint32_t pbx)
{
    ProsperoSurfPlane p = { 0 }, q = { 0 };
    g_auto(ProsperoSurfWalkInfo) wi = { 0 };
    size_t total = (size_t)w * h * bpe;
    g_autofree uint8_t *lin = g_malloc(total);
    g_autofree uint8_t *start = NULL, *ref = NULL, *tiled = NULL;
    g_autofree uint8_t *scratch = g_malloc0(total);
    uint32_t x, y, seed = w * 17u + h + bpe * 3u + pbx;

    for (size_t i = 0; i < MOCK_SIZE; i++) {
        seed = seed * 1103515245u + 12345u;
        mock_ram[i] = (uint8_t)(seed >> 16);
    }
    start = g_memdup2(mock_ram, MOCK_SIZE);
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, pitch, bpe, sw,
                                             &p));
    p.pbx = pbx;
    q = p;
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, NULL, lin));
    for (y = 0; y < h; y += 2) {
        for (x = y % 3; x < w; x += 5) {
            uint8_t *px = lin + ((size_t)y * w + x) * bpe;
            for (uint32_t b = 0; b < bpe; b++) {
                px[b] ^= (uint8_t)(0x33 + b);
            }
        }
    }
    /* Reference: the CPU store. */
    g_assert_true(prospero_surf_plane_load(NULL, 0, &q, NULL, scratch));
    g_assert_true(prospero_surf_plane_store(NULL, 0, &q, lin));
    ref = g_memdup2(mock_ram, MOCK_SIZE);
    prospero_surf_plane_free(&q);
    memcpy(mock_ram, start, MOCK_SIZE);

    /* The shader: garbage everywhere, then each pixel at its offset. */
    g_assert_true(prospero_surf_plane_walk_info(&p, &wi));
    tiled = g_malloc(ROUND_UP(p.size, 4u));
    memset(tiled, 0xc7, ROUND_UP(p.size, 4u));
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint64_t off = ((uint64_t)(y >> wi.th_shift) * wi.tpr +
                            (x >> wi.tw_shift)) * wi.tb +
                           wi.tab[(y & wi.th_mask) * wi.tw + (x & wi.tw_mask)];
            if (off + bpe <= p.size) {
                memcpy(tiled + off, lin + ((size_t)y * w + x) * bpe, bpe);
            }
        }
    }
    g_assert_true(prospero_surf_plane_store_tiled(NULL, 0, &p, tiled));
    g_assert_cmpint(memcmp(mock_ram, ref, MOCK_SIZE), ==, 0);
    mock_write_calls = 0;
    g_assert_true(prospero_surf_plane_store_tiled(NULL, 0, &p, tiled));
    g_assert_cmpuint(mock_write_calls, ==, 0);
    prospero_surf_plane_free(&p);
}

static void test_surf_store_tiled(void)
{
    check_store_tiled(300, 200, 300, 4, 27, 0);  /* full and edge tiles */
    check_store_tiled(300, 200, 320, 4, 27, 5);  /* pitch > width, pbx */
    check_store_tiled(200, 100, 200, 8, 27, 3);
    check_store_tiled(70, 33, 72, 16, 9, 0);     /* 64KB_S, 16-byte texels */
}

/* --- perf-max: write tracking -------------------------------------------- */

#define TRK_W      256u
#define TRK_H      256u
#define TRK_SIZE   (TRK_W * TRK_H * 4u)
#define TRK_KEYS   0x40000u                     /* offset of the DCC keys */

typedef struct TrackedPlane {
    ProsperoSurfPlane p;
    CpColorTarget rt;
    const CpColorTarget *rtp;                   /* NULL: no DCC */
    uint8_t *linear;
} TrackedPlane;

/* Load a 256x256 RGBA8 64KB_R_X plane, optionally with uncompressed DCC. */
static void tracked_load(TrackedPlane *t, bool dcc, bool tracking)
{
    memset(t, 0, sizeof(*t));
    mock_tracking_set(tracking);
    for (size_t i = 0; i < MOCK_SIZE; i++) {
        mock_ram[i] = (uint8_t)((i * 43u + 9u) & 0xffu);
    }
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, TRK_W, TRK_H, TRK_W,
                                             4, 27, &t->p));
    g_assert_cmpuint(t->p.size, ==, TRK_SIZE);
    if (dcc) {
        t->rt.base = MOCK_BASE;
        t->rt.info = (10u << 2) | BIT(28);      /* 8_8_8_8 UNORM, DCC on */
        t->rt.attrib2 = ((TRK_W - 1u) << 14) | (TRK_H - 1u);
        t->rt.attrib3 = 27u << 14;
        t->rt.dcc_base = MOCK_BASE + TRK_KEYS;
        t->rtp = &t->rt;
        t->p.dcc_base = t->rt.dcc_base;
        memset(mock_ram + TRK_KEYS, PS_DCC_UNCOMPRESSED, TRK_SIZE >> 8);
    }
    t->linear = g_malloc(TRK_SIZE);
    g_assert_true(prospero_surf_plane_load(NULL, 0, &t->p, t->rtp,
                                           t->linear));
}

static void tracked_free(TrackedPlane *t)
{
    prospero_surf_plane_free(&t->p);
    g_free(t->linear);
    mock_tracking_set(false);
}

/*
 * guest_same against a freshly described plane. Returns the answer and
 * whether guest memory had to be looked at; `adopt` keeps the fresh watch
 * with the cached bytes, as the render target cache does.
 */
static bool tracked_same(TrackedPlane *t, bool *compared, bool adopt)
{
    ProsperoSurfPlane f = t->p;
    bool same;

    f.tiled = f.linear = f.keys = NULL;
    f.nkeys = 0;
    memset(&f.watch, 0, sizeof(f.watch));
    memset(&f.key_watch, 0, sizeof(f.key_watch));
    mock_equal_calls = 0;
    mock_read_calls = 0;
    same = prospero_surf_plane_guest_same(NULL, 0, &t->p, &f, t->rtp);
    *compared = mock_equal_calls || mock_read_calls;
    if (same && adopt) {
        t->p.watch = f.watch;
        t->p.key_watch = f.key_watch;
    }
    return same;
}

static void assert_same_unread(TrackedPlane *t)
{
    bool compared;

    g_assert_true(tracked_same(t, &compared, false));
    g_assert_false(compared);
    g_assert_cmpuint(mock_equal_calls, ==, 0);
}

static void assert_same_compared(TrackedPlane *t)
{
    bool compared;

    g_assert_true(tracked_same(t, &compared, true));
    g_assert_true(compared);
}

static void assert_differs(TrackedPlane *t)
{
    bool compared;

    g_assert_false(tracked_same(t, &compared, false));
}

/* A guest write to `off` of a tracked range, changed and then restored. */
static void check_guest_write(TrackedPlane *t, uint64_t off)
{
    uint8_t old = mock_ram[off];

    mock_guest_write(off, old ^ 0x01u);
    assert_differs(t);
    /* Still different when asked again: nothing was adopted. */
    assert_differs(t);
    /* Same bytes again: decided by comparison, then by tracking. */
    mock_guest_write(off, old);
    assert_same_compared(t);
    assert_same_unread(t);
    /* A write that does not change the byte. */
    mock_guest_write(off, old);
    assert_same_compared(t);
    assert_same_unread(t);
}

static void test_track_plane(void)
{
    TrackedPlane t;

    tracked_load(&t, false, true);
    g_assert_cmpuint(t.p.watch.epoch, !=, 0);
    assert_same_unread(&t);
    check_guest_write(&t, 0);
    check_guest_write(&t, 0x12345);
    check_guest_write(&t, TRK_SIZE - 1u);
    /* Writes outside the plane do not matter. */
    mock_guest_write(TRK_SIZE, 0x77);
    assert_same_unread(&t);
    tracked_free(&t);
}

static void test_track_dcc_keys(void)
{
    TrackedPlane t;
    uint64_t k7 = prospero_surf_dcc_offset(7u << 8, 0, false);

    tracked_load(&t, true, true);
    g_assert_cmpuint(t.p.key_watch.epoch, !=, 0);
    assert_same_unread(&t);
    check_guest_write(&t, TRK_KEYS + k7);
    check_guest_write(&t, TRK_KEYS + (TRK_SIZE >> 8) - 1u);
    check_guest_write(&t, 0x2345);              /* plane bytes, DCC on */
    tracked_free(&t);
}

static void track_store(bool dcc, bool tiled_store)
{
    TrackedPlane t;
    uint64_t off = prospero_surf_pixel_offset_pbx(3, 5, TRK_W, 4, 27, 0);
    uint64_t k = prospero_surf_dcc_offset(off & ~255ULL, 0, false);

    tracked_load(&t, dcc, true);
    if (dcc) {
        /* A fast-cleared block, so that the store also writes its key. */
        mock_guest_write(TRK_KEYS + k, PS_DCC_CLEAR_0000);
        g_assert_true(prospero_surf_plane_load(NULL, 0, &t.p, t.rtp,
                                               t.linear));
    }
    mock_write_calls = 0;
    if (tiled_store) {
        g_autofree uint8_t *tiled = g_memdup2(t.p.tiled, t.p.size);

        tiled[off] ^= 0x5au;
        g_assert_true(prospero_surf_plane_store_tiled(NULL, 0, &t.p, tiled));
    } else {
        t.linear[((size_t)5 * TRK_W + 3) * 4] ^= 0x5au;
        g_assert_true(prospero_surf_plane_store(NULL, 0, &t.p, t.linear));
    }
    g_assert_cmpuint(mock_write_calls, >, 0);
    if (dcc) {
        g_assert_cmpuint(mock_ram[TRK_KEYS + k], ==, PS_DCC_UNCOMPRESSED);
    }
    assert_same_unread(&t);
    check_guest_write(&t, off);
    tracked_free(&t);
}

static void test_track_store(void)
{
    track_store(false, false);
    track_store(false, true);
    track_store(true, false);
    track_store(true, true);
}

/*
 * A vCPU write to a block the store does not touch, before the store or while
 * it runs, must never be reported as unchanged afterwards.
 */
static void track_store_race(bool dcc, bool tiled_store, bool during,
                             bool in_keys)
{
    TrackedPlane t;
    uint64_t mine = prospero_surf_pixel_offset_pbx(3, 5, TRK_W, 4, 27, 0);
    uint64_t other = prospero_surf_pixel_offset_pbx(200, 200, TRK_W, 4, 27, 0);
    uint8_t value;

    g_assert_cmpuint(mine >> 16, !=, other >> 16);
    if (in_keys) {
        other = TRK_KEYS + prospero_surf_dcc_offset(other & ~255ULL, 0, false);
    }
    tracked_load(&t, dcc, true);
    value = in_keys ? PS_DCC_CLEAR_1111 : mock_ram[other] ^ 0x01u;
    if (during) {
        mock_race_armed = true;
        mock_race_off = other;
        mock_race_value = value;
    } else {
        mock_guest_write(other, value);
    }
    if (tiled_store) {
        g_autofree uint8_t *tiled = g_memdup2(t.p.tiled, t.p.size);

        tiled[mine] ^= 0x5au;
        g_assert_true(prospero_surf_plane_store_tiled(NULL, 0, &t.p, tiled));
    } else {
        t.linear[((size_t)5 * TRK_W + 3) * 4] ^= 0x5au;
        g_assert_true(prospero_surf_plane_store(NULL, 0, &t.p, t.linear));
    }
    g_assert_false(mock_race_armed);
    g_assert_cmpuint(mock_ram[other], ==, value);
    assert_differs(&t);
    tracked_free(&t);
}

static void test_track_store_race(void)
{
    for (int tiled_store = 0; tiled_store < 2; tiled_store++) {
        for (int during = 0; during < 2; during++) {
            track_store_race(false, tiled_store, during, false);
            track_store_race(true, tiled_store, during, false);
            track_store_race(true, tiled_store, during, true);
        }
    }
}

/*
 * A store with `skip` set, as for a render target whose pages the guest wrote
 * while its contents were still on the host GPU: those pages (and, with DCC,
 * the keys of their blocks) stay as the guest left them.
 */
static void track_store_skip(bool dcc, bool tiled_store)
{
    TrackedPlane t;
    uint64_t kept = prospero_surf_pixel_offset_pbx(3, 5, TRK_W, 4, 27, 0);
    uint64_t stored = prospero_surf_pixel_offset_pbx(200, 200, TRK_W, 4, 27, 0);
    uint64_t k = prospero_surf_dcc_offset(kept & ~255ULL, 0, false);
    uint64_t kept_page = kept & ~4095ULL;
    g_autofree unsigned long *map = bitmap_new((TRK_SIZE >> 12) + 2);
    g_autofree uint8_t *before = NULL;
    uint8_t mine;

    g_assert_cmpuint(kept >> 16, !=, stored >> 16);
    tracked_load(&t, dcc, true);
    if (dcc) {
        mock_guest_write(TRK_KEYS + k, PS_DCC_CLEAR_0000);
        g_assert_true(prospero_surf_plane_load(NULL, 0, &t.p, t.rtp,
                                               t.linear));
    }
    g_assert_cmpint(prospero_cp_mem_written(NULL, 0, t.p.base, t.p.size,
                                            &t.p.watch, map), ==, 0);
    mock_guest_write(kept_page + 1, mock_ram[kept_page + 1] ^ 0x01u);
    g_assert_cmpint(prospero_cp_mem_written(NULL, 0, t.p.base, t.p.size,
                                            &t.p.watch, map), ==, 1);
    g_assert_cmpuint(find_first_bit(map, TRK_SIZE >> 12), ==, kept >> 12);
    g_assert_cmpuint(bitmap_count_one(map, TRK_SIZE >> 12), ==, 1);
    before = g_memdup2(mock_ram, MOCK_SIZE);
    t.p.skip = map;
    mine = mock_ram[stored] ^ 0x5au;
    if (tiled_store) {
        g_autofree uint8_t *tiled = g_memdup2(t.p.tiled, t.p.size);

        tiled[kept] ^= 0x5au;
        tiled[stored] ^= 0x5au;
        mine = tiled[stored];
        g_assert_true(prospero_surf_plane_store_tiled(NULL, 0, &t.p, tiled));
    } else {
        t.linear[((size_t)5 * TRK_W + 3) * 4] ^= 0x5au;
        t.linear[((size_t)200 * TRK_W + 200) * 4] ^= 0x5au;
        mine = t.linear[((size_t)200 * TRK_W + 200) * 4];
        g_assert_true(prospero_surf_plane_store(NULL, 0, &t.p, t.linear));
    }
    t.p.skip = NULL;
    g_assert_cmpint(memcmp(mock_ram + kept_page, before + kept_page, 4096),
                    ==, 0);
    g_assert_cmpuint(mock_ram[stored], ==, mine);
    if (dcc) {
        g_assert_cmpuint(mock_ram[TRK_KEYS + k], ==, PS_DCC_CLEAR_0000);
    }
    assert_differs(&t);
    tracked_free(&t);
}

/* The skip bits count from the page of a base that is not page aligned. */
static void track_store_skip_unaligned(void)
{
    const uint32_t w = 64, h = 64, size = w * h * 4u, off = 256;
    ProsperoSurfPlane p = { 0 };
    g_autofree uint8_t *linear = g_malloc(size);
    g_autofree uint8_t *want = g_malloc(size);
    g_autofree unsigned long *map = bitmap_new(8);
    uint32_t i;

    mock_tracking_set(true);
    memset(mock_ram, 0x11, MOCK_SIZE);
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE + off, w, h, w, 4, 0,
                                             &p));
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, NULL, linear));
    set_bit(1, map);
    p.skip = map;
    memset(linear, 0x22, size);
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear));
    for (i = 0; i < size; i++) {
        want[i] = (off + i) >> 12 == 1 ? 0x11 : 0x22;
    }
    g_assert_cmpint(memcmp(mock_ram + off, want, size), ==, 0);
    prospero_surf_plane_free(&p);
    mock_tracking_set(false);
}

static void test_track_store_skip(void)
{
    track_store_skip(false, false);
    track_store_skip(false, true);
    track_store_skip(true, false);
    track_store_skip(true, true);
    track_store_skip_unaligned();
}

static void track_unavailable(bool dcc)
{
    TrackedPlane t;

    tracked_load(&t, dcc, false);
    g_assert_cmpuint(t.p.watch.epoch, ==, 0);
    assert_same_compared(&t);
    assert_same_compared(&t);
    mock_ram[0x2345] ^= 0x01u;
    assert_differs(&t);
    mock_ram[0x2345] ^= 0x01u;
    t.linear[0] ^= 0x5au;
    g_assert_true(prospero_surf_plane_store(NULL, 0, &t.p, t.linear));
    g_assert_cmpuint(t.p.watch.epoch, ==, 0);
    assert_same_compared(&t);
    tracked_free(&t);
}

static void test_track_unavailable(void)
{
    track_unavailable(false);
    track_unavailable(true);
}

/* More tables than the cache holds: right offsets, and a held one survives. */
static void test_walk_cache_evict(void)
{
    g_auto(ProsperoSurfWalkInfo) held = { 0 };
    g_autofree uint32_t *copy = NULL;
    ProsperoSurfPlane p = { 0 };
    size_t bytes;
    uint32_t i;

    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, 128, 128, 128, 4, 27,
                                             &p));
    p.pbx = 0;
    g_assert_true(prospero_surf_plane_walk_info(&p, &held));
    bytes = (size_t)held.tw * held.th * sizeof(*held.tab);
    copy = g_memdup2(held.tab, bytes);
    for (i = 1; i <= 2u * PLANE_WALK_CACHE_SIZE; i++) {
        g_auto(ProsperoSurfWalkInfo) wi = { 0 };
        uint32_t x = (i * 37u) & 127u, y = (i * 91u) & 127u;

        p.pbx = i;
        g_assert_true(prospero_surf_plane_walk_info(&p, &wi));
        g_assert_cmpuint(wi.tab[y * wi.tw + x], ==,
                         prospero_surf_pixel_offset_pbx(x, y, p.pitch, 4, 27,
                                                        i));
    }
    for (i = 0; i < PLANE_WALK_CACHE_SIZE; i++) {
        g_assert_true(g_pw_cache[i].tab != held.tab);
    }
    g_assert_cmpint(memcmp(held.tab, copy, bytes), ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/surface/store_tiled",
                    test_surf_store_tiled);
    g_test_add_func("/prospero/surface/walk_cache_evict",
                    test_walk_cache_evict);
    g_test_add_func("/prospero/surface/tile_major_walk",
                    test_surf_tile_major);
    g_test_add_func("/prospero/surface/plane_store_row_skip",
                    test_surf_plane_store_row_skip);
    g_test_add_func("/prospero/surface/image_fast_u8_and_raw_hash",
                    test_image_fast_u8_and_raw_hash);
    g_test_add_func("/prospero/surface/image_raw_blocks",
                    test_image_raw_blocks);
    g_test_add_func("/prospero/surface/plane_guest_same_dcc",
                    test_plane_guest_same_dcc);
    g_test_add_func("/prospero/surface/track_plane", test_track_plane);
    g_test_add_func("/prospero/surface/track_dcc_keys", test_track_dcc_keys);
    g_test_add_func("/prospero/surface/track_store", test_track_store);
    g_test_add_func("/prospero/surface/track_store_race",
                    test_track_store_race);
    g_test_add_func("/prospero/surface/track_store_skip",
                    test_track_store_skip);
    g_test_add_func("/prospero/surface/track_unavailable",
                    test_track_unavailable);
    return g_test_run();
}
