/* SPDX-License-Identifier: GPL-2.0-or-later */
/* perf-max: guest write tracking (see gpu_dirty.h). */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitmap.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "system/memory.h"
#include "system/physmem.h"
#include "system/qtest.h"
#include "system/ramlist.h"
#include "system/tcg.h"
#include "system/whpx.h"
#include "gpu_dirty.h"
#include "gpu_cp.h"
#include "gpu_dirty_core.h"
#include "gpu_owed.h"

#define DIRTY_PAGE_BITS 12
#define DIRTY_PAGE      (1u << DIRTY_PAGE_BITS)
/* The snapshot helper rounds its range out to words of 4 KiB pages (x86). */
#define DIRTY_ALIGN     (64ull * DIRTY_PAGE)

static struct {
    MemoryRegion *ram;
    uint64_t size;
    DirtyCore core;
    bool no_rounds;             /* PROSPERO_DIRTY_ROUNDS=0 */
    bool no_vcpu;               /* PROSPERO_DIRTY_NO_VCPU=1, for tests */
    int64_t round_ns;           /* when the last one began */
    QemuMutex lock;
    /* Pages that are not mapped, by guest address: see gpu_owed.h. */
    unsigned long *gone;
    uint64_t ngone, away;
    GRWLock map;                /* the writer changes the mapping */
} g_dirty;

#define DIRTY_TAKE 512u

/* The hypervisor refuses a range that is not mapped as a whole. */
static bool dirty_query(uint64_t gpa, uint64_t n, uint64_t *bits)
{
    uint64_t base = gpa >> DIRTY_PAGE_BITS, i, end, w;
    uint64_t some[DIRTY_TAKE / 64 + 1];
    bool ok = true;

    g_rw_lock_reader_lock(&g_dirty.map);
    if (!g_dirty.away || base + n > g_dirty.ngone ||
        find_next_bit(g_dirty.gone, base + n, base) >= base + n) {
        ok = whpx_query_dirty_bitmap(gpa, n << DIRTY_PAGE_BITS, bits);
        g_rw_lock_reader_unlock(&g_dirty.map);
        return ok;
    }
    for (i = find_next_zero_bit(g_dirty.gone, base + n, base);
         ok && i < base + n;
         i = find_next_zero_bit(g_dirty.gone, base + n, end)) {
        end = MIN(find_next_bit(g_dirty.gone, base + n, i), i + DIRTY_TAKE);
        memset(some, 0, sizeof(some));
        ok = whpx_query_dirty_bitmap(i << DIRTY_PAGE_BITS,
                                     (end - i) << DIRTY_PAGE_BITS, some);
        for (w = find_first_bit((unsigned long *)some, end - i);
             ok && w < end - i;
             w = find_next_bit((unsigned long *)some, end - i, w + 1u)) {
            bits[(i - base + w) / 64] |= 1ull << ((i - base + w) % 64);
        }
    }
    g_rw_lock_reader_unlock(&g_dirty.map);
    return ok;
}

/* This thread handles the signals it relies on: the command processor's. */
#define dirty_rounds (prospero_gpu_tls()->dirty_rounds)
#define dirty_exact  (prospero_gpu_tls()->dirty_exact)

#define DIRTY_ROUND_NS (16 * SCALE_MS)
#define DIRTY_LOOK_NS  (32 * SCALE_MS)          /* the same when asking ahead */
#define DIRTY_IDLE_NS  (200 * SCALE_MS)

typedef struct DirtyCost {
    uint64_t rounds, asks, pages, ns;   /* since the last mark */
} DirtyCost;

static DirtyCost dirty_cost, dirty_cost_exact;   /* the second is part of it */
static int64_t dirty_cost_ns;

/*
 * Asks about the memory that the next draws and dispatches will use: that was
 * 43 ms of the GPU thread's time a frame in RE3 (run 484).
 */
static struct {
    QemuThread thread[DIRTY_HELPERS];
    QemuEvent kick[DIRTY_HELPERS];
    unsigned helpers;                   /* PROSPERO_DIRTY_AHEAD: how many */
    bool started;
    int64_t round_ns, cost_ns, used_ns;
    uint64_t used, told;                /* uses seen here, and told of */
    uint64_t round;                     /* 0, or when all is asked: floor */
    DirtyAhead a[DIRTY_HELPERS];
    DirtyCost cost;
} dirty_ahead;

static void dirty_ahead_kick(void)
{
    unsigned i;

    for (i = 0; i < dirty_ahead.helpers; i++) {
        qemu_event_set(&dirty_ahead.kick[i]);
    }
}

