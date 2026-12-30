/*
 * Regression tests for the shared RDNA decoder/semantics (rdna_ir.c) and the
 * SPIR-V translator (rdna_spirv.c). Needs only those two objects and GLib.
 *
 * Built and run by scripts/run-unit-tests.py, not by meson.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include <math.h>
#include "../../hw/i386/prospero/rdna_ir.h"
#include "../../hw/i386/prospero/rdna_spirv.h"

#define S_ENDPGM 0xbf810000u

static void decode(const uint32_t *code, uint32_t n, RdnaInsn *insn)
{
    char err[128] = { 0 };

    g_assert_true(rdna_decode_insn(code, n, 0, insn, err, sizeof(err)));
}

static void test_decode_basic(void)
{
    uint32_t v_mov[] = { 0x7e000281u };         /* v_mov_b32 v0, 1 */
    uint32_t s_add[] = { 0x80000201u };         /* s_add_u32 s0, s1, s2 */
    uint32_t getpc[] = { 0xbe801f00u };         /* s_getpc_b64 s[0:1] */
    RdnaInsn insn;

    decode(v_mov, 1, &insn);
    g_assert_cmpint(insn.enc, ==, RDNA_ENC_VOP1);
    g_assert_cmpint(insn.kind, ==, RDNA_K_VALU);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_MOV);

    decode(s_add, 1, &insn);
    g_assert_cmpint(insn.enc, ==, RDNA_ENC_SOP2);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_ADD);
    g_assert_cmpuint(insn.src[0], ==, 1);
    g_assert_cmpuint(insn.src[1], ==, 2);

    decode(getpc, 1, &insn);
    g_assert_cmpint(insn.kind, ==, RDNA_K_GETPC);
    g_assert_true(insn.dst_wide);
}

static void test_program_extent_follows_branches(void)
{
    /* s_cbranch_scc0 +1 skips the first s_endpgm. */
    uint32_t code[] = { 0xbf840001u, S_ENDPGM, S_ENDPGM, 0, 0 };
    bool complete = false;

    g_assert_cmpuint(rdna_program_extent(code, G_N_ELEMENTS(code), &complete),
                     ==, 3);
    g_assert_true(complete);
}

static void test_constants_and_alu(void)
{
    uint32_t v;
    uint64_t r;
    int flag;

    g_assert_true(rdna_const_operand(128, 0, &v));
    g_assert_cmphex(v, ==, 0);
    g_assert_true(rdna_const_operand(193, 0, &v));
    g_assert_cmphex(v, ==, 0xffffffffu);
    g_assert_true(rdna_const_operand(242, 0, &v));
    g_assert_cmphex(v, ==, 0x3f800000u);
    g_assert_true(rdna_const_operand(255, 0x1234, &v));
    g_assert_cmphex(v, ==, 0x1234);

    g_assert_true(rdna_eval_alu(RDNA_A_ADD, false, 0xffffffffu, 1, 0, 0,
                                &r, &flag));
    g_assert_cmphex((uint32_t)r, ==, 0);
    g_assert_cmpint(flag, ==, 1);
    g_assert_true(rdna_eval_alu(RDNA_A_ADD_I, false, 0x7fffffffu, 1, 0, 0,
                                &r, &flag));
    g_assert_cmpint(flag, ==, 1);
    /* 32-bit find-first-one must ignore the upper half. */
    g_assert_true(rdna_eval_alu(RDNA_A_FF1, false, 1ULL << 40, 0, 0, 0,
                                &r, &flag));
    g_assert_cmphex((uint32_t)r, ==, 0xffffffffu);
    g_assert_true(rdna_eval_alu(RDNA_A_MAD_U24, false, 0x01000002u, 3, 4, 0,
                                &r, &flag));
    g_assert_cmpuint((uint32_t)r, ==, 10);
}

static void test_formats_roundtrip(void)
{
    RdnaFormat f;
    uint32_t in[4] = { 0x3f800000u, 0, 0x3f800000u, 0 };
    uint32_t out[4];
    uint8_t px[16] = { 0 };

    g_assert_true(rdna_format_from_unified(56, &f));    /* 8_8_8_8 UNORM */
    g_assert_cmpuint(f.bytes, ==, 4);
    rdna_format_pack(&f, in, px);
    g_assert_cmphex(px[0], ==, 0xff);
    g_assert_cmphex(px[1], ==, 0x00);
    g_assert_cmphex(px[2], ==, 0xff);
    rdna_format_unpack(&f, px, out);
    g_assert_cmphex(out[0], ==, 0x3f800000u);
    g_assert_cmphex(out[3], ==, 0);

    g_assert_true(rdna_format_from_unified(22, &f));    /* 32 FLOAT */
    g_assert_cmpuint(f.bytes, ==, 4);
    g_assert_cmpuint(f.num, ==, RDNA_NUM_FLOAT);
    g_assert_false(rdna_format_from_unified(200, &f));
}

static bool compile(const uint32_t *code, uint32_t n, RdnaSpirvModule *spv)
{
    char err[128] = { 0 };
    /* rsrc2: two user SGPRs (USER_SGPR is bits 5:1). */
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS,
        .local = { 8, 8, 1 },
        .rsrc2 = 2u << 1,
    };

    return rdna_spirv_compile(code, n, &opt, spv, err, sizeof(err));
}

static void test_spirv_accepts_simple_compute(void)
{
    uint32_t code[] = { 0x7e000281u, S_ENDPGM };
    RdnaSpirvModule spv = { 0 };

    g_assert_true(compile(code, G_N_ELEMENTS(code), &spv));
    g_assert_cmpuint(spv.count, >, 20);
    g_assert_cmphex(spv.words[0], ==, 0x07230203u);
    g_assert_cmphex(spv.words[1], ==, 0x00010300u);
    g_assert_cmpuint(spv.nbuffers, ==, 0);
    g_assert_false(spv.has_loop);
    rdna_spirv_free(&spv);
}

static void test_spirv_compute_loop_is_budgeted(void)
{
    /* s_branch -1: accepted, and flagged so the host checks the status word. */
    static const uint32_t code[] = { 0xbf82ffffu, S_ENDPGM };
    RdnaSpirvModule spv = { 0 };

    g_assert_true(compile(code, G_N_ELEMENTS(code), &spv));
    g_assert_true(spv.has_loop);
    rdna_spirv_free(&spv);
}

/*
 * s_load_dwordx4 s[4:7], s[0:1], 0; s_waitcnt lgkmcnt(0);
 * buffer_store_format_xy v[2:3], v0, s[4:7], 0 idxen; s_endpgm.
 * The compositor's CS 0x28ff0600/0x28ff4900 use this shape.
 */
static void test_spirv_typed_store(void)
{
    static const uint32_t code[] = {
        0xf4080100u, 0xfa000000u, 0xbf8cc07fu,
        0xe0142000u, 0x80010200u, S_ENDPGM,
    };
    RdnaSpirvModule spv = { 0 };
    RdnaInsn insn;
    const char *dump = g_getenv("PROSPERO_TEST_SPV_DUMP");

    decode(code + 3, 2, &insn);
    g_assert_true(insn.formatted);
    g_assert_cmpuint(insn.mem_op, ==, RDNA_M_STORE);
    g_assert_true(insn.idxen);
    g_assert_cmpuint(insn.count, ==, 2);

    g_assert_true(compile(code, G_N_ELEMENTS(code), &spv));
    g_assert_cmpuint(spv.nbuffers, ==, 1);
    g_assert_true(spv.buffers[0].typed);
    g_assert_true(spv.buffers[0].typed_store);
    g_assert_true(spv.buffers[0].written);
    if (dump) {
        g_assert_true(g_file_set_contents(dump, (const char *)spv.words,
                                          spv.count * 4u, NULL));
    }
    rdna_spirv_free(&spv);
}

/*
 * In-place read-modify-write as in CS 0x28ff0600:
 * buffer_load_format_x v1, v0, s[4:7] idxen; buffer_store_format_x v1, v0,
 * s[4:7] idxen. Both must share one read/write slot.
 */
static void test_spirv_typed_rmw(void)
{
    static const uint32_t code[] = {
        0xf4080100u, 0xfa000000u, 0xbf8cc07fu,
        0xe0002000u, 0x80010100u, 0xbf8c3f70u,
        0xe0102000u, 0x80010100u, S_ENDPGM,
    };
    RdnaSpirvModule spv = { 0 };
    const char *dump = g_getenv("PROSPERO_TEST_SPV_DUMP_RMW");

    g_assert_true(compile(code, G_N_ELEMENTS(code), &spv));
    g_assert_cmpuint(spv.nbuffers, ==, 1);
    g_assert_true(spv.buffers[0].typed_store);
    g_assert_true(spv.buffers[0].written);
    if (dump) {
        g_assert_true(g_file_set_contents(dump, (const char *)spv.words,
                                          spv.count * 4u, NULL));
    }
    rdna_spirv_free(&spv);
}

static void test_spirv_rect_list_shader(void)
{
    RdnaSpirvModule spv = { 0 };

    g_assert_true(rdna_spirv_rect_gs(2, 1u << 1, &spv));
    g_assert_cmphex(spv.words[0], ==, 0x07230203u);
    rdna_spirv_free(&spv);
}

static float eval_f(uint32_t alu, float a, float b, float c)
{
    union { float f; uint32_t u; } x = { a }, y = { b }, z = { c }, r;
    uint64_t out = 0;
    int flag;

    g_assert_true(rdna_eval_alu(alu, false, x.u, y.u, z.u, 0, &out, &flag));
    r.u = (uint32_t)out;
    return r.f;
}

static void test_cube_and_frexp(void)
{
    uint32_t cube[] = { 0xd5440000u, 0x040e0501u };
    RdnaInsn insn;

    decode(cube, 2, &insn);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_CUBEID);
    /* Major axis -z is face 5; sc = -x, tc = -y, ma = 2z. */
    g_assert_cmpfloat(eval_f(RDNA_A_CUBEID, 0.25f, 0.5f, -2.0f), ==, 5.0f);
    g_assert_cmpfloat(eval_f(RDNA_A_CUBESC, 0.25f, 0.5f, -2.0f), ==, -0.25f);
    g_assert_cmpfloat(eval_f(RDNA_A_CUBETC, 0.25f, 0.5f, -2.0f), ==, -0.5f);
    g_assert_cmpfloat(eval_f(RDNA_A_CUBEMA, 0.25f, 0.5f, -2.0f), ==, -4.0f);
    g_assert_cmpfloat(eval_f(RDNA_A_CUBEID, 3.0f, 1.0f, 1.0f), ==, 0.0f);
    g_assert_cmpfloat(eval_f(RDNA_A_FREXP_MANT, 12.0f, 0, 0), ==, 0.75f);
}

static void test_vop3p_decode(void)
{
    /* v_mad_mix_f32 v0, v1, v2, v3 */
    uint32_t mix[] = { 0xcc200000u, 0x040e0501u };
    RdnaInsn insn;

    decode(mix, 2, &insn);
    g_assert_cmpint(insn.kind, ==, RDNA_K_VOP3P);
    g_assert_cmpuint(insn.alu, ==, 0x20);
    g_assert_cmpuint(insn.src[0], ==, 257);
    g_assert_cmpuint(insn.src[2], ==, 259);
    g_assert_cmpuint(insn.op_sel_hi, ==, 0);
}

