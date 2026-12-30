/*
 * Multisampled depth targets on the host GPU.
 *
 * Vulkan copies no multisampled image to or from a buffer. The guest keeps the
 * samples of a depth element together (prospero_surf_samples_adjoin), so such
 * a plane is handled as one with elements of all samples; a small draw per
 * sample writes its rows into the host image, a dispatch reads them back.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "gpu_cp.h"
#include "gpu_vk_internal.h"
#include "shaders/ms_depth_vert.spv.h"
#include "shaders/ms_depth_frag.spv.h"
#include "shaders/ms_depth_comp.spv.h"

/* The push constants of all three. */
typedef struct MsPar {
    uint32_t at, width, height, samples, z16, sample_no;
} MsPar;

#define MS_STAGES (0x10u | 0x20u)       /* FRAGMENT, COMPUTE */

static struct {
    VkDevice dev;
    bool failed;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline store, load[2][2];       /* load: by samples 2 or 4, and Z16 */
    VkDescriptorPool pool;
    /* A load per ring slot; a ring of store sets for async guest MS stores. */
    VkDescriptorSet set[PVK_SLOTS];
    VkDescriptorSet store_set[PVK_SLOTS];
    uint64_t store_val[PVK_SLOTS];
    uint32_t store_next;
} g_ms;

static VkShaderModule ms_module(const uint32_t *words, size_t bytes)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes,
        .pCode = words,
    };
    VkShaderModule mod = 0;

    return g_pvk.create_shader_module(g_pvk.dev, &ci, NULL, &mod) == VK_SUCCESS
           ? mod : 0;
}

static bool ms_init(void)
{
    VkDescriptorSetLayoutBinding bindings[2] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .descriptorCount = 1, .stageFlags = MS_STAGES },
        { .binding = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          .descriptorCount = 1, .stageFlags = MS_STAGES },
    };
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_SIZE(bindings),
        .pBindings = bindings,
    };
    VkPushConstantRange range = {
        .stageFlags = MS_STAGES,
        .size = sizeof(MsPar),
    };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_ms.set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkDescriptorPoolSize sizes[2] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * PVK_SLOTS },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u * PVK_SLOTS },
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2u * PVK_SLOTS,
        .poolSizeCount = ARRAY_SIZE(sizes),
        .pPoolSizes = sizes,
    };
    VkDescriptorSetLayout layouts[PVK_SLOTS];
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = PVK_SLOTS,
        .pSetLayouts = layouts,
    };
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20 /* COMPUTE */,
            .pName = "main",
        },
    };
    uint32_t i;

    if (g_ms.dev == g_pvk.dev) {
        return !g_ms.failed;
    }
    memset(&g_ms, 0, sizeof(g_ms));
    g_ms.dev = g_pvk.dev;
    g_ms.failed = true;
    if (g_pvk.create_set_layout(g_pvk.dev, &dli, NULL,
                                &g_ms.set_layout) != VK_SUCCESS ||
        g_pvk.create_pipeline_layout(g_pvk.dev, &pli, NULL,
                                     &g_ms.layout) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_ms.pool) != VK_SUCCESS) {
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(layouts); i++) {
        layouts[i] = g_ms.set_layout;
    }
    dsi.descriptorPool = g_ms.pool;
    ci.layout = g_ms.layout;
    ci.stage.module = ms_module(pvk_ms_depth_comp_spv,
                                sizeof(pvk_ms_depth_comp_spv));
    if (!ci.stage.module ||
        g_pvk.allocate_sets(g_pvk.dev, &dsi, g_ms.set) != VK_SUCCESS ||
        g_pvk.allocate_sets(g_pvk.dev, &dsi, g_ms.store_set) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_ms.store) != VK_SUCCESS) {
        return false;
    }
    g_ms.failed = false;
    return true;
}

static VkPipeline ms_load_pipeline(VkRenderPass pass, uint32_t samples,
                                   bool z16)
{
    static const int dynamic[2] = { 0 /* VIEWPORT */, 1 /* SCISSOR */ };
    VkPipeline *pipe = &g_ms.load[samples == 4u][z16];
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = 0x01 /* VERTEX */, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = 0x10 /* FRAGMENT */, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vin = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = 3 /* TRIANGLE_LIST */,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = samples,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = 1,
        .depthWriteEnable = 1,
        .depthCompareOp = 7 /* ALWAYS */,
        .maxDepthBounds = 1.0f,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = (const void *)dynamic,
    };
    VkGraphicsPipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vin,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = g_ms.layout,
        .renderPass = pass,
    };

    if (*pipe) {
        return *pipe;
    }
    stages[0].module = ms_module(pvk_ms_depth_vert_spv,
                                 sizeof(pvk_ms_depth_vert_spv));
    stages[1].module = ms_module(pvk_ms_depth_frag_spv,
                                 sizeof(pvk_ms_depth_frag_spv));
    if (stages[0].module && stages[1].module &&
        g_pvk.create_graphics_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1,
                                        &ci, NULL, pipe) != VK_SUCCESS) {
        *pipe = 0;
    }
    for (uint32_t i = 0; i < 2u; i++) {
        if (stages[i].module) {
            g_pvk.destroy_shader_module(g_pvk.dev, stages[i].module, NULL);
        }
    }
    return *pipe;
}

