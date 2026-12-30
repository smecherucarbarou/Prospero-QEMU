/* Software shader wave execution. Built by scripts/run-unit-tests.py.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
/* gpu_shader.c sees this test's guest memory and texels. */
#define prospero_cp_mem_rw test_mem_rw
#define prospero_cp_read_u32 test_read_u32
#define prospero_surf_image_load test_image_load
#define prospero_surf_image_load_sample test_image_load_sample
#define prospero_surf_image_store test_image_store
#include "../../hw/i386/prospero/gpu_shader.c"
#include "../../hw/i386/prospero/rdna_spirv.h"

#define TEST_MEM 0x10000u

static uint8_t guest[256];
static struct {
    uint32_t x, y, slice, mip;
    uint32_t data[4], texel[4];
    uint32_t (*fn)(uint32_t x, uint32_t y, uint32_t slice, uint32_t mip);
    uint32_t *cell;                 /* one texel that atomics update */
} image_at;

bool test_mem_rw(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va, void *buf,
                 unsigned len, bool wr)
{
    if (va < TEST_MEM || va + len > TEST_MEM + sizeof(guest)) {
        return false;
    }
    memcpy(wr ? (void *)&guest[va - TEST_MEM] : buf,
           wr ? buf : (void *)&guest[va - TEST_MEM], len);
    return true;
}

bool test_read_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va, uint32_t *out)
{
    return test_mem_rw(cp, vmid, va, out, sizeof(*out), false);
}

bool test_image_load(ProsperoGpuCp *cp, uint8_t vmid,
                     const ProsperoImage *img, uint32_t x, uint32_t y,
                     uint32_t slice, uint32_t mip, uint32_t out[4])
{
    image_at.x = x;
    image_at.y = y;
    image_at.slice = slice;
    image_at.mip = mip;
    memcpy(out, image_at.texel, sizeof(image_at.texel));
    if (image_at.fn) {
        /* R from the function, G the mip level, B the slice, A 1.0 */
        out[0] = image_at.fn(x, y, slice, mip);
        out[1] = as_u32((float)mip);
        out[2] = as_u32((float)slice);
        out[3] = 0x3f800000u;
    }
    if (image_at.cell) {
        out[0] = *image_at.cell;
        out[1] = out[2] = 0;
        out[3] = 1;
    }
    return true;
}

bool test_image_load_sample(ProsperoGpuCp *cp, uint8_t vmid,
                            const ProsperoImage *img, uint32_t x, uint32_t y,
                            uint32_t sample, uint32_t out[4])
{
    return test_image_load(cp, vmid, img, x, y, 0, 0, out);
}

bool test_image_store(ProsperoGpuCp *cp, uint8_t vmid,
                      const ProsperoImage *img, uint32_t x, uint32_t y,
                      uint32_t slice, uint32_t mip, const uint32_t in[4])
{
    image_at.x = x;
    image_at.y = y;
    memcpy(image_at.data, in, sizeof(image_at.data));
    if (image_at.cell) {
        *image_at.cell = in[0];
    }
    return true;
}

/* Run a straight-line program; the caller sets registers in `w`. */
static void run_code(const uint32_t *code, uint32_t nwords, Wave *w,
                     uint32_t lanes, void (*setup)(Wave *))
{
    g_autofree RdnaInsn *insns = g_new0(RdnaInsn, nwords);
    g_autofree int32_t *index = g_new(int32_t, nwords);
    ShaderProgram p = { .addr = TEST_MEM, .nwords = nwords,
                        .index_of_pc = index, .insns = insns };
    char err[128] = { 0 };
    ShaderCtx ctx = { .err = err, .err_len = sizeof(err) };
    int n = rdna_decode_program(code, nwords, insns, nwords,
                                err, sizeof(err));

    g_assert_cmpint(n, >, 0);
    p.ninsns = n;
    memset(index, 0xff, sizeof(*index) * nwords);
    for (int i = 0; i < n; i++) {
        index[insns[i].pc] = i;
    }
    wave_init(w, &p, lanes, lanes);
    setup(w);
    if (run_wave(&ctx, &p, w) != WAVE_END) {
        g_error("%s", err);
    }
}

static void check_swappc(uint32_t dst, int32_t offset, bool valid)
{
    const uint64_t base = UINT64_C(0x12345678000);
    uint32_t code[] = {
        0xbe802108u | (dst << 16), /* s_swappc_b64 dst, s[8:9] */
        0xbe8403ffu, 42,          /* s_mov_b32 s4, 42 (literal) */
        0xbf810000u,              /* s_endpgm */
    };
    RdnaInsn insns[G_N_ELEMENTS(code)];
    int32_t index[G_N_ELEMENTS(code)];
    ShaderProgram p = { .addr = base, .nwords = G_N_ELEMENTS(code),
                        .index_of_pc = index, .insns = insns };
    char err[128] = { 0 };
    ShaderCtx ctx = { .err = err, .err_len = sizeof(err) };
    Wave w = { 0 };
    int n = rdna_decode_program(code, p.nwords, insns, p.nwords,
                                err, sizeof(err));

    g_assert_cmpint(n, ==, 3);
    p.ninsns = n;
    memset(index, 0xff, sizeof(index));
    for (int i = 0; i < n; i++) {
        index[insns[i].pc] = i;
    }
    wave_init(&w, &p, 64, 16);
    wr_scalar64(&w, 8, base + offset);
    w.scc = 1;
    if (!valid) {
        g_assert_cmpint(run_wave(&ctx, &p, &w), ==, WAVE_ERROR);
        g_assert_nonnull(strstr(err, "SWAPPC"));
        g_assert_cmphex(rd_scalar64(&w, dst, 0), ==, 0);
    } else {
        g_assert_cmpint(run_wave(&ctx, &p, &w), ==, WAVE_END);
        g_assert_true(w.done);
        g_assert_cmpuint(w.sgpr[4], ==, offset == 4 ? 42 : 0);
        if (dst != OPND_NULL) {
            g_assert_cmphex(rd_scalar64(&w, dst, 0), ==, base + 4);
        }
    }
    g_assert_cmphex(w.exec, ==, 0xffff);
    g_assert_cmpuint(w.scc, ==, 1);
}

static void test_swappc(void)
{
    check_swappc(OPND_NULL, 12, true);
    check_swappc(8, 12, true); /* destination aliases source */
    check_swappc(10, 4, true);
}

static void test_bad_target(void)
{
    check_swappc(10, -4, false);
    check_swappc(10, 16, false);
    check_swappc(10, 8, false);  /* literal */
    check_swappc(10, 6, false);  /* unaligned */
}

static void test_image_get_lod_dmask2(void)
{
    /*
     * Software interpreter path for MIMG op=96 (image_get_lod) with dmask=0x2:
     * must write ONLY v29 (0.0f) and leave v30 untouched.
     */
    static const uint32_t code[] = {
        0xf1800208u, 0x00401d06u, /* image_get_lod v29, v[6:7], s[0:7], s[8:11] dmask:0x2 dim:2D */
        0xbf810000u,              /* s_endpgm */
    };
    RdnaInsn insns[G_N_ELEMENTS(code)];
    int32_t index[G_N_ELEMENTS(code)];
    ShaderProgram p = { .addr = 0x10000ULL, .nwords = G_N_ELEMENTS(code),
                        .index_of_pc = index, .insns = insns };
    char err[128] = { 0 };
    ShaderCtx ctx = { .err = err, .err_len = sizeof(err) };
    Wave w = { 0 };
    int n = rdna_decode_program(code, p.nwords, insns, p.nwords,
                                err, sizeof(err));

    g_assert_cmpint(n, ==, 2);
    p.ninsns = n;
    memset(index, 0xff, sizeof(index));
    for (int i = 0; i < n; i++) {
        index[insns[i].pc] = i;
    }
    wave_init(&w, &p, 32, 32);
    /* Null T# in s[0:7] is valid and parses cleanly with zeroed descriptor. */
    for (uint32_t lane = 0; lane < 32u; lane++) {
        w.vgpr[29][lane] = 0xdeadbeefu;
        w.vgpr[30][lane] = 0xcafebabeu;
    }
    g_assert_cmpint(run_wave(&ctx, &p, &w), ==, WAVE_END);
    g_assert_true(w.done);
    for (uint32_t lane = 0; lane < 32u; lane++) {
        g_assert_cmphex(w.vgpr[29][lane], ==, 0u);
        g_assert_cmphex(w.vgpr[30][lane], ==, 0xcafebabeu);
    }
}

/* Format 29 is 16_16_FLOAT, 27 is 16_16_UINT: swizzle x, y, 0, 1. */
static uint32_t buffer_format;

