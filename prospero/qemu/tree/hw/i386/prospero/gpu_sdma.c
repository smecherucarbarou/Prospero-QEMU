/*
 * Native SDMA queues of the Prospero GPU (two engines, ten queues each).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register map: Linux sdma_v5_0 (Navi10) with SDMA0 at dword 0x1260 and SDMA1
 * at 0x1860.  Evidence that 07.00 uses it: at boot the kernel programs, on
 * both engines, the PAGE queue's DOORBELL, MINOR_PTR_UPDATE, RPTR/WPTR,
 * RB_BASE (0xf8005dc000 / 0xf8005e0000), RPTR_ADDR and WPTR_POLL_ADDR at
 * exactly those offsets, and RB_CNTL for GFX, PAGE and every RLC queue.
 *
 * Doorbells: DOORBELL_OFFSET is used when programmed.  The boot trace never
 * writes it, but right after programming the two PAGE queues the kernel rings
 * doorbells 0x400 and 0x408 with WPTR 0; those are therefore routed to the
 * PAGE queues of engine 0 and 1.  That routing is INFERRED, and no non-empty
 * native submission has been observed yet.
 *
 * Packets follow the public SDMA 5.0 format.  An unsupported packet or a
 * faulting access stops the queue there: RPTR does not advance and no fence or
 * interrupt is produced.  TMZ, sub-window/tiled copies, register writes and
 * register polls (other than the HDP flush handshake) are not implemented.
 * Queue progress is not migrated.
 */
#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/i386/prospero.h"
#include "gpu_dirty.h"
#include "gpu_cp.h"
#include "gpu_sdma.h"

#define N_ENGINES       2u
#define N_QUEUES        10u
#define QUEUE_STRIDE    0x60u
#define FIRST_QUEUE     0x80u
#define PAGE_QUEUE      1u

/* registers relative to the queue's RB_CNTL */
#define Q_RB_CNTL       0x00u
#define Q_RB_BASE       0x01u
#define Q_RPTR          0x03u
#define Q_WPTR          0x05u
#define Q_RPTR_ADDR_HI  0x08u
#define Q_RPTR_ADDR_LO  0x09u
#define Q_DOORBELL_OFF  0x2bu

#define MAX_PACKETS     4096u
#define MAX_IB_DWORDS   (1u << 20)
#define SDMA_INDIRECT_WORDS 6u
#define COPY_CHUNK      4096u

enum {
    SDMA_NOP = 0, SDMA_COPY = 1, SDMA_WRITE = 2, SDMA_INDIRECT = 4,
    SDMA_FENCE = 5, SDMA_TRAP = 6, SDMA_POLL_REGMEM = 8, SDMA_COND_EXE = 9,
    SDMA_CONSTANT_FILL = 11, SDMA_PTEPDE = 12, SDMA_TIMESTAMP = 13,
    SDMA_PRE_EXE = 15, SDMA_GCR = 17,
};

static const uint32_t engine_base[N_ENGINES] = { 0x1260u, 0x1860u };

typedef struct SdmaQueue {
    bool ib_active;
    uint64_t ib_base;
    uint32_t ib_pos, ib_dwords;
    uint8_t ib_vmid;
    uint32_t ib_packet_bytes;       /* size of the INDIRECT packet */
    bool polling;
    uint32_t polls_left;
    int64_t retry_at;
    char blocker[96];
} SdmaQueue;

struct ProsperoGpuSdma {
    ProsperoGpuEngine *eng;
    QEMUTimer *timer;
    SdmaQueue q[N_ENGINES][N_QUEUES];
    uint64_t packets;
};

/* Execution results for one packet */
typedef enum SdmaResult {
    SDMA_OK,
    SDMA_WAIT,
    SDMA_FAULT,
} SdmaResult;

static uint32_t queue_reg(uint32_t eng, uint32_t queue, uint32_t reg)
{
    return engine_base[eng] + FIRST_QUEUE + queue * QUEUE_STRIDE + reg;
}

static uint64_t reg64(const uint32_t *r, uint32_t lo)
{
    return (uint64_t)r[lo] | ((uint64_t)r[lo + 1] << 32);
}

