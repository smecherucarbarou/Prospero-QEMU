/*
 * The stable state key of a host pipeline.
 *
 * A hash over the fields that define the pipeline, serialized one by one: the
 * same state has the same key in every process and every build. Nothing in it
 * is a pointer, a handle, a table index or struct padding.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_VK_PIPELINE_KEY_H
#define PROSPERO_GPU_VK_PIPELINE_KEY_H

/*
 * Goes into the header of every file that holds keys: change it together with
 * the fields or their order, and files of another version are ignored.
 */
#define PVK_KEY_VERSION 1u

/*
 * Every member is a uint64_t or a uint32_t, the former first: the unit test
 * changes each word up to the end of `constants` and expects another key.
 */
typedef struct PvkPipelineState {
    /*
     * Hashes of the SPIR-V words (a compute pipeline: vs_hash). The words are
     * the translator's output, so they also stand for its version and for
     * the options it specialized the program with.
     */
    uint64_t vs_hash, ps_hash, gs_hash;
    uint32_t compute;
    /* The render pass */
    uint32_t color_mask, color_format[8], depth_format;
    /* Primitive assembly and rasterization */
    uint32_t topology, cull, front_face;
    /* Depth and stencil: the seven members of VkStencilOpState */
    uint32_t depth_test, depth_write, depth_func, stencil_test;
    uint32_t stencil_front[7], stencil_back[7];
    /* Blending: the eight members of VkPipelineColorBlendAttachmentState */
    uint32_t ncolor;
    uint32_t blend[8][8];
    uint32_t constants[4];      /* the blend constants' bits */
} PvkPipelineState;

uint64_t pvk_pipeline_key(const PvkPipelineState *state);

#endif
