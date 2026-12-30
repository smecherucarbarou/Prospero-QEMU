/*
 * Shared state of the Prospero Vulkan backend.
 *
 * One queue. Draws and dispatches are submitted without waiting; a timeline
 * semaphore counts the submissions, and what a dispatch has to copy to guest
 * memory is queued until something needs it there (pvk_cs_flush).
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
#define PVK_FMT_RGBA8_SNORM     38
#define PVK_FMT_RGBA8_SRGB      43
#define PVK_FMT_BGRA8_UNORM     44
#define PVK_FMT_BGRA8_SRGB      50
#define PVK_FMT_A2RGB10_UNORM   58
#define PVK_FMT_A2BGR10_UNORM   64
#define PVK_FMT_R16_UNORM       70
#define PVK_FMT_R16_SNORM       71
#define PVK_FMT_R16_SFLOAT      76
#define PVK_FMT_RG16_UNORM      77
#define PVK_FMT_RG16_SNORM      78
#define PVK_FMT_RG16_SFLOAT     83
#define PVK_FMT_RGBA16_UNORM    91
#define PVK_FMT_RGBA16_SNORM    92
#define PVK_FMT_RGBA16_SFLOAT   97
#define PVK_FMT_R32_SFLOAT      100
#define PVK_FMT_RGBA32_SFLOAT   109
#define PVK_FMT_B10G11R11_UFLOAT 122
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
#define PVK_FEAT_MULTI_DRAW_INDIRECT      9
#define PVK_FEAT_DRAW_INDIRECT_FIRST_INST 10
#define PVK_FEAT_DEPTH_CLAMP    11
#define PVK_FEAT_BC             22
#define PVK_FEAT_PRECISE_QUERY  23
#define PVK_FEAT_VERTEX_STORES  25
#define PVK_FEAT_FRAGMENT_STORES 26
#define PVK_FEAT_IMAGE_GATHER_EXT 28
#define PVK_FEAT_FLOAT64        39
#define PVK_FEAT_MIN_LOD        43
#define PVK_FEAT_COUNT          55

/*
 * A scene binds more than 128 textures in a frame. Over the cache's size, every
 * one of them is dropped just before its next use, uploaded again, and waited
 * for (run 468: 110 a frame).
 */
#define PVK_MAX_TEXTURES        1024u
/* Submissions that may be in flight, and the arena's alignment. */
#define PVK_SLOTS               512
#define PVK_BATCH_OPS           64u
#define PVK_ALIGN               256u
#define PVK_MAX_SAMPLERS        2048u   /* one per MIN_LOD of a texture */
#define PVK_SAMPLER_HASH        4096u   /* open-addressing table for samplers */
#define PVK_MAX_MODULES         512u

#define PVK_IMAGE_EXTRA_VIEWS   4u

typedef struct PvkImage {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h, levels, slices;
    RdnaSpirvView kind;
    int format;
    uint32_t usage;
    uint8_t swizzle[4];         /* VkComponentSwizzle */
    uint32_t samples;           /* 1, but for depth targets */
    bool undefined;             /* still in the UNDEFINED layout */
    uint64_t bytes;             /* host memory it takes */
    struct {
        VkImageView view;
        uint8_t swz[4];
        uint8_t aspect;
    } extra[PVK_IMAGE_EXTRA_VIEWS];
    uint8_t nextra;
} PvkImage;

typedef struct PvkBuffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceSize cap;
    uint64_t bytes;             /* of device memory */
} PvkBuffer;

typedef struct PvkRtArrayState {
    uint64_t slice_seq[64];     /* PvkRtSlot.write_seq last copied per slice */
    ProsperoMemWatch slice_watch[64];
    ProsperoWatchFast slice_fast[64];
} PvkRtArrayState;

typedef struct PvkTexture {
    bool live;                  /* mirrors guest memory (if !stale) */
    bool stale;                 /* verify content_hash before reusing */
    bool has_hash;              /* content_hash/content_len valid */
    uint8_t vmid;
    uint32_t tsharp[8];
    uint64_t content_hash;
    uint64_t content_len;
    ProsperoMemWatch watch;     /* perf-max: contents valid while unwritten */
    ProsperoWatchFast fast;     /* lock-free fast-path under dirty_rounds */
    ProsperoMemWatch key_watch; /* and the DCC keys of a compressed image */
    uint64_t used_by;           /* work serial that last bound it */
    uint64_t uploaded_serial;   /* work serial that uploaded it (for abort) */
    uint64_t from;              /* the PvkResBuf contents it was made of */
    uint64_t range_base, range_len;
    uint64_t meta_base, meta_len;
    ProsperoMapStamp phys_stamp;
    uint64_t phys_lo, phys_len; /* contiguous physical range for O(1) pending check */
    bool has_range;
    bool guest;                 /* the host GPU writes there: it loads it, too */
    bool rt_array;              /* 2D_ARRAY whose slices come from g_rt_cache */
    PvkRtArrayState *rt_arr;    /* allocated on demand for 2D_ARRAY RT atlases */
    PvkImage image;
} PvkTexture;

typedef struct PvkModule {
    uint64_t hash;
    uint64_t used;
    uint32_t words;
    VkShaderModule mod;
    bool full_subgroups;        /* RdnaSpirvModule has it too */
} PvkModule;