static SdmaResult queue_fault(ProsperoGpuSdma *s, uint32_t eng, uint32_t n,
                              const char *why, uint32_t header)
{
    SdmaQueue *q = &s->q[eng][n];
    char msg[sizeof(q->blocker)];

    snprintf(msg, sizeof(msg), "%s (header 0x%08x)", why, header);
    if (strcmp(q->blocker, msg)) {
        g_strlcpy(q->blocker, msg, sizeof(q->blocker));
        qemu_log_mask(LOG_UNIMP, "prospero-sdma%u q%u stopped: %s\n",
                      eng, n, msg);
    }
    return SDMA_FAULT;
}

static bool rw(ProsperoGpuSdma *s, uint8_t vmid, uint64_t va, void *buf,
               uint32_t len, bool wr)
{
    return prospero_cp_mem_rw(s->eng->cp, vmid, va, buf, len, wr);
}

static bool compare_poll(uint32_t func, uint32_t v, uint32_t ref)
{
    switch (func) {
    case 0: return true;
    case 1: return v < ref;
    case 2: return v <= ref;
    case 3: return v == ref;
    case 4: return v != ref;
    case 5: return v >= ref;
    case 6: return v > ref;
    default: return false;
    }
}

static uint32_t packet_dwords(uint32_t header)
{
    switch (header & 0xffu) {
    case SDMA_NOP: return 1u + ((header >> 16) & 0x3fffu);
    case SDMA_COPY: return 7;
    case SDMA_WRITE: return 4;              /* plus the data */
    case SDMA_INDIRECT: return SDMA_INDIRECT_WORDS;
    case SDMA_FENCE: return 4;
    case SDMA_TRAP: return 2;
    case SDMA_POLL_REGMEM: return 6;
    case SDMA_COND_EXE: return 5;
    case SDMA_CONSTANT_FILL: return 5;
    case SDMA_PTEPDE: return 10;
    case SDMA_TIMESTAMP: return 3;
    case SDMA_PRE_EXE: return 2;
    case SDMA_GCR: return 5;
    default: return 0;
    }
}

/*
 * Execute the packet whose fixed part is p[]. `data_va` is where the inline
 * data of a WRITE starts. *skip receives extra dwords to pass over.
 */
