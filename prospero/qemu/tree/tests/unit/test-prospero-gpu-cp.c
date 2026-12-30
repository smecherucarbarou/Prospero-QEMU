/*
 * Focused unit/regression tests for Prospero GPU CP state, surface layout
 * and descriptors. Needs the device objects; the decoder, ALU, format and
 * SPIR-V tests are in test-prospero-rdna.c.
 *
 * Built and run by scripts/run-unit-tests.py, not by meson.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/main-loop.h"
#include "qemu/memalign.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "hw/core/boards.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/cpus.h"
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

    /* SW_64KB_S, 32 bpp: AddrLib orders the address bits X0 X1 Y0 Y1 ... */
    uint64_t o00 = prospero_surf_pixel_offset(0, 0, 128, 4, 9);
    uint64_t o10 = prospero_surf_pixel_offset(1, 0, 128, 4, 9);
    uint64_t o01 = prospero_surf_pixel_offset(0, 1, 128, 4, 9);
    uint64_t o11 = prospero_surf_pixel_offset(1, 1, 128, 4, 9);
    g_assert_cmpuint(o00, ==, 0);
    g_assert_cmpuint(o10, ==, 4);
    g_assert_cmpuint(o01, ==, 16);
    g_assert_cmpuint(o11, ==, 20);

    /* SW_64KB_D, 32 bpp on Navi1x: X0 X1 Y0 Y1 Y2 X2 */
    uint64_t d00 = prospero_surf_pixel_offset(0, 0, 128, 4, 10);
    uint64_t d30 = prospero_surf_pixel_offset(3, 0, 128, 4, 10);
    uint64_t d01 = prospero_surf_pixel_offset(0, 1, 128, 4, 10);
    uint64_t d40 = prospero_surf_pixel_offset(4, 0, 128, 4, 10);
    g_assert_cmpuint(d00, ==, 0);
    g_assert_cmpuint(d30, ==, 12);
    g_assert_cmpuint(d01, ==, 16);
    g_assert_cmpuint(d40, ==, 128);

    /* 64KB Z-order (_Z, sw_mode=8): x-bit before y-bit (AddrLib) */
    g_assert_cmpuint(prospero_surf_pixel_offset(1, 0, 128, 4, 8), ==, 4);
    g_assert_cmpuint(prospero_surf_pixel_offset(0, 1, 128, 4, 8), ==, 8);

    /* No mode puts two elements of a tile in one place. */
    for (uint32_t mode = 1; mode < 32u; mode++) {
        for (uint32_t cpp = 1; cpp <= 16u; cpp *= 2u) {
            uint32_t w, h, bytes, x, y;
            g_autofree uint8_t *seen = NULL;

            prospero_surf_tile_dims(cpp, mode, &w, &h, &bytes);
            seen = g_new0(uint8_t, bytes);
            for (y = 0; y < h; y++) {
                for (x = 0; x < w; x++) {
                    uint64_t off = prospero_surf_pixel_offset_pbx(
                        x, y, w, cpp, mode, 0x45);

                    g_assert_cmpuint(off % cpp, ==, 0);
                    g_assert_cmpuint(off, <, bytes);
                    g_assert_cmpuint(seen[off], ==, 0);
                    seen[off] = 1;
                }
            }
        }
    }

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

static uint32_t pm4_hdr(uint32_t op, uint32_t nwords)
{
    return (3u << 30) | (((nwords - 2u) & 0x3fffu) << 16) | ((op & 0xffu) << 8);
}

static void test_cp_pending_filter(void)
{
    static ProsperoPhysRun run[PROSPERO_PENDING_MAX];
    int round, n, i, k, hits = 0, asked = 0;

    for (round = 0; round < 40; round++) {
        n = round ? g_random_int_range(0, PROSPERO_PENDING_MAX + 1) : 0;
        for (i = 0; i < n; i++) {
            uint64_t at = (uint64_t)g_random_int_range(0, 0x100000) << 14;
            uint32_t shift = g_random_int_range(0, 27);

            run[i].lo = at + g_random_int_range(0, 4096);
            /* Also none, and more than the filter tells apart. */
            run[i].hi = run[i].lo + (g_random_int() >> shift) *
                        (g_random_int_range(0, 200) ? 1ull : 16ull);
        }
        prospero_gpu_pending_set(run, n);
        for (k = 0; k < 2000; k++) {
            uint64_t pa = (uint64_t)g_random_int_range(0, 0x100000) << 14;
            uint64_t len = 1u + (g_random_int() >> g_random_int_range(0, 32));
            bool want = false;

            if (n && k % 2) {           /* next to the end of one */
                pa = run[k % n].hi - 1u + k % 3u;
                len = 1u + k % 5u;
            }
            for (i = 0; i < n; i++) {
                want |= pa < run[i].hi && run[i].lo < pa + len &&
                        run[i].lo < run[i].hi;
            }
            g_assert_cmpint(prospero_gpu_pending_hit(pa, len), ==, want);
            hits += want;
            asked++;
        }
    }
    g_assert_cmpint(hits, >, 100);
    g_assert_cmpint(hits, <, asked - 100);
    prospero_gpu_pending_set(NULL, 0);
    g_assert_false(prospero_gpu_pending_hit(0, UINT64_MAX));
}