typedef struct PvkDevice {
    bool probed;
    bool ready;
    GModule *lib;

    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkCreateInstance create_instance;
    PFN_vkEnumeratePhysicalDevices enumerate_devices;
    PFN_vkEnumerateDeviceExtensionProperties get_extensions;
    bool has_barycentric;
    bool has_subgroup32;        /* compute: RDNA_HOST_SUBGROUP32 */
    bool has_priority;          /* of device memory */
    PFN_vkGetPhysicalDeviceMemoryProperties2 get_memory_budget; /* or NULL */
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
    PFN_vkCreateSemaphore create_semaphore;
    PFN_vkWaitSemaphores wait_semaphores;
    PfnProsperoVkSemaphoreValue semaphore_value;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBindDescriptorSets cmd_bind_sets;
    PFN_vkCmdBindIndexBuffer cmd_bind_index;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkCmdDispatchIndirect cmd_dispatch_indirect;
    PFN_vkCmdUpdateBuffer cmd_update_buffer;
    PfnProsperoVkFaultInfo fault_info;          /* NULL: no such report */
    PfnProsperoVkSetCheckpoint set_checkpoint;
    PfnProsperoVkCheckpoints get_checkpoints;
    PFN_vkCmdPushConstants cmd_push_constants;
    PFN_vkCmdBeginRenderPass cmd_begin_pass;
    PFN_vkCmdEndRenderPass cmd_end_pass;
    PFN_vkCmdSetViewport cmd_set_viewport;
    PFN_vkCmdSetScissor cmd_set_scissor;
    PFN_vkCmdDrawIndexed cmd_draw_indexed;
    PFN_vkCmdDraw cmd_draw;
    PFN_vkCmdDrawIndirect cmd_draw_indirect;
    PFN_vkCmdDrawIndexedIndirect cmd_draw_indexed_indirect;
    PFN_vkCmdDrawIndirectCount cmd_draw_indirect_count;
    PFN_vkCmdDrawIndexedIndirectCount cmd_draw_indexed_indirect_count;
    bool has_draw_indirect_count;
    bool has_draw_params;       /* Vulkan 1.1 shaderDrawParameters */
    bool has_list_restart;      /* VK_EXT_primitive_topology_list_restart */
    bool has_8bit_storage;      /* Vulkan 1.2 storageBuffer8BitAccess */
    PFN_vkCmdPipelineBarrier cmd_barrier;
    PFN_vkCmdCopyBufferToImage cmd_buffer_to_image;
    PFN_vkCmdCopyImageToBuffer cmd_image_to_buffer;
    PFN_vkCmdBlitImage cmd_blit;
    PFN_vkCmdCopyBuffer cmd_copy_buffer;
    PFN_vkCmdFillBuffer cmd_fill_buffer;
    PFN_vkCreateQueryPool create_query_pool;
    PFN_vkCmdResetQueryPool cmd_reset_query;
    PFN_vkCmdBeginQuery cmd_begin_query;
    PFN_vkCmdEndQuery cmd_end_query;
    PFN_vkCmdWriteTimestamp cmd_timestamp;
    PFN_vkGetQueryPoolResults get_query_results;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;
    PFN_vkCreatePipelineCache create_pipeline_cache;
    PFN_vkGetPipelineCacheData get_pipeline_cache_data;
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
    bool has_messages;          /* VK_EXT_debug_utils */
    bool has_host_memory;       /* VK_EXT_external_memory_host */
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    bool has_timeline;                  /* the device is Vulkan 1.2 */
    VkSemaphore timeline;               /* signalled by every submission */
    /*
     * A queue that only copies, beside the one that draws, where the host GPU
     * has one. Its submissions have values of the same count, and signal
     * `copied` instead. Without it copy_queue is 0.
     */
    VkQueue copy_queue;
    uint32_t copy_family;
    bool copy_compute;          /* the copy queue runs shaders, too */
    VkSemaphore copied;
    uint64_t submit_value;              /* what the last one signals */
    VkPipelineCache pipeline_cache;
    uint32_t vendor_id, device_id;      /* what a cache on disk must name */
    uint8_t cache_uuid[16];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipeline_layout;   /* two identical sets */
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet sets[2];            /* 0: VS or CS, 1: PS */
    VkQueryPool query;
    uint32_t nqueries;                  /* used by the ring's command buffer */

    PvkBuffer arena;                    /* host visible, per submission */
    PvkBuffer dev_arena;                /* device-local mirror, unmapped */
    VkBuffer bind_buf;                  /* descriptors point here if set */
    VkDeviceSize arena_used;
    uint64_t serial;

    PvkTexture textures[PVK_MAX_TEXTURES];
    uint32_t texture_key[PVK_MAX_TEXTURES];     /* tsharp[0] of each */
    uint32_t textures_top;      /* none is used from here on */
    uint64_t texture_bytes;     /* host memory of all */
    uint64_t device_bytes;      /* the same of all images and buffers */
    PvkImage null_texture[RDNA_VIEW_3D + 1u];   /* by RdnaSpirvView */
    struct {
        uint32_t s[4];
        bool integer;
        VkSampler sampler;
    } samplers[PVK_MAX_SAMPLERS];
    uint32_t nsamplers;
    uint16_t sampler_ht[PVK_SAMPLER_HASH];
    bool sampler_ht_ready;
    VkSampler point_sampler;
    PvkModule modules[PVK_MAX_MODULES];
    uint32_t nmodules;
    uint64_t module_clock;
} PvkDevice;

extern PvkDevice g_pvk;

/* perf-max: a compute buffer kept in VRAM (gpu_vulkan.c). */
typedef struct PvkResBuf PvkResBuf;

/* perf-max: a stored image kept on the host GPU (gpu_vulkan.c). */
typedef struct PvkStoreImage PvkStoreImage;

/* A raw or converted vertex buffer kept on the host GPU (gpu_vulkan.c). */
typedef struct PvkVtxCopy PvkVtxCopy;
#define PVK_STORE_IMAGES 48u    /* RE3 writes 27 in menus; keep within 8 GiB VRAM */
#define PVK_STORE_RUNS   32u    /* guest-physical runs behind one of them */

/* Resources of one shader stage, from translation to descriptor set. */
typedef struct PvkStageBuffer {
    uint64_t base;
    uint64_t span;              /* guest bytes the resource covers */
    uint32_t size_word;         /* value for the uniform block */
    VkDeviceSize bytes;         /* host buffer size */
    VkDeviceSize offset;        /* in the arena */
    RdnaFormat fmt;             /* typed */
    ProsperoImage img;          /* image */
    uint32_t layers;            /* image: of its base level; 0: level 0, 2D */
    uint32_t stride;
    uint8_t dst_sel[4];
    bool packed;                /* image: RDNA_SPIRV_IMAGE_PACKED records */
    bool cleared;               /* zeroed on the host GPU, nothing to copy up */
    uint8_t *shadow;            /* guest bytes before a written dispatch */
    GArray *pages;              /* `pages` buffer: the page numbers, borrowed */
    struct PvkPageCopy *kept;   /* pages, of a draw: bound from there */
    PvkResBuf *res; /* perf-max: bound from VRAM, not from the arena */
    PvkStoreImage *store;       /* image: resident, the records go there */
    bool put;                   /* on its way to memory by the host GPU alone */
    bool direct;                /* store: bound itself, without records */
    PvkVtxCopy *vtx;            /* of a draw: bound from there, not the arena */
} PvkStageBuffer;