static SdmaResult exec_packet(ProsperoGpuSdma *s, uint32_t eng, uint32_t n,
                              uint8_t vmid, const uint32_t *p,
                              const uint32_t *inline_data, uint32_t *skip)
{
    SdmaQueue *q = &s->q[eng][n];
    uint32_t op = p[0] & 0xffu, sub = (p[0] >> 8) & 0xffu;
    uint64_t addr = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
    uint8_t buf[COPY_CHUNK];
    uint32_t i;

    switch (op) {
    case SDMA_NOP:
    case SDMA_PRE_EXE:
    case SDMA_GCR:                      /* memory is already coherent */
        return SDMA_OK;
    case SDMA_COPY: {
        uint64_t src = (uint64_t)p[3] | ((uint64_t)p[4] << 32);
        uint64_t dst = (uint64_t)p[5] | ((uint64_t)p[6] << 32);
        uint32_t left = (p[1] & 0x3fffffu) + 1u;

        /* linear only: no TMZ, broadcast or backwards copies, no swaps */
        if (sub != 0 || (p[0] & 0x0a0c0000u) || p[2]) {
            return queue_fault(s, eng, n, "unsupported copy", p[0]);
        }
        while (left) {
            uint32_t len = MIN(left, COPY_CHUNK);
            if (!rw(s, vmid, src, buf, len, false) ||
                !rw(s, vmid, dst, buf, len, true)) {
                return queue_fault(s, eng, n, "copy fault", p[0]);
            }
            src += len;
            dst += len;
            left -= len;
        }
        return SDMA_OK;
    }
    case SDMA_WRITE: {
        uint32_t count = (p[3] & 0xfffffu) + 1u;

        if (sub != 0) {
            return queue_fault(s, eng, n, "unsupported write", p[0]);
        }
        /*
         * perf-max: write in chunks of up to COPY_CHUNK bytes.  If a chunk
         * fails, replay it dword by dword so the same bytes land in memory
         * before the same "write fault" (same faulting dword) as before.
         */
        for (i = 0; i < count; ) {
            uint32_t k, cnt = MIN(count - i, COPY_CHUNK / 4u);
            for (k = 0; k < cnt; k++) {
                stl_le_p(buf + k * 4u, inline_data[i + k]);
            }
            if (!rw(s, vmid, addr + i * 4ULL, buf, cnt * 4u, true)) {
                for (k = 0; k < cnt; k++) {
                    uint8_t raw[4];
                    stl_le_p(raw, inline_data[i + k]);
                    if (!rw(s, vmid, addr + (i + k) * 4ULL, raw, 4, true)) {
                        return queue_fault(s, eng, n, "write fault", p[0]);
                    }
                }
            }
            i += cnt;
        }
        return SDMA_OK;
    }
    case SDMA_FENCE:
        stl_le_p(buf, p[3]);
        if (!rw(s, vmid, addr, buf, 4, true)) {
            return queue_fault(s, eng, n, "fence fault", p[0]);
        }
        return SDMA_OK;
    case SDMA_TRAP:
        /* IH client 8/9 = SDMA0/1, source 224 = SDMA_TRAP */
        prospero_gpu_ih_push_ex(s->eng, 8 + eng, 224, n, vmid,
                                p[1] & 0x0fffffffu);
        return SDMA_OK;
    case SDMA_POLL_REGMEM: {
        uint32_t func = (p[0] >> 28) & 7u, value;
        bool memory = p[0] >> 31;
        uint32_t retries = (p[5] >> 16) & 0xfffu;

        if (p[0] & (1u << 26)) {
            return SDMA_OK;             /* HDP flush request/done pair */
        }
        if (!memory) {
            return queue_fault(s, eng, n, "register poll", p[0]);
        }
        if (!rw(s, vmid, addr & ~3ULL, buf, 4, false)) {
            return queue_fault(s, eng, n, "poll fault", p[0]);
        }
        value = ldl_le_p(buf);
        if (compare_poll(func, value & p[4], p[3] & p[4])) {
            q->polling = false;
            prospero_dirty_signal();
            return SDMA_OK;
        }
        if (!q->polling) {
            q->polling = true;
            q->polls_left = retries;
        } else if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < q->retry_at) {
            /* A doorbell or another queue's timer got here before the retry
             * interval elapsed: an extra look is free, not a retry. */
            return SDMA_WAIT;
        }
        if (retries != 0xfffu) {        /* 0xfff means retry forever */
            if (!q->polls_left) {
                q->polling = false;
                return queue_fault(s, eng, n, "poll timed out", p[0]);
            }
            q->polls_left--;
        }
        /* one interval unit is approximated as 100 ns, at least 10 us */
        q->retry_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      MAX(10000, (int64_t)(p[5] & 0xffffu) * 100);
        return SDMA_WAIT;
    }
    case SDMA_COND_EXE:
        if (!rw(s, vmid, addr & ~3ULL, buf, 4, false)) {
            return queue_fault(s, eng, n, "cond_exe fault", p[0]);
        }
        if (ldl_le_p(buf) != p[3]) {
            *skip = p[4] & 0x3fffu;
        }
        return SDMA_OK;
    case SDMA_CONSTANT_FILL: {
        uint32_t size = p[0] >> 30;
        uint32_t left = (p[4] & 0x3fffffu) + 1u;
        uint8_t pattern[4];

        if (size != 0 && size != 2) {
            return queue_fault(s, eng, n, "unsupported fill size", p[0]);
        }
        if (size == 2) {
            left = ROUND_UP(left, 4u);
        }
        stl_le_p(pattern, p[3]);
        for (i = 0; i < COPY_CHUNK; i++) {
            buf[i] = pattern[size == 2 ? i & 3u : 0];
        }
        while (left) {
            uint32_t len = MIN(left, COPY_CHUNK);
            if (!rw(s, vmid, addr, buf, len, true)) {
                return queue_fault(s, eng, n, "fill fault", p[0]);
            }
            addr += len;
            left -= len;
        }
        return SDMA_OK;
    }
    case SDMA_PTEPDE: {
        uint64_t flags = (uint64_t)p[3] | ((uint64_t)p[4] << 32);
        uint64_t value = (uint64_t)p[5] | ((uint64_t)p[6] << 32);
        uint64_t incr = (uint64_t)p[7] | ((uint64_t)p[8] << 32);
        uint32_t count = (p[9] & 0x7ffffu) + 1u;

        if (sub != 0) {
            return queue_fault(s, eng, n, "unsupported PTE/PDE op", p[0]);
        }
        for (i = 0; i < count; i++) {
            uint8_t raw[8];
            stq_le_p(raw, (value + i * incr) | flags);
            if (!rw(s, vmid, addr + i * 8ULL, raw, 8, true)) {
                return queue_fault(s, eng, n, "PTE write fault", p[0]);
            }
        }
        return SDMA_OK;
    }
    case SDMA_TIMESTAMP: {
        uint8_t raw[8];

        if (sub != 1 && sub != 2) {     /* GET_LOCAL / GET_GLOBAL */
            return queue_fault(s, eng, n, "unsupported timestamp op", p[0]);
        }
        stq_le_p(raw, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10);
        if (!rw(s, vmid, addr, raw, 8, true)) {
            return queue_fault(s, eng, n, "timestamp fault", p[0]);
        }
        return SDMA_OK;
    }
    default:
        return queue_fault(s, eng, n, "unsupported packet", p[0]);
    }
}

