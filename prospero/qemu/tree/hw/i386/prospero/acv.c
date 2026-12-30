/*
 * Prospero ACV (audio compute) control plane: host DMA engine and wave
 * command interface of the GC-resident audio coprocessor.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel ACM driver, slide 0):
 *  - register names and ACV_STATUS (dword 0xc1a0) field layout come from
 *    the "Dumping ACV info:" routine at 805eab50 (HOST_DMA_BUSY bit 0,
 *    HOST_DMA_READY bit 1, DMA_BUSY 5:2, WAVE_CMD_PENDING 6,
 *    INST_BOUNDS_ERR 8:7, HOST_XNACK_ERROR 9, XNACK_ERROR 11:10,
 *    VGPR_BOUNDS 13:12, LDS_BOUNDS 15:14, PENDING_SGPR_WRITES 16,
 *    HOST_DMA_FIFO_SIZE 20:17, WAVE_BUSY 22:21, WAVE_STATUS 24:23);
 *  - sceAcvHwStartWave (805edf30), called from the /dev/acm open path,
 *    programs ACV_VMID (0xceed), the wave control 0xcec0+w (0x47|..),
 *    the wave descriptor 0xc180+w, ACV_INST{0,1}_BASE/LIMIT
 *    (0xc193+w/0xc195+w) and the launch words 0xc182..0xc189; it then
 *    waits for HOST_DMA_READY, writes the host DMA descriptor
 *    0xc199 (source GPU VA lo), 0xc19a (hi), 0xc19b (bytes, 128-byte
 *    multiple), 0xc19c (wave << 26 | destination offset & 0x1ffe0), waits
 *    for HOST_DMA_BUSY to clear, issues the wave command 0xc192
 *    ((pc >> 4) & 0x3ff0 | wave << 3, command 0 = launch), waits for
 *    WAVE_CMD_PENDING to clear and finally clears bit 6 of 0xcec0+w;
 *  - the dump routine halts (command 1) and resumes (command 4) a wave
 *    around its register dump; the field builders are 805ed950 (descriptor
 *    and launch words), 805edcc0 (DMA descriptor) and 805edd40 (command).
 *  - The source the kernel DMAs is the 480-byte RDNA program embedded at
 *    817abbe0 (817ab9f0 on the other revision), copied into the ACV
 *    aperture mapped for VMID ACV_VMID.
 *
 *  - c182..c189 are the wave's initial s0..s7: StartWave writes s[4:5] =
 *    0x7_ff000000, the GPU VA of the kernel's ACV aperture (805edde7), and
 *    the program uses s[4:5] as its memory base and s0..s3 as queue
 *    pointers.
 *  - Host interrupts: the ACM registers gbase_register_interrupt_handler(
 *    client 0x1a, source = wave, 805edc40) at descriptor setup (805eda86).
 *    The handler takes the IV context dword: bits 27:26 = type (0: wave
 *    started -> 805edb90 sets the wave state 1 -> 2 and wakes StartWave's
 *    cv_wait at 805ee4c9; 1: completion, slot in bits 15:0). The program
 *    issues SMEM opcode 0xe6 with soffset = 0x80000000 right after its
 *    initialisation and with s7 | 0x04000000 after a work item, so 0xe6
 *    is the ACV "interrupt host with SGPR payload" instruction.
 *
 * Model: the host DMA engine is synchronous and genuinely copies the
 * descriptor's bytes, through the GC VM context of ACV_VMID, into a
 * per-wave local instruction memory, so HOST_DMA_READY is set while idle
 * and HOST_DMA_BUSY never stays set. A translation or bounds fault aborts
 * the transfer and latches HOST_XNACK_ERROR. A launch command starts the
 * wave interpreter (acv_wave.c) asynchronously; host
 * interrupts become IH vectors (client 0x1a, source = wave). WAVE_BUSY
 * reports a resident wave that is neither halted nor ended; WAVE_STATUS
 * (encoding unknown) stays 0. Instructions the interpreter does not
 * implement stop the wave and are logged; no completion is fabricated.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitops.h"
#include "qemu/rcu.h"
#include "qemu/bswap.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "system/qtest.h"
#include "system/runstate.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"
#include "acv.h"
#include "acv_wave.h"
#include "gpu_vm.h"

#define ACV_IH_CLIENT   0x1a
#define ACV_SLICE_INSNS 20000u
#define ACV_SLICE_NS    20000
#define ACV_THREAD_INSNS 512u       /* per hold of the ACV lock */
#define ACV_THREAD_IRQS (ACV_THREAD_INSNS * ACV_WAVES)
#define ACV_APERTURE_VA 0x7ff000000ULL
#define ACV_WATCH_WINDOWS 5u
#define ACV_WATCH_BYTES 0x10000u
#define ACV_WATCH_NS    10000000
static const uint32_t acv_watch_off[ACV_WATCH_WINDOWS] = {
    0, 0x100000, 0x200000, 0x400000, 0x600000,
};

/* GCVM context registers (same as gpu_cp.c). */
#define REG_GCVM_CTX_CNTL(v)   (0x2880u + (v))
#define REG_GCVM_CTX_BASE(v)   (0x28ebu + 2u * (v))
#define REG_GCVM_CTX_START(v)  (0x290bu + 2u * (v))
#define REG_GCVM_CTX_END(v)    (0x292bu + 2u * (v))

