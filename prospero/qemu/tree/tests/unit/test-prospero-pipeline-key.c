/*
 * The stable state key of a host pipeline: the same state gives the same key
 * in two processes, and changing any one field gives another.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "../../hw/i386/prospero/gpu_vk_pipeline_key.h"

/* Words of the state that hold fields; only padding may follow. */
#define KEY_WORDS \
    ((offsetof(PvkPipelineState, constants) + \
      sizeof(((PvkPipelineState *)0)->constants)) / sizeof(uint32_t))

static const char *program;

/* A state with every field set, over padding filled with `garbage`. */
static void sample_state(PvkPipelineState *s, uint8_t garbage)
{
    uint32_t *words = (uint32_t *)s;
    uint32_t i;

    memset(s, garbage, sizeof(*s));
    for (i = 0; i < KEY_WORDS; i++) {
        words[i] = i * 0x9e3779b9u + 1u;
    }
}

static void test_processes(void)
{
    g_autofree char *out = NULL;
    const char *argv[] = { program, "print", NULL };
    PvkPipelineState s;
    int status = -1;

    sample_state(&s, 0);
    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT,
                               NULL, NULL, &out, NULL, &status, NULL));
    g_assert_cmpint(status, ==, 0);
    g_assert_cmphex(g_ascii_strtoull(out, NULL, 16), ==, pvk_pipeline_key(&s));
}

static void test_padding(void)
{
    PvkPipelineState a, b;

    sample_state(&a, 0x00);
    sample_state(&b, 0xa5);
    g_assert_cmphex(pvk_pipeline_key(&a), ==, pvk_pipeline_key(&b));
}

static void test_every_field(void)
{
    g_autoptr(GHashTable) keys = g_hash_table_new_full(g_int64_hash,
                                                       g_int64_equal,
                                                       g_free, NULL);
    PvkPipelineState s;
    uint32_t i, bit;
    uint64_t key;

    sample_state(&s, 0);
    key = pvk_pipeline_key(&s);
    g_hash_table_add(keys, g_memdup2(&key, sizeof(key)));
    for (i = 0; i < KEY_WORDS; i++) {
        for (bit = 0; bit < 32u; bit += 31u) {
            sample_state(&s, 0);
            ((uint32_t *)&s)[i] ^= 1u << bit;
            key = pvk_pipeline_key(&s);
            /* another key than the sample's and than every other change */
            g_assert_true(g_hash_table_add(keys,
                                           g_memdup2(&key, sizeof(key))));
        }
    }
    g_assert_cmpuint(g_hash_table_size(keys), ==, 1u + 2u * KEY_WORDS);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "print")) {
        PvkPipelineState s;

        sample_state(&s, 0x5a);
        printf("%016" PRIx64 "\n", pvk_pipeline_key(&s));
        return 0;
    }
    program = argv[0];
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/pipeline-key/processes", test_processes);
    g_test_add_func("/prospero/pipeline-key/padding", test_padding);
    g_test_add_func("/prospero/pipeline-key/every-field", test_every_field);
    return g_test_run();
}