static void test_cp_packet_keeps_targets(void)
{
    /* WRITE_DATA dst_sel=0 to UCONFIG debug marker 0xc343 keeps targets */
    uint32_t wd_marker[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0xc343u, 0, 1 };
    uint32_t wd_marker_multi[] = {
        pm4_hdr(0x37u, 8), 0x06010000u, 0xc343u, 0, 1, 2, 3, 4
    };
    g_assert_true(prospero_cp_packet_keeps_targets(wd_marker, 5));
    g_assert_true(prospero_cp_packet_keeps_targets(wd_marker_multi, 8));

    /* WRITE_DATA dst_sel=0 to render/GCVM/HQD/VGT/CP-control regs must flush */
    uint32_t wd_cb[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0xa318u, 0, 1 };
    uint32_t wd_sh[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0x2c08u, 0, 1 };
    uint32_t wd_vm[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0x2880u, 0, 1 };
    uint32_t wd_vgt[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0xc242u, 0, 1 };
    uint32_t wd_me[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0xc200u, 0, 1 };
    uint32_t wd_span[] = {
        pm4_hdr(0x37u, 6), 0x06010000u, 0xcfffu, 0, 1, 2
    };
    g_assert_false(prospero_cp_packet_keeps_targets(wd_cb, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_sh, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_vm, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_vgt, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_me, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_span, 6));

    /* EVENT_WRITE: which counters to use, but not what stores or flushes */
    uint32_t ev_control[] = { pm4_hdr(0x46u, 4), 0x138u, 0x1000u, 0 };
    uint32_t ev_dump[] = { pm4_hdr(0x46u, 4), 0x139u, 0x1000u, 0 };
    uint32_t ev_zpass[] = { pm4_hdr(0x46u, 4), 0x115u, 0x1000u, 0 };
    g_assert_true(prospero_cp_packet_keeps_targets(ev_control, 4));
    g_assert_false(prospero_cp_packet_keeps_targets(ev_dump, 4));
    g_assert_false(prospero_cp_packet_keeps_targets(ev_zpass, 4));

    /* WRITE_DATA dst_sel=2 (TC_L2 mem) and dst_sel=5 (mem) must flush */
    uint32_t wd_l2[] = { pm4_hdr(0x37u, 5), 0x06010200u, 0x1000u, 0, 1 };
    uint32_t wd_mem[] = { pm4_hdr(0x37u, 5), 0x00000500u, 0x1000u, 0, 1 };
    uint32_t wd_short[] = { pm4_hdr(0x37u, 2) };
    g_assert_false(prospero_cp_packet_keeps_targets(wd_l2, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_mem, 5));
    g_assert_false(prospero_cp_packet_keeps_targets(wd_short, 1));

    /* Register-state loads and pure no-op/RMW packets keep targets */
    const uint32_t keep_ops[] = {
        0x10u, 0x1fu, 0x21u, 0x23u, 0x5du, 0x5eu, 0x5fu, 0x60u, 0x61u,
        0x63u, 0x64u, 0x84u, 0x85u, 0x86u, 0x88u, 0x8bu, 0x90u, 0x9fu,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(keep_ops); i++) {
        uint32_t pkt[] = { pm4_hdr(keep_ops[i], 2), 0 };
        g_assert_true(prospero_cp_packet_keeps_targets(pkt, 2));
    }

    /* Barriers, dispatches, DMA, waits and memory ops must still flush */
    const uint32_t flush_ops[] = {
        0x15u, 0x16u, 0x22u, 0x3cu, 0x40u, 0x43u, 0x46u, 0x49u, 0x50u, 0x58u,
    };
    for (size_t i = 0; i < G_N_ELEMENTS(flush_ops); i++) {
        uint32_t pkt[] = { pm4_hdr(flush_ops[i], 2), 0 };
        g_assert_false(prospero_cp_packet_keeps_targets(pkt, 2));
    }
}