static void setup_buffer(Wave *w)
{
    static const uint32_t vsharp[4] = { TEST_MEM, 0, 64, 0x00000fac };
    uint32_t lane;

    memcpy(w->sgpr, vsharp, sizeof(vsharp));
    w->sgpr[3] = (w->sgpr[3] & ~(0x7fu << 12)) | (buffer_format << 12);
    w->sgpr[1] = 4u << 16;              /* stride */
    for (lane = 0; lane < w->lanes; lane++) {
        w->vgpr[0][lane] = lane;
        w->vgpr[1][lane] = 0x11111111u;
        w->vgpr[2][lane] = 0x22222222u;
    }
}

static void test_buffer_d16(void)
{
    static const uint32_t load[] = {
        0xe20c2000u, 0x80000100u,   /* load_format_d16_xyzw v[1:2], v0 idxen */
        0xbf810000u,
    };
    static const uint32_t load_x[] = {
        0xe2002000u, 0x80000100u,   /* load_format_d16_x v1, v0 idxen */
        0xbf810000u,
    };
    static const uint32_t store[] = {
        0xe2142000u, 0x80000100u,   /* store_format_d16_xy v1, v0 idxen */
        0xbf810000u,
    };
    g_autofree Wave *w = g_new0(Wave, 1);
    uint16_t halves[8] = { 0x3c00, 0xc000, 0x7bff, 0x0001, 0x8000, 0x7c00 };

    memset(guest, 0, sizeof(guest));
    memcpy(guest, halves, sizeof(halves));
    buffer_format = 29;
    run_code(load, G_N_ELEMENTS(load), w, 3, setup_buffer);
    g_assert_cmphex(w->vgpr[1][0], ==, 0xc0003c00u);
    g_assert_cmphex(w->vgpr[2][0], ==, 0x3c000000u);    /* z = 0, w = 1.0 */
    g_assert_cmphex(w->vgpr[1][1], ==, 0x00017bffu);    /* denormal kept */
    g_assert_cmphex(w->vgpr[1][2], ==, 0x7c008000u);    /* -0, +inf */

    run_code(load_x, G_N_ELEMENTS(load_x), w, 2, setup_buffer);
    g_assert_cmphex(w->vgpr[1][0], ==, 0x11113c00u);    /* high half kept */
    g_assert_cmphex(w->vgpr[1][1], ==, 0x11117bffu);
    g_assert_cmphex(w->vgpr[2][0], ==, 0x22222222u);

    memset(guest, 0, sizeof(guest));
    run_code(store, G_N_ELEMENTS(store), w, 2, setup_buffer);
    g_assert_cmphex(lduw_le_p(guest + 0), ==, 0x1111);
    g_assert_cmphex(lduw_le_p(guest + 2), ==, 0x1111);
    g_assert_cmphex(lduw_le_p(guest + 4), ==, 0x1111);

    buffer_format = 27;                                 /* uint: untouched */
    memcpy(guest, halves, sizeof(halves));
    run_code(load, G_N_ELEMENTS(load), w, 1, setup_buffer);
    g_assert_cmphex(w->vgpr[1][0], ==, 0xc0003c00u);
    g_assert_cmphex(w->vgpr[2][0], ==, 0x00010000u);    /* z = 0, w = 1 */
}

/* A 2D RGBA32F descriptor at TEST_MEM in s[0:7]. */
static uint32_t image_format;

static void setup_image(Wave *w)
{
    uint32_t lane;

    w->sgpr[0] = TEST_MEM >> 8;
    w->sgpr[1] = image_format << 20 | 3u << 30;     /* width 8 */
    w->sgpr[2] = 1u | 7u << 14;                     /* height 8 */
    w->sgpr[3] = 9u << 28 | 0xfacu;
    for (lane = 0; lane < w->lanes; lane++) {
        w->vgpr[4][lane] = 0x00050003u;             /* x = 3, y = 5 */
        w->vgpr[5][lane] = 0xaaaaaaaau;
        w->vgpr[6][lane] = 0xc0003c00u;             /* 1.0, -2.0 */
        w->vgpr[7][lane] = 0x12347fffu;
    }
}

static void test_image_a16_d16(void)
{
    static const uint32_t load[] = {
        0xf0000f08u, 0xc0000604u,   /* image_load v[6:7], v4, s[0:7] a16 d16 */
        0xbf810000u,
    };
    static const uint32_t store[] = {
        0xf0200f08u, 0xc0000604u,   /* image_store v[6:7], v4, s[0:7] a16 d16 */
        0xbf810000u,
    };
    g_autofree Wave *w = g_new0(Wave, 1);
    uint32_t texel[4] = { 0x3f800000u, 0xc0000000u, 0x80000000u, 0x7f800000u };

    memcpy(image_at.texel, texel, sizeof(texel));
    image_format = 77;                              /* 32_32_32_32_FLOAT */
    run_code(load, G_N_ELEMENTS(load), w, 1, setup_image);
    g_assert_cmpuint(image_at.x, ==, 3);
    g_assert_cmpuint(image_at.y, ==, 5);
    g_assert_cmphex(w->vgpr[6][0], ==, 0xc0003c00u);
    g_assert_cmphex(w->vgpr[7][0], ==, 0x7c008000u);
    g_assert_cmphex(w->vgpr[5][0], ==, 0xaaaaaaaau);

    memset(&image_at, 0, sizeof(image_at));
    run_code(store, G_N_ELEMENTS(store), w, 1, setup_image);
    g_assert_cmpuint(image_at.x, ==, 3);
    g_assert_cmpuint(image_at.y, ==, 5);
    g_assert_cmphex(image_at.data[0], ==, 0x3f800000u);
    g_assert_cmphex(image_at.data[1], ==, 0xc0000000u);
    g_assert_cmphex(image_at.data[2], ==, 0x7fffe000u);
}

static void setup_16bit(Wave *w)
{
    uint32_t lane;

    for (lane = 0; lane < w->lanes; lane++) {
        w->vgpr[1][lane] = 0x40003c00u;         /* {2.0, 1.0} */
        w->vgpr[2][lane] = 0x44004200u;         /* {4.0, 3.0} */
        w->vgpr[3][lane] = 0xaaaaaaaau;
        w->vgpr[4][lane] = lane;
    }
    w->sgpr[0] = 0x76543210u;                   /* lane n ... */
    w->sgpr[1] = 0x01234567u;                   /* ... and lanes 8 + n */
}

static void test_ds_min_max_f32(void)
{
    const uint32_t code[] = { 0xd8480000, 0x00000100, 0xd84c0004, 0x00000100 };
    g_autofree Wave *w = g_new0(Wave, 1);
    uint8_t lds[8] = { 0 };
    char err[128];
    ShaderCtx c = { .lds = lds, .lds_size = sizeof(lds),
                    .err = err, .err_len = sizeof(err) };

    w->lanes = 3;
    w->exec = 7;
    w->vgpr[1][0] = 0xbf800000; /* -1 */
    w->vgpr[1][1] = 0xc0000000; /* -2 */
    w->vgpr[1][2] = 0x3f800000; /*  1 */
    for (unsigned pc = 0; pc < ARRAY_SIZE(code); pc += 2) {
        RdnaInsn in;

        g_assert_true(rdna_decode_insn(code, ARRAY_SIZE(code), pc, &in,
                                       err, sizeof(err)));
        g_assert_cmpint(in.kind, ==, RDNA_K_DS);
        g_assert_true(exec_ds(&c, w, &in));
    }
    g_assert_cmphex((uint32_t)ldl_le_p(lds), ==, 0xc0000000u);
    g_assert_cmphex(ldl_le_p(lds + 4), ==, 0x3f800000);
}

static void test_ds_b128(void)
{
    /* ds_write_b128 v1, v[4:7] and ds_read_b128 v[8:11], v1, offset 16 */
    const uint32_t code[] = { 0xdb7c0010, 0x00000401, 0xdbfc0010, 0x08000001 };
    g_autofree Wave *w = g_new0(Wave, 1);
    uint8_t lds[64] = { 0 };
    char err[128];
    ShaderCtx c = { .lds = lds, .lds_size = sizeof(lds),
                    .err = err, .err_len = sizeof(err) };

    w->lanes = 2;
    w->exec = 1;
    w->vgpr[1][0] = 16;
    for (unsigned i = 0; i < 4; i++) {
        w->vgpr[4 + i][0] = 0x12340000 + i;
        w->vgpr[4 + i][1] = UINT32_MAX;
    }
    for (unsigned pc = 0; pc < ARRAY_SIZE(code); pc += 2) {
        RdnaInsn in;

        g_assert_true(rdna_decode_insn(code, ARRAY_SIZE(code), pc, &in,
                                       err, sizeof(err)));
        g_assert_cmpint(in.kind, ==, RDNA_K_DS);
        g_assert_true(exec_ds(&c, w, &in));
    }
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(ldl_le_p(lds + 32 + 4 * i), ==, 0x12340000 + i);
        g_assert_cmphex(w->vgpr[8 + i][0], ==, 0x12340000 + i);
        g_assert_cmphex(ldl_le_p(lds + 16 + 4 * i), ==, 0);
    }
}