typedef struct PvkStageImage {
    ProsperoImage img;
    bool guard_nonpositive;
    bool uploaded;              /* cached: takes no arena space */
    uint64_t slices_new;        /* of a cached array: written since, or 0 */
    RdnaSpirvView kind;
    uint32_t slices;
    uint32_t tsharp[8];
    uint64_t start, span;
    VkSampler sampler;
    VkImageView view;
    VkImageView own_view;       /* perf-max: resident-target view to destroy */
    VkImageView cached_view;    /* O(1) view from preload g_tex_hint hit */
    uint32_t cached_gen;        /* g_tex_inval_gen when cached_view was set */
    uint64_t cached_pa, cached_len; /* contiguous PA for batch_reads_pending */
    uint32_t rt_array_gen;      /* g_rt_slot_gen when rt_array_hit was checked */
    bool rt_array_hit;
} PvkStageImage;

/* What a program was found to load from: gpu_vulkan.c learned_of() */
typedef struct PvkLearned PvkLearned;
/* The textures that the pixels of one mesh chose: picks_of() */
typedef struct PvkPicks PvkPicks;

typedef struct PvkStage {
    RdnaSpirvModule spv;
    struct PvkSpvCacheEntry *spv_owner; /* pins spv.words until release */
    uint64_t spv_hash;
    VkShaderModule spv_mod;
    uint64_t pgm_addr;          /* guest address of the program */
    uint32_t user[RDNA_SPIRV_MAX_USER];
    uint32_t values[RDNA_SPIRV_MAX_NODES];
    uint64_t node_addr[RDNA_SPIRV_MAX_NODES];
    uint32_t waited;            /* of spv.data_loads, those the CPU waited for */
    PvkStageBuffer buf[RDNA_SPIRV_MAX_BUFFERS];
    PvkStageImage image[RDNA_SPIRV_MAX_IMAGES];
    VkDeviceSize status_offset;
    PvkLearned *learned;        /* with spv.uses_pages */
    PvkPicks *picks;            /* the same */
    uint64_t pick_key;          /* what is drawn, 0 if that is not known */
    const char *pages_why;      /* why the pages cannot be used */
    uint32_t cs_dim[3];         /* CS: dispatch group counts (0 for draws/indirect) */
    uint32_t cs_local[3];       /* CS: workgroup size */
} PvkStage;

/*
 * With spv.uses_pages, after the stage has run and before anything it wrote
 * counts. NULL: it had all that it needed. pvk_pages_missed: more is known
 * now, try again. Otherwise it is one for the interpreter, unless
 * pvk_learned_retry() finds that starting over may help.
 */
extern const char pvk_pages_missed[];
extern const char pvk_arena_short[];
const char *pvk_learned_check(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s);
bool pvk_learned_retry(const PvkStage *s, const char *why);
void pvk_learned_done(const PvkStage *s);
/*
 * It has had all it needed so many times in a row that asking first is a
 * waste. After submitting such a draw, pvk_learned_later() has its status
 * looked at when the host GPU is done with it, and pvk_learned_missed says
 * that one did miss something: see pvk_draw_sure().
 */
extern bool pvk_learned_missed;
bool pvk_learned_trusted(const PvkStage *s);
bool pvk_learned_sure(const PvkStage *s);
void pvk_learned_later(const PvkStage *s);

bool pvk_ensure_init(void);
VkCommandBuffer pvk_begin(void);
bool pvk_submit_wait(void);
/*
 * Open command buffer batching & render-pass coalescing (Wave 2).
 */
VkCommandBuffer pvk_batch_begin(void);
bool pvk_batch_is_open(void);
/* Can no other draw of this batch count its samples? */
bool pvk_batch_zpass_full(void);
/* An operation of the open batch leaves results that only the host GPU has. */
void pvk_batch_leaves(void);
/*
 * Would binding `s`, preloaded, read such results from guest memory? What
 * stores them first is submitted beside the open batch, so before them: submit
 * the batch, then bind.
 */
bool pvk_batch_reads_left(ProsperoGpuCp *cp, uint8_t vmid, const PvkStage *s);
bool pvk_batch_pass_open(void);
bool pvk_batch_pass_matches(VkFramebuffer fb, uint32_t pass_idx);
void pvk_batch_pass_opened(VkFramebuffer fb, uint32_t pass_idx);
void pvk_batch_end_pass(void);
void pvk_batch_bind_gfx_state(VkCommandBuffer cmd, VkPipeline pipe,
                              const VkViewport *vp, const VkRect2D *sc);
void pvk_batch_mark_host_writes(void);
bool pvk_batch_op_done(ProsperoGpuCp *zpass_cp, bool force_flush);
bool pvk_batch_flush(void);
void pvk_op_begin(void);
uint64_t pvk_batch_value(void);
bool pvk_batch_consume_compute(void);
void pvk_batch_need_ms(void);
/*
 * perf-max: submit without waiting. Work that follows on the queue is ordered
 * behind it; pvk_submit_wait() and pvk_drain() complete it. zpass_cp gets the
 * samples of the submission's occlusion query when it is retired.
 */
bool pvk_submit_defer(ProsperoGpuCp *zpass_cp);
/* Wait for deferred submissions. Before destroying what they may use. */
bool pvk_drain(void);

/*
 * What the commands after this do, for the report when the host GPU is lost
 * in them: the address of a guest program with its VMID in the top byte, or
 * one of these.
 */