static void test_spirv_lds_control(void)
{
    const uint32_t programs[][6] = {
        /* A partial EXEC literal cannot be truncated to bit zero. */
        { 0xbefe0382, 0xbf880002, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
        { 0xbefe0382, 0xbf89ffff, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
        /* A loop around a barrier. */
        { 0xbf800000, 0xd8000000, 1, 0xbf8a0000, 0xbf82fffc, S_ENDPGM },
        /* VCCZ must see the comparison in lane zero from both lanes. */
        { 0x7d840080, 0xbf860002, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS, .local = { 2, 1, 1 }, .rsrc2 = 1u << 15,
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(programs); i++) {
        char err[160] = { 0 };
        RdnaSpirvModule m = { 0 };
        g_assert_false(rdna_spirv_compile(programs[i], 6, &opt, &m, err,
                                          sizeof(err)));
        g_assert_null(m.words);
    }

    /* Lanes that jump over a barrier still get to it, and all of them take a
     * scalar branch, here a loop after the barrier. */
    const uint32_t accepted[][6] = {
        { 0xbf800000, 0xbf880003, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
        { 0xbf8a0000, 0xbf82ffff, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
        { 0xbf068080, 0xbf850003, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM },
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(accepted); i++) {
        char err[160] = { 0 };
        RdnaSpirvModule m = { 0 };

        g_assert_true(rdna_spirv_compile(accepted[i], 6, &opt, &m, err,
                                         sizeof(err)));
        g_assert_true(m.uses_lds);
        rdna_spirv_free(&m);
    }

    /* A lane shuffle can require scratch even without DS. That does not prove
     * that S_BARRIER orders only guest LDS accesses. */
    const uint32_t scratch[][5] = {
        { 0x7e0602fa, 0xff08b100, 0xbf800000, 0xbf8a0000, S_ENDPGM },
    };
    opt.local[0] = 128;
    opt.wave64_count = 2;
    for (unsigned i = 0; i < G_N_ELEMENTS(scratch); i++) {
        char err[160] = { 0 };
        RdnaSpirvModule m = { 0 };

        g_assert_false(rdna_spirv_compile(scratch[i], 5, &opt, &m, err,
                                          sizeof(err)));
        g_assert_cmpstr(err, ==, "SPIR-V: unproven workgroup barrier");
        g_assert_null(m.words);
    }
}

static void test_spirv_wave64_lds(void)
{
    const uint32_t program[] = {
        0x7d840080, 0xbf860002, 0xd8000000, 1, 0xbf8a0000, S_ENDPGM,
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS, .local = { 64, 1, 1 }, .rsrc2 = 1u << 15,
    };
    RdnaSpirvModule m = { 0 };
    char err[160];

    /* Two wave32s cannot share the same ballot. */
    g_assert_false(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                      &m, err, sizeof(err)));
    opt.wave64_count = 1;
    g_assert_true(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                     &m, err, sizeof(err)));
    g_assert_true(m.uses_lds);
    rdna_spirv_free(&m);

    /* One wave with fewer lanes than it has room for is still one wave. */
    opt.local[0] = 63;
    g_assert_true(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                     &m, err, sizeof(err)));
    g_assert_true(m.uses_lds);
    rdna_spirv_free(&m);

    /* A stale option must not admit more waves. */
    opt.local[0] = 128;
    g_assert_false(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                      &m, err, sizeof(err)));
}

/* The host waits only for dispatches whose status word can be set. */
static void test_spirv_can_fail(void)
{
    enum {
        SHL = 0x34020082,               /* v_lshlrev_b32 v1, 2, v0 */
        MOV = 0x7e020300,               /* v_mov_b32 v1, v0 */
        SOME = 0xbefe0400,              /* s_mov_b64 exec, s[0:1] */
        ALL = 0xbefe04c1,               /* s_mov_b64 exec, -1 */
        WR = 0xd8340000,                /* ds_write_b32 v1, v0 */
        RD = 0xd8d80000,                /* ds_read_b32 v2, v1 */
        RD1 = 0xd8d80001,               /* the same, offset:1 */
        BAR = 0xbf8a0000,
    };
    static const struct {
        uint32_t code[12];
        bool can_fail;
    } t[] = {
        { { SHL, WR, 1, RD, 0x02000001, S_ENDPGM }, false },
        { { SHL, WR, 1, BAR, SHL, RD, 0x02000001, S_ENDPGM }, false },
        { { SHL, WR, 1, RD1, 0x02000001, S_ENDPGM }, true },
        /* s_cbranch_scc0 over the instruction that aligns the address */
        { { MOV, 0xbf840003, SHL, WR, 1, RD, 0x02000001, S_ENDPGM }, true },
        /* a barrier starts a block, and nothing is known at its start */
        { { SHL, WR, 1, BAR, RD, 0x02000001, S_ENDPGM }, true },
        { { MOV, WR, 1, S_ENDPGM }, true },
        /* the lanes that use the address are those that made it */
        { { SOME, SHL, WR, 1, S_ENDPGM }, false },
        { { SOME, SHL, ALL, WR, 1, S_ENDPGM }, true },
        { { SHL, SOME, MOV, ALL, WR, 1, S_ENDPGM }, true },
        { { MOV, SOME, SHL, WR, 1, RD, 0x02000001, ALL, RD, 0x02000001,
            S_ENDPGM }, true },
        { { SHL, SOME, SHL, WR, 1, ALL, RD, 0x02000001, S_ENDPGM }, false },
        /* the address itself is loaded: nothing is known of it any more */
        { { SHL, RD, 0x01000001, WR, 1, S_ENDPGM }, true },
    };

    for (unsigned waves = 1; waves <= 4; waves *= 4) {
        for (unsigned i = 0; i < G_N_ELEMENTS(t); i++) {
            RdnaSpirvOptions opt = {
                .stage = PROSPERO_STAGE_CS, .local = { 64 * waves, 1, 1 },
                .rsrc2 = 4u << 15 | 2u << 1, .wave64_count = waves,
            };
            RdnaSpirvModule m = { 0 };
            char err[160] = { 0 };
            unsigned n = 0;

            while (t[i].code[n++] != S_ENDPGM) {
            }
            g_assert_true(rdna_spirv_compile(t[i].code, n, &opt, &m, err,
                                             sizeof(err)));
            g_assert_true(m.uses_lds);
            g_test_message("waves %u program %u", waves, i);
            g_assert_cmpint(m.can_fail, ==, t[i].can_fail);
            rdna_spirv_free(&m);
        }
    }
}

static void test_spirv_fails_closed(void)
{
    static const uint32_t invalid[] = { 0xffffffffu, S_ENDPGM };
    static const uint32_t barrier[] = { 0xbf8a0000u, S_ENDPGM };
    /* image_store and global_store_dword through what only the program knows */
    static const uint32_t image[] = { 0xf0200f00u, 0, S_ENDPGM };
    static const uint32_t flat[] = { 0xdc708000u, 0x007d0000u, S_ENDPGM };
    /* The loads go through copies of the guest's memory. */
    static const uint32_t image_load[] = { 0xf0000f00u, 0, S_ENDPGM };
    static const uint32_t flat_load[] = { 0xdc300000u, 0, S_ENDPGM };
    static const struct {
        const uint32_t *code;
        uint32_t n;
    } cases[] = {
        { invalid, G_N_ELEMENTS(invalid) },
        { image, G_N_ELEMENTS(image) },
        { flat, G_N_ELEMENTS(flat) },
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        RdnaSpirvModule spv = { 0 };

        g_assert_false(compile(cases[i].code, cases[i].n, &spv));
        g_assert_null(spv.words);
    }
    {
        RdnaSpirvModule spv = { 0 };

        /* It orders buffer accesses: the group runs as one. */
        g_assert_true(compile(barrier, G_N_ELEMENTS(barrier), &spv));
        g_assert_true(spv.uses_lds);
        rdna_spirv_free(&spv);
    }
    for (unsigned i = 0; i < 2u; i++) {
        RdnaSpirvModule spv = { 0 };

        g_assert_true(compile(i ? flat_load : image_load, 3, &spv));
        g_assert_true(spv.uses_pages && spv.can_fail);
        rdna_spirv_free(&spv);
    }
}

/* DPP16/DPP8 source-lane selection shared by the shader interpreter and the ACV. */
static void test_dpp_lanes(void)
{
    /* v_mov_b32 v1, v0 quad_perm:[3,2,1,0] row_mask:0xf bank_mask:0xf */
    uint32_t qp[] = { 0x7e0202fau, 0xff001b00u };
    /* v_mov_b32 v1, v0 row_shr:1 bound_ctrl:0, row_mask 0x5 */
    uint32_t shr[] = { 0x7e0202fau, 0x5f000000u | (0x111u << 8) };
    /* v_mov_b32 v1, v0 row_shr:1 bound_ctrl:1 */
    uint32_t shr_bc[] = { 0x7e0202fau, 0xff080000u | (0x111u << 8) };
    /* v_mov_b32 v1, v0 dpp8:[7,6,5,4,3,2,1,0] */
    uint32_t d8[] = { 0x7e0202e9u, 0 };
    /* v_add_f32 v1, -|v0|, v2 row_xmask:1 (DPP16 src0 neg + abs) */
    uint32_t mods[] = { 0x060204fau, 0xff300000u | (0x161u << 8) };
    RdnaInsn in;
    unsigned src;
    bool zero;

    for (unsigned i = 0; i < 8; i++) {
        d8[1] |= (7u - i) << (8 + 3 * i);
    }
    decode(qp, 2, &in);
    g_assert_true(in.dpp);
    g_assert_cmpuint(in.src[0], ==, 256);
    g_assert_true(rdna_dpp_lane(&in, 5, &src, &zero));
    g_assert_cmpuint(src, ==, 6);                   /* quad 4..7, sel[1] = 2 */
    decode(shr, 2, &in);
    g_assert_false(rdna_dpp_lane(&in, 16, &src, &zero));   /* row 1 masked */
    g_assert_false(rdna_dpp_lane(&in, 0, &src, &zero));    /* no source */
    g_assert_true(rdna_dpp_lane(&in, 3, &src, &zero));
    g_assert_cmpuint(src, ==, 2);
    g_assert_true(rdna_dpp_lane(&in, 35, &src, &zero));    /* wave64 row 2 */
    g_assert_cmpuint(src, ==, 34);
    decode(shr_bc, 2, &in);
    g_assert_true(rdna_dpp_lane(&in, 16, &src, &zero));
    g_assert_true(zero);
    decode(d8, 2, &in);
    g_assert_true(rdna_dpp_lane(&in, 9, &src, &zero));
    g_assert_cmpuint(src, ==, 14);
    decode(mods, 2, &in);
    g_assert_true(rdna_dpp_lane(&in, 4, &src, &zero));
    g_assert_cmpuint(src, ==, 5);
    g_assert_cmpuint(rdna_dpp_mods(&in, 0, false), ==, 1);
    g_assert_cmpuint(rdna_dpp_mods(&in, 0, true), ==, 1);
    g_assert_cmpuint(rdna_dpp_mods(&in, 1, false), ==, 0);
}

static void test_sop1_bitops(void)
{
    /* s_bitreplicate_b64_b32 s[32:33], 0x80000005 (gen3-acv-10 blocker) */
    uint32_t rep[] = { 0xbea03bffu, 0x80000005u };
    uint32_t qm[] = { 0xbe802d02u };            /* s_quadmask_b64 s[0:1], s[2:3] */
    RdnaInsn insn;
    uint64_t r;
    int flag;

    decode(rep, 2, &insn);
    g_assert_cmpint(insn.kind, ==, RDNA_K_SALU);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_BITREPLICATE);
    g_assert_cmpuint(insn.dst, ==, 32);
    g_assert_true(insn.dst_wide);
    g_assert_cmpuint(insn.src_wide, ==, 0);
    g_assert_true(rdna_eval_alu(insn.alu, true, 0x80000005u, 0, 0, 0, &r,
                                &flag));
    g_assert_cmphex(r, ==, 0xc000000000000033ULL);

    decode(qm, 1, &insn);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_QUADMASK);
    g_assert_true(insn.dst_wide);
    g_assert_true(rdna_eval_alu(insn.alu, true, 0xf0000000000000a1ULL, 0, 0,
                                0, &r, &flag));
    g_assert_cmphex(r, ==, 0x8003u);

    g_assert_true(rdna_eval_alu(RDNA_A_BREV, true, 1, 0, 0, 0, &r, &flag));
    g_assert_cmphex(r, ==, 0x8000000000000000ULL);
    g_assert_true(rdna_eval_alu(RDNA_A_FFBH_U, true, 0x100000000ULL, 0, 0, 0,
                                &r, &flag));
    g_assert_cmpuint(r, ==, 31);
}

static void test_spirv_sdwa(void)
{
    /*
     * 1) VOP2 SDWA: v_add_nc_u32_sdwa v1, v0, v2 dst_sel:BYTE_2
     *    dst_unused:UNUSED_PRESERVE src0_sel:BYTE_1 sext(src0) src1_sel:WORD_0
     *    VOP2 op 0x25 (v_add_nc_u32): (0x25 << 25) | (1 << 17) | (2 << 9) | 0xf9
     *    SDWA word: src0=0 | dst_sel=2<<8 | unused=2<<11 | src0_sel=1<<16
     *               | sext0=1<<19 | src1_sel=4<<24
     * 2) VOP1 SDWA: v_mov_b32_sdwa v3, v1 dst_sel:WORD_0 dst_unused:UNUSED_SEXT
     *    src0_sel:BYTE_2
     * 3) VOPC SDWA: AgcCompositor ps=0x19b45300 (+0x14): 7d8400f9 068686c3
     */
    uint32_t code[] = {
        (0x25u << 25) | (1u << 17) | (2u << 9) | 0xf9u,
        (2u << 8) | (2u << 11) | (1u << 16) | (1u << 19) | (4u << 24),
        0x7e0602f9u,
        1u | (4u << 8) | (1u << 11) | (2u << 16),
        0x7d8400f9u,
        0x068686c3u,
        S_ENDPGM,
    };
    RdnaSpirvModule spv = { 0 };

    g_assert_true(compile(code, G_N_ELEMENTS(code), &spv));
    g_assert_cmpuint(spv.count, >, 20);
    g_assert_cmphex(spv.words[0], ==, 0x07230203u);
    rdna_spirv_free(&spv);
}