/* 16-bit results keep the other half; compares and permlane follow lanes. */
static void test_wave_16bit(void)
{
    static const uint32_t code[] = {
        0x64060501u,                /* v_add_f16 v3, v1, v2 */
        0xd5324005u, 0x00020501u,   /* v_add_f16 v5.h, v1.l, v2.l */
        0x7e0c1701u,                /* v_cvt_f32_f16 v6, v1 ... */
        0xd58b0807u, 0x00000101u,   /* v_cvt_f32_f16 v7, v1.h */
        0xd4c9080au, 0x00020501u,   /* v_cmp_lt_f16 s10, v1.h, v2.l */
        0xd7770008u, 0x00040104u,   /* v_permlane16_b32 v8, v4, s0, s1 */
        0xbf810000u,
    };
    g_autofree Wave *w = g_new0(Wave, 1);

    run_code(code, G_N_ELEMENTS(code), w, 32, setup_16bit);
    g_assert_cmphex(w->vgpr[3][0], ==, 0xaaaa4400u);    /* 1 + 3 */
    g_assert_cmphex(w->vgpr[5][0], ==, 0x44000000u);    /* 1 + 3, high */
    g_assert_cmphex(w->vgpr[6][0], ==, 0x3f800000u);
    g_assert_cmphex(w->vgpr[7][0], ==, 0x40000000u);
    g_assert_cmphex(w->sgpr[10], ==, 0xffffffffu);      /* 2 < 3 */
    g_assert_cmpuint(w->vgpr[8][3], ==, 3);
    g_assert_cmpuint(w->vgpr[8][11], ==, 4);            /* row nibble 3 of s1 */
    g_assert_cmpuint(w->vgpr[8][19], ==, 19);
}

/* v_interp_mov picks P10, P20 or P0; the f16 forms interpolate halves. */
/* -------------------------------------------- sampling, gather and atomics */

/* T#, S# and per lane address registers (v4 up) of the next image program. */
static struct {
    uint32_t t[8], s[4], addr[4][13];
} tex;

/* A descriptor of `type` at TEST_MEM with `levels` mip levels. */
static void tex_image(uint32_t type, uint32_t format, uint32_t width,
                      uint32_t height, uint32_t depth, uint32_t base_array,
                      uint32_t levels)
{
    memset(&tex, 0, sizeof(tex));
    tex.t[0] = TEST_MEM >> 8;
    tex.t[1] = format << 20 | ((width - 1u) & 3u) << 30;
    tex.t[2] = (width - 1u) >> 2 | (height - 1u) << 14;
    tex.t[3] = type << 28 | (levels - 1u) << 16 | 0xfacu;
    tex.t[4] = (depth - 1u) | base_array << 16;
    tex.t[5] = (levels - 1u) << 4;
    /* clamp to edge, point filter, point mip, any LOD */
    tex.s[0] = 2u | 2u << 3 | 2u << 6;
    tex.s[1] = 0xfffu << 12;
    tex.s[2] = 1u << 26;
}

/* The same address in all four lanes. */
static void tex_addr(const uint32_t *values, uint32_t n)
{
    for (uint32_t lane = 0; lane < 4u; lane++) {
        memcpy(tex.addr[lane], values, n * sizeof(*values));
    }
}

#define TEX_ADDR(...) do { \
    const uint32_t v_[] = { __VA_ARGS__ }; \
    tex_addr(v_, G_N_ELEMENTS(v_)); \
} while (0)

static void setup_tex(Wave *w)
{
    memcpy(&w->sgpr[0], tex.t, sizeof(tex.t));
    memcpy(&w->sgpr[8], tex.s, sizeof(tex.s));
    for (uint32_t lane = 0; lane < w->lanes; lane++) {
        for (uint32_t i = 0; i < 13u; i++) {
            w->vgpr[4u + i][lane] = tex.addr[lane & 3u][i];
        }
        for (uint32_t i = 0; i < 4u; i++) {
            w->vgpr[20u + i][lane] = 0xaaaaaaaau;
        }
    }
}

#define MIMG_A16 (1u << 30)
#define MIMG_D16 (1u << 31)
#define MIMG_GLC (1u << 13)

/*
 * image op v[20:], v[4:], s[0:7], s[8:11], run on a quad.  `quad` makes it a
 * pixel shader's, with implicit derivatives.
 */
static void run_image(Wave *w, uint32_t op, uint32_t dim, uint32_t dmask,
                      uint32_t flags, bool quad)
{
    static const uint32_t interp[WAVE_MAX][4];
    uint32_t code[] = {
        0xf0000000u | (op & 0x7fu) << 18 | op >> 7 | dmask << 8 | dim << 3 |
        (flags & MIMG_GLC),
        0x00401404u | (flags & (MIMG_A16 | MIMG_D16)),
        0xbf810000u,
    };
    RdnaInsn insns[G_N_ELEMENTS(code)];
    int32_t index[G_N_ELEMENTS(code)];
    ShaderProgram p = { .addr = TEST_MEM, .nwords = G_N_ELEMENTS(code),
                        .index_of_pc = index, .insns = insns };
    char err[128] = { 0 };
    ShaderCtx ctx = { .err = err, .err_len = sizeof(err),
                      .interp = quad ? (const void *)interp : NULL };
    int n = rdna_decode_program(code, p.nwords, insns, p.nwords,
                                err, sizeof(err));

    g_assert_cmpint(n, ==, 2);
    g_assert_cmpint(insns[0].kind, ==, RDNA_K_IMAGE);
    p.ninsns = n;
    memset(index, 0xff, sizeof(index));
    for (int i = 0; i < n; i++) {
        index[insns[i].pc] = i;
    }
    wave_init(w, &p, 4, 4);
    setup_tex(w);
    if (run_wave(&ctx, &p, w) != WAVE_END) {
        g_error("%s", err);
    }
}

/* x + 10 y + 100 slice + 1000 mip */
static uint32_t texel_position(uint32_t x, uint32_t y, uint32_t slice,
                               uint32_t mip)
{
    return as_u32((float)(x + 10u * y + 100u * slice + 1000u * mip));
}

/* 0.25 left of x = 4, 0.75 from there on */
static uint32_t texel_step(uint32_t x, uint32_t y, uint32_t slice,
                           uint32_t mip)
{
    return as_u32(x < 4u ? 0.25f : 0.75f);
}

#define F(v) as_u32(v)
#define H(v) ((uint32_t)rdna_f32_to_f16((v), false))

static float sample_red(Wave *w, uint32_t op, uint32_t dim)
{
    run_image(w, op, dim, 0x1u, 0, false);
    return as_f32(w->vgpr[20][0]);
}

static void test_image_sample_lod(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);

    image_at.fn = texel_position;
    tex_image(9, 22, 8, 8, 1, 0, 4);

    TEX_ADDR(F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x20, 1), ==, 44);    /* sample */
    g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, 44);    /* sample_lz */

    TEX_ADDR(F(0.5f), F(0.5f), F(1.0f));
    g_assert_cmpfloat(sample_red(w, 0x24, 1), ==, 1022);  /* sample_l */
    g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, 44);    /* lz ignores it */
    tex.s[2] |= 0x100u;                                   /* S# bias +1 */
    g_assert_cmpfloat(sample_red(w, 0x24, 1), ==, 2011);
    tex.s[2] &= ~0x3fffu;
    tex.s[1] = 0x100u | 0x200u << 12;                     /* LOD 1..2 */
    g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, 1022);
    tex.s[1] = 0xfffu << 12;
    tex.s[2] = 2u << 26;                                  /* linear mips */
    TEX_ADDR(F(0.5f), F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x24, 1), ==, 533);
    tex.s[2] = 0;                                         /* no mips */
    g_assert_cmpfloat(sample_red(w, 0x24, 1), ==, 44);
    tex.s[2] = 1u << 26;

    /* bias | s t: outside a pixel shader the computed LOD is 0 */
    TEX_ADDR(F(2.0f), F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x25, 1), ==, 2011);
    /* s t clamp: _cl is a minimum LOD */
    TEX_ADDR(F(0.5f), F(0.5f), F(2.0f));
    g_assert_cmpfloat(sample_red(w, 0x21, 1), ==, 2011);

    /* derivatives: d(s,t)/dh, d(s,t)/dv, s, t; 2 texels per pixel */
    TEX_ADDR(F(0.25f), F(0), F(0), F(0.25f), F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x22, 1), ==, 1022);
    g_assert_cmpfloat(sample_red(w, 0x68, 1), ==, 1022);  /* _cd */
    /* the same as G16 halves, two per register */
    TEX_ADDR(H(0.25f), H(0.25f) << 16, F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0xa2, 1), ==, 1022);
    /* and as A16, coordinates included */
    TEX_ADDR(H(0.25f), H(0.25f) << 16, H(0.5f) | H(0.5f) << 16);
    run_image(w, 0x22, 1, 0x1u, MIMG_A16, false);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 1022);
    /* A16 bias in the low half of its own register */
    TEX_ADDR(H(1.0f) | 0x1234u << 16, H(0.5f) | H(0.25f) << 16);
    run_image(w, 0x25, 1, 0x1u, MIMG_A16, false);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 1012);

    /* offset | s t: x - 1, y + 2 */
    TEX_ADDR(0x023fu, F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x37, 1), ==, 63);
    /* offset | bias | s t */
    TEX_ADDR(0x023fu, F(1.0f), F(0.5f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x35, 1), ==, 1031);
    image_at.fn = NULL;
}

