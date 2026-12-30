/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Which pages vCPUs wrote, asked of the hypervisor no more often than needed.
 *
 * Asking costs 220 us for 32 MiB and 520 us for 64, and RE3 changes between
 * such targets 280 times a frame (run 471). But what a vCPU writes is only
 * promised to the GPU once the vCPU signals it: by a register or doorbell
 * write, or through memory that a queue waits for. Between two signals - a
 * round - a page that was asked about need not be asked about again.
 *
 * Nor need the GPU thread look at each signal: those of the display and of
 * audio, and of work that it has not come to yet, change nothing for what it
 * is doing. It takes up a new round when it takes new work from a queue or
 * a wait has ended (dirty_core_latch()), and each queue keeps its own: work
 * that came earlier needs no more than was written before it came, though a
 * later queue has looked since.
 *
 * Other threads may ask ahead (dirty_core_ahead()), so that the GPU thread
 * finds the answer there: a frame uses memory in the order that the one before
 * did, and what was used is kept in a log. The hypervisor hands
 * each write out once: who needs a range that is being asked about waits for
 * the answer (dirty_core_busy()). What is found that way gets an epoch of its
 * own, later than all that anybody has seen.
 *
 * The order that this relies on: a round's number is read before the
 * hypervisor is asked, and a signal is sent after the writes it announces.
 */
#ifndef PROSPERO_GPU_DIRTY_CORE_H
#define PROSPERO_GPU_DIRTY_CORE_H

#include "qemu/atomic.h"
#include "qemu/host-utils.h"
#include "gpu_dirty.h"

#define DIRTY_BLOCK 64u                 /* pages asked about together */
#define DIRTY_ASK   16384u              /* pages at most in one question */
#define DIRTY_AHEAD 4096u               /* the same when asking ahead */
#define DIRTY_USES  16384u              /* the log: some four frames of RE3 */
#define DIRTY_NEXT  512u                /* uses to ask ahead about */
#define DIRTY_SKIP  16u                 /* uses that may be new or missing */
#define DIRTY_HELPERS 2u                /* questions take no longer beside others */
#define DIRTY_COALESCE_BLOCKS 8u        /* 2 MiB coalescing window on vCPU ask */

/* Memory that was of interest, once for each round */
typedef struct DirtyUse {
    uint64_t gpa, round;
    uint64_t block, end;
} DirtyUse;

/* The blocks a helper is asking about. */
typedef struct DirtyBusy {
    uint64_t block, end;
    uint32_t answers;           /* atomic */
} DirtyBusy;

typedef struct DirtyCore {
    uint64_t pages;
    uint32_t *gen;              /* last write epoch of each page */
    uint32_t *vcpu;             /* the same of vCPU writes alone */
    uint32_t *other;            /* of all but the host GPU's; may be NULL */
    uint32_t *gen_most;         /* the newest gen[] in each block */
    uint32_t *vcpu_most;        /* and the newest vcpu[] */
    uint64_t *asked;            /* of each block: the round it was asked in */
    uint32_t epoch;
    uint64_t round;             /* atomic, never 0 */
    ProsperoDirtyRound now;     /* what the GPU thread's work needs */
    ProsperoDirtyRound newest;  /* the last that was taken up */
    uint64_t floor;             /* whoever asks needs this one at least */
    /* Asking ahead; log is NULL without. */
    DirtyUse *log;              /* DIRTY_USES */
    uint64_t *use;              /* of each block: how many there were with the
                                 * last that begins there, 0: none */
    uint64_t used;              /* uses so far */
    uint64_t next;              /* the one that is expected to come again */
    uint32_t lost;              /* uses since that were not expected */
    DirtyBusy busy[DIRTY_HELPERS];
    /* Fetch and clear the bits of `n` pages at guest-physical `gpa`. */
    bool (*ask)(void *opaque, uint64_t gpa, uint64_t n, uint64_t *bits);
    void *opaque;
} DirtyCore;

