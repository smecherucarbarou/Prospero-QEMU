/* Software shader wave execution. Built by scripts/run-unit-tests.py.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "../../hw/i386/prospero/gpu_shader.c"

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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/shader/swappc", test_swappc);
    g_test_add_func("/prospero/shader/bad_target", test_bad_target);
    g_test_add_func("/prospero/shader/image_get_lod_dmask2",
                    test_image_get_lod_dmask2);
    return g_test_run();
}
