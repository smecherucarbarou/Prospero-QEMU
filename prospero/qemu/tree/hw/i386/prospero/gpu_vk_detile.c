/*
 * Detiling on the host GPU: sampled textures and depth.
 *
 * The CPU copies a tiled level into the arena as it lies in guest memory; a
 * compute pass gathers its elements into linear rows (shaders/tex_detile.comp),
 * which are then copied to the host image. One shader serves every swizzle
 * mode: it reads the in-tile offsets from the table the CPU path walks with.
 * PROSPERO_VK_DETILE=0 keeps the work on the CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/host-utils.h"
#include "gpu_cp.h"
#include "gpu_vk_internal.h"
#include "shaders/tex_detile.spv.h"

/* The push constants of tex_detile.comp. */
typedef struct DetilePar {
    uint32_t src, tab, dst, src_bytes, width, height, bpe;
    uint32_t tpr, tw_shift, tw_mask, th_shift, th_mask, tb, mode, words, sel;
} DetilePar;

/*
 * What one job sees of the buffer. Every device binds this much
 * (maxStorageBufferRange); the offset is dynamic.
 */
#define DETILE_RANGE (128 * MiB)
/* Smaller levels are cheaper to read on the CPU than to dispatch. */
#define DETILE_MIN_BYTES (16 * KiB)

/*
 * One set per ring slot, written when the slot's command buffer first uses it:
 * the arena does not move while one is being recorded.
 */
static struct {
    VkDevice dev;
    bool failed;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet set[PVK_SLOTS];
    uint64_t written[PVK_SLOTS];        /* g_pvk.serial of that write */
    VkDeviceSize range;                 /* of that write */
    uint32_t logged;
} g_detile;

static bool detile_init(void)
{
    VkShaderModuleCreateInfo mci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(pvk_tex_detile_spv),
        .pCode = pvk_tex_detile_spv,
    };
    VkDescriptorSetLayoutBinding bindings[2];
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_SIZE(bindings),
        .pBindings = bindings,
    };
    VkPushConstantRange range = {
        .stageFlags = 0x20 /* COMPUTE */,
        .size = sizeof(DetilePar),
    };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_detile.set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkDescriptorPoolSize size = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 2 * PVK_SLOTS
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = PVK_SLOTS,
        .poolSizeCount = 1,
        .pPoolSizes = &size,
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
    VkShaderModule mod = 0;
    uint32_t i;

    if (g_detile.dev == g_pvk.dev) {
        return !g_detile.failed;
    }
    memset(&g_detile, 0, sizeof(g_detile));
    g_detile.dev = g_pvk.dev;
    g_detile.failed = true;
    for (i = 0; i < ARRAY_SIZE(bindings); i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
            .descriptorCount = 1,
            .stageFlags = 0x20 /* COMPUTE */,
        };
    }
    if (g_pvk.create_set_layout(g_pvk.dev, &dli, NULL,
                                &g_detile.set_layout) != VK_SUCCESS ||
        g_pvk.create_pipeline_layout(g_pvk.dev, &pli, NULL,
                                     &g_detile.layout) != VK_SUCCESS ||
        g_pvk.create_shader_module(g_pvk.dev, &mci, NULL, &mod) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_detile.pool) != VK_SUCCESS) {
        goto fail;
    }
    for (i = 0; i < PVK_SLOTS; i++) {
        layouts[i] = g_detile.set_layout;
    }
    dsi.descriptorPool = g_detile.pool;
    ci.stage.module = mod;
    ci.layout = g_detile.layout;
    if (g_pvk.allocate_sets(g_pvk.dev, &dsi, g_detile.set) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_detile.pipe) != VK_SUCCESS) {
        goto fail;
    }
    g_detile.failed = false;
    return true;

fail:
    qemu_log_mask(LOG_UNIMP, "prospero-vk: textures are detiled on the CPU\n");
    return false;
}

static uint32_t detile_words(const PvkDetileJob *job)
{
    uint64_t n = (uint64_t)job->width * job->height;

    if (job->mode != PVK_DETILE_COPY) {
        return n;
    }
    return DIV_ROUND_UP(n * job->bpe, 4u);
}

static size_t tab_bytes(const PvkDetileJob *job)
{
    return (size_t)job->walk->tw * job->walk->th * 4u;
}

/* What pvk_detile_stage() takes from the arena, alignment included. */
static VkDeviceSize detile_arena_bytes(const PvkDetileJob *job)
{
    return (VkDeviceSize)ROUND_UP(job->src_bytes, 4u) + tab_bytes(job) +
           (VkDeviceSize)detile_words(job) * 4u + 3u * PVK_ALIGN;
}

bool pvk_detile_possible(const PvkDetileJob *job)
{
    static int enabled = -1;
    uint64_t bytes = (uint64_t)job->width * job->height * job->bpe;

    if (enabled < 0) {
        const char *e = getenv("PROSPERO_VK_DETILE");
        enabled = !(e && e[0] == '0');
    }
    return enabled && job->walk && job->walk->tab &&
           /* For the CPU to have them it would wait for the host GPU. */
           (bytes >= DETILE_MIN_BYTES || job->guest) && bytes <= DETILE_RANGE &&
           job->src_bytes <= DETILE_RANGE && is_power_of_2(job->bpe) &&
           job->bpe <= 16u &&
           (job->mode != PVK_DETILE_UNORM16 || job->bpe == 2u) &&
           (job->mode != PVK_DETILE_RGBA8 || job->bpe <= 4u) &&
           detile_arena_bytes(job) <= DETILE_RANGE && detile_init();
}