static void test_cp_packet_keeps_buffers(void)
{
    /* Set-up and draws, then what cannot signal or write memory. */
    const uint32_t keep_ops[] = {
        0x10u, 0x69u, 0x76u, 0x2du,         /* NOP, set regs, draw */
        0x15u, 0x16u, 0x43u, 0x58u, 0x3cu, 0x93u,
        0x22u, 0x24u, 0x25u, 0x2cu, 0x38u,  /* read their own arguments */
        0x75u,                              /* pipe lock */
    };
    /* Memory and signalling packets. */
    const uint32_t store_ops[] = {
        0x40u, 0x47u, 0x48u, 0x49u, 0x50u, 0x1eu,
    };
    uint32_t wd_marker[] = { pm4_hdr(0x37u, 5), 0x06010000u, 0xc343u, 0, 1 };
    uint32_t wd_mem[] = { pm4_hdr(0x37u, 5), 0x00000500u, 0x1000u, 0, 1 };
    uint32_t ev[] = { pm4_hdr(0x46u, 4), 0x107u, 0x1000u, 0 };
    size_t i;

    for (i = 0; i < G_N_ELEMENTS(keep_ops); i++) {
        uint32_t pkt[] = { pm4_hdr(keep_ops[i], 2), 0 };
        g_assert_true(prospero_cp_packet_keeps_buffers(pkt, 2));
    }
    for (i = 0; i < G_N_ELEMENTS(store_ops); i++) {
        uint32_t pkt[] = { pm4_hdr(store_ops[i], 2), 0 };
        g_assert_false(prospero_cp_packet_keeps_buffers(pkt, 2));
    }
    g_assert_true(prospero_cp_packet_keeps_buffers(wd_marker, 5));
    g_assert_false(prospero_cp_packet_keeps_buffers(wd_mem, 5));
    g_assert_true(prospero_cp_packet_keeps_buffers(ev, 2));
    g_assert_false(prospero_cp_packet_keeps_buffers(ev, 4));
    g_assert_false(prospero_cp_packet_keeps_buffers(ev, 0));
}

static void test_cp_packet_small_write(void)
{
    uint32_t wd[4 + 65] = { pm4_hdr(0x37u, 6), 0x00100200u, 0x1002u, 0x20u,
                            7, 8 };
    uint32_t dma[] = { pm4_hdr(0x50u, 7), 0xc0300000u, 0x55u, 0,
                       0x2000u, 0x20u, 12u };
    ProsperoGpuSignal sig = { 0 };

    g_assert_true(prospero_cp_packet_small_write(wd, 6, &sig));
    g_assert_cmphex(sig.addr, ==, 0x2000001000ull);
    g_assert_cmpuint(sig.data_sel, ==, PROSPERO_SIGNAL_DATA);
    g_assert_cmpuint(prospero_gpu_signal_bytes(&sig), ==, 8);
    g_assert_cmpuint(sig.data[0], ==, 7);
    g_assert_cmpuint(sig.data[1], ==, 8);
    g_assert_true(prospero_cp_packet_small_write(wd, 4 + 64, &sig));
    g_assert_false(prospero_cp_packet_small_write(wd, 4 + 65, &sig));
    g_assert_false(prospero_cp_packet_small_write(wd, 4, &sig));
    wd[0] |= 1u;                                    /* predicated */
    g_assert_false(prospero_cp_packet_small_write(wd, 6, &sig));
    wd[0] &= ~1u;
    wd[1] = 0x00108200u;                            /* one address for all */
    g_assert_false(prospero_cp_packet_small_write(wd, 6, &sig));
    wd[1] = 0x00100000u;                            /* a register */
    g_assert_false(prospero_cp_packet_small_write(wd, 6, &sig));

    g_assert_true(prospero_cp_packet_small_write(dma, 7, &sig));
    g_assert_cmphex(sig.addr, ==, 0x2000002000ull);
    g_assert_cmpuint(sig.ndata, ==, 3);
    g_assert_cmpuint(sig.data[2], ==, 0x55);
    dma[6] = 13u;                                   /* part of a dword */
    g_assert_false(prospero_cp_packet_small_write(dma, 7, &sig));
    dma[6] = 260u;
    g_assert_false(prospero_cp_packet_small_write(dma, 7, &sig));
    dma[6] = 12u | BIT(27);                         /* registers */
    g_assert_false(prospero_cp_packet_small_write(dma, 7, &sig));
    dma[6] = 12u;
    dma[1] = 0x80100000u;                           /* GDS */
    g_assert_false(prospero_cp_packet_small_write(dma, 7, &sig));
    dma[1] = 0x00300000u;                           /* a copy */
    g_assert_false(prospero_cp_packet_small_write(dma, 7, &sig));
}