static inline void dirty_core_mark(DirtyCore *c, uint64_t page, uint32_t epoch,
                                   bool vcpu)
{
    qatomic_set(&c->gen[page], epoch);
    qatomic_set(&c->gen_most[page / DIRTY_BLOCK], epoch);
    if (c->other) {
        c->other[page] = epoch;
    }
    if (vcpu) {
        qatomic_set(&c->vcpu[page], epoch);
        qatomic_set(&c->vcpu_most[page / DIRTY_BLOCK], epoch);
    }
}

/* The host GPU writes pages [first, last]. */
static inline void dirty_core_own(DirtyCore *c, uint64_t first, uint64_t last)
{
    uint64_t i;

    c->epoch++;
    for (i = first; i <= last; i++) {
        qatomic_set(&c->gen[i], c->epoch);
        qatomic_set(&c->gen_most[i / DIRTY_BLOCK], c->epoch);
    }
}

/*
 * The newest of of[first..last], where most[] has that of each block: a 4K
 * target is 8160 pages, and a frame of RE3 asks about some hundred targets.
 */
static inline uint32_t dirty_core_newest(const uint32_t *of,
                                         const uint32_t *most,
                                         uint64_t first, uint64_t last)
{
    uint32_t newest = 0;
    uint64_t i = first;

    while (i <= last) {
        if (!(i % DIRTY_BLOCK) && last - i >= DIRTY_BLOCK - 1u) {
            newest = MAX(newest, most[i / DIRTY_BLOCK]);
            i += DIRTY_BLOCK;
        } else {
            newest = MAX(newest, of[i]);
            i++;
        }
    }
    return newest;
}

static inline void dirty_core_signal(DirtyCore *c)
{
    qatomic_add_fetch(&c->round, 1);
}

/* From here on all that was written before the last signal is seen. */
static inline void dirty_core_latch(DirtyCore *c)
{
    uint64_t round = qatomic_read(&c->round);

    smp_mb();
    if (round != c->newest.round) {
        c->newest.round = round;
        c->newest.since = c->epoch;
    }
    c->now = c->newest;
}

/* This work goes on after other work: it sees what any before it has seen. */
static inline void dirty_core_join(DirtyCore *c)
{
    if (c->newest.round) {
        c->now = c->newest;
    }
}

/* Ask about pages [first, end); `epoch` is that of the writes found. */
static inline bool dirty_core_ask(DirtyCore *c, uint64_t first, uint64_t end,
                                  uint64_t gpa, uint32_t epoch, bool *any)
{
    uint64_t bits[DIRTY_ASK / 64], i, w;

    for (i = first; i < end; i += DIRTY_ASK) {
        uint64_t n = MIN(end - i, DIRTY_ASK);

        memset(bits, 0, DIV_ROUND_UP(n, 64) * 8);
        if (!c->ask(c->opaque, gpa + ((i - first) << 12), n, bits)) {
            return false;
        }
        for (w = 0; w < DIV_ROUND_UP(n, 64); w++) {
            while (bits[w]) {
                uint64_t page = i + w * 64 + ctz64(bits[w]);

                bits[w] &= bits[w] - 1;
                if (page < end) {
                    dirty_core_mark(c, page, epoch, true);
                    *any = true;
                }
            }
        }
    }
    return true;
}

static inline uint64_t dirty_core_need(DirtyCore *c)
{
    if (!c->now.round) {
        dirty_core_latch(c);
    }
    return MAX(c->now.round, c->floor);
}

/* Does dirty_core_vcpu() for these pages have to wait for another thread? Then
 * for this one's next answer. */
static inline DirtyBusy *dirty_core_busy(DirtyCore *c, uint64_t first,
                                         uint64_t last, bool rounds)
{
    unsigned i;

    for (i = 0; i < DIRTY_HELPERS; i++) {
        uint64_t b = MAX(first / DIRTY_BLOCK, c->busy[i].block);
        uint64_t end = MIN(last / DIRTY_BLOCK + 1, c->busy[i].end);
        uint64_t need;

        if (likely(b >= end)) {
            continue;
        }
        need = rounds ? dirty_core_need(c) : 0;
        for (; rounds && b < end && c->asked[b] >= need; b++) {
        }
        if (b < end) {
            return &c->busy[i];
        }
    }
    return NULL;
}

