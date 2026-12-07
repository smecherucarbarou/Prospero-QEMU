/*
 * Shared state of the Prospero Vulkan backend.
 *
 * Execution is synchronous: one command buffer, submitted and waited for.
 * All images stay in the GENERAL layout and every command buffer is bracketed
 * by full memory barriers, so correctness never depends on fine-grained
 * synchronisation.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_VK_INTERNAL_H
#define PROSPERO_GPU_VK_INTERNAL_H

#include <gmodule.h>
#include "gpu_vk_abi.h"
#include "gpu_backend.h"
#include "gpu_surface.h"
#include "gpu_vulkan.h"
#include "rdna_spirv.h"

/* VkFormat values used here. */
#define PVK_FMT_R8_UNORM        9
#define PVK_FMT_R8G8_UNORM      16
#define PVK_FMT_RGBA8_UNORM     37
#define PVK_FMT_RGBA8_SRGB      43
#define PVK_FMT_BGRA8_UNORM     44
#define PVK_FMT_BGRA8_SRGB      50
#define PVK_FMT_A2RGB10_UNORM   58
#define PVK_FMT_A2BGR10_UNORM   64
#define PVK_FMT_RG16_SFLOAT     83
#define PVK_FMT_RGBA16_UNORM    91
#define PVK_FMT_RGBA16_SFLOAT   97
#define PVK_FMT_R32_SFLOAT      100
#define PVK_FMT_RGBA32_SFLOAT   109
#define PVK_FMT_D16_UNORM       124
#define PVK_FMT_D32_SFLOAT      126
#define PVK_FMT_D32_S8          130
#define PVK_FMT_BC1_RGBA_UNORM  133

#define PVK_ASPECT_COLOR        1u
#define PVK_ASPECT_DEPTH        2u
#define PVK_ASPECT_STENCIL      4u

#define PVK_USAGE_TRANSFER_SRC  0x01u
#define PVK_USAGE_TRANSFER_DST  0x02u
#define PVK_USAGE_SAMPLED       0x04u
#define PVK_USAGE_COLOR         0x10u
#define PVK_USAGE_DEPTH         0x20u

/* VkPhysicalDeviceFeatures member indices */
#define PVK_FEAT_FULL_INDEX     1
#define PVK_FEAT_INDEP_BLEND    3
#define PVK_FEAT_GEOMETRY       4
#define PVK_FEAT_DEPTH_CLAMP    11
#define PVK_FEAT_BC             22
#define PVK_FEAT_PRECISE_QUERY  23
#define PVK_FEAT_COUNT          55

#define PVK_MAX_TEXTURES        32u
#define PVK_MAX_SAMPLERS        64u
#define PVK_MAX_MODULES         256u

typedef struct PvkImage {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h, levels;
    int format;
    uint32_t usage;
    uint8_t swizzle[4];         /* VkComponentSwizzle */
    bool undefined;             /* still in the UNDEFINED layout */
} PvkImage;

typedef struct PvkBuffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceSize cap;
} PvkBuffer;

typedef struct PvkTexture {
    bool live;                  /* mirrors current guest memory */
    uint8_t vmid;
    uint32_t tsharp[8];
    uint64_t used_by;           /* work serial that last bound it */
    PvkImage image;
} PvkTexture;

typedef struct PvkModule {
    uint64_t hash;
    uint32_t words;
    VkShaderModule mod;
} PvkModule;