/*
 * Bulk CP accesses step by page-table leaf. 8 MiB of RAM at physical 0 holds
 * the tables and, in shuffled order, the data of a context mapping
 * VA 1 GiB: 2 MiB leaf, 2 MiB leaf, then two 64 KiB leaves.
 */
#define LEAF_VMID       1u
#define LEAF_VA         (1ULL << 30)
#define LEAF_RAM        (8u << 20)
#define LEAF_2M         (2u << 20)
#define LEAF_64K        (64u << 10)
#define LEAF_SPAN       (2u * LEAF_2M + 2u * LEAF_64K)
#define PTE_DATA        0x63ULL         /* valid, system, readable, writeable */

static const struct {
    uint32_t va, len, pa;
} leaves[] = {
    { 0,                        LEAF_2M,  0x600000 },
    { LEAF_2M,                  LEAF_2M,  0x200000 },
    { 2 * LEAF_2M,              LEAF_64K, 0x500000 },
    { 2 * LEAF_2M + LEAF_64K,   LEAF_64K, 0x480000 },
};

static uint32_t leaf_pa(uint32_t off)
{
    for (size_t i = 0; i < G_N_ELEMENTS(leaves); i++) {
        if (off >= leaves[i].va && off - leaves[i].va < leaves[i].len) {
            return leaves[i].pa + off - leaves[i].va;
        }
    }
    g_assert_not_reached();
}

static void leaf_access(ProsperoGpuCp *cp, uint8_t *ram, uint32_t off,
                        uint32_t len)
{
    g_autofree uint8_t *buf = g_malloc(len);
    g_autofree uint8_t *want = g_memdup2(ram, LEAF_RAM);
    uint32_t i;

    g_assert_true(prospero_cp_mem_rw(cp, LEAF_VMID, LEAF_VA + off, buf, len,
                                     false));
    for (i = 0; i < len; i++) {
        g_assert_cmpuint(buf[i], ==, ram[leaf_pa(off + i)]);
    }
    g_assert_true(prospero_cp_mem_equal(cp, LEAF_VMID, LEAF_VA + off, buf,
                                        len));
    buf[len - 1] ^= 1;
    g_assert_false(prospero_cp_mem_equal(cp, LEAF_VMID, LEAF_VA + off, buf,
                                         len));
    for (i = 0; i < len; i++) {
        buf[i] = (uint8_t)(buf[i] ^ (0xa5u + i));
        want[leaf_pa(off + i)] = buf[i];
    }
    g_assert_true(prospero_cp_mem_rw(cp, LEAF_VMID, LEAF_VA + off, buf, len,
                                     true));
    /* Every byte landed where its leaf maps it, and nowhere else. */
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
}

static uint32_t leaf_regs[0x20000];
static MemoryRegion *leaf_mr;
static uint8_t *leaf_ram;

/* Fresh RAM contents and page tables, mapped, and an engine that sees them. */
static ProsperoGpuEngine *leaf_setup(void)
{
    uint32_t i;

    if (!leaf_mr) {
        leaf_ram = qemu_memalign(LEAF_2M, LEAF_RAM);
        leaf_mr = g_new0(MemoryRegion, 1);
        memory_region_init_ram_ptr(leaf_mr, NULL, "test-leaf-ram", LEAF_RAM,
                                   leaf_ram);
    }
    for (i = 0; i < LEAF_RAM; i++) {
        leaf_ram[i] = (uint8_t)((i * 31u + (i >> 12)) & 0xffu);
    }
    memset(leaf_ram + 0x1000, 0, 0x4000);
    stq_le_p(leaf_ram + 0x1000, 0x2000 | 1);
    stq_le_p(leaf_ram + 0x2000 + 8 * 1, 0x3000 | 1);
    stq_le_p(leaf_ram + 0x3000 + 8 * 0,
             leaves[0].pa | BIT_ULL(54) | PTE_DATA);
    stq_le_p(leaf_ram + 0x3000 + 8 * 1,
             leaves[1].pa | BIT_ULL(54) | PTE_DATA);
    stq_le_p(leaf_ram + 0x3000 + 8 * 2, 0x4000 | (4ULL << 59) | 1);
    stq_le_p(leaf_ram + 0x4000 + 8 * 0, leaves[2].pa | PTE_DATA);
    stq_le_p(leaf_ram + 0x4000 + 8 * 1, leaves[3].pa | PTE_DATA);
    memory_region_add_subregion(get_system_memory(), 0, leaf_mr);

    leaf_regs[0x2880 + LEAF_VMID] = 7;                      /* CNTL */
    leaf_regs[0x28eb + 2 * LEAF_VMID] = 0x1000 | 1;         /* table base */
    leaf_regs[0x290b + 2 * LEAF_VMID] = LEAF_VA >> 12;      /* first page */
    leaf_regs[0x292b + 2 * LEAF_VMID] = ((LEAF_VA + LEAF_SPAN) >> 12) - 1;
    return prospero_gpu_engine_create(NULL, leaf_regs, true);
}