enum {
    PVK_AT_DETILE = 1, PVK_AT_TILE, PVK_AT_TOP_BIT, PVK_AT_MS_DRAW,
    PVK_AT_MS_COPY, PVK_AT_GUEST_TILE, PVK_AT_GUEST_MERGE, PVK_AT_GUEST_PACK,
    PVK_AT_RECORDS, PVK_AT_GUEST_KEEP, PVK_AT_GUEST_TEXELS,
};
/* What pvk_lost() tells of the last writes into guest memory. */
void pvk_note_write(uint64_t value, VkBuffer from, VkBuffer to, uint64_t at,
                    uint64_t bytes);
void pvk_checkpoint(VkCommandBuffer cmd, uint64_t what);
/* The host GPU failed: say all that is known of it and use it no more. */
void pvk_lost(const char *what);
/* Destroy a view once no deferred submission can use it. */
void pvk_view_retire(VkImageView view);
/* Stage & access masks for scoped pipeline barriers. */
#define PVK_STAGE_TOP           0x0001u
#define PVK_STAGE_DRAW_INDIRECT 0x0002u
#define PVK_STAGE_VERTEX_INPUT  0x0004u
#define PVK_STAGE_VERTEX        0x0008u
#define PVK_STAGE_GEOMETRY      0x0040u
#define PVK_STAGE_FRAGMENT      0x0080u
#define PVK_STAGE_EARLY_Z       0x0100u
#define PVK_STAGE_LATE_Z        0x0200u
#define PVK_STAGE_COLOR_OUT     0x0400u
#define PVK_STAGE_COMPUTE       0x0800u
#define PVK_STAGE_TRANSFER      0x1000u
#define PVK_STAGE_BOTTOM        0x2000u
#define PVK_STAGE_HOST          0x4000u
#define PVK_STAGE_ALL_GFX       0x8000u
#define PVK_STAGE_ALL           0x10000u

#define PVK_ACCESS_INDIRECT_READ 0x0001u
#define PVK_ACCESS_INDEX_READ    0x0002u
#define PVK_ACCESS_UNIFORM_READ  0x0008u
#define PVK_ACCESS_SHADER_READ   0x0020u
#define PVK_ACCESS_SHADER_WRITE  0x0040u
#define PVK_ACCESS_COLOR_READ    0x0080u
#define PVK_ACCESS_COLOR_WRITE   0x0100u
#define PVK_ACCESS_DEPTH_READ    0x0200u
#define PVK_ACCESS_DEPTH_WRITE   0x0400u
#define PVK_ACCESS_TRANSFER_READ 0x0800u
#define PVK_ACCESS_TRANSFER_WRITE 0x1000u
#define PVK_ACCESS_HOST_READ     0x2000u
#define PVK_ACCESS_HOST_WRITE    0x4000u
#define PVK_ACCESS_MEM_READ      0x8000u
#define PVK_ACCESS_MEM_WRITE     0x10000u

void pvk_full_barrier(VkCommandBuffer cmd);
void pvk_barrier(VkCommandBuffer cmd, uint32_t src_stage, uint32_t dst_stage,
                 uint32_t src_access, uint32_t dst_access);
void pvk_barrier_transfer_to_gfx(VkCommandBuffer cmd);
void pvk_barrier_transfer_to_compute(VkCommandBuffer cmd);
void pvk_barrier_transfer_to_transfer(VkCommandBuffer cmd);
void pvk_barrier_compute_to_compute(VkCommandBuffer cmd);
void pvk_barrier_compute_to_transfer(VkCommandBuffer cmd);
void pvk_barrier_att_to_read(VkCommandBuffer cmd);
void pvk_barrier_gpu_only(VkCommandBuffer cmd);
void pvk_barrier_host_read(VkCommandBuffer cmd);
bool pvk_arena_reserve(VkDeviceSize bytes);
bool pvk_arena_ring_on(void);
bool pvk_arena_refused(void);
void pvk_arena_refused_clear(void);
VkDeviceSize pvk_arena_limit(void);
void pvk_abort_cmd(VkDeviceSize arena_from);
/* At least `bytes` of host GPU memory in *b, whose contents may be lost. */
bool pvk_device_buffer(PvkBuffer *b, VkDeviceSize bytes);
bool pvk_arena_alloc(VkDeviceSize bytes, VkDeviceSize *offset, uint8_t **map);
bool pvk_image_create(PvkImage *image, uint32_t w, uint32_t h, uint32_t levels,
                      int format, uint32_t usage, uint32_t aspect,
                      const uint8_t swizzle[4]);
void pvk_image_destroy(PvkImage *image);
VkImageView pvk_image_view_for(PvkImage *image, const uint8_t swz[4],
                               uint32_t aspect, bool *owned);
/* For the next that needs one of its shape. */
void pvk_image_put(PvkImage *image);
/* Timeline-tagged deferred destruction (reaped as submissions retire). */
void pvk_defer_fb(VkFramebuffer fb);
void pvk_defer_reap(void);
/* Destroy every cached framebuffer (call before any image view dies). */
/* Drop the framebuffers of a view, or with 0 all. */
void pvk_fb_cache_drop(VkImageView view);
/* Move a freshly created image to GENERAL. */
void pvk_image_prepare(VkCommandBuffer cmd, PvkImage *image, uint32_t aspect);
bool pvk_format_has(int format, uint32_t features);
VkShaderModule pvk_module(const RdnaSpirvModule *spv, uint64_t *hash);
bool pvk_module_busy(VkShaderModule mod);
void pvk_pipeline_retire(VkPipeline pipe);
const char *pvk_stage_compile_cached(ProsperoGpuCp *cp, uint8_t vmid,
                                     uint64_t addr,
                                     const RdnaSpirvOptions *opt,
                                     PvkStage *out);

/* NULL on success, else why the work cannot run on the host GPU. */
const char *pvk_stage_resolve(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *stage,
                              const uint32_t *user, uint32_t nuser);
bool pvk_stage_uint_variant(const PvkStage *stage, const char *why,
                            RdnaSpirvOptions *opt);
