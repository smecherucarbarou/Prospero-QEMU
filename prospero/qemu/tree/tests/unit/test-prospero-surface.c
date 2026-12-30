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
#define MOCK_SIZE  (8u * 1024u * 1024u)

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

/* No host GPU writes to this memory. */
bool prospero_cp_mem_arrived(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                             uint64_t len, bool wait)
{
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

GpuFrameSpan gpu_frame_begin(const char *kind, uint64_t owner, uint64_t a,
                             uint64_t b, uint64_t c, uint64_t d)
{
    return (GpuFrameSpan) { 0 };
}

void gpu_frame_end(GpuFrameSpan *span)
{
}

void gpu_frame_mark(const char *kind, uint64_t a, uint64_t b, uint64_t c,
                    uint64_t d)
{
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

/* Synthetic 960x1080 2D image with eight mips and format 36. */
static const uint32_t mip_tsharp[8] = {
    MOCK_BASE >> 8, (36u << 20) | (3u << 30),
    (1079u << 14) | (959u >> 2),
    (9u << 28) | (27u << 20) | 0x3ac,
    0, 7u << 4, 0, 0,
};

static void test_cb_mip_views(void)
{
    CpColorTarget cb = {
        .base = MOCK_BASE, .attrib2 = (2u << 28) | (255u << 14) | 255u,
        .attrib3 = 27u << 14, .info = PS_FMT_8_8_8_8 << 2,
    };
    uint32_t pixel[4] = { 0x3f800000, 0, 0, 0x3f800000 }, swap;
    ProsperoSurfPlane p;
    RdnaFormat fmt;

    g_assert_true(prospero_surf_cb_plane(&cb, 256, 256, &p, &fmt, &swap));
    g_assert_cmphex(p.base, ==, MOCK_BASE + 0x20000);
    cb.view = 1u << 26;
    g_assert_true(prospero_surf_cb_plane(&cb, 128, 128, &p, &fmt, &swap));
    g_assert_cmphex(p.base, ==, MOCK_BASE + 0x10000);
    cb.view = 2u << 26;
    /* The first level of the tail starts at (64, 0) of the first tile. */
    mock_ram[0] = mock_ram[0x10000] = 0x55;
    g_assert_true(prospero_surf_cb_plane(&cb, 64, 64, &p, &fmt, &swap));
    g_assert_cmphex(p.base, ==, MOCK_BASE);
    g_assert_cmphex(p.pbx, ==, 0x8400);
    g_assert_cmphex(p.size, ==, 0x10000);
    g_assert_true(prospero_surf_write_pixel(NULL, 0, &cb, 0, 0, pixel, 15));
    g_assert_cmphex((uint32_t)ldl_le_p(mock_ram + 0x8400), ==, 0xff0000ff);
    g_assert_cmphex(mock_ram[0], ==, 0x55);
    g_assert_cmphex(mock_ram[0x10000], ==, 0x55);
    /* Not a level of this surface */
    cb.view = 3u << 26;
    g_assert_false(prospero_surf_cb_plane(&cb, 32, 32, &p, &fmt, &swap));
}

static void test_image_view_range(void)
{
    uint32_t t[8];
    ProsperoImage read, store;
    uint64_t base, span, start, size, dst, len;

    memcpy(t, mip_tsharp, sizeof(t));
    g_assert_true(prospero_surf_parse_image(t, &read));
    t[3] = 0x91b113ac;
    g_assert_true(prospero_surf_parse_image(t, &store));
    g_assert_cmpuint(read.width, ==, 960);
    g_assert_cmpuint(read.height, ==, 1080);
    g_assert_cmpuint(read.levels, ==, 8);
    g_assert_cmpuint(read.base, ==, store.base);
    g_assert_true(prospero_surf_store_level(&store));
    prospero_surf_image_range(&store, &dst, &len);
    prospero_surf_image_range(&read, &base, &span);

    /* Smallest first: one tail tile, then 1x2, 2x3, 4x5 and 8x9. */
    g_assert_cmphex(base, ==, MOCK_BASE);
    g_assert_cmpuint(span, ==, 101 * 65536);
    g_assert_cmphex(dst, ==, base + 9 * 65536);
    g_assert_cmpuint(len, ==, 20 * 65536);
    g_assert_true(prospero_surf_image_view_range(&read, &start, &size));
    g_assert_cmphex(start, ==, dst + len);
    g_assert_cmphex(start + size, ==, base + span);
    g_assert_cmpuint(read.levels, ==, 8);

    /* A read of mip 1 still overlaps the entire normalized write. */
    read.base_level = read.last_level = 1;
    g_assert_true(prospero_surf_image_view_range(&read, &start, &size));
    g_assert_cmphex(start, ==, dst);
    g_assert_cmpuint(size, ==, len);
    read.base_level = 0;
    g_assert_false(prospero_surf_image_view_range(&read, &start, &size));
}

static void test_image_view_upload(void)
{
    uint32_t t[8];
    ProsperoImage img;
    uint64_t start, size;

    memcpy(t, mip_tsharp, sizeof(t));
    t[0] = (MOCK_BASE >> 8) | 0x5au;
    g_assert_true(prospero_surf_parse_image(t, &img));
    g_assert_cmphex(img.pipe_bank_xor, ==, 0x5a);
    for (uint32_t mip = 0; mip < 4; mip++) {
        g_auto(ProsperoSurfWalkInfo) walk = { 0 };
        ProsperoSurfLevel lv;

        img.base_level = img.last_level = mip;
        g_assert_true(prospero_surf_image_view_range(&img, &start, &size));
        g_assert_true(prospero_surf_image_level_tiled(&img, mip, 0,
                          PROSPERO_TEXEL_BLOCKS, &lv, &walk));
        g_assert_cmphex(lv.addr, ==, start);
        g_assert_cmpuint(lv.bytes, ==, size);
    }

    /* Mip 3 fits the test RAM. Check the CPU upload at both edges. */
    g_autofree uint8_t *raw = g_malloc(120 * 135 * 4);
    g_assert_cmphex(start, ==, MOCK_BASE + 65536);
    g_assert_cmpuint(size, ==, 2 * 65536);
    memset(mock_ram, 0, MOCK_SIZE);
    mock_ram[image_addr(&img, 0, 0, 0, 3) - MOCK_BASE] = 0x12;
    mock_ram[image_addr(&img, 119, 134, 0, 3) - MOCK_BASE] = 0x34;
    g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 3, 0,
                                                 PROSPERO_TEXEL_BLOCKS, raw));
    g_assert_cmphex(raw[0], ==, 0x12);
    g_assert_cmphex(raw[(120 * 135 - 1) * 4], ==, 0x34);
}

static void test_image_view_fallback(void)
{
    ProsperoImage img;
    uint64_t start, size;

    g_assert_true(prospero_surf_parse_image(mip_tsharp, &img));
    /* Rows longer than the image remain unsupported for tail stores. */
    img.pitch = 1024;
    img.width = 944;
    for (uint32_t mip = 4; mip < img.levels; mip++) {
        img.base_level = img.last_level = mip;
        g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
        g_assert_false(prospero_surf_store_level(&img));
    }
    g_assert_true(prospero_surf_parse_image(mip_tsharp, &img));
    img.compressed = true;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.compressed = false;
    img.meta = MOCK_BASE;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.meta = 0;
    img.depth = 2;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.depth = 1;
    img.base_array = 1;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.base_array = 0;
    img.samples_log2 = 1;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.samples_log2 = 0;
    img.format = 56;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
    img.format = 36;
    img.sw_mode = 9;
    g_assert_false(prospero_surf_image_view_range(&img, &start, &size));
}

/* Independent 16-pipe GFX10 64K_R_X 32 bpp equation, slice zero.
 * The masks select XOR inputs from x | y<<12. */
