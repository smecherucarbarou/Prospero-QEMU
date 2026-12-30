/*
 * The write tracker's rounds (gpu_dirty_core.h) against a model hypervisor:
 * random vCPU writes, signals, waits and questions. A cache that finds its
 * range unwritten must hold all that was written before the last signal.
 *
 * Built and run by scripts/run-unit-tests.py, not by meson.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "../../hw/i386/prospero/gpu_dirty_core.h"

#define PAGES  1000u            /* not a whole number of blocks */
#define GPA    0x100000u        /* pages; the first HOLE of them unmapped */
#define HOLE   70u
#define CACHES 24u
#define LABEL  (PAGES - 1u)

static uint64_t hv_bits[PAGES], asked_pages, questions;
#define QUEUES 3u

static uint32_t version[PAGES], signalled[PAGES];
/* What the work of each queue must see, and all that any has seen. */
static uint32_t announced[QUEUES][PAGES], seen[PAGES];
static uint32_t gen[PAGES], vcpu[PAGES];
static uint64_t asked[PAGES / DIRTY_BLOCK + 1u];
static uint32_t gen_most[PAGES / DIRTY_BLOCK + 1u];
static uint32_t vcpu_most[PAGES / DIRTY_BLOCK + 1u];

static bool hv_ask(void *opaque, uint64_t gpa, uint64_t n, uint64_t *bits)
{
    uint64_t first = (gpa >> 12) - GPA, i;

    questions++;
    asked_pages += n;
    if ((gpa >> 12) < GPA + HOLE || first + n > PAGES) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (hv_bits[first + i]) {
            bits[i / 64] |= 1ull << (i % 64);
            hv_bits[first + i] = 0;
        }
    }
    return true;
}

static void hv_write(uint32_t page)
{
    version[page]++;
    hv_bits[page] = 1;
}

/* The threads that ask ahead, one question at a time each, with other things
 * before and after the hypervisor answers. */
static struct {
    DirtyAhead a;
    uint64_t bits[DIRTY_AHEAD / 64];
    bool begun, answered, ok;
} ahead[DIRTY_HELPERS];
static uint32_t beside;                 /* questions while there was another */

static void ahead_none(void)
{
    unsigned i;

    memset(ahead, 0, sizeof(ahead));
    for (i = 0; i < DIRTY_HELPERS; i++) {
        ahead[i].a.who = i;
    }
}

static void ahead_step(DirtyCore *c, unsigned who)
{
    if (!ahead[who].begun) {
        ahead[who].begun = dirty_core_ahead(c, &ahead[who].a);
        ahead[who].answered = false;
        if (!ahead[who].begun) {
            c->floor = MAX(c->floor, ahead[who].a.round);
        } else {
            beside += ahead[!who].begun;
        }
    } else if (!ahead[who].answered) {
        memset(ahead[who].bits, 0, sizeof(ahead[who].bits));
        ahead[who].ok = hv_ask(NULL, ahead[who].a.gpa,
                               (ahead[who].a.end - ahead[who].a.block) *
                               DIRTY_BLOCK, ahead[who].bits);
        ahead[who].answered = true;
    } else {
        dirty_core_ahead_done(c, &ahead[who].a, ahead[who].bits, ahead[who].ok);
        ahead[who].begun = false;
    }
}

static void ahead_wait(DirtyCore *c, uint32_t first, uint32_t last, bool rounds)
{
    DirtyBusy *busy;

    while ((busy = dirty_core_busy(c, first, last, rounds))) {
        ahead_step(c, busy - c->busy);
    }
}

static uint32_t newest(DirtyCore *c, uint32_t first, uint32_t last, bool rounds)
{
    uint32_t max = 0, by_vcpu = 0, i;
    bool any = false;

    ahead_wait(c, first, last, rounds);
    g_assert_true(dirty_core_vcpu(c, first, last, (uint64_t)(GPA + first) << 12,
                                  c->epoch + 1, rounds, &any));
    if (any) {
        c->epoch++;
    }
    for (i = first; i <= last; i++) {
        max = MAX(max, c->gen[i]);
        by_vcpu = MAX(by_vcpu, c->vcpu[i]);
    }
    g_assert_cmpuint(dirty_core_newest(gen, gen_most, first, last), ==, max);
    g_assert_cmpuint(dirty_core_newest(vcpu, vcpu_most, first, last), ==,
                     by_vcpu);
    return max;
}