static void leaf_teardown(ProsperoGpuEngine *e)
{
    prospero_gpu_cp_reset(e->cp);
    memory_region_del_subregion(get_system_memory(), leaf_mr);
}

static void test_cp_mem_page_table_leaves(void)
{
    ProsperoGpuEngine *e = leaf_setup();
    uint8_t *ram = leaf_ram;
    uint8_t byte[2] = { 0 };

    leaf_access(e->cp, ram, 5, 100);                    /* inside one leaf */
    leaf_access(e->cp, ram, LEAF_2M - 4097, 8195);      /* 2M -> 2M */
    leaf_access(e->cp, ram, 2 * LEAF_2M - 33, 66);      /* 2M -> 64K */
    leaf_access(e->cp, ram, 2 * LEAF_2M + LEAF_64K - 7, 4200); /* 64K -> 64K */
    leaf_access(e->cp, ram, 1, LEAF_SPAN - 2);          /* all of them */

    /* The context ends inside a leaf: nothing past its last page. */
    leaf_regs[0x292b + 2 * LEAF_VMID] = (LEAF_VA >> 12) + 3;
    g_assert_true(prospero_cp_mem_rw(e->cp, LEAF_VMID, LEAF_VA + 0x3fff, byte,
                                     1, false));
    g_assert_false(prospero_cp_mem_rw(e->cp, LEAF_VMID, LEAF_VA + 0x3fff, byte,
                                      2, false));
    g_assert_false(prospero_cp_mem_equal(e->cp, LEAF_VMID, LEAF_VA + 0x3fff,
                                         ram + leaf_pa(0x3fff), 2));
    leaf_teardown(e);
}

/* A tracker over the test RAM: the last write epoch of each page. */
static uint64_t leaf_gen[LEAF_RAM >> 12];
static uint64_t leaf_epoch;

static bool leaf_sync(MemoryRegion *mr, hwaddr xlat, hwaddr gpa, uint64_t len,
                      uint64_t *newest, bool *guest, uint64_t since,
                      unsigned long *written, uint64_t bit)
{
    uint64_t first = xlat >> 12, i;

    if (mr != leaf_mr) {
        return false;
    }
    for (i = first; i <= (xlat + len - 1) >> 12; i++) {
        *newest = MAX(*newest, leaf_gen[i]);
        if (written && leaf_gen[i] > since) {
            set_bit(bit + (i - first), written);
        }
    }
    return true;
}

static bool leaf_exact;
static unsigned leaf_exact_asked;

static bool leaf_set_exact(bool on)
{
    bool was = leaf_exact;

    leaf_exact_asked += on;
    leaf_exact = on;
    return was;
}

static const ProsperoDirtyOps leaf_dirty_ops = {
    .sync = leaf_sync, .exact = leaf_set_exact,
};

/* Mark the physical page behind VA offset `off` as written. */
static void leaf_write(uint32_t off)
{
    leaf_gen[leaf_pa(off) >> 12] = ++leaf_epoch;
}