/* With the lock: until the range is not being asked about. */
static void dirty_settle(uint64_t first, uint64_t last, bool rounds)
{
    DirtyBusy *busy;

    while (unlikely(busy = dirty_core_busy(&g_dirty.core, first, last,
                                           rounds))) {
        uint32_t answers = busy->answers;

        qemu_mutex_unlock(&g_dirty.lock);
        while (qatomic_read(&busy->answers) == answers) {
            cpu_relax();
        }
        qemu_mutex_lock(&g_dirty.lock);
    }
}

/* False: nothing to ask for now */
static bool dirty_ahead_ask(unsigned who)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    DirtyAhead *a = &dirty_ahead.a[who];
    DirtyCost *cost = &dirty_ahead.cost;
    DirtyCore *c = &g_dirty.core;
    uint64_t bits[DIRTY_AHEAD / 64], before = a->round;
    bool more, ok;

    qemu_mutex_lock(&g_dirty.lock);
    if (now - dirty_ahead.cost_ns > DIRTY_ROUND_NS && cost->asks) {
        dirty_ahead.cost_ns = now;
        gpu_frame_mark("dirty-ahead", cost->rounds, cost->asks, cost->pages,
                       cost->ns);
        memset(cost, 0, sizeof(*cost));
    }
    if (dirty_ahead.used != c->used) {
        dirty_ahead.used = c->used;
        dirty_ahead.used_ns = now;
    } else if (now - dirty_ahead.used_ns > DIRTY_IDLE_NS) {
        qemu_mutex_unlock(&g_dirty.lock);
        return false;                   /* nothing is being drawn */
    }
    if (now - dirty_ahead.round_ns > DIRTY_LOOK_NS) {
        /* See dirty_sync(). A signal since the last time does as well. */
        dirty_ahead.round_ns = now;
        if (qatomic_read(&c->round) == c->floor) {
            dirty_core_signal(c);
        }
        dirty_ahead.round = qatomic_read(&c->round);
    }
    more = dirty_core_ahead(c, a);
    if (!more && dirty_ahead.round) {
        qatomic_set(&c->floor, MAX(c->floor, dirty_ahead.round));
        g_dirty.round_ns = now;
        dirty_ahead.round = 0;
    }
    cost->rounds += !who && a->round != before;
    qemu_mutex_unlock(&g_dirty.lock);
    if (!more) {
        return false;
    }
    now = get_clock();
    memset(bits, 0, (a->end - a->block) * DIRTY_BLOCK / 8);
    ok = dirty_query(a->gpa, (a->end - a->block) * DIRTY_BLOCK, bits);
    now = get_clock() - now;
    qemu_mutex_lock(&g_dirty.lock);
    cost->ns += now;
    cost->asks++;
    cost->pages += (a->end - a->block) * DIRTY_BLOCK;
    dirty_core_ahead_done(c, a, bits, ok);
    qemu_mutex_unlock(&g_dirty.lock);
    return true;
}

static void *dirty_ahead_thread(void *opaque)
{
    unsigned who = (uintptr_t)opaque;

    rcu_register_thread();
    for (;;) {
        qemu_event_reset(&dirty_ahead.kick[who]);
        if (!dirty_ahead_ask(who)) {
            qemu_event_wait(&dirty_ahead.kick[who]);
        }
    }
    return NULL;
}

static bool dirty_ask(void *opaque, uint64_t gpa, uint64_t n, uint64_t *bits)
{
    int64_t t = dirty_rounds ? get_clock() : 0;
    bool ok = dirty_query(gpa, n, bits);

    if (t) {
        dirty_cost.asks++;
        dirty_cost.pages += n;
        t = get_clock() - t;
        dirty_cost.ns += t;
        if (dirty_exact) {
            dirty_cost_exact.asks++;
            dirty_cost_exact.pages += n;
            dirty_cost_exact.ns += t;
        }
    }
    return ok;
}

#define DIRTY_FAST_USES 16u

static __thread struct {
    uint32_t n;
    struct {
        uint64_t block, end, gpa, round;
    } u[DIRTY_FAST_USES];
} dirty_fast_log;

/* With g_dirty.lock held: replay cross-round fast-clean hits into c->log[]. */
static void dirty_fast_flush_locked(void)
{
    uint32_t i;

    if (!dirty_fast_log.n) {
        return;
    }
    if (g_dirty.core.log) {
        for (i = 0; i < dirty_fast_log.n; i++) {
            dirty_core_use(&g_dirty.core, dirty_fast_log.u[i].block,
                           dirty_fast_log.u[i].end, dirty_fast_log.u[i].gpa,
                           dirty_fast_log.u[i].round);
        }
        if (dirty_ahead.started &&
            g_dirty.core.used - dirty_ahead.told >= DIRTY_SKIP / 2) {
            dirty_ahead.told = g_dirty.core.used;
            dirty_ahead_kick();
        }
    }
    dirty_fast_log.n = 0;
}