VkDeviceSize pvk_stage_arena_bytes(const PvkStage *stage);
/* Before the first pvk_stage_preload() of a draw or dispatch. */
void pvk_vtx_unpin(bool draw);
VkDeviceSize pvk_stage_preload(ProsperoGpuCp *cp, uint8_t vmid, PvkStage *s);
const char *pvk_stage_bind(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                           PvkStage *stage, uint32_t set);
void pvk_stage_rebind_buffer(uint32_t set, uint32_t slot,
                             const PvkStageBuffer *like);
void pvk_stage_kept(const PvkStage *s);
bool pvk_stage_needs_writeback(const PvkStage *s);
const char *pvk_stage_check_aliasing(const PvkStage *stage);
bool pvk_stage_writeback(ProsperoGpuCp *cp, uint8_t vmid,
                         const PvkStage *stage);
void pvk_stage_release(PvkStage *stage);
void pvk_stage_reset(PvkStage *stage);
void pvk_textures_invalidate(void);
void pvk_textures_invalidate_range(uint8_t vmid, uint64_t base, uint64_t len);
/*
 * A second command buffer, fence and arena, for storing a pending target
 * while other work is being recorded or its arena is still being read.
 */
bool pvk_side_begin(void);
void pvk_side_end(void);
/*
 * perf-max: resident compute buffers. pending_runs() takes at most
 * PROSPERO_PENDING_BUFFERS entries; sync_runs(n <= 0) stores all.
 */
int pvk_buf_pending_runs(ProsperoPhysRun *out);
/* Those of textures wait as targets do, unless `lazy` ones are meant too. */
bool pvk_buf_store_all(ProsperoGpuCp *cp, bool lazy);
bool pvk_buf_eager_pending(void);
bool pvk_rt_has_tiled(uint8_t vmid, uint64_t base, uint64_t span);
bool pvk_rt_tiled_to(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                     uint64_t base, uint64_t span, VkBuffer to);
bool pvk_buf_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len);
bool pvk_buf_sync_runs(ProsperoGpuCp *cp, const ProsperoPhysRun *run, int n);
/*
 * perf-max: resident stored images, the same way. pending_runs() takes at
 * most PVK_STORE_IMAGES * PVK_STORE_RUNS entries. "Eager" ones are those the
 * lazy write-back rules want in memory before the CPU is told of the end.
 */
int pvk_img_pending_runs(ProsperoPhysRun *out);
bool pvk_img_eager_pending(void);
bool pvk_img_store_all(ProsperoGpuCp *cp);
bool pvk_img_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len);
/*
 * A stored image that becomes a render target, or the other way round, stays
 * on the host GPU. PROSPERO_VK_HAND_OVER=0 sends it through guest memory.
 */
typedef struct PvkImgGift {
    struct PvkStoreImage *from; /* NULL: nothing given */
    VkBuffer buf;               /* its texels, without padding */
    ProsperoSurfPlane plane;    /* what memory holds; now the receiver's */
    uint64_t frame_owner;
} PvkImgGift;

bool pvk_hand_over_enabled(void);
bool pvk_img_give(ProsperoGpuCp *cp, uint8_t vmid,
                  const ProsperoSurfPlane *geo, PvkImgGift *g);
void pvk_img_given(PvkImgGift *g, bool taken);
/*
 * Replace every dword of the pending target that is exactly [base, base +
 * bytes) by its bit 31 plus `add`, on the host GPU. False: nothing was done.
 */
bool pvk_rt_top_bit_add(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                        uint64_t bytes, uint32_t add);
bool pvk_rt_give(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                 const ProsperoSurfPlane *geo, VkBuffer to,
                 ProsperoSurfPlane *plane, bool *newer);
bool pvk_img_sync_runs(ProsperoGpuCp *cp, const ProsperoPhysRun *run, int n);
bool pvk_non_rt_pending_hit(const ProsperoPhysRun *run, int n);
/* Forget them all: guest memory is about to change under the backend. */
void pvk_img_forget(void);
/*
 * perf-max: dispatches submitted without waiting. Each one's write-back runs
 * in submission order, before anything reads or writes the memory it covers
 * (pending_runs() takes at most PVK_CS_JOBS * PVK_CS_RUNS entries) and before
 * the CPU is told of the end. flush() and sync_*() also wait for dispatches
 * that have nothing to copy. PROSPERO_VK_CS_ASYNC=0 waits for every dispatch.
 * Buffers and images on their way to memory, and the guest's signals after
 * them, wait in the same queue.
 */
#define PVK_CS_JOBS 2048u
#define PVK_CS_RUNS 32
bool pvk_cs_pending(void);
int pvk_cs_pending_runs(ProsperoPhysRun *out);
bool pvk_cs_flush(void);
bool pvk_cs_sync_range(uint64_t pa, uint64_t len);
bool pvk_cs_sync_runs(const ProsperoPhysRun *run, int n);
/* The same whatever prospero_gpu_order_only says: true for order, false for
 * settle, after which a CPU may read and write there even beside the ring. */
bool pvk_cs_order_runs(const ProsperoPhysRun *run, int n);
bool pvk_cs_settle_runs(const ProsperoPhysRun *run, int n);
/*
 * A parked target that must be in memory before the next signal: queue its
 * copy (cleared *pending), or false. Finish: at once, as it is about to change.
 */
struct PvkRtSlot;
bool pvk_cs_store_slot(ProsperoGpuCp *cp, struct PvkRtSlot *s, uint8_t vmid,
                       const ProsperoPhysRun *run, int nruns,
                       VkDeviceSize bytes, bool *pending, uint64_t frame_owner,
                       uint64_t base);
void pvk_cs_store_slot_finish(struct PvkRtSlot *s);
bool pvk_cs_slot_queued(const struct PvkRtSlot *s);

/* gpu_vk_draw.c */
const char *pvk_try_draw(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, uint32_t index_count,
                         bool has_index_buf, uint64_t index_addr,
                         const char **skip, bool *writeback_failed);
/* Starts building what took long in earlier runs (PROSPERO_VK_WARM). */
void pvk_draw_warm(void);
VkShaderModule pvk_precompile_cs(const char *dir, const char *name,
                                 uint64_t *hash);
/* Host pipeline of a compute program that has none yet; 0 on failure. */
VkPipeline pvk_compute_pipeline(VkShaderModule mod, uint64_t hash,
                                const RdnaSpirvModule *spv);