static void test_spirv_cfg_origin(void)
{
    /*
     * Mutually exclusive if/else EXEC-mask pattern:
     *   0: s_cbranch_scc0 +4     -> pc 5 (else)
     *   1: s_buffer_load_dwordx4 s[0:3], s[0:3], 0  (clobbers s[0:3] in THEN)
     *   3: s_branch +3           -> pc 7 (merge)
     *   4: s_nop 0               (unused pad; actually pc 3 branches to pc 7)
     *   Wait: let's keep exact PCs:
     *   0: s_cbranch_scc0 +3     -> target = 0 + 1 + 3 = 4 (ELSE)
     *   1: s_buffer_load_dwordx4 s[0:3], s[0:3], 0   (pc 1..2; clobbers s[0:3])
     *   3: s_branch +2           -> target = 3 + 1 + 2 = 6 (MERGE)
     *   4: s_buffer_load_dwordx4 s[4:7], s[0:3], 16  (pc 4..5; uses user s[0:3])
     *   6: s_endpgm
     */
    uint32_t ok_else[] = {
        0xbf840003u,            /* s_cbranch_scc0 +3 (-> pc 4) */
        0xf4280000u, 0xfa000000u, /* s_buffer_load_dwordx4 s[0:3], s[0:3], 0 */
        0xbf820002u,            /* s_branch +2 (-> pc 6) */
        0xf4280100u, 0xfa000010u, /* s_buffer_load_dwordx4 s[4:7], s[0:3], 16 */
        S_ENDPGM,
    };
    /*
     * Soundness check: if THEN clobbers s[0:3] and falls through to MERGE,
     * s[0:3] is NOT resolvable at MERGE and must be rejected.
     *   0: s_cbranch_scc0 +2     -> target = 0 + 1 + 2 = 3 (MERGE)
     *   1: s_buffer_load_dwordx4 s[0:3], s[0:3], 0   (pc 1..2)
     *   3: s_buffer_load_dwordx4 s[4:7], s[0:3], 16  (pc 3..4; MERGE)
     *   5: s_endpgm
     */
    uint32_t bad_merge[] = {
        0xbf840002u,            /* s_cbranch_scc0 +2 (-> pc 3) */
        0xf4280000u, 0xfa000000u,
        0xf4280100u, 0xfa000010u,
        S_ENDPGM,
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_PS,
        .rsrc2 = 4u << 1,
    };
    RdnaSpirvModule spv = { 0 };
    char err[128] = { 0 };

    g_assert_true(rdna_spirv_compile(ok_else, G_N_ELEMENTS(ok_else), &opt,
                                     &spv, err, sizeof(err)));
    g_assert_cmpuint(spv.nbuffers, ==, 1);
    rdna_spirv_free(&spv);

    g_assert_false(rdna_spirv_compile(bad_merge, G_N_ELEMENTS(bad_merge), &opt,
                                      &spv, err, sizeof(err)));
    g_assert_nonnull(strstr(err, "descriptor is not resolvable"));
}


static void test_spirv_descriptor_carry(void)
{
    /* The low ADD aliases its input. MOV preserves its carry, but CMP
     * sets SCC independently and can change the high word of the V#. */
    uint32_t program[] = {
        0x80008100,                 /* s_add_u32 s0, s0, 1 */
        0xbe880302,                 /* s_mov_b32 s8, s2 */
        0x82018001,                 /* s_addc_u32 s1, s1, 0 */
        0xe0300000, 0x80000000,     /* buffer_load_dword via s[0:3] */
        S_ENDPGM,
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS, .local = { 64, 1, 1 },
        .rsrc2 = 4u << 1, .wave64_count = 1,
    };
    RdnaSpirvModule m = { 0 };
    char err[256] = { 0 };

    g_assert_true(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                     &m, err, sizeof(err)));
    g_assert_cmpuint(m.nbuffers, ==, 1);
    g_assert_false(m.uses_pages);
    rdna_spirv_free(&m);
    /* Not the V# the host would resolve: the program itself has to use it. */
    program[1] = 0xbf068180;        /* s_cmp_eq_u32 0, 1 */
    g_assert_true(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                     &m, err, sizeof(err)));
    g_assert_cmpuint(m.nbuffers, ==, 1);
    g_assert_true(m.uses_pages && m.buffers[0].pages);
    rdna_spirv_free(&m);
    program[3] = 0xe0700000;        /* buffer_store_dword */
    g_assert_false(rdna_spirv_compile(program, G_N_ELEMENTS(program), &opt,
                                      &m, err, sizeof(err)));
    g_assert_nonnull(strstr(err, "descriptor is not resolvable"));
    g_assert_null(m.words);
}





static void test_spirv_ps_loop(void)
{
    /* Backward branch in PS (as in NPXS40087/eboot.bin bf[66] pc=208). */
    static const uint32_t code[] = { 0xbf82ffffu, S_ENDPGM };
    RdnaSpirvOptions ps_opt = { .stage = PROSPERO_STAGE_PS, .rsrc2 = 2u << 1 };
    RdnaSpirvOptions vs_opt = { .stage = PROSPERO_STAGE_VS, .rsrc2 = 2u << 1 };
    RdnaSpirvModule spv = { 0 };
    char err[128] = { 0 };
    bool saw_status_bind = false;
    uint32_t i = 5;

    g_assert_true(rdna_spirv_compile(code, G_N_ELEMENTS(code), &ps_opt,
                                     &spv, err, sizeof(err)));
    g_assert_true(spv.has_loop);
    /* PS loops must not emit a writable status SSBO (binding 17). */
    while (i < spv.count) {
        uint32_t op = spv.words[i] & 0xffffu;
        uint32_t wc = spv.words[i] >> 16;
        g_assert_cmpuint(wc, >=, 1);
        if (op == 71u && wc == 4u && spv.words[i + 2] == 33u &&
            spv.words[i + 3] == RDNA_SPIRV_BIND_STATUS) {
            saw_status_bind = true;
        }
        i += wc;
    }
    g_assert_false(saw_status_bind);
    rdna_spirv_free(&spv);

    /* Vertex shaders loop the same way (test_gpu_vs_loop). */
    memset(&spv, 0, sizeof(spv));
    g_assert_true(rdna_spirv_compile(code, G_N_ELEMENTS(code), &vs_opt,
                                     &spv, err, sizeof(err)));
    g_assert_true(spv.has_loop);
    rdna_spirv_free(&spv);
}

static void test_spirv_smem_reg_offset(void)
{
    /*
     * Register-offset scalar loads from a resolvable 64-bit pointer s[0:1].
     * An offset known before the draw makes the loads bind-time nodes; one
     * that is not lowers them through one deduplicated raw_ptr buffer slot:
     *   s_mov_b32       s106, 16        | v_readfirstlane_b32 s106, v0
     *   s_load_dword    s4, s[0:1], s106 offset:144
     *   s_load_dwordx2  s[106:107], s[0:1], s106 offset:160
     *   s_endpgm
     */
    static const uint32_t code[] = {
        0xbeea0390u,
        0xf4000100u, 0xd4000090u,
        0xf4041a80u, 0xd40000a0u,
        0xbf810000u,
    };
    static const uint32_t runtime_code[] = {
        0x7e000284u,                    /* v_mov_b32 v0, 4 */
        0x7ed40500u,                    /* v_readfirstlane_b32 s106, v0 */
        0xf4000100u, 0xd4000090u,
        0xf4000100u, 0xd4000094u,
        0xbf810000u,
    };
    /* The host cannot resolve the base pointer s[8:9]. */
    static const uint32_t bad_code[] = {
        0xbeea0390u,
        0xf4000104u, 0xd4000090u,
        0xbf810000u,
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_PS,
        .rsrc2 = 4u << 1,
    };
    RdnaSpirvModule spv = { 0 };
    static const uint32_t offsets[] = { 144, 160, 164 };
    uint32_t i, loads = 0;
    char err[128] = { 0 };

    g_assert_true(rdna_spirv_compile(code, G_N_ELEMENTS(code), &opt,
                                     &spv, err, sizeof(err)));
    g_assert_cmpuint(spv.nbuffers, ==, 0);
    for (i = 0; i < spv.nnodes; i++) {
        const RdnaSpirvNode *n = &spv.nodes[i];

        if (n->kind != RDNA_NODE_LOADX) {
            continue;
        }
        g_assert_cmpuint(loads, <, G_N_ELEMENTS(offsets));
        g_assert_cmpuint(n->value, ==, offsets[loads++]);
        g_assert_cmpuint(spv.nodes[n->lo].kind, ==, RDNA_NODE_USER);
        g_assert_cmpuint(spv.nodes[n->lo].value, ==, 0);
        g_assert_cmpuint(spv.nodes[n->hi].kind, ==, RDNA_NODE_USER);
        g_assert_cmpuint(spv.nodes[n->hi].value, ==, 1);
        g_assert_cmpuint(spv.nodes[n->x].kind, ==, RDNA_NODE_CONST);
        g_assert_cmpuint(spv.nodes[n->x].value, ==, 16);
    }
    g_assert_cmpuint(loads, ==, G_N_ELEMENTS(offsets));
    rdna_spirv_free(&spv);

    memset(&spv, 0, sizeof(spv));
    g_assert_true(rdna_spirv_compile(runtime_code, G_N_ELEMENTS(runtime_code),
                                     &opt, &spv, err, sizeof(err)));
    g_assert_cmpuint(spv.nbuffers, ==, 1);
    g_assert_true(spv.buffers[0].raw_ptr);
    g_assert_false(spv.buffers[0].written);
    g_assert_false(spv.buffers[0].typed);
    g_assert_cmpuint(spv.nodes[spv.buffers[0].node[0]].kind, ==, RDNA_NODE_USER);
    g_assert_cmpuint(spv.nodes[spv.buffers[0].node[0]].value, ==, 0);
    g_assert_cmpuint(spv.nodes[spv.buffers[0].node[1]].kind, ==, RDNA_NODE_USER);
    g_assert_cmpuint(spv.nodes[spv.buffers[0].node[1]].value, ==, 1);
    rdna_spirv_free(&spv);

    /* Then the shader reads it from copies of guest pages. */
    memset(&spv, 0, sizeof(spv));
    g_assert_true(rdna_spirv_compile(bad_code, G_N_ELEMENTS(bad_code), &opt,
                                     &spv, err, sizeof(err)));
    g_assert_true(spv.uses_pages);
    rdna_spirv_free(&spv);
}

static bool compile_sled(const uint32_t *code, uint32_t n,
                         ProsperoShaderStage stage, RdnaSpirvModule *spv)
{
    RdnaSpirvOptions opt = {
        .stage = stage,
        .rsrc2 = 10u << 1,
        .local = { 1, 1, 1 },
    };
    char err[128] = { 0 };
    bool ok = rdna_spirv_compile(code, n, &opt, spv, err, sizeof(err));

    if (!ok) {
        g_assert_nonnull(strstr(err, "S_SWAPPC_B64"));
    }
    return ok;
}

static void test_spirv_delay_sled(void)
{
    /*
     *   s_swappc_b64 null, s[8:9]
     *   s_sleep 2 ; s_branch exit ; s_nop 0
     * exit:
     *   s_mov_b32 s4, 3 ; s_endpgm
     */
    static const uint32_t good[] = {
        0xbefd2108u, 0xbf8e0002u, 0xbf820001u, 0xbf800000u,
        0xbe840383u, 0xbf810000u,
    };
    uint32_t code[G_N_ELEMENTS(good)];
    RdnaSpirvModule spv = { 0 };

    g_assert_true(compile_sled(good, G_N_ELEMENTS(good),
                               PROSPERO_STAGE_CS, &spv));
    g_assert_true(spv.has_loop);        /* the host must read the status */
    rdna_spirv_free(&spv);

    /* Only compute has a status word to report a target outside the sled. */
    g_assert_false(compile_sled(good, G_N_ELEMENTS(good),
                                PROSPERO_STAGE_PS, &spv));
    rdna_spirv_free(&spv);

    /*
     * A link register makes it a call, and a sled branch past the common exit
     * leaves no sled: both are computed jumps, whose target the module checks
     * against its blocks and reports through the status word.
     */
    memcpy(code, good, sizeof(code));
    code[0] = 0xbe8a2108u;
    g_assert_true(compile_sled(code, G_N_ELEMENTS(code),
                               PROSPERO_STAGE_CS, &spv));
    g_assert_true(spv.has_loop);
    rdna_spirv_free(&spv);
    g_assert_false(compile_sled(code, G_N_ELEMENTS(code),
                                PROSPERO_STAGE_PS, &spv));
    rdna_spirv_free(&spv);

    memcpy(code, good, sizeof(code));
    code[2] = 0xbf820002u;
    g_assert_true(compile_sled(code, G_N_ELEMENTS(code),
                               PROSPERO_STAGE_CS, &spv));
    g_assert_true(spv.has_loop);
    rdna_spirv_free(&spv);
}

static void test_spirv_vcc_full_sgpr(void)
{
    /*
     * RDNA2 wave32 shaders reuse vcc_lo (s106) and vcc_hi (s107) as full
     * 32-bit scalar scratch registers. Writing constants to s106/s107 must
     * preserve all 32 bits (and origin tracking) rather than masking & 1 or
     * dropping s107, while s_cbranch_vccz still works on bit 0.
     *   s_mov_b32      s106, 0x3f800000
     *   s_mov_b32      s107, 0x00000010
     *   s_load_dword   s4, s[106:107], 0
     *   s_cbranch_vccz +0
     *   s_endpgm
     */
    static const uint32_t code[] = {
        0xbeea03ffu, 0x3f800000u,
        0xbeeb03ffu, 0x00000010u,
        0xf4000135u, 0xfa000000u,
        0xbf860000u,
        0xbf810000u,
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_PS,
        .rsrc2 = 2u << 1,
    };
    RdnaSpirvModule spv = { 0 };
    char err[128] = { 0 };
    bool saw_load = false;
    uint32_t i;

    g_assert_true(rdna_spirv_compile(code, G_N_ELEMENTS(code), &opt,
                                     &spv, err, sizeof(err)));
    for (i = 0; i < spv.nnodes; i++) {
        if (spv.nodes[i].kind == RDNA_NODE_LOAD) {
            const RdnaSpirvNode *lo = &spv.nodes[spv.nodes[i].lo];
            const RdnaSpirvNode *hi = &spv.nodes[spv.nodes[i].hi];
            g_assert_cmpuint(lo->kind, ==, RDNA_NODE_CONST);
            g_assert_cmpuint(lo->value, ==, 0x3f800000u);
            g_assert_cmpuint(hi->kind, ==, RDNA_NODE_CONST);
            g_assert_cmpuint(hi->value, ==, 0x00000010u);
            saw_load = true;
        }
    }
    g_assert_true(saw_load);
    rdna_spirv_free(&spv);
}