static uint32_t tail_word_offset(uint32_t x, uint32_t y, uint32_t pbx)
{
    static const uint32_t bits[] = {
        1, 2, 0x1000, 0x2000, 0x4000, 4, 0x8008, 0x10010,
        0x20040, 0x40020, 0x8000, 0x10, 0x40000, 0x40,
    };
    uint32_t xy = x | (y << 12), result = (pbx & 0xcfu) << 8;

    for (unsigned i = 0; i < ARRAY_SIZE(bits); i++) {
        result ^= (ctpop32(xy & bits[i]) & 1u) << (i + 2);
    }
    return result;
}

static void check_tail_2d(uint32_t w, uint32_t h, uint32_t levels,
                          uint32_t first, uint32_t format, uint32_t pbx)
{
    static const unsigned x0[] = { 64, 0, 32, 0, 16, 8, 0 };
    static const unsigned y0[] = { 0, 64, 0, 32, 0, 16, 24 };
    uint32_t t[8] = {
        (MOCK_BASE >> 8) | pbx, ((w - 1) << 30) | (format << 20),
        ((w - 1) >> 2) | ((h - 1) << 14),
        format == 22 ? 0x91b00204 : 0x91b003ac,
        0, 0x700000 | ((levels - 1) << 4), 0, 0,
    };
    ProsperoImage img;
    uint64_t start = 0, size = 0, hash = 0, len = 0;
    g_autofree uint8_t *expected = g_malloc0(65536);
    g_autofree uint8_t *used = g_malloc0(16384);

    g_assert_true(prospero_surf_parse_image(t, &img));
    g_assert_cmphex(img.pipe_bank_xor, ==, pbx);
    memset(mock_ram, 0, MOCK_SIZE);
    /* Detect a write through the former clamped level even at a tile edge. */
    memset(mock_ram + 65536, 0x5a, 65536);
    for (unsigned m = first; m < levels; m++) {
        unsigned k = m - first, width = MAX(1u, w >> m);
        unsigned height = MAX(1u, h >> m);
        uint32_t dwords = format == 36 ? 2 : 5, stored, marked = 0;
        unsigned n = width * height;
        g_autofree uint32_t *rec = g_new0(uint32_t, n * dwords);
        g_autofree uint8_t *raw = g_malloc(n * 4);
        g_autofree uint32_t *rgba = g_new(uint32_t, n * 4);
        g_auto(ProsperoSurfWalkInfo) walk = { 0 };
        ProsperoSurfLevel lv;
        ProsperoSurfPlane p;
        ProsperoImage store;

        img.base_level = img.last_level = m;
        store = img;
        g_assert_true(prospero_surf_store_level(&store));
        g_assert_cmpuint(store.width, ==, width);
        g_assert_cmpuint(store.height, ==, height);
        g_assert_true(prospero_surf_image_plane(&store, &p));
        g_assert_cmphex(p.base, ==, MOCK_BASE);
        g_assert_cmphex(p.size, ==, 65536);
        g_assert_false(prospero_surf_image_level_tiled(&img, m, 0,
                                 PROSPERO_TEXEL_BLOCKS, &lv, &walk));
        prospero_surf_image_range(&store, &start, &size);
        g_assert_cmphex(start, ==, MOCK_BASE);
        g_assert_cmphex(size, ==, 65536);
        g_assert_true(prospero_surf_image_view_range(&store, &start, &size));
        g_assert_cmphex(start, ==, MOCK_BASE);
        g_assert_cmphex(size, ==, 65536);
        g_assert_true(prospero_surf_image_view_range(&img, &start, &size));
        g_assert_cmphex(start, ==, MOCK_BASE);
        g_assert_cmphex(size, ==, 65536);
        for (unsigned j = first; j < levels; j++) {
            ProsperoImage read = img;

            read.base_level = read.last_level = j;
            g_assert_cmpint(prospero_surf_image_tail_disjoint(&store, &read),
                            ==, j != m);
            read.pipe_bank_xor ^= 1;
            g_assert_false(prospero_surf_image_tail_disjoint(&store, &read));
            read = img;
            read.base_level = first;
            read.last_level = levels - 1;
            g_assert_false(prospero_surf_image_tail_disjoint(&store, &read));
        }
        for (unsigned i = 0; i < n; i++) {
            uint32_t x = i % width, y = i / width;
            uint32_t off = tail_word_offset(x + x0[k], y + y0[k], pbx);

            g_assert_cmphex(image_addr(&img, x, y, 0, m), ==, MOCK_BASE + off);
            g_assert_cmphex(image_addr(&store, x, y, 0, 0), ==, MOCK_BASE + off);
            g_assert_cmphex(prospero_surf_pixel_offset_pbx(x, y, p.pitch, 4,
                                                           p.sw_mode, p.pbx),
                            ==, off);
            g_assert_false(used[off >> 2]);
            used[off >> 2] = 1;
            rec[i * dwords] = (format == 36 ? 0x7fc00000u : 0x3f000000u)
                              + (m << 14) + i;
            if (i % 3 != 1) {
                rec[i * dwords + dwords - 1] = 1;
                stl_le_p(expected + off, rec[i * dwords]);
                marked++;
            }
        }
        g_assert_true(prospero_surf_image_store_marked(NULL, 1, &store,
                              (const uint8_t *)rec, dwords, &stored));
        g_assert_cmpuint(stored, ==, marked);
        g_assert_cmpmem(mock_ram, 65536, expected, 65536);
        g_assert_cmphex((uint32_t)ldl_le_p(mock_ram + 65536), ==, 0x5a5a5a5a);
        g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, m, 0,
                                                    PROSPERO_TEXEL_BLOCKS, raw));
        g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, m, 0,
                                      PROSPERO_TEXEL_RGBA32F, (uint8_t *)rgba));
        for (unsigned i = 0; i < n; i++) {
            uint32_t v[4];

            g_assert_cmphex((uint32_t)ldl_le_p(raw + i * 4), ==,
                            i % 3 == 1 ? 0 : rec[i * dwords]);
            g_assert_true(prospero_surf_image_load(NULL, 1, &img, i % width,
                                                   i / width, 0, m, v));
            g_assert_cmpmem(v, sizeof(v), rgba + i * 4, sizeof(v));
        }
        g_assert_true(prospero_surf_image_raw_hash(NULL, 1, &img, m, 1, 0,
                                                  &hash, &len));
        g_assert_cmphex(len, ==, 65536);
        g_assert_cmphex(hash, ==, hash_mix_bytes(14695981039346656037ULL,
                                                expected, 65536));
    }
}

static void test_rx32_tail_2d(void)
{
    check_tail_2d(960, 1080, 8, 4, 36, 0);
    check_tail_2d(960, 1080, 8, 4, 22, 0x5a);
    check_tail_2d(256, 256, 5, 2, 36, 0);
    check_tail_2d(512, 512, 5, 3, 22, 0);
    check_tail_2d(256, 256, 9, 2, 22, 0xcf);
    check_tail_2d(512, 512, 10, 3, 36, 0x81);
    check_tail_2d(840, 945, 8, 4, 22, 0);       /* RE3 in a game */
    check_tail_2d(840, 945, 8, 4, 36, 0x5a);
    check_tail_2d(944, 1080, 8, 4, 36, 0);
    check_tail_2d(1920, 1080, 11, 5, 22, 0x81);
    check_tail_2d(100, 900, 9, 3, 36, 0);       /* its height decides */
    check_tail_2d(64, 120, 7, 0, 22, 0xcf);     /* all of it */
}

static void check_dcc_upload(const ProsperoImage *img, uint64_t max_reads)
{
    g_autofree uint8_t *got = g_malloc((size_t)img->width * img->height * 16);

    mock_read_calls = 0;
    g_assert_true(prospero_surf_image_read_level(NULL, 0, img, 0, 0,
                                                 PROSPERO_TEXEL_RGBA32F, got));
    g_assert_cmpuint(mock_read_calls, <=, max_reads);
    for (uint32_t y = 0; y < img->height; y++) {
        for (uint32_t x = 0; x < img->width; x++) {
            uint32_t v[4];

            g_assert_true(prospero_surf_image_load(NULL, 0, img, x, y, 0, 0, v));
            g_assert_cmpmem(got + ((size_t)y * img->width + x) * 16, 16,
                            v, sizeof(v));
        }
    }
}