static void test_cp_mem_written(void)
{
    /* Starts mid-page in the first 2 MiB leaf, ends in the last 64 KiB one. */
    const uint32_t start = LEAF_2M - 0x1800;
    const uint32_t len = LEAF_2M + LEAF_64K + 0x1800 + 0x2345;
    const uint32_t first = start & ~4095u;
    const uint64_t va = LEAF_VA + start;
    const uint32_t hits[] = {
        start, LEAF_2M + 0x5000, 2 * LEAF_2M + 0x3000, start + len - 1,
    };
    const long npages = (((start & 4095u) + len - 1) >> 12) + 1;
    g_autofree unsigned long *map = bitmap_new(npages);
    ProsperoGpuEngine *e = leaf_setup();
    ProsperoMemWatch w = { 0 }, none = { 0 };
    size_t i, j;

    /* Without a tracker nothing is known. */
    g_assert_false(prospero_cp_mem_watch(e->cp, LEAF_VMID, va, len, &w, NULL));
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, -1);
    memset(leaf_gen, 0, sizeof(leaf_gen));
    leaf_epoch = 1;
    prospero_dirty_ops = &leaf_dirty_ops;
    for (i = 0; i < LEAF_RAM >> 12; i++) {
        leaf_gen[i] = 1;
    }
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &none,
                                            map), ==, -1);
    g_assert_true(prospero_cp_mem_watch(e->cp, LEAF_VMID, va, len, &w, NULL));
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, 0);
    g_assert_true(bitmap_empty(map, npages));
    /* It asks for every write until now, and leaves that as it was. */
    g_assert_cmpuint(leaf_exact_asked, >, 0);
    g_assert_false(leaf_exact);
    leaf_exact = true;
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, 0);
    g_assert_true(leaf_exact);
    leaf_exact = false;
    /* Pages of the same leaves outside the range do not count. */
    leaf_write(first - 0x1000);
    leaf_write((start + len + 0xfff) & ~4095u);
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, 0);
    g_assert_true(bitmap_empty(map, npages));
    g_assert_true(prospero_cp_mem_unchanged(e->cp, LEAF_VMID, va, len, &w));

    for (i = 0; i < G_N_ELEMENTS(hits); i++) {
        leaf_write(hits[i]);
        bitmap_zero(map, npages);
        g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                                map), ==, 1);
        g_assert_cmpint(bitmap_count_one(map, npages), ==, i + 1);
        for (j = 0; j <= i; j++) {
            g_assert_true(test_bit((hits[j] - first) >> 12, map));
        }
    }
    g_assert_false(prospero_cp_mem_unchanged(e->cp, LEAF_VMID, va, len, &w));

    /* Remap one 64 KiB leaf elsewhere: unknown, not merely written. */
    g_assert_true(prospero_cp_mem_watch(e->cp, LEAF_VMID, va, len, &w, NULL));
    stq_le_p(leaf_ram + 0x4000, 0x700000 | PTE_DATA);
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, -1);
    /* Unmapped. */
    stq_le_p(leaf_ram + 0x4000, 0);
    g_assert_cmpint(prospero_cp_mem_written(e->cp, LEAF_VMID, va, len, &w,
                                            map), ==, -1);

    prospero_dirty_ops = NULL;
    leaf_teardown(e);
}

static void test_cp_phys_runs(void)
{
    ProsperoGpuEngine *e = leaf_setup();
    ProsperoPhysRun r[8];
    size_t i;

    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA, LEAF_SPAN,
                                          r, 8), ==, G_N_ELEMENTS(leaves));
    for (i = 0; i < G_N_ELEMENTS(leaves); i++) {
        g_assert_cmphex(r[i].lo, ==, leaves[i].pa);
        g_assert_cmphex(r[i].hi, ==, leaves[i].pa + leaves[i].len);
    }
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID,
                                          LEAF_VA + LEAF_2M - 16, 32, r, 8),
                    ==, 2);
    g_assert_cmphex(r[0].lo, ==, leaf_pa(LEAF_2M - 16));
    g_assert_cmphex(r[0].hi, ==, leaf_pa(LEAF_2M - 16) + 16);
    g_assert_cmphex(r[1].lo, ==, leaves[1].pa);
    g_assert_cmphex(r[1].hi, ==, leaves[1].pa + 16);
    /* Exactly enough room, and one short. */
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA, LEAF_SPAN,
                                          r, 4), ==, 4);
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA, LEAF_SPAN,
                                          r, 3), ==, -1);
    /* Past the context, an empty range, a context that is off. */
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA,
                                          LEAF_SPAN + 1, r, 8), ==, -1);
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA, 0, r, 8),
                    ==, -1);
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, 2, LEAF_VA, 16, r, 8),
                    ==, -1);
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, 0, 0x1000, 16, r, 8),
                    ==, -1);
    /* A third 64 KiB page right after the second one merges with it. */
    stq_le_p(leaf_ram + 0x4000 + 8 * 2,
             (leaves[3].pa + LEAF_64K) | PTE_DATA);
    leaf_regs[0x292b + 2 * LEAF_VMID] =
        ((LEAF_VA + LEAF_SPAN + LEAF_64K) >> 12) - 1;
    g_assert_cmpint(prospero_cp_phys_runs(e->cp, LEAF_VMID, LEAF_VA,
                                          LEAF_SPAN + LEAF_64K, r, 8), ==, 4);
    g_assert_cmphex(r[3].lo, ==, leaves[3].pa);
    g_assert_cmphex(r[3].hi, ==, leaves[3].pa + 2 * LEAF_64K);
    leaf_teardown(e);
}

static void merge_change(uint32_t *now, uint32_t i);