static void test_spirv_image_get_lod(void)
{
    /*
     * RDNA2 MIMG op=0x60 (96, image_get_lod) 2D dmask=0x2 (raw/unclamped LOD):
     *   image_get_lod  v29, v[6:7], s[0:7], s[8:11] dmask:0x2 dim:SQ_RSRC_IMG_2D
     *   s_endpgm
     */
    static const uint32_t code[] = {
        0xf1800208u, 0x00401d06u,
        0xbf810000u,
    };
    RdnaInsn insn = { 0 };
    char err[128] = { 0 };

    g_assert_true(rdna_decode_insn(code, G_N_ELEMENTS(code), 0, &insn,
                                   err, sizeof(err)));
    g_assert_cmpuint(insn.enc, ==, RDNA_ENC_MIMG);
    g_assert_cmpuint(insn.op, ==, 96u);
    g_assert_cmpuint(insn.kind, ==, RDNA_K_IMAGE);
    g_assert_cmpuint(insn.mem_op, ==, RDNA_M_LOD);
    g_assert_true(insn.img_sample);
    g_assert_cmpuint(insn.naddr, ==, 2u);

    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_PS,
        .rsrc2 = 12u << 1, /* user SGPRs s[0:11] hold T# and S# */
    };
    RdnaSpirvModule spv = { 0 };
    g_assert_true(rdna_spirv_compile(code, G_N_ELEMENTS(code), &opt,
                                     &spv, err, sizeof(err)));
    g_assert_cmpuint(spv.nimages, ==, 1u);
    g_assert_true(spv.images[0].has_sampler);

    bool saw_cap_query = false;
    uint32_t lod_res_id = 0, extract_mask = 0, extract_cnt = 0;
    for (uint32_t i = 5; i < spv.count; ) {
        uint32_t op = spv.words[i] & 0xffffu;
        uint32_t len = spv.words[i] >> 16;
        g_assert_cmpuint(len, >=, 1u);
        if (op == 17u && len >= 2u && spv.words[i + 1] == 50u) {
            saw_cap_query = true; /* OpCapability ImageQuery */
        }
        if (op == 105u && len >= 5u) {
            lod_res_id = spv.words[i + 2]; /* OpImageQueryLod result id */
        }
        if (op == 81u && len >= 5u && spv.words[i + 3] == lod_res_id) {
            /* OpCompositeExtract from OpImageQueryLod result */
            extract_mask |= 1u << spv.words[i + 4];
            extract_cnt++;
        }
        i += len;
    }
    g_assert_true(saw_cap_query);
    g_assert_cmpuint(lod_res_id, !=, 0u);
    /* dmask=0x2 must extract ONLY component 1 (raw/unclamped LOD), not 0. */
    g_assert_cmpuint(extract_cnt, ==, 1u);
    g_assert_cmphex(extract_mask, ==, 0x2u);
    rdna_spirv_free(&spv);

    /* dmask=0x1 -> component 0 only; dmask=0x3 -> components 0 and 1. */
    static const uint32_t masks[] = { 0x1u, 0x3u, 0x0u };
    for (size_t m = 0; m < G_N_ELEMENTS(masks); m++) {
        uint32_t c_m[] = { 0xf1800008u | (masks[m] << 8), 0x00401d06u,
                           0xbf810000u };
        RdnaSpirvModule spv_m = { 0 };
        uint32_t res_id = 0, emask = 0;
        g_assert_true(rdna_spirv_compile(c_m, G_N_ELEMENTS(c_m), &opt,
                                         &spv_m, err, sizeof(err)));
        for (uint32_t i = 5; i < spv_m.count; ) {
            uint32_t op = spv_m.words[i] & 0xffffu;
            uint32_t len = spv_m.words[i] >> 16;
            if (op == 105u && len >= 5u) {
                res_id = spv_m.words[i + 2];
            } else if (op == 81u && len >= 5u && spv_m.words[i + 3] == res_id) {
                emask |= 1u << spv_m.words[i + 4];
            }
            i += len;
        }
        g_assert_cmpuint(res_id, !=, 0u);
        g_assert_cmphex(emask, ==, masks[m]);
        rdna_spirv_free(&spv_m);
    }

    /* OpImageQueryLod is fragment-only in SPIR-V: compute must fail closed. */
    RdnaSpirvOptions cs_opt = {
        .stage = PROSPERO_STAGE_CS,
        .rsrc2 = 12u << 1,
    };
    g_assert_false(rdna_spirv_compile(code, G_N_ELEMENTS(code), &cs_opt,
                                      &spv, err, sizeof(err)));
}

/* MUBUF OP[7] is word 0 bit 25: 0x80..0x87 are the D16 format accesses. */
static void test_decode_buffer_d16(void)
{
    RdnaInsn insn;
    uint32_t op;

    for (op = 0; op < 16u; op++) {
        uint32_t full = (op & 7u) | ((op & 8u) ? 0x80u : 0u);
        uint32_t code[] = {
            0xe0000000u | (full & 0x7fu) << 18 | (full >> 7) << 25 | 1u << 13,
            0x80010203u,
        };

        decode(code, 2, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_BUFFER);
        g_assert_cmpuint(insn.op, ==, full);
        g_assert_true(insn.formatted);
        g_assert_cmpint(insn.d16, ==, full >= 0x80u);
        g_assert_cmpuint(insn.count, ==, (op & 3u) + 1u);
        g_assert_cmpuint(insn.mem_op, ==,
                         (op & 4u) ? RDNA_M_STORE : RDNA_M_LOAD);
    }
    /* A dword load with the high opcode bit set is not a dword load. */
    for (op = 0x88u; op < 0x100u; op++) {
        uint32_t code[] = {
            0xe0000000u | (op & 0x7fu) << 18 | 1u << 25, 0x80010203u,
        };

        decode(code, 2, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_INVALID);
    }
}

static void test_decode_image_a16_d16(void)
{
    static const struct {
        uint32_t op, dim, naddr, a16_naddr;
    } cases[] = {
        { 0x00, 1, 2, 1 },      /* image_load 2D: x y */
        { 0x00, 2, 3, 2 },      /* image_load 3D: x y z */
        { 0x01, 1, 3, 2 },      /* image_load_mip 2D: x y mip */
        { 0x20, 1, 2, 1 },      /* image_sample 2D: s t */
        { 0x24, 1, 3, 2 },      /* image_sample_l: s t lod */
        { 0x25, 1, 3, 2 },      /* image_sample_b: bias | s t */
        { 0x28, 1, 3, 2 },      /* image_sample_c: compare | s t */
        { 0x3d, 1, 5, 4 },      /* image_sample_c_b_o: off bias cmp | s t */
        { 0x20, 3, 3, 2 },      /* image_sample cube: s t face */
    };
    RdnaInsn insn;
    uint32_t i, bits;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        for (bits = 0; bits < 4u; bits++) {
            uint32_t code[] = {
                0xf0000000u | cases[i].op << 18 | 0xfu << 8 |
                cases[i].dim << 3,
                0x00400504u | (bits & 1u) << 30 | (bits >> 1) << 31,
            };

            decode(code, 2, &insn);
            g_assert_cmpint(insn.kind, ==, RDNA_K_IMAGE);
            g_assert_cmpint(insn.a16, ==, bits & 1u);
            g_assert_cmpint(insn.d16, ==, bits >> 1);
            g_assert_cmpuint(insn.ssamp, ==, 8);
            g_assert_cmpuint(insn.srsrc, ==, 0);
            g_assert_cmpuint(insn.naddr, ==,
                             (bits & 1u) ? cases[i].a16_naddr : cases[i].naddr);
        }
    }
}

/* What the translator cannot do yet it refuses, never reads as 32-bit. */
/* ------------------------------------------- image sampling and atomics */

static void decode_mimg_word(uint32_t op, uint32_t dim, uint32_t dmask,
                             uint32_t w1, RdnaInsn *insn)
{
    uint32_t code[] = {
        0xf0000000u | (op & 0x7fu) << 18 | op >> 7 | dmask << 8 | dim << 3,
        w1,
    };

    decode(code, 2, insn);
}

static void test_decode_image_forms(void)
{
    RdnaImageAddr a;
    RdnaInsn insn;
    uint32_t op;

    /* every opcode of the encoding: decoded as what it is, or invalid */
    for (op = 0; op < 256u; op++) {
        bool gather = op >= 0x40u && op < 0x60u;
        bool valid = op <= 0x01u || op == 0x08u || op == 0x09u ||
                     op == 0x0eu || (op >= 0x0fu && op <= 0x1fu && op != 0x13u)
                     || (op >= 0x20u && op <= 0x3fu) ||
                     (gather && (op & 7u) != 2u && (op & 7u) != 3u) ||
                     op == 0x60u || (op >= 0x68u && op <= 0x6fu) ||
                     op == 0xa0u ||
                     op == 0xa2u || op == 0xa3u || op == 0xaau ||
                     op == 0xabu || op == 0xb2u || op == 0xb3u ||
                     op == 0xbau || op == 0xbbu ||
                     (op >= 0xe8u && op <= 0xefu);

        decode_mimg_word(op, 1, 1, 0x00400504u, &insn);
        g_assert_cmpint(insn.kind == RDNA_K_IMAGE, ==, valid);
    }
    decode_mimg_word(0x47, 1, 3, 0x00400504u, &insn);     /* gather, 2 bits */
    g_assert_cmpint(insn.kind, ==, RDNA_K_INVALID);

    /* image_sample_c_d_cl_o 3D: off, cmp, dh xyz, dv xyz, s t r, clamp */
    decode_mimg_word(0x3b, 2, 0xf, 0x00400504u, &insn);
    g_assert_true(insn.img_offset && insn.img_compare && insn.img_deriv &&
                  insn.img_clamp);
    g_assert_cmpuint(insn.naddr, ==, 12);
    rdna_image_address(&insn, &a);
    g_assert_cmpuint(a.offset.slot, ==, 0);
    g_assert_cmpuint(a.zcompare.slot, ==, 1);
    g_assert_cmpuint(a.dh[2].slot, ==, 4);
    g_assert_cmpuint(a.dv[0].slot, ==, 5);
    g_assert_cmpuint(a.coord[2].slot, ==, 10);
    g_assert_cmpuint(a.last.slot, ==, 11);

    /* the same with A16: each derivative direction starts a register */
    decode_mimg_word(0x3b, 2, 0xf, 0x40400504u, &insn);
    g_assert_cmpuint(insn.naddr, ==, 8);
    rdna_image_address(&insn, &a);
    g_assert_cmpuint(a.dh[2].slot, ==, 3);
    g_assert_cmpuint(a.dh[2].half, ==, 1);
    g_assert_cmpuint(a.dv[0].slot, ==, 4);
    g_assert_cmpuint(a.dv[0].half, ==, 1);
    g_assert_cmpuint(a.coord[1].slot, ==, 6);
    g_assert_cmpuint(a.coord[1].half, ==, 2);
    g_assert_cmpuint(a.last.slot, ==, 7);
    g_assert_cmpuint(a.last.half, ==, 2);
    g_assert_cmpuint(a.zcompare.half, ==, 0);

    /* G16: only the derivatives are halves; 1D has one per direction */
    decode_mimg_word(0xa2, 0, 1, 0x00400504u, &insn);
    g_assert_true(insn.img_g16);
    g_assert_cmpuint(insn.naddr, ==, 3);
    decode_mimg_word(0xa2, 3, 1, 0x00400504u, &insn);
    g_assert_cmpuint(insn.naddr, ==, 5);    /* dh, dv, s t face */

    /* image_sample_b_o with A16: the bias is a half in its own register */
    decode_mimg_word(0x35, 1, 1, 0x40400504u, &insn);
    g_assert_cmpuint(insn.naddr, ==, 3);
    rdna_image_address(&insn, &a);
    g_assert_cmpuint(a.bias.slot, ==, 1);
    g_assert_cmpuint(a.bias.half, ==, 1);
    g_assert_cmpuint(a.coord[0].slot, ==, 2);

    /* gather4_c_lz_o cube: off, cmp, s t face */
    decode_mimg_word(0x5f, 3, 1, 0x00400504u, &insn);
    g_assert_true(insn.img_gather && !insn.img_sample);
    g_assert_cmpuint(insn.naddr, ==, 5);

    /* MSAA load: x y [slice] fragment */
    decode_mimg_word(0x00, 6, 0xf, 0x00400504u, &insn);
    g_assert_cmpuint(insn.naddr, ==, 3);
    decode_mimg_word(0x00, 7, 0xf, 0x00400504u, &insn);
    g_assert_cmpuint(insn.naddr, ==, 4);

    decode_mimg_word(0x11, 1, 1, 0x00400504u, &insn);
    g_assert_cmpuint(insn.mem_op, ==, RDNA_M_ATOMIC);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_ADD);
    g_assert_cmpuint(insn.naddr, ==, 2);
    decode_mimg_word(0x1e, 5, 1, 0x00400504u, &insn);
    g_assert_cmpuint(insn.alu, ==, RDNA_A_FMIN);
    g_assert_cmpuint(insn.naddr, ==, 3);

    /* NSA: one extra dword names four registers after the first */
    {
        uint32_t nsa[] = { 0xf0000000u | 0x25u << 18 | 0xfu << 8 | 1u << 3 |
                           1u << 1, 0x00400504u, 0x0a090807u };

        decode(nsa, 3, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_IMAGE);
        g_assert_cmpuint(insn.len, ==, 3);
        g_assert_cmpuint(insn.addr_reg[0], ==, 4);
        g_assert_cmpuint(insn.addr_reg[2], ==, 8);
        /* sample_c_d_cl_o 3D needs twelve: one dword is too few */
        nsa[0] = 0xf0000000u | 0x3bu << 18 | 0xfu << 8 | 2u << 3 | 1u << 1;
        decode(nsa, 3, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_INVALID);
    }
}