static void test_image_thick_sw9(void)
{
    /* Run 423 PS 32^3 sRGB T#, with the last byte against the RAM limit. */
    const uint32_t t[8] = {
        (MOCK_BASE + MOCK_SIZE - 0x20000) >> 8, 0xc8200000, 0x0007c007,
        0xa0900fac, 0x1f, 0x00700000, 0, 0,
    };
    ProsperoImage img;
    uint64_t base = 0, size = 0;
    uint8_t *ram = mock_ram + MOCK_SIZE - 0x20000;
    uint8_t raw[32 * 32 * 4];
    uint32_t rgba[32 * 32 * 4];

    g_assert_true(prospero_surf_parse_image(t, &img));
    g_assert_true(prospero_surf_image_thick_volume(&img));
    prospero_surf_image_range(&img, &base, &size);
    g_assert_cmphex(base, ==, MOCK_BASE + MOCK_SIZE - 0x20000);
    g_assert_cmphex(size, ==, 0x20000);
    /* Independently invert the GFX10 S3 address bits to tag every word. */
    for (uint32_t a = 0; a < size; a += 4) {
        unsigned x = ((a >> 2) & 1) | ((a >> 5) & 2) | ((a >> 7) & 4) |
                     ((a >> 9) & 8) | ((a >> 11) & 16);
        unsigned y = ((a >> 3) & 1) | ((a >> 4) & 2) | ((a >> 6) & 4) |
                     ((a >> 8) & 8) | ((a >> 10) & 16);
        unsigned z = ((a >> 4) & 1) | ((a >> 6) & 2) | ((a >> 8) & 4) |
                     ((a >> 10) & 8) | ((a >> 12) & 16);

        stl_le_p(ram + a, x | (y << 8) | (z << 16) | 0xff000000u);
    }
    for (uint32_t z = 0; z < 32; z++) {
        g_assert_true(prospero_surf_image_slice_range(&img, z, &base, &size));
        g_assert_cmphex(base, ==, img.base + (z / 16) * 65536);
        g_assert_cmphex(size, ==, 65536);
        g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, 0, z,
                                                    PROSPERO_TEXEL_BLOCKS, raw));
        g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, 0, z,
                                      PROSPERO_TEXEL_RGBA32F, (uint8_t *)rgba));
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t x = i % 32, y = i / 32, v[4], expected[4];

            g_assert_cmphex((uint32_t)ldl_le_p(raw + i * 4), ==,
                            x | (y << 8) | (z << 16) | 0xff000000u);
            rdna_format_unpack(&img.fmt, raw + i * 4, expected);
            g_assert_true(prospero_surf_image_load(NULL, 1, &img, x, y, z, 0, v));
            g_assert_cmpmem(v, sizeof(v), expected, sizeof(expected));
            g_assert_cmpmem(rgba + i * 4, sizeof(v), expected, sizeof(expected));
        }
    }
    g_assert_false(prospero_surf_image_read_level(NULL, 1, &img, 1, 0,
                                                 PROSPERO_TEXEL_BLOCKS, raw));
    g_assert_false(prospero_surf_image_read_level(NULL, 1, &img, 0, 32,
                                                 PROSPERO_TEXEL_BLOCKS, raw));
    img.base += 65536;
    g_assert_false(prospero_surf_image_read_level(NULL, 1, &img, 0, 16,
                                                 PROSPERO_TEXEL_BLOCKS, raw));
    img.levels = 2;
    g_assert_false(prospero_surf_image_thick_volume(&img));
    img.levels = 1;
    img.sw_mode = 27;
    g_assert_false(prospero_surf_image_thick_volume(&img));
    img.sw_mode = 9;
    img.type = 9;
    g_assert_false(prospero_surf_image_thick_volume(&img));
}

/*
 * RE3's BC1 noise volume (run 460): 64^3 texels are 16x16 blocks in 64 slices,
 * four tiles. Then the other element sizes, against AddrLib's bit order.
 */
static void test_image_thick_sizes(void)
{
    static const struct { uint32_t format, bytes, tile[3]; const char *bits; } cases[] = {
        { 169, 8, { 32, 16, 16 }, "X0Z0Y0X1Z1Y1X2Z2Y2X3Z3Y3X4" },
        { 1, 1, { 64, 32, 32 }, "X0X1Z0Y0Z1Y1X2Z2Y2X3Z3Y3X4Z4Y4X5" },
        { 71, 8, { 32, 16, 16 }, "X0Z0Y0X1Z1Y1X2Z2Y2X3Z3Y3X4" },
        { 77, 16, { 16, 16, 16 }, "Z0Y0X0Z1Y1X1Z2Y2X2Z3Y3X3" },
    };

    for (unsigned c = 0; c < G_N_ELEMENTS(cases); c++) {
        uint32_t block = c ? 1u : 4u, n = c ? 32u : 64u, elems = n / block;
        uint32_t bytes = cases[c].bytes, z, i;
        uint32_t t[8] = {
            MOCK_BASE >> 8, cases[c].format << 20 | ((n - 1u) & 3u) << 30,
            (n - 1u) >> 2 | (n - 1u) << 14, 0xa0900fac, n - 1u, 0x00700000, 0, 0,
        };
        uint32_t slabs = DIV_ROUND_UP(n, cases[c].tile[2]);
        uint32_t across = DIV_ROUND_UP(elems, cases[c].tile[0]);
        uint32_t tiles = across * DIV_ROUND_UP(elems, cases[c].tile[1]);
        g_autofree uint8_t *raw = g_malloc((size_t)elems * elems * bytes);
        g_autofree uint32_t *rgba = g_malloc((size_t)n * n * 16u);
        ProsperoImage img;
        uint64_t base, size;

        g_assert_true(prospero_surf_parse_image(t, &img));
        g_assert_cmpuint(img.fmt.bytes, ==, bytes);
        g_assert_true(prospero_surf_image_thick_volume(&img));
        prospero_surf_image_range(&img, &base, &size);
        g_assert_cmphex(size, ==, (uint64_t)tiles * slabs * 65536u);
        g_assert_cmphex(size, <=, MOCK_SIZE);
        for (i = 0; i < size; i++) {
            mock_ram[i] = (uint8_t)((i * 2654435761u) >> 24);
        }
        for (z = 0; z < n; z += 5u) {
            g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, 0, z,
                                                        PROSPERO_TEXEL_BLOCKS, raw));
            for (i = 0; i < elems * elems; i++) {
                uint32_t at[3] = { i % elems, i / elems, z }, off = 0, k, l;

                for (k = 0; cases[c].bits[2u * k]; k++) {
                    off |= ((at[cases[c].bits[2u * k] - 'X'] >>
                             (cases[c].bits[2u * k + 1u] - '0')) & 1u) << k;
                }
                l = (z / cases[c].tile[2]) * tiles +
                    at[1] / cases[c].tile[1] * across + at[0] / cases[c].tile[0];
                g_assert_cmpmem(raw + i * bytes, bytes,
                                mock_ram + l * 65536u + off * bytes, bytes);
            }
            g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, 0, z,
                                          PROSPERO_TEXEL_RGBA32F, (uint8_t *)rgba));
            for (i = 0; i < n * n; i += 7u) {
                uint32_t v[4];

                g_assert_true(prospero_surf_image_load(NULL, 1, &img, i % n,
                                                      i / n, z, 0, v));
                g_assert_cmpmem(rgba + i * 4u, 16, v, 16);
            }
        }
    }
}