typedef struct AcvWave {
    bool launched;
    uint32_t pc;
    uint32_t desc, inst_base, inst_limit;
    uint32_t init[ACV_WAVE_INIT_N];
    uint64_t launches, halts, resumes;
} AcvWave;

typedef struct AcvCtx {
    ProsperoAcv *a;
    unsigned wave;
} AcvCtx;

/*
 * perf-max: the waves run on their own thread, without the BQL. Interpreting
 * them on the main loop kept the BQL for most of the time once audio played,
 * and any main loop stall over 2 s of guest time made the kernel kill the
 * audio daemon. `lock` protects the waves and both local memories; it nests
 * inside the BQL. The thread never takes the BQL: the console mixes one block
 * every 5.3 ms, and the main loop can hold the BQL for longer than that. It
 * queues host interrupts and posts them after dropping `lock`, because an MSI
 * may take the BQL on other accelerators. PROSPERO_ACV_THREAD=0 (and qtest, which
 * steps the virtual clock) keeps the timer.
 */
typedef struct AcvThread {
    QemuThread thread;
    QemuMutex lock;
    QemuCond cond;
    int waiters;                    /* BQL holders that want the lock */
    bool frozen;                    /* the VM is stopped */
    unsigned nirq;
    struct {
        uint32_t payload;
        uint8_t wave, vmid;
    } irq[ACV_THREAD_IRQS];
    /* log, every 1000 jobs of wave 0: from the doorbell to the wave's halt */
    int64_t rung_us;
    uint32_t jobs;
    int64_t job_us, job_max_us, slices_us;
} AcvThread;

struct ProsperoAcv {
    uint32_t *r;
    AcvThread *t;                   /* NULL: run on the virtual clock */
    uint32_t status_err;            /* latched error bits */
    uint64_t dma_ok, dma_fail, dma_bytes;
    uint64_t last_src;
    uint32_t last_size, last_dst;
    AcvWave wave[ACV_WAVES];
    AcvCore core[ACV_WAVES];
    AcvCtx ctx[ACV_WAVES];
    uint8_t local[ACV_WAVES][ACV_LOCAL_BYTES];
    uint8_t lds[ACV_WAVES][ACV_LOCAL_BYTES];
    ProsperoGpuEngine *eng;
    QEMUTimer *timer;
    AcvWaveState logged[ACV_WAVES];
    unsigned state_lines[ACV_WAVES];
    uint64_t q_published[ACV_WAVES];
    /* PROSPERO_ACV_WATCH=1: diagnostic diff of the ACV aperture (observation only). */
    QEMUTimer *watch_timer;
    uint8_t *watch_snap;
    uint8_t watch_valid[ACV_WATCH_WINDOWS * ACV_WATCH_BYTES / 4096];
    unsigned watch_lines;
};

static void acv_lock(ProsperoAcv *a)
{
    if (a->t) {
        qatomic_inc(&a->t->waiters);
        qemu_mutex_lock(&a->t->lock);
        qatomic_dec(&a->t->waiters);
    }
}

static void acv_unlock(ProsperoAcv *a)
{
    if (a->t) {
        qemu_mutex_unlock(&a->t->lock);
    }
}

bool prospero_acv_owns(uint32_t idx)
{
    return (idx >= 0xc180u && idx <= 0xc1a0u) || idx == ACV_VMID ||
           idx == ACV_WAVE_CNTL(0) || idx == ACV_WAVE_CNTL(1);
}

static uint64_t pair(const uint32_t *r, uint32_t lo)
{
    return (uint64_t)r[lo] | ((uint64_t)r[lo + 1] << 32);
}

static bool acv_translate(ProsperoAcv *a, unsigned vmid, uint64_t va,
                          uint64_t *pa)
{
    uint32_t cntl = a->r[REG_GCVM_CTX_CNTL(vmid)];
    uint64_t start, end;

    if (!(cntl & 1u)) {
        if (vmid == 0) {
            *pa = va;
            return true;
        }
        return false;
    }
    start = pair(a->r, REG_GCVM_CTX_START(vmid));
    end = pair(a->r, REG_GCVM_CTX_END(vmid));
    return (cntl & 0x7fu) == 7u && start <= end && end < (1ULL << 36) &&
           (va >> 12) >= start && (va >> 12) <= end &&
           prospero_gpuvm_system_lookup(pair(a->r, REG_GCVM_CTX_BASE(vmid)),
                                        va, false, pa);
}

static bool acv_ram_read(uint64_t pa, void *buf, unsigned len)
{
    hwaddr translated, rem = len;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &translated,
                                 &rem, false, MEMTXATTRS_UNSPECIFIED);
    return rem >= len && memory_region_is_ram(mr) &&
           address_space_read(&address_space_memory, pa,
                              MEMTXATTRS_UNSPECIFIED, buf, len) == MEMTX_OK;
}

