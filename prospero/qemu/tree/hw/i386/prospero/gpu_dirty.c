/* SPDX-License-Identifier: GPL-2.0-or-later */
/* perf-max: guest write tracking (see gpu_dirty.h). */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitmap.h"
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

#define DIRTY_PAGE_BITS 12
#define DIRTY_PAGE      (1u << DIRTY_PAGE_BITS)
#define DIRTY_CHUNK     16384u          /* pages per hypervisor query */
/* The snapshot helper rounds its range out to words of 4 KiB pages (x86). */
#define DIRTY_ALIGN     (64ull * DIRTY_PAGE)

static struct {
    MemoryRegion *ram;
    uint64_t size;
    uint32_t *gen;              /* last write epoch of each RAM page */
    uint32_t epoch;
    QemuMutex lock;
} g_dirty;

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
    epoch = g_dirty.epoch + 1;

    if (whpx_enabled()) {
        for (i = first; i <= last && ok; i += DIRTY_CHUNK) {
            uint64_t bm[DIRTY_CHUNK / 64], n = MIN(last - i + 1, DIRTY_CHUNK);
            uint64_t w;

            memset(bm, 0, DIV_ROUND_UP(n, 64) * 8);
            ok = whpx_query_dirty_bitmap(gpa + ((i - first) << DIRTY_PAGE_BITS),
                                         n << DIRTY_PAGE_BITS, bm);
            for (w = 0; ok && w < DIV_ROUND_UP(n, 64); w++) {
                uint64_t bits = bm[w];

                while (bits) {
                    uint64_t page = i + w * 64 + ctz64(bits);

                    bits &= bits - 1;
                    if (page <= last) {
                        g_dirty.gen[page] = epoch;
                        any = true;
                        *guest = true;
                    }
                }
            }
        }
    }

    /*
     * Host writes. The snapshot clears whole bitmap words, so every page of
     * the rounded range has to be recorded, not just the caller's.
     */
    lo = QEMU_ALIGN_DOWN(first << DIRTY_PAGE_BITS, DIRTY_ALIGN);
    hi = MIN(QEMU_ALIGN_UP((last + 1) << DIRTY_PAGE_BITS, DIRTY_ALIGN),
             g_dirty.size);
    snap = physical_memory_snapshot_and_clear_dirty(mr, lo, hi - lo,
                                                    DIRTY_MEMORY_VGA);
    for (i = lo; i < hi; i += 64 * DIRTY_PAGE) {
        uint64_t end = MIN(i + 64 * DIRTY_PAGE, hi), a;

        if (!memory_region_snapshot_get_dirty(mr, snap, i, end - i)) {
            continue;
        }
        for (a = i; a < end; a += DIRTY_PAGE) {
            if (memory_region_snapshot_get_dirty(mr, snap, a, DIRTY_PAGE)) {
                g_dirty.gen[a >> DIRTY_PAGE_BITS] = epoch;
                any = true;
                if (!whpx_enabled()) {
                    *guest = true;      /* TCG: vCPU writes land here too */
                }
            }
        }
    }
    g_free(snap);

    if (any) {
        g_dirty.epoch = epoch;
    }
    for (i = first; i <= last; i++) {
        max = MAX(max, g_dirty.gen[i]);
        if (written && g_dirty.gen[i] > since) {
            set_bit(bit + (i - first), written);
        }
    }
    qemu_mutex_unlock(&g_dirty.lock);
    *newest = MAX(*newest, (uint64_t)max);
    return ok;
}

static const ProsperoDirtyOps dirty_ops = { .sync = dirty_sync };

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
    int64_t since = 0, next = 0;

    for (;;) {
        int64_t s, held;
        int tid;

        g_usleep(100 * 1000);
        s = qatomic_read(&prospero_bql_since);
        tid = qatomic_read(&prospero_bql_owner);
        if (!s || !tid) {
            continue;
        }
        held = (get_clock_realtime() - s) / SCALE_MS;
        if (s != since) {
            since = s;
            next = 700;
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
    g_dirty.gen = g_try_malloc0_n(g_dirty.size >> DIRTY_PAGE_BITS,
                                  sizeof(*g_dirty.gen));
    if (!g_dirty.gen) {
        return;
    }
    g_dirty.epoch = 1;
    qemu_mutex_init(&g_dirty.lock);
    memory_region_set_log(ram, true, DIRTY_MEMORY_VGA);
    prospero_dirty_ops = &dirty_ops;
    qemu_log("prospero-dirty: tracking guest writes to %" PRIu64 " MiB\n",
             g_dirty.size / MiB);
}