static void ms_buffer(VkDescriptorSet set, VkBuffer buf, VkDeviceSize off,
                      VkDeviceSize size)
{
    VkDescriptorBufferInfo info = { buf, off, size };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &info,
    };

    g_pvk.update_sets(g_pvk.dev, 1, &w, 0, NULL);
}

static MsPar ms_par(const PvkImage *image, bool z16)
{
    return (MsPar) {
        .width = image->w, .height = image->h, .samples = image->samples,
        .z16 = z16,
    };
}

/* What a plane's rows take in the arena, all samples. */
static VkDeviceSize ms_bytes(const PvkImage *image, bool z16)
{
    return (VkDeviceSize)image->w * image->h * image->samples *
           (z16 ? 2u : 4u);
}

bool pvk_ms_depth_load(VkCommandBuffer cmd, const PvkImage *image,
                       VkRenderPass pass, VkFramebuffer fb, bool z16,
                       VkDeviceSize off)
{
    VkRenderPassBeginInfo rbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = pass,
        .framebuffer = fb,
        .renderArea = { { 0, 0 }, { image->w, image->h } },
    };
    VkViewport view = {
        .width = image->w, .height = image->h, .maxDepth = 1.0f,
    };
    MsPar par = ms_par(image, z16);
    VkDescriptorSet *set = &g_ms.set[pvk_ring_slot()];
    VkPipeline pipe;

    if ((image->samples != 2u && image->samples != 4u) || !ms_init()) {
        return false;
    }
    pipe = ms_load_pipeline(pass, image->samples, z16);
    if (!pipe) {
        return false;
    }
    ms_buffer(*set, g_pvk.arena.buf, off, ms_bytes(image, z16));
    pvk_barrier_gpu_only(cmd);
    g_pvk.cmd_begin_pass(cmd, &rbi, 0 /* INLINE */);
    g_pvk.cmd_bind_pipeline(cmd, 0 /* GRAPHICS */, pipe);
    g_pvk.cmd_bind_sets(cmd, 0, g_ms.layout, 0, 1, set, 0, NULL);
    g_pvk.cmd_set_viewport(cmd, 0, 1, &view);
    g_pvk.cmd_set_scissor(cmd, 0, 1, &rbi.renderArea);
    for (; par.sample_no < par.samples; par.sample_no++) {
        g_pvk.cmd_push_constants(cmd, g_ms.layout, MS_STAGES, 0, sizeof(par),
                                 &par);
        pvk_checkpoint(cmd, PVK_AT_MS_DRAW);
        g_pvk.cmd_draw(cmd, 3, 1, 0, 0);
    }
    g_pvk.cmd_end_pass(cmd);
    pvk_barrier_att_to_read(cmd);
    return true;
}

void pvk_ms_bump_batch_value(uint64_t old_val, uint64_t new_val)
{
    uint32_t i;

    for (i = 0; i < PVK_SLOTS; i++) {
        if (g_ms.store_val[i] == old_val) {
            g_ms.store_val[i] = new_val;
        }
    }
}

bool pvk_ms_depth_store_buf(VkCommandBuffer cmd, const PvkImage *image,
                            bool z16, VkBuffer dst, VkDeviceSize off)
{
    MsPar par = ms_par(image, z16);
    VkDescriptorSet *set;
    VkDescriptorImageInfo info = {
        g_pvk.point_sampler, image->view, VK_IMAGE_LAYOUT_GENERAL
    };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 1,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };

    if ((image->samples != 2u && image->samples != 4u) || !ms_init()) {
        return false;
    }
    uint32_t slot = g_ms.store_next++ % PVK_SLOTS;

    if (g_ms.store_val[slot] && g_ms.store_val[slot] > pvk_timeline_now() &&
        !pvk_timeline_wait(g_ms.store_val[slot])) {
        return false;
    }
    set = &g_ms.store_set[slot];
    g_ms.store_val[slot] = pvk_batch_is_open() ? pvk_batch_value()
                                               : g_pvk.submit_value + 1u;
    w.dstSet = *set;
    ms_buffer(*set, dst, off, ms_bytes(image, z16));
    g_pvk.update_sets(g_pvk.dev, 1, &w, 0, NULL);
    pvk_barrier_gpu_only(cmd);
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_ms.store);
    g_pvk.cmd_bind_sets(cmd, 1, g_ms.layout, 0, 1, set, 0, NULL);
    g_pvk.cmd_push_constants(cmd, g_ms.layout, MS_STAGES, 0, sizeof(par), &par);
    pvk_checkpoint(cmd, PVK_AT_MS_COPY);
    g_pvk.cmd_dispatch(cmd, DIV_ROUND_UP(image->w, 8u),
                       DIV_ROUND_UP(image->h, 8u), 1);
    pvk_barrier_gpu_only(cmd);
    return true;
}

bool pvk_ms_depth_store(VkCommandBuffer cmd, const PvkImage *image, bool z16,
                        VkDeviceSize off)
{
    return pvk_ms_depth_store_buf(cmd, image, z16, g_pvk.arena.buf, off);
}
