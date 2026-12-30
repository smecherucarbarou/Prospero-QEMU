/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * perf-max: guest write tracking for the GPU model's caches.
 *
 * A cache that mirrors guest memory (render targets, textures) used to prove
 * itself valid by comparing or hashing the whole range, 33 MB for a 4K
 * target. With tracking it asks which pages were written instead:
 *   - vCPU writes come from the hypervisor's dirty bitmap (WHPX), or from
 *     QEMU's own dirty memory under TCG;
 *   - host writes (GPU model, SDMA, NVMe, USB, SBL...) all go through
 *     address_space_write & co, which mark DIRTY_MEMORY_VGA.
 * Both sources are drained into one "last written" epoch per page, so any
 * number of caches can watch the same page.
 */
#ifndef PROSPERO_GPU_DIRTY_H
#define PROSPERO_GPU_DIRTY_H

#include "exec/hwaddr.h"

/* State of a guest range at one moment. epoch 0: nothing recorded. */
typedef struct ProsperoMemWatch {
    uint64_t map;               /* hash of the physical pages behind it */
    uint64_t epoch;             /* newest write epoch in the range */
} ProsperoMemWatch;

/* Fast-path snapshot for unchanged check under dirty_rounds (gpu_cp.c). */
#define PROSPERO_WATCH_FAST_RUNS 4u

typedef struct ProsperoWatchFast {
    uint64_t round;             /* 0: disabled / must do full check */
    uint64_t floor;
    uint64_t total_len;
    uint64_t xlat[PROSPERO_WATCH_FAST_RUNS];    /* offsets in tracked RAM */
    uint64_t pa[PROSPERO_WATCH_FAST_RUNS];      /* guest physical bases */
    uint64_t rlen[PROSPERO_WATCH_FAST_RUNS];    /* physical run lengths */
    uint32_t vm_gen;
    uint32_t leaves_gen;
    uint32_t ram_map;
    uint8_t nruns;
} ProsperoWatchFast;

/* Up to which signal a piece of work has to see vCPU writes. 0: not known. */
typedef struct ProsperoDirtyRound {
    uint64_t round;
    uint32_t since;             /* the epoch when it was taken up */
} ProsperoDirtyRound;

typedef struct ProsperoDirtyOps ProsperoDirtyOps;

/* NULL: no tracking, caches fall back to comparing contents. */
extern const ProsperoDirtyOps *prospero_dirty_ops;

struct ProsperoDirtyOps {
    /*
     * Drain pending writes to [xlat, xlat + len) of `mr`, seen by the guest
     * at physical address gpa. *newest is raised to the newest write epoch of
     * those pages; *guest is set if a vCPU wrote one since the last drain.
     * With `written`, bit `bit` + n is set for each page n of the range last
     * written after epoch `since`. Returns false when the range cannot be
     * tracked.
     */
    bool (*sync)(MemoryRegion *mr, hwaddr xlat, hwaddr gpa, uint64_t len,
                 uint64_t *newest, bool *guest, uint64_t since,
                 unsigned long *written, uint64_t bit);
    /*
     * The guest signalled the GPU model. A thread that has called use_rounds()
     * sees vCPU writes from before the last signal at the time of its last
     * latch(), perhaps not later ones; the others see all. Any thread may
     * signal; its own signals that thread sees at once.
     */
    void (*signal)(void);
    void (*use_rounds)(void);
    void (*latch)(void);
    /* Go on with the round of other work, and return that of the work so far.
     * Only for a thread that uses rounds. */
    ProsperoDirtyRound (*work)(ProsperoDirtyRound round);
    /* It waited for other work, whose round is good for it from here on. */
    void (*join)(void);
    /*
     * Until exact(false), this thread sees all writes until now: before it
     * stores to guest memory around them. Returns what was set.
     */
    bool (*exact)(bool on);
    /*
     * May a vCPU have written what a queue waited for, at this address, since
     * the last signal? Then that was one.
     */
    bool (*waited)(MemoryRegion *mr, hwaddr xlat, hwaddr gpa);
    /*
     * The host GPU was told to write there. Whoever watches the range sees
     * that, but foreign() does not: it is for who has the same written to a
     * copy of its own.
     */
    bool (*own)(MemoryRegion *mr, hwaddr xlat, uint64_t len);
    /*
     * As sync(), for pages of which a copy was made when now() was since[n]
     * (0: there is none): sets bit n of `stale` for each that anybody but the
     * host GPU has written after that. A copy made from here on has *now.
     */
    bool (*foreign)(MemoryRegion *mr, hwaddr xlat, hwaddr gpa, uint64_t len,
                    const uint32_t *since, unsigned long *stale,
                    uint32_t *now);
    uint32_t (*now)(void);
    /*
     * Optional lock-free fast-path under dirty_rounds for short read-only
     * ranges (shader code). Returns false whenever a full sync() is needed.
     */
    bool (*fast_init)(MemoryRegion *mr, hwaddr xlat, uint64_t len,
                      uint64_t *round, uint64_t *floor);
    bool (*fast_clean)(uint64_t xlat, uint64_t gpa, uint64_t len,
                       uint64_t epoch, uint64_t *round, uint64_t *floor);
    /*
     * Read newest write epoch for [xlat, xlat + len) after a coalesced exact
     * batch has already queried Hyper-V for those pages. Returns false if host
     * dirty bits need draining via full sync().
     */
    bool (*exact_cached)(MemoryRegion *mr, hwaddr xlat, uint64_t len,
                         uint64_t *newest);
};

static inline void prospero_dirty_signal(void)
{
    if (prospero_dirty_ops) {
        prospero_dirty_ops->signal();
    }
}

/* Call once with the machine's RAM, before the guest runs. */
void prospero_dirty_init(MemoryRegion *ram);

#endif