/* Host DMA: system memory (GPU VA of ACV_VMID) -> ACV local memory. */
static void acv_host_dma(ProsperoAcv *a)
{
    uint64_t src = pair(a->r, ACV_HOST_DMA_SRC_LO);
    uint32_t size = a->r[ACV_HOST_DMA_SIZE];
    uint32_t dst = a->r[ACV_HOST_DMA_DST];
    unsigned wave = (dst >> 26) & 1u, vmid = a->r[ACV_VMID] & 0xfu;
    uint32_t off = dst & 0x1ffe0u, done = 0;
    uint8_t *to = a->local[wave];

    a->last_src = src;
    a->last_size = size;
    a->last_dst = dst;
    if (!size || (dst & ~(0x1ffe0u | (1u << 26))) ||
        size > ACV_LOCAL_BYTES - off) {
        goto fault;
    }
    while (done < size) {
        uint64_t va = src + done, pa;
        uint32_t n = MIN(size - done, 4096u - (uint32_t)(va & 4095u));

        if (!acv_translate(a, vmid, va, &pa) ||
            !acv_ram_read(pa, to + off + done, n)) {
            goto fault;
        }
        done += n;
    }
    a->core[wave].code_gen++;
    a->dma_ok++;
    a->dma_bytes += size;
    qemu_log_mask(LOG_UNIMP, "prospero-acv: host DMA vm%u 0x%" PRIx64
                  " -> wave%u local+0x%x, 0x%x bytes, first dword 0x%08x\n",
                  vmid, src, wave, off, size, ldl_le_p(to + off));
    return;
fault:
    a->core[wave].code_gen++;
    a->dma_fail++;
    a->status_err |= ACV_ST_HOST_XNACK_ERROR;
    qemu_log_mask(LOG_GUEST_ERROR, "prospero-acv: host DMA fault vm%u src=0x%"
                  PRIx64 " size=0x%x dst=0x%x after 0x%x bytes\n",
                  vmid, src, size, dst, done);
}

/*
 * PROSPERO_ACV_RECORD=FILE stores 100 jobs of wave 0, from the 1500th on, with
 * all their input and output. test-prospero-acv FILE runs them again without a
 * console: to compare results bit for bit and to measure time.
 */
#define ACV_RECORD_FIRST 1500u
#define ACV_RECORD_JOBS  100u

static FILE *acv_record;

static void acv_record_event(uint32_t type, uint64_t a, uint32_t b,
                             const void *data, uint32_t len)
{
    uint32_t head[5] = { type, (uint32_t)a, (uint32_t)(a >> 32), b, len };

    if (acv_record) {
        fwrite(head, sizeof(head), 1, acv_record);
        if (len) {
            fwrite(data, 1, len, acv_record);
        }
    }
}

static void acv_record_doorbell(AcvCore *c, uint64_t v, unsigned size)
{
    static const char *path;
    static bool read;
    static unsigned bells, last;

    if (!read) {
        path = getenv("PROSPERO_ACV_RECORD");
        read = true;
    }
    if (!path || !*path) {
        return;
    }
    bells++;
    if (!acv_record && !last && bells >= ACV_RECORD_FIRST &&
        c->state == ACV_WAVE_HALTED) {
        uint32_t head[4] = { 0x31564341, c->imem_size, c->lds_size,
                             sizeof(*c) };

        acv_record = fopen(path, "wb");
        last = bells + ACV_RECORD_JOBS;
        if (acv_record) {
            fwrite(head, sizeof(head), 1, acv_record);
            fwrite(c, sizeof(*c), 1, acv_record);
            fwrite(c->imem, c->imem_size, 1, acv_record);
            fwrite(c->lds, c->lds_size, 1, acv_record);
        }
    }
    if (acv_record && bells >= last) {
        acv_record_event(0, c->retired, 0, c->v, sizeof(c->v));
        fclose(acv_record);
        acv_record = NULL;
    }
    acv_record_event(1, c->retired, size, &v, sizeof(v));
}

static bool acv_mem_rw(void *opaque, uint64_t va, void *buf, uint32_t len, bool wr)
{
    AcvCtx *x = opaque;
    ProsperoAcv *a = x->a;
    unsigned vmid = a->r[ACV_VMID] & 0xfu;
    uint8_t *p = buf;
    uint64_t va0 = va;
    uint32_t len0 = len;

    /* GFX10 GPU VAs are 48 bits: the 13.20 ACM passes s[4:5] with bit 63
     * set (run 159, va 0x8000000800fffc20); bits 63:48 are not address. */
    va &= MAKE_64BIT_MASK(0, 48);
    while (len) {
        uint64_t pa;
        uint32_t n = MIN(len, 4096u - (uint32_t)(va & 4095u));
        hwaddr xlat, rem = n;
        MemoryRegion *mr;

        if (!acv_translate(a, vmid, va, &pa)) {
            return false;
        }
        RCU_READ_LOCK_GUARD();
        mr = address_space_translate(&address_space_memory, pa, &xlat, &rem, wr,
                                     MEMTXATTRS_UNSPECIFIED);
        if (rem < n || !memory_region_is_ram(mr) ||
            (wr ? address_space_write(&address_space_memory, pa,
                                      MEMTXATTRS_UNSPECIFIED, p, n)
                : address_space_read(&address_space_memory, pa,
                                     MEMTXATTRS_UNSPECIFIED, p, n)) != MEMTX_OK) {
            return false;
        }
        va += n;
        p += n;
        len -= n;
    }
    if (x->wave == 0) {
        acv_record_event(wr ? 3 : 2, va0, 0, buf, len0);
    }
    return true;
}

