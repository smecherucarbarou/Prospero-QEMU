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

typedef struct ProsperoDirtyOps {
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
} ProsperoDirtyOps;

/* NULL: no tracking, caches fall back to comparing contents. */
extern const ProsperoDirtyOps *prospero_dirty_ops;

/* Call once with the machine's RAM, before the guest runs. */
void prospero_dirty_init(MemoryRegion *ram);

#endif