static void test_dcc_partial_r8(void)
{
    uint32_t t[8] = { MOCK_BASE >> 8, (1u << 20) | (3u << 30),
                      63 | (255 << 14), (9u << 28) | (9u << 20) | 0x204 };
    ProsperoImage img;
    g_autofree uint32_t *r = g_new0(uint32_t, 256 * 256 * 2);

    g_assert_true(prospero_surf_parse_image(t, &img));
    img.compressed = true;
    img.meta = MOCK_BASE + 65536;
    r[0] = 0x3f800000;
    r[1] = 1;
    for (unsigned bulk = 0; bulk < 2; bulk++) {
        uint32_t count, value[4] = { r[0] };

        memset(mock_ram, 0x55, 65536);
        memset(mock_ram + 65536, PS_DCC_CLEAR_0000, 256);
        if (bulk) {
            g_assert_true(prospero_surf_image_store_marked(
                NULL, 0, &img, (uint8_t *)r, 2, &count));
            g_assert_cmpuint(count, ==, 1);
        } else {
            g_assert_true(prospero_surf_image_store(NULL, 0, &img, 0, 0,
                                                     0, 0, value));
        }
        g_assert_cmphex(mock_ram[0], ==, 0xff);
        for (unsigned j = 1; j < 256; j++) {
            g_assert_cmphex(mock_ram[j], ==, 0);
        }
        g_assert_cmphex(mock_ram[256], ==, 0x55);
        g_assert_cmphex(mock_ram[65536], ==, PS_DCC_UNCOMPRESSED);
        g_assert_cmphex(mock_ram[65537], ==, PS_DCC_CLEAR_0000);
    }
}

/* The elements of a compressed level, clears written out as texels. */
static void check_dcc_elements(ProsperoImage *img)
{
    uint32_t bpe = img->fmt.bytes;
    g_autofree uint8_t *raw = g_malloc((size_t)img->width * img->height * bpe);

    g_assert_true(prospero_surf_image_read_level(NULL, 0, img, 0, 0,
                                                 PROSPERO_TEXEL_BLOCKS, raw));
    for (unsigned c = 0; c < 4; c++) {
        img->dst_sel[c] = 4 + c;
    }
    for (uint32_t i = 0; i < img->width * img->height; i++) {
        uint32_t v[4], mem[4];

        rdna_format_unpack(&img->fmt, raw + (size_t)i * bpe, mem);
        g_assert_true(prospero_surf_image_load(NULL, 0, img, i % img->width,
                                               i / img->width, 0, 0, v));
        g_assert_cmpmem(v, img->fmt.ncomp * 4, mem, img->fmt.ncomp * 4);
    }
}

static void test_image_dcc_upload(void)
{
    static const uint8_t codes[] = {
        PS_DCC_CLEAR_0000, PS_DCC_CLEAR_0001, PS_DCC_CLEAR_1110,
        PS_DCC_CLEAR_1111, PS_DCC_UNCOMPRESSED, PS_DCC_CLEAR_REG, 0x37,
    };
    /* Run 419 formats and 64 KiB R_X tiling, relocated into the test RAM. */
    uint32_t t[8] = {
        (MOCK_BASE >> 8) | 0x5b, 0xc3200000, 0x003fc03f, 0x91b00fac,
        0, 0x00700000, 0x007b0000, (MOCK_BASE + 0x40000) >> 16,
    };
    uint8_t *keys = mock_ram + 0x40000;
    uint32_t seed = 41;

    for (size_t i = 0; i < 0x40000; i++) {
        seed = 1664525u * seed + 1013904223u;
        mock_ram[i] = seed >> 24;
    }
    /* Formats 50, 130 and 36 (the 4K target RE3 reads after New Game). */
    for (unsigned i = 0; i < 3; i++) {
        static const uint32_t formats[] = { 0xc3200000, 0xc8200000, 0xc2400000 };
        ProsperoImage img;

        t[1] = formats[i];
        g_assert_true(prospero_surf_parse_image(t, &img));
        g_assert_true(img.compressed && img.meta_pipe_aligned);
        g_assert_cmphex(img.pipe_bank_xor, ==, 0x5b);
        memset(keys, PS_DCC_UNCOMPRESSED, 1024);
        check_dcc_upload(&img, 8); /* Four full tiles: keys + data each. */

        img.width = img.pitch = 139;
        img.height = 151;
        img.dst_sel[0] = 6;
        img.dst_sel[2] = 4;
        img.dst_sel[3] = 1;
        for (unsigned j = 0; j < 1024; j++) {
            keys[j] = codes[j % ARRAY_SIZE(codes)];
        }
        check_dcc_upload(&img, 1028);
        img.meta_pipe_aligned = false;
        check_dcc_upload(&img, 1028);
        check_image_read_matches_ref(&img); /* RGBA8 stays on the scalar path. */
        check_dcc_elements(&img);
    }
}

static void test_dcc_r8_upload(void)
{
    uint32_t t[8] = {
        (MOCK_BASE >> 8) | 0x5b, 0xc0100000, 0x003fc03f, 0x91b00fac,
        0, 0x00700000, 0x007b0000, (MOCK_BASE + 0x40000) >> 16,
    };
    ProsperoImage img;
    uint8_t *keys = mock_ram + 0x40000;
    g_autofree uint8_t *got = g_malloc(256 * 256 * 4);

    g_assert_true(prospero_surf_parse_image(t, &img));
    g_assert_true(img.compressed && img.meta_pipe_aligned);
    for (unsigned i = 0; i < 65536; i++) {
        mock_ram[i] = (uint8_t)(i * 13 + (i >> 8));
    }
    memset(keys, PS_DCC_UNCOMPRESSED, 256);
    mock_read_calls = 0;
    g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                                 PROSPERO_TEXEL_RGBA8, got));
    g_assert_cmpuint(mock_read_calls, ==, 2);
    check_image_read_matches_ref(&img);
    for (unsigned i = 0; i < 256; i += 2) {
        keys[i] = ((i >> 1) & 3) << 6;
    }
    check_image_read_matches_ref(&img);
    img.width = img.pitch = 165;
    img.height = 193;
    img.meta_pipe_aligned = false;
    img.dst_sel[1] = 4;
    img.dst_sel[3] = 1;
    check_image_read_matches_ref(&img);
    memset(keys, PS_DCC_CLEAR_1110, 256);
    mock_read_calls = 0;
    g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                                 PROSPERO_TEXEL_RGBA8, got));
    g_assert_cmpuint(mock_read_calls, ==, 1);
}

/* Independent XY oracle for the 16-pipe PA/UA byte equations. */
static uint32_t rx32_ref(uint32_t x, uint32_t y, uint32_t pitch, bool pa)
{
    uint32_t region = (y / 512) * DIV_ROUND_UP(pitch, 512u) + x / 512;
    uint32_t key = 0;

    x >>= 3;
    y >>= 3;
    if (pa) {
        const unsigned bits[] = {
            x, y >> 1, x >> 3, y >> 3, x >> 4, y >> 4, x >> 5, y >> 5,
            x ^ y, (x ^ y) >> 1, (y >> 2) ^ (x >> 3), (x >> 2) ^ (y >> 3)
        };
        for (unsigned i = 0; i < ARRAY_SIZE(bits); i++) {
            key |= (bits[i] & 1u) << i;
        }
    } else {
        for (unsigned i = 0; i < 6; i++) {
            key |= ((x >> i) & 1u) << (2*i);
            key |= ((y >> i) & 1u) << (2*i + 1);
        }
    }
    return region * 4096 + key;
}

static void test_rx32_alpha_probe(void)
{
    ProsperoSurfPlane p;
    g_auto(PlaneWalk) w = { 0 };
    g_autofree uint8_t *tile = g_malloc0(65536);
    uint8_t meta[4096] = { 0 };
    RxAlphaProbe a = { 0 };

    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, 17, 9, 17, 4, 27, &p));
    plane_walk_init(&p, &w);
    /* 3x2 partial blocks. Poison excluded padding with alpha 1. */
    for (unsigned i = 0; i < 65536; i += 4) {
        stl_le_p(tile + i, 0x40000001);
    }
    for (unsigned y = 0; y < 9; y++) {
        for (unsigned x = 0; x < 17; x++) {
            unsigned code = (y == 8) ? 3 : x / 8;

            stl_le_p(tile + w.tab[y * w.tw + x],
                     (code << 30) | (y < 8 && (x == 8 || x == 16)));
        }
    }
    meta[rx32_ref(8, 0, 17, true)] = PS_DCC_UNCOMPRESSED;
    meta[rx32_ref(16, 0, 17, true)] = PS_DCC_UNCOMPRESSED;
    for (unsigned x = 0; x < 17; x += 8) {
        meta[rx32_ref(x, 8, 17, true)] = PS_DCC_CLEAR_0001;
    }
    rx_alpha_tile(&a, &w, 0, 17, true, meta, tile, 17, 9);
    g_assert_cmpuint(a.zero, ==, 1);
    g_assert_cmpuint(a.raw, ==, 2);
    g_assert_cmpuint(a.other, ==, 3);
    g_assert_cmpuint(a.alpha[0], ==, 64);
    g_assert_cmpuint(a.alpha[1], ==, 64);
    g_assert_cmpuint(a.alpha[2], ==, 8);
    g_assert_cmpuint(a.alpha[3], ==, 17);
    g_assert_cmpuint(a.rgb[0], ==, 0);
    g_assert_cmpuint(a.rgb[1], ==, 8);
    g_assert_cmpuint(a.rgb[2], ==, 8);
    g_assert_cmpuint(a.rgb[3], ==, 0);
}