/*
 * ACV work queues. The resident program keeps two queues: it compares its
 * consumer counters s2/s3 with the producer counters s0/s1 and, for each
 * new item, DMAs the 0x80-byte block at s[4:5] into v0 and takes the u16
 * entry (q * 2^s6 + (s2 & (2^s6 - 1))): bit 15 = flag, bits 14:0 = job
 * area index. The ACM's kick (80acb710) writes that entry, advances its
 * producer counters and calls 805ed390, which stores the qword
 * (wp0 | wp1 << 32) to doorbell [83da8e80] + (wave + [83da8e94]) * 8:
 * the doorbell write is what reaches the wave's s0/s1 (the hardware's
 * PENDING_SGPR_WRITES). Runtime (gen3-acv-06): the ACV doorbells are
 * BAR2 + 0x400 (wave 0) and + 0x408 (wave 1); the register that routes
 * that doorbell range to the ACV was not identified, so the observed
 * offsets are used.
 */
#define ACV_DOORBELL0 0x400u

static void acv_schedule(ProsperoAcv *a);

bool prospero_acv_doorbell(ProsperoAcv *a, uint32_t off, uint64_t v, unsigned size)
{
    unsigned w;
    AcvCore *c;

    if (off < ACV_DOORBELL0 || off >= ACV_DOORBELL0 + 8 * ACV_WAVES || (off & 7)) {
        return false;
    }
    w = (off - ACV_DOORBELL0) / 8;
    c = &a->core[w];
    if (!a->t && !bql_locked()) {
        BQL_LOCK_GUARD();
        return prospero_acv_doorbell(a, off, v, size);
    }
    acv_lock(a);
    if (a->t && w == 0 && c->state != ACV_WAVE_RUNNING) {
        a->t->rung_us = g_get_monotonic_time();
    }
    if (w == 0) {
        acv_record_doorbell(c, v, size);
    }
    if (w == 0) {
        prospero_audio_trace('d', (uint32_t)v);     /* a job is put in */
    }
    c->s[0] = (uint32_t)v;
    if (size == 8) {
        c->s[1] = (uint32_t)(v >> 32);
    }
    a->q_published[w]++;
    if (a->q_published[w] <= 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-acv: wave%u doorbell s0=%u s1=%u (%s)\n", w,
                      c->s[0], c->s[1], acv_core_state_name(c->state));
    }
    /* perf-max: read the environment once, not on every doorbell */
    static const char *acv_dump_env;
    static bool acv_dump_env_read;

    if (!acv_dump_env_read) {
        acv_dump_env = getenv("PROSPERO_ACV_DUMP");
        acv_dump_env_read = true;
    }
    if (acv_dump_env && a->q_published[w] <= 4) {
        /* Diagnostics: snapshot the aperture windows for offline replay. */
        static const uint32_t win[] = { 0, 0x100000, 0x200000, 0x400000, 0x600000 };
        uint64_t base = c->s[4] | ((uint64_t)c->s[5] << 32);
        g_autofree uint8_t *snap = g_malloc0(0x20000);

        for (unsigned k = 0; k < ARRAY_SIZE(win); k++) {
            g_autofree char *path = g_strdup_printf(
                "%s/acv-aperture-%" PRIu64 "-%06x.bin", getenv("PROSPERO_ACV_DUMP"),
                a->q_published[w], win[k]);

            memset(snap, 0, 0x20000);
            for (uint32_t o = 0; o < 0x20000; o += 4096) {
                acv_mem_rw(&a->ctx[w], base + win[k] + o, snap + o, 4096, false);
            }
            g_file_set_contents(path, (const char *)snap, 0x20000, NULL);
        }
    }
    acv_core_wake(c);
    acv_schedule(a);
    acv_unlock(a);
    return true;
}

static void acv_push_interrupt(ProsperoAcv *a, unsigned wave, unsigned vmid,
                               uint32_t payload)
{
    if (wave == 0) {
        prospero_audio_trace('q', payload);
    }
    if (!a->eng || !prospero_gpu_ih_push_ex(a->eng, ACV_IH_CLIENT, wave, 0,
                                            vmid, payload)) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-acv: wave%u host interrupt 0x%08x"
                      " not delivered (IH unavailable)\n", wave, payload);
    }
}

static void acv_host_interrupt(void *opaque, uint32_t payload)
{
    AcvCtx *x = opaque;
    ProsperoAcv *a = x->a;
    unsigned vmid = a->r[ACV_VMID] & 0xfu;

    if (a->t) {
        /* A slice cannot raise more than one per instruction. */
        assert(a->t->nirq < ARRAY_SIZE(a->t->irq));
        a->t->irq[a->t->nirq].payload = payload;
        a->t->irq[a->t->nirq].wave = x->wave;
        a->t->irq[a->t->nirq++].vmid = vmid;
        return;
    }
    acv_push_interrupt(a, x->wave, vmid, payload);
}