static void test_image_sample_implicit(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);
    static const float at[4][2] = {
        { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f },
        { 0.75f, 0.75f },
    };

    image_at.fn = texel_position;
    tex_image(9, 22, 8, 8, 1, 0, 4);
    for (uint32_t lane = 0; lane < 4u; lane++) {
        tex.addr[lane][0] = F(at[lane][0]);
        tex.addr[lane][1] = F(at[lane][1]);
    }
    /* half the image per pixel: 4 texels, LOD 2 */
    run_image(w, 0x20, 1, 0x3u, 0, true);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 2000);
    g_assert_cmpfloat(as_f32(w->vgpr[20][1]), ==, 2001);
    g_assert_cmpfloat(as_f32(w->vgpr[20][2]), ==, 2010);
    g_assert_cmpfloat(as_f32(w->vgpr[20][3]), ==, 2011);
    g_assert_cmpfloat(as_f32(w->vgpr[21][3]), ==, 2);

    /* get_lod: x the level accessed, y the computed LOD */
    run_image(w, 0x60, 1, 0x3u, 0, true);
    g_assert_cmpfloat(as_f32(w->vgpr[20][1]), ==, 2);
    g_assert_cmpfloat(as_f32(w->vgpr[21][1]), ==, 2);
    tex.s[2] |= 0x80u;                                    /* bias +0.5 */
    tex.s[1] = 0xfffu << 12;
    run_image(w, 0x60, 1, 0x3u, 0, true);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 2);     /* nearest of 2.5 */
    g_assert_cmpfloat(as_f32(w->vgpr[21][0]), ==, 2.5f);
    image_at.fn = NULL;
}

static void test_image_sample_compare(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);

    image_at.fn = texel_step;
    tex_image(9, 22, 8, 8, 1, 0, 1);
    tex.s[0] |= 1u << 12;                                 /* func: less */
    tex.s[2] |= 1u << 20 | 1u << 22;                      /* bilinear */
    /*
     * compare value | s t, three quarters of the way from 0.25 to 0.75.
     * Filtering first would compare 0.4 with 0.625 and give 1.
     */
    TEX_ADDR(F(0.4f), F(0.53125f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x2f, 1), ==, 0.75f);
    TEX_ADDR(F(0.8f), F(0.53125f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x2f, 1), ==, 0);
    TEX_ADDR(F(0.5f), F(0.5f), F(0.5f));
    run_image(w, 0x2f, 1, 0xfu, 0, false);
    for (uint32_t i = 0; i < 4u; i++) {
        g_assert_cmpfloat(as_f32(w->vgpr[20 + i][0]), ==, 0.5f);
    }
    tex.s[0] = (tex.s[0] & ~0x7000u) | 4u << 12;          /* greater */
    TEX_ADDR(F(0.5f), F(0.75f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x2f, 1), ==, 0);
    TEX_ADDR(F(0.9f), F(0.75f), F(0.5f));
    g_assert_cmpfloat(sample_red(w, 0x2f, 1), ==, 1);

    /* gather4_c_lz: a compare result per texel of the footprint */
    tex.s[0] = (tex.s[0] & ~0x7000u) | 1u << 12;
    TEX_ADDR(F(0.5f), F(0.5f), F(0.5f));
    run_image(w, 0x4f, 1, 0x1u, 0, false);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 0);     /* (3, 4) */
    g_assert_cmpfloat(as_f32(w->vgpr[21][0]), ==, 1);     /* (4, 4) */
    g_assert_cmpfloat(as_f32(w->vgpr[22][0]), ==, 1);     /* (4, 3) */
    g_assert_cmpfloat(as_f32(w->vgpr[23][0]), ==, 0);     /* (3, 3) */
    image_at.fn = NULL;
}

static void test_image_sample_wrap(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);
    static const struct {
        uint32_t mode;
        float left, right;          /* x at u = -1/16 and 1 + 3/16 */
    } cases[] = {
        { 0, 7, 1 }, { 1, 0, 6 }, { 2, 0, 7 }, { 3, 0, 7 },
    };

    image_at.fn = texel_position;
    tex_image(9, 22, 8, 8, 1, 0, 1);
    for (uint32_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        tex.s[0] = cases[i].mode | 2u << 3;
        TEX_ADDR(F(-0.0625f), F(0));
        g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, cases[i].left);
        TEX_ADDR(F(1.1875f), F(0));
        g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, cases[i].right);
    }
    tex.s[0] = 6u | 6u << 3;                    /* border */
    TEX_ADDR(F(-0.0625f), F(0.5f));
    for (uint32_t border = 0; border < 3u; border++) {
        tex.s[3] = border << 30;
        run_image(w, 0x27, 1, 0x9u, 0, false);
        g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, border == 2u);
        g_assert_cmpfloat(as_f32(w->vgpr[21][0]), ==, border != 0);
    }
    tex.s[0] = 2u | 2u << 3 | 1u << 15;         /* unnormalised */
    TEX_ADDR(F(5.5f), F(2.5f));
    g_assert_cmpfloat(sample_red(w, 0x27, 1), ==, 25);
    image_at.fn = NULL;
}

static void test_image_gather(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);

    image_at.fn = texel_position;
    tex_image(9, 22, 8, 8, 1, 0, 4);
    /* (0,1) (1,1) (1,0) (0,0) of the footprint at the middle */
    TEX_ADDR(F(0.5f), F(0.5f));
    run_image(w, 0x47, 1, 0x1u, 0, false);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 43);
    g_assert_cmpfloat(as_f32(w->vgpr[21][0]), ==, 44);
    g_assert_cmpfloat(as_f32(w->vgpr[22][0]), ==, 34);
    g_assert_cmpfloat(as_f32(w->vgpr[23][0]), ==, 33);
    run_image(w, 0x40, 1, 0x8u, 0, false);              /* alpha */
    g_assert_cmpfloat(as_f32(w->vgpr[23][0]), ==, 1);
    run_image(w, 0x47, 1, 0x1u, MIMG_D16, false);       /* packed halves */
    g_assert_cmphex(w->vgpr[20][0], ==, H(43) | H(44) << 16);
    g_assert_cmphex(w->vgpr[21][0], ==, H(34) | H(33) << 16);
    g_assert_cmphex(w->vgpr[22][0], ==, 0xaaaaaaaau);

    /* offset | s t */
    TEX_ADDR(0x0101u, F(0.5f), F(0.5f));
    run_image(w, 0x57, 1, 0x1u, 0, false);
    g_assert_cmpfloat(as_f32(w->vgpr[23][0]), ==, 44);
    /* gather4_l: s t lod, the footprint of level 1 */
    TEX_ADDR(F(0.5f), F(0.5f), F(1.0f));
    run_image(w, 0x44, 1, 0x1u, 0, false);
    g_assert_cmpfloat(as_f32(w->vgpr[23][0]), ==, 1011);
    image_at.fn = NULL;
}