static void test_rx32_dcc_retile(void)
{
    const unsigned w = 3840, h = 2160;
    uint64_t bytes = prospero_surf_rx32_key_bytes(w, h);
    g_autofree uint8_t *src = g_malloc0(bytes);
    g_autofree uint8_t *dst = g_malloc0(bytes);

    g_assert_cmphex(bytes, ==, 0x28000);
    for (unsigned y = 0; y < 2176; y += 8) {
        for (unsigned x = 0; x < w; x += 8) {
            uint64_t off = prospero_surf_pixel_offset(x, y, w, 4, 27);
            uint64_t k = prospero_surf_rx32_key(off, w, true);

            g_assert_cmphex(k, ==, rx32_ref(x, y, w, true));
            g_assert_cmphex(prospero_surf_rx32_key(off + 255, w, false),
                            ==, rx32_ref(x, y, w, false));
            if (y < h && (x != 0 || y != 2152)) {
                src[k] = PS_DCC_UNCOMPRESSED;
            }
        }
    }
    /* The guest retiles all padded regions. Leave one genuine clear. */
    for (unsigned y = 0; y < 2560; y += 8) {
        for (unsigned x = 0; x < 4096; x += 8) {
            dst[rx32_ref(x, y, w, false)] = src[rx32_ref(x, y, w, true)];
        }
    }
    for (unsigned y = 0; y < h; y += 8) {
        for (unsigned x = 0; x < w; x += 8) {
            uint64_t off = prospero_surf_pixel_offset(x, y, w, 4, 27);
            uint64_t k = prospero_surf_rx32_key(off, w, false);

            g_assert_cmphex(dst[k], ==, (x == 0 && y == 2152) ?
                            PS_DCC_CLEAR_0000 : PS_DCC_UNCOMPRESSED);
        }
    }
}

/* This case also compiles against the pre-fix surface API. */
static void test_rx32_dcc_visible(void)
{
    const uint32_t w = 128, h = 112;
    CpColorTarget rt = { 0 };
    ProsperoSurfPlane p;
    RdnaFormat fmt;
    uint32_t swap;
    uint8_t *keys = mock_ram + 65536;
    g_autofree uint8_t *linear = g_malloc(w * h * 4);
    uint8_t expected[4096] = { 0 };

    rt.base = MOCK_BASE;
    rt.info = (10u << 2) | BIT(28);
    rt.attrib2 = ((w - 1) << 14) | (h - 1);
    rt.attrib3 = (27u << 14) | BIT(24) | BIT(30);
    rt.dcc_base = MOCK_BASE + 65536;
    memset(mock_ram, 0x55, 65536);
    memset(keys, PS_DCC_CLEAR_0000, sizeof(expected));
    g_assert_true(prospero_surf_cb_plane(&rt, w, h, &p, &fmt, &swap));
    g_assert_true(prospero_surf_plane_load(NULL, 0, &p, &rt, linear));
    memset(linear, 0x77, w * h * 4);
    g_assert_true(prospero_surf_plane_store(NULL, 0, &p, linear));
    for (uint32_t y = 0; y < h; y += 8) {
        for (uint32_t x = 0; x < w; x += 8) {
            expected[rx32_ref(x, y, w, true)] = PS_DCC_UNCOMPRESSED;
        }
    }
    g_assert_cmphex(keys[0x101], ==, PS_DCC_UNCOMPRESSED);
    g_assert_cmpmem(keys, sizeof(expected), expected, sizeof(expected));
    g_assert_true(prospero_surf_plane_keys_final(&p));
    prospero_surf_plane_free(&p);
}

static void test_rx32_dcc_alias(void)
{
    const uint32_t w = 640, h = 112, meta = 5 * 65536;
    uint32_t t[8] = {
        MOCK_BASE >> 8, 0xc8200000, ((h - 1) << 14) | ((w - 1) >> 2),
        0x91b00fac, 0, 0, 0x00200000, (MOCK_BASE + meta) >> 16,
    };
    CpColorTarget rt = { 0 };
    ProsperoImage img;
    uint32_t one[4] = { 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000 };
    uint32_t v[4], swap, count;
    RdnaFormat fmt;
    uint8_t *keys = mock_ram + meta;
    g_autofree uint32_t *rec = g_new0(uint32_t, w * h * 2);

    rt.base = MOCK_BASE;
    rt.info = (10u << 2) | BIT(28);
    rt.attrib2 = ((w - 1) << 14) | (h - 1);
    rt.dcc_base = MOCK_BASE + meta;
    for (unsigned pa = 0; pa < 2; pa++) {
        uint32_t k = rx32_ref(520, 0, w, pa);
        ProsperoSurfPlane p, fresh;

        rt.attrib3 = (27u << 14) | BIT(24) | (pa << 30);
        t[6] = BIT(21) | (pa << 19);
        g_assert_true(prospero_surf_parse_image(t, &img));
        g_assert_cmphex(prospero_surf_image_key_bytes(&img, meta), ==, 8192);
        memset(mock_ram, 0x55, meta);
        memset(keys, PS_DCC_CLEAR_0000, 8192);
        g_assert_true(prospero_surf_write_pixel(NULL, 0, &rt, 520, 0, one, 15));
        g_assert_cmphex(keys[k], ==, PS_DCC_UNCOMPRESSED);
        g_assert_true(prospero_surf_image_load(NULL, 0, &img, 520, 0, 0, 0, v));
        g_assert_cmpmem(v, sizeof(v), one, sizeof(one));
        check_dcc_upload(&img, 2);
        for (unsigned bulk = 0; bulk < 2; bulk++) {
            memset(mock_ram, 0x55, meta);
            memset(keys, PS_DCC_CLEAR_0000, 8192);
            if (bulk) {
                rec[520 * 2] = 0xffffffff;
                rec[520 * 2 + 1] = 1;
                g_assert_true(prospero_surf_image_store_marked(
                    NULL, 0, &img, (uint8_t *)rec, 2, &count));
                g_assert_cmpuint(count, ==, 1);
            } else {
                g_assert_true(prospero_surf_image_store(NULL, 0, &img, 520,
                                                         0, 0, 0, one));
            }
            g_assert_cmphex(keys[k], ==, PS_DCC_UNCOMPRESSED);
            g_assert_true(prospero_surf_read_pixel(NULL, 0, &rt, 520, 0, v));
            g_assert_cmpmem(v, sizeof(v), one, sizeof(one));
            g_assert_true(prospero_surf_read_pixel(NULL, 0, &rt, 521, 0, v));
            for (unsigned i = 0; i < 4; i++) {
                g_assert_cmphex(v[i], ==, 0);
            }
        }
        mock_tracking_set(true);
        g_assert_true(prospero_surf_cb_plane(&rt, w, h, &p, &fmt, &swap));
        g_assert_true(prospero_surf_plane_fetch(NULL, 0, &p, &rt));
        g_assert_cmpuint(p.nkeys, ==, 8192);
        g_assert_true(prospero_surf_cb_plane(&rt, w, h, &fresh, &fmt, &swap));
        g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &fresh, &rt));
        mock_guest_write(meta + k, PS_DCC_CLEAR_0000);
        g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &fresh, &rt));
        prospero_surf_plane_free(&p);
        mock_tracking_set(false);
    }
    rt.attrib = BIT(15);
    ProsperoSurfPlane fallback;

    g_assert_true(prospero_surf_cb_plane(&rt, w, h, &fallback, &fmt, &swap));
    g_assert_false(fallback.dcc_rx32);
    rt.attrib = 0;
    rt.base |= 0x100;
    g_assert_true(prospero_surf_cb_plane(&rt, w, h, &fallback, &fmt, &swap));
    g_assert_false(fallback.dcc_rx32);
}

