/*
 * Exercise the host module and compute caches without a Vulkan driver.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../../hw/i386/prospero/gpu_vulkan.c"

#if PROSPERO_HAVE_OFFICIAL_VK_H
typedef VkAllocationCallbacks TestAllocator;
#else
typedef void TestAllocator;
#endif

static unsigned created, destroyed;
static uintptr_t last_destroyed;
static bool fail_create;

static VkResult create_module(VkDevice dev, const VkShaderModuleCreateInfo *ci,
                              const TestAllocator *a, VkShaderModule *mod)
{
    if (fail_create) {
        return (VkResult)-1;
    }
    *mod = (VkShaderModule)(uintptr_t)++created;
    return VK_SUCCESS;
}

static void destroy_module(VkDevice dev, VkShaderModule mod,
                           const TestAllocator *a)
{
    last_destroyed = (uintptr_t)mod;
    destroyed++;
}

static VkResult create_compute(VkDevice dev, VkPipelineCache cache, uint32_t n,
                               const VkComputePipelineCreateInfo *ci,
                               const TestAllocator *a, VkPipeline *pipe)
{
    if (fail_create) {
        return (VkResult)-1;
    }
    *pipe = (VkPipeline)(uintptr_t)++created;
    return VK_SUCCESS;
}

static void destroy_pipe(VkDevice dev, VkPipeline pipe, const TestAllocator *a)
{
    last_destroyed = (uintptr_t)pipe;
    destroyed++;
}

static void setup(void)
{
    created = destroyed = last_destroyed = 0;
    fail_create = false;
    memset(&g_pvk, 0, sizeof(g_pvk));
    g_pvk.ready = true;
    g_pvk.create_compute_pipelines = create_compute;
    g_pvk.destroy_pipeline = destroy_pipe;
    g_pvk.create_shader_module = create_module;
    g_pvk.destroy_shader_module = destroy_module;
}

static void test_modules(void)
{
    uint32_t words[5] = { 0 };
    RdnaSpirvModule spv = { .words = words, .count = ARRAY_SIZE(words) };
    uint64_t hash;

    setup();
    for (unsigned i = 1; i <= PVK_MAX_MODULES; i++) {
        words[0] = i;
        g_assert_cmpuint((uintptr_t)pvk_module(&spv, &hash), ==, i);
    }
    words[0] = 1;
    g_assert_cmpuint((uintptr_t)pvk_module(&spv, &hash), ==, 1);
    words[0] = PVK_MAX_MODULES + 1;
    fail_create = true;
    g_assert_false(pvk_module(&spv, &hash));
    g_assert_cmpuint(destroyed, ==, 0);
    fail_create = false;
    g_assert_true(pvk_module(&spv, &hash) != 0);
    g_assert_cmpuint(last_destroyed, ==, 2);
    g_assert_cmpuint(destroyed, ==, 1);
    words[0] = 1;
    g_assert_cmpuint((uintptr_t)pvk_module(&spv, &hash), ==, 1);
    g_assert_cmpuint(g_pvk.nmodules, ==, PVK_MAX_MODULES);
}

static void test_compute(void)
{
    VkShaderModule mod = (VkShaderModule)(uintptr_t)1;
    RdnaSpirvModule spv = { 0 };

    setup();
    for (unsigned i = 1; i <= PVK_MAX_MODULES; i++) {
        g_assert_cmpuint((uintptr_t)compute_pipeline(mod, i, &spv), ==, i);
    }
    g_assert_cmpuint((uintptr_t)compute_pipeline(mod, 1, &spv), ==, 1);
    fail_create = true;
    g_assert_false(compute_pipeline(mod, PVK_MAX_MODULES + 1, &spv));
    g_assert_cmpuint(destroyed, ==, 0);
    fail_create = false;
    g_assert_true(compute_pipeline(mod, PVK_MAX_MODULES + 1, &spv) != 0);
    g_assert_cmpuint(last_destroyed, ==, 2);
    g_assert_cmpuint(destroyed, ==, 1);
    g_assert_cmpuint((uintptr_t)compute_pipeline(mod, 1, &spv), ==, 1);
}

static void test_slot_reuse(void)
{
    uint32_t words[5] = { 1, 0, 0x11223344 };
    uint32_t other[5] = { 0 };
    PvkSpvCacheEntry entry = { .spv = { .words = words, .count = 5 } };
    RdnaSpirvModule spv = { .words = other, .count = 5 };
    PvkStage stage = { 0 };
    uint64_t hash, first;

    setup();
    g_setenv("PROSPERO_VK_COLD", "1", TRUE);
    spv_cache_take(&entry, &stage);
    g_unsetenv("PROSPERO_VK_COLD");
    g_assert_cmphex(words[2], ==, 0x11223344);
    g_assert_cmpuint(entry.borrowers, ==, 1);
    first = stage.spv_hash;
    pvk_stage_release(&stage);
    g_assert_cmpuint(entry.borrowers, ==, 0);
    for (unsigned i = 1; i <= PVK_MAX_MODULES; i++) {
        other[0] = i;
        g_assert_true(pvk_module(&spv, &hash) != 0);
    }
    g_assert_cmpuint(last_destroyed, ==, 1);
    spv_cache_take(&entry, &stage);
    g_assert_cmphex(stage.spv_hash, ==, first);
    g_assert_cmpuint((uintptr_t)stage.spv_mod, ==, PVK_MAX_MODULES + 2);
    pvk_stage_release(&stage);
}

static VkResult wait_fence(VkDevice d, uint32_t n, const VkFence *f,
                           VkBool32 all, uint64_t timeout)
{
    g_assert_cmpuint(destroyed, ==, 0);
    return VK_SUCCESS;
}

static void test_deferred_retirement(void)
{
    setup();
    g_pvk.wait_fences = wait_fence;
    g_ring.n = g_ring.busy = 1;
    g_ring.slot[0].busy = true;
    for (uintptr_t i = 1; i <= PVK_TRASH; i++) {
        pvk_pipeline_retire((VkPipeline)i);
    }
    g_assert_cmpuint(destroyed, ==, 0);
    pvk_pipeline_retire((VkPipeline)(uintptr_t)(PVK_TRASH + 1));
    g_assert_cmpuint(destroyed, ==, PVK_TRASH + 1);
    g_assert_cmpuint(g_ring.busy, ==, 0);
    g_assert_cmpuint(g_ring.nretired, ==, 0);
    memset(&g_ring, 0, sizeof(g_ring));
}

static void test_layered_upload_budget(void)
{
    const uint32_t t[8] = {
        0x100000, 0xc2400000, 0x007fc07f, 0xd1b403ac,
        31, 0x00700040, 0, 0,
    };
    g_autofree PvkStage *s = g_new0(PvkStage, 1);
    VkDeviceSize initial = pvk_stage_arena_bytes(s);
    VkDeviceSize pixels = 0;

    setup();
    format_cache_reset();
    g_fmt_cache[PVK_FMT_B10G11R11_UFLOAT].valid = true;
    g_fmt_cache[PVK_FMT_B10G11R11_UFLOAT].optimal = 0x1001;
    g_assert_true(prospero_surf_parse_image(t, &s->image[0].img));
    s->image[0].slices = 32;
    s->image[0].kind = RDNA_VIEW_2D_ARRAY;
    s->spv.nimages = 1;
    for (unsigned m = 0; m < 5; m++) {
        pixels += (512u >> m) * (512u >> m) * 32u;
    }
    /* Each mip is already aligned. No extra GPU detile allocation here. */
    g_assert_cmpuint(pvk_stage_arena_bytes(s) - initial, ==, pixels * 4);
    g_fmt_cache[PVK_FMT_B10G11R11_UFLOAT].optimal = 0;
    g_assert_cmpuint(pvk_stage_arena_bytes(s) - initial, ==, pixels * 16);
    format_cache_reset();
}

int main(int argc, char **argv)
{
    g_unsetenv("PROSPERO_VK_COLD");
    g_unsetenv("PROSPERO_VK_DUMP_SPV");
    g_unsetenv("PROSPERO_VK_NATIVE_TEX");
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/vk-cache/modules", test_modules);
    g_test_add_func("/prospero/vk-cache/compute", test_compute);
    g_test_add_func("/prospero/vk-cache/slot-reuse", test_slot_reuse);
    g_test_add_func("/prospero/vk-cache/deferred", test_deferred_retirement);
    g_test_add_func("/prospero/vk-cache/layered-upload", test_layered_upload_budget);
    return g_test_run();
}