static void test_image_dimensions(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);

    image_at.fn = texel_position;

    tex_image(8, 22, 8, 1, 1, 0, 1);                    /* 1D: s */
    TEX_ADDR(F(0.5f), F(100.0f));
    g_assert_cmpfloat(sample_red(w, 0x27, 0), ==, 4);

    tex_image(12, 22, 8, 1, 4, 1, 1);                   /* 1D array: s slice */
    TEX_ADDR(F(0.5f), F(1.5f));
    g_assert_cmpfloat(sample_red(w, 0x27, 4), ==, 304);

    tex_image(13, 22, 8, 8, 6, 1, 1);                   /* 2D array */
    TEX_ADDR(F(0.5f), F(0.5f), F(1.5f));
    g_assert_cmpfloat(sample_red(w, 0x27, 5), ==, 344);
    TEX_ADDR(F(0.5f), F(0.5f), F(50.0f));
    g_assert_cmpfloat(sample_red(w, 0x27, 5), ==, 544); /* last layer */
    TEX_ADDR(F(0.5f), F(0.5f), F(-3.0f));
    g_assert_cmpfloat(sample_red(w, 0x27, 5), ==, 144);

    tex_image(10, 22, 8, 8, 8, 0, 1);                   /* 3D */
    TEX_ADDR(F(0.5f), F(0.5f), F(0.25f));
    g_assert_cmpfloat(sample_red(w, 0x27, 2), ==, 244);

    /* cube: s + 1.5, t + 1.5 as v_cubema gives them, face + 8 * layer */
    tex_image(11, 22, 8, 8, 12, 0, 1);
    TEX_ADDR(F(1.25f), F(1.75f), F(11.0f));
    g_assert_cmpfloat(sample_red(w, 0x27, 3), ==, 962);

    /* load and load_mip */
    tex_image(13, 22, 8, 8, 6, 1, 3);
    TEX_ADDR(3, 2, 4);
    g_assert_cmpfloat(sample_red(w, 0x00, 5), ==, 523);
    TEX_ADDR(3, 2, 4, 1);
    g_assert_cmpfloat(sample_red(w, 0x01, 5), ==, 1523);
    TEX_ADDR(3u | 2u << 16, 4u | 1u << 16);
    run_image(w, 0x01, 5, 0x1u, MIMG_A16, false);
    g_assert_cmpfloat(as_f32(w->vgpr[20][0]), ==, 1523);
    image_at.fn = NULL;
}

static void test_image_resinfo(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);
    static const struct {
        uint32_t type, dim, x, y, z;
    } cases[] = {
        { 8, 0, 8, 1, 1 },          /* 1D, mip 1 */
        { 12, 4, 8, 4, 5 },         /* 1D array: y layers */
        { 9, 1, 8, 4, 1 },
        { 13, 5, 8, 4, 4 },         /* 2D array: z layers from BASE_ARRAY */
        { 11, 3, 8, 4, 4 },         /* cube: z faces */
        { 10, 2, 8, 4, 2 },         /* 3D: depth mipped */
    };

    for (uint32_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        uint32_t type = cases[i].type;

        tex_image(type, 22, 16, type == 8u || type == 12u ? 1 : 8,
                  type >= 10u ? 5 : 1, type >= 11u ? 1 : 0, 4);
        TEX_ADDR(1);
        run_image(w, 0x0e, cases[i].dim, 0xfu, 0, false);
        g_assert_cmpuint(w->vgpr[20][0], ==, cases[i].x);
        g_assert_cmpuint(w->vgpr[21][0], ==, cases[i].y);
        g_assert_cmpuint(w->vgpr[22][0], ==, cases[i].z);
        g_assert_cmpuint(w->vgpr[23][0], ==, 4);
    }
}

/* image atomic v[vdata:], v[4:], s[0:7] 2D, on a quad. */
static void run_atomic(Wave *w, uint32_t op, uint32_t dmask, bool glc,
                       uint32_t vdata)
{
    uint32_t code[] = {
        0xf0000000u | op << 18 | dmask << 8 | 1u << 3 | (uint32_t)glc << 13,
        0x00000004u | vdata << 8,
        0xbf810000u,
    };

    run_code(code, G_N_ELEMENTS(code), w, 4, setup_tex);
}

static void test_image_atomics(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);
    /* lane n runs after lane n - 1 on the same texel */
    static const struct {
        uint32_t op, start, data[4], cmp[4], seen[4], end;
    } cases[] = {
        { 0x0f, 5, { 1, 2, 3, 4 }, { 0 }, { 5, 1, 2, 3 }, 4 },   /* swap */
        { 0x10, 5, { 7, 8, 9, 1 }, { 5, 5, 7, 7 },
          { 5, 7, 7, 9 }, 9 },                                  /* cmpswap */
        { 0x11, 5, { 1, 2, 3, 4 }, { 0 }, { 5, 6, 8, 11 }, 15 },  /* add */
        { 0x12, 20, { 1, 2, 3, 4 }, { 0 }, { 20, 19, 17, 14 }, 10 },
        { 0x14, 5, { 9, ~0u, 3, 4 }, { 0 },
          { 5, 5, ~0u, ~0u }, ~0u },                            /* smin */
        { 0x15, 5, { 9, ~0u, 3, 4 }, { 0 }, { 5, 5, 5, 3 }, 3 },  /* umin */
        { 0x16, 5, { 9, ~0u, 3, 4 }, { 0 }, { 5, 9, 9, 9 }, 9 },  /* smax */
        { 0x17, 5, { 9, ~0u, 3, 4 }, { 0 },
          { 5, 9, ~0u, ~0u }, ~0u },                            /* umax */
        { 0x18, 0xff, { 0xf0, 0x33, 0xff, 0x10 }, { 0 },
          { 0xff, 0xf0, 0x30, 0x30 }, 0x10 },                   /* and */
        { 0x19, 1, { 2, 4, 8, 16 }, { 0 }, { 1, 3, 7, 15 }, 31 },
        { 0x1a, 1, { 3, 3, 1, 0 }, { 0 }, { 1, 2, 1, 0 }, 0 },    /* xor */
        { 0x1b, 1, { 2, 2, 2, 2 }, { 0 }, { 1, 2, 0, 1 }, 2 },    /* inc */
        { 0x1c, 1, { 2, 2, 2, 2 }, { 0 }, { 1, 0, 2, 1 }, 0 },    /* dec */
    };

    tex_image(9, 20, 8, 8, 1, 0, 1);
    for (uint32_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        for (uint32_t glc = 0; glc < 2u; glc++) {
            uint32_t cell = cases[i].start;
            uint32_t dmask = cases[i].op == 0x10 ? 0x3u : 0x1u;

            image_at.cell = &cell;
            for (uint32_t lane = 0; lane < 4u; lane++) {
                tex.addr[lane][0] = 2;
                tex.addr[lane][1] = 3;
                tex.addr[lane][4] = cases[i].data[lane];    /* v8 */
                tex.addr[lane][5] = cases[i].cmp[lane];     /* v9 */
            }
            run_atomic(w, cases[i].op, dmask, glc, 8);
            g_assert_cmphex(cell, ==, cases[i].end);
            for (uint32_t lane = 0; lane < 4u; lane++) {
                g_assert_cmphex(w->vgpr[8][lane], ==,
                                glc ? cases[i].seen[lane]
                                    : cases[i].data[lane]);
            }
            image_at.cell = NULL;
        }
    }
}

static void test_image_atomics_float(void)
{
    g_autofree Wave *w = g_new0(Wave, 1);
    static const struct {
        uint32_t op;
        float start, data[4], cmp, end;
    } cases[] = {
        /* fcmpswap: -0.0 equals 0.0 */
        { 0x1d, -0.0f, { 1, 2, 3, 4 }, 0.0f, 1 },
        { 0x1e, 5, { 7, -1, 3, 0 }, 0, -1 },            /* fmin */
        { 0x1f, 5, { 7, -1, 9, 0 }, 0, 9 },             /* fmax */
    };

    tex_image(9, 22, 8, 8, 1, 0, 1);
    for (uint32_t i = 0; i < G_N_ELEMENTS(cases); i++) {
        uint32_t cell = as_u32(cases[i].start);

        image_at.cell = &cell;
        for (uint32_t lane = 0; lane < 4u; lane++) {
            tex.addr[lane][0] = 2;
            tex.addr[lane][1] = 3;
            tex.addr[lane][4] = F(cases[i].data[lane]);
            tex.addr[lane][5] = F(cases[i].cmp);
        }
        run_atomic(w, cases[i].op, cases[i].op == 0x1d ? 0x3u : 0x1u, 1, 8);
        g_assert_cmpfloat(as_f32(cell), ==, cases[i].end);
        g_assert_cmphex(w->vgpr[8][0], ==, F(cases[i].start));
        image_at.cell = NULL;
    }
}