static void dirty_latch_locked(void)
{
    if (dirty_rounds) {
        uint64_t old = g_dirty.core.newest.round;

        dirty_fast_flush_locked();
        dirty_core_latch(&g_dirty.core);
        dirty_cost.rounds += old != g_dirty.core.newest.round;
    }
}

static void dirty_latch(void)
{
    if (dirty_rounds) {
        qemu_mutex_lock(&g_dirty.lock);
        dirty_latch_locked();
        qemu_mutex_unlock(&g_dirty.lock);
    }
}

static void dirty_join(void)
{
    if (dirty_rounds) {
        qemu_mutex_lock(&g_dirty.lock);
        dirty_core_join(&g_dirty.core);
        qemu_mutex_unlock(&g_dirty.lock);
    }
}

static ProsperoDirtyRound dirty_work(ProsperoDirtyRound round)
{
    ProsperoDirtyRound old = { 0 };

    if (dirty_rounds) {
        qemu_mutex_lock(&g_dirty.lock);
        old = g_dirty.core.now;
        g_dirty.core.now = round;
        qemu_mutex_unlock(&g_dirty.lock);
    }
    return old;
}

static void dirty_signal(void)
{
    dirty_core_signal(&g_dirty.core);
    if (qatomic_read(&dirty_ahead.started)) {
        dirty_ahead_kick();
    }
    dirty_latch();
}

static bool dirty_set_exact(bool on)
{
    bool old = dirty_exact;

    dirty_exact = on;
    return old;
}

static void dirty_use_rounds(void)
{
    dirty_rounds = true;
    if (whpx_enabled() && !g_dirty.no_rounds && !dirty_ahead.started &&
        g_strcmp0(getenv("PROSPERO_DIRTY_AHEAD"), "0") != 0) {
        uint64_t n = DIV_ROUND_UP(g_dirty.core.pages, DIRTY_BLOCK);
        DirtyUse *log = g_try_new0(DirtyUse, DIRTY_USES);

        g_dirty.core.use = g_try_new0(uint64_t, n);
        if (!log || !g_dirty.core.use) {
            g_free(log);
            return;
        }
        qemu_mutex_lock(&g_dirty.lock);
        g_dirty.core.log = log;
        qemu_mutex_unlock(&g_dirty.lock);
        {
            const char *e = getenv("PROSPERO_DIRTY_AHEAD");
            unsigned i;

            dirty_ahead.helpers = e && *e ? MIN(atoi(e), DIRTY_HELPERS)
                                          : DIRTY_HELPERS;
            for (i = 0; i < dirty_ahead.helpers; i++) {
                dirty_ahead.a[i].who = i;
                qemu_event_init(&dirty_ahead.kick[i], false);
            }
            qatomic_set(&dirty_ahead.started, true);
            for (i = 0; i < dirty_ahead.helpers; i++) {
                qemu_thread_create(&dirty_ahead.thread[i], "gpu-dirty",
                                   dirty_ahead_thread, (void *)(uintptr_t)i,
                                   QEMU_THREAD_DETACHED);
            }
        }
    }
}

static bool dirty_waited(MemoryRegion *mr, hwaddr xlat, hwaddr gpa)
{
    bool any = false, wrote;

    if (mr != g_dirty.ram || xlat >= g_dirty.size) {
        return true;
    }
    if (!whpx_enabled()) {
        return false;
    }
    qemu_mutex_lock(&g_dirty.lock);
    if (!dirty_rounds) {
        dirty_core_latch(&g_dirty.core);
    }
    dirty_settle(xlat >> DIRTY_PAGE_BITS, xlat >> DIRTY_PAGE_BITS, false);
    wrote = dirty_core_written(&g_dirty.core, xlat >> DIRTY_PAGE_BITS,
                               gpa & ~(hwaddr)(DIRTY_PAGE - 1), &any);
    qemu_mutex_unlock(&g_dirty.lock);
    return wrote;
}

/*
 * Has nobody marked a page of [lo, hi) of the tracked RAM? Most questions are
 * about memory that stays as it is, some hundred of them for a single draw.
 * Both ends lie on DIRTY_ALIGN, so whole words are looked at.
 */
