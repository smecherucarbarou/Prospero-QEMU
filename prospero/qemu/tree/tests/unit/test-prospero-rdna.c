/*
 * Regression tests for the shared RDNA decoder/semantics (rdna_ir.c) and the
 * SPIR-V translator (rdna_spirv.c). Needs only those two objects and GLib.
 *
 * Built and run by scripts/run-unit-tests.py, not by meson.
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
     * Mutually exclusive if/else (pattern of 13.20 PSM shaders):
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

static void test_spirv_ps_loop(void)
{
    /* Backward branch in PS. */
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
    /* Unresolvable base pointer s[8:9] must still fail closed. */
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

    memset(&spv, 0, sizeof(spv));
    g_assert_false(rdna_spirv_compile(bad_code, G_N_ELEMENTS(bad_code), &opt,
                                      &spv, err, sizeof(err)));
    rdna_spirv_free(&spv);
}

static bool compile_sled(const uint32_t *code, uint32_t n,
                         ProsperoShaderStage stage, RdnaSpirvModule *spv)
{
    RdnaSpirvOptions opt = {
        .stage = stage,
        .pgm_addr = 0x19b45000u,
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

    /* A link register makes it a call. */
    memcpy(code, good, sizeof(code));
    code[0] = 0xbe8a2108u;
    g_assert_false(compile_sled(code, G_N_ELEMENTS(code),
                                PROSPERO_STAGE_CS, &spv));
    rdna_spirv_free(&spv);

    /* A sled branch past the common exit has another destination. */
    memcpy(code, good, sizeof(code));
    code[2] = 0xbf820002u;
    g_assert_false(compile_sled(code, G_N_ELEMENTS(code),
                                PROSPERO_STAGE_CS, &spv));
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
    return g_test_run();
}