/* Deliver what the thread queued. ACV lock held; the BQL is not needed. */
static void acv_flush_interrupts(ProsperoAcv *a)
{
    unsigned i;

    for (i = 0; i < a->t->nirq; i++) {
        acv_push_interrupt(a, a->t->irq[i].wave, a->t->irq[i].vmid,
                           a->t->irq[i].payload);
    }
    a->t->nirq = 0;
}

static uint64_t acv_realtime(void *opaque)
{
    /* REFCLK-based real-time counter; the IH timestamp uses the same 100 MHz. */
    AcvCtx *x = opaque;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10;

    if (x->wave == 0) {
        acv_record_event(4, now, 0, NULL, 0);
    }
    return now;
}

static void acv_note_state(ProsperoAcv *a, unsigned w)
{
    AcvCore *c = &a->core[w];

    if (w == 0 && c->state == ACV_WAVE_HALTED) {
        prospero_audio_trace('h', 0);               /* the job is done */
    }

    if (c->state != a->logged[w]) {
        a->logged[w] = c->state;
        /* Every job halts and wakes the wave: only the first ones are news. */
        if ((c->state == ACV_WAVE_HALTED || c->state == ACV_WAVE_RUNNING) &&
            a->state_lines[w]++ >= 64) {
            return;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-acv: wave%u %s pc=0x%x retired=%" PRIu64
                      " interrupts=%" PRIu64 "%s%s\n", w, acv_core_state_name(c->state),
                      c->pc, c->retired, c->interrupts, c->reason[0] ? ": " : "",
                      c->reason);
    }
}

static void acv_watch(void *opaque)
{
    ProsperoAcv *a = opaque;
    unsigned vmid = a->r[ACV_VMID] & 0xfu;
    uint8_t page[4096];

    for (unsigned wdw = 0; wdw < ACV_WATCH_WINDOWS; wdw++) {
        for (uint32_t po = 0; po < ACV_WATCH_BYTES; po += 4096) {
            uint64_t va = ACV_APERTURE_VA + acv_watch_off[wdw] + po, pa;
            unsigned pi = (wdw * ACV_WATCH_BYTES + po) / 4096;
            uint8_t *snap = a->watch_snap + wdw * ACV_WATCH_BYTES + po;

            if (!acv_translate(a, vmid, va, &pa) || !acv_ram_read(pa, page, 4096)) {
                continue;
            }
            if (a->watch_valid[pi]) {
                unsigned changed = 0;

                for (unsigned o = 0; o < 4096; o += 4) {
                    uint32_t was = ldl_le_p(snap + o), now = ldl_le_p(page + o);

                    if (was != now && a->watch_lines < 2000 && changed++ < 24) {
                        a->watch_lines++;
                        qemu_log_mask(LOG_UNIMP, "prospero-acv: watch va 0x%" PRIx64
                                      " %08x -> %08x (s0..s3 %u %u %u %u)\n", va + o,
                                      was, now, a->core[0].s[0], a->core[0].s[1],
                                      a->core[0].s[2], a->core[0].s[3]);
                    }
                }
            }
            memcpy(snap, page, 4096);
            a->watch_valid[pi] = 1;
        }
    }
    timer_mod(a->watch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ACV_WATCH_NS);
}

static void acv_schedule(ProsperoAcv *a)
{
    if (a->t && !a->t->frozen) {
        qemu_cond_signal(&a->t->cond);
        return;
    }
    if (a->timer && !timer_pending(a->timer)) {
        timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ACV_SLICE_NS);
    }
}

static bool acv_run_slice(ProsperoAcv *a, unsigned insns)
{
    bool more = false;

    for (unsigned w = 0; w < ACV_WAVES; w++) {
        AcvCore *c = &a->core[w];

        if (c->state == ACV_WAVE_RUNNING) {
            acv_core_run(c, insns);
            acv_note_state(a, w);
        }
        more |= c->state == ACV_WAVE_RUNNING;
    }
    return more;
}

static void acv_tick(void *opaque)
{
    ProsperoAcv *a = opaque;

    /* With the thread, only a VM restored or resumed with a live wave. */
    if (a->t || acv_run_slice(a, ACV_SLICE_INSNS)) {
        acv_schedule(a);
    }
}

static void acv_count_job(ProsperoAcv *a, int64_t start)
{
    AcvThread *t = a->t;
    int64_t now = g_get_monotonic_time();

    t->slices_us += now - start;
    if (!t->rung_us || a->core[0].state == ACV_WAVE_RUNNING) {
        return;
    }
    t->job_us += now - t->rung_us;
    t->job_max_us = MAX(t->job_max_us, now - t->rung_us);
    t->rung_us = 0;
    if (++t->jobs == 1000) {
        qemu_log_mask(LOG_UNIMP, "prospero-acv-jobs: 1000 jobs, mean %" PRId64
                      " us (%" PRId64 " us running), max %" PRId64 " us\n",
                      t->job_us / 1000, t->slices_us / 1000, t->job_max_us);
        t->jobs = 0;
        t->job_us = t->job_max_us = t->slices_us = 0;
    }
}