static bool dirty_none(uint64_t lo, uint64_t hi)
{
    ram_addr_t start = memory_region_get_ram_addr(g_dirty.ram);
    unsigned long page = (start + lo) >> DIRTY_PAGE_BITS;
    unsigned long end = (start + hi) >> DIRTY_PAGE_BITS;
    const DirtyMemoryBlocks *blocks;

    RCU_READ_LOCK_GUARD();
    blocks = qatomic_rcu_read(&ram_list.dirty_memory[DIRTY_MEMORY_VGA]);
    while (page < end) {
        unsigned long at = page % DIRTY_MEMORY_BLOCK_SIZE;
        const unsigned long *map =
            blocks->blocks[page / DIRTY_MEMORY_BLOCK_SIZE];

        if (qatomic_read(&map[BIT_WORD(at)]) & BITMAP_FIRST_WORD_MASK(at)) {
            return false;
        }
        page += BITS_PER_LONG - at % BITS_PER_LONG;
    }
    return true;
}

static bool dirty_sync(MemoryRegion *mr, hwaddr xlat, hwaddr gpa, uint64_t len,
                       uint64_t *newest, bool *guest, uint64_t since,
                       unsigned long *written, uint64_t bit)
{
    uint64_t first, last, i, lo, hi;
    DirtyBitmapSnapshot *snap;
    uint32_t epoch, max = 1;
    bool ok = true, any = false;

    if (mr != g_dirty.ram || !len || xlat >= g_dirty.size ||
        len > g_dirty.size - xlat ||
        ((xlat ^ gpa) & (DIRTY_PAGE - 1))) {
        return false;
    }
    first = xlat >> DIRTY_PAGE_BITS;
    last = (xlat + len - 1) >> DIRTY_PAGE_BITS;
    gpa &= ~(hwaddr)(DIRTY_PAGE - 1);

    qemu_mutex_lock(&g_dirty.lock);
    if (whpx_enabled()) {
        dirty_fast_flush_locked();
        dirty_settle(first, last,
                     dirty_rounds && !dirty_exact && !g_dirty.no_rounds);
    }
    epoch = g_dirty.core.epoch + 1;     /* nobody else changes it now */

    if (whpx_enabled()) {
        int64_t now = dirty_rounds ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;

        if (dirty_rounds && dirty_ahead.started &&
            g_dirty.core.used - dirty_ahead.told >= DIRTY_SKIP / 2) {
            dirty_ahead.told = g_dirty.core.used;
            dirty_ahead_kick();
        }
        /* Whatever else a guest may take for a signal. The other thread does
         * it before, once it has asked. */
        if (dirty_rounds && now - g_dirty.round_ns >
            (g_dirty.core.log ? 2 * DIRTY_LOOK_NS : DIRTY_ROUND_NS)) {
            g_dirty.round_ns = now;
            dirty_core_signal(&g_dirty.core);
            qatomic_set(&g_dirty.core.floor, qatomic_read(&g_dirty.core.round));
        }
        if (dirty_rounds && now - dirty_cost_ns > DIRTY_ROUND_NS) {
            dirty_cost_ns = now;
            gpu_frame_mark("dirty-asked", dirty_cost.rounds, dirty_cost.asks,
                           dirty_cost.pages, dirty_cost.ns);
            gpu_frame_mark("dirty-exact", 0, dirty_cost_exact.asks,
                           dirty_cost_exact.pages, dirty_cost_exact.ns);
            memset(&dirty_cost, 0, sizeof(dirty_cost));
            memset(&dirty_cost_exact, 0, sizeof(dirty_cost_exact));
        }
        bool found = false;

        ok = dirty_core_vcpu(&g_dirty.core, first, last, gpa, epoch,
                             dirty_rounds && !dirty_exact &&
                             !g_dirty.no_rounds, &found);
        any |= found;
        *guest |= found;
        /* Another question of this round may have found it. */
        if (!*guest && dirty_rounds) {
            *guest = dirty_core_newest(g_dirty.core.vcpu,
                                       g_dirty.core.vcpu_most, first, last) >
                     g_dirty.core.now.since;
        }
    }

    /*
     * Host writes. The snapshot clears whole bitmap words, so every page of
     * the rounded range has to be recorded, not just the caller's.
     */
    lo = QEMU_ALIGN_DOWN(first << DIRTY_PAGE_BITS, DIRTY_ALIGN);
    hi = MIN(QEMU_ALIGN_UP((last + 1) << DIRTY_PAGE_BITS, DIRTY_ALIGN),
             g_dirty.size);
    snap = dirty_none(lo, hi) ? NULL
           : physical_memory_snapshot_and_clear_dirty(mr, lo, hi - lo,
                                                      DIRTY_MEMORY_VGA);
    for (i = lo; snap && i < hi; i += 64 * DIRTY_PAGE) {
        uint64_t end = MIN(i + 64 * DIRTY_PAGE, hi), a;

        if (!memory_region_snapshot_get_dirty(mr, snap, i, end - i)) {
            continue;
        }
        for (a = i; a < end; a += DIRTY_PAGE) {
            if (memory_region_snapshot_get_dirty(mr, snap, a, DIRTY_PAGE)) {
                dirty_core_mark(&g_dirty.core, a >> DIRTY_PAGE_BITS, epoch,
                                false);
                any = true;
                if (!whpx_enabled() && !g_dirty.no_vcpu) {
                    *guest = true;      /* TCG: vCPU writes land here too */
                }
            }
        }
    }
    g_free(snap);

    if (any) {
        g_dirty.core.epoch = epoch;
    }
    max = MAX(max, dirty_core_newest(g_dirty.core.gen, g_dirty.core.gen_most,
                                     first, last));
    for (i = first; written && max > since && i <= last; i++) {
        if (g_dirty.core.gen[i] > since) {
            set_bit(bit + (i - first), written);
        }
    }
    qemu_mutex_unlock(&g_dirty.lock);
    *newest = MAX(*newest, (uint64_t)max);
    return ok;
}