static void test_interp_parameters(void)
{
    static const uint32_t code[] = {
        0xc80a0000u,                /* v_interp_mov_f32 v2, p10, attr0.x */
        0xc80e0001u,                /* v_interp_mov_f32 v3, p20, attr0.x */
        0xc8120002u,                /* v_interp_mov_f32 v4, p0, attr0.x */
    };
    static const uint32_t f16[] = {
        0xd7420005u, 0x00020100u,   /* v_interp_p1ll_f16 v5, v0, attr0.x.h */
        0xd75a0006u, 0x04160300u,   /* v_interp_p2_f16 v6, v1, attr0.x.h, v5 */
    };
    g_autofree uint32_t (*vert)[WAVE_MAX][4] = g_malloc0(sizeof(*vert) * 96u);
    g_autofree uint32_t (*interp)[WAVE_MAX][4] = g_malloc0(sizeof(*interp) * 32u);
    g_autofree Wave *w = g_new0(Wave, 1);
    ShaderCtx ctx = { .vert = (const uint32_t (*)[WAVE_MAX][4])vert,
                      .interp = (const uint32_t (*)[WAVE_MAX][4])interp };
    RdnaInsn insn;
    char err[128];
    uint32_t i;

    w->lanes = 1;
    w->exec = 1;
    vert[0][0][0] = 0x3f800000u;                /* 1.0 */
    vert[32][0][0] = 0x40800000u;               /* 4.0 */
    vert[64][0][0] = 0x41200000u;               /* 10.0 */
    for (i = 0; i < G_N_ELEMENTS(code); i++) {
        g_assert_true(rdna_decode_insn(&code[i], 1, 0, &insn,
                                       err, sizeof(err)));
        g_assert_true(exec_interp(&ctx, w, &insn));
    }
    g_assert_cmphex(w->vgpr[2][0], ==, 0x40400000u);    /* 3.0 */
    g_assert_cmphex(w->vgpr[3][0], ==, 0x41100000u);    /* 9.0 */
    g_assert_cmphex(w->vgpr[4][0], ==, 0x3f800000u);

    /* high halves 1.0, 2.0 and 3.0; I = J = 0.5 */
    vert[0][0][0] = 0x3c000000u;
    vert[32][0][0] = 0x40000000u;
    vert[64][0][0] = 0x42000000u;
    w->vgpr[0][0] = w->vgpr[1][0] = 0x3f000000u;
    w->vgpr[6][0] = 0x12345678u;
    for (i = 0; i < 4u; i += 2u) {
        g_assert_true(rdna_decode_insn(&f16[i], 2, 0, &insn,
                                       err, sizeof(err)));
        g_assert_true(exec_interp(&ctx, w, &insn));
    }
    g_assert_cmphex(w->vgpr[5][0], ==, 0x3fc00000u);    /* 1 + 0.5 */
    g_assert_cmphex(w->vgpr[6][0], ==, 0x12344100u);    /* + 0.5 * 2 */
}

/* ----------------------------------------- docs/analysis/shader-coverage.md */

/*
 * The document's table of what is missing is computed here, so that it stays
 * true: every opcode of every encoding goes through the decoder, this
 * interpreter and the SPIR-V translator.  Opcode names come from the list at
 * the end of the document (the RDNA2 ISA manual's tables).  After a change of
 * coverage, run the test with PROSPERO_WRITE_COVERAGE=1 to rewrite it.
 */
typedef enum CovFamily {
    COV_SOP2, COV_SOPK, COV_SOP1, COV_SOPC, COV_SOPP, COV_SMEM, COV_VOP2,
    COV_VOP1, COV_VOPC, COV_VOP3, COV_VOP3P, COV_VINTERP, COV_DS, COV_MUBUF,
    COV_MTBUF, COV_MIMG, COV_EXP, COV_FLAT, COV_SCRATCH, COV_GLOBAL,
    COV_FAMILIES,
} CovFamily;

static const struct {
    const char *name;
    uint32_t first, end;        /* the opcode values the encoding can hold */
} cov_family[COV_FAMILIES] = {
    [COV_SOP2] = { "SOP2", 0, 0x60 }, [COV_SOPK] = { "SOPK", 0, 0x1d },
    [COV_SOP1] = { "SOP1", 0, 0x100 }, [COV_SOPC] = { "SOPC", 0, 0x80 },
    [COV_SOPP] = { "SOPP", 0, 0x80 }, [COV_SMEM] = { "SMEM", 0, 0x100 },
    [COV_VOP2] = { "VOP2", 0, 0x3e }, [COV_VOP1] = { "VOP1", 0, 0x100 },
    [COV_VOPC] = { "VOPC", 0, 0x100 }, [COV_VOP3] = { "VOP3", 0x140, 0x400 },
    [COV_VOP3P] = { "VOP3P", 0, 0x80 }, [COV_VINTERP] = { "VINTERP", 0, 4 },
    [COV_DS] = { "DS", 0, 0x100 }, [COV_MUBUF] = { "MUBUF", 0, 0x100 },
    [COV_MTBUF] = { "MTBUF", 0, 16 }, [COV_MIMG] = { "MIMG", 0, 0x100 },
    [COV_EXP] = { "EXP", 0, 64 }, [COV_FLAT] = { "FLAT", 0, 0x80 },
    [COV_SCRATCH] = { "SCRATCH", 0, 0x80 },
    [COV_GLOBAL] = { "GLOBAL", 0, 0x80 },
};

/* The instruction words of opcode `op`; w[1] is 0 where one dword is enough. */
static void cov_encode(CovFamily f, uint32_t op, uint32_t w[2])
{
    w[1] = 0;
    switch (f) {
    case COV_SOP2:                      /* s20, s0, s2 */
        w[0] = 0x80000000u | op << 23 | 20u << 16 | 2u << 8;
        break;
    case COV_SOPK:
        w[0] = 0xb0000000u | op << 23 | 20u << 16;
        break;
    case COV_SOP1:
        w[0] = 0xbe800000u | 20u << 16 | op << 8;
        break;
    case COV_SOPC:
        w[0] = 0xbf000000u | op << 16 | 2u << 8;
        break;
    case COV_SOPP:
        w[0] = 0xbf800000u | op << 16;
        break;
    case COV_SMEM:                      /* s20, s[0:], null offset */
        w[0] = 0xf4000000u | op << 18 | 20u << 6;
        w[1] = 0x7du << 25;
        break;
    case COV_VOP2:                      /* v20, v0, v2 */
        w[0] = op << 25 | 20u << 17 | 2u << 9 | 256u;
        break;
    case COV_VOP1:
        w[0] = 0x7e000000u | 20u << 17 | op << 9 | 256u;
        break;
    case COV_VOPC:
        w[0] = 0x7c000000u | op << 17 | 2u << 9 | 256u;
        break;
    case COV_VOP3:                      /* v20, v0, v2, v4 */
        w[0] = 0xd4000000u | op << 16 | 20u;
        w[1] = 256u | 258u << 9 | 260u << 18;
        break;
    case COV_VOP3P:
        w[0] = 0xcc000000u | op << 16 | 20u;
        w[1] = 256u | 258u << 9 | 260u << 18 | 3u << 27;
        break;
    case COV_VINTERP:                   /* v20, v0, attribute 0.x */
        w[0] = 0xc8000000u | 20u << 18 | op << 16;
        break;
    case COV_DS:                        /* vdst v20, addr v0, data v2, v4 */
        w[0] = 0xd8000000u | op << 18;
        w[1] = 2u << 8 | 4u << 16 | 20u << 24;
        break;
    case COV_MUBUF:                     /* v20, v1 idxen, s[0:3], offset 0 */
        w[0] = 0xe0000000u | (op & 0x7fu) << 18 | (op >> 7) << 25 | 1u << 13;
        w[1] = 1u | 20u << 8 | 128u << 24;
        break;
    case COV_MTBUF:
        w[0] = 0xe8000000u | 22u << 19 | (op & 7u) << 16 | 1u << 13;
        w[1] = 1u | 20u << 8 | (op >> 3) << 21 | 128u << 24;
        break;
    case COV_MIMG: {                    /* v20, v0, s[0:7], s[8:11], 2D */
        uint32_t dmask = op == 0x10u || op == 0x1du ? 3u
                         : op >= 0x0fu && op <= 0x1fu ? 1u
                         : op >= 0x40u && op < 0x60u ? 1u : 0xfu;
        w[0] = 0xf0000000u | (op & 0x7fu) << 18 | op >> 7 | dmask << 8 |
               1u << 3;
        w[1] = 20u << 8 | 2u << 21;
        break;
    }
    case COV_EXP:                       /* target `op`, v0-v3 */
        w[0] = 0xf8000000u | op << 4 | 0xfu;
        w[1] = 1u << 8 | 2u << 16 | 3u << 24;
        break;
    default: {                          /* FLAT, scratch, global */
        uint32_t seg = f == COV_FLAT ? 0 : f == COV_SCRATCH ? 1u : 2u;
        w[0] = 0xdc000000u | op << 18 | seg << 14;
        /* global: the pointer s[8:9] plus the offset v0 */
        w[1] = 2u << 8 | (f == COV_GLOBAL ? 8u : 0x7du) << 16 | 20u << 24;
        break;
    }
    }
}