/* Is a helper other than `who` asking about block `b`? Nobody else may then:
 * what was written is on its way to that one alone. */
static inline bool dirty_core_taken(const DirtyCore *c, unsigned who, uint64_t b)
{
    unsigned i;

    for (i = 0; i < DIRTY_HELPERS; i++) {
        if (i != who && b >= c->busy[i].block && b < c->busy[i].end) {
            return true;
        }
    }
    return false;
}

/* The GPU thread uses blocks [block, end), the first of which is at `gpa`. */
static inline void dirty_core_use(DirtyCore *c, uint64_t block, uint64_t end,
                                  uint64_t gpa, uint64_t round)
{
    uint64_t last = c->use[block], i;
    const DirtyUse *u;

    if (last && c->used - last < DIRTY_USES) {
        u = &c->log[(last - 1) % DIRTY_USES];
        if (u->round >= round && u->end >= end) {
            return;
        }
    } else {
        last = 0;
    }
    for (i = c->next; i < MIN(c->next + DIRTY_SKIP, c->used); i++) {
        if (c->log[i % DIRTY_USES].block == block) {
            last = i + 1;
            break;
        }
    }
    if (last > c->next && last <= c->next + DIRTY_SKIP) {
        c->next = last;
        c->lost = 0;
    } else if (last && ++c->lost > 1) {         /* one may just be new */
        c->next = last;
        c->lost = 0;
    }
    c->log[c->used % DIRTY_USES] = (DirtyUse) { gpa, round, block, end };
    c->use[block] = ++c->used;
}

typedef struct DirtyAhead {
    uint64_t pos, round;        /* the next use to look at */
    uint64_t block, end, gpa;   /* the question */
    unsigned who;               /* of DIRTY_HELPERS */
} DirtyAhead;

/*
 * The next blocks to ask about. The caller asks the hypervisor for them without
 * the lock and then calls dirty_core_ahead_done(). False: there are none for
 * now, and a->round is the round that this holds for.
 */
static inline bool dirty_core_ahead(DirtyCore *c, DirtyAhead *a)
{
    uint64_t round = qatomic_read(&c->round);

    smp_mb();
    if (a->round != round || a->pos < c->next ||
        a->pos > c->next + DIRTY_NEXT) {
        a->round = round;
        a->pos = c->next;
    }
    for (; a->pos < MIN(c->used, c->next + DIRTY_NEXT); a->pos++) {
        const DirtyUse *u = &c->log[a->pos % DIRTY_USES];
        uint64_t end = MIN(u->end, c->pages / DIRTY_BLOCK);     /* whole ones */
        uint64_t b = u->block;

        while (b < end && (c->asked[b] >= round ||
                           dirty_core_taken(c, a->who, b))) {
            b++;
        }
        if (b >= end) {
            continue;
        }
        a->block = c->busy[a->who].block = b;
        a->gpa = u->gpa + ((b - u->block) * DIRTY_BLOCK << 12);
        while (b < end && c->asked[b] < round &&
               !dirty_core_taken(c, a->who, b) &&
               b - a->block < DIRTY_AHEAD / DIRTY_BLOCK) {
            b++;
        }
        a->end = c->busy[a->who].end = b;
        return true;
    }
    return false;
}

static inline void dirty_core_ahead_done(DirtyCore *c, DirtyAhead *a,
                                         uint64_t *bits, bool ok)
{
    bool any = false;
    uint64_t b;

    c->busy[a->who].block = c->busy[a->who].end = 0;
    qatomic_inc(&c->busy[a->who].answers);
    a->pos += !ok;                              /* no use trying again */
    for (b = a->block; ok && b < a->end; b++) {
        uint64_t *w = &bits[b - a->block];      /* DIRTY_BLOCK bits */

        while (*w) {
            dirty_core_mark(c, b * DIRTY_BLOCK + ctz64(*w), c->epoch + 1, true);
            *w &= *w - 1;
            any = true;
        }
        qatomic_store_release(&c->asked[b], MAX(c->asked[b], a->round));
    }
    c->epoch += any;
}

