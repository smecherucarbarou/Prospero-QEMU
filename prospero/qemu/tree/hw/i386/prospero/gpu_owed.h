/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Pages of guest RAM that the host GPU owes: their newest contents are in its
 * own memory (the mirror of gpu_vk_guest.c), and nobody has asked for them.
 *
 * RE3 stores 310 MB a frame that its CPU never reads, and PCIe 3.0 x8 moves
 * 6.6 GB a second (run 517: 176 ms a frame with these stores, 136 without).
 *
 * vCPUs cannot reach such a page: the hypervisor has no mapping for it, and
 * an access comes to prospero_ram_trap(). The host's own accesses pass
 * prospero_ram_use(). Either has the piece of the page copied to RAM and given
 * back first. A piece that was asked for is not owed again for a while.
 *
 * How no write to a page gets lost while it is taken away:
 * - By a vCPU: RAM is copied, the hypervisor asked, the page unmapped and RAM
 *   compared with the copy. What came before the question is marked as
 *   written, what came after it differs.
 * - By the host: the piece is armed at first, and any use from then on disarms
 *   it. Once all RCU critical sections of before are over, whoever did not see
 *   that it is armed has finished. Pointers that are kept for longer are known
 *   to prospero_ram_held().
 *
 * One thread at a time records commands for the host GPU, the "recorder". Only
 * it takes pages. While its commands wait to be submitted, the pieces that
 * they write are open: there are those of the batch of stores, and those of
 * the command buffer that is being recorded beside it.
 */
#ifndef PROSPERO_GPU_OWED_H
#define PROSPERO_GPU_OWED_H

#include "exec/hwaddr.h"
#include "system/memory.h"

#define OWED_PIECE  (2u * MiB)
#define OWED_PAGE   4096u
#define OWED_PAGES  (OWED_PIECE / OWED_PAGE)
#define OWED_OPEN   UINT64_MAX

/* Where the host GPU has a piece. */
typedef struct ProsperoOwedCopy {
    uint64_t from, from_at;             /* its own copy: buffer, offset */
    uint64_t to;                        /* RAM: the buffer of this piece */
    uint64_t value;                     /* the submission that wrote it last */
} ProsperoOwedCopy;

typedef struct ProsperoOwedOps {
    /* Any thread: copy these pages of the piece to RAM and wait for it. */
    bool (*copy)(const ProsperoOwedCopy *c, const unsigned long *pages);
    /* Submit the batch, if this is the recorder. False: it is not. */
    bool (*send)(void);
} ProsperoOwedOps;

bool prospero_owed_init(MemoryRegion *ram, const ProsperoOwedOps *ops);

/*
 * Recorder. Pieces are 2 MiB of host addresses. May pages of the one at `host`
 * be taken away now? If not, this may be the first step to it.
 */
bool prospero_owed_ready(uint8_t *host);
/*
 * Take pages [first, last] of it, none of which is owed, away: the commands
 * being recorded write them to the GPU's copy alone. The guest has it at `gpa`.
 * Writes of the CPU until now have been marked in gpu_dirty.c afterwards, so
 * whoever needs RAM as it was looks there, and calls prospero_owed_back().
 */
bool prospero_owed_take(uint8_t *host, hwaddr gpa, uint32_t first,
                        uint32_t last, const ProsperoOwedCopy *c, bool batch);
/* RAM is as good as the copy, or better. */
void prospero_owed_back(uint8_t *host, uint32_t first, uint32_t last);
/*
 * The commands being recorded write to the GPU's copy of these pages. False:
 * some are not owed (any more), so RAM has to be written too.
 */
bool prospero_owed_touch(const uint8_t *host, uint64_t size, bool batch);
/* The commands of the batch, or those beside it, were submitted. */
void prospero_owed_sent(uint64_t value, bool batch);
/* Would settling it need commands that are not submitted? */
bool prospero_owed_is_open(const uint8_t *host);

/* How many bytes from `host` on are alike, all owed or none? */
uint64_t prospero_owed_run(const uint8_t *host, uint64_t size, bool *owed);
static inline bool prospero_owed_any(const uint8_t *host, uint64_t size)
{
    bool owed = false;

    return unlikely(qatomic_read(&prospero_ram_away)) &&
           (prospero_owed_run(host, size, &owed) < size || owed);
}

/* Any thread: have them in RAM, now. `asked`: somebody uses them there. */
bool prospero_owed_settle(uint8_t *host, uint64_t size, bool asked);

/*
 * gpu_dirty.c: unmap pages of RAM. False: a vCPU has written to one meanwhile,
 * and they are mapped as before. What was written is marked in either case.
 */
bool prospero_dirty_take(uint8_t *host, uint64_t n, hwaddr gpa);
void prospero_dirty_give(uint8_t *host, uint64_t n, hwaddr gpa);
MemoryRegion *prospero_dirty_ram(void);

#endif