static void forget(void)
{
    memset(gen, 0, sizeof(gen));
    memset(vcpu, 0, sizeof(vcpu));
    memset(gen_most, 0, sizeof(gen_most));
    memset(vcpu_most, 0, sizeof(vcpu_most));
    memset(asked, 0, sizeof(asked));
    memset(hv_bits, 0, sizeof(hv_bits));
    memset(announced, 0, sizeof(announced));
    memset(signalled, 0, sizeof(signalled));
    memset(seen, 0, sizeof(seen));
    memset(version, 0, sizeof(version));
}

static uint64_t use[PAGES / DIRTY_BLOCK + 1u];
static DirtyUse uses[DIRTY_USES];

static void run_rounds(bool with_ahead)
{
    static struct {
        uint32_t first, last, epoch, held[PAGES];
        bool valid;
    } cache[CACHES];
    DirtyCore c = {
        .pages = PAGES, .gen = gen, .vcpu = vcpu, .asked = asked,
        .gen_most = gen_most, .vcpu_most = vcpu_most,
        .epoch = 1, .round = 1, .ask = hv_ask,
        .log = with_ahead ? uses : NULL, .use = use,
    };
    GRand *r = g_rand_new_with_seed(471);
    ProsperoDirtyRound queue[QUEUES] = { { 0 } };
    uint32_t step, i, p, q = 0, reused = 0;
    uint64_t by_gpu = 0;

    memset(cache, 0, sizeof(cache));
    ahead_none();
    memset(use, 0, sizeof(use));
    forget();
    for (step = 0; step < 400000; step++) {
        uint32_t what = g_rand_int_range(r, 0, 100), k;

        for (k = with_ahead ? g_rand_int_range(r, 0, 6) : 0; k; k--) {
            ahead_step(&c, g_rand_int_range(r, 0, DIRTY_HELPERS));
        }
        if (what < 12) {
            hv_write(g_rand_int_range(r, HOLE, LABEL));
        } else if (what < 15) {
            /* by a register: counts once the GPU thread takes new work */
            dirty_core_signal(&c);
            memcpy(signalled, version, sizeof(version));
            if (what == 13) {
                hv_write(g_rand_int_range(r, HOLE, LABEL));
            }
            if (what > 12) {
                dirty_core_latch(&c);
                memcpy(announced[q], signalled, sizeof(version));
                memcpy(seen, signalled, sizeof(version));
            }
        } else if (what < 18) {
            /* through memory that a queue waits for */
            hv_write(LABEL);
            if (what == 17) {
                newest(&c, LABEL - 5, LABEL, true);     /* found by another */
            }
            bool any = false;

            ahead_wait(&c, LABEL, LABEL, false);
            g_assert_true(dirty_core_written(&c, LABEL,
                                             (uint64_t)(GPA + LABEL) << 12,
                                             &any));
            dirty_core_signal(&c);
            dirty_core_latch(&c);
            memcpy(signalled, version, sizeof(version));
            memcpy(announced[q], version, sizeof(version));
            memcpy(seen, version, sizeof(version));
        } else if (what == 18) {
            /* the GPU thread turns to another queue, perhaps after a wait */
            queue[q] = c.now;
            q = g_rand_int_range(r, 0, QUEUES);
            c.now = queue[q];
            if (!c.now.round) {
                dirty_core_latch(&c);
                memcpy(announced[q], signalled, sizeof(version));
                memcpy(seen, signalled, sizeof(version));
            } else if (g_rand_int_range(r, 0, 3) == 0) {
                dirty_core_join(&c);
                memcpy(announced[q], seen, sizeof(version));
            }
        } else if (what < 21) {
            /* another thread, which sees all until now */
            p = g_rand_int_range(r, HOLE, PAGES - 40);
            newest(&c, p, p + g_rand_int_range(r, 0, 40), false);
        } else {
            k = g_rand_int_range(r, 0, CACHES);
            if (!cache[k].last) {
                cache[k].first = g_rand_int_range(r, HOLE, PAGES);
                cache[k].last = g_rand_int_range(r, cache[k].first, PAGES);
            }
            by_gpu -= questions;
            p = newest(&c, cache[k].first, cache[k].last, true);
            by_gpu += questions;
            if (cache[k].valid && p == cache[k].epoch) {
                reused++;
                for (i = cache[k].first; i <= cache[k].last; i++) {
                    g_assert_cmpuint(cache[k].held[i], >=, announced[q][i]);
                }
            } else {
                memcpy(cache[k].held, version, sizeof(version));
                cache[k].epoch = p;
                cache[k].valid = true;
            }
        }
    }
    g_assert_cmpuint(reused, >, with_ahead ? 60000 : 100000);
    g_assert_true(!with_ahead || beside > 1000);
    g_test_message("%u reused, %" PRIu64 " questions, %u beside others", reused,
                   by_gpu, beside);
    g_rand_free(r);
}

static void test_rounds(void)
{
    run_rounds(false);
}