/* gpu_vulkan.c; may run on any thread */
VkPipeline pvk_compute_build(VkShaderModule mod, bool full_subgroups,
                             VkPipelineCache cache);
/* GPU thread: does this module need full subgroups of 32? */
bool pvk_module_full(VkShaderModule mod);
bool pvk_draw_flush(ProsperoGpuCp *cp);
/*
 * Before anything uses what draws left: were those that did not ask first
 * right? If not they are drawn again. False if that failed.
 */
bool pvk_draw_sure(ProsperoGpuCp *cp);
/* One draw, by software if it must be. */
bool pvk_draw_again(ProsperoGpuCp *cp, uint8_t vmid, const CpPipelineState *st,
                    uint32_t index_count, bool has_index_buf,
                    uint64_t index_addr);
/* Samples of the submissions made while pvk_redo_count is set. */
extern bool pvk_redo_count;
extern uint64_t pvk_redo_samples;
/* perf-max: the lazy write-back rules (PROSPERO_VK_LAZY_WB, _LAZY_MIN). */
bool pvk_lazy_enabled(void);
uint64_t pvk_lazy_min(void);
/* perf-max: tell the CP which memory is newest on the host GPU. */
void pvk_publish_pending(void);
void pvk_publish_pending_add(const ProsperoPhysRun *runs, int n,
                             bool mark_buffers);
/* perf-max: end rendering; targets may stay in host images (settle()). */
bool pvk_draw_settle(ProsperoGpuCp *cp);
/* perf-max: small targets reach memory before a signal; larger ones when read. */
/*
 * gpu_vk_guest.c: planes stored by the host GPU alone. Each is the image `img`
 * or the rows in `linear`, and the newest there is of its memory. The timeline
 * has the result when they are there; 0: not possible, nothing was done.
 */
#define PVK_GUEST_PLANES 10u
#define PVK_GUEST_RUNS   64
typedef struct PvkGuestPlane {
    ProsperoSurfPlane *plane;
    VkImage img;
    uint32_t aspect;
    VkBuffer linear;
    VkBuffer keep;              /* gets a copy of `linear`, if there is one */
    const PvkImage *ms_depth;   /* multisampled depth image, if any */
    bool ms_z16;
    const ProsperoPhysRun *run;     /* optional pre-translated runs */
    int nruns;
    const ProsperoPhysRun *key_run; /* optional pre-translated DCC key runs */
    int nkey_runs;
} PvkGuestPlane;
uint64_t pvk_guest_store(ProsperoGpuCp *cp, uint8_t vmid,
                         const PvkGuestPlane *planes, uint32_t n);
/*
 * Instead of prospero_surf_plane_fetch(): the bytes stay in memory, for
 * pvk_guest_load() to copy when `cmd` runs. False: fetch it. The command
 * buffer has to be the ring's; pvk_guest_submitted() says that it is on its way.
 */
bool pvk_guest_fetch(ProsperoGpuCp *cp, uint8_t vmid, ProsperoSurfPlane *p,
                     const CpColorTarget *rt);
bool pvk_guest_load(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                    const ProsperoSurfPlane *p, VkBuffer to, VkDeviceSize off);
/* True: it reads guest memory. No signal may be given before `value`. */
bool pvk_guest_submitted(uint64_t value);
void pvk_guest_abort(void);
/* Give up VRAM that only spares loads; true if there was some. */
bool pvk_guest_trim(uint64_t bytes);
/* The ring's command buffer is on its way. */
void pvk_mirror_submitted(void);
bool pvk_side_is_open(void);
/* Is there that much VRAM that nothing has to make room for? */
bool pvk_device_room(uint64_t bytes);
bool pvk_device_room_or_trim(uint64_t bytes);
void pvk_defer_buffer(PvkBuffer *b);
/* Is there such a read in a command buffer that is not on its way? */
bool pvk_guest_unsubmitted(void);
bool pvk_guest_reading(const ProsperoPhysRun *run, int n);
bool pvk_guest_on(void);
void pvk_guest_stop(void);
void pvk_guest_share(void);
bool pvk_guest_wait(void);
/*
 * The same for buffers, `bytes` of the memory in `run`: is all of it shared,
 * and can a store be done in one go? load: copied when `cmd` (the ring's) runs.
 * store: dwords at `now` in `buf` that differ from those at `old` go to memory,
 * but with `keep` not over what is no longer `old` there; then `old` is `now`.
 * Its timeline value, or 0: nothing was done.
 */
bool pvk_guest_buffer_ok(const ProsperoPhysRun *run, int n, uint64_t bytes);
bool pvk_guest_buffer_load(VkCommandBuffer cmd, const ProsperoPhysRun *run,
                           int n, uint64_t bytes, VkBuffer to, VkDeviceSize off);
/*
 * The host GPU stores the marked records of a dispatch to the layers of an
 * image, or (`from` 0) loads all their texels to *linear. 0: it cannot.
 */
uint64_t pvk_guest_texels(const ProsperoPhysRun *run, int n, uint64_t bytes,
                          const ProsperoImage *img, uint32_t layers,
                          uint64_t base, VkBuffer from, VkDeviceSize at,
                          VkBuffer *linear);
/* `bytes` of memory to other memory, after all that was submitted before. */
uint64_t pvk_guest_copy(const ProsperoPhysRun *from, int nfrom,
                        const ProsperoPhysRun *to, int nto, uint64_t bytes);
uint64_t pvk_guest_fill(const ProsperoPhysRun *run, int n, uint32_t value);
uint64_t pvk_guest_label(const ProsperoPhysRun *run, int n,
                         const uint32_t *le, uint32_t bytes, bool flush_now);
void pvk_guest_copy_lbl_flush(void);
bool pvk_guest_copy_lbl_pending(uint64_t value);
bool pvk_guest_label_can_record(const ProsperoPhysRun *run, int n,
                                uint32_t bytes);
bool pvk_guest_label_record(VkCommandBuffer cmd, const ProsperoPhysRun *run,
                            int n, const uint32_t *le, uint32_t bytes);
