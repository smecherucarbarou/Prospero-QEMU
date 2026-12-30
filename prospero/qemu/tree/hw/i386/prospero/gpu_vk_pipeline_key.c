/*
 * The stable state key of a host pipeline (gpu_vk_pipeline_key.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "gpu_vk_pipeline_key.h"

/* FNV-1a over the little-endian bytes of each word. */
static uint64_t key_words(uint64_t h, const uint32_t *words, size_t n)
{
    size_t i;
    unsigned b;

    for (i = 0; i < n; i++) {
        for (b = 0; b < 32u; b += 8u) {
            h = (h ^ ((words[i] >> b) & 0xffu)) * 1099511628211ULL;
        }
    }
    return h;
}

static uint64_t key_word(uint64_t h, uint32_t word)
{
    return key_words(h, &word, 1);
}

static uint64_t key_long(uint64_t h, uint64_t value)
{
    return key_word(key_word(h, (uint32_t)value), (uint32_t)(value >> 32));
}

uint64_t pvk_pipeline_key(const PvkPipelineState *s)
{
    uint64_t h = 14695981039346656037ULL;

    h = key_word(h, PVK_KEY_VERSION);
    h = key_long(h, s->vs_hash);
    h = key_long(h, s->ps_hash);
    h = key_long(h, s->gs_hash);
    h = key_word(h, s->compute);
    h = key_word(h, s->color_mask);
    h = key_words(h, s->color_format, ARRAY_SIZE(s->color_format));
    h = key_word(h, s->depth_format);
    h = key_word(h, s->topology);
    h = key_word(h, s->cull);
    h = key_word(h, s->front_face);
    h = key_word(h, s->depth_test);
    h = key_word(h, s->depth_write);
    h = key_word(h, s->depth_func);
    h = key_word(h, s->stencil_test);
    h = key_words(h, s->stencil_front, ARRAY_SIZE(s->stencil_front));
    h = key_words(h, s->stencil_back, ARRAY_SIZE(s->stencil_back));
    h = key_word(h, s->ncolor);
    h = key_words(h, &s->blend[0][0], sizeof(s->blend) / sizeof(uint32_t));
    return key_words(h, s->constants, ARRAY_SIZE(s->constants));
}