static void test_ahead(void)
{
    run_rounds(true);
}

static bool count_ask(void *opaque, uint64_t gpa, uint64_t n, uint64_t *bits)
{
    questions++;
    return true;
}

/*
 * The same things in the same order, frame after frame: nearly all of it is
 * there when it is needed, though each round uses one thing (block 0) again,
 * and each frame leaves one out and has a new one.
 */
static void test_ahead_order(void)
{
    enum { BLOCKS = 200, N = BLOCKS * DIRTY_BLOCK };
    DirtyCore c = {
        .pages = N, .gen = g_new0(uint32_t, N), .vcpu = g_new0(uint32_t, N),
        .asked = g_new0(uint64_t, BLOCKS),
        .gen_most = g_new0(uint32_t, BLOCKS),
        .vcpu_most = g_new0(uint32_t, BLOCKS),
        .epoch = 1, .round = 1, .ask = count_ask, .log = uses,
        .use = g_new0(uint64_t, BLOCKS),
    };
    uint64_t by_gpu = 0, all = 0;
    uint32_t frame, i, k;

    ahead_none();
    for (frame = 0; frame < 50; frame++) {
        for (i = 0; i < 90; i++) {
            uint32_t block = i % 15 == 1 ? 0 : i == frame ? 100 + frame
                             : 1 + i * 7 % 90;

            if (i % 15 == 0) {
                dirty_core_signal(&c);
                dirty_core_latch(&c);
            }
            for (k = 0; k < 9; k++) {
                if (!ahead[0].begun) {
                    ahead[0].begun = dirty_core_ahead(&c, &ahead[0].a);
                } else {
                    memset(ahead[0].bits, 0, sizeof(ahead[0].bits));
                    dirty_core_ahead_done(&c, &ahead[0].a, ahead[0].bits, true);
                    ahead[0].begun = false;
                }
            }
            if (ahead[0].begun) {
                memset(ahead[0].bits, 0, sizeof(ahead[0].bits));
                dirty_core_ahead_done(&c, &ahead[0].a, ahead[0].bits, true);
                ahead[0].begun = false;
            }
            all += frame > 0;
            by_gpu -= frame ? questions : 0;
            bool any = false;

            g_assert_true(dirty_core_vcpu(&c, block * DIRTY_BLOCK,
                                          block * DIRTY_BLOCK + 63,
                                          (uint64_t)block * DIRTY_BLOCK << 12,
                                          2, true, &any));
            by_gpu += frame ? questions : 0;
        }
    }
    g_test_message("%" PRIu64 " of %" PRIu64 " asked itself", by_gpu, all);
    g_assert_cmpuint(by_gpu * 20, <, all);
    g_free(c.gen);
    g_free(c.vcpu);
    g_free(c.asked);
    g_free(c.gen_most);
    g_free(c.vcpu_most);
    g_free(c.use);
}

/* The label of a queue that the GPU model itself signalled is no signal. */
static void test_questions(void)
{
    DirtyCore c = {
        .pages = PAGES, .gen = gen, .vcpu = vcpu, .asked = asked,
        .gen_most = gen_most, .vcpu_most = vcpu_most,
        .epoch = 1, .round = 1, .ask = hv_ask,
    };
    uint64_t before;
    bool any = false;
    uint32_t i;

    forget();
    newest(&c, 128, 900, true);
    before = questions;
    for (i = 0; i < 100; i++) {
        newest(&c, 128 + i, 900 - i, true);
    }
    g_assert_cmpuint(questions, ==, before);
    g_assert_false(dirty_core_written(&c, LABEL, (uint64_t)(GPA + LABEL) << 12,
                                      &any));
    dirty_core_signal(&c);
    newest(&c, 128, 900, true);         /* not for the work in hand */
    g_assert_cmpuint(questions, ==, before + 1);
    dirty_core_latch(&c);
    newest(&c, 128, 900, true);
    g_assert_cmpuint(questions, ==, before + 2);
    /* Work that came before that signal needs nothing newer. */
    c.now = (ProsperoDirtyRound){ 1, 1 };
    newest(&c, 128, 900, true);
    g_assert_cmpuint(questions, ==, before + 2);
    c.floor = c.round = 3;              /* but for what has waited long */
    newest(&c, 128, 900, true);
    newest(&c, 128, 900, true);
    g_assert_cmpuint(questions, ==, before + 3);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/dirty/rounds", test_rounds);
    g_test_add_func("/prospero/dirty/ahead", test_ahead);
    g_test_add_func("/prospero/dirty/ahead-order", test_ahead_order);
    g_test_add_func("/prospero/dirty/questions", test_questions);
    return g_test_run();
}