static bool retire(ProsperoGpuSdma *s, uint32_t eng, uint32_t n, uint64_t rptr,
                   uint32_t cntl)
{
    uint32_t *r = s->eng->r;
    uint32_t reg = queue_reg(eng, n, Q_RPTR);

    r[reg] = rptr;
    r[reg + 1] = rptr >> 32;
    if (cntl & (1u << 12)) {            /* RPTR_WRITEBACK_ENABLE */
        uint64_t wb = ((uint64_t)r[queue_reg(eng, n, Q_RPTR_ADDR_HI)] << 32) |
                      (r[queue_reg(eng, n, Q_RPTR_ADDR_LO)] & ~3u);
        uint8_t raw[8];
        stq_le_p(raw, rptr);
        if (wb && !rw(s, (cntl >> 24) & 0xfu, wb, raw, 8, true)) {
            queue_fault(s, eng, n, "RPTR write-back fault", 0);
            return false;
        }
    }
    return true;
}

/*
 * perf-max: fetch 'count' dwords starting at dword 'index' of the packet at
 * 'pos', bulk-reading each wrap-free run.  On any failure the whole range is
 * re-read dword by dword, so the failing access is the same as before.
 * Result is in host order.
 */
static bool sdma_fetch_dwords(ProsperoGpuSdma *s, uint8_t vmid, uint64_t stream,
                              uint64_t pos, bool ib, uint32_t size,
                              uint32_t index, uint32_t count, uint32_t *out)
{
    uint32_t done = 0, i;

    while (done < count) {
        uint64_t at = pos + (uint64_t)(index + done) * 4ULL;
        uint32_t nd = count - done;

        if (!ib) {
            at &= size - 1u;
            nd = MIN(nd, (size - (uint32_t)at) / 4u);
        }
        if (!rw(s, vmid, stream + at, out + done, nd * 4u, false)) {
            for (i = 0; i < count; i++) {
                uint64_t a = pos + (uint64_t)(index + i) * 4ULL;
                if (!ib) {
                    a &= size - 1u;
                }
                if (!rw(s, vmid, stream + a, &out[i], 4, false)) {
                    return false;
                }
            }
            break;
        }
        done += nd;
    }
    for (i = 0; i < count; i++) {
        out[i] = le32_to_cpu(out[i]);
    }
    return true;
}

static uint32_t *sdma_data_buf;     /* perf-max: reused WRITE payload buffer */
static uint32_t sdma_data_cap;