/*
 * Bring gen[] up to date with vCPU writes to pages [first, last], the first
 * of which is at `gpa`. With `rounds`, all that was written before the last
 * signal; else all until now.
 */
static inline bool dirty_core_vcpu(DirtyCore *c, uint64_t first, uint64_t last,
                                   uint64_t gpa, uint32_t epoch, bool rounds,
                                   bool *any)
{
    uint64_t b, end = last / DIRTY_BLOCK + 1;
    uint64_t round, need, whole_blocks = c->pages / DIRTY_BLOCK;

    if (!rounds) {
        return dirty_core_ask(c, first, last + 1, gpa, epoch, any);
    }
    need = dirty_core_need(c);
    round = qatomic_read(&c->round);
    smp_mb();
    if (c->log) {
        b = first / DIRTY_BLOCK;
        dirty_core_use(c, b, end, gpa + ((b * DIRTY_BLOCK - first) << 12),
                       need);
    }
    for (b = first / DIRTY_BLOCK; b < end; b++) {
        uint64_t from = b, lo, hi;

        if (c->asked[b] >= need) {
            continue;
        }
        while (b < end && c->asked[b] < need) {
            b++;
        }
        /* Coalesce small unasked runs up to DIRTY_COALESCE_BLOCKS (2 MiB)
         * across contiguous unasked, non-busy neighbour blocks to cut
         * per-syscall WHvQueryGpaRangeDirtyBitmap overhead. */
        if (b - from < DIRTY_COALESCE_BLOCKS && b <= whole_blocks) {
            uint64_t w_lo = from & ~(uint64_t)(DIRTY_COALESCE_BLOCKS - 1u);
            uint64_t w_hi = MIN(w_lo + DIRTY_COALESCE_BLOCKS, whole_blocks);
            uint64_t wf = from, wb = b;

            while (wf > w_lo && c->asked[wf - 1] < need &&
                   !dirty_core_taken(c, DIRTY_HELPERS, wf - 1)) {
                wf--;
            }
            while (wb < w_hi && c->asked[wb] < need &&
                   !dirty_core_taken(c, DIRTY_HELPERS, wb)) {
                wb++;
            }
            if (wf < from || wb > b) {
                uint64_t clo = wf * DIRTY_BLOCK;
                uint64_t chi = wb * DIRTY_BLOCK;

                if ((clo >= first || gpa >= (first - clo) << 12) &&
                    dirty_core_ask(c, clo, chi, gpa + ((clo - first) << 12),
                                   epoch, any)) {
                    for (uint64_t k = wf; k < wb; k++) {
                        qatomic_store_release(&c->asked[k], round);
                    }
                    b = MAX(b, wb);
                    continue;
                }
            }
        }
        lo = from * DIRTY_BLOCK;
        hi = MIN(b * DIRTY_BLOCK, c->pages);
        /* The neighbours are guest RAM too, but perhaps not mapped there. */
        if ((lo >= first || gpa >= (first - lo) << 12) &&
            dirty_core_ask(c, lo, hi, gpa + ((lo - first) << 12), epoch,
                           any)) {
            for (; from < b; from++) {
                qatomic_store_release(&c->asked[from], round);
            }
        } else if (!dirty_core_ask(c, MAX(lo, first), MIN(hi, last + 1),
                                   gpa + ((MAX(lo, first) - first) << 12),
                                   epoch, any)) {
            return false;
        }
    }
    return true;
}

/* Did a vCPU write to `page` since this round began, or perhaps before? */
static inline bool dirty_core_written(DirtyCore *c, uint64_t page, uint64_t gpa,
                                      bool *any)
{
    bool ok;

    if (!c->now.round) {
        dirty_core_latch(c);
    }
    ok = dirty_core_ask(c, page, page + 1, gpa, c->epoch + 1, any);
    if (*any) {
        c->epoch++;
    }
    return !ok || c->vcpu[page] > c->now.since;
}

#endif
