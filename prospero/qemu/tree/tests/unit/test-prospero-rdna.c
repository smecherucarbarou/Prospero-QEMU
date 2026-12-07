/*
 * Regression tests for the shared RDNA decoder/semantics (rdna_ir.c) and the
 * SPIR-V translator (rdna_spirv.c). Needs only those two objects and GLib.
 *
 * Not yet compiled or executed, and not registered in tests/unit/meson.build.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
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

static void test_spirv_fails_closed(void)
{
    static const uint32_t invalid[] = { 0xffffffffu, S_ENDPGM };
    static const uint32_t barrier[] = { 0xbf8a0000u, S_ENDPGM };
    static const uint32_t image[] = { 0xf0000f00u, 0, S_ENDPGM };
    static const uint32_t flat[] = { 0xdc308000u, 0, S_ENDPGM };
    static const struct {
        const uint32_t *code;
        uint32_t n;
    } cases[] = {
        { invalid, G_N_ELEMENTS(invalid) },
        { barrier, G_N_ELEMENTS(barrier) }, { image, G_N_ELEMENTS(image) },
        { flat, G_N_ELEMENTS(flat) },
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        RdnaSpirvModule spv = { 0 };

        g_assert_false(compile(cases[i].code, cases[i].n, &spv));
        g_assert_null(spv.words);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/rdna/decode_basic", test_decode_basic);
    g_test_add_func("/prospero/rdna/program_extent",
                    test_program_extent_follows_branches);
    g_test_add_func("/prospero/rdna/constants_and_alu", test_constants_and_alu);
    g_test_add_func("/prospero/rdna/formats", test_formats_roundtrip);
    g_test_add_func("/prospero/rdna/spirv_simple",
                    test_spirv_accepts_simple_compute);
    g_test_add_func("/prospero/rdna/spirv_fail_closed",
                    test_spirv_fails_closed);
    g_test_add_func("/prospero/rdna/spirv_loop",
                    test_spirv_compute_loop_is_budgeted);
    g_test_add_func("/prospero/rdna/spirv_rect_gs",
                    test_spirv_rect_list_shader);
    g_test_add_func("/prospero/rdna/cube_frexp", test_cube_and_frexp);
    g_test_add_func("/prospero/rdna/vop3p", test_vop3p_decode);
    return g_test_run();
}