static void test_image_dcc_unmapped(void)
{
    ProsperoImage img;
    uint32_t t[8] = {
        (MOCK_BASE + MOCK_SIZE) >> 8, 0xc8200000, 0x001fc01f, 0x91b00fac,
        0, 0x00700000, 0x006b0000, MOCK_BASE >> 16,
    };
    g_autofree uint8_t *out = g_malloc(128 * 128 * 16);

    /* A clear needs only metadata. A single raw block needs its backing. */
    g_assert_true(prospero_surf_parse_image(t, &img));
    /* PA uses sparse keys in a 4 KiB metadata region even for one tile. */
    memset(mock_ram, PS_DCC_CLEAR_1110, 4096);
    check_dcc_upload(&img, 1);
    mock_ram[rx32_ref(120, 120, 128, true)] = PS_DCC_UNCOMPRESSED;
    g_assert_false(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                                  PROSPERO_TEXEL_RGBA32F, out));
    img.base = MOCK_BASE;
    img.meta = MOCK_BASE + MOCK_SIZE;
    g_assert_false(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                                  PROSPERO_TEXEL_RGBA32F, out));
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

    /* with tracking, keys written as they were: only they are read */
    mock_tracking_set(true);
    prospero_surf_plane_free(&p);
    g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, w, bpe, 27, &p));
    p.dcc_base = rt.dcc_base;
    g_assert_true(prospero_surf_plane_fetch(NULL, 0, &p, &rt));
    f = p;
    f.tiled = f.linear = f.keys = NULL;
    mock_guest_write(0x40000u + k5, keys[k5]);
    mock_read_calls = 0;
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    g_assert_cmpuint(mock_read_calls, ==, 1);
    g_assert_cmpuint(f.key_watch.epoch, >, p.key_watch.epoch);
    /* another key, or other bytes as well */
    mock_guest_write(0x40000u + k7, PS_DCC_CLEAR_1111);
    g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_guest_write(0x40000u + k7, PS_DCC_UNCOMPRESSED);
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_guest_write((7u << 8) + 1u, mock_ram[(7u << 8) + 1u] ^ 1u);
    g_assert_false(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_guest_write((7u << 8) + 1u, mock_ram[(7u << 8) + 1u] ^ 1u);
    g_assert_true(prospero_surf_plane_guest_same(NULL, 0, &p, &f, &rt));
    mock_tracking_set(false);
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

/* Special values, exact ties and noise, as float bits. */
static uint32_t store_value(uint32_t i)
{
    static const uint32_t special[] = {
        0, 0x80000000u, 1, 0x80000001u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
        0xffc12345u, 0x7f800001u, 0x3f800000u, 0xbf800000u, 0x3f800001u,
        0xbf800001u, 0x3f7fffffu, 0x40000000u, 0xc0000000u, 0x00800000u,
    };
    float f;
    uint32_t u;

    if (i < ARRAY_SIZE(special)) {
        return special[i];
    }
    switch (i % 4u) {
    case 0:                     /* near a tie of a 16-bit step */
        f = ((float)(i % 65536u) + 0.5f) / 65535.0f;
        break;
    case 1:
        f = ((float)(i % 65536u) + 0.5f) / 32767.0f - 1.0f;
        break;
    case 2:                     /* near a tie of an 8-bit step */
        f = ((float)(i / 4u % 256u) + 0.5f) / 255.0f;
        break;
    default:
        return i * 2654435761u ^ (i >> 7);
    }
    memcpy(&u, &f, 4);
    return u;
}

/* Every packer and any number of threads must write what one thread did with
 * rdna_format_pack(): same bytes, same count, nothing outside the image. */
static void check_store_threads(uint32_t w, uint32_t h, uint32_t format,
                                uint32_t dwords, uint32_t sw, bool swizzle)
{
    static const int threads[] = { 0, 1, 2, 7 };
    ProsperoImage img = {
        .base = MOCK_BASE, .width = w, .height = h, .pitch = w, .depth = 1,
        .levels = 1, .type = 9, .sw_mode = sw, .format = format,
        .dst_sel = { 4, 5, 6, 7 },
    };
    g_autofree uint8_t *want = NULL, *want_out = NULL;
    size_t n = (size_t)w * h;
    g_autofree uint32_t *rec = g_new0(uint32_t, n * dwords);
    g_autofree uint8_t *out = g_malloc(n * 16);
    uint32_t want_stored = 0;
    ProsperoSurfPlane p;

    g_assert_true(rdna_format_from_unified(format, &img.fmt));
    if (img.fmt.ncomp == 1u) {
        img.dst_sel[1] = img.dst_sel[2] = 0;
        img.dst_sel[3] = 1;
    } else if (swizzle) {
        img.dst_sel[0] = 6;
        img.dst_sel[2] = 4;
    }
    g_assert_true(prospero_surf_image_plane(&img, &p));
    g_assert_cmpuint(p.size + 4096, <=, MOCK_SIZE);
    for (size_t i = 0; i < n; i++) {
        for (uint32_t k = 0; k < MIN(dwords - 1u, 4u); k++) {
            rec[i * dwords + k] = store_value(i * 4 + k);
        }
        rec[i * dwords + dwords - 1u] = i % 5 != 3 && (i / w) % 37 != 5;
    }
    for (unsigned t = 0; t < ARRAY_SIZE(threads); t++) {
        uint32_t stored = 0;

        g_surf_threads = threads[t];
        for (size_t i = 0; i < p.size + 4096; i++) {
            mock_ram[i] = (uint8_t)(i * 31 + (i >> 8));
        }
        g_assert_true(prospero_surf_image_store_marked(NULL, 1, &img,
                          (const uint8_t *)rec, dwords, &stored));
        g_assert_true(prospero_surf_image_read_level(NULL, 1, &img, 0, 0,
                          PROSPERO_TEXEL_BLOCKS, out));
        if (!t) {
            want = g_memdup2(mock_ram, p.size + 4096);
            want_out = g_memdup2(out, n * img.fmt.bytes);
            want_stored = stored;
            g_assert_cmpuint(stored, >, n / 2);
        } else {
            g_assert_cmpuint(stored, ==, want_stored);
            g_assert_cmpint(memcmp(mock_ram, want, p.size + 4096), ==, 0);
            g_assert_cmpint(memcmp(out, want_out, n * img.fmt.bytes), ==, 0);
        }
    }
    g_surf_threads = -1;
}

/*
 * A level that is not tiled, read by rows: as texel by texel, with a pitch
 * above the width, with and without threads, and nothing behind the output.
 */
static void test_linear_rows(void)
{
    static const struct { uint32_t format, bytes; } f[] = {
        { 5, 1 }, { 18, 2 }, { 28, 4 }, { 60, 4 }, { 70, 8 },   /* integers */
        { 1, 1 }, { 14, 2 }, { 36, 4 }, { 71, 8 }, { 77, 16 },
    };
    static const uint8_t sels[][4] = {
        { 4, 5, 6, 7 }, { 4, 0, 0, 1 }, { 6, 5, 4, 1 }, { 7, 4, 1, 0 },
    };
    static const int threads[] = { 1, 4 };
    const uint32_t w = 500, h = 270;        /* enough texels for threads */

    for (size_t i = 0; i < MOCK_SIZE; i++) {
        mock_ram[i] = (uint8_t)(i * 37 + (i >> 8) * 11 + (i >> 16));
    }
    for (unsigned n = 0; n < ARRAY_SIZE(f); n++) {
        for (unsigned s = 0; s < ARRAY_SIZE(sels); s++) {
            ProsperoImage img = {
                .base = MOCK_BASE + 256, .width = w, .height = h, .pitch = 512,
                .depth = 1, .levels = 1, .type = 9, .format = f[n].format,
            };
            size_t size = (size_t)w * h * 16u, raw = (size_t)w * h * f[n].bytes;
            g_autofree uint8_t *want = g_malloc(size);

            memcpy(img.dst_sel, sels[s], 4);
            g_assert_true(rdna_format_from_unified(f[n].format, &img.fmt));
            g_assert_cmpuint(img.fmt.bytes, ==, f[n].bytes);
            for (uint32_t y = 0; y < h; y++) {
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t v[4];

                    g_assert_true(prospero_surf_image_load(NULL, 0, &img, x, y,
                                                           0, 0, v));
                    store_texel(PROSPERO_TEXEL_RGBA32F, v, want,
                                (size_t)y * w + x);
                }
            }
            for (unsigned t = 0; t < ARRAY_SIZE(threads); t++) {
                g_autofree uint8_t *got = g_malloc(size + 16);

                g_surf_threads = threads[t];
                memset(got, 0xa5, size + 16);
                g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                  PROSPERO_TEXEL_RGBA32F, got));
                g_assert_cmpint(memcmp(got, want, size), ==, 0);
                g_assert_cmphex(got[size], ==, 0xa5);

                memset(got, 0xa5, size + 16);
                g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, 0, 0,
                                  PROSPERO_TEXEL_BLOCKS, got));
                for (uint32_t y = 0; y < h; y++) {
                    g_assert_cmpint(memcmp(got + (size_t)y * w * f[n].bytes,
                                           mock_ram + 256 +
                                           (size_t)y * 512 * f[n].bytes,
                                           w * f[n].bytes), ==, 0);
                }
                g_assert_cmphex(got[raw], ==, 0xa5);
            }
        }
    }
    g_surf_threads = -1;

    /* The memory ends in the second of three rows. */
    {
        const uint8_t in[6] = { 1, 2, 3, 4, 5, 6 };
        uint8_t got[3 * 3], all[3 * 3 * 16];
        const RdnaFormat fmt = { .bytes = 1, .ncomp = 1, .bits = { 8 },
                                 .num = RDNA_NUM_UINT };
        RdnaRows rows;
        LinearRows l = { .raw = in, .out = got, .need = 6, .stride = 4,
                         .width = 3, .bytes = 1, .none = { 0, 0, 0, 1 } };

        linear_rows(&l, 0, 3);
        g_assert_cmpmem(got, 9, "\1\2\3\5\6\0\0\0\0", 9);
        rdna_format_rows(&rows, &fmt, (const uint8_t[4]) { 4, 0, 0, 1 });
        l.rows = &rows;
        l.out = all;
        linear_rows(&l, 0, 3);
        for (unsigned i = 0; i < 9; i++) {
            g_assert_cmpuint(ldl_le_p(all + i * 16), ==, got[i]);
            g_assert_cmpuint(ldl_le_p(all + i * 16 + 4), ==, 0);
            g_assert_cmpuint(ldl_le_p(all + i * 16 + 12), ==, 1);
        }
    }
}