static void run_queue(ProsperoGpuSdma *s, uint32_t eng, uint32_t n)
{
    SdmaQueue *q = &s->q[eng][n];
    const uint32_t *r = s->eng->r;
    uint32_t cntl = r[queue_reg(eng, n, Q_RB_CNTL)];
    uint32_t log = (cntl >> 1) & 0x1fu;
    uint8_t ring_vmid = (cntl >> 24) & 0xfu;
    uint64_t base = reg64(r, queue_reg(eng, n, Q_RB_BASE)) << 8;
    uint64_t rptr = reg64(r, queue_reg(eng, n, Q_RPTR));
    uint64_t wptr = reg64(r, queue_reg(eng, n, Q_WPTR));
    uint32_t *data = NULL;   /* perf-max: points at static sdma_data_buf */
    uint32_t size, budget;

    if (!(cntl & 1u) || !base || rptr == wptr) {
        return;
    }
    if (log < 4 || log > 20) {
        queue_fault(s, eng, n, "bad ring size", cntl);
        return;
    }
    size = 4u << log;
    if (((rptr | wptr) & 3u) || wptr < rptr || wptr - rptr > size) {
        queue_fault(s, eng, n, "inconsistent ring pointers", cntl);
        return;
    }
    q->blocker[0] = 0;
    if (!prospero_gpu_cp_settle(s->eng->cp)) {
        queue_fault(s, eng, n, "render target write-back failed", cntl);
        return;
    }

    for (budget = 0; rptr < wptr && budget < MAX_PACKETS; budget++) {
        uint64_t stream, pos, avail;
        uint32_t p[10] = { 0 }, words, total, skip = 0;
        uint8_t vmid;
        SdmaResult res;

        if (q->ib_active && q->ib_pos >= q->ib_dwords) {
            q->ib_active = false;
            rptr += q->ib_packet_bytes;
            if (!retire(s, eng, n, rptr, cntl)) {
                return;
            }
            continue;
        }
        vmid = q->ib_active ? q->ib_vmid : ring_vmid;
        stream = q->ib_active ? q->ib_base : base;
        pos = q->ib_active ? (uint64_t)q->ib_pos * 4u : rptr;
        avail = q->ib_active ? q->ib_dwords - q->ib_pos : (wptr - rptr) / 4u;

        /* perf-max: bulk header/payload fetch (see sdma_fetch_dwords) */
        if (!sdma_fetch_dwords(s, vmid, stream, pos, q->ib_active, size,
                               0, 1, &p[0])) {
            queue_fault(s, eng, n, "command fetch fault", 0);
            return;
        }
        words = packet_dwords(p[0]);
        if (!words || words > avail) {
            queue_fault(s, eng, n, words ? "truncated packet"
                                         : "unsupported packet", p[0]);
            return;
        }
        if ((p[0] & 0xffu) != SDMA_NOP && MIN(words, 10u) > 1) {
            if (!sdma_fetch_dwords(s, vmid, stream, pos, q->ib_active, size,
                                   1, MIN(words, 10u) - 1, &p[1])) {
                queue_fault(s, eng, n, "command fetch fault", p[0]);
                return;
            }
        }
        total = words;
        if ((p[0] & 0xffu) == SDMA_WRITE) {
            uint32_t count = (p[3] & 0xfffffu) + 1u;
            if (count > avail - words) {
                queue_fault(s, eng, n, "truncated write", p[0]);
                return;
            }
            if (count > sdma_data_cap) {
                sdma_data_buf = g_realloc(sdma_data_buf,
                                          count * sizeof(uint32_t));
                sdma_data_cap = count;
            }
            data = sdma_data_buf;
            if (!sdma_fetch_dwords(s, vmid, stream, pos, q->ib_active, size,
                                   words, count, data)) {
                queue_fault(s, eng, n, "command fetch fault", p[0]);
                return;
            }
            total += count;
        }

        if ((p[0] & 0xffu) == SDMA_INDIRECT) {
            uint64_t ib = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
            if (q->ib_active || !p[3] || p[3] > MAX_IB_DWORDS || (ib & 3u)) {
                queue_fault(s, eng, n, "bad indirect buffer", p[0]);
                return;
            }
            q->ib_active = true;
            q->ib_base = ib;
            q->ib_pos = 0;
            q->ib_dwords = p[3];
            q->ib_vmid = ring_vmid ? ring_vmid : (p[0] >> 16) & 0xfu;
            q->ib_packet_bytes = words * 4u;
            continue;
        }

        res = exec_packet(s, eng, n, vmid, p, data, &skip);
        if (res == SDMA_WAIT) {
            int64_t at = q->retry_at;
            if (!timer_pending(s->timer) ||
                timer_expire_time_ns(s->timer) > at) {
                timer_mod(s->timer, at);
            }
            return;
        }
        if (res == SDMA_FAULT) {
            return;
        }
        s->packets++;
        total = MIN((uint64_t)total + skip, avail);
        if (q->ib_active) {
            q->ib_pos += total;
        } else {
            rptr += total * 4ULL;
            if (!retire(s, eng, n, rptr, cntl)) {
                return;
            }
        }
    }
    if (rptr < wptr) {                  /* budget exhausted: continue later */
        q->retry_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000;
        timer_mod(s->timer, q->retry_at);
        q->polling = false;
    }
}