static bool dirty_own(MemoryRegion *mr, hwaddr xlat, uint64_t len)
{
    if (mr != g_dirty.ram || !len || xlat >= g_dirty.size ||
        len > g_dirty.size - xlat) {
        return false;
    }
    qemu_mutex_lock(&g_dirty.lock);
    dirty_core_own(&g_dirty.core, xlat >> DIRTY_PAGE_BITS,
                   (xlat + len - 1) >> DIRTY_PAGE_BITS);
    qemu_mutex_unlock(&g_dirty.lock);
    /* Who else wants to know: migration, translated code. */
    physical_memory_set_dirty_range(memory_region_get_ram_addr(mr) + xlat, len,
                                    memory_region_get_dirty_log_mask(mr) &
                                    ~(1u << DIRTY_MEMORY_VGA));
    return true;
}

static bool dirty_foreign(MemoryRegion *mr, hwaddr xlat, hwaddr gpa,
                          uint64_t len, const uint32_t *since,
                          unsigned long *stale, uint32_t *now)
{
    uint64_t newest = 0, first = xlat >> DIRTY_PAGE_BITS, last, i;
    bool guest = false;

    if (!dirty_sync(mr, xlat, gpa, len, &newest, &guest, 0, NULL, 0)) {
        return false;
    }
    last = (xlat + len - 1) >> DIRTY_PAGE_BITS;
    qemu_mutex_lock(&g_dirty.lock);
    *now = g_dirty.core.epoch;
    for (i = first; i <= last; i++) {
        if (!since[i - first] || g_dirty.core.other[i] > since[i - first]) {
            set_bit(i - first, stale);
        }
    }
    qemu_mutex_unlock(&g_dirty.lock);
    return true;
}

static uint32_t dirty_now(void)
{
    uint32_t now;

    qemu_mutex_lock(&g_dirty.lock);
    now = g_dirty.core.epoch;
    qemu_mutex_unlock(&g_dirty.lock);
    return now;
}

static bool dirty_fast_init(MemoryRegion *mr, hwaddr xlat, uint64_t len,
                            uint64_t *round, uint64_t *floor)
{
    uint64_t r;

    if (!dirty_rounds || dirty_exact || g_dirty.no_rounds ||
        mr != g_dirty.ram || !len || xlat >= g_dirty.size ||
        len > g_dirty.size - xlat) {
        return false;
    }
    r = g_dirty.core.now.round;
    if (!r) {
        return false;
    }
    *round = r;
    *floor = qatomic_read(&g_dirty.core.floor);
    return true;
}