static void test_cp_phys_merge(void)
{
    /* Unaligned to pages, and in descending address order. */
    const ProsperoPhysRun run[] = {
        { 0x600ff8, 0x602010 }, { 0x200100, 0x200104 }, { 0x500000, 0x501000 },
    };
    const uint32_t len = 0x1018 + 4 + 0x1000, ndw = len / 4;
    g_autofree uint32_t *old = g_malloc(len);
    g_autofree uint32_t *now = g_malloc(len);
    g_autofree uint8_t *want = g_malloc(LEAF_RAM);
    ProsperoGpuEngine *e = leaf_setup();
    uint8_t *ram = leaf_ram;
    uint32_t i, j, at;

    for (i = 0, at = 0; i < G_N_ELEMENTS(run); i++) {
        memcpy((uint8_t *)old + at, ram + run[i].lo, run[i].hi - run[i].lo);
        at += run[i].hi - run[i].lo;
    }
    g_assert_cmpuint(at, ==, len);
    memcpy(now, old, len);
    for (i = 0; i < ndw; i += 5) {
        merge_change(now, i);
    }
    merge_change(now, ndw - 1);
    /* Memory written by others under unchanged dwords survives. */
    for (i = 0, at = 0; i < G_N_ELEMENTS(run); i++) {
        for (j = run[i].lo; j < run[i].hi; j += 4, at++) {
            if (now[at] == old[at] && at % 3 == 0) {
                ram[j] ^= 0x5a;
            }
        }
    }
    memcpy(want, ram, LEAF_RAM);
    for (i = 0, at = 0; i < G_N_ELEMENTS(run); i++) {
        for (j = run[i].lo; j < run[i].hi; j += 4, at++) {
            if (now[at] != old[at]) {
                memcpy(want + j, &now[at], 4);
            }
        }
    }
    g_assert_true(prospero_cp_phys_merge(e->cp, run, G_N_ELEMENTS(run), now,
                                         old));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    /* Not RAM. */
    {
        const ProsperoPhysRun gone = { LEAF_RAM, LEAF_RAM + 16 };

        g_assert_false(prospero_cp_phys_merge(e->cp, &gone, 1, now, old));
    }
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    leaf_teardown(e);
}

/* Change dword `i` of `now` (relative to the range's first byte). */
static void merge_change(uint32_t *now, uint32_t i)
{
    now[i] ^= 0x80000001u + i * 2u;
}