static void *acv_thread_fn(void *opaque)
{
    ProsperoAcv *a = opaque;
    AcvThread *t = a->t;
    static typeof(t->irq[0]) irq[ACV_THREAD_IRQS];

    rcu_register_thread();
    prospero_audio_thread_priority();
    qemu_mutex_lock(&t->lock);
    for (;;) {
        int64_t start = g_get_monotonic_time();
        bool more = !t->frozen && acv_run_slice(a, ACV_THREAD_INSNS);

        acv_count_job(a, start);
        if (t->nirq) {
            unsigned n = t->nirq;

            memcpy(irq, t->irq, n * sizeof(irq[0]));
            t->nirq = 0;
            qemu_mutex_unlock(&t->lock);
            for (unsigned i = 0; i < n; i++) {
                acv_push_interrupt(a, irq[i].wave, irq[i].vmid, irq[i].payload);
            }
            qemu_mutex_lock(&t->lock);
        } else if (!more) {
            qemu_cond_wait(&t->cond, &t->lock);
        } else if (qatomic_read(&t->waiters)) {
            /* The lock is not fair: let another thread in. */
            qemu_mutex_unlock(&t->lock);
            while (qatomic_read(&t->waiters)) {
                g_thread_yield();
            }
            qemu_mutex_lock(&t->lock);
        }
    }
    return NULL;
}

/* A stopped VM must not change; the timer marks a live wave for vmstate. */
static void acv_vm_state(void *opaque, bool running, RunState state)
{
    ProsperoAcv *a = opaque;

    acv_lock(a);
    a->t->frozen = !running;
    if (running) {
        qemu_cond_signal(&a->t->cond);
    } else {
        acv_flush_interrupts(a);
        for (unsigned w = 0; w < ACV_WAVES; w++) {
            if (a->core[w].state == ACV_WAVE_RUNNING) {
                timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          ACV_SLICE_NS);
            }
        }
    }
    acv_unlock(a);
}

static void acv_bind_core(ProsperoAcv *a, unsigned wave)
{
    AcvCore *c = &a->core[wave];

    a->ctx[wave] = (AcvCtx) { .a = a, .wave = wave };
    c->imem = a->local[wave];
    c->code_gen++;
    c->imem_size = ACV_LOCAL_BYTES;
    c->inst_lo = a->wave[wave].inst_base;
    c->inst_hi = a->wave[wave].inst_limit;
    c->lds = a->lds[wave];
    c->lds_size = ACV_LOCAL_BYTES;
    c->opaque = &a->ctx[wave];
    c->host_interrupt = acv_host_interrupt;
    c->realtime = acv_realtime;
    c->mem_rw = acv_mem_rw;
}

static void acv_wave_command(ProsperoAcv *a, uint32_t v)
{
    unsigned wave = (v >> 3) & 1u, cmd = v & 7u;
    AcvWave *w = &a->wave[wave];

    switch (cmd) {
    case 0: {
        uint32_t pc = (v & 0x3ff0u) << 4;

        w->launched = true;
        w->pc = pc;
        w->desc = a->r[ACV_WAVE_DESC(wave)];
        w->inst_base = a->r[ACV_INST_BASE(wave)];
        w->inst_limit = a->r[ACV_INST_LIMIT(wave)];
        memcpy(w->init, &a->r[ACV_WAVE_INIT0], sizeof(w->init));
        w->launches++;
        acv_bind_core(a, wave);
        acv_core_launch(&a->core[wave], pc, w->init);
        qemu_log_mask(LOG_UNIMP, "prospero-acv: wave%u launch pc=0x%x desc=0x%08x"
                      " inst=[0x%x,0x%x] insn0=0x%08x\n", wave, pc,
                      w->desc, w->inst_base, w->inst_limit,
                      pc + 4 <= ACV_LOCAL_BYTES ? ldl_le_p(a->local[wave] + pc) : 0);
        /* Run 160 observation: the 13.20 ACM's initial s0..s7. */
        qemu_log_mask(LOG_UNIMP, "prospero-acv: wave%u init s0..s7 = %08x %08x %08x"
                      " %08x %08x %08x %08x %08x\n", wave,
                      a->r[ACV_WAVE_INIT0], a->r[ACV_WAVE_INIT0 + 1],
                      a->r[ACV_WAVE_INIT0 + 2], a->r[ACV_WAVE_INIT0 + 3],
                      a->r[ACV_WAVE_INIT0 + 4], a->r[ACV_WAVE_INIT0 + 5],
                      a->r[ACV_WAVE_INIT0 + 6], a->r[ACV_WAVE_INIT0 + 7]);
        acv_note_state(a, wave);
        acv_schedule(a);
        if (a->watch_timer && !timer_pending(a->watch_timer)) {
            timer_mod(a->watch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ACV_WATCH_NS);
        }
        break;
    }
    case 1:
        w->halts++;
        if (a->core[wave].state == ACV_WAVE_RUNNING ||
            a->core[wave].state == ACV_WAVE_SPINNING ||
            a->core[wave].state == ACV_WAVE_HALTED) {
            /* A host halt also pins a wave that halted itself (s_sethalt):
             * only command 4 resumes it, never a doorbell. */
            a->core[wave].state = ACV_WAVE_HALTED;
            a->core[wave].host_halt = true;
            acv_note_state(a, wave);
        }
        break;
    case 2:
        a->core[wave].state = ACV_WAVE_IDLE;
        acv_note_state(a, wave);
        break;
    case 4:
        w->resumes++;
        if (a->core[wave].state == ACV_WAVE_HALTED) {
            a->core[wave].state = ACV_WAVE_RUNNING;
            a->core[wave].host_halt = false;
            acv_note_state(a, wave);
            acv_schedule(a);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "prospero-acv: wave command 0x%x not modelled\n", v);
        break;
    }
}