static bool dirty_fast_clean(uint64_t xlat, uint64_t gpa, uint64_t len,
                             uint64_t epoch, uint64_t *round_io,
                             uint64_t *floor_io)
{
    uint64_t first, last, lo, hi, i;
    uint64_t now_round, now_floor;
    uint64_t round = *round_io, floor = *floor_io;

    if (!dirty_rounds || dirty_exact || g_dirty.no_rounds || !round) {
        return false;
    }
    first = xlat >> DIRTY_PAGE_BITS;
    last = (xlat + len - 1) >> DIRTY_PAGE_BITS;
    now_round = g_dirty.core.now.round;
    now_floor = qatomic_read(&g_dirty.core.floor);
    if (now_round != round || now_floor != floor) {
        uint64_t need = MAX(now_round, now_floor);
        uint64_t b, bend = last / DIRTY_BLOCK + 1;

        if (!now_round) {
            return false;
        }
        /* Cross-round lock-free path: if dirty-ahead already queried every
         * block in this range for the current round, we don't need g_dirty.lock
         * or a GPUVM walk. Acquire pairs with store_release in asked[]. */
        for (b = first / DIRTY_BLOCK; b < bend; b++) {
            if (qatomic_load_acquire(&g_dirty.core.asked[b]) < need) {
                return false;
            }
        }
    }
    lo = QEMU_ALIGN_DOWN(first << DIRTY_PAGE_BITS, DIRTY_ALIGN);
    hi = MIN(QEMU_ALIGN_UP((last + 1) << DIRTY_PAGE_BITS, DIRTY_ALIGN),
             g_dirty.size);
    if (!dirty_none(lo, hi)) {
        return false;
    }
    i = first;
    while (i <= last) {
        if (!(i % DIRTY_BLOCK) && last - i >= DIRTY_BLOCK - 1u) {
            if (qatomic_read(&g_dirty.core.gen_most[i / DIRTY_BLOCK]) > epoch) {
                return false;
            }
            i += DIRTY_BLOCK;
        } else {
            if (qatomic_read(&g_dirty.core.gen[i]) > epoch) {
                return false;
            }
            i++;
        }
    }
    /* Keep dirty-ahead's log[] and next pointer advancing on cross-round hits
     * so static textures/VBs never age out of DIRTY_USES and starve prefetch. */
    if (g_dirty.core.log && (now_round != round || now_floor != floor)) {
        uint64_t b = first / DIRTY_BLOCK;
        uint64_t bend = last / DIRTY_BLOCK + 1u;
        uint64_t pg_gpa = gpa & ~(uint64_t)(DIRTY_PAGE - 1u);
        uint64_t off_pages = first - b * DIRTY_BLOCK;

        if (pg_gpa >= (off_pages << DIRTY_PAGE_BITS)) {
            dirty_fast_log.u[dirty_fast_log.n].block = b;
            dirty_fast_log.u[dirty_fast_log.n].end = bend;
            dirty_fast_log.u[dirty_fast_log.n].gpa =
                pg_gpa - (off_pages << DIRTY_PAGE_BITS);
            dirty_fast_log.u[dirty_fast_log.n].round = MAX(now_round, now_floor);
            if (++dirty_fast_log.n >= DIRTY_FAST_USES) {
                qemu_mutex_lock(&g_dirty.lock);
                dirty_fast_flush_locked();
                qemu_mutex_unlock(&g_dirty.lock);
            }
        }
    }
    *round_io = now_round;
    *floor_io = now_floor;
    return true;
}

static bool dirty_exact_cached(MemoryRegion *mr, hwaddr xlat, uint64_t len,
                               uint64_t *newest)
{
    uint64_t first, last, lo, hi;
    uint32_t max;

    if (mr != g_dirty.ram || !len || xlat >= g_dirty.size ||
        len > g_dirty.size - xlat) {
        return false;
    }
    first = xlat >> DIRTY_PAGE_BITS;
    last = (xlat + len - 1) >> DIRTY_PAGE_BITS;
    lo = QEMU_ALIGN_DOWN(first << DIRTY_PAGE_BITS, DIRTY_ALIGN);
    hi = MIN(QEMU_ALIGN_UP((last + 1) << DIRTY_PAGE_BITS, DIRTY_ALIGN),
             g_dirty.size);
    if (!dirty_none(lo, hi)) {
        return false;
    }
    qemu_mutex_lock(&g_dirty.lock);
    max = dirty_core_newest(g_dirty.core.gen, g_dirty.core.gen_most,
                            first, last);
    qemu_mutex_unlock(&g_dirty.lock);
    *newest = MAX(*newest, (uint64_t)max);
    return true;
}

MemoryRegion *prospero_dirty_ram(void)
{
    return g_dirty.ram;
}

bool prospero_dirty_take(uint8_t *host, uint64_t n, hwaddr gpa)
{
    uint64_t first = (host - (uint8_t *)memory_region_get_ram_ptr(g_dirty.ram))
                     >> DIRTY_PAGE_BITS, i;
    static uint8_t *was;                /* only the recorder comes here */
    bool ok, any = false;

    if (!whpx_enabled()) {
        return true;                    /* qtest: there are no vCPUs */
    }
    if (n > DIRTY_TAKE || (gpa >> DIRTY_PAGE_BITS) + n > g_dirty.ngone) {
        return false;
    }
    was = was ? was : g_malloc(DIRTY_TAKE * DIRTY_PAGE);
    memcpy(was, host, n * DIRTY_PAGE);
    qemu_mutex_lock(&g_dirty.lock);
    dirty_settle(first, first + n - 1u, false);
    ok = dirty_core_ask(&g_dirty.core, first, first + n, gpa,
                        g_dirty.core.epoch + 1, &any);
    g_dirty.core.epoch += any;
    if (ok) {
        g_rw_lock_writer_lock(&g_dirty.map);
        ok = whpx_ram_take(gpa, n * DIRTY_PAGE);
        if (ok) {
            bitmap_set(g_dirty.gone, gpa >> DIRTY_PAGE_BITS, n);
            g_dirty.away += n;
        }
        g_rw_lock_writer_unlock(&g_dirty.map);
    }
    if (ok && memcmp(was, host, n * DIRTY_PAGE)) {
        /* Nobody will hear of what was written after the question. */
        g_dirty.core.epoch++;
        for (i = 0; i < n; i++) {
            dirty_core_mark(&g_dirty.core, first + i, g_dirty.core.epoch, true);
        }
        prospero_dirty_give(host, n, gpa);
        ok = false;
    }
    qemu_mutex_unlock(&g_dirty.lock);
    return ok;
}