uint64_t pvk_guest_buffer_store(const ProsperoPhysRun *run, int n,
                                uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                                VkDeviceSize old, bool keep);
uint64_t pvk_guest_buffer_store_raw(const ProsperoPhysRun *run, int n,
                                    uint64_t bytes, VkBuffer buf,
                                    VkDeviceSize off);
/* Batched eager buffer stores + signal label into one guest CB. */
void pvk_guest_batch_begin(void);
bool pvk_guest_batch_pending(void);
uint64_t pvk_guest_batch_flush(void);
bool pvk_guest_batch_add_store(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoPhysRun *run, int n,
                               uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                               VkDeviceSize old, bool keep, PvkResBuf *res);
/* Inline small non-owed direct buffer stores into an open g_batch CB. */
bool pvk_guest_buf_store_inline_ok(const ProsperoPhysRun *run, int n,
                                   uint64_t bytes);
bool pvk_guest_buf_store_record(VkCommandBuffer cmd, uint64_t batch_value,
                                const ProsperoPhysRun *run, int n,
                                uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                                VkDeviceSize old, bool keep);
void pvk_guest_mark_wrote(const ProsperoPhysRun *run, int n);
void pvk_res_buf_batch_done(ProsperoGpuCp *cp, PvkResBuf *s, bool ok,
                            uint32_t expected_epoch);
/*
 * The marked ones of `records` elements of a typed buffer, records of
 * RDNA_SPIRV_STORE_RECORD_DWORDS at `at` in `from`; `offset` in the buffer is
 * where the first one goes, the others follow without gaps. 0: not done.
 */
uint64_t pvk_guest_typed_store(const ProsperoPhysRun *run, int n,
                               uint64_t bytes, const RdnaFormat *f,
                               uint32_t offset, uint32_t records,
                               VkBuffer from, VkDeviceSize at);
/*
 * After it: with prospero_gpu_order_only, or `later`, memory is complete when
 * somebody asks for it or is told so; else now.
 */
bool pvk_guest_stored(ProsperoGpuCp *cp, uint8_t vmid, uint64_t value,
                      const ProsperoPhysRun *run, int nruns, bool later);
/* Submits a command buffer beside the ring: its timeline value, or 0. */
#define PVK_TIME_BESIDE 1024u
/* The same for the i-th of some command buffers, the time of which is taken
 * from pvk_beside_begun() on. */
uint64_t pvk_submit_beside_nth(VkCommandBuffer cmd, uint32_t i);
void pvk_beside_begun(VkCommandBuffer cmd, uint32_t i);
uint64_t pvk_submit_beside(VkCommandBuffer cmd);
/* To the copy queue, after all that was submitted before. 0: the device is
 * lost. */
uint64_t pvk_submit_copy(VkCommandBuffer cmd);
/*
 * Any thread: run `cmd` on the copy queue, after submission `after` and all
 * before it, and wait for it. `fence` is not signalled, and is not afterwards.
 */
bool pvk_can_copy_now(void);
bool pvk_copy_now(VkCommandBuffer cmd, VkFence fence, uint64_t after);
/* What is submitted next to the drawing queue, and all after it, waits for that
 * copy. */
void pvk_copy_before(uint64_t value);
/* The newest copy that is done. */
uint64_t pvk_copied_now(void);
/* As pvk_device_buffer(), for both queues. */
bool pvk_shared_buffer(PvkBuffer *b, VkDeviceSize bytes);
/* May the host GPU still be copying to guest memory beside its drawing? */
bool pvk_guest_copying(void);
bool pvk_timeline_wait(uint64_t value);
uint64_t pvk_timeline_now(void);        /* what is done */
bool pvk_host_buffer(PvkBuffer *b, VkDeviceSize bytes);
/*
 * All of [base, base + bytes) is to hold `value`. If that is exactly one plane
 * of a parked set, its image gets it and memory does when it is read: what was
 * drawn before does not reach memory only to be overwritten.
 */
bool pvk_rt_fill(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                 uint64_t bytes, uint32_t value);
bool pvk_draw_store_eager(ProsperoGpuCp *cp, bool later);
bool pvk_draw_eager_pending(void);
/* The queue: record the copy of a target, then bring it to memory. */
void pvk_draw_slot_copy(VkCommandBuffer cmd, struct PvkRtSlot *s,
                        VkDeviceSize off);
bool pvk_draw_slot_put(ProsperoGpuCp *cp, struct PvkRtSlot *s,
                       const uint8_t *map, bool done);
/* The target whose own copy may stay queued while its memory is asked about. */
extern const struct PvkRtSlot *pvk_slot_checking;
bool pvk_draw_pending_hit(const ProsperoPhysRun *run, int n);
bool pvk_runs_overlap(const ProsperoPhysRun *a, int na,
                      const ProsperoPhysRun *b, int nb);
bool pvk_draw_sync_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len);
int pvk_draw_scanout_image(ProsperoGpuCp *cp, const ProsperoScanoutReq *req,
                           uint32_t *dst);
/* View of a parked colour target holding exactly this image, or 0. */
VkImageView pvk_draw_slot_view(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, bool *owned);
bool pvk_draw_slot_hits(ProsperoGpuCp *cp, uint8_t vmid,
                        const ProsperoImage *img);
/* Direct GPU-to-GPU copy of 2D_ARRAY slices from parked render targets. */
bool pvk_draw_slot_array_any(ProsperoGpuCp *cp, uint8_t vmid,
                             const ProsperoImage *img, uint32_t slices);
uint32_t pvk_draw_slot_gen(void);
bool pvk_draw_slot_slice_copy(ProsperoGpuCp *cp, uint8_t vmid,
                              VkCommandBuffer cmd, VkImage dst_img,
                              uint32_t dst_mip, uint32_t dst_layer,
                              int dst_fmt, const ProsperoImage *img,
                              uint32_t slice_idx, uint64_t *seq_io,
                              bool *copied_out);
