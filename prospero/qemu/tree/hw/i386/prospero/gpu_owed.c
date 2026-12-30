/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Pages of guest RAM that the host GPU owes, see gpu_owed.h. */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/thread.h"
#include "qemu/bitmap.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "qemu/rcu.h"
#include "gpu_owed.h"
#include "gpu_cp.h"

#define OWED_AGAIN_MS   1000            /* doubles with each time it is asked */
#define OWED_STRIKES    6u
#define OWED_LATE_US    (2 * G_USEC_PER_SEC)

typedef struct OwedPiece {
    DECLARE_BITMAP(away, OWED_PAGES);
    ProsperoOwedCopy copy;
    hwaddr gpa;
    int64_t again;                      /* not before that */
    uint64_t armed;                     /* 0: not, else see g_owed.arms */
    uint32_t away_cnt;                  /* number of set bits in away[] */
    uint8_t strikes;
    bool busy;                          /* somebody copies it to RAM */
    bool batch, beside;                 /* recorded commands write it */
} OwedPiece;

static struct {
    const ProsperoOwedOps *ops;
    uint8_t *base;                      /* RAM, down to a whole piece */
    uint64_t size;                      /* from there on */
    OwedPiece *piece;
    unsigned long *active;              /* 1 bit per piece: armed or away_cnt */
    unsigned long *gpa;                 /* pieces of the guest's addresses */
    uint64_t ngpa;
    GArray *open;                       /* uint32_t: with batch or beside */
    QemuMutex lock;
    QemuCond cond;
    /* RCU: a piece armed as number n is quiet once `quiet` has reached it. */
    struct rcu_head rcu;
    bool waiting;
    uint64_t arms, asked, quiet;
    int64_t again_us;                   /* PROSPERO_OWED_AGAIN_MS, for tests */
} g_owed;

/* Is it in RAM? Then its piece, else NULL. */
static OwedPiece *owed_piece(const uint8_t *host)
{
    return g_owed.ops && host >= g_owed.base &&
           host - g_owed.base < g_owed.size
           ? &g_owed.piece[(host - g_owed.base) / OWED_PIECE] : NULL;
}

static bool owed_page(uint64_t page)
{
    return test_bit(page % OWED_PAGES, g_owed.piece[page / OWED_PAGES].away);
}

uint64_t prospero_owed_run(const uint8_t *host, uint64_t size, bool *owed)
{
    uint64_t at = host - g_owed.base, page = at / OWED_PAGE, end;

    *owed = false;
    if (!size || !owed_piece(host)) {
        return size;
    }
    end = MIN(at + size, g_owed.size);
    *owed = owed_page(page);
    while (++page * OWED_PAGE < end) {
        if (!(page % OWED_PAGES) && !*owed &&
            bitmap_empty(g_owed.piece[page / OWED_PAGES].away, OWED_PAGES)) {
            page += OWED_PAGES - 1u;
            continue;
        }
        if (owed_page(page) != *owed) {
            return page * OWED_PAGE - at;
        }
    }
    return size;
}

/* With the lock. */
static inline void owed_update_active(OwedPiece *p)
{
    uint64_t idx = (uint64_t)(p - g_owed.piece);

    if (p->armed || p->away_cnt) {
        set_bit_atomic(idx, g_owed.active);
    } else {
        clear_bit_atomic(idx, g_owed.active);
    }
}

/* With the lock. */
static void owed_give(OwedPiece *p, uint32_t first, uint32_t last)
{
    uint8_t *host = g_owed.base + (uint64_t)(p - g_owed.piece) * OWED_PIECE;
    uint32_t i, k, end;

    for (i = find_next_bit(p->away, last + 1u, first); i <= last;
         i = find_next_bit(p->away, last + 1u, end)) {
        end = find_next_zero_bit(p->away, last + 1u, i);
        /* Whoever sees them clear finds RAM up to date. */
        for (k = i; k < end; k++) {
            clear_bit_atomic(k, p->away);
        }
        p->away_cnt -= end - i;
        prospero_dirty_give(host + (uint64_t)i * OWED_PAGE, end - i,
                            p->gpa + (hwaddr)i * OWED_PAGE);
        qatomic_sub(&prospero_ram_away, end - i);
    }
    owed_update_active(p);
}