typedef struct CovRun {
    uint32_t format;            /* of the T# */
    CovFamily family;
    uint32_t op;
} CovRun;

static CovRun cov_run;

/* Registers that let every handled instruction run without a fault. */
static void cov_setup(Wave *w)
{
    static const uint32_t vsharp[4] = {
        TEST_MEM, 4u << 16, 16, 4 | 5 << 3 | 6 << 6 | 7 << 9 | 22 << 12 |
        1 << 24,
    };
    static const uint32_t ssharp[4] = { 2 | 2 << 3 | 2 << 6, 0xfffu << 12 };
    uint32_t lane, i;

    memcpy(&w->sgpr[0], vsharp, sizeof(vsharp));
    memcpy(&w->sgpr[8], ssharp, sizeof(ssharp));
    if (cov_run.family == COV_SMEM) {
        w->sgpr[1] = 0;
    } else if (cov_run.family == COV_GLOBAL) {
        w->sgpr[8] = TEST_MEM;          /* the pointer; v0 is 0 */
        w->sgpr[9] = 0;
    } else if (cov_run.family == COV_SOP1) {
        w->sgpr[0] = TEST_MEM + 4;      /* s_setpc_b64: the next one */
        w->sgpr[1] = 0;
    } else if (cov_run.family == COV_MIMG) {
        memset(&w->sgpr[0], 0, 8 * 4);
        w->sgpr[0] = TEST_MEM >> 8;
        w->sgpr[1] = cov_run.format << 20 | 3u << 30;
        w->sgpr[2] = 1u | 7u << 14;
        w->sgpr[3] = 9u << 28 | 0xfacu;
        if (cov_run.op == 0xe6u || cov_run.op == 0xe7u) {   /* a BVH */
            w->sgpr[1] = 0;
            w->sgpr[3] = 8u << 28;
        }
    }
    for (lane = 0; lane < w->lanes; lane++) {
        for (i = 0; i < 32u; i++) {
            w->vgpr[i][lane] = 0;
        }
        w->vgpr[2][lane] = 0x3f800000u;
        w->vgpr[4][lane] = 0x40000000u;
        if (cov_run.family == COV_FLAT || cov_run.family == COV_SCRATCH) {
            w->vgpr[0][lane] = TEST_MEM;
        }
    }
}

/* Interpret the program; NULL, or why not. */
static char *cov_cpu(const uint32_t *code, uint32_t nwords)
{
    static const uint32_t interp[32][WAVE_MAX][4], vert[96][WAVE_MAX][4];
    g_autofree ShaderExports *out = g_new0(ShaderExports, 1);
    g_autofree uint8_t *lds = g_malloc0(4096);
    g_autofree Wave *w = g_new0(Wave, 1);
    RdnaInsn insns[4];
    int32_t index[4] = { -1, -1, -1, -1 };
    ShaderProgram p = { .addr = TEST_MEM, .nwords = nwords,
                        .index_of_pc = index, .insns = insns };
    char err[160] = { 0 };
    ShaderCtx ctx = { .err = err, .err_len = sizeof(err), .out = out,
                      .interp = interp, .vert = vert, .lds = lds,
                      .lds_size = 4096 };
    int r;

    /* not rdna_decode_program: its scan for the end stops short of a jump */
    for (uint32_t pc = 0; pc < nwords; pc += insns[p.ninsns++].len) {
        g_assert_true(rdna_decode_insn(code, nwords, pc, &insns[p.ninsns],
                                       err, sizeof(err)));
        index[pc] = p.ninsns;
    }
    wave_init(w, &p, 32, 4);
    cov_setup(w);
    r = run_wave(&ctx, &p, w);
    return r == WAVE_END || r == WAVE_BARRIER ? NULL : g_strdup(err);
}

/* Translate the program for some stage; NULL, or why not. */
static char *cov_vulkan(const uint32_t *code, uint32_t nwords)
{
    static const ProsperoShaderStage stages[] = {
        PROSPERO_STAGE_CS, PROSPERO_STAGE_PS, PROSPERO_STAGE_VS,
    };
    char err[3][256] = { { 0 } };

    for (unsigned i = 0; i < G_N_ELEMENTS(stages); i++) {
        RdnaSpirvOptions opt = {
            .stage = stages[i], .rsrc2 = 16u << 1, .local = { 8, 8, 1 },
            .nparams = 32, .mrt_mask = 0xff, .col_format = 0x99999999u,
        };
        RdnaSpirvModule spv = { 0 };

        /* One complete wave, with a real 512-byte LDS allocation. A DS
         * probe without storage is rejected before the opcode is checked. */
        if (stages[i] == PROSPERO_STAGE_CS) {
            opt.wave64_count = 1;
            opt.rsrc2 |= 1u << 15;
        }
        if (rdna_spirv_compile(code, nwords, &opt, &spv, err[i],
                               sizeof(err[i]))) {
            rdna_spirv_free(&spv);
            return NULL;
        }
    }
    /* "... outside a pixel shader" is about the stage tried, not the opcode */
    return g_strdup(strstr(err[0], "outside") ? err[1] : err[0]);
}

/* A reason without the addresses and words that vary. */
static void cov_reason(GString *s, const char *why)
{
    size_t n = strlen(why);
    const char *cut[] = { " @", " (0x", " (stg" };

    for (unsigned i = 0; i < G_N_ELEMENTS(cut); i++) {
        const char *at = strstr(why, cut[i]);
        if (at && (size_t)(at - why) < n) {
            n = at - why;
        }
    }
    g_string_append_len(s, why, n);
}

static void cov_cell(GString *s, const char *why)
{
    if (!why) {
        g_string_append(s, " yes |");
    } else {
        g_string_append(s, " **no**: ");
        cov_reason(s, why);
        g_string_append(s, " |");
    }
}

/* One program in both backends, as a table row if either refuses it. */
typedef struct CovStatus {
    bool decoded, nop;
    char *cpu, *vulkan;
} CovStatus;

static CovStatus cov_status(const uint32_t words[2])
{
    uint32_t code[4] = { words[0], words[1], 0, 0 };
    CovStatus st = { 0 };
    char err[128];
    RdnaInsn insn;

    if (!rdna_decode_insn(code, 4, 0, &insn, err, sizeof(err)) ||
        insn.kind == RDNA_K_INVALID) {
        return st;
    }
    st.decoded = true;
    st.nop = insn.kind == RDNA_K_NOP;
    code[insn.len] = 0xbf810000u;
    st.cpu = cov_cpu(code, insn.len + 1u);
    st.vulkan = cov_vulkan(code, insn.len + 1u);
    return st;
}

/* The names of one family's opcodes, from "FAMILY: 0=NAME, ..." lines. */
static void cov_names(const char *doc, CovFamily f, char *name[0x400])
{
    g_autofree char *head = g_strdup_printf("\n%s: ", cov_family[f].name);
    const char *at = strstr(doc, head), *end;
    g_autofree char *list = NULL;
    g_auto(GStrv) item = NULL;

    g_assert_nonnull(at);
    at += strlen(head);
    end = strstr(at, "\n\n");
    list = end ? g_strndup(at, end - at) : g_strdup(at);
    item = g_strsplit(list, ",", -1);
    for (unsigned i = 0; item[i]; i++) {
        char *eq = strchr(g_strstrip(item[i]), '=');

        if (eq) {
            const char *rest;
            unsigned long op;

            g_assert_cmpint(qemu_strtoul(item[i], &rest, 10, &op), ==, 0);
            g_assert_cmpuint(op, <, 0x400);
            name[op] = g_strdup(eq + 1);
        }
    }
}