/* Validate a module if the Vulkan SDK's validator is on the PATH. */
static void spirv_validate(const RdnaSpirvModule *spv, const char *what)
{
    static gsize found;
    static char *val;
    g_autofree char *path = NULL, *out = NULL;
    g_autoptr(GError) error = NULL;
    int fd, status = 0;

    if (g_once_init_enter(&found)) {
        val = g_find_program_in_path("spirv-val");
        g_once_init_leave(&found, 1);
    }
    if (!val) {
        return;
    }
    fd = g_file_open_tmp("prospero-XXXXXX.spv", &path, &error);
    g_assert_no_error(error);
    close(fd);
    g_assert_true(g_file_set_contents(path, (const char *)spv->words,
                                      spv->count * 4u, &error));
    {
        char *argv[] = { val, (char *)"--target-env", (char *)"vulkan1.1",
                         path, NULL };

        g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL,
                                   NULL, NULL, &out, &status, &error));
    }
    if (status) {
        g_error("%s: spirv-val (module %s):\n%s", what, path, out);
    }
    unlink(path);
}

/*
 * One MIMG instruction as a shader: v[20:] = op(v[4:], s[0:7], s[8:11]).
 * False, with the reason in err, when the translator refuses it.
 */
static bool compile_image(uint32_t op, uint32_t dim, uint32_t flags,
                          ProsperoShaderStage stage, uint32_t host_views,
                          char *err, size_t err_len)
{
    uint32_t dmask = op >= 0x40u && op < 0x60u ? 1u
                     : op >= 0x0fu && op <= 0x1fu ? 1u : 0xfu;
    uint32_t code[] = {
        0xf0000000u | (op & 0x7fu) << 18 | op >> 7 | dmask << 8 | dim << 3,
        0x00401404u | flags,
        S_ENDPGM,
    };
    RdnaSpirvOptions opt = {
        .stage = stage,
        .rsrc2 = 12u << 1,
        .local = { 8, 8, 1 },
        .host_views = host_views,
    };
    RdnaSpirvModule spv = { 0 };
    g_autofree char *what = g_strdup_printf("image op 0x%x dim %u flags 0x%x "
                                            "stage %d", op, dim, flags, stage);

    if (!rdna_spirv_compile(code, G_N_ELEMENTS(code), &opt, &spv, err,
                            err_len)) {
        g_assert_cmpint(err[0], !=, 0);
        return false;
    }
    spirv_validate(&spv, what);
    rdna_spirv_free(&spv);
    return true;
}

static void test_spirv_image_forms(void)
{
    static const uint32_t loads[] = { 0x00, 0x01, 0x0e };
    static const uint32_t samples[] = {
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a,
        0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35,
        0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        0x40, 0x41, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4c, 0x4d, 0x4e,
        0x4f, 0x50, 0x51, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5c, 0x5d,
        0x5e, 0x5f, 0x60, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f,
        0xa0, 0xa2, 0xa3, 0xaa, 0xab, 0xb2, 0xb3, 0xba, 0xbb, 0xe8, 0xef,
    };
    const uint32_t all = (1u << RDNA_VIEW_COUNT) - 1u;
    uint32_t i, dim, bits;
    char err[256] = { 0 };

    /* 2D: every form in a pixel shader, with and without A16 and D16 */
    for (bits = 0; bits < 4u; bits++) {
        for (i = 0; i < G_N_ELEMENTS(samples); i++) {
            bool lod = samples[i] == 0x60u;
            bool ok = compile_image(samples[i], 1, bits << 30,
                                    PROSPERO_STAGE_PS, 0, err, sizeof(err));

            g_assert_cmpint(ok, ==, !(lod && bits >> 1));
        }
        for (i = 0; i < G_N_ELEMENTS(loads); i++) {
            bool ok = compile_image(loads[i], 1, bits << 30,
                                    PROSPERO_STAGE_PS, 0, err, sizeof(err));

            g_assert_cmpint(ok, ==, !(loads[i] == 0x0eu && bits >> 1));
        }
    }
    /* outside a pixel shader only get_lod needs quads */
    for (i = 0; i < G_N_ELEMENTS(samples); i++) {
        bool ok = compile_image(samples[i], 1, 0, PROSPERO_STAGE_CS, 0, err,
                                sizeof(err));

        g_assert_cmpint(ok, ==, samples[i] != 0x60u);
    }
    /* other dimensions: the views the host has to create for them */
    for (dim = 0; dim < 8u; dim++) {
        bool flat = dim <= 1u;
        bool msaa = dim >= 6u;

        for (i = 0; i < G_N_ELEMENTS(samples); i++) {
            /* gather4 has no 1D or 3D form */
            if (samples[i] >= 0x40u && samples[i] < 0x60u &&
                (dim == 0u || dim == 2u || dim == 4u)) {
                continue;
            }
            g_assert_cmpint(compile_image(samples[i], dim, 0,
                                          PROSPERO_STAGE_PS, all, err,
                                          sizeof(err)), ==, !msaa);
            g_assert_cmpint(compile_image(samples[i], dim, 0,
                                          PROSPERO_STAGE_PS, 0, err,
                                          sizeof(err)), ==, flat);
            if (!flat) {
                g_assert_nonnull(strstr(err, msaa ? "MSAA" : "host_views"));
            }
        }
        g_assert_true(compile_image(0x0e, dim, 0, PROSPERO_STAGE_CS, 0, err,
                                    sizeof(err)));
        for (i = 0; i < 2u; i++) {
            g_assert_true(compile_image(loads[i], dim, 0, PROSPERO_STAGE_CS,
                                        all, err, sizeof(err)));
            g_assert_cmpint(compile_image(loads[i], dim, 0, PROSPERO_STAGE_CS,
                                          0, err, sizeof(err)), ==, flat);
        }
    }
    /* left to the software backend, and why */
    for (i = 0x0f; i <= 0x1f; i++) {
        if (i == 0x13u) {
            continue;
        }
        g_assert_false(compile_image(i, 1, 0, PROSPERO_STAGE_CS, all, err,
                                     sizeof(err)));
        g_assert_nonnull(strstr(err, "atomic"));
    }
    g_assert_true(compile_image(0x08, 1, 0, PROSPERO_STAGE_CS, 0, err,
                                sizeof(err)));
    g_assert_true(compile_image(0x08, 1, 1u << 30, PROSPERO_STAGE_CS, 0, err,
                                sizeof(err)));
    g_assert_true(compile_image(0x08, 1, 1u << 31, PROSPERO_STAGE_CS, 0, err,
                                sizeof(err)));
    g_assert_false(compile_image(0x09, 1, 0, PROSPERO_STAGE_CS, 0, err,
                                 sizeof(err)));
    /* stores: 2D, 3D, cube and 2D array, whatever views the host has */
    for (dim = 0; dim < 8u; dim++) {
        g_assert_cmpint(compile_image(0x08, dim, 0, PROSPERO_STAGE_CS, 0, err,
                                      sizeof(err)), ==, (0x2eu >> dim) & 1u);
    }
    g_assert_false(compile_image(0x08, 1, 0, PROSPERO_STAGE_PS, 0, err,
                                 sizeof(err)));
}

/* Calls, computed jumps, traps and the other scalar control forms. */
static void test_decode_control_and_movrel(void)
{
    static const struct {
        uint32_t code[2];
        uint8_t kind;
        uint32_t alu;
    } cases[] = {
        { { 0xbe80200cu }, RDNA_K_SETPC, 0 },       /* s_setpc_b64 s12 */
        { { 0xbb0e0002u }, RDNA_K_CALL, 0 },        /* s_call_b64 s14, 2 */
        { { 0xbd8e0002u }, RDNA_K_SUBVLOOP, 0 },    /* ..._loop_begin */
        { { 0xbe0e0000u }, RDNA_K_SUBVLOOP, 1 },          /* ..._loop_end */
        { { 0xbf920000u }, RDNA_K_TRAP, 0 },        /* s_trap 0 */
        { { 0xbf8d0001u }, RDNA_K_TRAP, 0 },        /* s_sethalt 1 */
        { { 0xbf8d0000u }, RDNA_K_NOP, 0 },         /* s_sethalt 0 */
        { { 0xbf8b0001u }, RDNA_K_ENDPGM, 0 },      /* s_setkill 1 */
        { { 0xbe9a2e14u }, RDNA_K_SMOVREL, RDNA_SREL_SOURCE },
        { { 0xbe943015u }, RDNA_K_SMOVREL, RDNA_SREL_DEST },
        { { 0xbe944914u }, RDNA_K_SMOVREL, RDNA_SREL_BOTH_2 },
        { { 0xbe8e460cu }, RDNA_K_WREXEC, RDNA_A_ANDN1 },   /* b32 */
        { { 0xbe8e470cu }, RDNA_K_WREXEC, RDNA_A_ANDN2 },
        { { 0x7e10cb09u }, RDNA_K_VSWAP, 0 },       /* v_swap_b32 v8, v9 */
        { { 0x7e10d109u }, RDNA_K_VSWAP, 1 },       /* v_swaprel_b32 */
    };
    static const uint32_t addtid[] = { 0xdc588000u, 0x01080000u };
    static const uint32_t d16_hi[] = { 0xe06c0000u, 0x80000100u };
    RdnaInsn insn;

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        decode(cases[i].code, G_N_ELEMENTS(cases[i].code), &insn);
        g_assert_cmpint(insn.kind, ==, cases[i].kind);
        if (insn.kind != RDNA_K_NOP && insn.kind != RDNA_K_ENDPGM &&
            insn.kind != RDNA_K_TRAP && insn.kind != RDNA_K_CALL &&
            insn.kind != RDNA_K_SETPC) {
            g_assert_cmpuint(insn.alu, ==, cases[i].alu);
        }
    }
    decode(addtid, 2, &insn);               /* global_load_dword_addtid */
    g_assert_cmpint(insn.kind, ==, RDNA_K_FLAT);
    g_assert_true(insn.add_tid);
    decode(d16_hi, 2, &insn);               /* buffer_store_short_d16_hi */
    g_assert_cmpint(insn.mem_op, ==, RDNA_M_STORE);
    g_assert_true(insn.d16_hi);
    g_assert_cmpuint(insn.elem_bytes, ==, 2);
}

/* A call's target lies past the first s_endpgm; s_setpc_b64 returns. */
static void test_program_extent_follows_calls(void)
{
    uint32_t code[] = {
        0xbb0e0001u,            /* s_call_b64 s14, +1 */
        S_ENDPGM,
        0xbe80200eu,            /* s_setpc_b64 s14 */
        0, 0,
    };
    bool complete = false;

    g_assert_cmpuint(rdna_program_extent(code, G_N_ELEMENTS(code), &complete),
                     ==, 3);
    g_assert_true(complete);
}

static uint64_t f64_bits(double d)
{
    uint64_t u;

    memcpy(&u, &d, sizeof(u));
    return u;
}

static void test_eval_new_operations(void)
{
    const uint64_t nan = 0x7ff4000000000001ULL, inf = 0x7ff0000000000000ULL;
    uint64_t r;
    int flag;

    /* 53 bits of 2/pi: segment 0 is its leading digits, cut off */
    g_assert_cmphex(rdna_eval_x(RDNA_X_TRIG_PREOP_F64, f64_bits(1.0), 0, 0,
                                0, false), ==, 0x3fe45f306dc9c882ULL);
    g_assert_cmpuint(rdna_two_over_pi_word(0), ==, 0xa2f9836eu);
    g_assert_cmpuint(rdna_two_over_pi_word(38), ==, 0);
    /* a quiet numerator NaN wins, 0/0 is the default NaN */
    g_assert_cmphex(rdna_eval_x(RDNA_X_DIV_FIXUP_F64, 0, nan, nan + 1,
                                0, false), ==, nan + 1);
    g_assert_cmphex(rdna_eval_x(RDNA_X_DIV_FIXUP_F64, 0, 0, 0, 0, false),
                    ==, 0x7ff8000000000000ULL);
    g_assert_cmphex(rdna_eval_x(RDNA_X_MIN_F64, nan, f64_bits(2.0), 0,
                                0, false), ==, f64_bits(2.0));
    g_assert_cmphex(rdna_eval_x(RDNA_X_CVT_I32_F64, inf, 0, 0, 0, false),
                    ==, 0x7fffffffu);
    g_assert_cmphex(rdna_eval_x(RDNA_X_CVT_U32_F64, nan, 0, 0, 0, false),
                    ==, 0);
    g_assert_cmphex(rdna_eval_x(RDNA_X_DOT4_I32_I8, 0xff000001u, 0x7f000002u,
                                10, 0, false), ==, (uint32_t)(10 + 2 - 127));
    g_assert_cmphex(rdna_eval_x(RDNA_X_SAD_U8, 0x01020304u, 0x04030201u,
                                0xfffffffeu, 0, true), ==, 0xffffffffu);
    g_assert_cmphex(rdna_eval_x(RDNA_X_MQSAD_U32_U8, 0x05050505u,
                                0x00000300u, 7, 0, false), ==, 9);

    g_assert_true(rdna_eval_alu(RDNA_A_CSUB, false, 3, 4, 0, 0, &r, &flag));
    g_assert_cmpuint((uint32_t)r, ==, 0);
    /* -0 == +0 swaps; a NaN never does */
    g_assert_true(rdna_eval_alu(RDNA_A_FCMPSWAP, false, 0x80000000u, 5, 0, 0,
                                &r, &flag));
    g_assert_cmpuint((uint32_t)r, ==, 5);
    g_assert_true(rdna_eval_alu(RDNA_A_AFMIN, false, 0x3f800000u, 0x7fc00000u,
                                0, 0, &r, &flag));
    g_assert_cmphex((uint32_t)r, ==, 0x3f800000u);
    /* v_mad_u64_u32 carries out of the 64-bit add */
    g_assert_true(rdna_eval_alu(RDNA_A_MAD_U64, true, 0xffffffffu, 2,
                                UINT64_MAX, 0, &r, &flag));
    g_assert_cmpint(flag, ==, 1);
}