static void test_store_threads(void)
{
    static const struct { uint32_t format, dwords; } f[] = {
        { 1, 2 }, { 57, 2 }, { 36, 2 }, { 1, 5 }, { 20, 5 }, { 22, 5 },
        { 65, 5 }, { 66, 5 }, { 71, 5 }, { 56, 5 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(f); i++) {
        check_store_threads(512, 384, f[i].format, f[i].dwords, 27, false);
        check_store_threads(451, 333, f[i].format, f[i].dwords, 27, false);
        check_store_threads(512, 300, f[i].format, f[i].dwords, 0, false);
        if (f[i].dwords == 5) {
            check_store_threads(512, 300, f[i].format, 5, 27, true);
        }
    }
}

/* Loads, partial changes and stores of render targets, by thread count. */
static void test_plane_threads(void)
{
    static const int threads[] = { 0, 2, 7 };
    const uint32_t w = 700, h = 500;
    static const uint32_t bpes[] = { 1, 4, 8, 16 };

    for (unsigned k = 0; k < ARRAY_SIZE(bpes); k++) {
        size_t bytes = (size_t)w * h * bpes[k];
        g_autofree uint8_t *ram = NULL, *first = NULL;

        for (unsigned t = 0; t < ARRAY_SIZE(threads); t++) {
            g_autofree uint8_t *linear = g_malloc(bytes);
            ProsperoSurfPlane p;

            g_surf_threads = threads[t];
            g_assert_true(prospero_surf_linear_plane(MOCK_BASE, w, h, w,
                                                     bpes[k], 27, &p));
            g_assert_cmpuint(p.size + 4096, <=, MOCK_SIZE);
            for (size_t i = 0; i < p.size + 4096; i++) {
                mock_ram[i] = (uint8_t)(i * 7 + (i >> 9));
            }
            g_assert_true(prospero_surf_plane_load(NULL, 1, &p, NULL, linear));
            if (!t) {
                first = g_memdup2(linear, bytes);
            }
            g_assert_cmpint(memcmp(linear, first, bytes), ==, 0);
            for (size_t i = 0; i < bytes; i += 1 + i % 4099) {
                linear[i] ^= 0x55;
            }
            g_assert_true(prospero_surf_plane_store(NULL, 1, &p, linear));
            g_assert_cmpint(memcmp(p.linear, linear, bytes), ==, 0);
            if (!t) {
                ram = g_memdup2(mock_ram, p.size + 4096);
            }
            g_assert_cmpint(memcmp(mock_ram, ram, p.size + 4096), ==, 0);
            prospero_surf_plane_free(&p);
        }
    }
    g_surf_threads = -1;
}

static void test_rx32_layered_tail(void)
{
    uint32_t t[8] = { MOCK_BASE >> 8, 0xc2400000, 0x003fc03f, 0xb1b403ac,
                      5, 0x00700040, 0, 0 };
    const uint32_t start[] = { 0x20000, 0x10000, 0x8400, 0x4800, 0x800 };
    g_autofree uint8_t *raw = g_malloc(256 * 256 * 4);
    ProsperoImage img;
    uint64_t base = 0, size = 0;

    g_assert_true(prospero_surf_parse_image(t, &img));
    g_assert_true(prospero_surf_layered_mips(&img));
    g_assert_true(prospero_surf_image_slice_range(&img, 1, &base, &size));
    g_assert_cmphex(size, ==, 0x60000);
    g_assert_cmphex(base, ==, MOCK_BASE + size);
    memset(mock_ram, 0, sizeof(mock_ram));
    for (unsigned m = 0; m < 5; m++) {
        /* GFX10 pattern at x=2, y=0 selects byte 8. Slice 1 flips bit 11. */
        uint32_t addr = start[m] + 8;
        stl_le_p(mock_ram + addr, 0x80001000u + m);
        g_assert_cmphex(image_addr(&img, 2, 0, 0, m), ==, MOCK_BASE + addr);
        g_assert_cmphex(image_addr(&img, 2, 0, 1, m), ==, base + (addr ^ 0x800));
        g_assert_true(prospero_surf_image_read_level(NULL, 0, &img, m, 0,
                                                     PROSPERO_TEXEL_BLOCKS, raw));
        g_assert_cmphex((uint32_t)ldl_le_p(raw + 8), ==, 0x80001000u + m);
    }
    img.width = img.pitch = img.height = 512;
    img.type = 13;
    g_assert_true(prospero_surf_image_slice_range(&img, 1, &base, &size));
    g_assert_cmphex(size, ==, 0x160000);
    g_assert_cmphex(image_addr(&img, 0, 0, 1, 3), ==, base + 0x8c00);
    img.levels++;
    g_assert_false(prospero_surf_layered_mips(&img));
}

/* Marked texels of a view over several slices: as storing them one by one. */
static void test_store_layers(void)
{
    static const struct {
        uint32_t type, size, format, mode, levels, level, first, xor;
    } f[] = {
        { 13, 256, 22, 27, 1, 0, 0, 0 },
        { 13, 256, 22, 27, 1, 0, 2, 0xc3 },
        { 13, 256, 56, 27, 5, 0, 1, 0 },        /* layered mips, slice XOR */
        { 13, 256, 56, 27, 5, 1, 1, 0 },        /* one of its levels */
        { 13, 256, 56, 27, 5, 4, 0, 0 },        /* and in the tail */
        { 13, 256, 71, 27, 1, 0, 1, 0x55 },
        { 13, 200, 22, 0, 1, 0, 1, 0 },
        { 13, 512, 1, 27, 1, 0, 0, 0 },
        { 13, 256, 56, 9, 4, 1, 1, 0 },
        { 13, 256, 56, 9, 8, 7, 0, 0 },         /* in the mip tail */
        { 9, 256, 22, 27, 1, 0, 0, 0 },
        { 10, 64, 56, 9, 1, 0, 0, 0 },          /* a thick volume */
    };
    const uint32_t layers = 4, dwords = 5;
    g_autofree uint8_t *want = g_malloc(sizeof(mock_ram));

    for (unsigned i = 0; i < ARRAY_SIZE(f); i++) {
        uint32_t side = f[i].size >> f[i].level, n = f[i].type == 9u ? 1 : layers;
        g_autofree uint32_t *rec = g_new0(uint32_t, (size_t)side * side * n *
                                          dwords);
        ProsperoImage img = {
            .base = MOCK_BASE, .width = f[i].size, .height = f[i].size,
            .depth = f[i].type == 9u ? 1 : f[i].first + n,
            .pitch = f[i].size, .sw_mode = f[i].mode,
            .pipe_bank_xor = f[i].xor, .type = f[i].type,
            .levels = f[i].levels, .base_level = f[i].level,
            .last_level = f[i].level, .base_array = f[i].first,
            .format = f[i].format, .dst_sel = { 6, 5, 4, 7 },
        };
        uint32_t stored = 0, marked = 0, seed = 99 + i, k;

        g_assert_true(rdna_format_from_unified(f[i].format, &img.fmt));
        if (f[i].levels > 1u && f[i].mode == 27u) {
            g_assert_true((img.last_level = 4, prospero_surf_layered_mips(&img)));
        }
        for (k = 0; k < sizeof(mock_ram); k++) {
            mock_ram[k] = (uint8_t)(k * 7u + (k >> 9));
        }
        for (k = 0; k < side * side * n; k++) {
            uint32_t z = k / (side * side), x = k % side, y = k / side % side, c;

            /* Slice 1 has no mark, slice 2 a few. */
            if (z == 1 || (z == 2 && (x ^ y) % 37u)) {
                continue;
            }
            for (c = 0; c < 4; c++) {
                float v;

                seed = seed * 1103515245u + 12345u;
                v = (seed >> 8 & 0xffffu) / 50000.0f;
                memcpy(&rec[k * dwords + c], &v, 4);
            }
            rec[k * dwords + 4] = 1;
            marked++;
        }
        memcpy(want, mock_ram, sizeof(mock_ram));
        for (k = 0; k < side * side * n; k++) {
            if (rec[k * dwords + 4]) {
                g_assert_true(prospero_surf_image_store(NULL, 0, &img, k % side,
                                                        k / side % side,
                                                        img.base_array +
                                                        k / (side * side),
                                                        img.base_level,
                                                        &rec[k * dwords]));
            }
        }
        for (k = 0; k < sizeof(mock_ram); k++) {
            uint8_t was = want[k];

            want[k] = mock_ram[k];
            mock_ram[k] = was;
        }
        g_assert_true(prospero_surf_layers_store_marked(NULL, 0, &img, n,
                                                        (uint8_t *)rec, dwords,
                                                        &stored));
        g_assert_cmpuint(stored, ==, marked);
        g_assert_cmpint(memcmp(mock_ram, want, sizeof(mock_ram)), ==, 0);
    }
}

/* 128x64 with four samples of depth fills 128 KiB, each dword once. */
static void test_adjoining_samples(void)
{
    ProsperoImage img = {
        .base = MOCK_BASE, .width = 128, .height = 64, .pitch = 128,
        .depth = 1, .levels = 1, .type = 14, .sw_mode = 24,
        .samples_log2 = 2, .format = 20, .fmt = { .bytes = 4 },
        .dst_sel = { 4, 5, 6, 7 },
    };
    g_autofree bool *seen = g_new0(bool, 0x20000 / 4);
    uint64_t start, size;
    uint32_t x, y, s, i, out[4];

    g_assert_true(rdna_format_from_unified(20, &img.fmt));   /* 32_UINT */
    prospero_surf_image_range(&img, &start, &size);
    g_assert_cmphex(start, ==, MOCK_BASE);
    g_assert_cmphex(size, ==, 0x20000);
    for (i = 0; i < 0x20000 / 4; i++) {
        stl_le_p(mock_ram + i * 4, i);
    }
    for (y = 0; y < 64; y++) {
        for (x = 0; x < 128; x++) {
            for (s = 0; s < 4; s++) {
                g_assert_true(prospero_surf_image_load_sample(NULL, 0, &img, x,
                                                              y, s, out));
                g_assert_cmphex(out[0], <, 0x20000 / 4);
                g_assert_cmphex(out[0] & 3, ==, s);
                g_assert_false(seen[out[0]]);
                seen[out[0]] = true;
            }
        }
    }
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
    g_test_add_func("/prospero/surface/image_view_range",
                    test_image_view_range);
    g_test_add_func("/prospero/surface/image_view_upload",
                    test_image_view_upload);
    g_test_add_func("/prospero/surface/image_view_fallback",
                    test_image_view_fallback);
    g_test_add_func("/prospero/surface/rx32_tail_2d", test_rx32_tail_2d);
    g_test_add_func("/prospero/surface/image_thick_sw9",
                    test_image_thick_sw9);
    g_test_add_func("/prospero/surface/image-thick-sizes", test_image_thick_sizes);
    g_test_add_func("/prospero/surface/cb_mip_views", test_cb_mip_views);
    g_test_add_func("/prospero/surface/dcc_partial_r8", test_dcc_partial_r8);
    g_test_add_func("/prospero/surface/dcc_r8_upload", test_dcc_r8_upload);
    g_test_add_func("/prospero/surface/image_dcc_upload",
                    test_image_dcc_upload);
    g_test_add_func("/prospero/surface/rx32_alpha_probe", test_rx32_alpha_probe);
    g_test_add_func("/prospero/surface/rx32_dcc_visible", test_rx32_dcc_visible);
    g_test_add_func("/prospero/surface/rx32_dcc_retile", test_rx32_dcc_retile);
    g_test_add_func("/prospero/surface/rx32_dcc_alias", test_rx32_dcc_alias);
    g_test_add_func("/prospero/surface/image_dcc_unmapped",
                    test_image_dcc_unmapped);
    g_test_add_func("/prospero/surface/plane_guest_same_dcc",
                    test_plane_guest_same_dcc);
    g_test_add_func("/prospero/surface/rx32_layered_tail", test_rx32_layered_tail);
    g_test_add_func("/prospero/surface/linear_rows", test_linear_rows);
    g_test_add_func("/prospero/surface/store_threads", test_store_threads);
    g_test_add_func("/prospero/surface/store_layers", test_store_layers);
    g_test_add_func("/prospero/surface/plane_threads", test_plane_threads);
    g_test_add_func("/prospero/surface/track_plane", test_track_plane);
    g_test_add_func("/prospero/surface/track_dcc_keys", test_track_dcc_keys);
    g_test_add_func("/prospero/surface/track_store", test_track_store);
    g_test_add_func("/prospero/surface/adjoining_samples",
                    test_adjoining_samples);
    g_test_add_func("/prospero/surface/track_store_race",
                    test_track_store_race);
    g_test_add_func("/prospero/surface/track_store_skip",
                    test_track_store_skip);
    g_test_add_func("/prospero/surface/track_unavailable",
                    test_track_unavailable);
    return g_test_run();
}