static void sdma_tick(void *opaque)
{
    ProsperoGpuSdma *s = opaque;
    uint32_t eng, n;

    for (eng = 0; eng < N_ENGINES; eng++) {
        for (n = 0; n < N_QUEUES; n++) {
            run_queue(s, eng, n);
        }
    }
}

void prospero_gpu_sdma_write(ProsperoGpuSdma *s, uint32_t off)
{
    uint32_t idx = off / 4u, eng;

    for (eng = 0; eng < N_ENGINES; eng++) {
        uint32_t first = engine_base[eng] + FIRST_QUEUE;
        uint32_t rel, n, reg;

        if (idx < first || idx >= first + N_QUEUES * QUEUE_STRIDE) {
            continue;
        }
        rel = idx - first;
        n = rel / QUEUE_STRIDE;
        reg = rel % QUEUE_STRIDE;
        if (reg == Q_RB_BASE || reg == Q_RB_BASE + 1 ||
            reg == Q_RPTR || reg == Q_RPTR + 1) {
            s->q[eng][n].ib_active = false;
            s->q[eng][n].polling = false;
        }
        if (reg == Q_RB_CNTL || reg == Q_WPTR) {
            run_queue(s, eng, n);
        }
    }
}

void prospero_gpu_sdma_doorbell(ProsperoGpuSdma *s, uint32_t off,
                                uint64_t value, unsigned size)
{
    uint32_t *r = s->eng->r;
    uint32_t eng, n;

    if (size != 8) {
        return;
    }
    for (eng = 0; eng < N_ENGINES; eng++) {
        for (n = 0; n < N_QUEUES; n++) {
            uint32_t programmed = r[queue_reg(eng, n, Q_DOORBELL_OFF)] &
                                  0x0ffffffcu;
            uint32_t reg = queue_reg(eng, n, Q_WPTR);
            bool match = programmed ? programmed == off
                         : n == PAGE_QUEUE && off == 0x400u + eng * 8u;

            if (!match || !(r[queue_reg(eng, n, Q_RB_CNTL)] & 1u)) {
                continue;
            }
            r[reg] = value;
            r[reg + 1] = value >> 32;
            run_queue(s, eng, n);
        }
    }
}

void prospero_gpu_sdma_reset(ProsperoGpuSdma *s)
{
    timer_del(s->timer);
    memset(s->q, 0, sizeof(s->q));
    s->packets = 0;
}

ProsperoGpuSdma *prospero_gpu_sdma_create(ProsperoGpuEngine *eng)
{
    ProsperoGpuSdma *s = g_new0(ProsperoGpuSdma, 1);

    s->eng = eng;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sdma_tick, s);
    return s;
}

static int sdma_queue_post_load(void *opaque, int version_id)
{
    SdmaQueue *q = opaque;

    q->blocker[sizeof(q->blocker) - 1] = '\0';
    if (q->ib_active &&
        (!q->ib_dwords || q->ib_dwords > MAX_IB_DWORDS ||
         q->ib_pos > q->ib_dwords || q->ib_vmid > 15 ||
         (q->ib_base & 3u) || q->ib_packet_bytes != SDMA_INDIRECT_WORDS * 4u)) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_sdma_queue = {
    .name = "prospero-gpu-sdma/queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sdma_queue_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(ib_active, SdmaQueue),
        VMSTATE_UINT64(ib_base, SdmaQueue),
        VMSTATE_UINT32(ib_pos, SdmaQueue),
        VMSTATE_UINT32(ib_dwords, SdmaQueue),
        VMSTATE_UINT8(ib_vmid, SdmaQueue),
        VMSTATE_UINT32(ib_packet_bytes, SdmaQueue),
        VMSTATE_BOOL(polling, SdmaQueue),
        VMSTATE_UINT32(polls_left, SdmaQueue),
        VMSTATE_INT64(retry_at, SdmaQueue),
        VMSTATE_BUFFER_UNSAFE(blocker, SdmaQueue, 0,
                              sizeof_field(SdmaQueue, blocker)),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_prospero_gpu_sdma = {
    .name = "prospero-gpu-sdma",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_2DARRAY(q, ProsperoGpuSdma, N_ENGINES, N_QUEUES, 1,
                               vmstate_sdma_queue, SdmaQueue),
        VMSTATE_TIMER_PTR(timer, ProsperoGpuSdma),
        VMSTATE_UINT64(packets, ProsperoGpuSdma),
        VMSTATE_END_OF_LIST()
    },
};
