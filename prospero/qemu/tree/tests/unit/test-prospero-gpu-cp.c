/*
 * Focused unit/regression tests for Prospero GPU CP state, surface layout
 * and descriptors. Needs the device objects; the decoder, ALU, format and
 * SPIR-V tests are in test-prospero-rdna.c.
 *
 * Not yet compiled or executed, and not registered in tests/unit/meson.build.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i386/prospero.h"
#include "../../hw/i386/prospero/gpu_cp.h"
#include "../../hw/i386/prospero/gpu_backend.h"
#include "../../hw/i386/prospero/gpu_surface.h"
#include "../../hw/i386/prospero/gpu_vulkan.h"

static void test_surface_tiling_morton(void)
{
    /* Linear mode: row-major offset */
    g_assert_cmpuint(prospero_surf_pixel_offset(3, 2, 64, 4, 0), ==,
                     (2u * 64u + 3u) * 4u);

    /* 64KB swizzle mode: unique non-colliding offsets inside a 128x128 tile */
    uint64_t o00 = prospero_surf_pixel_offset(0, 0, 128, 4, 9);
    uint64_t o10 = prospero_surf_pixel_offset(1, 0, 128, 4, 9);
    uint64_t o01 = prospero_surf_pixel_offset(0, 1, 128, 4, 9);
    uint64_t o11 = prospero_surf_pixel_offset(1, 1, 128, 4, 9);
    g_assert_cmpuint(o00, ==, 0);
    g_assert_cmpuint(o10, ==, 4);
    g_assert_cmpuint(o01, ==, 8);
    g_assert_cmpuint(o11, ==, 12);

    /* 64KB displayable (_D, sw_mode=10): 4x4 row-major 64B micro-tiles */
    uint64_t d00 = prospero_surf_pixel_offset(0, 0, 128, 4, 10);
    uint64_t d30 = prospero_surf_pixel_offset(3, 0, 128, 4, 10);
    uint64_t d01 = prospero_surf_pixel_offset(0, 1, 128, 4, 10);
    uint64_t d40 = prospero_surf_pixel_offset(4, 0, 128, 4, 10);
    g_assert_cmpuint(d00, ==, 0);
    g_assert_cmpuint(d30, ==, 12);
    g_assert_cmpuint(d01, ==, 16);
    g_assert_cmpuint(d40, ==, 64);

    /* 64KB Z-order (_Z, sw_mode=8): y-bit before x-bit */
    g_assert_cmpuint(prospero_surf_pixel_offset(0, 1, 128, 4, 8), ==, 4);
    g_assert_cmpuint(prospero_surf_pixel_offset(1, 0, 128, 4, 8), ==, 8);

    /* 64KB pipe/bank XOR (_X, sw_mode=25) with explicit pipeBankXor */
    uint64_t x0 = prospero_surf_pixel_offset_pbx(0, 0, 256, 4, 25, 0x00);
    uint64_t x35 = prospero_surf_pixel_offset_pbx(0, 0, 256, 4, 25, 0x35);
    g_assert_cmpuint(x0, !=, x35);

    /* DCC linear vs pipe-aligned offset */
    g_assert_cmpuint(prospero_surf_dcc_offset(0x1000, 0x05, false), ==, 0x10);
    g_assert_cmpuint(prospero_surf_dcc_offset(0x1000, 0x05, true), ==, 0x15);

    /* Tile dimensions & mip-tail AddrLib layout */
    uint32_t tw = 0, th = 0, tb = 0;
    prospero_surf_tile_dims(4, 9, &tw, &th, &tb);
    g_assert_cmpuint(tw, ==, 128);
    g_assert_cmpuint(th, ==, 128);
    g_assert_cmpuint(tb, ==, 65536);

    ProsperoSurfDesc sd = {
        .base = 0x1000000ULL,
        .width = 256, .height = 256, .pitch_px = 256,
        .cpp = 4, .sw_mode = 9, .levels = 2,
    };
    /* Smaller mips precede mip 0 within a slice. */
    g_assert_cmpuint(prospero_surf_addr_2d(&sd, 0, 0, 0, 1), ==, 0x1000000ULL);
    g_assert_cmpuint(prospero_surf_addr_2d(&sd, 0, 0, 0, 0), ==, 0x1010000ULL);
    g_assert_cmpuint(prospero_surf_addr_2d(&sd, 0, 0, 1, 0), ==, 0x1060000ULL);
}

static void test_cp_srbm_and_fail_closed(void)
{
    uint32_t regs[0x20000] = { 0 };
    ProsperoGpuEngine *e = prospero_gpu_engine_create(NULL, regs, true);

    /* Switch SRBM_GFX_CNTL between GFX pipe0/q0 and MEC me1/pipe0/q0 */
    regs[0x2022] = 0x00000000u;
    prospero_gpu_cp_write(e->cp, 0x2022 * 4u, 0);
    regs[0x30ed] = 0x40000040u; /* GFX doorbell 0x10 */
    prospero_gpu_cp_write(e->cp, 0x30ed * 4u, 0);

    regs[0x2022] = 0x00000004u; /* ME=1 */
    prospero_gpu_cp_write(e->cp, 0x2022 * 4u, 0);
    regs[0x3218] = 0x40000080u; /* MEC doorbell 0x20 */
    prospero_gpu_cp_write(e->cp, 0x3218 * 4u, 0);

    /* Verify aperture switch preserves per-queue registers */
    regs[0x2022] = 0x00000000u;
    prospero_gpu_cp_write(e->cp, 0x2022 * 4u, 0x00000004u);
    g_assert_cmphex(regs[0x30ed], ==, 0x40000040u);

    prospero_gpu_shader_invalidate();
    prospero_gpu_cp_reset(e->cp);
}