uint32_t prospero_acv_read(ProsperoAcv *a, uint32_t idx, uint32_t stored)
{
    if (idx == ACV_STATUS) {
        /* Idle synchronous host DMA engine, no pending wave command. */
        uint32_t st = ACV_ST_HOST_DMA_READY | a->status_err;

        for (unsigned w = 0; w < ACV_WAVES; w++) {
            AcvWaveState s = a->core[w].state;

            if (s == ACV_WAVE_RUNNING || s == ACV_WAVE_SPINNING) {
                st |= 1u << (ACV_ST_WAVE_BUSY_SHIFT + w);
            }
        }
        return st;
    }
    return stored;
}

void prospero_acv_write(ProsperoAcv *a, uint32_t idx, uint32_t v)
{
    static unsigned logged;

    acv_lock(a);
    if ((a->wave[0].launched || a->wave[1].launched) && logged < 256) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-acv: write 0x%04x = 0x%08x (waves %s/%s)\n",
                      idx, v, acv_core_state_name(a->core[0].state),
                      acv_core_state_name(a->core[1].state));
    }
    if (idx == ACV_HOST_DMA_DST) {
        acv_host_dma(a);
    } else if (idx == ACV_WAVE_CMD) {
        acv_wave_command(a, v);
        acv_unlock(a);
        return;
    }
    /* Any other ACV register write may be the host updating wave state;
     * let a provably spinning wave re-evaluate. */
    for (unsigned w = 0; w < ACV_WAVES; w++) {
        if (a->core[w].state == ACV_WAVE_SPINNING) {
            acv_core_wake(&a->core[w]);
            acv_schedule(a);
        }
    }
    acv_unlock(a);
}

void prospero_acv_reset(ProsperoAcv *a)
{
    uint32_t *r = a->r;
    ProsperoGpuEngine *eng = a->eng;
    QEMUTimer *timer = a->timer, *watch = a->watch_timer;
    uint8_t *snap = a->watch_snap;
    AcvThread *t = a->t;

    acv_lock(a);
    if (timer) {
        timer_del(timer);
    }
    if (watch) {
        timer_del(watch);
    }
    memset(a, 0, sizeof(*a));
    a->r = r;
    a->eng = eng;
    a->timer = timer;
    a->watch_timer = watch;
    a->watch_snap = snap;
    a->t = t;
    if (t) {
        t->nirq = 0;
    }
    for (unsigned w = 0; w < ACV_WAVES; w++) {
        acv_bind_core(a, w);
    }
    acv_unlock(a);
}

ProsperoAcv *prospero_acv_create(uint32_t *regs, ProsperoGpuEngine *eng)
{
    ProsperoAcv *a = g_new0(ProsperoAcv, 1);
    const char *e = getenv("PROSPERO_ACV_THREAD");

    a->r = regs;
    a->eng = eng;
    a->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, acv_tick, a);
    if (getenv("PROSPERO_ACV_WATCH")) {
        a->watch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, acv_watch, a);
        a->watch_snap = g_malloc0(ACV_WATCH_WINDOWS * ACV_WATCH_BYTES);
    }
    for (unsigned w = 0; w < ACV_WAVES; w++) {
        acv_bind_core(a, w);
    }
    if (e && *e ? strcmp(e, "0") != 0 : !(qtest_enabled() || qtest_driver())) {
        a->t = g_new0(AcvThread, 1);
        qemu_mutex_init(&a->t->lock);
        qemu_cond_init(&a->t->cond);
        a->t->frozen = !runstate_is_running();
        qemu_add_vm_change_state_handler(acv_vm_state, a);
        qemu_thread_create(&a->t->thread, "prospero-acv", acv_thread_fn, a,
                           QEMU_THREAD_DETACHED);
    }
    return a;
}

static int acv_post_load(void *opaque, int version_id)
{
    ProsperoAcv *a = opaque;

    for (unsigned w = 0; w < ACV_WAVES; w++) {
        AcvCore *c = &a->core[w];

        if (c->state > ACV_WAVE_STOPPED ||
            (!a->wave[w].launched && c->state != ACV_WAVE_IDLE) ||
            (c->state == ACV_WAVE_RUNNING && !timer_pending(a->timer))) {
            return -EINVAL;
        }
        c->reason[sizeof(c->reason) - 1] = '\0';
        acv_bind_core(a, w);
        a->logged[w] = c->state;
    }
    return 0;
}

