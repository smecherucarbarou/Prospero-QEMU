/*
 * Loss of the host Vulkan device while guest render targets live only in host
 * images. The backend must report the lost pixels once, forget them, and only
 * then let the software renderer read guest memory again.
 *
 * Includes gpu_vk_draw.c to reach its private state; the Vulkan entry
 * points are stand-ins, so no host GPU is used. Built and run by
 * scripts/run-unit-tests.py, not by meson.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../../hw/i386/prospero/gpu_vk_draw.c"
#include "qapi/error.h"

static unsigned vk_calls;

static VkResult begin_ok(VkCommandBuffer c, const VkCommandBufferBeginInfo *b)
{
    vk_calls++;
    return VK_SUCCESS;
}

static VkResult end_ok(VkCommandBuffer c)
{
    vk_calls++;
    return VK_SUCCESS;
}

static VkResult reset_ok(VkDevice d, uint32_t n, const VkFence *f)
{
    vk_calls++;
    return VK_SUCCESS;
}

static VkResult submit_lost(VkQueue q, uint32_t n, const VkSubmitInfo *s,
                            VkFence f)
{
    vk_calls++;
    return (VkResult)-4;            /* VK_ERROR_DEVICE_LOST */
}

static void barrier_noop(VkCommandBuffer c, VkFlags s, VkFlags d, VkFlags f,
                         uint32_t nm, const void *m, uint32_t nb,
                         const void *b, uint32_t ni,
                         const VkImageMemoryBarrier *i)
{
    vk_calls++;
}

/* A target set was drawn, then the next submission lost the device. */
static void lose_device_with_resident_target(void)
{
    memset(&g_pvk, 0, sizeof(g_pvk));
    g_pvk.probed = true;
    g_pvk.ready = true;
    g_pvk.begin_command_buffer = begin_ok;
    g_pvk.end_command_buffer = end_ok;
    g_pvk.reset_fences = reset_ok;
    g_pvk.queue_submit = submit_lost;
    g_pvk.cmd_barrier = barrier_noop;

    memset(&g_rt, 0, sizeof(g_rt));
    g_rt.key.width = 16;
    g_rt.key.height = 16;
    g_rt.key.color_mask = 1;
    g_rt.color[0].plane.bpe = 4;
    g_rt.resident = true;

    pvk_begin();
    g_assert_false(pvk_submit_wait());
    g_assert_false(g_pvk.ready);
    vk_calls = 0;
}

static void test_flush_reports_loss_once(void)
{
    lose_device_with_resident_target();
    g_assert_false(prospero_gpu_vk_backend.flush(NULL));
    g_assert_false(g_rt.resident);
    g_assert_cmpuint(vk_calls, ==, 0);      /* the lost device is not used */
    g_assert_true(prospero_gpu_vk_backend.flush(NULL));
}

static void test_software_fallback_is_refused_once(void)
{
    CpPipelineState st = { .cs_pgm_addr = 0x1000 };
    const char *skip = NULL;
    char err[96] = { 0 };

    lose_device_with_resident_target();
    g_assert_false(prospero_gpu_vk_backend.exec_draw(NULL, 0, &st, 3, false, 0,
                                                     &skip, err, sizeof(err)));
    g_assert_cmpstr(err, ==, "render target write-back failed");
    g_assert_false(g_rt.resident);

    lose_device_with_resident_target();
    err[0] = 0;
    g_assert_false(prospero_gpu_vk_backend.exec_cs(NULL, 0, &st, 1, 1, 1, err,
                                                   sizeof(err)));
    g_assert_cmpstr(err, ==, "render target write-back failed");
    g_assert_false(g_rt.resident);
}

static void test_checkpoint_is_refused(void)
{
    Error *err = NULL;

    lose_device_with_resident_target();
    g_assert_false(prospero_gpu_vk_backend.prepare_checkpoint(NULL, &err));
    g_assert_nonnull(err);
    error_free(err);
}

static void test_color_format_10_11_11_float(void)
{
    /* CB_FORMAT_10_11_11 (fmt=6), NUMBER_TYPE_FLOAT (num=7), SWAP_STD (0) */
    uint32_t info_10_11_11 = 0x40718u;

    g_assert_cmpuint((info_10_11_11 >> 2) & 0x1fu, ==, 6u);
    g_assert_cmpuint((info_10_11_11 >> 8) & 7u, ==, 7u);
    g_assert_cmpuint((info_10_11_11 >> 11) & 3u, ==, 0u);
    g_assert_cmpuint(color_format(info_10_11_11), ==, 122u);

    /* Fail closed on non-float number types or non-STD swap. */
    g_assert_cmpuint(color_format((6u << 2) | (0u << 8)), ==, 0u);
    g_assert_cmpuint(color_format((6u << 2) | (6u << 8)), ==, 0u);
    g_assert_cmpuint(color_format((6u << 2) | (7u << 8) | (1u << 11)), ==, 0u);
    g_assert_cmpuint(color_format((6u << 2) | (7u << 8) | (2u << 11)), ==, 0u);
}