static void test_cp_mem_merge(void)
{
    /* Starts mid-page in the first 2 MiB leaf, ends in the last 64 KiB one. */
    const uint32_t start = LEAF_2M - 0x1800;
    const uint32_t len = LEAF_2M + LEAF_64K + 0x1800 + 0x2344;
    const uint32_t ndw = len / 4;
    const uint64_t va = LEAF_VA + start;
    /* Runs across a page, across both kinds of leaf boundary and the ends. */
    const struct {
        uint32_t off, n;
    } runs[] = {
        { start, 1 }, { start + 0x800 - 8, 5 }, { LEAF_2M - 12, 7 },
        { 2 * LEAF_2M - 8, 4 }, { 2 * LEAF_2M + LEAF_64K - 4, 2 },
        { start + len - 4, 1 },
    };
    g_autofree uint32_t *old = g_malloc(len);
    g_autofree uint32_t *now = g_malloc(len);
    g_autofree uint8_t *want = g_malloc(LEAF_RAM);
    g_autofree unsigned long *pages = bitmap_new(LEAF_RAM >> 12);
    g_autofree DirtyBitmapSnapshot *snap = NULL;
    ProsperoGpuEngine *e = leaf_setup();
    uint8_t *ram = leaf_ram;
    GRand *rnd = g_rand_new_with_seed(1);
    uint32_t i, j, off;

    g_assert_true(prospero_cp_mem_rw(e->cp, LEAF_VMID, va, old, len, false));
    memcpy(now, old, len);
    for (i = 0; i < G_N_ELEMENTS(runs); i++) {
        for (j = 0; j < runs[i].n; j++) {
            merge_change(now, (runs[i].off - start) / 4 + j);
        }
    }
    for (i = 0; i < 200; i++) {
        /* Leaves whole pages untouched. */
        j = g_rand_int_range(rnd, 0, ndw);
        if (now[j] == old[j]) {
            merge_change(now, j);
        }
    }
    g_rand_free(rnd);
    /* Memory changed under unchanged dwords, next to changed ones too. */
    for (i = 0; i < ndw; i++) {
        if (now[i] == old[i] &&
            (i % 97 == 0 || (i && now[i - 1] != old[i - 1]))) {
            ram[leaf_pa(start + i * 4)] ^= 0x5a;
        }
    }
    memcpy(want, ram, LEAF_RAM);
    for (i = 0; i < ndw; i++) {
        if (now[i] != old[i]) {
            off = leaf_pa(start + i * 4);
            memcpy(want + off, &now[i], 4);
            set_bit(off >> 12, pages);
        }
    }

    memory_region_set_log(leaf_mr, true, DIRTY_MEMORY_VGA);
    g_free(memory_region_snapshot_and_clear_dirty(leaf_mr, 0, LEAF_RAM,
                                                  DIRTY_MEMORY_VGA));
    g_assert_true(prospero_cp_mem_merge(e->cp, LEAF_VMID, va, now, old, len));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    /* Exactly the pages holding a changed dword became dirty. */
    snap = memory_region_snapshot_and_clear_dirty(leaf_mr, 0, LEAF_RAM,
                                                  DIRTY_MEMORY_VGA);
    for (i = 0; i < LEAF_RAM >> 12; i++) {
        g_assert_cmpint(memory_region_snapshot_get_dirty(leaf_mr, snap,
                                                         (hwaddr)i << 12, 4096),
                        ==, test_bit(i, pages));
    }
    memory_region_set_log(leaf_mr, false, DIRTY_MEMORY_VGA);

    g_assert_false(prospero_cp_mem_merge(e->cp, LEAF_VMID, va + 2, now, old,
                                         16));
    g_assert_false(prospero_cp_mem_merge(e->cp, LEAF_VMID, va, now, old, 6));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);

    /* The first 64 KiB leaf loses its writeable bit. */
    stq_le_p(ram + 0x4000, leaves[2].pa | (PTE_DATA & ~BIT_ULL(6)));
    memcpy(want, ram, LEAF_RAM);
    g_assert_true(prospero_cp_mem_merge(e->cp, LEAF_VMID, va, old, old, len));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    /* Changes on both sides of it, none inside. */
    off = 2 * LEAF_2M - 4096;
    g_assert_true(prospero_cp_mem_rw(e->cp, LEAF_VMID, LEAF_VA + off, old,
                                     4096 + LEAF_64K + 4096, false));
    memcpy(now, old, 4096 + LEAF_64K + 4096);
    merge_change(now, 3);
    merge_change(now, (4096 + LEAF_64K) / 4 + 5);
    memcpy(want + leaf_pa(off + 12), &now[3], 4);
    memcpy(want + leaf_pa(off + 4096 + LEAF_64K + 20),
           &now[(4096 + LEAF_64K) / 4 + 5], 4);
    g_assert_true(prospero_cp_mem_merge(e->cp, LEAF_VMID, LEAF_VA + off, now,
                                        old, 4096 + LEAF_64K + 4096));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    /* One inside: the page before it is stored, its own page is not. */
    merge_change(now, 7);
    merge_change(now, 4096 / 4 + 1);
    memcpy(want + leaf_pa(off + 28), &now[7], 4);
    g_assert_false(prospero_cp_mem_merge(e->cp, LEAF_VMID, LEAF_VA + off, now,
                                         old, 8192));
    g_assert_cmpint(memcmp(ram, want, LEAF_RAM), ==, 0);
    leaf_teardown(e);
}

int main(int argc, char **argv)
{
    /* The command processor's worker thread takes the big QEMU lock. */
    qemu_init_cpu_loop();
    bql_lock();
    module_call_init(MODULE_INIT_QOM);
    /* There is no machine; memory regions still want a place to hang. */
    object_property_add_new_container(
        object_property_add_new_container(object_get_root(), "machine"),
        "unattached");
    current_machine = g_new0(MachineState, 1);
    current_machine->dump_guest_core = true;
    cpu_exec_init_all();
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
    g_test_add_func("/prospero/gpu-cp/pending-filter",
                    test_cp_pending_filter);
    g_test_add_func("/prospero/gpu/cp_packet_keeps_targets",
                    test_cp_packet_keeps_targets);
    g_test_add_func("/prospero/gpu/cp_mem_page_table_leaves",
                    test_cp_mem_page_table_leaves);
    g_test_add_func("/prospero/gpu/cp_mem_written", test_cp_mem_written);
    g_test_add_func("/prospero/gpu/cp_phys_runs", test_cp_phys_runs);
    g_test_add_func("/prospero/gpu/cp_mem_merge", test_cp_mem_merge);
    g_test_add_func("/prospero/gpu/cp_phys_merge", test_cp_phys_merge);
    g_test_add_func("/prospero/gpu/cp_packet_keeps_buffers",
                    test_cp_packet_keeps_buffers);
    g_test_add_func("/prospero/gpu/cp_packet_small_write",
                    test_cp_packet_small_write);
    return g_test_run();
}