static void test_unknown_instruction_is_named(void)
{
    static const struct {
        uint32_t code[3];
        const char *name;
    } cases[] = {
        { { 0x7e00fe00u, S_ENDPGM }, "VOP1 op 0x7f" },
        { { 0xbfbf0000u, S_ENDPGM }, "SOPP op 0x3f" },
        { { 0xf0000f01u, 0, S_ENDPGM }, "MIMG op 0x80" },  /* msaa_load */
        { { 0xf04c0100u, 0, S_ENDPGM }, "MIMG op 0x13" },   /* no rsub */
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        RdnaSpirvOptions opt = { .stage = PROSPERO_STAGE_CS };
        RdnaSpirvModule spv = { 0 };
        char err[256] = { 0 };
        RdnaInsn insn;

        decode(cases[i].code, G_N_ELEMENTS(cases[i].code), &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_INVALID);
        g_assert_false(rdna_spirv_compile(cases[i].code,
                                          G_N_ELEMENTS(cases[i].code), &opt,
                                          &spv, err, sizeof(err)));
        g_assert_nonnull(strstr(err, "unknown instruction"));
        g_assert_nonnull(strstr(err, cases[i].name));
    }
}

static void test_spirv_refuses_16bit_memory(void)
{
    static const uint32_t buffer[] = {
        0xe2002000u, 0x80000000u, S_ENDPGM,     /* format_d16_x v0 */
    };
    RdnaSpirvOptions opt = {
        .stage = PROSPERO_STAGE_CS,
        .rsrc2 = 12u << 1,
    };
    RdnaSpirvModule spv = { 0 };
    char err[256] = { 0 };

    /* image D16 and A16 are translated: test_spirv_image_forms */
    g_assert_false(rdna_spirv_compile(buffer, 3, &opt, &spv,
                                      err, sizeof(err)));
    g_assert_nonnull(strstr(err, "D16"));
}

/* Every typed compare, e32 and VOP3 form. */
static void test_decode_vcmpx(void)
{
    static const struct {
        uint8_t first, count, type, cmp, wide;
    } ranges[] = {
        { 0x20, 16, RDNA_T_F64, 0, 3 }, { 0x30, 16, RDNA_T_F64, 0, 3 },
        { 0x89, 6, RDNA_T_I16, 1, 0 }, { 0x99, 6, RDNA_T_I16, 1, 0 },
        { 0x8f, 1, RDNA_T_F16, RDNA_C_CLASS, 0 },
        { 0x9f, 1, RDNA_T_F16, RDNA_C_CLASS, 0 },
        { 0xa0, 8, RDNA_T_I64, 0, 3 }, { 0xb0, 8, RDNA_T_I64, 0, 3 },
        { 0xa8, 1, RDNA_T_F64, RDNA_C_CLASS, 1 },
        { 0xb8, 1, RDNA_T_F64, RDNA_C_CLASS, 1 },
        { 0xa9, 6, RDNA_T_U16, 1, 0 }, { 0xb9, 6, RDNA_T_U16, 1, 0 },
        { 0xe0, 8, RDNA_T_U64, 0, 3 }, { 0xf0, 8, RDNA_T_U64, 0, 3 },
        { 0xc8, 8, RDNA_T_F16, 0, 0 }, { 0xd8, 8, RDNA_T_F16, 0, 0 },
        { 0xe8, 8, RDNA_T_F16, 8, 0 }, { 0xf8, 8, RDNA_T_F16, 8, 0 },
    };
    /* the order of the eight integer predicates */
    static const uint8_t icmp[8] = {
        RDNA_C_F, RDNA_C_LT, RDNA_C_EQ, RDNA_C_LE,
        RDNA_C_GT, RDNA_C_LG, RDNA_C_GE, RDNA_C_TRU,
    };
    uint32_t i, k;

    for (i = 0; i < G_N_ELEMENTS(ranges); i++) {
        for (k = 0; k < ranges[i].count; k++) {
            uint32_t op = ranges[i].first + k;
            uint32_t type = ranges[i].type, cmp = ranges[i].cmp + k;
            uint32_t e32[] = { 0x7c000000u | op << 17 | 2u << 9 | (256u + 1u) };
            uint32_t e64[] = { 0xd4000000u | op << 16 | 4u,
                               (256u + 1u) | (256u + 2u) << 9 };
            RdnaInsn insn;

            if (ranges[i].cmp != RDNA_C_CLASS &&
                type != RDNA_T_F16 && type != RDNA_T_F64) {
                cmp = icmp[(op & 7u)];
            }
            decode(e32, 1, &insn);
            g_assert_cmpint(insn.kind, ==, RDNA_K_VCMPX);
            g_assert_cmpuint(insn.cmp_type, ==, type);
            g_assert_cmpuint(insn.alu, ==, cmp);
            g_assert_cmpuint(insn.src_wide, ==, ranges[i].wide);
            g_assert_cmpint(insn.cmpx, ==, (op & 0x10u) != 0);
            decode(e64, 2, &insn);
            g_assert_cmpint(insn.kind, ==, RDNA_K_VCMPX);
            g_assert_cmpuint(insn.sdst, ==, 4);
            g_assert_cmpuint(insn.alu, ==, cmp);
        }
    }
}

/* Every added VOP1, VOP2, VOP3 and packed int16 opcode. */
static void test_decode_valux(void)
{
    static const uint16_t vop1[][2] = {
        { 0x04, RDNA_X_CVT_F64_I32 }, { 0x0e, RDNA_X_CVT_OFF_F32_I4 },
        { 0x0f, RDNA_X_CVT_F32_F64 }, { 0x10, RDNA_X_CVT_F64_F32 },
        { 0x16, RDNA_X_CVT_F64_U32 }, { 0x17, RDNA_X_TRUNC_F64 },
        { 0x18, RDNA_X_CEIL_F64 }, { 0x1a, RDNA_X_FLOOR_F64 },
        { 0x2f, RDNA_X_RCP_F64 }, { 0x3e, RDNA_X_FRACT_F64 },
        { 0x50, RDNA_X_CVT_F16_U16 }, { 0x51, RDNA_X_CVT_F16_I16 },
        { 0x52, RDNA_X_CVT_U16_F16 }, { 0x53, RDNA_X_CVT_I16_F16 },
        { 0x54, RDNA_X_RCP_F16 }, { 0x55, RDNA_X_SQRT_F16 },
        { 0x56, RDNA_X_RSQ_F16 }, { 0x57, RDNA_X_LOG_F16 },
        { 0x58, RDNA_X_EXP_F16 }, { 0x5b, RDNA_X_FLOOR_F16 },
        { 0x5c, RDNA_X_CEIL_F16 }, { 0x5d, RDNA_X_TRUNC_F16 },
        { 0x5e, RDNA_X_RNDNE_F16 }, { 0x5f, RDNA_X_FRACT_F16 },
        { 0x60, RDNA_X_SIN_F16 }, { 0x61, RDNA_X_COS_F16 },
    }, vop2[][2] = {
        { 0x02, RDNA_X_DOT2C_F32 }, { 0x32, RDNA_X_ADD_F16 },
        { 0x33, RDNA_X_SUB_F16 }, { 0x34, RDNA_X_SUBREV_F16 },
        { 0x35, RDNA_X_MUL_F16 }, { 0x36, RDNA_X_FMA_F16 },
        { 0x37, RDNA_X_FMA_F16 }, { 0x38, RDNA_X_FMA_F16 },
        { 0x39, RDNA_X_MAX_F16 }, { 0x3a, RDNA_X_MIN_F16 },
        { 0x3c, RDNA_X_PK_FMAC_F16 },
    }, vop3[][2] = {
        { 0x14c, RDNA_X_FMA_F64 }, { 0x164, RDNA_X_ADD_F64 },
        { 0x165, RDNA_X_MUL_F64 }, { 0x166, RDNA_X_MIN_F64 },
        { 0x167, RDNA_X_MAX_F64 }, { 0x171, RDNA_X_MSAD_U8 },
        { 0x303, RDNA_X_ADD_U16 }, { 0x304, RDNA_X_SUB_U16 },
        { 0x305, RDNA_X_MUL_LO_U16 }, { 0x307, RDNA_X_LSHR_B16 },
        { 0x308, RDNA_X_ASHR_I16 }, { 0x309, RDNA_X_MAX_U16 },
        { 0x30a, RDNA_X_MAX_I16 }, { 0x30b, RDNA_X_MIN_U16 },
        { 0x30c, RDNA_X_MIN_I16 }, { 0x30d, RDNA_X_ADD_I16 },
        { 0x30e, RDNA_X_SUB_I16 }, { 0x314, RDNA_X_LSHL_B16 },
        { 0x340, RDNA_X_MAD_U16 }, { 0x34b, RDNA_X_FMA_F16 },
        { 0x351, RDNA_X_MIN3_F16 }, { 0x352, RDNA_X_MIN3_I16 },
        { 0x353, RDNA_X_MIN3_U16 }, { 0x354, RDNA_X_MAX3_F16 },
        { 0x355, RDNA_X_MAX3_I16 }, { 0x356, RDNA_X_MAX3_U16 },
        { 0x357, RDNA_X_MED3_F16 }, { 0x358, RDNA_X_MED3_I16 },
        { 0x359, RDNA_X_MED3_U16 }, { 0x35e, RDNA_X_MAD_I16 },
        { 0x368, RDNA_X_PKNORM_I16_F32 }, { 0x369, RDNA_X_PKNORM_U16_F32 },
        { 0x36a, RDNA_X_PK_U16_U32 }, { 0x36b, RDNA_X_PK_I16_I32 },
        { 0x377, RDNA_X_PERMLANE16 }, { 0x378, RDNA_X_PERMLANEX16 },
        /* VOP3 forms of the VOP1 and VOP2 opcodes */
        { 0x102, RDNA_X_DOT2C_F32 }, { 0x132, RDNA_X_ADD_F16 },
        { 0x13a, RDNA_X_MIN_F16 }, { 0x1d4, RDNA_X_RCP_F16 },
    };
    RdnaInsn insn;
    uint32_t i;

    for (i = 0; i < G_N_ELEMENTS(vop1); i++) {
        uint32_t code[] = { 0x7e000000u | 1u << 17 | vop1[i][0] << 9 | 258u };

        decode(code, 1, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_VALUX);
        g_assert_cmpuint(insn.alu, ==, vop1[i][1]);
        g_assert_cmpuint(insn.nsrc, ==, 1);
    }
    for (i = 0; i < G_N_ELEMENTS(vop2); i++) {
        uint32_t code[] = { vop2[i][0] << 25 | 1u << 17 | 3u << 9 | 258u,
                            0x1234u };

        decode(code, 2, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_VALUX);
        g_assert_cmpuint(insn.alu, ==, vop2[i][1]);
        g_assert_cmpuint(insn.len, ==,
                         vop2[i][0] == 0x37 || vop2[i][0] == 0x38 ? 2 : 1);
    }
    for (i = 0; i < G_N_ELEMENTS(vop3); i++) {
        uint32_t code[] = { 0xd4000000u | vop3[i][0] << 16 | 0xbu << 11 | 1u,
                            258u | 259u << 9 | 260u << 18 };

        decode(code, 2, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_VALUX);
        g_assert_cmpuint(insn.alu, ==, vop3[i][1]);
        g_assert_cmpuint(insn.op_sel, ==, 0xb);
    }
    for (i = 0; i <= 0x12; i++) {
        uint32_t code[] = { 0xcc000000u | i << 16 | 1u,
                            258u | 259u << 9 | 260u << 18 };

        decode(code, 2, &insn);
        g_assert_cmpint(insn.kind, ==,
                        i <= 0x0d ? RDNA_K_VALUX : RDNA_K_VOP3P);
        g_assert_cmpuint(rdna_vop3p_xop(i), !=, RDNA_X_NONE);
    }
    {   /* e32 bcnt and mbcnt; v_interp_p1ll_f16 with the high half */
        uint32_t bcnt[] = { 0x22u << 25 | 1u << 17 | 3u << 9 | 258u };
        uint32_t mbcnt[] = { 0x23u << 25 | 1u << 17 | 3u << 9 | 193u };
        uint32_t p1[] = { 0xd7420005u, (3u | 2u << 6 | 1u << 8) | 256u << 9 };
        uint32_t p2[] = { 0xd75a4005u, 3u | 257u << 9 | 261u << 18 };

        decode(bcnt, 1, &insn);
        g_assert_cmpuint(insn.alu, ==, RDNA_A_BCNT_ADD);
        decode(mbcnt, 1, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_LANE);
        g_assert_cmpuint(insn.alu, ==, RDNA_LANE_MBCNT_LO);
        decode(p1, 2, &insn);
        g_assert_cmpint(insn.kind, ==, RDNA_K_INTERP);
        g_assert_cmpuint(insn.alu, ==, 3);
        g_assert_cmpuint(insn.attr, ==, 3);
        g_assert_cmpuint(insn.chan, ==, 2);
        g_assert_cmpuint(insn.op_sel & 1, ==, 1);
        decode(p2, 2, &insn);
        g_assert_cmpuint(insn.alu, ==, 4);
        g_assert_cmpuint(insn.vsrc[0], ==, 1);
        g_assert_cmpuint(insn.vsrc[1], ==, 5);
        g_assert_cmpuint(insn.op_sel, ==, 8);
    }
}