bool pvk_detile_stage(PvkDetileJob *job, uint8_t **map)
{
    uint8_t *tab;

    if (!pvk_arena_alloc(ROUND_UP(job->src_bytes, 4u), &job->src_off, map) ||
        !pvk_arena_alloc(tab_bytes(job), &job->tab_off, &tab) ||
        !pvk_arena_alloc((VkDeviceSize)detile_words(job) * 4u, &job->out_off,
                         NULL)) {
        return false;
    }
    memcpy(tab, job->walk->tab, tab_bytes(job));
    return true;
}

VkBuffer pvk_detile_record(VkCommandBuffer cmd, const PvkDetileJob *job)
{
    /* The work stays in device memory where there is some. */
    bool mirrored = g_pvk.dev_arena.buf &&
                    g_pvk.dev_arena.cap >= g_pvk.arena.cap;
    VkBuffer buf = mirrored ? g_pvk.dev_arena.buf : g_pvk.arena.buf;
    VkDeviceSize range = MIN((VkDeviceSize)DETILE_RANGE, g_pvk.arena.cap);
    /* The job's three allocations follow each other, src first. */
    VkDeviceSize base = MIN(job->src_off, g_pvk.arena.cap - range);
    uint32_t dyn[2] = { base, base };
    uint32_t slot = pvk_ring_slot();
    uint32_t words = detile_words(job);
    uint32_t groups = MIN(DIV_ROUND_UP(words, 64u), 32768u);
    DetilePar par = {
        .src = (job->src_off - base) / 4u,
        .tab = (job->tab_off - base) / 4u,
        .dst = (job->out_off - base) / 4u,
        .src_bytes = job->src_bytes,
        .width = job->width,
        .height = job->height,
        .bpe = job->bpe,
        .tpr = job->walk->tpr,
        .tw_shift = job->walk->tw_shift,
        .tw_mask = job->walk->tw_mask,
        .th_shift = job->walk->th_shift,
        .th_mask = job->walk->th_mask,
        .tb = job->walk->tb,
        .mode = job->mode,
        .words = words,
        .sel = job->sel,
    };
    uint32_t bit;
    bool elsewhere = job->from || job->guest;

    if (g_detile.written[slot] != g_pvk.serial || g_detile.range != range) {
        VkDescriptorBufferInfo info = { buf, 0, range };
        VkWriteDescriptorSet w[2];
        uint32_t i;

        for (i = 0; i < 2u; i++) {
            w[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = g_detile.set[slot],
                .dstBinding = i,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                .pBufferInfo = &info,
            };
        }
        g_pvk.update_sets(g_pvk.dev, 2, w, 0, NULL);
        g_detile.written[slot] = g_pvk.serial;
        g_detile.range = range;
    }
    pvk_batch_end_pass();
    if (mirrored) {
        VkBufferCopy up[2] = {
            { job->src_off, job->src_off, ROUND_UP(job->src_bytes, 4u) },
            { job->tab_off, job->tab_off, tab_bytes(job) },
        };

        g_pvk.cmd_copy_buffer(cmd, g_pvk.arena.buf, buf, elsewhere ? 1 : 2,
                              elsewhere ? up + 1 : up);
        if (!elsewhere) {
            pvk_barrier_transfer_to_compute(cmd);
        }
    }
    if (job->from) {
        VkBufferCopy c = { job->from_off, job->src_off,
                           ROUND_UP(job->src_bytes, 4u) };

        pvk_barrier_gpu_only(cmd);      /* after what wrote it */
        g_pvk.cmd_copy_buffer(cmd, job->from, buf, 1, &c);
        pvk_barrier_transfer_to_compute(cmd);
    }
    if (job->guest) {
        pvk_barrier_gpu_only(cmd);
        pvk_guest_load(job->cp, job->vmid, cmd, job->guest, buf, job->src_off);
        pvk_barrier_transfer_to_compute(cmd);
    }
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_detile.pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_detile.layout, 0, 1, &g_detile.set[slot],
                        2, dyn);
    g_pvk.cmd_push_constants(cmd, g_detile.layout, 0x20 /* COMPUTE */, 0,
                             sizeof(par), &par);
    pvk_checkpoint(cmd, PVK_AT_DETILE);
    g_pvk.cmd_dispatch(cmd, groups, DIV_ROUND_UP(words, groups * 64u), 1);
    pvk_barrier_compute_to_transfer(cmd); /* before the copy to the image */

    /* Once per kind of job, for the log and the tests. */
    bit = ctz32(job->bpe) * 3u + job->mode;
    if (!(g_detile.logged & (1u << bit))) {
        g_detile.logged |= 1u << bit;
        qemu_log_mask(LOG_UNIMP, "prospero-vk: detiling on the GPU, %u-byte "
                      "elements, mode %u\n", job->bpe, job->mode);
    }
    return buf;
}