static void test_vs_ps_shared_raw_buffer(void)
{
    PvkDraw d = { 0 };

    memset(&g_pvk, 0, sizeof(g_pvk));
    g_pvk.features[PVK_FEAT_VERTEX_STORES] = 1;

    d.vs.spv.nbuffers = 1;
    d.vs.spv.buffers[0].written = true;
    d.vs.buf[0].base = 0x100000;
    d.vs.buf[0].span = 0x4000;

    d.has_ps = true;
    d.ps.spv.nbuffers = 1;
    d.ps.buf[0].base = 0x100000;
    d.ps.buf[0].span = 0x4000;

    /* Exact same raw buffer shared between VS write and PS read is allowed. */
    g_assert_null(check_writes(&d));

    /* Partial overlap must still fail closed. */
    d.ps.buf[0].base = 0x100100;
    g_assert_nonnull(check_writes(&d));

    /* Typed or raw_ptr overlap must still fail closed. */
    d.ps.buf[0].base = 0x100000;
    d.ps.spv.buffers[0].typed = true;
    g_assert_nonnull(check_writes(&d));

    d.ps.spv.buffers[0].typed = false;
    d.ps.spv.buffers[0].raw_ptr = true;
    g_assert_nonnull(check_writes(&d));

    /* A buffer the PS writes is nothing else's, and needs the feature. */
    d.ps.spv.buffers[0].raw_ptr = false;
    d.vs.spv.buffers[0].written = false;
    d.ps.spv.buffers[0].written = true;
    g_assert_nonnull(check_writes(&d));
    g_pvk.features[PVK_FEAT_FRAGMENT_STORES] = 1;
    g_assert_nonnull(check_writes(&d));
    d.vs.buf[0].base = 0x200000;
    g_assert_null(check_writes(&d));
}

static unsigned destroyed_pipes;
static uintptr_t last_pipe;

static void destroy_test_pipe(VkDevice dev, VkPipeline pipe,
#if PROSPERO_HAVE_OFFICIAL_VK_H
                              const VkAllocationCallbacks *a)
#else
                              const void *a)
#endif
{
    destroyed_pipes++;
    last_pipe = (uintptr_t)pipe;
}

static void test_graphics_cache(void)
{
    PvkPipeKey key = { .vs_hash = 42 };

    memset(&g_pvk, 0, sizeof(g_pvk));
    g_pvk.ready = true;
    g_pvk.destroy_pipeline = destroy_test_pipe;
    for (unsigned i = 1; i <= PVK_MAX_PIPELINES; i++) {
        key.constants[3] = i;
        pipeline_keep(&key, (VkPipeline)(uintptr_t)i);
    }
    key.constants[3] = 1;
    g_assert_cmpuint((uintptr_t)pipeline_find(&key), ==, 1);
    key.constants[3] = PVK_MAX_PIPELINES + 1;
    pipeline_keep(&key, (VkPipeline)(uintptr_t)(PVK_MAX_PIPELINES + 1));
    g_assert_cmpuint(destroyed_pipes, ==, 1);
    g_assert_cmpuint(last_pipe, ==, 2);
    key.constants[3] = 1;
    g_assert_cmpuint((uintptr_t)pipeline_find(&key), ==, 1);
    key.constants[3] = 2;
    g_assert_false(pipeline_find(&key));
    key.constants[3] = 1;
    pipeline_keep(&key, (VkPipeline)(uintptr_t)700);
    g_assert_cmpuint(last_pipe, ==, 1);
    g_assert_cmpuint(destroyed_pipes, ==, 2);
    g_assert_cmpuint((uintptr_t)pipeline_find(&key), ==, 700);
    g_assert_cmpuint(g_hash_table_size(g_pipe_index), ==, PVK_MAX_PIPELINES);
}

static void test_pipeline_jobs(void)
{
    PvkPipeJob *j = &g_pipe_jobs[0];
    PvkPipeKey key = { .pass = PVK_UNUSED };
    VkShaderModule vs = (VkShaderModule)(uintptr_t)1;
    VkShaderModule ps = (VkShaderModule)(uintptr_t)2;
    VkShaderModule gs = (VkShaderModule)(uintptr_t)3;

    pipeline_job_fill(j, &key, vs, ps, gs);
    g_assert_true(pvk_module_busy(vs));
    qatomic_set(&j->state, JOB_BUILDING);
    g_assert_true(pvk_module_busy(ps));
    g_assert_true(pvk_module_busy(gs));
    g_assert_false(pvk_module_busy((VkShaderModule)(uintptr_t)4));
    qatomic_store_release(&j->state, JOB_DONE);
    g_assert_false(pvk_module_busy(vs));
    qatomic_set(&j->state, JOB_FREE);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/vk-loss/flush", test_flush_reports_loss_once);
    g_test_add_func("/prospero/vk-loss/software-fallback",
                    test_software_fallback_is_refused_once);
    g_test_add_func("/prospero/vk-loss/checkpoint", test_checkpoint_is_refused);
    g_test_add_func("/prospero/vk-loss/color-format-10-11-11",
                    test_color_format_10_11_11_float);
    g_test_add_func("/prospero/vk-loss/vs-ps-shared-raw-buffer",
                    test_vs_ps_shared_raw_buffer);
    g_test_add_func("/prospero/vk-cache/graphics", test_graphics_cache);
    g_test_add_func("/prospero/vk-cache/jobs", test_pipeline_jobs);
    return g_test_run();
}