#define F32_NAN 0x7fabc000u
#define D(x) G_GUINT64_CONSTANT(x)

static void test_eval_x(void)
{
    static const struct {
        uint32_t xop;
        uint64_t a, b, c, want;
        uint32_t omod;
        bool clamp;
    } cases[] = {
        { RDNA_X_ADD_F16, 0x3c00, 0x4000, 0, 0x4200, 0, false },
        { RDNA_X_ADD_F16, 0x7c01, 0x3c00, 0, 0x7e01, 0, false },   /* sNaN */
        { RDNA_X_ADD_F16, 0x3c00, 0xfd55, 0, 0xff55, 0, false },
        { RDNA_X_ADD_F16, 0x7c00, 0xfc00, 0, 0x7e00, 0, false },   /* inf-inf */
        { RDNA_X_ADD_F16, 0x8000, 0x8000, 0, 0x8000, 0, false },   /* -0 */
        { RDNA_X_ADD_F16, 0x0001, 0x0001, 0, 0x0002, 0, false },   /* denorm */
        { RDNA_X_ADD_F16, 0x7bff, 0x7bff, 0, 0x7c00, 0, false },   /* overflow */
        { RDNA_X_ADD_F16, 0x7e00, 0x3c00, 0, 0, 0, true },
        { RDNA_X_ADD_F16, 0x3c00, 0x3c00, 0, 0x3c00, 0, true },
        { RDNA_X_SUB_F16, 0x3c00, 0x4000, 0, 0xbc00, 0, false },
        { RDNA_X_SUBREV_F16, 0x3c00, 0x4000, 0, 0x3c00, 0, false },
        { RDNA_X_MUL_F16, 0x0001, 0x3800, 0, 0x0000, 0, false },   /* to even */
        { RDNA_X_MUL_F16, 0x0003, 0x3800, 0, 0x0002, 0, false },
        { RDNA_X_MUL_F16, 0x3c00, 0x4000, 0, 0x3c00, 3, false },
        /* 145/4096 * 113/8192 = 2^-11 + 2^-25: f32 alone would tie to 1.0 */
        { RDNA_X_FMA_F16, 0x2888, 0x2310, 0x3c00, 0x3c01, 0, false },
        { RDNA_X_FMA_F16, 0x3c01, 0x3c01, 0x8000, 0x3c02, 0, false },
        { RDNA_X_MIN_F16, 0x0000, 0x8000, 0, 0x8000, 0, false },
        { RDNA_X_MAX_F16, 0x8000, 0x0000, 0, 0x0000, 0, false },
        { RDNA_X_MIN_F16, 0x7e00, 0x3c00, 0, 0x3c00, 0, false },
        { RDNA_X_MAX_F16, 0x7e00, 0x7c01, 0, 0x7e01, 0, false },
        { RDNA_X_MED3_F16, 0x3c00, 0x4400, 0x4000, 0x4000, 0, false },
        { RDNA_X_MED3_F16, 0x7e00, 0x4400, 0x4000, 0x4000, 0, false },
        { RDNA_X_MIN3_F16, 0x3c00, 0xc000, 0x4000, 0xc000, 0, false },
        { RDNA_X_MAX3_F16, 0x3c00, 0xc000, 0x4000, 0x4000, 0, false },
        { RDNA_X_RCP_F16, 0x8000, 0, 0, 0xfc00, 0, false },
        { RDNA_X_RCP_F16, 0x7c00, 0, 0, 0x0000, 0, false },
        { RDNA_X_SQRT_F16, 0x8000, 0, 0, 0x8000, 0, false },
        { RDNA_X_SQRT_F16, 0xbc00, 0, 0, 0x7e00, 0, false },
        { RDNA_X_SQRT_F16, 0x4400, 0, 0, 0x4000, 0, false },
        { RDNA_X_RSQ_F16, 0x4400, 0, 0, 0x3800, 0, false },
        { RDNA_X_LOG_F16, 0x0000, 0, 0, 0xfc00, 0, false },
        { RDNA_X_LOG_F16, 0x4800, 0, 0, 0x4200, 0, false },        /* 8 -> 3 */
        { RDNA_X_EXP_F16, 0x4200, 0, 0, 0x4800, 0, false },
        { RDNA_X_EXP_F16, 0xfc00, 0, 0, 0x0000, 0, false },
        { RDNA_X_SIN_F16, 0x3800, 0, 0, 0x0000, 0, false },        /* half turn */
        { RDNA_X_SIN_F16, 0x3400, 0, 0, 0x3c00, 0, false },
        { RDNA_X_COS_F16, 0x3400, 0, 0, 0x0000, 0, false },
        { RDNA_X_FRACT_F16, 0x8001, 0, 0, 0x3bff, 0, false },      /* not 1.0 */
        { RDNA_X_CEIL_F16, 0xb800, 0, 0, 0x8000, 0, false },
        { RDNA_X_RNDNE_F16, 0x4100, 0, 0, 0x4000, 0, false },      /* 2.5 */
        { RDNA_X_CVT_F16_U16, 0xffff, 0, 0, 0x7c00, 0, false },
        { RDNA_X_CVT_F16_I16, 0xffff, 0, 0, 0xbc00, 0, false },
        { RDNA_X_CVT_U16_F16, 0xfc00, 0, 0, 0, 0, false },
        { RDNA_X_CVT_U16_F16, 0x7c00, 0, 0, 0xffff, 0, false },
        { RDNA_X_CVT_I16_F16, 0x7e00, 0, 0, 0, 0, false },
        { RDNA_X_CVT_I16_F16, 0xfc00, 0, 0, 0x8000, 0, false },
        { RDNA_X_CVT_F16_F32, F32_NAN, 0, 0, 0x7f5e, 0, false },
        { RDNA_X_CVT_F16_F32, 0x477ff000u, 0, 0, 0x7c00, 0, false },
        { RDNA_X_CVT_F16_F32, 0x33800000u, 0, 0, 0x0001, 0, false },
        { RDNA_X_CVT_F32_F16, 0x7c01, 0, 0, 0x7fc02000u, 0, false },
        { RDNA_X_CVT_F32_F16, 0x0001, 0, 0, 0x33800000u, 0, false },
        { RDNA_X_ADD_U16, 0xffff, 2, 0, 0x0001, 0, false },
        { RDNA_X_ADD_U16, 0xffff, 2, 0, 0xffff, 0, true },
        { RDNA_X_SUB_U16, 1, 2, 0, 0x0000, 0, true },
        { RDNA_X_ADD_I16, 0x7fff, 1, 0, 0x8000, 0, false },
        { RDNA_X_ADD_I16, 0x7fff, 1, 0, 0x7fff, 0, true },
        { RDNA_X_SUB_I16, 0x8000, 1, 0, 0x8000, 0, true },
        { RDNA_X_LSHL_B16, 4, 0x1234, 0, 0x2340, 0, false },
        { RDNA_X_LSHR_B16, 4, 0x8000, 0, 0x0800, 0, false },
        { RDNA_X_ASHR_I16, 4, 0x8000, 0, 0xf800, 0, false },
        { RDNA_X_MIN_I16, 0xffff, 1, 0, 0xffff, 0, false },
        { RDNA_X_MIN_U16, 0xffff, 1, 0, 1, 0, false },
        { RDNA_X_MAD_U16, 0xffff, 0xffff, 0xffff, 0x0000, 0, false },
        { RDNA_X_MAD_U16, 0xffff, 0xffff, 0xffff, 0xffff, 0, true },
        { RDNA_X_MAD_I16, 0x8000, 0x8000, 0, 0x7fff, 0, true },
        { RDNA_X_MED3_I16, 0xffff, 5, 3, 3, 0, false },
        { RDNA_X_MED3_U16, 0xffff, 5, 3, 5, 0, false },
        /* 1*1 + 2*2 + 0.5 */
        { RDNA_X_DOT2C_F32, 0x40003c00u, 0x40003c00u, 0x3f000000u,
          0x40b00000u, 0, false },
        { RDNA_X_PK_FMAC_F16, 0x40003c00u, 0x40003c00u, 0x3c003c00u,
          0x45004000u, 0, false },
        { RDNA_X_CVT_OFF_F32_I4, 0x8, 0, 0, 0xbf000000u, 0, false },
        { RDNA_X_PKNORM_I16_F32, 0xbf800000u, 0x3f800000u, 0, 0x7fff8001u,
          0, false },
        { RDNA_X_PKNORM_U16_F32, F32_NAN, 0x40000000u, 0, 0xffff0000u,
          0, false },
        { RDNA_X_PK_U16_U32, 0x12345, 7, 0, 0x0007ffffu, 0, false },
        { RDNA_X_PK_I16_I32, 0xfffefffeu, 0x12345, 0, 0x7fff8000u, 0, false },
        { RDNA_X_MSAD_U8, 0x10203040u, 0x00213141u, 5, 5 + 3, 0, false },
        { RDNA_X_CVT_F64_I32, 0xffffffffu, 0, 0, D(0xbff0000000000000), 0,
          false },
        { RDNA_X_CVT_F64_U32, 1, 0, 0, D(0x3ff0000000000000), 0, false },
        { RDNA_X_CVT_F32_F64, D(0x3ff0000000000000), 0, 0, 0x3f800000u, 0,
          false },
        { RDNA_X_CVT_F64_F32, 0x80000000u, 0, 0, D(0x8000000000000000), 0,
          false },
        { RDNA_X_TRUNC_F64, D(0xbfe0000000000000), 0, 0,
          D(0x8000000000000000), 0, false },
        { RDNA_X_FRACT_F64, D(0x8000000000000001), 0, 0,
          D(0x3fefffffffffffff), 0, false },
        { RDNA_X_ADD_F64, D(0x7ff0000000000001), 0, 0, D(0x7ff8000000000001),
          0, false },
        { RDNA_X_MUL_F64, 1, D(0x3ff0000000000000), 0, 1, 0, false },
        { RDNA_X_MIN_F64, 0, D(0x8000000000000000), 0,
          D(0x8000000000000000), 0, false },
        { RDNA_X_MAX_F64, D(0x7ff8000000000000), D(0x3ff0000000000000), 0,
          D(0x3ff0000000000000), 0, false },
        { RDNA_X_FMA_F64, D(0x4000000000000000), D(0x4000000000000000),
          D(0x3ff0000000000000), D(0x4014000000000000), 0, false },
    };
    uint32_t i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        uint64_t got = rdna_eval_x(cases[i].xop, cases[i].a, cases[i].b,
                                   cases[i].c, cases[i].omod, cases[i].clamp);

        if (got != cases[i].want) {
            g_error("case %u (xop %u): 0x%" PRIx64 ", want 0x%" PRIx64, i,
                    cases[i].xop, got, cases[i].want);
        }
    }
}

/* The f16 nearest to a double, ties to even. */
static uint16_t nearest_f16(double d)
{
    float f = (float)d;

    if ((double)f != d) {
        union { float f; uint32_t u; } v = { f };
        if (!(v.u & 1u)) {
            f = nextafterf(f, d > (double)f ? INFINITY : -INFINITY);
        }
    }
    return rdna_f32_to_f16(f, false);
}

/* rcp, sqrt and rsq round exactly; the transcendentals are within 1 ulp. */
static void test_eval_f16_functions(void)
{
    static const uint32_t xops[] = {
        RDNA_X_RCP_F16, RDNA_X_SQRT_F16, RDNA_X_RSQ_F16,
        RDNA_X_LOG_F16, RDNA_X_EXP_F16, RDNA_X_SIN_F16, RDNA_X_COS_F16,
    };
    uint32_t i, h;

    for (i = 0; i < G_N_ELEMENTS(xops); i++) {
        for (h = 0; h < 0x10000u; h++) {
            double x = rdna_f16_to_f32((uint16_t)h), r, t;
            uint32_t got, want;
            int slack = i < 3 ? 0 : 1;

            if (!isfinite(x) || x == 0.0) {
                continue;               /* fixed cases are above */
            }
            t = x - floor(x);           /* turns */
            switch (i) {
            case 0: r = 1.0 / x; break;
            case 1: r = sqrt(x); break;
            case 2: r = 1.0 / sqrt(x); break;
            case 3: r = log2(x); break;
            case 4: r = exp2(x); break;
            case 5: r = sin(t * 2.0 * G_PI); break;
            default: r = cos(t * 2.0 * G_PI); break;
            }
            if (isnan(r)) {
                continue;
            }
            if (i >= 5 && fabs(r) < 1e-9) {
                r = 0.0;                /* exact zeros of sin and cos */
            }
            got = (uint32_t)rdna_eval_x(xops[i], h, 0, 0, 0, false);
            want = nearest_f16(r);
            if (r == 0.0) {
                got &= 0x7fffu;
                want &= 0x7fffu;
            }
            if (abs((int)got - (int)want) > slack) {
                g_error("xop %u of 0x%04x: 0x%04x, want 0x%04x", xops[i], h,
                        got, want);
            }
        }
    }
}