/* That lookup failed and the texels are uploaded: log why, once each. */
void pvk_draw_log_slot_miss(const ProsperoImage *img);
/* Does a resolved stage's memory touch the resident render targets? */
bool pvk_draw_stage_touches_resident(const PvkStage *stage);
/* The same of some memory. */
bool pvk_draw_bound(uint8_t vmid, uint64_t va, uint64_t len);
/* View of a resident colour target that a sampled image can read, or 0. */
VkImageView pvk_draw_resident_view(const ProsperoImage *img, bool *matched,
                                   bool *owned);
bool pvk_draw_resident_hits(const ProsperoImage *img);
/* Set while binding a compute stage: sampled resident targets use views. */
extern bool pvk_bind_rt_views;
bool pvk_draw_checkpoint_writeback(ProsperoGpuCp *cp);
/* A device reset: drop the render targets without storing them. */
void pvk_draw_discard(void);

/* A pipeline went into pipeline_cache: it is worth saving to disk. */
void pvk_cache_dirty(void);

/*
 * gpu_vk_detile.c: detiling on the host GPU. A job is possible, then staged
 * (the caller fills `map` with the level's tiled bytes), then recorded
 * outside a render pass; the buffer returned holds the linear rows at
 * out_off.
 */
enum { PVK_DETILE_COPY, PVK_DETILE_UNORM16, PVK_DETILE_RGBA8 };

typedef struct PvkDetileJob {
    const ProsperoSurfWalkInfo *walk;
    uint32_t width, height, bpe;        /* in elements */
    uint32_t src_bytes;
    uint32_t mode;                      /* PVK_DETILE_* */
    uint32_t sel;                       /* ProsperoSurfLevel.sel */
    VkDeviceSize src_off, tab_off, out_off;     /* in the arena */
    VkBuffer from;              /* the tiled bytes are here, not in the arena */
    VkDeviceSize from_off;
    const ProsperoSurfPlane *guest;     /* or in guest memory, of this one */
    ProsperoGpuCp *cp;
    uint8_t vmid;
} PvkDetileJob;

bool pvk_detile_possible(const PvkDetileJob *job);
bool pvk_detile_stage(PvkDetileJob *job, uint8_t **map);
VkBuffer pvk_detile_record(VkCommandBuffer cmd, const PvkDetileJob *job);
/* The same for a whole fetched plane, and what it takes from the arena on top
 * of the linear rows. */
bool pvk_plane_detile_job(const ProsperoSurfPlane *p, bool to_float,
                          ProsperoSurfWalkInfo *walk, PvkDetileJob *job);
VkDeviceSize pvk_plane_detile_bytes(const ProsperoSurfPlane *p);
bool pvk_tile_linear(VkCommandBuffer cmd, const ProsperoSurfPlane *p,
                     VkBuffer lin, VkDeviceSize *tiled_off);
/*
 * gpu_vk_ms.c: the samples of a depth target from and to rows in the host
 * arena at `off`, whose elements hold all samples of a pixel.
 */
/*
 * The drawing queue is about to write to this buffer (gpu_vk_guest.c): after
 * the stores to guest memory that still read it on the other queue.
 */
void pvk_guest_buf_written(VkBuffer buf);
/* The open batch will be submission `new_val`, not `old_val`. */
void pvk_ms_bump_batch_value(uint64_t old_val, uint64_t new_val);
bool pvk_ms_depth_load(VkCommandBuffer cmd, const PvkImage *image,
                       VkRenderPass pass, VkFramebuffer fb, bool z16,
                       VkDeviceSize off);
bool pvk_ms_depth_store(VkCommandBuffer cmd, const PvkImage *image, bool z16,
                        VkDeviceSize off);
bool pvk_ms_depth_store_buf(VkCommandBuffer cmd, const PvkImage *image,
                            bool z16, VkBuffer dst, VkDeviceSize off);
/* A depth image of `samples` samples, else as pvk_image_create(). */
bool pvk_image_create_ms(PvkImage *image, uint32_t w, uint32_t h,
                         uint32_t samples, int format, uint32_t usage,
                         uint32_t aspect);
/* The ring slot whose command buffer is being recorded. */
uint32_t pvk_ring_slot(void);

/* GPU-side indirect draw helpers (gpu_vulkan.c & gpu_vk_draw.c). */
#define PVK_INDIRECT_RUNS 64
typedef struct PvkIndirectCopy {
    bool valid;
    bool cpu_copy;
    uint8_t cpu_inline[64];
    uint8_t *cpu_data;
    VkBuffer res_buf;
    VkDeviceSize res_off;
    ProsperoPhysRun run[PVK_INDIRECT_RUNS];
    int nruns;
    uint64_t bytes;
} PvkIndirectCopy;

bool pvk_draw_args_need_flush(VkDeviceSize bytes);
VkBuffer pvk_draw_args_alloc(VkDeviceSize bytes, VkDeviceSize *off);
bool pvk_draw_count_clamp(VkCommandBuffer cmd, VkDeviceSize count_off,
                          uint32_t max_count);
uint64_t pvk_res_buf_span_at(uint8_t vmid, uint64_t va);
bool pvk_indirect_copy_prepare(ProsperoGpuCp *cp, uint8_t vmid,
                               uint64_t va, uint64_t bytes,
                               PvkIndirectCopy *out);
bool pvk_indirect_copy_record(VkCommandBuffer cmd,
                              const PvkIndirectCopy *c,
                              VkBuffer dst, VkDeviceSize dst_off);
static inline void pvk_indirect_copy_free(PvkIndirectCopy *c)
{
    if (c->cpu_data && c->cpu_data != c->cpu_inline) {
        g_free(c->cpu_data);
    }
    c->cpu_data = NULL;
}
bool pvk_idx_buf_prepare(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         uint64_t bytes, PvkIndirectCopy *copy_out,
                         VkBuffer *cached_buf, VkDeviceSize *cached_off);
bool pvk_idx_buf_record(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                        uint64_t va, uint64_t bytes,
                        const PvkIndirectCopy *copy,
                        VkBuffer *out_buf, VkDeviceSize *out_off);
int pvk_try_draw_indirect(ProsperoGpuCp *cp, uint8_t vmid,
                          const CpPipelineState *st,
                          const ProsperoDrawIndirect *req,
                          const char **why_out, bool *writeback_failed);

#endif