void prospero_dirty_give(uint8_t *host, uint64_t n, hwaddr gpa)
{
    if (!whpx_enabled()) {
        return;
    }
    g_rw_lock_writer_lock(&g_dirty.map);
    if (!whpx_ram_give(host, gpa, n * DIRTY_PAGE)) {
        error_report("prospero-dirty: guest memory 0x%" PRIx64 " cannot be "
                     "mapped again", (uint64_t)gpa);
        abort();                        /* the guest would run into nothing */
    }
    bitmap_clear(g_dirty.gone, gpa >> DIRTY_PAGE_BITS, n);
    g_dirty.away -= n;
    g_rw_lock_writer_unlock(&g_dirty.map);
}

static const ProsperoDirtyOps dirty_ops = {
    .own = dirty_own,
    .foreign = dirty_foreign,
    .now = dirty_now,
    .fast_init = dirty_fast_init,
    .fast_clean = dirty_fast_clean,
    .exact_cached = dirty_exact_cached,
    .sync = dirty_sync,
    .signal = dirty_signal,
    .use_rounds = dirty_use_rounds,
    .latch = dirty_latch,
    .work = dirty_work,
    .join = dirty_join,
    .exact = dirty_set_exact,
    .waited = dirty_waited,
};

/* PROSPERO_STALL_LOG=1: report main loop stalls over half a second. */
static QEMUTimer *stall_timer;

#ifdef _WIN32
extern int prospero_bql_owner;
extern int64_t prospero_bql_since;

/*
 * Name the code that has kept the BQL for over 0.7 s: the holder's RIP and the
 * return addresses on its stack, as offsets into the executable (addr2line
 * wants the image base added). Printed again every 2 s while it lasts.
 */
static void stall_report(int tid, int64_t held_ms)
{
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                          THREAD_QUERY_INFORMATION, FALSE, tid);
    uintptr_t base = (uintptr_t)GetModuleHandle(NULL);
    const IMAGE_NT_HEADERS *nt = (const void *)(base +
        ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    uintptr_t code = base + nt->OptionalHeader.BaseOfCode;
    uintptr_t end = code + nt->OptionalHeader.SizeOfCode;
    static uint64_t stack[1024];
    CONTEXT ctx = { .ContextFlags = CONTEXT_CONTROL };
    SIZE_T got = 0;
    GString *out;
    unsigned i, n = 0;

    if (!t) {
        return;
    }
    /* Nothing between suspend and resume may take a lock or allocate. */
    if (SuspendThread(t) == (DWORD)-1) {
        CloseHandle(t);
        return;
    }
    if (GetThreadContext(t, &ctx)) {
        SIZE_T want = sizeof(stack);

        while (want >= 512 && !ReadProcessMemory(GetCurrentProcess(),
                   (const void *)(uintptr_t)ctx.Rsp, stack, want, &got)) {
            want /= 2;
            got = 0;
        }
    }
    ResumeThread(t);
    CloseHandle(t);

    out = g_string_new(NULL);
    for (i = 0; i < got / 8 && n < 40; i++) {
        if (stack[i] >= code && stack[i] < end) {
            g_string_append_printf(out, " %" PRIx64, stack[i] - base);
            n++;
        }
    }
    qemu_log("prospero-stall: BQL held %" PRId64 " ms by thread %d rip=%s%" PRIx64
             " stack:%s\n", held_ms, tid,
             ctx.Rip >= code && ctx.Rip < end ? "+" : "",
             ctx.Rip >= code && ctx.Rip < end ? (uint64_t)ctx.Rip - base
                                              : (uint64_t)ctx.Rip, out->str);
    g_string_free(out, TRUE);
}