static void test_eval_cmp_types(void)
{
    /* -0 == +0, NaN is unordered */
    g_assert_true(rdna_eval_cmp(RDNA_C_EQ, RDNA_T_F16, 0x8000, 0));
    g_assert_false(rdna_eval_cmp(RDNA_C_LT, RDNA_T_F16, 0x7e00, 0x3c00));
    g_assert_true(rdna_eval_cmp(RDNA_C_NLT, RDNA_T_F16, 0x7e00, 0x3c00));
    g_assert_true(rdna_eval_cmp(RDNA_C_GT, RDNA_T_F16, 0x0001, 0x8001));
    g_assert_true(rdna_eval_cmp(RDNA_C_CLASS, RDNA_T_F16, 0x0001, 1u << 7));
    g_assert_true(rdna_eval_cmp(RDNA_C_CLASS, RDNA_T_F16, 0x7c01, 1u << 0));
    g_assert_true(rdna_eval_cmp(RDNA_C_LT, RDNA_T_I16, 0xffff, 1));
    g_assert_true(rdna_eval_cmp(RDNA_C_GT, RDNA_T_U16, 0xffff, 1));
    g_assert_true(rdna_eval_cmp(RDNA_C_LT, RDNA_T_I64, ~0ULL, 1));
    g_assert_true(rdna_eval_cmp(RDNA_C_GT, RDNA_T_U64, 1ULL << 32, 1));
    g_assert_true(rdna_eval_cmp(RDNA_C_LT, RDNA_T_F64,
                                D(0x8000000000000001), 0));
    g_assert_true(rdna_eval_cmp(RDNA_C_CLASS, RDNA_T_F64,
                                D(0x000fffffffffffff), 1u << 7));
}

/* Packed halves follow OP_SEL, OP_SEL_HI and the two negate fields. */
static void test_eval_packed_and_mix(void)
{
    uint32_t code[] = { 0xcc0f4001u, 0x18000000u | 258u | 259u << 9 };
    uint32_t raw[3] = { 0x40003c00u, 0x44004200u, 0 };
    uint32_t mix[3] = { 0x3f800000u, F32_NAN, 0x7f800001u };
    RdnaInsn insn;

    decode(code, 2, &insn);             /* v_pk_add_f16 v1, v2, v3 */
    g_assert_cmphex(rdna_eval_packed(&insn, rdna_vop3p_xop(insn.op), raw),
                    ==, 0x46004400u);   /* {2+4, 1+3} */
    insn.op_sel = 1;
    insn.op_sel_hi = 2;
    insn.neg_hi = 2;                    /* high: lo(a) - hi(b) */
    g_assert_cmphex(rdna_eval_packed(&insn, RDNA_X_ADD_F16, raw),
                    ==, 0xc2004500u);   /* {1-4, 2+3} */
    insn.op_sel = 0;
    insn.op_sel_hi = 3;
    insn.neg_hi = 0;
    insn.clamp = true;
    g_assert_cmphex(rdna_eval_packed(&insn, RDNA_X_ADD_I16, raw), ==,
                    0x7fff7e00u);
    g_assert_cmphex(rdna_eval_mix(mix, false), ==, 0x7febc000u);
    g_assert_cmphex(rdna_eval_mix(mix, true), ==, 0);
    /* an inline float is f16 in the low half of a packed operand */
    g_assert_cmphex(rdna_src16(242, 0x3f800000u, 0), ==, 0x3c00);
    g_assert_cmphex(rdna_src16(242, 0x3f800000u, 1), ==, 0);
    g_assert_cmphex(rdna_src16(193, 0xffffffffu, 1), ==, 0xffff);
}

/* A pixel shader with mad_mix and packed f16 stays on the GPU. */
static void test_spirv_vop3p(void)
{
    static const uint32_t code[] = {
        0xcc204000u, 0x1c0e0501u,       /* v_fma_mix_f32 v0, v1, v2, v3 */
        0xcc0f4001u, 0x18000702u,       /* v_pk_add_f16 v1, v2, v3 */
        S_ENDPGM,
    };
    RdnaSpirvOptions opt = { .stage = PROSPERO_STAGE_PS };
    RdnaSpirvModule spv = { 0 };
    char err[256] = { 0 };

    if (!rdna_spirv_compile(code, G_N_ELEMENTS(code), &opt, &spv,
                            err, sizeof(err))) {
        g_error("%s", err);
    }
    rdna_spirv_free(&spv);
}

/* Many elements at once are what they are one by one. */
static void test_format_rows(void)
{
    enum { ROWS = 97 };
    g_autoptr(GRand) r = g_rand_new_with_seed(483);
    uint32_t fmt, tried = 0, i, k, c;

    for (fmt = 1; fmt < 128u; fmt++) {
        RdnaFormat f;

        if (!rdna_format_from_unified(fmt, &f)) {
            continue;
        }
        tried++;
        for (i = 0; i < 12u; i++) {
            uint32_t stride = i ? f.bytes + g_rand_int_range(r, 0, 9) : 0;
            size_t size = (size_t)stride * (ROWS - 1) + f.bytes;
            g_autofree uint8_t *src = g_malloc(size);
            g_autofree uint8_t *out = g_malloc(ROWS * 16u);
            bool integer = f.num == RDNA_NUM_UINT || f.num == RDNA_NUM_SINT;
            uint8_t sel[4];
            RdnaRows rows;

            for (k = 0; k < size; k++) {
                src[k] = g_rand_int(r);
            }
            for (k = 0; k < 4u; k++) {
                sel[k] = i < 6u ? 4u + k : g_rand_int_range(r, 0, 8);
            }
            rdna_format_rows(&rows, &f, sel);
            rdna_format_unpack_rows(&rows, src, stride, ROWS, out);
            for (k = 0; k < ROWS; k++) {
                uint32_t one[4];

                rdna_format_unpack(&f, src + (size_t)k * stride, one);
                for (c = 0; c < 4u; c++) {
                    uint32_t want = sel[c] >= 4u ? one[sel[c] - 4u]
                                    : sel[c] != 1u ? 0
                                    : integer ? 1u : 0x3f800000u;

                    g_assert_cmphex((uint32_t)ldl_le_p(out + k * 16u + c * 4u), ==,
                                    want);
                }
            }
        }
    }
    g_assert_cmpuint(tried, >, 60);
}

/* The programs of a pass over the whole screen, and ones that are not. */
static void test_hidden_draws(void)
{
    /* Synthetic full-screen triangle VS: x = (v0 & 1) * 4 - 1, y = (v0 & 2) * 2 - 1 */
    static const uint32_t full_tri[] = {
        0x34040081, 0x36060082, 0x7e000280, 0x7e0202f2, 0x36040482, 0x7e060d03,
        0x7e040d02, 0xd5410003, 0x03ca06f5, 0xd5410002, 0x03ce04f4, 0xf80008cf,
        0x01000302, 0xbf810000,
    };
    static const uint32_t half[] = {    /* x = v2 * 0.5 - 1 */
        0x34040081, 0x36060082, 0x7e000280, 0x7e0202f2, 0x36040482, 0x7e060d03,
        0x7e040d02, 0xd5410003, 0x03ca06f5, 0xd5410002, 0x03ce04f0, 0xf80008cf,
        0x01000302, 0xbf810000,
    };
    /* the pixel program that ends in the display's transfer curve */
    static const uint32_t restored[] = {
        0xbe90047e,                     /* s[16:17] = exec */
        0xbeea047e,                     /* vcc = exec */
        0x7c3c08f9, 0x86060001,         /* v_cmpx (sdwa) */
        0xbf880001,                     /* execz: over the next */
        0x7e000280,
        0xbefe0410,                     /* exec = s[16:17] */
        0xf8001c0f, 0x00000100, 0xbf810000,
    };
    static const uint32_t dropped[] = {
        0xbefe0480, 0xf800080f, 0x01000001, 0xbf810000,
    };
    static const uint32_t skipped[] = { /* one way exports nothing */
        0xbf850002, 0xf800080f, 0x01000001, 0xbf810000,
    };
    RdnaInsn in[64];
    char err[128];
    int n;

    n = rdna_decode_program(full_tri, G_N_ELEMENTS(full_tri), in, 64, err, sizeof(err));
    g_assert_cmpint(n, >, 0);
    g_assert_true(rdna_vertex_covers(in, n, 0));
    n = rdna_decode_program(half, G_N_ELEMENTS(half), in, 64, err, sizeof(err));
    g_assert_cmpint(n, >, 0);
    g_assert_false(rdna_vertex_covers(in, n, 0));

    n = rdna_decode_program(restored, G_N_ELEMENTS(restored), in, 64, err,
                            sizeof(err));
    g_assert_cmpint(n, >, 0);
    g_assert_cmpuint(rdna_pixel_overwrites(in, n), ==, 1);
    n = rdna_decode_program(dropped, G_N_ELEMENTS(dropped), in, 64, err,
                            sizeof(err));
    g_assert_cmpint(n, >, 0);
    g_assert_cmpuint(rdna_pixel_overwrites(in, n), ==, 0);
    n = rdna_decode_program(skipped, G_N_ELEMENTS(skipped), in, 64, err,
                            sizeof(err));
    g_assert_cmpint(n, >, 0);
    g_assert_cmpuint(rdna_pixel_overwrites(in, n), ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/rdna/decode_basic", test_decode_basic);
    g_test_add_func("/prospero/rdna/decode_control_movrel",
                    test_decode_control_and_movrel);
    g_test_add_func("/prospero/rdna/program_extent_calls",
                    test_program_extent_follows_calls);
    g_test_add_func("/prospero/rdna/eval_new_operations",
                    test_eval_new_operations);
    g_test_add_func("/prospero/rdna/program_extent",
                    test_program_extent_follows_branches);
    g_test_add_func("/prospero/rdna/constants_and_alu", test_constants_and_alu);
    g_test_add_func("/prospero/rdna/formats", test_formats_roundtrip);
    g_test_add_func("/prospero/rdna/spirv_simple",
                    test_spirv_accepts_simple_compute);
    g_test_add_func("/prospero/rdna/spirv_lds_control", test_spirv_lds_control);
    g_test_add_func("/prospero/rdna/spirv_descriptor_carry",
                    test_spirv_descriptor_carry);
    g_test_add_func("/prospero/rdna/spirv_wave64_lds", test_spirv_wave64_lds);
    g_test_add_func("/prospero/rdna/spirv_can_fail", test_spirv_can_fail);
    g_test_add_func("/prospero/rdna/spirv_fail_closed",
                    test_spirv_fails_closed);
    g_test_add_func("/prospero/rdna/spirv_loop",
                    test_spirv_compute_loop_is_budgeted);
    g_test_add_func("/prospero/rdna/spirv_typed_store",
                    test_spirv_typed_store);
    g_test_add_func("/prospero/rdna/spirv_typed_rmw", test_spirv_typed_rmw);
    g_test_add_func("/prospero/rdna/spirv_rect_gs",
                    test_spirv_rect_list_shader);
    g_test_add_func("/prospero/rdna/cube_frexp", test_cube_and_frexp);
    g_test_add_func("/prospero/rdna/vop3p", test_vop3p_decode);
    g_test_add_func("/prospero/rdna/dpp_lanes", test_dpp_lanes);
    g_test_add_func("/prospero/rdna/sop1_bitops", test_sop1_bitops);
    g_test_add_func("/prospero/rdna/spirv_sdwa", test_spirv_sdwa);
    g_test_add_func("/prospero/rdna/spirv_cfg_origin", test_spirv_cfg_origin);
    g_test_add_func("/prospero/rdna/spirv_ps_loop", test_spirv_ps_loop);
    g_test_add_func("/prospero/rdna/spirv_smem_reg_offset",
                    test_spirv_smem_reg_offset);
    g_test_add_func("/prospero/rdna/spirv_delay_sled", test_spirv_delay_sled);
    g_test_add_func("/prospero/rdna/spirv_vcc_full_sgpr",
                    test_spirv_vcc_full_sgpr);
    g_test_add_func("/prospero/rdna/spirv_image_get_lod",
                    test_spirv_image_get_lod);
    g_test_add_func("/prospero/rdna/decode_buffer_d16",
                    test_decode_buffer_d16);
    g_test_add_func("/prospero/rdna/decode_image_a16_d16",
                    test_decode_image_a16_d16);
    g_test_add_func("/prospero/rdna/spirv_refuses_16bit_memory",
                    test_spirv_refuses_16bit_memory);
    g_test_add_func("/prospero/rdna/unknown_instruction_is_named",
                    test_unknown_instruction_is_named);
    g_test_add_func("/prospero/rdna/image_decode_forms",
                    test_decode_image_forms);
    g_test_add_func("/prospero/rdna/image_spirv_forms",
                    test_spirv_image_forms);
    g_test_add_func("/prospero/rdna/decode_vcmpx", test_decode_vcmpx);
    g_test_add_func("/prospero/rdna/decode_valux", test_decode_valux);
    g_test_add_func("/prospero/rdna/eval_x", test_eval_x);
    g_test_add_func("/prospero/rdna/eval_f16_functions",
                    test_eval_f16_functions);
    g_test_add_func("/prospero/rdna/eval_cmp_types", test_eval_cmp_types);
    g_test_add_func("/prospero/rdna/eval_packed_and_mix",
                    test_eval_packed_and_mix);
    g_test_add_func("/prospero/rdna/spirv_vop3p", test_spirv_vop3p);
    g_test_add_func("/prospero/rdna/hidden-draws", test_hidden_draws);
    g_test_add_func("/prospero/rdna/format-rows", test_format_rows);
    return g_test_run();
}