/* Forms that an opcode alone does not show: dimensions, modifiers, formats. */
static void cov_forms(GString *s)
{
    static const struct {
        const char *what;
        CovFamily family;
        uint32_t w[2];
    } forms[] = {
        { "v_mov_b32 with SDWA", COV_VOP1, { 0x7e2802f9, 0x00060600 } },
        { "v_add_f32 with SDWA", COV_VOP2, { 0x062804f9, 0x06060600 } },
        { "v_cmp_eq_u32 with SDWA", COV_VOPC, { 0x7d8404f9, 0x06060000 } },
        { "v_mov_b32 DPP16 quad permute (derivatives)", COV_VOP1,
          { 0x7e2802fa, 0xff005500 } },
        { "v_mov_b32 DPP16 row rotate", COV_VOP1, { 0x7e2802fa, 0xff012100 } },
        { "v_mov_b32 DPP16 row mirror", COV_VOP1, { 0x7e2802fa, 0xff014000 } },
        { "v_mov_b32 DPP8", COV_VOP1, { 0x7e2802e9, 0xfac68800 } },
        { "v_interp_mov_f32 p10 of a smooth attribute", COV_VINTERP,
          { 0xc8520000 } },
        { "global_load_dword through a 64-bit VGPR address", COV_FLAT,
          { 0xdc308000, 0x147d0000 } },
        { "global_load_dword_addtid (the lane number is the offset)",
          COV_GLOBAL, { 0xdc588000, 0x14080000 } },
        { "v_readlane_b32 in a compute shader", COV_VOP3,
          { 0xd7600014, 0x00010100 } },
        { "buffer_load_format_x with offen", COV_MUBUF,
          { 0xe0001000, 0x80001401 } },
        { "buffer_load_format_d16_x", COV_MUBUF,
          { 0xe2002000, 0x80001401 } },
        { "buffer_load_dword, scratch-style offen", COV_MUBUF,
          { 0xe0301000, 0x80001401 } },
        { "s_load_dword with an SGPR offset", COV_SMEM,
          { 0xf4000500, 0x04000000 } },
        { "image_load 1D (a 2D view of height 1)", COV_MIMG,
          { 0xf0000f00, 0x00001400 } },
        { "image_sample 3D", COV_MIMG, { 0xf0800f10, 0x00401400 } },
        { "image_sample cube", COV_MIMG, { 0xf0800f18, 0x00401400 } },
        { "image_sample 2D array", COV_MIMG, { 0xf0800f28, 0x00401400 } },
        { "image_load 3D", COV_MIMG, { 0xf0000f10, 0x00001400 } },
        { "image_load 2D MSAA", COV_MIMG, { 0xf0000f30, 0x00001400 } },
        { "image_load 2D MSAA array", COV_MIMG, { 0xf0000f38, 0x00001400 } },
        { "image_sample 2D MSAA", COV_MIMG, { 0xf0800f30, 0x00401400 } },
        { "image_store 2D D16", COV_MIMG, { 0xf0200f08, 0x80001400 } },
        { "image_store 2D array", COV_MIMG, { 0xf0200f28, 0x00001400 } },
        { "image_store_mip 2D", COV_MIMG, { 0xf0240f08, 0x00001400 } },
        { "image_atomic_add 64-bit (dmask 0x3)", COV_MIMG,
          { 0xf0440308, 0x00001400 } },
    };

    g_string_append(s, "### Forms\n\n| form | CPU | Vulkan |\n|---|---|---|\n");
    for (unsigned i = 0; i < G_N_ELEMENTS(forms); i++) {
        CovStatus st;

        cov_run.family = forms[i].family;
        cov_run.op = 0;
        cov_run.format = 22;
        st = cov_status(forms[i].w);
        g_assert_true(st.decoded);
        g_string_append_printf(s, "| %s |", forms[i].what);
        cov_cell(s, st.cpu);
        cov_cell(s, st.vulkan);
        g_string_append_c(s, '\n');
        g_free(st.cpu);
        g_free(st.vulkan);
    }
}

static char *cov_generate(const char *doc)
{
    GString *rows = g_string_new(NULL), *sum = g_string_new(NULL);
    GString *all = g_string_new(NULL);

    g_string_append(sum, "### Per family\n\n| family | opcodes | missing in "
                         "the decoder | refused by the CPU | refused by Vulkan "
                         "|\n|---|---|---|---|---|\n");
    for (unsigned f = 0; f < COV_FAMILIES; f++) {
        char *name[0x400] = { NULL };
        uint32_t total = 0, no_decode = 0, no_cpu = 0, no_vk = 0, shown = 0;

        cov_names(doc, f, name);
        for (uint32_t op = cov_family[f].first; op < cov_family[f].end; op++) {
            uint32_t w[2];
            CovStatus st;

            /*
             * Only what the manual names; s_code_end pads past the end of a
             * program, and VOP1's place in VOP3 is VOP1's own row.
             */
            if (!name[op] || (f == COV_SOPP && op == 0x1fu) ||
                (f == COV_VOP3 && op >= 0x180u && op < 0x200u)) {
                continue;
            }
            cov_encode(f, op, w);
            cov_run.family = f;
            cov_run.op = op;
            cov_run.format = f == COV_MIMG && op >= 0x0fu && op <= 0x1fu
                             ? 20u : 22u;
            st = cov_status(w);
            total++;
            no_decode += !st.decoded;
            no_cpu += !st.decoded || st.cpu;
            no_vk += !st.decoded || st.vulkan;
            if (!st.decoded || st.cpu || st.vulkan || st.nop) {
                if (!shown++) {
                    g_string_append_printf(rows, "\n### %s\n\n| op | name | "
                                           "decoded | CPU | Vulkan |\n"
                                           "|---|---|---|---|---|\n",
                                           cov_family[f].name);
                }
                g_string_append_printf(rows, "| 0x%02x | %s |", op, name[op]);
                if (!st.decoded) {
                    g_string_append(rows, " **no** | **no** | **no** |\n");
                } else {
                    g_string_append(rows, st.nop ? " as a no-op |" : " yes |");
                    cov_cell(rows, st.cpu);
                    cov_cell(rows, st.vulkan);
                    g_string_append_c(rows, '\n');
                }
            }
            g_free(st.cpu);
            g_free(st.vulkan);
        }
        g_string_append_printf(sum, "| %s | %u | %u | %u | %u |\n",
                               cov_family[f].name, total, no_decode, no_cpu,
                               no_vk);
        for (uint32_t op = 0; op < 0x400u; op++) {
            g_free(name[op]);
        }
    }
    g_string_append(all, sum->str);
    g_string_append_c(all, '\n');
    cov_forms(all);
    g_string_append(all, rows->str);
    g_string_free(sum, true);
    g_string_free(rows, true);
    return g_string_free(all, false);
}

static void test_coverage_document(void)
{
    static const char begin[] = "<!-- generated: begin -->\n";
    static const char end[] = "<!-- generated: end -->\n";
    g_autofree char *root = g_strdup(__FILE__), *path = NULL, *doc = NULL;
    g_autofree char *want = NULL, *got = NULL;
    g_autoptr(GError) error = NULL;
    char *from, *to;

    /* prospero/qemu/tree/tests/unit/this file */
    for (int i = 0; i < 6; i++) {
        char *up = g_path_get_dirname(root);
        g_free(root);
        root = up;
    }
    path = g_build_filename(root, "docs", "analysis", "shader-coverage.md",
                            NULL);
    g_file_get_contents(path, &doc, NULL, &error);
    g_assert_no_error(error);
    from = strstr(doc, begin);
    g_assert_nonnull(from);
    from += strlen(begin);
    to = strstr(from, end);
    g_assert_nonnull(to);
    want = cov_generate(doc);
    got = g_strndup(from, to - from);
    if (g_getenv("PROSPERO_WRITE_COVERAGE")) {
        g_autofree char *next = g_strdup_printf("%.*s%s%s",
                                                (int)(from - doc), doc, want,
                                                to);
        g_file_set_contents(path, next, -1, &error);
        g_assert_no_error(error);
    } else if (strcmp(want, got)) {
        g_error("%s is out of date: run this test with "
                "PROSPERO_WRITE_COVERAGE=1", path);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/shader/swappc", test_swappc);
    g_test_add_func("/prospero/shader/bad_target", test_bad_target);
    g_test_add_func("/prospero/shader/image_get_lod_dmask2",
                    test_image_get_lod_dmask2);
    g_test_add_func("/prospero/shader/buffer_d16", test_buffer_d16);
    g_test_add_func("/prospero/shader/image_a16_d16", test_image_a16_d16);
    g_test_add_func("/prospero/shader/image_sample_lod",
                    test_image_sample_lod);
    g_test_add_func("/prospero/shader/image_sample_implicit",
                    test_image_sample_implicit);
    g_test_add_func("/prospero/shader/image_sample_compare",
                    test_image_sample_compare);
    g_test_add_func("/prospero/shader/image_sample_wrap",
                    test_image_sample_wrap);
    g_test_add_func("/prospero/shader/image_gather", test_image_gather);
    g_test_add_func("/prospero/shader/image_dimensions",
                    test_image_dimensions);
    g_test_add_func("/prospero/shader/image_resinfo", test_image_resinfo);
    g_test_add_func("/prospero/shader/image_atomics", test_image_atomics);
    g_test_add_func("/prospero/shader/image_atomics_float",
                    test_image_atomics_float);
    g_test_add_func("/prospero/shader/ds_min_max_f32", test_ds_min_max_f32);
    g_test_add_func("/prospero/shader/ds_b128", test_ds_b128);
    g_test_add_func("/prospero/shader/wave_16bit", test_wave_16bit);
    g_test_add_func("/prospero/shader/interp_parameters",
                    test_interp_parameters);
    g_test_add_func("/prospero/shader/coverage_document",
                    test_coverage_document);
    return g_test_run();
}