static void *stall_watch(void *opaque)
{
    /* PROSPERO_STALL_HELD_MS=10: also the short ones (sound has 5 ms) */
    const char *e = getenv("PROSPERO_STALL_HELD_MS");
    int64_t since = 0, next = 0, first = e && atoi(e) > 0 ? atoi(e) : 700;

    for (;;) {
        int64_t s, held;
        int tid;

        g_usleep(MIN(first / 5 + 1, 100) * 1000);
        s = qatomic_read(&prospero_bql_since);
        tid = qatomic_read(&prospero_bql_owner);
        if (!s || !tid) {
            continue;
        }
        held = (get_clock_realtime() - s) / SCALE_MS;
        if (s != since) {
            since = s;
            next = first;
        }
        if (held >= next) {
            stall_report(tid, held);
            next = held + 2000;
        }
    }
    return NULL;
}
#endif

static void stall_tick(void *opaque)
{
    static int64_t last;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    if (last && now - last > 600) {
        qemu_log("prospero-stall: main loop late by %" PRId64 " ms\n",
                 now - last - 100);
    }
    last = now;
    timer_mod(stall_timer, now + 100);
}

void prospero_dirty_init(MemoryRegion *ram)
{
    const char *e = getenv("PROSPERO_DIRTY_TRACK");

    if (getenv("PROSPERO_STALL_LOG") && !stall_timer) {
        stall_timer = timer_new_ms(QEMU_CLOCK_REALTIME, stall_tick, NULL);
        stall_tick(NULL);
#ifdef _WIN32
        {
            static QemuThread th;

            qemu_thread_create(&th, "stall-watch", stall_watch, NULL,
                               QEMU_THREAD_DETACHED);
        }
#endif
    }

    if ((e && !strcmp(e, "0")) || prospero_dirty_ops || !ram ||
        !memory_region_is_ram(ram) ||
        !QEMU_IS_ALIGNED(memory_region_get_ram_addr(ram), DIRTY_ALIGN) ||
        !(tcg_enabled() || qtest_enabled() || (whpx_enabled() && whpx_dirty_tracking()))) {
        return;
    }
    g_dirty.ram = ram;
    g_dirty.size = memory_region_size(ram);
    /* 4 bytes per page; pages of the table are only touched when used. */
    g_dirty.core.gen = g_try_malloc0_n(g_dirty.size >> DIRTY_PAGE_BITS,
                                  sizeof(*g_dirty.core.gen));
    g_dirty.core.vcpu = g_try_malloc0_n(g_dirty.size >> DIRTY_PAGE_BITS,
                                        sizeof(*g_dirty.core.vcpu));
    g_dirty.core.other = g_try_malloc0_n(g_dirty.size >> DIRTY_PAGE_BITS,
                                         sizeof(*g_dirty.core.other));
    g_dirty.core.pages = g_dirty.size >> DIRTY_PAGE_BITS;
    g_dirty.core.asked = g_try_malloc0_n(DIV_ROUND_UP(g_dirty.core.pages,
                                                      DIRTY_BLOCK),
                                         sizeof(*g_dirty.core.asked));
    g_dirty.core.gen_most = g_try_malloc0_n(DIV_ROUND_UP(g_dirty.core.pages,
                                                      DIRTY_BLOCK),
                                         sizeof(*g_dirty.core.gen_most));
    g_dirty.core.vcpu_most = g_try_malloc0_n(DIV_ROUND_UP(g_dirty.core.pages,
                                                      DIRTY_BLOCK),
                                         sizeof(*g_dirty.core.vcpu_most));
    if (!g_dirty.core.gen || !g_dirty.core.vcpu || !g_dirty.core.asked ||
        !g_dirty.core.other || !g_dirty.core.gen_most || !g_dirty.core.vcpu_most) {
        return;
    }
    g_dirty.core.ask = dirty_ask;
    g_dirty.core.round = g_dirty.core.epoch = 1;
    e = getenv("PROSPERO_DIRTY_ROUNDS");
    g_dirty.no_rounds = e && !strcmp(e, "0");
    /* Writes of the host GPU then leave a kept buffer valid, as with WHPX. */
    e = getenv("PROSPERO_DIRTY_NO_VCPU");
    g_dirty.no_vcpu = e && !strcmp(e, "1");
    g_dirty.ngone = (g_dirty.size + 8 * GiB) >> DIRTY_PAGE_BITS;
    g_dirty.gone = bitmap_new(g_dirty.ngone);
    g_rw_lock_init(&g_dirty.map);
    qemu_mutex_init(&g_dirty.lock);
    memory_region_set_log(ram, true, DIRTY_MEMORY_VGA);
    prospero_dirty_ops = &dirty_ops;
    qemu_log("prospero-dirty: tracking guest writes to %" PRIu64 " MiB\n",
             g_dirty.size / MiB);
}