typedef struct PvkDevice {
    bool probed;
    bool ready;
    GModule *lib;

    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkCreateInstance create_instance;
    PFN_vkEnumeratePhysicalDevices enumerate_devices;
    PFN_vkGetPhysicalDeviceProperties get_properties;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queue_families;
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties;
    PfnProsperoVkFeatures get_features;
    PfnProsperoVkFormatProps get_format_properties;
    PFN_vkCreateDevice create_device;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkCreateCommandPool create_command_pool;
    PFN_vkAllocateCommandBuffers allocate_command_buffers;
    PFN_vkBeginCommandBuffer begin_command_buffer;
    PFN_vkEndCommandBuffer end_command_buffer;
    PFN_vkCreateFence create_fence;
    PFN_vkResetFences reset_fences;
    PFN_vkWaitForFences wait_fences;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBindDescriptorSets cmd_bind_sets;
    PFN_vkCmdBindIndexBuffer cmd_bind_index;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkCmdBeginRenderPass cmd_begin_pass;
    PFN_vkCmdEndRenderPass cmd_end_pass;
    PFN_vkCmdSetViewport cmd_set_viewport;
    PFN_vkCmdSetScissor cmd_set_scissor;
    PFN_vkCmdDrawIndexed cmd_draw_indexed;
    PFN_vkCmdPipelineBarrier cmd_barrier;
    PFN_vkCmdCopyBufferToImage cmd_buffer_to_image;
    PFN_vkCmdCopyImageToBuffer cmd_image_to_buffer;
    PFN_vkCreateQueryPool create_query_pool;
    PFN_vkCmdResetQueryPool cmd_reset_query;
    PFN_vkCmdBeginQuery cmd_begin_query;
    PFN_vkCmdEndQuery cmd_end_query;
    PFN_vkGetQueryPoolResults get_query_results;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkCreatePipelineCache create_pipeline_cache;
    PFN_vkCreateDescriptorSetLayout create_set_layout;
    PFN_vkCreateDescriptorPool create_descriptor_pool;
    PFN_vkAllocateDescriptorSets allocate_sets;
    PFN_vkUpdateDescriptorSets update_sets;
    PFN_vkCreatePipelineLayout create_pipeline_layout;
    PFN_vkCreateComputePipelines create_compute_pipelines;
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkGetBufferMemoryRequirements buffer_requirements;
    PFN_vkAllocateMemory allocate_memory;
    PFN_vkFreeMemory free_memory;
    PFN_vkBindBufferMemory bind_buffer_memory;
    PFN_vkMapMemory map_memory;
    PFN_vkUnmapMemory unmap_memory;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements image_requirements;
    PFN_vkBindImageMemory bind_image_memory;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkCreateSampler create_sampler;
    PFN_vkCreateRenderPass create_render_pass;
    PFN_vkCreateFramebuffer create_framebuffer;
    PFN_vkDestroyFramebuffer destroy_framebuffer;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties memory;
    VkBool32 features[PVK_FEAT_COUNT];
    VkDevice dev;
    VkQueue queue;
    uint32_t family;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkPipelineCache pipeline_cache;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipeline_layout;   /* two identical sets */
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet sets[2];            /* 0: VS or CS, 1: PS */
    VkQueryPool query;

    PvkBuffer arena;                    /* host visible, per submission */
    VkDeviceSize arena_used;
    uint64_t serial;

    PvkTexture textures[PVK_MAX_TEXTURES];
    PvkImage null_texture;
    struct {
        uint32_t s[4];
        VkSampler sampler;
    } samplers[PVK_MAX_SAMPLERS];
    uint32_t nsamplers;
    VkSampler point_sampler;
    PvkModule modules[PVK_MAX_MODULES];
    uint32_t nmodules;
} PvkDevice;

extern PvkDevice g_pvk;

/* Resources of one shader stage, from translation to descriptor set. */
typedef struct PvkStageBuffer {
    uint64_t base;
    uint64_t span;              /* guest bytes the resource covers */
    uint32_t size_word;         /* value for the uniform block */
    VkDeviceSize bytes;         /* host buffer size */
    VkDeviceSize offset;        /* in the arena */
    RdnaFormat fmt;             /* typed */
    uint32_t stride;
    uint8_t dst_sel[4];
    uint8_t *shadow;            /* guest bytes before a written dispatch */
} PvkStageBuffer;

typedef struct PvkStageImage {
    ProsperoImage img;
    uint32_t tsharp[8];
    uint64_t start, span;
    VkSampler sampler;
    VkImageView view;
} PvkStageImage;

typedef struct PvkStage {
    RdnaSpirvModule spv;
    uint32_t user[RDNA_SPIRV_MAX_USER];
    uint32_t values[RDNA_SPIRV_MAX_NODES];
    uint64_t node_addr[RDNA_SPIRV_MAX_NODES];
    PvkStageBuffer buf[RDNA_SPIRV_MAX_BUFFERS];
    PvkStageImage image[RDNA_SPIRV_MAX_IMAGES];
    VkDeviceSize status_offset;
} PvkStage;

bool pvk_ensure_init(void);
VkCommandBuffer pvk_begin(void);
bool pvk_submit_wait(void);
void pvk_full_barrier(VkCommandBuffer cmd);
bool pvk_arena_reserve(VkDeviceSize bytes);
bool pvk_arena_alloc(VkDeviceSize bytes, VkDeviceSize *offset, uint8_t **map);
bool pvk_image_create(PvkImage *image, uint32_t w, uint32_t h, uint32_t levels,
                      int format, uint32_t usage, uint32_t aspect,
                      const uint8_t swizzle[4]);
void pvk_image_destroy(PvkImage *image);
/* Move a freshly created image to GENERAL. */
void pvk_image_prepare(VkCommandBuffer cmd, PvkImage *image, uint32_t aspect);
bool pvk_format_has(int format, uint32_t features);
VkShaderModule pvk_module(const RdnaSpirvModule *spv, uint64_t *hash);

/* NULL on success, else why the work cannot run on the host GPU. */
const char *pvk_stage_resolve(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *stage,
                              const uint32_t *user, uint32_t nuser);
VkDeviceSize pvk_stage_arena_bytes(const PvkStage *stage);
const char *pvk_stage_bind(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                           PvkStage *stage, uint32_t set);
void pvk_stage_release(PvkStage *stage);
void pvk_textures_invalidate(void);

/* gpu_vk_draw.c */
const char *pvk_try_draw(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, uint32_t index_count,
                         bool has_index_buf, uint64_t index_addr);
void pvk_draw_flush(ProsperoGpuCp *cp);

#endif