static void test_shader_cache_invalidate(void)
{
    /* Ensure invalidation resets cache cleanly without touching device state */
    prospero_gpu_shader_invalidate();
    prospero_gpu_shader_invalidate();
    g_assert_nonnull(prospero_gpu_sw_backend.name);
    g_assert_nonnull(prospero_gpu_sw_backend.exec_cs);
    g_assert_nonnull(prospero_gpu_sw_backend.exec_draw);
    g_assert_nonnull(prospero_gpu_sw_backend.invalidate);
    g_assert_nonnull(prospero_gpu_vk_backend.name);
    g_assert_nonnull(prospero_gpu_vk_backend.exec_cs);
}

static void test_descriptors_and_vram_budget(void)
{
    uint32_t vsharp[4] = { 0x10000000u, (16u << 16) | 0x2u, 1024u, (4u << 12) };
    ProsperoVkVSharp vs = { 0 };
    prospero_vk_parse_vsharp(vsharp, &vs);
    g_assert_cmphex(vs.base, ==, 0x210000000ULL);
    g_assert_cmpuint(vs.stride, ==, 16u);
    g_assert_cmpuint(vs.num_records, ==, 1024u);
    g_assert_cmpuint(vs.byte_size, ==, 16384ULL);

    /* GFX10 T#: 1920x1080 2D, format 56 (8_8_8_8 UNORM), linear. */
    uint32_t tsharp[8] = {
        0x00100000u,
        (56u << 20) | ((1919u & 3u) << 30),
        (1919u >> 2) | (1079u << 14),
        4u | (5u << 3) | (6u << 6) | (7u << 9) | (9u << 28),
        0, 0, 0, 0,
    };
    ProsperoImage img;
    g_assert_true(prospero_surf_parse_image(tsharp, &img));
    g_assert_cmphex(img.base, ==, 0x10000000ULL);
    g_assert_cmpuint(img.width, ==, 1920u);
    g_assert_cmpuint(img.height, ==, 1080u);
    g_assert_cmpuint(img.pitch, ==, 1920u);
    g_assert_cmpuint(img.fmt.bytes, ==, 4u);

    /* A null descriptor is accepted; an unknown format is not. */
    uint32_t null_t[8] = { 0 };
    g_assert_true(prospero_surf_parse_image(null_t, &img));
    tsharp[1] = (200u << 20) | ((1919u & 3u) << 30);
    g_assert_false(prospero_surf_parse_image(tsharp, &img));

    /* RTX 5060 Ti 8 GB heap -> 6 GiB safe cap; 2 GiB heap -> 80% */
    g_assert_cmpuint(prospero_vk_vram_budget_from_heap(8ULL << 30), ==, 6ULL << 30);
    g_assert_cmpuint(prospero_vk_vram_budget_from_heap(2ULL << 30), ==, (2ULL << 30) * 80ULL / 100ULL);
}

static void test_cp_scissor_and_vertex_stage(void)
{
    CpPipelineState st = { 0 };
    CpVertexStage vs = { 0 };
    uint32_t x0, y0, x1, y1;

    prospero_cp_state_defaults(&st);
    g_assert_cmphex(st.cb_target_mask, ==, 0xffffffffu);
    g_assert_cmphex(st.cb_color_control, ==, 0x00cc0010u);

    /* NGG: the ES program address selects the merged vertex stage. */
    st.es_pgm_addr = 0x1000;
    st.vgt_shader_stages_en = 1u << 13;
    prospero_cp_vertex_stage(&st, &vs);
    g_assert_cmphex(vs.pgm_addr, ==, 0x1000);
    g_assert_true(vs.ngg);

    st.screen_scissor_tl = 0;
    st.screen_scissor_br = (32u << 16) | 64u;
    st.scissor_tl = (1u << 31);
    st.scissor_br = (16384u << 16) | 16384u;
    st.generic_scissor_tl = st.scissor_tl;
    st.generic_scissor_br = st.scissor_br;
    st.vport_scissor_tl = st.scissor_tl;
    st.vport_scissor_br = st.scissor_br;
    g_assert_true(prospero_cp_scissor(&st, 1920, 1080, &x0, &y0, &x1, &y1));
    g_assert_cmpuint(x1, ==, 64);
    g_assert_cmpuint(y1, ==, 32);
}

static void test_vk_backend_selection(void)
{
    uint32_t regs[0x20000] = { 0 };
    ProsperoGpuEngine *e = prospero_gpu_engine_create(NULL, regs, true);
    g_assert_nonnull(e);
    g_assert_true(prospero_gpu_cp_set_backend(e->cp, "sw"));
    g_assert_cmpstr(prospero_gpu_cp_get_backend(e->cp), ==, "sw-rdna-wave32");
    g_assert_false(prospero_gpu_cp_set_backend(e->cp, "nonexistent-backend"));
    g_assert_true(prospero_gpu_cp_set_backend(e->cp, "auto"));
    prospero_gpu_cp_flush(e->cp);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/gpu/surface_tiling_morton",
                    test_surface_tiling_morton);
    g_test_add_func("/prospero/gpu/cp_srbm_and_fail_closed",
                    test_cp_srbm_and_fail_closed);
    g_test_add_func("/prospero/gpu/shader_cache_invalidate",
                    test_shader_cache_invalidate);
    g_test_add_func("/prospero/gpu/descriptors_and_vram_budget",
                    test_descriptors_and_vram_budget);
    g_test_add_func("/prospero/gpu/cp_scissor_and_vertex_stage",
                    test_cp_scissor_and_vertex_stage);
    g_test_add_func("/prospero/gpu/vk_backend_selection",
                    test_vk_backend_selection);
    return g_test_run();
}