/* With the lock. */
static void owed_disarm(OwedPiece *p, bool strike)
{
    if (p->armed) {
        qatomic_set(&p->armed, 0);
        qatomic_dec(&prospero_ram_away);
        owed_update_active(p);
    }
    if (strike) {
        p->again = g_get_monotonic_time() + (g_owed.again_us << p->strikes);
        p->strikes = MIN(p->strikes + 1u, OWED_STRIKES);
    }
}

static bool owed_settle_piece(OwedPiece *p, bool asked)
{
    int64_t late = 0;
    bool ok = true;

    qemu_mutex_lock(&g_owed.lock);
    if (asked && p->armed) {
        owed_disarm(p, true);
    }
    while (!bitmap_empty(p->away, OWED_PAGES)) {
        DECLARE_BITMAP(pages, OWED_PAGES);
        ProsperoOwedCopy copy = p->copy;
        int64_t t = g_get_monotonic_time();

        if (p->busy) {
            qemu_cond_wait(&g_owed.cond, &g_owed.lock);
            continue;
        }
        if (copy.value == OWED_OPEN) {
            bool sent;

            qemu_mutex_unlock(&g_owed.lock);
            sent = g_owed.ops->send();
            qemu_mutex_lock(&g_owed.lock);
            if (p->copy.value != OWED_OPEN) {
                continue;
            }
            late = late ? late : t + OWED_LATE_US;
            if (!sent && t < late) {
                qemu_cond_timedwait(&g_owed.cond, &g_owed.lock, 5);
                continue;
            }
            qemu_log("prospero-gpu: BUG: owed memory 0x%" PRIx64 " is written "
                     "by commands that were not submitted (%d)\n", p->gpa,
                     sent);
            copy.value = p->copy.value = 0;
            p->batch = p->beside = false;
        }
        p->busy = true;
        bitmap_copy(pages, p->away, OWED_PAGES);
        qemu_mutex_unlock(&g_owed.lock);
        ok = g_owed.ops->copy(&copy, pages);
        qemu_mutex_lock(&g_owed.lock);
        p->busy = false;
        /* Else there is something newer by now. */
        if (!ok || p->copy.value == copy.value) {
            gpu_frame_mark("owed-back", p->gpa,
                           bitmap_count_one(p->away, OWED_PAGES), asked,
                           g_get_monotonic_time() - t);
            owed_give(p, 0, OWED_PAGES - 1u);
            if (asked) {
                owed_disarm(p, true);
            }
        }
        qemu_cond_broadcast(&g_owed.cond);
    }
    qemu_mutex_unlock(&g_owed.lock);
    if (!ok) {
        qemu_log("prospero-gpu: BUG: owed memory 0x%" PRIx64 " is lost\n",
                 p->gpa);
    }
    return ok;
}

bool prospero_owed_settle(uint8_t *host, uint64_t size, bool asked)
{
    uint64_t at, end;
    bool ok = true;

    if (!size || !g_owed.ops || host < g_owed.base ||
        (uint64_t)(host - g_owed.base) >= g_owed.size) {
        return true;
    }
    at = host - g_owed.base;
    end = MIN(at + size, g_owed.size);
    /* L1-resident single-piece fast path (covers 99.9% of CP/GPUVM reads). */
    if (likely((at ^ (end - 1u)) < OWED_PIECE)) {
        uint64_t idx = at / OWED_PIECE;

        if (likely(!(qatomic_read(&g_owed.active[BIT_WORD(idx)]) &
                     BIT_MASK(idx)))) {
            return true;
        }
    }
    while (at < end && qatomic_read(&prospero_ram_away)) {
        uint64_t idx = at / OWED_PIECE;
        uint64_t next = MIN(QEMU_ALIGN_DOWN(at, OWED_PIECE) + OWED_PIECE, end);

        if (likely(!(qatomic_read(&g_owed.active[BIT_WORD(idx)]) &
                     BIT_MASK(idx)))) {
            at = next;
            continue;
        }
        {
            OwedPiece *p = &g_owed.piece[idx];
            bool owed;

            if ((asked && qatomic_read(&p->armed)) ||
                prospero_owed_run(g_owed.base + at, next - at, &owed) <
                next - at || owed) {
                ok &= owed_settle_piece(p, asked);
            }
        }
        at = next;
    }
    return ok;
}

static void owed_need(void *host, uint64_t size, bool write)
{
    prospero_owed_settle(host, size, true);
}