static const VMStateDescription vmstate_acv_wave = {
    .name = "prospero-acv/wave",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(launched, AcvWave),
        VMSTATE_UINT32(pc, AcvWave),
        VMSTATE_UINT32(desc, AcvWave),
        VMSTATE_UINT32(inst_base, AcvWave),
        VMSTATE_UINT32(inst_limit, AcvWave),
        VMSTATE_UINT32_ARRAY(init, AcvWave, ACV_WAVE_INIT_N),
        VMSTATE_UINT64(launches, AcvWave),
        VMSTATE_UINT64(halts, AcvWave),
        VMSTATE_UINT64(resumes, AcvWave),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_acv_core = {
    .name = "prospero-acv/core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(s, AcvCore, ACV_SGPRS),
        VMSTATE_UINT32_2DARRAY(v, AcvCore, ACV_VGPRS, ACV_LANES),
        VMSTATE_BOOL(scc, AcvCore),
        VMSTATE_UINT32(pc, AcvCore),
        VMSTATE_UINT32(insn_pc, AcvCore),
        VMSTATE_UINT8(state, AcvCore),
        VMSTATE_BOOL(host_halt, AcvCore),
        VMSTATE_UINT64(retired, AcvCore),
        VMSTATE_UINT64(interrupts, AcvCore),
        VMSTATE_BUFFER_UNSAFE(reason, AcvCore, 0, sizeof_field(AcvCore, reason)),
        VMSTATE_BOOL(side_effect, AcvCore),
        VMSTATE_UINT32(spin_pc, AcvCore),
        VMSTATE_UINT64(spin_hash, AcvCore),
        VMSTATE_UINT64_ARRAY(dma_addr, AcvCore, 2),
        VMSTATE_UINT32_ARRAY(dma_len, AcvCore, 2),
        VMSTATE_UINT64(dma_bytes, AcvCore),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_prospero_acv = {
    .name = "prospero-acv",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = acv_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(status_err, ProsperoAcv),
        VMSTATE_UINT64(dma_ok, ProsperoAcv),
        VMSTATE_UINT64(dma_fail, ProsperoAcv),
        VMSTATE_UINT64(dma_bytes, ProsperoAcv),
        VMSTATE_UINT64(last_src, ProsperoAcv),
        VMSTATE_UINT32(last_size, ProsperoAcv),
        VMSTATE_UINT32(last_dst, ProsperoAcv),
        VMSTATE_STRUCT_ARRAY(wave, ProsperoAcv, ACV_WAVES, 1,
                             vmstate_acv_wave, AcvWave),
        VMSTATE_STRUCT_ARRAY(core, ProsperoAcv, ACV_WAVES, 1,
                             vmstate_acv_core, AcvCore),
        VMSTATE_UINT8_2DARRAY(local, ProsperoAcv, ACV_WAVES, ACV_LOCAL_BYTES),
        VMSTATE_UINT8_2DARRAY(lds, ProsperoAcv, ACV_WAVES, ACV_LOCAL_BYTES),
        VMSTATE_TIMER_PTR(timer, ProsperoAcv),
        VMSTATE_END_OF_LIST()
    },
};

char *prospero_acv_state(ProsperoAcv *a)
{
    GString *g = g_string_new(NULL);

    acv_lock(a);
    g_string_append_printf(g, "{\"dma_ok\":%" PRIu64 ",\"dma_fail\":%" PRIu64
                           ",\"dma_bytes\":%" PRIu64 ",\"last_src\":%" PRIu64
                           ",\"last_size\":%u,\"last_dst\":%u,\"status\":%u"
                           ",\"waves\":[", a->dma_ok, a->dma_fail, a->dma_bytes,
                           a->last_src, a->last_size, a->last_dst,
                           prospero_acv_read(a, ACV_STATUS, 0));
    for (unsigned i = 0; i < ACV_WAVES; i++) {
        AcvWave *w = &a->wave[i];

        g_string_append_printf(g, "%s{\"launched\":%s,\"pc\":%u,\"desc\":%u,"
                               "\"inst_base\":%u,\"inst_limit\":%u,"
                               "\"launches\":%" PRIu64 ",\"halts\":%" PRIu64
                               ",\"resumes\":%" PRIu64 ",\"state\":\"%s\","
                               "\"cur_pc\":%u,\"retired\":%" PRIu64
                               ",\"interrupts\":%" PRIu64 ",\"reason\":\"%s\","
                               "\"sgpr\":[%u,%u,%u,%u,%u,%u,%u,%u],\"init\":[",
                               i ? "," : "", w->launched ? "true" : "false",
                               w->pc, w->desc, w->inst_base, w->inst_limit,
                               w->launches, w->halts, w->resumes,
                               acv_core_state_name(a->core[i].state),
                               a->core[i].pc, a->core[i].retired,
                               a->core[i].interrupts, a->core[i].reason,
                               a->core[i].s[0], a->core[i].s[1], a->core[i].s[2],
                               a->core[i].s[3], a->core[i].s[4], a->core[i].s[5],
                               a->core[i].s[6], a->core[i].s[7]);
        for (unsigned j = 0; j < ACV_WAVE_INIT_N; j++) {
            g_string_append_printf(g, "%s%u", j ? "," : "", w->init[j]);
        }
        g_string_append(g, "],\"local\":\"");
        for (unsigned j = 0; j < 64; j++) {
            g_string_append_printf(g, "%02x", a->local[i][w->pc + j < ACV_LOCAL_BYTES
                                                        ? w->pc + j : 0]);
        }
        g_string_append(g, "\"}");
    }
    acv_unlock(a);
    g_string_append(g, "]}");
    return g_string_free(g, false);
}