static bool owed_trap(uint64_t gpa, bool write)
{
    hwaddr xlat, len = 1;
    MemoryRegion *mr;
    uint8_t *host;

    if (likely(gpa / OWED_PIECE >= g_owed.ngpa ||
               !test_bit(gpa / OWED_PIECE, g_owed.gpa))) {
        return false;
    }
    WITH_RCU_READ_LOCK_GUARD() {
        mr = address_space_translate(&address_space_memory, gpa, &xlat, &len,
                                     write, MEMTXATTRS_UNSPECIFIED);
        if (!memory_region_is_ram(mr) || mr->readonly) {
            return false;
        }
        host = (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
    }
    /* If it is there already, somebody else was faster. */
    prospero_owed_settle(host, 1, true);
    return true;
}

/* With the lock. */
static void owed_open(OwedPiece *p, bool batch)
{
    if (!p->batch && !p->beside) {
        uint32_t at = p - g_owed.piece;

        g_array_append_val(g_owed.open, at);
    }
    *(batch ? &p->batch : &p->beside) = true;
    p->copy.value = OWED_OPEN;
}

static void owed_quiet(struct rcu_head *head)
{
    qemu_mutex_lock(&g_owed.lock);
    g_owed.quiet = g_owed.asked;
    g_owed.waiting = false;
    qemu_mutex_unlock(&g_owed.lock);
}

bool prospero_owed_ready(uint8_t *host)
{
    OwedPiece *p = owed_piece(host);
    bool ready;

    if (!p) {
        return false;
    }
    qemu_mutex_lock(&g_owed.lock);
    ready = !bitmap_empty(p->away, OWED_PAGES);
    if (!ready && g_get_monotonic_time() >= p->again) {
        if (!p->armed) {
            set_bit_atomic((uint64_t)(p - g_owed.piece), g_owed.active);
            qatomic_inc(&prospero_ram_away);
            qatomic_set(&p->armed, ++g_owed.arms);
        }
        ready = p->armed <= g_owed.quiet;
        if (!ready && !g_owed.waiting) {
            g_owed.waiting = true;
            g_owed.asked = g_owed.arms;
            call_rcu1(&g_owed.rcu, owed_quiet);
        }
    }
    qemu_mutex_unlock(&g_owed.lock);
    return ready;
}

bool prospero_owed_take(uint8_t *host, hwaddr gpa, uint32_t first,
                        uint32_t last, const ProsperoOwedCopy *c, bool batch)
{
    OwedPiece *p = owed_piece(host);
    uint32_t i, n = last - first + 1u;
    uint8_t *at = host + (uint64_t)first * OWED_PAGE;
    hwaddr to = gpa + (hwaddr)first * OWED_PAGE;
    bool ok, none;

    if (!p || ((host - g_owed.base) % OWED_PIECE) || first > last ||
        last >= OWED_PAGES || (to + (uint64_t)n * OWED_PAGE) / OWED_PIECE >=
        g_owed.ngpa) {
        return false;
    }
    qemu_mutex_lock(&g_owed.lock);
    while (p->busy) {
        qemu_cond_wait(&g_owed.cond, &g_owed.lock);
    }
    none = bitmap_empty(p->away, OWED_PAGES);
    /* While any is away, whoever comes settles the piece and disarms it. */
    ok = p->armed && p->armed <= g_owed.quiet && (none || p->gpa == gpa);
    if (ok) {
        p->gpa = gpa;
        /* Before they are: a trap is to find its way. */
        set_bit_atomic(to / OWED_PIECE, g_owed.gpa);
        set_bit_atomic((to + (uint64_t)(n - 1u) * OWED_PAGE) / OWED_PIECE,
                       g_owed.gpa);
        set_bit_atomic((uint64_t)(p - g_owed.piece), g_owed.active);
        qatomic_add(&prospero_ram_away, n);
        p->away_cnt += n;
        for (i = first; i <= last; i++) {
            set_bit_atomic(i, p->away);
        }
        smp_mb();
        ok = !prospero_ram_held(at, (uint64_t)n * OWED_PAGE) &&
             prospero_dirty_take(at, n, to);
        if (!ok) {
            for (i = first; i <= last; i++) {
                clear_bit_atomic(i, p->away);
            }
            p->away_cnt -= n;
            qatomic_sub(&prospero_ram_away, n);
            if (none) {
                owed_disarm(p, true);
            } else {
                owed_update_active(p);
            }
        }
        gpu_frame_mark("owed-take", to, n, ok, 0);
    }
    if (ok) {
        uint64_t value = p->copy.value;

        p->copy = *c;
        p->copy.value = value;
        owed_open(p, batch);
    }
    qemu_mutex_unlock(&g_owed.lock);
    return ok;
}

void prospero_owed_back(uint8_t *host, uint32_t first, uint32_t last)
{
    OwedPiece *p = owed_piece(host);

    qemu_mutex_lock(&g_owed.lock);
    while (p->busy) {
        qemu_cond_wait(&g_owed.cond, &g_owed.lock);
    }
    owed_give(p, first, last);
    qemu_mutex_unlock(&g_owed.lock);
}

bool prospero_owed_touch(const uint8_t *host, uint64_t size, bool batch)
{
    OwedPiece *p = owed_piece(host);
    bool owed = false;

    if (!p) {
        return false;
    }
    qemu_mutex_lock(&g_owed.lock);
    while (p->busy) {
        qemu_cond_wait(&g_owed.cond, &g_owed.lock);
    }
    owed = prospero_owed_run(host, size, &owed) == size && owed;
    if (owed) {
        owed_open(p, batch);
    }
    qemu_mutex_unlock(&g_owed.lock);
    return owed;
}

bool prospero_owed_is_open(const uint8_t *host)
{
    OwedPiece *p = owed_piece(host);
    bool open;

    if (!p) {
        return false;
    }
    qemu_mutex_lock(&g_owed.lock);
    open = p->batch || p->beside;
    qemu_mutex_unlock(&g_owed.lock);
    return open;
}

void prospero_owed_sent(uint64_t value, bool batch)
{
    uint32_t i, n = 0;

    if (!g_owed.ops || !g_owed.open->len) {
        return;
    }
    qemu_mutex_lock(&g_owed.lock);
    for (i = 0; i < g_owed.open->len; i++) {
        uint32_t at = g_array_index(g_owed.open, uint32_t, i);
        OwedPiece *p = &g_owed.piece[at];

        *(batch ? &p->batch : &p->beside) = false;
        if (p->batch || p->beside) {
            g_array_index(g_owed.open, uint32_t, n++) = at;
        } else {
            p->copy.value = value;
        }
    }
    g_array_set_size(g_owed.open, n);
    qemu_cond_broadcast(&g_owed.cond);
    qemu_mutex_unlock(&g_owed.lock);
}

/* Who saves or dumps the memory of a stopped guest looks at all of it. */
static void owed_state(void *opaque, bool running, RunState state)
{
    if (!running) {
        prospero_owed_settle(g_owed.base, g_owed.size, false);
    }
}

bool prospero_owed_init(MemoryRegion *ram, const ProsperoOwedOps *ops)
{
    const char *e;
    uint8_t *host;

    if (g_owed.ops) {
        return g_owed.ops == ops;
    }
    e = getenv("PROSPERO_OWED_AGAIN_MS");
    g_owed.again_us = (e ? atoi(e) : OWED_AGAIN_MS) * 1000ll;
    host = memory_region_get_ram_ptr(ram);
    g_owed.base = (uint8_t *)QEMU_ALIGN_DOWN((uintptr_t)host, OWED_PIECE);
    g_owed.size = host - g_owed.base + memory_region_size(ram);
    g_owed.ngpa = (memory_region_size(ram) + 8 * GiB) / OWED_PIECE;
    g_owed.piece = g_new0(OwedPiece, DIV_ROUND_UP(g_owed.size, OWED_PIECE));
    g_owed.active = bitmap_new(DIV_ROUND_UP(g_owed.size, OWED_PIECE));
    g_owed.gpa = bitmap_new(g_owed.ngpa);
    g_owed.open = g_array_new(false, false, sizeof(uint32_t));
    qemu_mutex_init(&g_owed.lock);
    qemu_cond_init(&g_owed.cond);
    qatomic_store_release(&g_owed.ops, ops);
    prospero_ram_need = owed_need;
    qatomic_store_release(&prospero_ram_trap, owed_trap);
    qemu_add_vm_change_state_handler(owed_state, NULL);
    return true;
}
