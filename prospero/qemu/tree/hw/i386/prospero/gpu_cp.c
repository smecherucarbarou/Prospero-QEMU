/*
 * Prospero GFX/MEC Command Processor (CP) and PM4 execution model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register contracts recovered from 7.00 kernel.elf (gbase):
 * - SRBM_GFX_CNTL: 0x2022 (BAR5 + 0x8088): pipe[1:0], me[3:2], queue[10:8]
 * - GFX HQD:       0x30de..0x30fa (gfx load 805e99b0..805e9e75)
 * - MEC HQD:       0x3209..0x3243 (compute load 807f16f0..807f1920):
 *                  CP_HQD_VMID is 0x320c; 0x320a is MQD_BASE_ADDR_HI.
 *                  Dequeue request is 0x3221, then ACTIVE is polled (807f12fb).
 * - GCVM contexts: 0x2880+vmid (CNTL), 0x28eb+2*vmid (PT_BASE),
 *                  0x290b+2*vmid (START), 0x292b+2*vmid (END)
 *
 * PM4 opcode numbers follow the public GFX10 tables and were cross-checked
 * against the packet header immediates emitted by the 7.00 libSceAgc and
 * libSceAgcDriver (0x5e/0x5f/0x61 register loads, 0x24/0x25/0x2c/0x35/0x38
 * draws, 0x39, 0x45, 0x81, 0x93, COND_INDIRECT_BUFFER via 0x3f count 12).
 *
 * Execution is resumable: indirect buffers live on a per-queue stack, so a
 * wait or an exhausted scheduling slice never replays already executed
 * packets. Unsupported packets stop the queue (fail closed).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "migration/misc.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "hw/pci/pci_device.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "hw/i386/prospero.h"
#include "dma.h"
#include "gpu_vm.h"
#include "gpu_cp.h"
#include "gpu_backend.h"

#define MAX_ADDRESS      0x0000ffffffffffffULL
#define MAX_IB_DWORDS    0xfffffu
#define MAX_DMA_BYTES    (64u * 1024u * 1024u)
#define CP_BUDGET_PKTS   4096u
#define CP_PM4_MAX_WORDS 0x4001u
#define CP_POLL_MIN_NS   20000LL      /* 20 us */
#define CP_POLL_MAX_NS   4000000LL    /* 4 ms */
#define CP_STALL_LOG_NS  5000000000LL /* report a wait older than 5 s once */
#define CP_IB_LEVELS     2u
#define CP_GDS_BYTES     (64u * 1024u)
#define CP_CE_RAM_BYTES  (48u * 1024u)

/* GC register dword indices */
#define REG_GRBM_STATUS             0x2004u
#define REG_SRBM_GFX_CNTL           0x2022u
#define REG_CP_ME_CNTL              0xc200u

/* GCVM context register bases (dword indices) */
#define REG_GCVM_CTX_CNTL(v)        (0x2880u + (v))
#define REG_GCVM_CTX_BASE(v)        (0x28ebu + 2u * (v))
#define REG_GCVM_CTX_START(v)       (0x290bu + 2u * (v))
#define REG_GCVM_CTX_END(v)         (0x292bu + 2u * (v))

/* Oberon GFX10 HQD register dword indices (me == 0) */
#define GFX_HQD_FIRST               0x30deu
#define GFX_HQD_LAST                0x30fau
#define REG_CP_GFX_HQD_ACTIVE       0x30e0u
#define REG_CP_GFX_HQD_DEQUEUE      0x30e1u
#define REG_CP_GFX_HQD_VMID         0x30e3u
#define REG_CP_GFX_HQD_BASE         0x30e6u
#define REG_CP_GFX_HQD_BASE_HI      0x30e7u
#define REG_CP_GFX_HQD_RPTR         0x30e8u
#define REG_CP_GFX_HQD_RPTR_ADDR    0x30e9u
#define REG_CP_GFX_HQD_RPTR_ADDR_HI 0x30eau
#define REG_CP_RB_DOORBELL_CONTROL  0x30edu
#define REG_CP_GFX_HQD_CNTL         0x30efu
#define REG_CP_GFX_HQD_CSMD_RPTR    0x30f0u
#define REG_CP_GFX_HQD_WPTR         0x30f1u
#define REG_CP_GFX_HQD_WPTR_HI      0x30f2u

/* MEC HQD register dword indices (me >= 1) */
#define MEC_HQD_FIRST               0x3209u
#define MEC_HQD_LAST                0x3243u
#define REG_CP_HQD_ACTIVE           0x320bu
#define REG_CP_HQD_VMID             0x320cu
#define REG_CP_HQD_PQ_BASE          0x3211u
#define REG_CP_HQD_PQ_BASE_HI       0x3212u
#define REG_CP_HQD_PQ_RPTR          0x3213u
#define REG_CP_HQD_PQ_RPTR_REP_LO   0x3214u
#define REG_CP_HQD_PQ_RPTR_REP_HI   0x3215u
#define REG_CP_HQD_PQ_DOORBELL_CTRL 0x3218u
#define REG_CP_HQD_PQ_CONTROL       0x321au
#define REG_CP_HQD_DEQUEUE_REQUEST  0x3221u
#define REG_CP_HQD_PQ_WPTR_LO       0x323fu
#define REG_CP_HQD_PQ_WPTR_HI       0x3240u

/* PM4 Type-3 opcodes */
#define PKT3_NOP                      0x10u
#define PKT3_SET_BASE                 0x11u
#define PKT3_CLEAR_STATE              0x12u
#define PKT3_INDEX_BUFFER_SIZE        0x13u
#define PKT3_DISPATCH_DIRECT          0x15u
#define PKT3_DISPATCH_INDIRECT        0x16u
#define PKT3_ATOMIC_MEM               0x1eu
#define PKT3_OCCLUSION_QUERY          0x1fu
#define PKT3_SET_PREDICATION          0x20u
#define PKT3_REG_RMW                  0x21u
#define PKT3_COND_EXEC                0x22u
#define PKT3_PRED_EXEC                0x23u
#define PKT3_DRAW_INDIRECT            0x24u
#define PKT3_DRAW_INDEX_INDIRECT      0x25u
#define PKT3_INDEX_BASE               0x26u
#define PKT3_DRAW_INDEX_2             0x27u
#define PKT3_CONTEXT_CONTROL          0x28u
#define PKT3_INDEX_TYPE               0x2au
#define PKT3_DRAW_INDIRECT_MULTI      0x2cu
#define PKT3_DRAW_INDEX_AUTO          0x2du
#define PKT3_NUM_INSTANCES            0x2fu
#define PKT3_INDIRECT_BUFFER_CONST    0x33u
#define PKT3_DRAW_INDEX_OFFSET_2      0x35u
#define PKT3_DRAW_PREAMBLE            0x36u
#define PKT3_WRITE_DATA               0x37u
#define PKT3_DRAW_INDEX_INDIRECT_MULTI 0x38u
#define PKT3_MEM_SEMAPHORE            0x39u
#define PKT3_WAIT_REG_MEM             0x3cu
#define PKT3_INDIRECT_BUFFER          0x3fu
#define PKT3_COPY_DATA                0x40u
#define PKT3_PFP_SYNC_ME              0x42u
#define PKT3_SURFACE_SYNC             0x43u
#define PKT3_COND_WRITE               0x45u
#define PKT3_EVENT_WRITE              0x46u
#define PKT3_EVENT_WRITE_EOP          0x47u
#define PKT3_EVENT_WRITE_EOS          0x48u
#define PKT3_RELEASE_MEM              0x49u
#define PKT3_PREAMBLE_CNTL            0x4au
#define PKT3_DMA_DATA                 0x50u
#define PKT3_CONTEXT_REG_RMW          0x51u
#define PKT3_ACQUIRE_MEM              0x58u
#define PKT3_REWIND                   0x59u
#define PKT3_PRIME_UTCL2              0x5du
#define PKT3_LOAD_UCONFIG_REG         0x5eu
#define PKT3_LOAD_SH_REG              0x5fu
#define PKT3_LOAD_CONFIG_REG          0x60u
#define PKT3_LOAD_CONTEXT_REG         0x61u
#define PKT3_LOAD_SH_REG_INDEX        0x63u
#define PKT3_LOAD_UCONFIG_REG_INDEX   0x64u
#define PKT3_SET_CONFIG_REG           0x68u
#define PKT3_SET_CONTEXT_REG          0x69u
#define PKT3_SET_CONTEXT_REG_INDEX    0x6au
/*
 * Sony gfx pipe lock (AgcCompositor 3ffd7..40023, 4053d, 40bb6): one payload
 * word, bit 0 = lock, bit 1 = context-manager mode ("pipe locked" /
 * "pipe locked (cntx mgr)", the hp3d lock); 0 releases. While a gfx queue
 * holds it, the other gfx queues do not execute.
 */
#define PKT3_GFX_PIPE_LOCK            0x75u
#define PKT3_SET_SH_REG               0x76u
#define PKT3_SET_UCONFIG_REG          0x79u
#define PKT3_SET_UCONFIG_REG_INDEX    0x7au
#define PKT3_LOAD_CONST_RAM           0x80u
#define PKT3_WRITE_CONST_RAM          0x81u
#define PKT3_DUMP_CONST_RAM           0x83u
#define PKT3_INCREMENT_CE_COUNTER     0x84u
#define PKT3_INCREMENT_DE_COUNTER     0x85u
#define PKT3_WAIT_ON_CE_COUNTER       0x86u
#define PKT3_WAIT_ON_DE_COUNTER_DIFF  0x88u
#define PKT3_SWITCH_BUFFER            0x8bu
#define PKT3_FRAME_CONTROL            0x90u
#define PKT3_WAIT_REG_MEM64           0x93u
#define PKT3_SET_SH_REG_INDEX         0x9bu
#define PKT3_LOAD_CONTEXT_REG_INDEX   0x9fu

/* IH constants (Navi10 / GC10 GRBM_CP EOP) */
#define IH_CLIENT_GRBM_CP           0x14u
#define IH_SRC_CP_EOP_DONE          0xb5u

#define GFX_N_PIPES                 2u
#define GFX_N_QUEUES                2u
#define MEC_N_MES                   2u
#define MEC_N_PIPES                 4u
#define MEC_N_QUEUES                8u

/* cp_exec_pkt3() results */
#define CP_OK                       1
#define CP_WAIT                     0
#define CP_FAULT                    (-1)

typedef struct CpIb {
    uint64_t base;
    uint32_t size;
    uint32_t rp;
    uint8_t vmid;
} CpIb;

typedef struct CpQueue {
    bool is_mec;
    bool blocked;
    bool running;
    bool drop_pending;          /* stream reset requested mid-run */
    bool reset_pending;         /* device reset arrived mid-run */
    bool waiting;
    bool wait_logged;
    uint8_t me, pipe, queue;
    uint32_t regs[0x40]; /* shadow of GFX_HQD_FIRST..LAST or MEC_HQD_FIRST..LAST */
    /* resumable indirect-buffer stack */
    uint32_t ib_depth;
    CpIb ib[CP_IB_LEVELS];
    /* set by the packet handler, consumed by the stream walker */
    bool ib_request;
    bool ib_chain;
    CpIb ib_next;
    uint32_t skip_dwords;
    int64_t wait_since;
    int64_t wait_interval;
    char last_err[160];
    CpPipelineState st;
} CpQueue;

/*
 * Page translations remembered for the duration of one packet. Shader and DMA
 * packets touch memory one element at a time, and a four-level walk per access
 * dominates their cost. Nothing outlives the packet, so page-table updates
 * made by the guest or by earlier packets are always observed.
 */
#define CP_TLB_ENTRIES 64u

typedef struct CpTlbEntry {
    uint64_t tag;           /* (va page << 5) | vmid << 1 | write */
    uint64_t bus_page;
    uint64_t leaf;          /* bytes the page-table entry maps */
    bool valid;
} CpTlbEntry;

struct ProsperoGpuCp {
    ProsperoGpuEngine *eng;
    CpTlbEntry tlb[CP_TLB_ENTRIES];
    bool tlb_active;
    /* One packet walker per CP; no other caller uses this scratch buffer. */
    uint32_t packet_words[CP_PM4_MAX_WORDS];
    const ProsperoGpuBackend *backend;
    CpQueue gfx[GFX_N_PIPES][GFX_N_QUEUES];
    CpQueue mec[MEC_N_MES * MEC_N_PIPES][MEC_N_QUEUES];
    QEMUTimer *poll_timer;
    CpQueue *gfx_lock;          /* gfx queue holding PKT3_GFX_PIPE_LOCK */
    uint8_t lock_slot;          /* VMState: zero or one-based GFX queue index */
    bool configured;           /* HQD state has been programmed */
    bool checkpoint_prepared;
    bool checkpoint_vulkan;
    bool checkpoint_threaded;
    bool checkpoint_wake;
    NotifierWithReturn migration_notifier;
    NotifierWithReturn precopy_notifier;
    /*
     * With a GPU thread, queues run there instead of in the main loop or
     * in the vCPU that rang a doorbell, and the BQL is released while the
     * backend works so that vCPUs and timers keep running. backend_lock
     * serialises all backend calls.
     */
    bool threaded;
    /* BQL protects worker ownership, pending wakes and the checkpoint freeze. */
    bool worker_active;
    bool kick_pending;
    bool checkpoint_frozen;
    QemuThread thread;
    QemuEvent kick;
    QemuMutex backend_lock;
    uint8_t gds[CP_GDS_BYTES];
    uint8_t ce_ram[CP_CE_RAM_BYTES];
    uint64_t zpass;
    uint64_t packets;
    uint64_t draws;
    uint64_t dispatches;
    uint64_t dma_ops;
    uint64_t eop_irqs;
    /* Per-VMID counts (observation): which address spaces submit work. */
    uint64_t vmid_draws[32];
    uint64_t vmid_dispatches[32];
    unsigned nested_trace_left; /* host diagnostic budget, never guest state */
    unsigned pm4_left, pm4_words_left, draw_trace_left;
    uint64_t draw_completed, draw_skipped, draw_failed; /* since reset/load */
    char last_blocker[160];
};

/* ------------------------------------------------------------------ memory */

static __thread bool cp_in_backend;     /* this thread holds backend_lock */

/* The thread that runs queues; the CP TLB is only used there. */
static __thread bool cp_gpu_thread;
static __thread bool cp_tlb_local;

/*
 * Backend calls run with the BQL released when made from the GPU thread.
 * They touch only backend state, the snapshot of pipeline state and guest
 * RAM, never device registers, IRQs or timers.
 */
static void cp_backend_enter(ProsperoGpuCp *cp)
{
    if (cp->threaded && cp_gpu_thread) {
        bql_unlock();
    }
    {
        int64_t t = prospero_gpu_prof_now();
        qemu_mutex_lock(&cp->backend_lock);
        prospero_gpu_prof_add(PROSPERO_PROF_LOCK_WAIT, t);
    }
    cp_in_backend = true;
}

static void cp_backend_exit(ProsperoGpuCp *cp)
{
    cp_in_backend = false;
    qemu_mutex_unlock(&cp->backend_lock);
    if (cp->threaded && cp_gpu_thread) {
        int64_t t = prospero_gpu_prof_now();
        bql_lock();
        prospero_gpu_prof_add(PROSPERO_PROF_BQL_WAIT, t);
    }
}

static uint64_t reg_pair(const uint32_t *r, uint32_t lo)
{
    return (uint64_t)r[lo] | ((uint64_t)r[lo + 1] << 32);
}

static uint64_t make_u64(uint32_t lo, uint32_t hi)
{
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/*
 * *avail: bytes from va on that this translation covers contiguously. A leaf
 * can map 8 KiB, 64 KiB or 2 MiB, so bulk accesses need not walk per 4 KiB.
 */
static bool cp_translate_leaf(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                              bool wr, uint64_t *bus, uint64_t *avail)
{
    const uint32_t *r = cp->eng->r;
    uint32_t cntl;
    uint64_t root, start, end, leaf = 4096;

    vmid &= 0xfu;
    cntl = r[REG_GCVM_CTX_CNTL(vmid)];
    if (!(cntl & 1u)) {
        if (vmid == 0) {
            *bus = va;
            *avail = 4096u - (va & 4095u);
            return true;
        }
        return false;
    }
    if (cp->tlb_active && cp_tlb_local) {
        uint64_t tag = ((va >> 12) << 5) | (vmid << 1) | wr;
        const CpTlbEntry *t = &cp->tlb[(va >> 12) % CP_TLB_ENTRIES];
        if (t->valid && t->tag == tag) {
            *bus = t->bus_page | (va & 0xfffu);
            *avail = t->leaf - (va & (t->leaf - 1));
            return true;
        }
    }
    root = reg_pair(r, REG_GCVM_CTX_BASE(vmid));
    start = reg_pair(r, REG_GCVM_CTX_START(vmid));
    end = reg_pair(r, REG_GCVM_CTX_END(vmid));
    if ((cntl & 0x7fu) != 7u || start > end || end >= (1ULL << 36) ||
        (va >> 12) < start || (va >> 12) > end ||
        !prospero_gpuvm_system_lookup_leaf(root, va, wr, bus, &leaf)) {
        static uint32_t fail_log;
        if (fail_log < 16u) {
            fail_log++;
            qemu_log_mask(LOG_UNIMP,
                          "prospero-cp: vm%u translate fail va=0x%" PRIx64
                          " wr=%d cntl=0x%x root=0x%" PRIx64 "\n",
                          vmid, va, wr, cntl, root);
        }
        return false;
    }
    if (((va | (leaf - 1)) >> 12) > end) {
        leaf = 4096;            /* the context ends inside this leaf */
    }
    *avail = leaf - (va & (leaf - 1));
    if (cp->tlb_active && cp_tlb_local) {
        CpTlbEntry *t = &cp->tlb[(va >> 12) % CP_TLB_ENTRIES];
        t->tag = ((va >> 12) << 5) | (vmid << 1) | wr;
        t->bus_page = *bus & ~0xfffULL;
        t->leaf = leaf;
        t->valid = true;
    }
    return true;
}

static bool cp_translate(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         bool wr, uint64_t *bus)
{
    uint64_t avail;

    return cp_translate_leaf(cp, vmid, va, wr, bus, &avail);
}

static bool cp_phys_ram_rw(uint64_t pa, void *buf, unsigned len, bool wr)
{
    hwaddr translated, rem = len;
    MemoryRegion *mr;
    MemTxResult res;

    if (pa > MAX_ADDRESS || len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    /*
     * perf-max: a coalesced run may span several RAM regions; check and copy
     * each translated piece. Every byte is still required to be RAM (and not
     * ROM on writes), as before.
     */
    while (len) {
        rem = len;
        mr = address_space_translate(&address_space_memory, pa, &translated,
                                     &rem, wr, MEMTXATTRS_UNSPECIFIED);
        if (!rem || !memory_region_is_ram(mr) ||
            (wr && memory_region_is_rom(mr))) {
            return false;
        }
        rem = MIN(rem, (hwaddr)len);
        res = wr
            ? address_space_write(&address_space_memory, pa,
                                  MEMTXATTRS_UNSPECIFIED, buf, rem)
            : address_space_read(&address_space_memory, pa,
                                 MEMTXATTRS_UNSPECIFIED, buf, rem);
        if (res != MEMTX_OK) {
            return false;
        }
        pa += rem;
        buf = (uint8_t *)buf + rem;
        len -= rem;
    }
    return true;
}

/* --- render targets left on the host GPU (gpu_backend.h: settle) --- */

bool prospero_gpu_target_resident;
bool prospero_gpu_buffers_pending;
uint32_t prospero_gpu_texture_gen;

static struct {
    QemuSpin lock;
    int n;
    ProsperoPhysRun run[PROSPERO_PENDING_MAX];
    /* A range the display waits for while the GPU thread is busy. */
    bool want, want_image;
    uint64_t want_pa, want_len;
    ProsperoScanoutReq want_req;
} cp_pending;
static __thread bool cp_pending_off;

void prospero_gpu_pending_set(const ProsperoPhysRun *runs, int n)
{
    assert(n >= 0 && n <= PROSPERO_PENDING_MAX);
    qemu_spin_lock(&cp_pending.lock);
    memcpy(cp_pending.run, runs, n * sizeof(*runs));
    qatomic_set(&cp_pending.n, n);
    qemu_spin_unlock(&cp_pending.lock);
}

void prospero_gpu_pending_bypass(bool on)
{
    cp_pending_off = on;
}

bool prospero_gpu_pending_hit(uint64_t pa, uint64_t len)
{
    bool hit = false;
    int i;

    if (likely(!qatomic_read(&cp_pending.n))) {
        return false;
    }
    qemu_spin_lock(&cp_pending.lock);
    for (i = 0; i < cp_pending.n && !hit; i++) {
        hit = pa < cp_pending.run[i].hi && cp_pending.run[i].lo < pa + len;
    }
    qemu_spin_unlock(&cp_pending.lock);
    return hit;
}

/*
 * Store pending targets touching [pa, pa + len) before the range is used.
 * Outside a backend call the BQL stays held (callers may be in the middle of
 * a packet); a backend_lock holder never waits for the BQL, so that is safe.
 */
static bool cp_fetch_pending(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    bool ok;

    if (likely(!qatomic_read(&cp_pending.n)) || cp_pending_off ||
        !prospero_gpu_pending_hit(pa, len)) {
        return true;
    }
    if (cp_in_backend) {
        return cp->backend->sync_range(cp, pa, len);
    }
    qemu_mutex_lock(&cp->backend_lock);
    cp_in_backend = true;
    ok = cp->backend->sync_range(cp, pa, len);
    cp_in_backend = false;
    qemu_mutex_unlock(&cp->backend_lock);
    return ok;
}

bool prospero_gpu_cp_scanout_ready(ProsperoGpuCp *cp, uint64_t pa,
                                   uint64_t len)
{
    if (!prospero_gpu_pending_hit(pa, len)) {
        return true;
    }
    if (qemu_mutex_trylock(&cp->backend_lock) == 0) {
        bool ok;

        cp_in_backend = true;
        ok = cp->backend->sync_range(cp, pa, len);
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
        return ok;
    }
    qemu_spin_lock(&cp_pending.lock);
    cp_pending.want_image = false;
    cp_pending.want_pa = pa;
    cp_pending.want_len = len;
    qatomic_set(&cp_pending.want, true);
    qemu_spin_unlock(&cp_pending.lock);
    return false;
}

/* A picture the GPU thread made for the display (cp_fetch_wanted). */
static struct {
    GMutex lock;
    ProsperoScanoutReq req;
    uint32_t *px;
    size_t cap;
    int64_t made_ms;
    bool ready, refused;
} cp_shot;

static bool cp_shot_same(const ProsperoScanoutReq *a,
                         const ProsperoScanoutReq *b)
{
    return a->pa == b->pa && a->w == b->w && a->h == b->h &&
           a->pitch == b->pitch && a->sw_mode == b->sw_mode &&
           a->fmt == b->fmt && a->swap_rb == b->swap_rb &&
           a->out_w == b->out_w && a->out_h == b->out_h;
}

/* cp_shot.lock held: room for one picture. */
static uint32_t *cp_shot_room(const ProsperoScanoutReq *req)
{
    size_t need = (size_t)req->out_w * req->out_h * 4u;

    if (cp_shot.cap < need) {
        g_free(cp_shot.px);
        cp_shot.px = g_try_malloc(need);
        cp_shot.cap = cp_shot.px ? need : 0;
    }
    return cp_shot.px;
}

int prospero_gpu_cp_scanout_image(ProsperoGpuCp *cp,
                                  const ProsperoScanoutReq *req,
                                  uint32_t *dst, size_t stride)
{
    int ret = -1;
    uint32_t y;

    if (!cp || !cp->backend || !cp->backend->scanout_image) {
        return -1;
    }
    g_mutex_lock(&cp_shot.lock);
    if ((cp_shot.ready || cp_shot.refused) &&
        cp_shot_same(&cp_shot.req, req) &&
        g_get_monotonic_time() / 1000 - cp_shot.made_ms < 100) {
        ret = cp_shot.ready ? 1 : -1;
    } else if (!prospero_gpu_pending_hit(req->pa, 1)) {
        ret = -1;
    } else if (qemu_mutex_trylock(&cp->backend_lock) == 0) {
        cp_in_backend = true;
        if (cp_shot_room(req) &&
            cp->backend->scanout_image(cp, req, cp_shot.px)) {
            ret = 1;
        }
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
    } else {
        qemu_spin_lock(&cp_pending.lock);
        cp_pending.want_req = *req;
        cp_pending.want_image = true;
        cp_pending.want_pa = req->pa;
        cp_pending.want_len = 1;
        qatomic_set(&cp_pending.want, true);
        qemu_spin_unlock(&cp_pending.lock);
        ret = 0;
    }
    if (ret == 1) {
        for (y = 0; y < req->out_h; y++) {
            memcpy((uint8_t *)dst + y * stride,
                   cp_shot.px + (size_t)y * req->out_w, req->out_w * 4u);
        }
    }
    if (ret) {
        cp_shot.ready = cp_shot.refused = false;
    }
    g_mutex_unlock(&cp_shot.lock);
    return ret;
}

/* GPU thread, inside a backend call: serve the display's request. */
static void cp_fetch_wanted(ProsperoGpuCp *cp)
{
    ProsperoScanoutReq req;
    uint64_t pa, len;
    bool image;

    if (likely(!qatomic_read(&cp_pending.want))) {
        return;
    }
    qemu_spin_lock(&cp_pending.lock);
    pa = cp_pending.want_pa;
    len = cp_pending.want_len;
    req = cp_pending.want_req;
    image = cp_pending.want_image;
    cp_pending.want_image = false;
    qatomic_set(&cp_pending.want, false);
    qemu_spin_unlock(&cp_pending.lock);
    if (image && prospero_gpu_pending_hit(pa, len)) {
        /* The display never holds this lock while waiting for backend_lock. */
        g_mutex_lock(&cp_shot.lock);
        cp_shot.req = req;
        cp_shot.ready = cp_shot_room(&req) &&
                        cp->backend->scanout_image(cp, &req, cp_shot.px);
        cp_shot.refused = !cp_shot.ready;
        cp_shot.made_ms = g_get_monotonic_time() / 1000;
        g_mutex_unlock(&cp_shot.lock);
        return;                 /* refused: the display then asks for RAM */
    }
    if (prospero_gpu_pending_hit(pa, len)) {
        cp->backend->sync_range(cp, pa, len);
    }
}

/* One physically contiguous piece of a prospero_cp_mem_rw() access. */
static bool cp_bus_rw(ProsperoGpuCp *cp, bool gpuvm_en, uint64_t bus,
                      void *buf, unsigned n, bool wr)
{
    ProsperoGpuEngine *e = cp->eng;
    MemTxResult res;

    if (!cp_fetch_pending(cp, gpuvm_en ? bus : 0,
                          gpuvm_en ? n : n > 4096u ? UINT64_MAX : 0)) {
        return false;
    }
    if (gpuvm_en) {
        /* Oberon GCVM translates GPU VAs directly to unified physical
         * GDDR6 RAM (bypassing PCIe IOMMU). Restrict strictly to RAM. */
        return cp_phys_ram_rw(bus, buf, n, wr);
    }
    if (n > 4096u && !prospero_dma_ram_ok(e->gpu, bus, n, wr, MAX_ADDRESS)) {
        /* Same page-by-page outcome as before coalescing (partial copy up
         * to the first bad page). */
        while (n) {
            unsigned c = MIN(n, 4096u - (unsigned)(bus & 4095u));

            if (!cp_bus_rw(cp, gpuvm_en, bus, buf, c, wr)) {
                return false;
            }
            bus += c;
            buf = (uint8_t *)buf + c;
            n -= c;
        }
        return true;
    }
    if (!prospero_dma_ram_ok(e->gpu, bus, n, wr, MAX_ADDRESS)) {
        return false;
    }
    res = wr ? pci_dma_write(e->gpu, bus, buf, n)
             : pci_dma_read(e->gpu, bus, buf, n);
    return res == MEMTX_OK;
}

bool prospero_cp_mem_rw(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                        void *buf, unsigned len, bool wr)
{
    ProsperoGpuEngine *e = cp->eng;
    bool gpuvm_en = (e->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) != 0;

    if (!len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va) {
        return false;
    }
    /*
     * perf-max: translate page by page as before, but copy physically
     * contiguous pages as one run (one region lookup and one memcpy instead
     * of one per 4 KiB). Large render targets and textures are normally
     * backed by contiguous memory, so a 32 MiB plane becomes a handful of
     * copies instead of 8192. Translation and fault semantics are unchanged:
     * every page is still translated, and the copy of the pages translated
     * so far happens before a later translation fault is reported, as the
     * per-page loop did.
     */
    {
        uint64_t run_bus = 0;
        uint8_t *run_buf = buf;
        unsigned run_len = 0;

        while (len) {
            uint64_t bus, avail;
            unsigned n;

            if (!cp_translate_leaf(cp, vmid, va, wr, &bus, &avail)) {
                if (run_len) {
                    cp_bus_rw(cp, gpuvm_en, run_bus, run_buf, run_len, wr);
                }
                return false;
            }
            n = (unsigned)MIN((uint64_t)len, avail);
            if (run_len && bus == run_bus + run_len) {
                run_len += n;
            } else {
                if (run_len &&
                    !cp_bus_rw(cp, gpuvm_en, run_bus, run_buf, run_len, wr)) {
                    return false;
                }
                run_bus = bus;
                run_buf = buf;
                run_len = n;
            }
            va += n;
            buf = (uint8_t *)buf + n;
            len -= n;
        }
        return !run_len ||
               cp_bus_rw(cp, gpuvm_en, run_bus, run_buf, run_len, wr);
    }
}

/*
 * A chunk that cannot be mapped: one write per run of changed dwords. `addr` is
 * a VA of context `vmid`, or guest-physical with `phys`.
 */
static bool cp_merge_runs(ProsperoGpuCp *cp, bool phys, uint8_t vmid,
                          uint64_t addr, const uint32_t *now,
                          const uint32_t *old, unsigned ndw)
{
    unsigned i = 0, end;

    while (i < ndw) {
        for (end = i; end < ndw && now[end] != old[end]; end++) {
        }
        if (end == i) {
            i++;
            continue;
        }
        if (phys
            ? !cp_phys_ram_rw(addr + i * 4u, (void *)(now + i),
                              (end - i) * 4u, true)
            : !prospero_cp_mem_rw(cp, vmid, addr + i * 4u, (void *)(now + i),
                                  (end - i) * 4u, true)) {
            return false;
        }
        i = end;
    }
    return true;
}

/*
 * Store a chunk's changed dwords through one mapping of physical `pa`. False,
 * with nothing written, when the chunk is not plain writable RAM.
 */
static bool cp_merge_mapped(uint64_t pa, const uint32_t *now,
                            const uint32_t *old, unsigned n)
{
    hwaddr xlat, plen = n;
    MemoryRegion *mr;
    uint32_t *host;
    unsigned i;

    if (pa > MAX_ADDRESS || n - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    WITH_RCU_READ_LOCK_GUARD() {
        mr = address_space_translate(&address_space_memory, pa, &xlat, &plen,
                                     true, MEMTXATTRS_UNSPECIFIED);
        if (plen < n || !memory_region_is_ram(mr) ||
            memory_region_is_rom(mr) || memory_region_is_ram_device(mr)) {
            return false;
        }
    }
    plen = n;
    host = address_space_map(&address_space_memory, pa, &plen, true,
                             MEMTXATTRS_UNSPECIFIED);
    if (!host) {
        return false;
    }
    if (plen < n) {
        address_space_unmap(&address_space_memory, host, plen, true, 0);
        return false;
    }
    for (i = 0; i < n / 4u; i++) {
        /* Never rewrite an unchanged dword: a vCPU may be storing to it. */
        if (now[i] != old[i]) {
            qatomic_set(&host[i], now[i]);
        }
    }
    /* Marks the page dirty, which the write tracker relies on. */
    address_space_unmap(&address_space_memory, host, plen, true, plen);
    return true;
}

bool prospero_cp_mem_merge(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           const void *now, const void *old, uint64_t len)
{
    bool gpuvm_en = (cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) != 0;
    const uint8_t *src = now, *was = old;

    if (!len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va ||
        !QEMU_IS_ALIGNED(va | len, 4)) {
        return false;
    }
    while (len) {
        unsigned n = MIN(len, 4096u - (va & 4095u));

        /* Compare first: an untouched read-only page must not fault. */
        if (memcmp(src, was, n)) {
            const uint32_t *nw = (const uint32_t *)src;
            const uint32_t *od = (const uint32_t *)was;
            bool stored = false;
            uint64_t pa, avail;

            if (gpuvm_en) {
                if (!cp_translate_leaf(cp, vmid, va, true, &pa, &avail) ||
                    !cp_fetch_pending(cp, pa, n)) {
                    return false;
                }
                stored = cp_merge_mapped(pa, nw, od, n);
            }
            if (!stored &&
                !cp_merge_runs(cp, false, vmid, va, nw, od, n / 4u)) {
                return false;
            }
        }
        va += n;
        src += n;
        was += n;
        len -= n;
    }
    return true;
}

bool prospero_cp_phys_merge(ProsperoGpuCp *cp, const ProsperoPhysRun *run,
                            int n, const void *now, const void *old)
{
    const uint8_t *src = now, *was = old;
    int i;

    for (i = 0; i < n; i++) {
        uint64_t pa = run[i].lo, len = run[i].hi - run[i].lo;

        if (!QEMU_IS_ALIGNED(pa | len, 4)) {
            return false;
        }
        while (len) {
            unsigned c = MIN(len, 4096u - (pa & 4095u));
            const uint32_t *nw = (const uint32_t *)src;
            const uint32_t *od = (const uint32_t *)was;

            if (memcmp(src, was, c) && !cp_merge_mapped(pa, nw, od, c) &&
                !cp_merge_runs(cp, true, 0, pa, nw, od, c / 4u)) {
                return false;
            }
            pa += c;
            src += c;
            was += c;
            len -= c;
        }
    }
    return true;
}

/*
 * perf-max: true when guest [va, va + len) holds exactly `buf`. Reads through
 * a small cache-resident bounce buffer and stops at the first difference, so
 * validating a cached 33 MB copy needs no 33 MB allocation. Faults compare
 * unequal.
 */
/*
 * perf-max: compare one physically contiguous run in place, on the RAM
 * block's host pointer (no copy). The same RAM-only rule as cp_bus_rw: GCVM
 * runs are system physical addresses, the others go through the GPU's
 * PCI/IOMMU address space. Returns false on a mismatch, *ok = false when the
 * run is not plain RAM (the caller then falls back to the copying compare).
 */
static bool cp_bus_equal(ProsperoGpuCp *cp, bool gpuvm_en, uint64_t bus,
                         const uint8_t *buf, uint64_t n, bool *ok)
{
    AddressSpace *as = gpuvm_en ? &address_space_memory
                                : pci_get_address_space(cp->eng->gpu);

    *ok = false;
    if (!n || bus > MAX_ADDRESS || n - 1 > MAX_ADDRESS - bus ||
        (!gpuvm_en && !(pci_get_word(cp->eng->gpu->config + PCI_COMMAND) &
                        PCI_COMMAND_MASTER))) {
        return true;
    }
    if (!cp_fetch_pending(cp, gpuvm_en ? bus : 0, gpuvm_en ? n : UINT64_MAX)) {
        return true;
    }
    RCU_READ_LOCK_GUARD();
    while (n) {
        hwaddr xlat, rem = n;
        MemoryRegion *mr = address_space_translate(as, bus, &xlat, &rem, false,
                                                   MEMTXATTRS_UNSPECIFIED);
        const uint8_t *host;

        if (!rem || !memory_region_is_ram(mr) ||
            memory_region_is_ram_device(mr)) {
            return true;
        }
        rem = MIN(rem, (hwaddr)n);
        host = (const uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
        if (memcmp(host, buf, rem)) {
            *ok = true;
            return false;
        }
        bus += rem;
        buf += rem;
        n -= rem;
    }
    *ok = true;
    return true;
}

/* In-place variant of prospero_cp_mem_equal; *ok = false: not decided. */
static bool cp_mem_equal_direct(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                                const uint8_t *buf, uint64_t len, bool *ok)
{
    bool gpuvm_en = (cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) != 0;
    uint64_t run_bus = 0, run_len = 0;
    const uint8_t *run_buf = buf;

    *ok = false;
    if (!len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va) {
        return false;
    }
    while (len) {
        uint64_t bus, avail, n;

        if (!cp_translate_leaf(cp, vmid, va, false, &bus, &avail)) {
            *ok = true;             /* a fault compares unequal */
            return false;
        }
        n = MIN(len, avail);
        if (run_len && bus == run_bus + run_len) {
            run_len += n;
        } else {
            if (run_len &&
                !cp_bus_equal(cp, gpuvm_en, run_bus, run_buf, run_len, ok)) {
                return false;
            }
            if (run_len && !*ok) {
                return false;
            }
            run_bus = bus;
            run_buf = buf;
            run_len = n;
        }
        va += n;
        buf += n;
        len -= n;
    }
    return cp_bus_equal(cp, gpuvm_en, run_bus, run_buf, run_len, ok);
}

/* --- guest write tracking (gpu_dirty.h) --- */

const ProsperoDirtyOps *prospero_dirty_ops;

static bool cp_watch_run(ProsperoGpuCp *cp, uint64_t pa, uint64_t len,
                         ProsperoMemWatch *w, bool *guest, uint64_t since,
                         unsigned long *written, uint64_t bit)
{
    if (pa > MAX_ADDRESS || len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    /* The range's newest contents may still be on the host GPU. */
    if (!cp_fetch_pending(cp, pa, len)) {
        return false;
    }
    w->map = (w->map ^ pa) * 0x9e3779b97f4a7c15ULL;
    w->map = ((w->map ^ (w->map >> 29)) ^ len) * 0xc2b2ae3d27d4eb4fULL;
    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, rem = len;
        MemoryRegion *mr = address_space_translate(&address_space_memory, pa,
                                                   &xlat, &rem, false,
                                                   MEMTXATTRS_UNSPECIFIED);

        rem = MIN(rem, (hwaddr)len);
        if (!rem || !memory_region_is_ram(mr) ||
            !prospero_dirty_ops->sync(mr, xlat, pa, rem, &w->epoch, guest,
                                      since, written, bit)) {
            return false;
        }
        bit += ((pa & 4095u) + rem) >> 12;
        pa += rem;
        len -= rem;
    }
    return true;
}

static bool cp_mem_watch(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         uint64_t len, ProsperoMemWatch *w, bool *guest,
                         uint64_t since, unsigned long *written)
{
    ProsperoMemWatch now = { .map = 14695981039346656037ULL };
    uint64_t run_bus = 0, run_len = 0, base = va & ~4095ULL, run_va = va;
    bool wrote = false;

    w->epoch = 0;
    /* Only GCVM addresses are physical ones; the rest pass an IOMMU. */
    if (!prospero_dirty_ops || !len || va > MAX_ADDRESS ||
        len - 1 > MAX_ADDRESS - va ||
        !(cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u)) {
        return false;
    }
    while (len) {
        uint64_t bus, avail, n;

        if (!cp_translate_leaf(cp, vmid, va, false, &bus, &avail)) {
            return false;
        }
        n = MIN(len, avail);
        if (run_len && bus == run_bus + run_len) {
            run_len += n;
        } else {
            if (run_len &&
                !cp_watch_run(cp, run_bus, run_len, &now, &wrote, since,
                              written, (run_va - base) >> 12)) {
                return false;
            }
            run_va = va;
            run_bus = bus;
            run_len = n;
        }
        va += n;
        len -= n;
    }
    if (!cp_watch_run(cp, run_bus, run_len, &now, &wrote, since, written,
                      (run_va - base) >> 12)) {
        return false;
    }
    *w = now;
    if (guest) {
        *guest |= wrote;
    }
    return true;
}

bool prospero_cp_mem_watch(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint64_t len, ProsperoMemWatch *w, bool *guest)
{
    return cp_mem_watch(cp, vmid, va, len, w, guest, 0, NULL);
}

int prospero_cp_mem_written(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, const ProsperoMemWatch *w,
                            unsigned long *written)
{
    ProsperoMemWatch now;

    if (!w->epoch ||
        !cp_mem_watch(cp, vmid, va, len, &now, NULL, w->epoch, written) ||
        now.map != w->map) {
        return -1;
    }
    return now.epoch != w->epoch;
}

int prospero_cp_phys_runs(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint64_t len, ProsperoPhysRun *out, int max)
{
    int n = 0;

    if (!len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va ||
        !(cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u)) {
        return -1;
    }
    while (len) {
        uint64_t bus, avail, c;

        /* Read-only memory must fail now, not when it is stored later. */
        if (!cp_translate_leaf(cp, vmid, va, true, &bus, &avail)) {
            return -1;
        }
        c = MIN(len, avail);
        if (n && out[n - 1].hi == bus) {
            out[n - 1].hi += c;
        } else {
            if (n == max) {
                return -1;
            }
            out[n++] = (ProsperoPhysRun) { bus, bus + c };
        }
        va += c;
        len -= c;
    }
    return n;
}

bool prospero_cp_mem_unchanged(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                               uint64_t len, const ProsperoMemWatch *w)
{
    ProsperoMemWatch now;

    return w->epoch && prospero_cp_mem_watch(cp, vmid, va, len, &now, NULL) &&
           now.map == w->map && now.epoch == w->epoch;
}

bool prospero_cp_mem_equal(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           const void *buf, uint64_t len)
{
    enum { CHUNK = 256 * 1024 };
    bool ok;
    bool eq = cp_mem_equal_direct(cp, vmid, va, buf, len, &ok);

    if (ok) {
        return eq;
    }
    g_autofree uint8_t *bounce = g_malloc(MIN(len, (uint64_t)CHUNK));
    const uint8_t *p = buf;

    while (len) {
        unsigned n = (unsigned)MIN(len, (uint64_t)CHUNK);

        if (!prospero_cp_mem_rw(cp, vmid, va, bounce, n, false) ||
            memcmp(bounce, p, n)) {
            return false;
        }
        va += n;
        p += n;
        len -= n;
    }
    return true;
}

bool prospero_cp_read_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint32_t *out)
{
    uint32_t v = 0;
    if (!prospero_cp_mem_rw(cp, vmid, va, &v, 4, false)) {
        return false;
    }
    *out = le32_to_cpu(v);
    return true;
}

bool prospero_cp_write_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint32_t val)
{
    uint32_t v = cpu_to_le32(val);
    return prospero_cp_mem_rw(cp, vmid, va, &v, 4, true);
}

bool prospero_cp_write_u64(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint64_t val)
{
    uint64_t v = cpu_to_le64(val);
    return prospero_cp_mem_rw(cp, vmid, va, &v, 8, true);
}

static bool cp_read_u64(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                        uint64_t *out)
{
    uint64_t v = 0;
    if (!prospero_cp_mem_rw(cp, vmid, va, &v, 8, false)) {
        return false;
    }
    *out = le64_to_cpu(v);
    return true;
}

/* 100 MHz GPU reference clock, derived from virtual time. */
static uint64_t cp_gpu_clock(void)
{
    return (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10ULL;
}

/* ----------------------------------------------------------- pipeline state */

void prospero_cp_state_defaults(CpPipelineState *st)
{
    uint32_t i;

    /* CLEAR_STATE restores context registers only: SH, UCONFIG and compute
     * state survive it. */
    memset(st->cb, 0, sizeof(st->cb));
    st->cb_target_mask = 0xffffffffu;
    st->cb_shader_mask = 0xffffffffu;
    st->cb_color_control = 0x00cc0010u; /* CB_NORMAL, ROP3 copy */
    for (i = 0; i < 8u; i++) {
        st->cb_blend_control[i] = 0;
    }
    memset(st->cb_blend_color, 0, sizeof(st->cb_blend_color));
    st->db_render_control = 0;
    st->db_count_control = 0;
    st->db_depth_control = 0;
    st->db_stencil_control = 0;
    st->db_stencil_refmask = 0;
    st->db_stencil_refmask_bf = 0;
    st->db_shader_control = 0;
    st->db_z_info = 0;
    st->db_stencil_info = 0;
    st->db_z_read_base = 0;
    st->db_z_write_base = 0;
    st->db_stencil_read_base = 0;
    st->db_stencil_write_base = 0;
    st->db_htile_base = 0;
    st->db_depth_size_xy = 0;
    st->db_depth_clear = 0;
    st->db_stencil_clear = 0;
    st->screen_scissor_tl = 0;
    st->screen_scissor_br = 0x40004000u;
    st->scissor_tl = 0;
    st->scissor_br = 0x40004000u;
    st->generic_scissor_tl = 0;
    st->generic_scissor_br = 0x40004000u;
    st->vport_scissor_tl = 0;
    st->vport_scissor_br = 0x40004000u;
    memset(st->vport, 0, sizeof(st->vport));
    st->pa_su_sc_mode_cntl = 0;
    st->pa_cl_clip_cntl = 0;
    st->pa_cl_vte_cntl = 0;
    st->spi_ps_input_ena = 0;
    st->spi_ps_input_addr = 0;
    for (i = 0; i < 32u; i++) {
        st->spi_ps_input_cntl[i] = i;
    }
    st->spi_ps_in_control = 0;
    st->spi_shader_col_format = 0;
    st->spi_vs_out_config = 0;
    st->vgt_shader_stages_en = 0;
    st->vgt_ls_hs_config = 0;
    st->vgt_tf_param = 0;
}

static void set_addr_lo(uint64_t *addr, uint32_t val)
{
    *addr = (*addr & ~0xffffffff00ULL) | ((uint64_t)val << 8);
}

static void set_addr_hi(uint64_t *addr, uint32_t val)
{
    *addr = (*addr & 0xffffffffffULL) | ((uint64_t)(val & 0xffu) << 40);
}

static void track_sh_reg(CpPipelineState *st, uint32_t idx, uint32_t val)
{
    if (idx >= 0x2c0cu && idx < 0x2c0cu + CP_GFX_USER_DATA) {
        st->ps_user_data[idx - 0x2c0cu] = val;
        return;
    }
    if (idx >= 0x2c4cu && idx < 0x2c4cu + CP_GFX_USER_DATA) {
        st->vs_user_data[idx - 0x2c4cu] = val;
        return;
    }
    if (idx >= 0x2c8cu && idx < 0x2c8cu + CP_GFX_USER_DATA) {
        st->gs_user_data[idx - 0x2c8cu] = val;
        return;
    }
    if (idx >= 0x2d0cu && idx < 0x2d0cu + CP_GFX_USER_DATA) {
        st->hs_user_data[idx - 0x2d0cu] = val;
        return;
    }
    if (idx >= 0x2e40u && idx < 0x2e40u + CP_CS_USER_DATA) {
        st->cs_user_data[idx - 0x2e40u] = val;
        return;
    }
    switch (idx) {
    case 0x2c08u: set_addr_lo(&st->ps_pgm_addr, val); break;
    case 0x2c09u: set_addr_hi(&st->ps_pgm_addr, val); break;
    case 0x2c0au: st->ps_rsrc1 = val; break;
    case 0x2c0bu: st->ps_rsrc2 = val; break;
    case 0x2c48u: set_addr_lo(&st->vs_pgm_addr, val); break;
    case 0x2c49u: set_addr_hi(&st->vs_pgm_addr, val); break;
    case 0x2c4au: st->vs_rsrc1 = val; break;
    case 0x2c4bu: st->vs_rsrc2 = val; break;
    case 0x2c88u: set_addr_lo(&st->gs_pgm_addr, val); break;
    case 0x2c89u: set_addr_hi(&st->gs_pgm_addr, val); break;
    case 0x2c8au: st->gs_rsrc1 = val; break;
    case 0x2c8bu: st->gs_rsrc2 = val; break;
    case 0x2cc8u: set_addr_lo(&st->es_pgm_addr, val); break;
    case 0x2cc9u: set_addr_hi(&st->es_pgm_addr, val); break;
    case 0x2d08u: set_addr_lo(&st->hs_pgm_addr, val); break;
    case 0x2d09u: set_addr_hi(&st->hs_pgm_addr, val); break;
    case 0x2d0au: st->hs_rsrc1 = val; break;
    case 0x2d0bu: st->hs_rsrc2 = val; break;
    case 0x2d48u: set_addr_lo(&st->ls_pgm_addr, val); break;
    case 0x2d49u: set_addr_hi(&st->ls_pgm_addr, val); break;
    case 0x2e00u: st->cs_dispatch_initiator = val; break;
    case 0x2e04u: case 0x2e05u: case 0x2e06u:
        st->cs_start[idx - 0x2e04u] = val;
        break;
    case 0x2e07u: case 0x2e08u: case 0x2e09u:
        st->cs_num_threads[idx - 0x2e07u] = val;
        break;
    case 0x2e0cu: set_addr_lo(&st->cs_pgm_addr, val); break;
    case 0x2e0du: set_addr_hi(&st->cs_pgm_addr, val); break;
    case 0x2e12u: st->cs_rsrc1 = val; break;
    case 0x2e13u: st->cs_rsrc2 = val; break;
    case 0x2e18u: st->cs_tmpring_size = val; break;
    case 0x2e28u: st->cs_rsrc3 = val; break;
    default: break;
    }
}

static void track_context_reg(CpPipelineState *st, uint32_t idx, uint32_t val)
{
    if (idx >= 0xa318u && idx < 0xa318u + 8u * 15u) {
        CpColorTarget *rt = &st->cb[(idx - 0xa318u) / 15u];
        switch ((idx - 0xa318u) % 15u) {
        case 0: set_addr_lo(&rt->base, val); break;
        case 1: rt->pitch = val; break;
        case 2: rt->slice = val; break;
        case 3: rt->view = val; break;
        case 4: rt->info = val; break;
        case 5: rt->attrib = val; break;
        case 6: rt->dcc_control = val; break;
        case 7: set_addr_lo(&rt->cmask_base, val); break;
        case 9: set_addr_lo(&rt->fmask_base, val); break;
        case 11: rt->clear_word0 = val; break;
        case 12: rt->clear_word1 = val; break;
        case 13: set_addr_lo(&rt->dcc_base, val); break;
        default: break;
        }
        return;
    }
    if (idx >= 0xa390u && idx < 0xa398u) {          /* CB_COLORn_BASE_EXT */
        set_addr_hi(&st->cb[idx - 0xa390u].base, val);
        return;
    }
    if (idx >= 0xa398u && idx < 0xa3a0u) {          /* CMASK_BASE_EXT */
        set_addr_hi(&st->cb[idx - 0xa398u].cmask_base, val);
        return;
    }
    if (idx >= 0xa3a0u && idx < 0xa3a8u) {          /* FMASK_BASE_EXT */
        set_addr_hi(&st->cb[idx - 0xa3a0u].fmask_base, val);
        return;
    }
    if (idx >= 0xa3a8u && idx < 0xa3b0u) {          /* DCC_BASE_EXT */
        set_addr_hi(&st->cb[idx - 0xa3a8u].dcc_base, val);
        return;
    }
    if (idx >= 0xa3b0u && idx < 0xa3b8u) {          /* ATTRIB2 */
        st->cb[idx - 0xa3b0u].attrib2 = val;
        return;
    }
    if (idx >= 0xa3b8u && idx < 0xa3c0u) {          /* ATTRIB3 */
        st->cb[idx - 0xa3b8u].attrib3 = val;
        return;
    }
    if (idx >= 0xa191u && idx < 0xa1b1u) {
        st->spi_ps_input_cntl[idx - 0xa191u] = val;
        return;
    }
    if (idx >= 0xa1e0u && idx < 0xa1e8u) {
        st->cb_blend_control[idx - 0xa1e0u] = val;
        return;
    }
    if (idx >= 0xa105u && idx < 0xa109u) {
        st->cb_blend_color[idx - 0xa105u] = val;
        return;
    }
    if (idx >= 0xa10fu && idx < 0xa115u) {
        st->vport[idx - 0xa10fu] = val;
        return;
    }
    switch (idx) {
    case 0xa000u: st->db_render_control = val; break;
    case 0xa001u: st->db_count_control = val; break;
    case 0xa005u: set_addr_lo(&st->db_htile_base, val); break;
    case 0xa007u: st->db_depth_size_xy = val; break;
    case 0xa00au: st->db_stencil_clear = val; break;
    case 0xa00bu: st->db_depth_clear = val; break;
    case 0xa00cu: st->screen_scissor_tl = val; break;
    case 0xa00du: st->screen_scissor_br = val; break;
    case 0xa010u: st->db_z_info = val; break;
    case 0xa011u: st->db_stencil_info = val; break;
    case 0xa012u: set_addr_lo(&st->db_z_read_base, val); break;
    case 0xa013u: set_addr_lo(&st->db_stencil_read_base, val); break;
    case 0xa014u: set_addr_lo(&st->db_z_write_base, val); break;
    case 0xa015u: set_addr_lo(&st->db_stencil_write_base, val); break;
    case 0xa01au: set_addr_hi(&st->db_z_read_base, val); break;
    case 0xa01bu: set_addr_hi(&st->db_stencil_read_base, val); break;
    case 0xa01cu: set_addr_hi(&st->db_z_write_base, val); break;
    case 0xa01du: set_addr_hi(&st->db_stencil_write_base, val); break;
    case 0xa01eu: set_addr_hi(&st->db_htile_base, val); break;
    case 0xa081u: st->scissor_tl = val; break;
    case 0xa082u: st->scissor_br = val; break;
    case 0xa08eu: st->cb_target_mask = val; break;
    case 0xa08fu: st->cb_shader_mask = val; break;
    case 0xa090u: st->generic_scissor_tl = val; break;
    case 0xa091u: st->generic_scissor_br = val; break;
    case 0xa094u: st->vport_scissor_tl = val; break;
    case 0xa095u: st->vport_scissor_br = val; break;
    case 0xa10bu: st->db_stencil_control = val; break;
    case 0xa10cu: st->db_stencil_refmask = val; break;
    case 0xa10du: st->db_stencil_refmask_bf = val; break;
    case 0xa1b1u: st->spi_vs_out_config = val; break;
    case 0xa1b3u: st->spi_ps_input_ena = val; break;
    case 0xa1b4u: st->spi_ps_input_addr = val; break;
    case 0xa1b6u: st->spi_ps_in_control = val; break;
    case 0xa1c5u: st->spi_shader_col_format = val; break;
    case 0xa200u: st->db_depth_control = val; break;
    case 0xa202u: st->cb_color_control = val; break;
    case 0xa203u: st->db_shader_control = val; break;
    case 0xa204u: st->pa_cl_clip_cntl = val; break;
    case 0xa205u: st->pa_su_sc_mode_cntl = val; break;
    case 0xa206u: st->pa_cl_vte_cntl = val; break;
    case 0xa2d5u: st->vgt_shader_stages_en = val; break;
    case 0xa2d6u: st->vgt_ls_hs_config = val; break;
    case 0xa2dbu: st->vgt_tf_param = val; break;
    default: break;
    }
}

void prospero_cp_track_reg(CpPipelineState *st, uint32_t idx, uint32_t val)
{
    if (idx >= 0x2c00u && idx < 0x3000u) {
        track_sh_reg(st, idx, val);
    } else if (idx >= 0xa000u && idx < 0xb000u) {
        track_context_reg(st, idx, val);
    } else if (idx == 0xc250u) {            /* VGT_TF_MEMORY_BASE */
        set_addr_lo(&st->vgt_tf_memory_base, val);
    } else if (idx == 0xc261u) {            /* VGT_TF_MEMORY_BASE_HI */
        set_addr_hi(&st->vgt_tf_memory_base, val);
    } else if (idx == 0xc242u) {
        st->vgt_prim_type = val;
    } else if (idx == 0xc243u) {
        st->vgt_index_type = val;
    } else if (idx == 0xc24du) {
        st->num_instances = val;
    }
}

void prospero_cp_cb_extent(const CpPipelineState *st, uint32_t slot,
                           uint32_t *width, uint32_t *height)
{
    const CpColorTarget *rt = &st->cb[slot & 7u];
    uint32_t w = 0, h = 0;

    if (rt->attrib2) {
        w = ((rt->attrib2 >> 14) & 0x3fffu) + 1u;
        h = (rt->attrib2 & 0x3fffu) + 1u;
    } else if (rt->pitch) {
        w = ((rt->pitch & 0x7ffu) + 1u) * 8u;
        if (rt->slice) {
            h = (uint32_t)((((uint64_t)(rt->slice & 0x3fffffu) + 1u) * 64u) / w);
        }
    }
    if (!w || !h) {
        /* No programmed extent: fall back to the screen scissor. */
        uint32_t sw = st->screen_scissor_br & 0x7fffu;
        uint32_t sh = (st->screen_scissor_br >> 16) & 0x7fffu;
        w = w ? w : ((sw && sw <= 8192u) ? sw : 1920u);
        h = h ? h : ((sh && sh <= 8192u) ? sh : 1080u);
    }
    if (rt->attrib2) {
        uint32_t mip = (rt->view >> 26) & 0xfu;   /* CB_COLOR_VIEW.MIP_LEVEL */
        w = MAX(1u, w >> mip);
        h = MAX(1u, h >> mip);
    }
    *width = MIN(w, 8192u);
    *height = MIN(h, 8192u);
}

static void clip_to(uint32_t tl, uint32_t br, uint32_t *x0, uint32_t *y0,
                    uint32_t *x1, uint32_t *y1)
{
    if (!br) {
        return; /* never programmed */
    }
    *x0 = MAX(*x0, tl & 0x7fffu);
    *y0 = MAX(*y0, (tl >> 16) & 0x7fffu);
    *x1 = MIN(*x1, br & 0x7fffu);
    *y1 = MIN(*y1, (br >> 16) & 0x7fffu);
}

bool prospero_cp_scissor(const CpPipelineState *st, uint32_t rt_w,
                         uint32_t rt_h, uint32_t *x0, uint32_t *y0,
                         uint32_t *x1, uint32_t *y1)
{
    *x0 = 0;
    *y0 = 0;
    *x1 = rt_w;
    *y1 = rt_h;
    clip_to(st->screen_scissor_tl, st->screen_scissor_br, x0, y0, x1, y1);
    clip_to(st->scissor_tl, st->scissor_br, x0, y0, x1, y1);
    clip_to(st->generic_scissor_tl, st->generic_scissor_br, x0, y0, x1, y1);
    clip_to(st->vport_scissor_tl, st->vport_scissor_br, x0, y0, x1, y1);
    return *x1 > *x0 && *y1 > *y0;
}

void prospero_cp_vertex_stage(const CpPipelineState *st, CpVertexStage *out)
{
    bool primgen = (st->vgt_shader_stages_en >> 13) & 1u;

    if (st->es_pgm_addr && (primgen || !st->vs_pgm_addr)) {
        out->pgm_addr = st->es_pgm_addr;
        out->user_data = st->gs_user_data;
        out->rsrc2 = st->gs_rsrc2;
        out->ngg = true;
    } else if (st->gs_pgm_addr && (primgen || !st->vs_pgm_addr)) {
        out->pgm_addr = st->gs_pgm_addr;
        out->user_data = st->gs_user_data;
        out->rsrc2 = st->gs_rsrc2;
        out->ngg = true;
    } else {
        out->pgm_addr = st->vs_pgm_addr;
        out->user_data = st->vs_user_data;
        out->rsrc2 = st->vs_rsrc2;
        out->ngg = false;
    }
}

void prospero_cp_zpass_add(ProsperoGpuCp *cp, uint64_t samples)
{
    cp->zpass += samples;
}

/* ------------------------------------------------------------------ queues */

static CpQueue *cp_select_queue(ProsperoGpuCp *cp, uint32_t srbm)
{
    uint32_t pipe = srbm & 3u;
    uint32_t me = (srbm >> 2) & 3u;
    uint32_t queue = (srbm >> 8) & 7u;

    if (me == 0) {
        if (pipe < GFX_N_PIPES && queue < GFX_N_QUEUES) {
            return &cp->gfx[pipe][queue];
        }
        return NULL;
    }
    if (me <= MEC_N_MES && pipe < MEC_N_PIPES && queue < MEC_N_QUEUES) {
        return &cp->mec[(me - 1) * MEC_N_PIPES + pipe][queue];
    }
    return NULL;
}

static CpQueue *cp_queue_by_index(ProsperoGpuCp *cp, unsigned n)
{
    unsigned gfx = GFX_N_PIPES * GFX_N_QUEUES;

    if (n < gfx) {
        return &cp->gfx[n / GFX_N_QUEUES][n % GFX_N_QUEUES];
    }
    n -= gfx;
    if (n < MEC_N_MES * MEC_N_PIPES * MEC_N_QUEUES) {
        return &cp->mec[n / MEC_N_QUEUES][n % MEC_N_QUEUES];
    }
    return NULL;
}

static inline uint32_t q_reg(const CpQueue *q, uint32_t reg_idx)
{
    uint32_t base = q->is_mec ? MEC_HQD_FIRST : GFX_HQD_FIRST;
    return q->regs[reg_idx - base];
}

static void q_set_reg(ProsperoGpuCp *cp, CpQueue *q, uint32_t reg_idx,
                      uint32_t val)
{
    uint32_t base = q->is_mec ? MEC_HQD_FIRST : GFX_HQD_FIRST;
    q->regs[reg_idx - base] = val;
    if (cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]) == q) {
        cp->eng->r[reg_idx] = val;
    }
}

static void cp_sync_aperture_to_regs(ProsperoGpuCp *cp)
{
    CpQueue *q = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
    uint32_t first, last, idx;

    if (!q) {
        return;
    }
    first = q->is_mec ? MEC_HQD_FIRST : GFX_HQD_FIRST;
    last = q->is_mec ? MEC_HQD_LAST : GFX_HQD_LAST;
    for (idx = first; idx <= last; idx++) {
        cp->eng->r[idx] = q->regs[idx - first];
    }
}

static void q_note_err(ProsperoGpuCp *cp, CpQueue *q, const char *msg)
{
    q->blocked = true;
    g_strlcpy(cp->last_blocker, msg, sizeof(cp->last_blocker));
    if (strcmp(q->last_err, msg) != 0) {
        g_strlcpy(q->last_err, msg, sizeof(q->last_err));
        qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: %s%u.%u.%u stopped: %s\n",
                      q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue, msg);
    }
}

static int q_fault(ProsperoGpuCp *cp, CpQueue *q, const char *msg)
{
    q_note_err(cp, q, msg);
    return CP_FAULT;
}

/* Observation only: say which stage of a stream fetch failed. */
static void cp_explain_fetch(ProsperoGpuCp *cp, CpQueue *q, unsigned depth,
                             uint8_t vmid, uint64_t va, uint32_t pos,
                             uint32_t avail)
{
    const uint32_t *r = cp->eng->r;
    uint8_t v = vmid & 0xfu;
    uint32_t cntl = r[REG_GCVM_CTX_CNTL(v)];
    uint64_t bus = 0;
    bool tr = cp_translate(cp, vmid, va, false, &bus);
    static uint32_t logged;

    if (logged++ >= 32u) {
        return;
    }
    qemu_log_mask(LOG_UNIMP,
                  "prospero-gpu-cp: %s%u.%u.%u fetch fault depth=%u vmid=%u "
                  "va=0x%" PRIx64 " pos=0x%x avail=0x%x cntl=0x%x "
                  "root=0x%" PRIx64 " start=0x%" PRIx64 " end=0x%" PRIx64
                  " translate=%d bus=0x%" PRIx64 " bus_ram=%d\n",
                  q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue, depth,
                  v, va, pos, avail, cntl,
                  reg_pair(r, REG_GCVM_CTX_BASE(v)),
                  reg_pair(r, REG_GCVM_CTX_START(v)),
                  reg_pair(r, REG_GCVM_CTX_END(v)), tr, bus,
                  tr ? cp_phys_ram_rw(bus, &(uint32_t){0}, 4, false) : -1);
}

static void cp_arm_timer(ProsperoGpuCp *cp, int64_t delay_ns);

static void q_drop_stream_state(CpQueue *q)
{
    q->ib_depth = 0;
    q->ib_request = false;
    q->ib_chain = false;
    q->skip_dwords = 0;
    q->waiting = false;
    q->wait_logged = false;
    q->blocked = false;
}

/* Register writes may land while the GPU thread runs q without the BQL. */
static void q_request_drop(CpQueue *q)
{
    if (q->running) {
        q->drop_pending = true;
    } else {
        q_drop_stream_state(q);
    }
}

static bool cp_eval_cmp(uint32_t func, uint64_t val, uint64_t ref)
{
    switch (func & 7u) {
    case 0: return true;
    case 1: return val < ref;
    case 2: return val <= ref;
    case 3: return val == ref;
    case 4: return val != ref;
    case 5: return val >= ref;
    case 6: return val > ref;
    default: return false;
    }
}

static void cp_write_gc_reg(ProsperoGpuCp *cp, CpQueue *q, uint32_t idx,
                            uint32_t val)
{
    if (idx >= 0x20000u) {
        return;
    }
    cp->eng->r[idx] = val;
    if (idx == REG_SRBM_GFX_CNTL) {
        cp_sync_aperture_to_regs(cp);
    } else if (idx >= GFX_HQD_FIRST && idx <= GFX_HQD_LAST) {
        CpQueue *sel = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
        if (sel && !sel->is_mec) {
            sel->regs[idx - GFX_HQD_FIRST] = val;
        }
    } else if (idx >= MEC_HQD_FIRST && idx <= MEC_HQD_LAST) {
        CpQueue *sel = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
        if (sel && sel->is_mec) {
            sel->regs[idx - MEC_HQD_FIRST] = val;
        }
    } else {
        prospero_cp_track_reg(&q->st, idx, val);
    }
}

/* ------------------------------------------------------------ data movement */

static bool cp_gds_rw(ProsperoGpuCp *cp, uint64_t off, void *buf,
                      uint32_t len, bool wr)
{
    if (off >= CP_GDS_BYTES || len > CP_GDS_BYTES - off) {
        return false;
    }
    if (wr) {
        memcpy(cp->gds + off, buf, len);
    } else {
        memcpy(buf, cp->gds + off, len);
    }
    return true;
}

static int cp_exec_dma_data(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                            const uint32_t *w, uint32_t nwords)
{
    uint32_t cntl, cmd, src_sel, dst_sel, bytes, rem, n;
    uint64_t src, dst;
    bool sas, das, saic, daic;
    uint8_t buf[4096];

    if (nwords < 7) {
        return q_fault(cp, q, "DMA_DATA packet too short");
    }
    cntl = w[1];
    cmd = w[6];
    src_sel = (cntl >> 29) & 3u;
    dst_sel = (cntl >> 20) & 3u;
    src = make_u64(w[2], w[3]);
    dst = make_u64(w[4], w[5]);
    bytes = cmd & 0x3ffffffu;
    sas = (cmd >> 26) & 1u;     /* source is register space */
    das = (cmd >> 27) & 1u;     /* destination is register space */
    saic = (cmd >> 28) & 1u;    /* source address does not increment */
    daic = (cmd >> 29) & 1u;    /* bit 30 is RAW_WAIT, not DAIC */

    if (bytes == 0 || dst_sel == 2u /* NOWHERE */) {
        return CP_OK;
    }
    if (bytes > MAX_DMA_BYTES) {
        return q_fault(cp, q, "DMA_DATA size > 64 MiB");
    }
    rem = bytes;
    while (rem) {
        n = MIN(rem, (uint32_t)sizeof(buf));
        if ((saic && src_sel != 2u) || daic || sas || das) {
            n = MIN(n, 4u);
        }
        if (src_sel == 2u) {                         /* immediate fill */
            uint32_t i;
            for (i = 0; i < n; i += 4) {
                stl_le_p(buf + i, w[2]);
            }
        } else if (src_sel == 1u) {                  /* GDS */
            if (!cp_gds_rw(cp, src, buf, n, false)) {
                return q_fault(cp, q, "DMA_DATA GDS source out of range");
            }
        } else if (sas) {                            /* register */
            uint32_t reg = (uint32_t)(src >> 2) & 0x1ffffu;
            stl_le_p(buf, cp->eng->r[reg]);
        } else if (!prospero_cp_mem_rw(cp, vmid, src, buf, n, false)) {
            return q_fault(cp, q, "DMA_DATA source fault");
        }
        if (dst_sel == 1u) {                         /* GDS */
            if (!cp_gds_rw(cp, dst, buf, n, true)) {
                return q_fault(cp, q, "DMA_DATA GDS destination out of range");
            }
        } else if (das) {
            cp_write_gc_reg(cp, q, (uint32_t)(dst >> 2), ldl_le_p(buf));
        } else if (!prospero_cp_mem_rw(cp, vmid, dst, buf, n, true)) {
            return q_fault(cp, q, "DMA_DATA destination fault");
        }
        if (!saic && src_sel != 2u) {
            src += n;
        }
        if (!daic) {
            dst += n;
        }
        rem -= n;
    }
    cp->dma_ops++;
    return CP_OK;
}

static int cp_exec_copy_data(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                             const uint32_t *w, uint32_t nwords)
{
    uint32_t flags, src_sel, dst_sel, len;
    uint64_t src_addr, dst_addr, val = 0;
    bool is_64;
    uint8_t tmp[8] = { 0 };

    if (nwords < 6) {
        return q_fault(cp, q, "COPY_DATA packet too short");
    }
    flags = w[1];
    src_sel = flags & 0xfu;
    dst_sel = (flags >> 8) & 0xfu;
    is_64 = (flags >> 16) & 1u;
    src_addr = make_u64(w[2], w[3]);
    dst_addr = make_u64(w[4], w[5]);
    len = is_64 ? 8u : 4u;

    switch (src_sel) {
    case 0: {                                        /* register */
        uint32_t reg = w[2] & 0x1ffffu;
        val = cp->eng->r[reg];
        if (is_64 && reg + 1u < 0x20000u) {
            val |= (uint64_t)cp->eng->r[reg + 1u] << 32;
        }
        break;
    }
    case 1: case 2:                                  /* memory / TC L2 */
        if (!prospero_cp_mem_rw(cp, vmid, src_addr & ~3ULL, tmp, len, false)) {
            return q_fault(cp, q, "COPY_DATA source DMA fault");
        }
        val = is_64 ? ldq_le_p(tmp) : ldl_le_p(tmp);
        break;
    case 3:                                          /* GDS */
        if (!cp_gds_rw(cp, w[2], tmp, len, false)) {
            return q_fault(cp, q, "COPY_DATA GDS source out of range");
        }
        val = is_64 ? ldq_le_p(tmp) : ldl_le_p(tmp);
        break;
    case 4:                                          /* perf counter */
        val = 0;
        break;
    case 5:                                          /* immediate */
        val = is_64 ? src_addr : (uint64_t)w[2];
        break;
    case 9:                                          /* GPU clock count */
        val = cp_gpu_clock();
        break;
    default:
        return q_fault(cp, q, "COPY_DATA unsupported src_sel");
    }

    if (dst_sel == 0u) {
        uint32_t reg = w[4] & 0x1ffffu;
        cp_write_gc_reg(cp, q, reg, (uint32_t)val);
        if (is_64) {
            cp_write_gc_reg(cp, q, reg + 1u, (uint32_t)(val >> 32));
        }
        return CP_OK;
    }
    if (dst_sel == 1u || dst_sel == 2u || dst_sel == 5u) {
        bool ok = is_64
            ? prospero_cp_write_u64(cp, vmid, dst_addr & ~3ULL, val)
            : prospero_cp_write_u32(cp, vmid, dst_addr & ~3ULL, (uint32_t)val);
        return ok ? CP_OK : q_fault(cp, q, "COPY_DATA dest DMA fault");
    }
    if (dst_sel == 3u) {
        stq_le_p(tmp, val);
        return cp_gds_rw(cp, w[4], tmp, len, true)
            ? CP_OK : q_fault(cp, q, "COPY_DATA GDS dest out of range");
    }
    return q_fault(cp, q, "COPY_DATA unsupported dst_sel");
}

/* TC_OP_* atomics: low 5 bits select the operation, bit 5 selects 64-bit,
 * bit 6 selects the no-return form (irrelevant here). */
static bool cp_atomic_value(uint32_t op, bool is_64, uint64_t cur,
                            uint64_t src, uint64_t cmp, uint64_t *out)
{
    int64_t scur = is_64 ? (int64_t)cur : (int64_t)(int32_t)cur;
    int64_t ssrc = is_64 ? (int64_t)src : (int64_t)(int32_t)src;

    switch (op & 0x1fu) {
    case 0x07: *out = src; break;                          /* SWAP */
    case 0x08: *out = (cur == cmp) ? src : cur; break;     /* CMPSWAP */
    case 0x0f: *out = cur + src; break;                    /* ADD */
    case 0x10: *out = cur - src; break;                    /* SUB */
    case 0x11: *out = (scur < ssrc) ? cur : src; break;    /* SMIN */
    case 0x12: *out = MIN(cur, src); break;                /* UMIN */
    case 0x13: *out = (scur > ssrc) ? cur : src; break;    /* SMAX */
    case 0x14: *out = MAX(cur, src); break;                /* UMAX */
    case 0x15: *out = cur & src; break;
    case 0x16: *out = cur | src; break;
    case 0x17: *out = cur ^ src; break;
    case 0x18: *out = (cur >= src) ? 0 : cur + 1; break;   /* INC */
    case 0x19: *out = (!cur || cur > src) ? src : cur - 1; break; /* DEC */
    default: return false;
    }
    if (!is_64) {
        *out = (uint32_t)*out;
    }
    return true;
}

/* ---------------------------------------------------------------- drawing */

static bool cp_predicate_passes(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid)
{
    uint32_t op = (q->st.pred_ctl >> 16) & 7u;
    bool draw_if_set = (q->st.pred_ctl >> 8) & 1u;
    uint64_t v = 0;

    if (op == 3u) {                                   /* 64-bit boolean */
        if (!cp_read_u64(cp, vmid, q->st.pred_addr, &v)) {
            return true;
        }
    } else if (op == 4u) {                            /* 32-bit boolean */
        uint32_t v32 = 0;
        if (!prospero_cp_read_u32(cp, vmid, q->st.pred_addr, &v32)) {
            return true;
        }
        v = v32;
    } else {
        return true;   /* disabled, or query predication: render */
    }
    return draw_if_set ? (v != 0) : (v == 0);
}

/* A compositor can nest a client's IB in its own address space. Report the
 * actual stream containing the work, before backend execution. This does
 * not imply successful rasterization or identify the client by itself. */
static void cp_trace_nested(ProsperoGpuCp *cp, CpQueue *q, const char *event,
                            uint32_t value, uint64_t target)
{
    const CpIb *ib;

    if (!cp->nested_trace_left || q->ib_depth < 2 ||
        !qemu_loglevel_mask(LOG_UNIMP)) {
        return;
    }
    ib = &q->ib[q->ib_depth - 1];
    cp->nested_trace_left--;
    qemu_log_mask(LOG_UNIMP, "prospero-cp: nested-ib %s%u.%u.%u vmid=%u "
                  "base=0x%" PRIx64 " dw=%u parent=0x%" PRIx64
                  " packet=%" PRIu64 " %s pos=%u value=%u target=0x%" PRIx64 "\n",
                  q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                  ib->vmid, ib->base, ib->size, q->ib[q->ib_depth - 2].base,
                  cp->packets, event, ib->rp, value, target);
}

/* Log the actual fetch without a guest re-read or flush. Exclude wait
 * retries and keep the legacy nested-only budget independent. */
static void cp_trace_packet(ProsperoGpuCp *cp, const CpQueue *q, uint8_t vmid,
                            unsigned depth, uint64_t base, uint32_t size,
                            uint32_t pos, const uint32_t *w, uint32_t n, int rc)
{
    if (rc == CP_WAIT || !qemu_loglevel_mask(LOG_UNIMP)) {
        return;
    }
    if (n > cp->pm4_words_left) {
        cp->pm4_left = 0;
    } else {
        g_autoptr(GString) words = g_string_sized_new(n * 8u);
        for (unsigned i = 0; i < n; i++) {
            g_string_append_printf(words, "%08x", w[i]);
        }
        qemu_log_mask(LOG_UNIMP, "prospero-cp: pm4 %s%u.%u.%u vmid=%u "
                      "depth=%u base=0x%" PRIx64 " dw=%u pos=%u packet=%" PRIu64
                      " rc=%d words=%s\n",
                      q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                      vmid, depth, base, size, pos, cp->packets, rc, words->str);
        cp->pm4_left--;
        cp->pm4_words_left -= n;
    }
    if (!cp->pm4_left || !cp->pm4_words_left) {
        cp->pm4_left = 0;
        qemu_log_mask(LOG_UNIMP, "prospero-cp: pm4-budget exhausted\n");
    }
}

/* --- flight recorder: the packets before an unreadable shader --- */

#define CP_REC_PACKETS 160u

static struct CpRecPacket {
    uint8_t vmid, pipe, depth, op;
    uint16_t n;
    uint32_t w[6];
} cp_rec[CP_REC_PACKETS];
static uint32_t cp_rec_n;

static void cp_rec_packet(const CpQueue *q, uint8_t vmid, unsigned depth,
                          const uint32_t *w, uint32_t nwords)
{
    struct CpRecPacket *p = &cp_rec[cp_rec_n++ % CP_REC_PACKETS];

    p->vmid = vmid;
    p->pipe = q->pipe | (q->is_mec ? 0x80u : 0);
    p->depth = depth;
    p->op = (w[0] >> 8) & 0xffu;
    p->n = MIN(nwords, 0xffffu);
    for (uint32_t i = 0; i < G_N_ELEMENTS(p->w); i++) {
        p->w[i] = i + 1u < nwords ? w[i + 1u] : 0;
    }
}

static void cp_explain_program(ProsperoGpuCp *cp, uint8_t vmid,
                               const char *stage, uint64_t addr)
{
    uint32_t w[8] = { 0 };
    uint64_t bus = 0;
    bool tr, rd;

    if (!addr) {
        return;
    }
    tr = cp_translate(cp, vmid, addr, false, &bus);
    rd = prospero_cp_mem_rw(cp, vmid, addr, w, sizeof(w), false);
    qemu_log_mask(LOG_UNIMP, "prospero-cp: bad draw %s=0x%" PRIx64
                  " translate=%d bus=0x%" PRIx64 " read=%d %08x %08x %08x %08x"
                  " %08x %08x %08x %08x\n", stage, addr, tr, bus, rd,
                  w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}

/*
 * A draw whose program can't be read or decoded draws nothing. Stopping the
 * queue instead makes the guest reset the GPU and lose every client.
 * PROSPERO_GPU_BAD_SHADER_STOP=1 stops it, as before.
 */
static bool cp_skip_bad_shader(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                               const char *err)
{
    static int stop = -1;
    static uint32_t logged;

    if (!g_str_has_prefix(err, "shader fetch/decode fault") &&
        !g_str_has_prefix(err, "unsupported RDNA insn")) {
        return false;
    }
    if (stop < 0) {
        const char *e = getenv("PROSPERO_GPU_BAD_SHADER_STOP");
        stop = e && e[0] == '1';
    }
    if (logged < 64u) {
        qemu_log_mask(LOG_UNIMP, "prospero-cp: bad draw #%u packet=%" PRIu64
                      " pipe=%u vmid=%u %s: %s\n", ++logged, cp->packets,
                      q->pipe, vmid, stop ? "stops" : "skipped", err);
        cp_explain_program(cp, vmid, "es", q->st.es_pgm_addr);
        cp_explain_program(cp, vmid, "vs", q->st.vs_pgm_addr);
        cp_explain_program(cp, vmid, "ps", q->st.ps_pgm_addr);
        for (uint32_t i = CP_REC_PACKETS; logged <= 4u && i; i--) {
            const struct CpRecPacket *p;

            if (cp_rec_n < i) {
                continue;
            }
            p = &cp_rec[(cp_rec_n - i) % CP_REC_PACKETS];
            qemu_log_mask(LOG_UNIMP, "prospero-cp: rec -%u pipe=%x vmid=%u "
                          "d=%u op=0x%02x n=%u %08x %08x %08x %08x %08x %08x\n",
                          i, p->pipe, p->vmid, p->depth, p->op, p->n, p->w[0],
                          p->w[1], p->w[2], p->w[3], p->w[4], p->w[5]);
        }
    }
    return !stop;
}

static int cp_draw(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                   uint32_t count, bool indexed, uint64_t index_addr)
{
    char err[160] = { 0 };
    static uint32_t draw_log_cnt;
    const char *skip = NULL;
    bool ok = true;

    cp_trace_nested(cp, q, "draw-attempt", count, q->st.cb[0].base);
    if (draw_log_cnt < 24u || cp->vmid_draws[vmid & 31u] < 4u) {
        CpVertexStage vs;
        draw_log_cnt++;
        prospero_cp_vertex_stage(&q->st, &vs);
        qemu_log_mask(LOG_UNIMP,
                      "prospero-cp: DRAW vmid=%u cnt=%u idx=%d inst=%u prim=%u "
                      "ps=0x%" PRIx64 " vtx=0x%" PRIx64 " ngg=%d stages=0x%x "
                      "cb_ctl=0x%x mask=0x%x cb0=0x%" PRIx64 " attr2=0x%x "
                      "attr3=0x%x info=0x%x\n",
                      vmid, count, indexed, q->st.num_instances,
                      q->st.vgt_prim_type, q->st.ps_pgm_addr, vs.pgm_addr,
                      vs.ngg, q->st.vgt_shader_stages_en,
                      q->st.cb_color_control, q->st.cb_target_mask,
                      q->st.cb[0].base, q->st.cb[0].attrib2,
                      q->st.cb[0].attrib3, q->st.cb[0].info);
    }
    cp->draws++;
    cp->vmid_draws[vmid & 31u]++;
    if (!count) {
        skip = "zero-count";
    } else {
        int64_t t = prospero_gpu_prof_now();

        cp_backend_enter(cp);
        ok = cp->backend->exec_draw(cp, vmid, &q->st, count, indexed,
                                    index_addr, &skip, err, sizeof(err));
        cp_backend_exit(cp);
        prospero_gpu_prof_add(PROSPERO_PROF_DRAW, t);
        if (!ok && cp_skip_bad_shader(cp, q, vmid, err)) {
            ok = true;
            skip = "bad-shader";
        }
    }
    if (!ok) {
        cp->draw_failed++;
    } else if (skip) {
        cp->draw_skipped++;
    } else {
        cp->draw_completed++;
    }
    if (cp->draw_trace_left && qemu_loglevel_mask(LOG_UNIMP)) {
        CpVertexStage vs;
        prospero_cp_vertex_stage(&q->st, &vs);
        qemu_log_mask(LOG_UNIMP, "prospero-cp: draw-result packet=%" PRIu64
                      " vmid=%u count=%u result=%s cb0=0x%" PRIx64
                      " mask=0x%x info=0x%x attr2=0x%x attr3=0x%x"
                      " vs=0x%" PRIx64 " ps=0x%" PRIx64 "\n",
                      cp->packets, vmid, count, !ok ? "failed" :
                      (skip ? skip : "completed"), q->st.cb[0].base,
                      q->st.cb_target_mask, q->st.cb[0].info,
                      q->st.cb[0].attrib2, q->st.cb[0].attrib3,
                      vs.pgm_addr, q->st.ps_pgm_addr);
        if (!--cp->draw_trace_left) {
            qemu_log_mask(LOG_UNIMP, "prospero-cp: draw-budget exhausted\n");
        }
    }
    return ok ? CP_OK : q_fault(cp, q, err);
}

static uint32_t cp_index_bytes(const CpPipelineState *st)
{
    switch (st->vgt_index_type & 3u) {
    case 1: return 4u;
    case 2: return 1u;
    default: return 2u;
    }
}

static void cp_load_draw_sgpr(ProsperoGpuCp *cp, CpQueue *q, uint32_t loc,
                              uint32_t val)
{
    if (loc & 0xffffu) {
        cp_write_gc_reg(cp, q, 0x2c00u + (loc & 0xffffu), val);
    }
}

/* One indirect draw record: {count, instances, first, [base_vertex,] inst} */
static int cp_draw_indirect_one(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                                uint64_t args, bool indexed,
                                uint32_t vtx_loc, uint32_t inst_loc)
{
    uint32_t a[5] = { 0 };
    uint32_t n = indexed ? 5u : 4u, i;
    uint32_t saved_inst = q->st.num_instances;
    uint32_t base_vertex, start_instance;
    int rc;

    for (i = 0; i < n; i++) {
        if (!prospero_cp_read_u32(cp, vmid, args + i * 4u, &a[i])) {
            return q_fault(cp, q, "indirect draw argument fault");
        }
    }
    base_vertex = indexed ? a[3] : a[2];
    start_instance = indexed ? a[4] : a[3];
    cp_load_draw_sgpr(cp, q, vtx_loc, base_vertex);
    cp_load_draw_sgpr(cp, q, inst_loc, start_instance);
    if (!a[1]) {
        return CP_OK;
    }
    q->st.num_instances = a[1];
    q->st.draw_base_vertex = base_vertex;
    q->st.draw_start_instance = start_instance;
    if (indexed) {
        rc = cp_draw(cp, q, vmid, a[0], true,
                     q->st.index_base + (uint64_t)a[2] * cp_index_bytes(&q->st));
    } else {
        rc = cp_draw(cp, q, vmid, a[0], false, 0);
    }
    q->st.num_instances = saved_inst;
    q->st.draw_base_vertex = 0;
    q->st.draw_start_instance = 0;
    return rc;
}

static int cp_dispatch(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                       uint32_t x, uint32_t y, uint32_t z, uint32_t init)
{
    char err[160] = { 0 };
    uint32_t dim[3] = { x, y, z };
    uint32_t saved_start[3], i;
    static uint32_t disp_log_cnt;
    bool ok;

    cp_trace_nested(cp, q, "dispatch-attempt", init, q->st.cs_pgm_addr);
    if (disp_log_cnt < 24u || cp->vmid_dispatches[vmid & 31u] < 4u) {
        disp_log_cnt++;
        qemu_log_mask(LOG_UNIMP,
                      "prospero-cp: DISPATCH vmid=%u dim=(%u,%u,%u) init=0x%x "
                      "threads=(%u,%u,%u) rsrc2=0x%x pgm=0x%" PRIx64 "\n",
                      vmid, x, y, z, init, q->st.cs_num_threads[0],
                      q->st.cs_num_threads[1], q->st.cs_num_threads[2],
                      q->st.cs_rsrc2, q->st.cs_pgm_addr);
    }
    cp->dispatches++;
    cp->vmid_dispatches[vmid & 31u]++;
    if (!(init & 1u)) {                              /* COMPUTE_SHADER_EN */
        return CP_OK;
    }
    q->st.cs_dispatch_initiator = init;
    memcpy(saved_start, q->st.cs_start, sizeof(saved_start));
    for (i = 0; i < 3u; i++) {
        uint32_t threads = MAX(1u, q->st.cs_num_threads[i] & 0xffffu);
        if (init & BIT(5)) {                         /* USE_THREAD_DIMENSIONS */
            dim[i] = (uint32_t)DIV_ROUND_UP((uint64_t)dim[i], threads);
        }
        if (init & BIT(2)) {                         /* FORCE_START_AT_000 */
            q->st.cs_start[i] = 0;
        }
        /* With a non-zero start the packet dimension is the end group. */
        dim[i] = (dim[i] > q->st.cs_start[i]) ? dim[i] - q->st.cs_start[i] : 0;
    }
    if (!dim[0] || !dim[1] || !dim[2]) {
        memcpy(q->st.cs_start, saved_start, sizeof(saved_start));
        return CP_OK;
    }
    {
        int64_t t = prospero_gpu_prof_now();
        cp_backend_enter(cp);
        ok = cp->backend->exec_cs(cp, vmid, &q->st, dim[0], dim[1], dim[2],
                                  err, sizeof(err));
        cp_backend_exit(cp);
        prospero_gpu_prof_add(PROSPERO_PROF_CS, t);
    }
    memcpy(q->st.cs_start, saved_start, sizeof(saved_start));
    return ok ? CP_OK : q_fault(cp, q, err);
}

static bool cp_flush_with(ProsperoGpuCp *cp, bool (*fl)(ProsperoGpuCp *cp),
                          const char *fn, int line);

/* perf-max: pending compute buffers go to memory before the CPU can be told. */
static bool cp_store_buffers_at(ProsperoGpuCp *cp, const char *fn, int line)
{
    if (!qatomic_read(&prospero_gpu_buffers_pending) || !cp->backend ||
        !cp->backend->store_buffers) {
        return true;
    }
    return cp_flush_with(cp, cp->backend->store_buffers, fn, line);
}

/*
 * Before the guest CPU is told that work finished. Its reads of a pending
 * target cannot be caught; PROSPERO_VK_LAZY_WB=fence stores them all here.
 */
static bool cp_settle_for_cpu(ProsperoGpuCp *cp, const char *fn, int line)
{
    static int fence = -1;
    bool ok;

    if (fence < 0) {
        const char *e = getenv("PROSPERO_VK_LAZY_WB");
        fence = e && !strcmp(e, "fence");
    }
    ok = fence ? prospero_gpu_cp_flush_at(cp, fn, line)
               : prospero_gpu_cp_settle_at(cp, fn, line);
    return cp_store_buffers_at(cp, fn, line) && ok;
}

FILE *prospero_tl_file;

void prospero_tl_write(const char *tag, uint64_t a, uint64_t b)
{
    fprintf(prospero_tl_file, "%" PRId64 " %s %" PRIx64 " %" PRIx64 "\n",
            g_get_monotonic_time(), tag, a, b);
}

static uint32_t cp_tl_queue(const CpQueue *q)
{
    return (q->is_mec ? 0x100u : 0) | q->pipe << 4 | q->queue;
}

static void cp_raise_eop(ProsperoGpuCp *cp, const CpQueue *q, uint8_t vmid,
                         uint32_t context)
{
    /* GFX10 EOP ring_id: pipe[1:0], me[3:2], queue[6:4]. */
    uint8_t ring_id = (uint8_t)((q->pipe & 3u) | ((q->me & 3u) << 2) |
                                ((q->queue & 7u) << 4));

    prospero_gpu_ih_push_ex(cp->eng, IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP_DONE,
                            ring_id, vmid, context);
    PROSPERO_TL("eop", cp_tl_queue(q), vmid);
    cp->eop_irqs++;
}

static int cp_end_of_pipe(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                          uint32_t data_sel, uint32_t int_sel,
                          uint64_t addr, uint64_t val, uint32_t context)
{
    bool ok = true;

    if (!cp_settle_for_cpu(cp, __func__, __LINE__)) {
        return CP_FAULT;
    }
    switch (data_sel) {
    case 0:                                  /* no data */
        break;
    case 1:
        ok = prospero_cp_write_u32(cp, vmid, addr, (uint32_t)val);
        break;
    case 2:
        ok = prospero_cp_write_u64(cp, vmid, addr, val);
        break;
    case 3:                                  /* GPU clock */
    case 4:                                  /* CP perf counter */
        ok = prospero_cp_write_u64(cp, vmid, addr, cp_gpu_clock());
        break;
    case 5: {                                /* GDS dwords */
        uint8_t tmp[4];
        uint32_t i, off = (uint32_t)val & 0xffffu, n = (uint32_t)val >> 16;
        for (i = 0; ok && i < n; i++) {
            ok = cp_gds_rw(cp, off + i * 4u, tmp, 4, false) &&
                 prospero_cp_mem_rw(cp, vmid, addr + i * 4u, tmp, 4, true);
        }
        break;
    }
    default:
        return q_fault(cp, q, "end-of-pipe unsupported data_sel");
    }
    if (!ok) {
        return q_fault(cp, q, "end-of-pipe fence write fault");
    }
    /* 1 = interrupt only, 2 = interrupt after write confirm.
     * 3 = write confirm without interrupt. */
    if (int_sel == 1u || int_sel == 2u) {
        cp_raise_eop(cp, q, vmid, context);
    }
    return CP_OK;
}

static int cp_event_write(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                          const uint32_t *w, uint32_t nwords)
{
    uint32_t event_index, i;
    uint64_t addr;

    if (nwords < 2) {
        return q_fault(cp, q, "EVENT_WRITE packet too short");
    }
    uint32_t event_type = w[1] & 0x3fu;
    event_index = (w[1] >> 8) & 0xfu;
    if (event_type == 0x07u || event_type == 0x0fu ||
        event_type == 0x10u) {                /* CS/VS/PS_PARTIAL_FLUSH */
        if (!prospero_gpu_cp_settle(cp)) {
            return CP_FAULT;
        }
    }
    if (nwords < 4) {
        return CP_OK;
    }
    if (event_index == 1u && event_type == 0x01u) { /* ZPASS_DONE: per-RB pairs */
        addr = make_u64(w[2] & ~7u, w[3] & 0xffffu);
        if (!prospero_gpu_cp_settle(cp)) {
            return CP_FAULT;
        }
        if (cp->backend && cp->backend->finish_draws) {
            cp_backend_enter(cp);
            cp->backend->finish_draws();
            cp_backend_exit(cp);
        }
        for (i = 0; i < 16u; i++) {
            if (!prospero_cp_write_u64(cp, vmid, addr + i * 16u,
                                       (i ? 0 : cp->zpass) | BIT_ULL(63))) {
                return q_fault(cp, q, "ZPASS_DONE write fault");
            }
        }
    } else if ((event_index == 2u && event_type == 0x16u) ||
               (event_index == 3u && event_type >= 0x1eu && event_type <= 0x21u)) {
        uint32_t n = (event_index == 2u) ? 11u : 4u;
        addr = make_u64(w[2] & ~7u, w[3] & 0xffffu);
        if (!prospero_gpu_cp_settle(cp)) {
            return CP_FAULT;
        }
        for (i = 0; i < n; i++) {
            if (!prospero_cp_write_u64(cp, vmid, addr + i * 8u, BIT_ULL(63))) {
                return q_fault(cp, q, "EVENT_WRITE statistics fault");
            }
        }
    }
    return CP_OK;
}

static int cp_request_ib(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                         uint64_t addr, uint32_t control, unsigned depth)
{
    uint32_t dwords = control & MAX_IB_DWORDS;
    uint8_t ib_vmid = (control >> 24) & 0xfu;

    if (!dwords) {
        return CP_OK;
    }
    /* IB_BASE_HI is DW[15:0] of the address-high dword; bits 31:16 are
     * reserved and ignored by the CP (gfx10 PM4; amdgpu emits
     * upper_32_bits(addr) & 0xffff). 7.00 AgcCompositor's ring submissions
     * set some of them, which made the fetch address non-canonical. */
    if (addr >> 48) {
        static uint32_t logged;
        if (logged++ < 8u) {
            qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: %s%u.%u.%u IB base-hi "
                          "reserved bits 0x%04x ignored (addr 0x%012" PRIx64
                          " dwords=%u control=0x%08x depth=%u)\n",
                          q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                          (unsigned)(addr >> 48),
                          addr & ((1ULL << 48) - 1), dwords, control, depth);
        }
        addr &= (1ULL << 48) - 1;
    }
    /* Only the privileged ring may select a VMID; nested IBs inherit it. */
    if (depth > 0 || !ib_vmid) {
        ib_vmid = vmid;
    }
    q->ib_chain = depth > 0 && (control & BIT(20));
    if (!q->ib_chain && depth >= CP_IB_LEVELS) {
        return q_fault(cp, q, "INDIRECT_BUFFER nesting too deep");
    }
    q->ib_next = (CpIb) { .base = addr, .size = dwords, .rp = 0,
                          .vmid = ib_vmid };
    q->ib_request = true;
    return CP_OK;
}

/* ------------------------------------------------------------- PM4 dispatch */

static int cp_set_reg_seq(ProsperoGpuCp *cp, CpQueue *q, uint32_t reg_base,
                          const uint32_t *w, uint32_t nwords)
{
    uint32_t reg, i;

    if (nwords < 2) {
        return q_fault(cp, q, "SET_*_REG packet too short");
    }
    reg = reg_base + (w[1] & 0xffffu);
    for (i = 2; i < nwords; i++) {
        cp_write_gc_reg(cp, q, reg + (i - 2), w[i]);
    }
    return CP_OK;
}

static int cp_load_reg_ranges(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                              uint32_t reg_base, const uint32_t *w,
                              uint32_t nwords)
{
    uint64_t base;
    uint32_t p, k;

    if (nwords < 5 || ((nwords - 3u) & 1u)) {
        return q_fault(cp, q, "LOAD_*_REG invalid packet length");
    }
    base = make_u64(w[1] & ~3u, w[2]);
    for (p = 3; p + 1u < nwords; p += 2u) {
        uint32_t off = w[p] & 0xffffu;
        uint32_t cnt = w[p + 1u] & 0x3fffu;
        for (k = 0; k < cnt; k++) {
            uint32_t v = 0;
            if (!prospero_cp_read_u32(cp, vmid,
                                      base + (uint64_t)(off + k) * 4u, &v)) {
                return q_fault(cp, q, "LOAD_*_REG DMA read fault");
            }
            cp_write_gc_reg(cp, q, reg_base + off + k, v);
        }
    }
    return CP_OK;
}

static int cp_load_reg_index(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                             uint32_t reg_base, const uint32_t *w,
                             uint32_t nwords)
{
    uint64_t base;
    uint32_t off, cnt, k;

    if (nwords < 5) {
        return q_fault(cp, q, "LOAD_*_REG_INDEX invalid packet length");
    }
    base = (w[1] & 1u) ? q->st.base_addr + (w[1] & ~3u)
                       : make_u64(w[1] & ~3u, w[2]);
    off = w[3] & 0xffffu;
    cnt = w[4] & 0x3fffu;
    if (!(w[3] >> 31)) {                        /* contiguous data */
        for (k = 0; k < cnt; k++) {
            uint32_t v = 0;
            if (!prospero_cp_read_u32(cp, vmid, base + (uint64_t)k * 4u, &v)) {
                return q_fault(cp, q, "LOAD_*_REG_INDEX DMA read fault");
            }
            cp_write_gc_reg(cp, q, reg_base + off + k, v);
        }
        return CP_OK;
    }
    for (k = 0; k < cnt; k++) {                 /* {offset, data} pairs */
        uint32_t roff = 0, v = 0;
        if (!prospero_cp_read_u32(cp, vmid, base + (uint64_t)k * 8u, &roff) ||
            !prospero_cp_read_u32(cp, vmid, base + (uint64_t)k * 8u + 4u, &v)) {
            return q_fault(cp, q, "LOAD_*_REG_INDEX pair DMA read fault");
        }
        roff &= 0xffffu;
        cp_write_gc_reg(cp, q, roff < reg_base ? reg_base + roff : roff, v);
    }
    return CP_OK;
}

static int cp_wait_reg_mem(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                           const uint32_t *w, uint32_t nwords, bool wide)
{
    uint32_t func, mem_space, operation;
    uint64_t val = 0, ref, mask;

    if (nwords < (wide ? 9u : 7u)) {
        return q_fault(cp, q, "WAIT_REG_MEM packet too short");
    }
    if (!prospero_gpu_cp_settle(cp)) {
        return CP_FAULT;
    }
    func = w[1] & 7u;
    mem_space = (w[1] >> 4) & 3u;
    operation = (w[1] >> 6) & 3u;       /* bit 8 is the engine, not a width */
    if (wide) {
        ref = make_u64(w[4], w[5]);
        mask = make_u64(w[6], w[7]);
    } else {
        ref = w[4];
        mask = w[5];
    }
    if (!mem_space) {
        uint32_t reg = w[2] & 0x1ffffu;
        if (operation == 1u) {          /* write ref to reg0, poll reg1 */
            cp_write_gc_reg(cp, q, reg, (uint32_t)ref);
            reg = w[3] & 0x1ffffu;
        }
        val = cp->eng->r[reg];
        if (wide && reg + 1u < 0x20000u) {
            val |= (uint64_t)cp->eng->r[reg + 1u] << 32;
        }
        if (operation == 1u) {
            /* The emulated flush/invalidate completes immediately. */
            return CP_OK;
        }
    } else {
        uint64_t addr = make_u64(w[2] & ~3u, w[3]);
        uint32_t v32 = 0;
        if (wide ? !cp_read_u64(cp, vmid, addr, &val)
                 : !prospero_cp_read_u32(cp, vmid, addr, &v32)) {
            return q_fault(cp, q, "WAIT_REG_MEM DMA read fault");
        }
        if (!wide) {
            val = v32;
        }
    }
    return cp_eval_cmp(func, val & mask, ref) ? CP_OK : CP_WAIT;
}

/*
 * Packets that only set up state, write GC registers, or draw. Any other
 * packet may observe or change guest memory, so render targets the backend
 * holds go back first.
 */
bool prospero_cp_packet_keeps_targets(const uint32_t *w, uint32_t nwords)
{
    uint32_t op;

    if (!nwords) {
        return false;
    }
    op = (w[0] >> 8) & 0xffu;
    switch (op) {
    case PKT3_NOP:
    case PKT3_CONTEXT_CONTROL:
    case PKT3_PFP_SYNC_ME:
    case PKT3_PREAMBLE_CNTL:
    case PKT3_INCREMENT_CE_COUNTER:
    case PKT3_INCREMENT_DE_COUNTER:
    case PKT3_WAIT_ON_CE_COUNTER:
    case PKT3_WAIT_ON_DE_COUNTER_DIFF:
    case PKT3_SWITCH_BUFFER:
    case PKT3_FRAME_CONTROL:
    case PKT3_PRIME_UTCL2:
    case PKT3_DRAW_PREAMBLE:
    case PKT3_OCCLUSION_QUERY:
    case PKT3_PRED_EXEC:
    case PKT3_SET_BASE:
    case PKT3_CLEAR_STATE:
    case PKT3_SET_CONFIG_REG:
    case PKT3_SET_CONTEXT_REG:
    case PKT3_SET_CONTEXT_REG_INDEX:
    case PKT3_SET_SH_REG:
    case PKT3_SET_SH_REG_INDEX:
    case PKT3_SET_UCONFIG_REG:
    case PKT3_SET_UCONFIG_REG_INDEX:
    case PKT3_CONTEXT_REG_RMW:
    case PKT3_REG_RMW:
    case PKT3_LOAD_CONFIG_REG:
    case PKT3_LOAD_CONTEXT_REG:
    case PKT3_LOAD_SH_REG:
    case PKT3_LOAD_UCONFIG_REG:
    case PKT3_LOAD_SH_REG_INDEX:
    case PKT3_LOAD_UCONFIG_REG_INDEX:
    case PKT3_LOAD_CONTEXT_REG_INDEX:
    case PKT3_INDEX_BUFFER_SIZE:
    case PKT3_INDEX_BASE:
    case PKT3_INDEX_TYPE:
    case PKT3_NUM_INSTANCES:
    case PKT3_DRAW_INDEX_AUTO:
    case PKT3_DRAW_INDEX_2:
    case PKT3_DRAW_INDEX_OFFSET_2:
    case PKT3_INDIRECT_BUFFER:
        return true;
    case PKT3_WRITE_DATA: {
        /*
         * Keep resident render targets only for GC register-only writes
         * (dst_sel == 0) whose entire destination range lies in non-rendering
         * UCONFIG scratch/marker registers (e.g. 0xc343 debug markers). Any
         * write to memory, GDS, GCVM, HQD, SH, CONTEXT, or VGT/CP-control
         * registers flushes first.
         */
        uint32_t reg, end_reg;
        bool one_reg;
        if (nwords < 5u || ((w[1] >> 8) & 0xfu) != 0u) {
            return false;
        }
        reg = w[2] & 0x1ffffu;
        one_reg = (w[1] >> 15) & 1u;
        end_reg = one_reg ? reg : reg + (nwords - 5u);
        return reg >= 0xc300u && end_reg <= 0xcfffu && end_reg >= reg;
    }
    default:
        return false;
    }
}

/*
 * perf-max: guest CPU reads cannot be trapped, so pending compute buffers are
 * stored before any packet that writes memory or signals: such a write may be
 * the label the CPU polls.
 */
bool prospero_cp_packet_keeps_buffers(const uint32_t *w, uint32_t nwords)
{
    if (!nwords) {
        return false;
    }
    if (prospero_cp_packet_keeps_targets(w, nwords)) {
        return true;
    }
    switch ((w[0] >> 8) & 0xffu) {
    case PKT3_DISPATCH_DIRECT:
    case PKT3_DISPATCH_INDIRECT:
    case PKT3_ACQUIRE_MEM:
    case PKT3_SURFACE_SYNC:
    case PKT3_WAIT_REG_MEM:
    case PKT3_WAIT_REG_MEM64:
        return true;
    case PKT3_EVENT_WRITE:
        return nwords < 4u;                 /* no address */
    default:
        return false;
    }
}

static bool cp_dispatch_keeps_targets(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_VK_CS_KEEP_RT");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Return CP_OK, CP_WAIT (retry this packet later) or CP_FAULT. */
static int cp_exec_pkt3(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                        const uint32_t *w, uint32_t nwords, unsigned depth)
{
    uint32_t hdr = w[0];
    uint32_t op = (hdr >> 8) & 0xffu;
    static uint32_t pkt_trace_cnt;

    cp_rec_packet(q, vmid, depth, w, nwords);
    if (vmid != 0 && pkt_trace_cnt < 120u) {
        pkt_trace_cnt++;
        qemu_log_mask(LOG_UNIMP,
                      "prospero-cp: PKT[%u] vmid=%u d=%u op=0x%02x n=%u "
                      "w1=0x%08x w2=0x%08x w3=0x%08x\n",
                      pkt_trace_cnt, vmid, depth, op, nwords,
                      nwords > 1 ? w[1] : 0u, nwords > 2 ? w[2] : 0u,
                      nwords > 3 ? w[3] : 0u);
    }

    /*
     * perf-max: a direct dispatch leaves the decision to the backend, which
     * writes resident targets back only when the stage touches them (and
     * before any software fallback). PROSPERO_VK_CS_KEEP_RT=0 restores the
     * flush here. The site is named after the opcode for the profiler.
     */
    if (!prospero_cp_packet_keeps_buffers(w, nwords) &&
        !cp_store_buffers_at(cp, "pkt3-op", (int)op)) {
        return CP_FAULT;
    }
    if (!prospero_cp_packet_keeps_targets(w, nwords) &&
        !(op == PKT3_DISPATCH_DIRECT && cp_dispatch_keeps_targets()) &&
        !prospero_gpu_cp_settle_at(cp, "pkt3-op", (int)op)) {
        return CP_FAULT;
    }

    /* Header bit 0: packet is predicated. */
    if ((hdr & 1u) && !cp_predicate_passes(cp, q, vmid)) {
        return CP_OK;
    }

    switch (op) {
    case PKT3_NOP:
    case PKT3_CONTEXT_CONTROL:
    case PKT3_PFP_SYNC_ME:
    case PKT3_PREAMBLE_CNTL:
    case PKT3_INCREMENT_CE_COUNTER:   /* CE and DE run serially here */
    case PKT3_INCREMENT_DE_COUNTER:
    case PKT3_WAIT_ON_CE_COUNTER:
    case PKT3_WAIT_ON_DE_COUNTER_DIFF:
    case PKT3_SWITCH_BUFFER:
    case PKT3_FRAME_CONTROL:
    case PKT3_PRIME_UTCL2:
    case PKT3_DRAW_PREAMBLE:
    case PKT3_OCCLUSION_QUERY:
    case PKT3_PRED_EXEC:              /* single device: always execute */
        return CP_OK;

    case PKT3_EVENT_WRITE:
        return cp_event_write(cp, q, vmid, w, nwords);

    case PKT3_SURFACE_SYNC:
    case PKT3_ACQUIRE_MEM:
        if (!prospero_gpu_cp_settle(cp)) {
            return CP_FAULT;
        }
        if (cp->backend->invalidate) {
            /* Atomic: not worth releasing the BQL for. */
            cp->backend->invalidate();
        }
        return CP_OK;

    case PKT3_REWIND:
        /* The CP re-reads this packet until software sets VALID. */
        return (nwords >= 2 && !(w[1] >> 31)) ? CP_WAIT : CP_OK;

    case PKT3_SET_BASE:
        if (nwords >= 4 && (w[1] & 0xfu) == 1u) {
            q->st.base_addr = make_u64(w[2] & ~7u, w[3] & 0xffffu);
        }
        return CP_OK;

    case PKT3_CLEAR_STATE:
        prospero_cp_state_defaults(&q->st);
        return CP_OK;

    case PKT3_SET_PREDICATION:
        if (nwords >= 4) {
            q->st.pred_ctl = w[1];
            q->st.pred_addr = make_u64(w[2] & ~3u, w[3] & 0xffffu);
        } else if (nwords >= 3) {
            q->st.pred_ctl = w[2] & ~0xffu;
            q->st.pred_addr = make_u64(w[1] & ~3u, w[2] & 0xffu);
        }
        return CP_OK;

    case PKT3_SET_CONFIG_REG:
        return cp_set_reg_seq(cp, q, 0x2000u, w, nwords);
    case PKT3_SET_CONTEXT_REG:
    case PKT3_SET_CONTEXT_REG_INDEX:
        return cp_set_reg_seq(cp, q, 0xa000u, w, nwords);
    case PKT3_SET_SH_REG:
    case PKT3_SET_SH_REG_INDEX:
        return cp_set_reg_seq(cp, q, 0x2c00u, w, nwords);
    case PKT3_SET_UCONFIG_REG:
    case PKT3_SET_UCONFIG_REG_INDEX:
        return cp_set_reg_seq(cp, q, 0xc000u, w, nwords);

    case PKT3_CONTEXT_REG_RMW:
        if (nwords < 4) {
            return q_fault(cp, q, "CONTEXT_REG_RMW packet too short");
        } else {
            uint32_t reg = 0xa000u + (w[1] & 0xffffu);
            cp_write_gc_reg(cp, q, reg,
                            (cp->eng->r[reg & 0x1ffffu] & ~w[2]) |
                            (w[3] & w[2]));
        }
        return CP_OK;

    case PKT3_REG_RMW:
        if (nwords < 4) {
            return q_fault(cp, q, "REG_RMW packet too short");
        } else {
            uint32_t reg = w[1] & 0xffffu;
            cp_write_gc_reg(cp, q, reg, (cp->eng->r[reg] & w[2]) | w[3]);
        }
        return CP_OK;

    case PKT3_LOAD_CONFIG_REG:
        return cp_load_reg_ranges(cp, q, vmid, 0x2000u, w, nwords);
    case PKT3_LOAD_CONTEXT_REG:
        return cp_load_reg_ranges(cp, q, vmid, 0xa000u, w, nwords);
    case PKT3_LOAD_SH_REG:
        return cp_load_reg_ranges(cp, q, vmid, 0x2c00u, w, nwords);
    case PKT3_LOAD_UCONFIG_REG:
        return cp_load_reg_ranges(cp, q, vmid, 0xc000u, w, nwords);

    case PKT3_LOAD_SH_REG_INDEX:
        return cp_load_reg_index(cp, q, vmid, 0x2c00u, w, nwords);
    case PKT3_LOAD_UCONFIG_REG_INDEX:
        return cp_load_reg_index(cp, q, vmid, 0xc000u, w, nwords);
    case PKT3_LOAD_CONTEXT_REG_INDEX:
        return cp_load_reg_index(cp, q, vmid, 0xa000u, w, nwords);

    case PKT3_LOAD_CONST_RAM:
    case PKT3_DUMP_CONST_RAM: {
        bool load = op == PKT3_LOAD_CONST_RAM;
        uint64_t addr;
        uint32_t ndw, ram;
        if (nwords < 5) {
            return q_fault(cp, q, "CONST_RAM packet too short");
        }
        addr = load ? make_u64(w[1] & ~3u, w[2]) : make_u64(w[3] & ~3u, w[4]);
        ndw = (load ? w[3] : w[2]) & 0x7fffu;
        ram = (load ? w[4] : w[1]) & 0xffffu;
        if (!ndw) {
            return CP_OK;
        }
        if (ram >= CP_CE_RAM_BYTES || ndw * 4u > CP_CE_RAM_BYTES - ram) {
            return q_fault(cp, q, "CONST_RAM range out of bounds");
        }
        if (!prospero_cp_mem_rw(cp, vmid, addr, cp->ce_ram + ram, ndw * 4u,
                                !load)) {
            return q_fault(cp, q, "CONST_RAM DMA fault");
        }
        return CP_OK;
    }

    case PKT3_WRITE_CONST_RAM: {
        uint32_t ram, i;
        if (nwords < 3) {
            return q_fault(cp, q, "WRITE_CONST_RAM packet too short");
        }
        ram = w[1] & 0xffffu;
        if (ram >= CP_CE_RAM_BYTES ||
            (nwords - 2u) * 4u > CP_CE_RAM_BYTES - ram) {
            return q_fault(cp, q, "WRITE_CONST_RAM out of bounds");
        }
        for (i = 2; i < nwords; i++) {
            stl_le_p(cp->ce_ram + ram + (i - 2u) * 4u, w[i]);
        }
        return CP_OK;
    }

    case PKT3_WRITE_DATA: {
        uint32_t dst_sel, i;
        uint64_t addr;
        bool one_reg;
        if (nwords < 4) {
            return q_fault(cp, q, "WRITE_DATA packet too short");
        }
        dst_sel = (w[1] >> 8) & 0xfu;
        one_reg = (w[1] >> 15) & 1u;
        addr = make_u64(w[2] & ~3u, w[3]);
        for (i = 4; i < nwords; i++) {
            uint32_t k = one_reg ? 0u : i - 4u;
            if (dst_sel == 0u) {
                cp_write_gc_reg(cp, q, (w[2] & 0x1ffffu) + k, w[i]);
            } else if (dst_sel == 3u) {
                uint32_t le = cpu_to_le32(w[i]);
                if (!cp_gds_rw(cp, (w[2] & 0xffffu) + k * 4u, &le, 4, true)) {
                    return q_fault(cp, q, "WRITE_DATA GDS out of range");
                }
            } else if (!prospero_cp_write_u32(cp, vmid,
                                              addr + (uint64_t)k * 4u, w[i])) {
                return q_fault(cp, q, "WRITE_DATA DMA fault");
            }
        }
        return CP_OK;
    }

    case PKT3_WAIT_REG_MEM:
        return cp_wait_reg_mem(cp, q, vmid, w, nwords, false);
    case PKT3_WAIT_REG_MEM64:
        return cp_wait_reg_mem(cp, q, vmid, w, nwords, true);

    case PKT3_COND_WRITE: {
        uint32_t val = 0;
        uint64_t addr;
        if (nwords < 9) {
            return q_fault(cp, q, "COND_WRITE packet too short");
        }
        if (w[1] & BIT(4)) {
            addr = make_u64(w[2] & ~3u, w[3]);
            if (!prospero_cp_read_u32(cp, vmid, addr, &val)) {
                return q_fault(cp, q, "COND_WRITE poll fault");
            }
        } else {
            val = cp->eng->r[w[2] & 0x1ffffu];
        }
        if (!cp_eval_cmp(w[1] & 7u, val & w[5], w[4])) {
            return CP_OK;
        }
        if (w[1] & BIT(8)) {
            addr = make_u64(w[6] & ~3u, w[7]);
            if (!prospero_cp_write_u32(cp, vmid, addr, w[8])) {
                return q_fault(cp, q, "COND_WRITE store fault");
            }
        } else {
            cp_write_gc_reg(cp, q, w[6] & 0x1ffffu, w[8]);
        }
        return CP_OK;
    }

    case PKT3_MEM_SEMAPHORE: {
        uint64_t addr, v = 0;
        uint32_t sel;
        if (nwords < 3) {
            return q_fault(cp, q, "MEM_SEMAPHORE packet too short");
        }
        addr = make_u64(w[1] & ~7u, w[2] & 0xffffu);
        sel = w[2] >> 29;
        if (!cp_read_u64(cp, vmid, addr, &v)) {
            return q_fault(cp, q, "MEM_SEMAPHORE read fault");
        }
        if (sel == 6u) {                       /* signal */
            v++;
        } else if (sel == 7u) {                /* wait */
            if (!v) {
                return CP_WAIT;
            }
            v--;
        } else {
            return q_fault(cp, q, "MEM_SEMAPHORE unsupported select");
        }
        return prospero_cp_write_u64(cp, vmid, addr, v)
            ? CP_OK : q_fault(cp, q, "MEM_SEMAPHORE write fault");
    }

    case PKT3_ATOMIC_MEM: {
        uint32_t atomic_op, v32 = 0;
        uint64_t addr, src, cmp_v, cur = 0, next_v = 0;
        bool is_64;
        if (nwords < 9) {
            return q_fault(cp, q, "ATOMIC_MEM packet too short");
        }
        atomic_op = w[1] & 0x7fu;
        is_64 = (atomic_op & 0x20u) != 0;
        addr = make_u64(w[2] & ~3u, w[3]);
        src = is_64 ? make_u64(w[4], w[5]) : w[4];
        cmp_v = is_64 ? make_u64(w[6], w[7]) : w[6];
        if (is_64 ? !cp_read_u64(cp, vmid, addr, &cur)
                  : !prospero_cp_read_u32(cp, vmid, addr, &v32)) {
            return q_fault(cp, q, "ATOMIC_MEM read fault");
        }
        if (!is_64) {
            cur = v32;
        }
        /* COMMAND=1: loop until the compare value matches (semaphore). */
        if (((w[1] >> 8) & 0xfu) == 1u && cur != cmp_v) {
            return CP_WAIT;
        }
        if (!cp_atomic_value(atomic_op, is_64, cur, src, cmp_v, &next_v)) {
            return q_fault(cp, q, "ATOMIC_MEM unsupported opcode");
        }
        if (is_64 ? !prospero_cp_write_u64(cp, vmid, addr, next_v)
                  : !prospero_cp_write_u32(cp, vmid, addr, (uint32_t)next_v)) {
            return q_fault(cp, q, "ATOMIC_MEM write fault");
        }
        return CP_OK;
    }

    case PKT3_COND_EXEC: {
        uint32_t val = 0;
        if (nwords < 5) {
            return q_fault(cp, q, "COND_EXEC packet too short");
        }
        if (!prospero_cp_read_u32(cp, vmid, make_u64(w[1] & ~3u, w[2]), &val)) {
            return q_fault(cp, q, "COND_EXEC DMA read fault");
        }
        if (!val) {
            q->skip_dwords = w[4] & 0x3fffu;
        }
        return CP_OK;
    }

    case PKT3_DMA_DATA:
        return cp_exec_dma_data(cp, q, vmid, w, nwords);

    case PKT3_COPY_DATA:
        return cp_exec_copy_data(cp, q, vmid, w, nwords);

    case PKT3_DISPATCH_DIRECT:
        if (nwords < 5) {
            return q_fault(cp, q, "DISPATCH_DIRECT packet too short");
        }
        return cp_dispatch(cp, q, vmid, w[1], w[2], w[3], w[4]);

    case PKT3_DISPATCH_INDIRECT: {
        uint64_t addr;
        uint32_t dims[3] = { 0, 0, 0 }, init, i;
        if (nwords < 3) {
            return q_fault(cp, q, "DISPATCH_INDIRECT packet too short");
        }
        if (nwords >= 4) {                    /* MEC: absolute address */
            addr = make_u64(w[1] & ~3u, w[2]);
            init = w[3];
        } else {                              /* ME: offset from SET_BASE */
            addr = q->st.base_addr + w[1];
            init = w[2];
        }
        for (i = 0; i < 3u; i++) {
            if (!prospero_cp_read_u32(cp, vmid, addr + i * 4u, &dims[i])) {
                return q_fault(cp, q, "DISPATCH_INDIRECT DMA read fault");
            }
        }
        return cp_dispatch(cp, q, vmid, dims[0], dims[1], dims[2], init);
    }

    case PKT3_INDEX_BUFFER_SIZE:
        if (nwords >= 2) {
            q->st.index_buffer_size = w[1];
        }
        return CP_OK;

    case PKT3_INDEX_BASE:
        if (nwords < 3) {
            return q_fault(cp, q, "INDEX_BASE packet too short");
        }
        q->st.index_base = make_u64(w[1] & ~1u, w[2] & 0xffffu);
        return CP_OK;

    case PKT3_INDEX_TYPE:
        if (nwords >= 2) {
            q->st.vgt_index_type = w[1];
        }
        return CP_OK;

    case PKT3_NUM_INSTANCES:
        if (nwords >= 2) {
            q->st.num_instances = w[1];
        }
        return CP_OK;

    case PKT3_DRAW_INDEX_AUTO:
        if (nwords < 3) {
            return q_fault(cp, q, "DRAW_INDEX_AUTO packet too short");
        }
        return cp_draw(cp, q, vmid, w[1], false, 0);

    case PKT3_DRAW_INDEX_2:
        if (nwords < 6) {
            return q_fault(cp, q, "DRAW_INDEX_2 packet too short");
        }
        return cp_draw(cp, q, vmid, MIN(w[4], w[1] ? w[1] : w[4]), true,
                       make_u64(w[2], w[3]));

    case PKT3_DRAW_INDEX_OFFSET_2:
        if (nwords < 5) {
            return q_fault(cp, q, "DRAW_INDEX_OFFSET_2 packet too short");
        }
        return cp_draw(cp, q, vmid, w[3], true,
                       q->st.index_base +
                       (uint64_t)w[2] * cp_index_bytes(&q->st));

    case PKT3_DRAW_INDIRECT:
    case PKT3_DRAW_INDEX_INDIRECT:
        if (nwords < 5) {
            return q_fault(cp, q, "DRAW_INDIRECT packet too short");
        }
        return cp_draw_indirect_one(cp, q, vmid, q->st.base_addr + w[1],
                                    op == PKT3_DRAW_INDEX_INDIRECT,
                                    w[2], w[3]);

    case PKT3_DRAW_INDIRECT_MULTI:
    case PKT3_DRAW_INDEX_INDIRECT_MULTI: {
        uint32_t count, stride, i;
        if (nwords < 10) {
            return q_fault(cp, q, "DRAW_INDIRECT_MULTI packet too short");
        }
        count = w[5];
        stride = w[8];
        if (w[4] & BIT(30)) {                 /* count comes from memory */
            uint32_t mem_count = 0;
            if (!prospero_cp_read_u32(cp, vmid,
                                      make_u64(w[6] & ~3u, w[7]), &mem_count)) {
                return q_fault(cp, q, "DRAW_INDIRECT_MULTI count fault");
            }
            count = MIN(count, mem_count);
        }
        if (count > 4096u) {
            return q_fault(cp, q, "DRAW_INDIRECT_MULTI count exceeds 4096");
        }
        for (i = 0; i < count; i++) {
            int rc;
            if (w[4] & BIT(31)) {             /* DRAW_INDEX_ENABLE */
                cp_load_draw_sgpr(cp, q, w[4], i);
            }
            rc = cp_draw_indirect_one(cp, q, vmid,
                                      q->st.base_addr + w[1] +
                                      (uint64_t)i * stride,
                                      op == PKT3_DRAW_INDEX_INDIRECT_MULTI,
                                      w[2], w[3]);
            if (rc != CP_OK) {
                return rc;
            }
        }
        return CP_OK;
    }

    case PKT3_INDIRECT_BUFFER:
    case PKT3_INDIRECT_BUFFER_CONST:
        if (nwords == 14) {                   /* COND_INDIRECT_BUFFER */
            /* PFP and MEC ordinal 2: MODE[1:0], FUNCTION[10:8].
             * Branch descriptors carry size and cache policy, no VMID
             * selector or CHAIN. The comparison observes guest memory. */
            uint32_t mode = w[1] & 3u;
            uint32_t func = (w[1] >> 8) & 7u;
            uint64_t val = 0;
            unsigned branch;

            if ((mode != 1 && mode != 2) || func == 7) {
                return q_fault(cp, q, "invalid COND_INDIRECT_BUFFER control");
            }
            if (!prospero_gpu_cp_settle(cp)) {
                return CP_FAULT;
            }
            if (!cp_read_u64(cp, vmid, make_u64(w[2] & ~7u, w[3]), &val)) {
                return q_fault(cp, q, "COND_INDIRECT_BUFFER read fault");
            }
            if (cp_eval_cmp(func, val & make_u64(w[4], w[5]),
                            make_u64(w[6], w[7]))) {
                branch = 8;
            } else if (mode == 2u) {
                branch = 11;
            } else {
                return CP_OK;
            }
            return cp_request_ib(cp, q, vmid,
                                 make_u64(w[branch] & ~3u, w[branch + 1]),
                                 w[branch + 2] & MAX_IB_DWORDS, depth);
        }
        if (nwords != 4) {
            return q_fault(cp, q, "invalid INDIRECT_BUFFER length");
        }
        return cp_request_ib(cp, q, vmid, make_u64(w[1] & ~3u, w[2]), w[3],
                             depth);

    case PKT3_EVENT_WRITE_EOP:
        if (nwords < 6) {
            return q_fault(cp, q, "EVENT_WRITE_EOP packet too short");
        }
        return cp_end_of_pipe(cp, q, vmid, w[3] >> 29, (w[3] >> 24) & 7u,
                              make_u64(w[2] & ~3u, w[3] & 0xffffu),
                              make_u64(w[4], w[5]), 0);

    case PKT3_EVENT_WRITE_EOS:
        if (nwords < 5) {
            return q_fault(cp, q, "EVENT_WRITE_EOS packet too short");
        }
        if (!prospero_gpu_cp_settle(cp)) {
            return CP_FAULT;
        }
        if ((w[3] >> 29) == 2u &&
            !prospero_cp_write_u32(cp, vmid,
                                   make_u64(w[2] & ~3u, w[3] & 0xffffu),
                                   w[4])) {
            return q_fault(cp, q, "EVENT_WRITE_EOS fence write fault");
        }
        return CP_OK;

    case PKT3_GFX_PIPE_LOCK:
        if (q->is_mec) {
            return q_fault(cp, q, "pipe lock on a compute queue");
        }
        if (w[1] & 1u) {
            if (cp->gfx_lock && cp->gfx_lock != q) {
                return CP_WAIT;
            }
            cp->gfx_lock = q;
        } else if (cp->gfx_lock == q) {
            cp->gfx_lock = NULL;
            cp_arm_timer(cp, 0);            /* run the queues held back */
        }
        qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: gfx%u.%u.%u pipe %s "
                      "(0x%x)\n", q->me, q->pipe, q->queue,
                      (w[1] & 1u) ? "lock" : "unlock", w[1]);
        return CP_OK;

    case PKT3_RELEASE_MEM:
        if (nwords < 7) {
            return q_fault(cp, q, "RELEASE_MEM packet too short");
        }
        return cp_end_of_pipe(cp, q, vmid, w[2] >> 29, (w[2] >> 24) & 7u,
                              make_u64(w[3] & ~3u, w[4]),
                              make_u64(w[5], w[6]),
                              nwords >= 8 ? w[7] : 0);

    default: {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "unsupported PM4 op 0x%02x (hdr=0x%08x n=%u w1=0x%08x w2=0x%08x)",
                 op, hdr, nwords, nwords > 1 ? w[1] : 0u, nwords > 2 ? w[2] : 0u);
        return q_fault(cp, q, msg);
    }
    }
}

/* ------------------------------------------------------------ stream walker */

/*
 * Execute at most CP_BUDGET_PKTS packets from the queue's ring and IB stack.
 * *ring_rp is advanced only past completed ring packets. Returns CP_OK when
 * drained or out of budget, CP_WAIT or CP_FAULT otherwise.
 */
static int cp_walk(ProsperoGpuCp *cp, CpQueue *q, uint8_t ring_vmid,
                   uint64_t ring_base, uint32_t ring_dwords,
                   uint32_t *ring_rp, uint32_t wptr, unsigned *executed)
{
    uint32_t mask = ring_dwords - 1u;
    uint32_t *w = cp->packet_words;
    unsigned budget;

    for (budget = 0; budget < CP_BUDGET_PKTS; budget++) {
        CpIb *ib = NULL;
        uint64_t base;
        uint32_t pos, avail, hdr = 0, ptype, count, nwords, i, advance;
        uint32_t prefetched;
        uint8_t vmid;
        unsigned depth;
        int rc;

        if (q->drop_pending) {
            return CP_OK;
        }
        while (q->ib_depth && q->ib[q->ib_depth - 1u].rp >=
                              q->ib[q->ib_depth - 1u].size) {
            q->ib_depth--;
        }
        depth = q->ib_depth;
        if (depth) {
            ib = &q->ib[depth - 1u];
            base = ib->base;
            pos = ib->rp;
            vmid = ib->vmid;
            avail = ib->size - ib->rp;
        } else {
            if (*ring_rp == wptr) {
                return CP_OK;
            }
            base = ring_base;
            pos = *ring_rp;
            vmid = ring_vmid;
            avail = (wptr - *ring_rp) & mask;
        }
        /*
         * perf-max: fetch the header together with as many following dwords
         * as share its guest page (and precede the ring wrap) in one bulk
         * read. The old code did one full GPUVM walk (3-4 guest reads) per
         * dword. The window never leaves the header's page, so it faults
         * exactly when the header fetch would.
         */
        prefetched = 0;
        {
            uint64_t a0 = base + (uint64_t)(ib ? pos : pos & mask) * 4u;
            uint32_t win = MIN(avail, (uint32_t)((4096u - (a0 & 4095u)) / 4u));

            if (!ib) {
                win = MIN(win, ring_dwords - (pos & mask));
            }
            win = MAX(1u, MIN(win, CP_PM4_MAX_WORDS));
            if (prospero_cp_mem_rw(cp, vmid, a0, w, win * 4u, false)) {
                prefetched = win;
                hdr = le32_to_cpu(w[0]);
            }
        }
        if (!prefetched &&
            !prospero_cp_read_u32(cp, vmid,
                                  base + (uint64_t)(ib ? pos : pos & mask) * 4u,
                                  &hdr)) {
            cp_explain_fetch(cp, q, depth, vmid,
                             base + (uint64_t)(ib ? pos : pos & mask) * 4u,
                             pos, avail);
            return q_fault(cp, q, "ring/IB header fetch DMA fault");
        }
        ptype = hdr >> 30;
        if (ptype == 2u) {
            nwords = 1u;
        } else if (ptype == 3u) {
            count = (hdr >> 16) & 0x3fffu;
            /* A type-3 NOP with COUNT=0x3fff is the one-dword filler. */
            nwords = (count == 0x3fffu && ((hdr >> 8) & 0xffu) == PKT3_NOP)
                     ? 1u : count + 2u;
        } else {
            return q_fault(cp, q, "unsupported non-Type2/Type3 PM4 packet");
        }
        if (nwords > avail) {
            return q_fault(cp, q, "truncated PM4 packet");
        }
        w[0] = hdr;
        for (i = 1; i < MIN(nwords, prefetched); i++) {
            w[i] = le32_to_cpu(w[i]);
        }
        /* Rest of the payload: contiguous runs up to the ring wrap. */
        while (i < nwords) {
            uint32_t wi = ib ? pos + i : (pos + i) & mask;
            uint32_t run = nwords - i;

            if (!ib) {
                run = MIN(run, ring_dwords - wi);
            }
            if (!prospero_cp_mem_rw(cp, vmid, base + (uint64_t)wi * 4u,
                                    &w[i], run * 4u, false)) {
                return q_fault(cp, q, "PM4 payload fetch DMA fault");
            }
            for (; run; run--, i++) {
                w[i] = le32_to_cpu(w[i]);
            }
        }

        q->ib_request = false;
        q->skip_dwords = 0;
        memset(cp->tlb, 0, sizeof(cp->tlb));
        cp->tlb_active = true;
        cp_tlb_local = true;
        rc = (ptype == 3u && nwords > 1u)
             ? cp_exec_pkt3(cp, q, vmid, w, nwords, depth) : CP_OK;
        cp_tlb_local = false;
        cp->tlb_active = false;
        /* DCN can flush the resident plane while a worker has dropped
         * the BQL. Do not retire a packet after that flush failed. */
        if (q->blocked) {
            rc = CP_FAULT;
        }
        if (unlikely(cp->pm4_left)) {
            cp_trace_packet(cp, q, vmid, depth, base, ib ? ib->size : ring_dwords,
                            pos, w, nwords, rc);
        }
        if (rc != CP_OK) {
            return rc;
        }
        cp->packets++;
        (*executed)++;

        advance = nwords + q->skip_dwords;
        if (ib) {
            ib->rp += MIN(advance, ib->size - ib->rp);
        } else {
            *ring_rp = (*ring_rp + advance) & mask;
        }
        if (q->ib_request) {
            if (q->ib_chain && q->ib_depth) {
                q->ib[q->ib_depth - 1u] = q->ib_next;
            } else {
                q->ib[q->ib_depth++] = q->ib_next;
            }
            cp_trace_nested(cp, q, "selected", 0, 0);
            q->ib_request = false;
        }
    }
    return CP_OK;
}

static bool cp_any_busy(ProsperoGpuCp *cp)
{
    unsigned n;
    CpQueue *q;

    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        if (q->waiting || q->running || q->ib_depth) {
            return true;
        }
    }
    return false;
}

/* PROSPERO_CP_POLL_MAX_US: longest pause between looks at a waited-for value. */
static int64_t cp_poll_max_ns(void)
{
    static int64_t max;

    if (!max) {
        const char *e = getenv("PROSPERO_CP_POLL_MAX_US");
        int64_t us = e ? strtoll(e, NULL, 0) : 0;

        max = us > 0 ? MAX(us * 1000, CP_POLL_MIN_NS) : CP_POLL_MAX_NS;
    }
    return max;
}

static void cp_arm_timer(ProsperoGpuCp *cp, int64_t delay_ns)
{
    int64_t when = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_ns;

    if (!timer_pending(cp->poll_timer) ||
        timer_expire_time_ns(cp->poll_timer) > when) {
        timer_mod(cp->poll_timer, when);
    }
}

static void cp_reset_pipeline(CpQueue *q)
{
    q->last_err[0] = 0;
    memset(&q->st, 0, sizeof(q->st));
    prospero_cp_state_defaults(&q->st);
}

static void cp_run_queue(ProsperoGpuCp *cp, CpQueue *q)
{
    uint64_t base, rep;
    uint32_t cntl, qsz, ring_dwords, rp, wp;
    uint8_t vmid;
    unsigned executed = 0, n;
    CpQueue *other;
    int rc;

    if (q->blocked || q->running) {
        return;
    }
    if (!q->is_mec && cp->gfx_lock && cp->gfx_lock != q) {
        return;                             /* released by PKT3_GFX_PIPE_LOCK */
    }
    if (!(q_reg(q, q->is_mec ? REG_CP_HQD_ACTIVE
                             : REG_CP_GFX_HQD_ACTIVE) & 1u)) {
        return;
    }
    if (q->is_mec) {
        base = reg_pair(q->regs, REG_CP_HQD_PQ_BASE - MEC_HQD_FIRST) << 8;
        cntl = q_reg(q, REG_CP_HQD_PQ_CONTROL);
        vmid = q_reg(q, REG_CP_HQD_VMID) & 0xfu;
    } else {
        base = reg_pair(q->regs, REG_CP_GFX_HQD_BASE - GFX_HQD_FIRST) << 8;
        cntl = q_reg(q, REG_CP_GFX_HQD_CNTL);
        vmid = q_reg(q, REG_CP_GFX_HQD_VMID) & 0xfu;
    }
    qsz = cntl & 0x3fu;
    if (qsz > (q->is_mec ? 20u : 27u)) {
        q_note_err(cp, q, "unsupported ring size");
        return;
    }
    ring_dwords = 2u << qsz;
    rp = q_reg(q, q->is_mec ? REG_CP_HQD_PQ_RPTR
                            : REG_CP_GFX_HQD_CSMD_RPTR) & (ring_dwords - 1u);
    wp = q_reg(q, q->is_mec ? REG_CP_HQD_PQ_WPTR_LO
                            : REG_CP_GFX_HQD_WPTR) & (ring_dwords - 1u);
    if (rp == wp && !q->ib_depth) {
        return;
    }

    cp->checkpoint_prepared = false;
    q->running = true;
    cp->eng->r[REG_GRBM_STATUS] |= BIT(31) | BIT(29);
    if (!q->waiting) {
        PROSPERO_TL("run", cp_tl_queue(q), wp);
    }
    rc = cp_walk(cp, q, vmid, base, ring_dwords, &rp, wp, &executed);
    if (executed || !q->waiting) {
        PROSPERO_TL(rc == CP_WAIT ? "wait" : "stop", cp_tl_queue(q), executed);
    }
    /* The CPU and other engines may look at memory from here on. */
    if (!cp_settle_for_cpu(cp, __func__, __LINE__)) {
        rc = CP_FAULT;
    }
    q->running = false;
    if (q->drop_pending) {
        /* A newer queue configuration owns the cursor and readback address. */
        q->drop_pending = false;
        q_drop_stream_state(q);
        if (q->reset_pending) {
            q->reset_pending = false;
            cp_reset_pipeline(q);
        }
        goto notify_progress;
    }

    if (q->is_mec) {
        q_set_reg(cp, q, REG_CP_HQD_PQ_RPTR, rp);
        rep = reg_pair(q->regs, REG_CP_HQD_PQ_RPTR_REP_LO - MEC_HQD_FIRST);
    } else {
        q_set_reg(cp, q, REG_CP_GFX_HQD_CSMD_RPTR, rp);
        q_set_reg(cp, q, REG_CP_GFX_HQD_RPTR, rp);
        rep = reg_pair(q->regs, REG_CP_GFX_HQD_RPTR_ADDR - GFX_HQD_FIRST);
    }
    if (!(cntl & BIT(27)) && rep) {
        prospero_cp_write_u32(cp, vmid, rep, rp);
    }

    if (rc == CP_WAIT) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        /* Hardware waits indefinitely: back off, never fabricate completion. */
        if (!q->waiting || executed) {
            q->wait_since = now;
            q->wait_interval = CP_POLL_MIN_NS;
            q->wait_logged = false;
        } else {
            q->wait_interval = MIN(q->wait_interval * 2, cp_poll_max_ns());
        }
        q->waiting = true;
        if (!q->wait_logged && now - q->wait_since > CP_STALL_LOG_NS) {
            q->wait_logged = true;
            qemu_log_mask(LOG_UNIMP,
                          "prospero-gpu-cp: %s%u.%u.%u still waiting (ib=%u)\n",
                          q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                          q->ib_depth);
        }
        cp_arm_timer(cp, q->wait_interval);
    } else {
        q->waiting = false;
        if (rc == CP_OK && (rp != wp || q->ib_depth)) {
            cp_arm_timer(cp, 0);             /* slice exhausted: resume */
        }
    }
notify_progress:
    if (executed) {
        /* Progress may satisfy another queue's semaphore or fence wait. */
        for (n = 0; (other = cp_queue_by_index(cp, n)) != NULL; n++) {
            if (other != q && other->waiting) {
                other->wait_interval = CP_POLL_MIN_NS;
                cp_arm_timer(cp, 0);
                break;
            }
        }
    }
    if (!cp_any_busy(cp)) {
        cp->eng->r[REG_GRBM_STATUS] &= ~(BIT(31) | BIT(29));
    }
}

static void cp_run_all(ProsperoGpuCp *cp)
{
    unsigned n;
    CpQueue *q;

    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        cp_run_queue(cp, q);
    }
}

static void *cp_thread_fn(void *opaque)
{
    ProsperoGpuCp *cp = opaque;

    rcu_register_thread();
    cp_gpu_thread = true;
    for (;;) {
        qemu_event_reset(&cp->kick);
        bql_lock();
        if (cp->kick_pending && !cp->checkpoint_frozen &&
            !runstate_check(RUN_STATE_INMIGRATE) &&
            !runstate_check(RUN_STATE_POSTMIGRATE)) {
            cp->kick_pending = false;
            cp->worker_active = true;
            cp_run_all(cp);
            cp->worker_active = false;
        }
        bql_unlock();
        qemu_event_wait(&cp->kick);
    }
    return NULL;
}

/* Run queues now, or hand them to the GPU thread. */
static void cp_kick(ProsperoGpuCp *cp, CpQueue *q)
{
    if (cp->threaded) {
        cp->kick_pending = true;
        if (!cp->checkpoint_frozen) {
            qemu_event_set(&cp->kick);
        }
    } else if (q) {
        cp_run_queue(cp, q);
    } else {
        cp_run_all(cp);
    }
}

static void cp_poll_tick(void *opaque)
{
    ProsperoGpuCp *cp = opaque;

    cp_kick(cp, NULL);
}

static void cp_deactivate(ProsperoGpuCp *cp, CpQueue *q)
{
    q_request_drop(q);
    if (cp->gfx_lock == q) {
        cp->gfx_lock = NULL;
        cp_arm_timer(cp, 0);
    }
    q_set_reg(cp, q, q->is_mec ? REG_CP_HQD_ACTIVE : REG_CP_GFX_HQD_ACTIVE, 0);
    if (!cp_any_busy(cp)) {
        cp->eng->r[REG_GRBM_STATUS] &= ~(BIT(31) | BIT(29));
    }
}

void prospero_gpu_cp_write(ProsperoGpuCp *cp, uint32_t off, uint32_t old)
{
    uint32_t idx = off >> 2;
    uint32_t val = cp->eng->r[idx];
    CpQueue *q;

    if (idx == REG_SRBM_GFX_CNTL) {
        cp_sync_aperture_to_regs(cp);
        return;
    }
    if (idx == REG_CP_ME_CNTL) {
        if ((old & 0xe0000000u) == 0xe0000000u &&
            (val & 0xe0000000u) != 0xe0000000u) {
            cp_kick(cp, NULL);
        }
        return;
    }
    if (idx >= GFX_HQD_FIRST && idx <= GFX_HQD_LAST) {
        q = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
        if (!q || q->is_mec) {
            return;
        }
        cp->configured = true;
        q->regs[idx - GFX_HQD_FIRST] = val;
        if (idx == REG_CP_GFX_HQD_DEQUEUE && (val & 1u)) {
            cp_deactivate(cp, q);
        } else if (idx == REG_CP_GFX_HQD_BASE ||
                   idx == REG_CP_GFX_HQD_BASE_HI ||
                   idx == REG_CP_GFX_HQD_CSMD_RPTR) {
            q_request_drop(q);
        } else if (idx == REG_CP_GFX_HQD_ACTIVE) {
            q_request_drop(q);
            if (val & 1u) {
                cp_kick(cp, q);
            }
        } else if (idx == REG_CP_GFX_HQD_WPTR) {
            cp_kick(cp, q);
        }
        return;
    }
    if (idx >= MEC_HQD_FIRST && idx <= MEC_HQD_LAST) {
        q = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
        if (!q || !q->is_mec) {
            return;
        }
        cp->configured = true;
        q->regs[idx - MEC_HQD_FIRST] = val;
        if (idx == REG_CP_HQD_DEQUEUE_REQUEST && (val & 7u)) {
            cp_deactivate(cp, q);
            q_set_reg(cp, q, REG_CP_HQD_DEQUEUE_REQUEST, 0);
        } else if (idx == REG_CP_HQD_PQ_BASE ||
                   idx == REG_CP_HQD_PQ_BASE_HI ||
                   idx == REG_CP_HQD_PQ_RPTR) {
            q_request_drop(q);
        } else if (idx == REG_CP_HQD_ACTIVE) {
            q_request_drop(q);
            if (val & 1u) {
                cp_kick(cp, q);
            }
        } else if (idx == REG_CP_HQD_PQ_WPTR_LO) {
            cp_kick(cp, q);
        }
    }
}

void prospero_gpu_cp_doorbell(ProsperoGpuCp *cp, uint32_t off,
                              uint64_t value, unsigned size)
{
    unsigned n;
    CpQueue *q;

    if (size != 4 && size != 8) {
        return;
    }
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        uint32_t db = q_reg(q, q->is_mec ? REG_CP_HQD_PQ_DOORBELL_CTRL
                                         : REG_CP_RB_DOORBELL_CONTROL);
        if (!(db & BIT(30)) || (db & 0x0ffffffcu) != off) {
            continue;
        }
        q_set_reg(cp, q, q->is_mec ? REG_CP_HQD_PQ_WPTR_LO
                                   : REG_CP_GFX_HQD_WPTR, (uint32_t)value);
        if (size == 8) {
            q_set_reg(cp, q, q->is_mec ? REG_CP_HQD_PQ_WPTR_HI
                                       : REG_CP_GFX_HQD_WPTR_HI,
                      (uint32_t)(value >> 32));
        }
        PROSPERO_TL("bell", cp_tl_queue(q), value);
        cp_kick(cp, q);
    }
}

char *prospero_gpu_cp_state(ProsperoGpuCp *cp)
{
    unsigned n, waiting = 0, blocked = 0;
    CpQueue *q;
    g_autoptr(GString) vd = g_string_new(NULL);
    g_autoptr(GString) vc = g_string_new(NULL);

    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        waiting += q->waiting;
        blocked += q->blocked;
    }
    for (n = 0; n < 32u; n++) {
        g_string_append_printf(vd, "%s%" PRIu64, n ? "," : "",
                               cp->vmid_draws[n]);
        g_string_append_printf(vc, "%s%" PRIu64, n ? "," : "",
                               cp->vmid_dispatches[n]);
    }
    return g_strdup_printf(
        "{\"backend\":\"%s\",\"packets\":%" PRIu64 ",\"draws\":%" PRIu64
        ",\"dispatches\":%" PRIu64 ",\"dma_ops\":%" PRIu64
        ",\"eop_irqs\":%" PRIu64 ",\"waiting_queues\":%u,"
        "\"blocked_queues\":%u,\"blocker\":\"%s\","
        "\"draw_completed\":%" PRIu64 ",\"draw_skipped\":%" PRIu64
        ",\"draw_failed\":%" PRIu64 ",\"pm4_left\":%u,\"nested_left\":%u,"
        "\"trace_unimp\":%s,\"vmid_draws\":[%s],\"vmid_dispatches\":[%s]}",
        prospero_gpu_cp_get_backend(cp),
        cp->packets, cp->draws, cp->dispatches, cp->dma_ops,
        cp->eop_irqs, waiting, blocked, cp->last_blocker,
        cp->draw_completed, cp->draw_skipped, cp->draw_failed,
        cp->pm4_left, cp->nested_trace_left,
        qemu_loglevel_mask(LOG_UNIMP) ? "true" : "false", vd->str, vc->str);
}

static void cp_reset_queue(CpQueue *q)
{
    memset(q->regs, 0, sizeof(q->regs));
    q_drop_stream_state(q);
    /* The GPU thread may be inside a backend call for this queue. It must
     * abandon the old stream, not publish its cursor into the new one. */
    q->drop_pending = q->reset_pending = q->running;
    cp_reset_pipeline(q);
}

void prospero_gpu_cp_reset(ProsperoGpuCp *cp)
{
    unsigned n;
    CpQueue *q;

    timer_del(cp->poll_timer);
    cp->kick_pending = false;
    cp->checkpoint_prepared = false;
    if (!cp->threaded) {
        cp->configured = false;
    }
    if (cp->backend && cp->backend->invalidate) {
        cp_backend_enter(cp);
        if (cp->backend->finish_draws) {
            cp->backend->finish_draws();
        }
        cp->backend->invalidate();
        cp_backend_exit(cp);
    }
    cp->packets = cp->draws = cp->dispatches = cp->dma_ops = cp->eop_irqs = 0;
    cp->draw_completed = cp->draw_skipped = cp->draw_failed = 0;
    memset(cp->vmid_draws, 0, sizeof(cp->vmid_draws));
    memset(cp->vmid_dispatches, 0, sizeof(cp->vmid_dispatches));
    cp->zpass = 0;
    cp->last_blocker[0] = 0;
    cp->gfx_lock = NULL;
    memset(cp->gds, 0, sizeof(cp->gds));
    memset(cp->ce_ram, 0, sizeof(cp->ce_ram));
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        cp_reset_queue(q);
    }
}

bool prospero_gpu_cp_set_backend(ProsperoGpuCp *cp, const char *name)
{
    if (!cp || !name) {
        return false;
    }
    if (!prospero_gpu_cp_flush(cp)) {
        return false;
    }
    cp->checkpoint_prepared = false;
    if (strcmp(name, "sw") == 0 ||
        strcmp(name, prospero_gpu_sw_backend.name) == 0) {
        cp->backend = &prospero_gpu_sw_backend;
        return true;
    }
    if (strcmp(name, "vulkan") == 0 || strcmp(name, "vk") == 0 ||
        strcmp(name, prospero_gpu_vk_backend.name) == 0) {
        if (prospero_gpu_vk_backend.probe && prospero_gpu_vk_backend.probe()) {
            cp->backend = &prospero_gpu_vk_backend;
            return true;
        }
        return false;
    }
    if (strcmp(name, "auto") == 0) {
        if (prospero_gpu_vk_backend.probe && prospero_gpu_vk_backend.probe()) {
            cp->backend = &prospero_gpu_vk_backend;
        } else {
            cp->backend = &prospero_gpu_sw_backend;
        }
        return true;
    }
    return false;
}

const char *prospero_gpu_cp_get_backend(const ProsperoGpuCp *cp)
{
    return (cp && cp->backend) ? cp->backend->name : "none";
}

static const char *const prof_names[PROSPERO_PROF_N] = {
    "draw", "cs", "flush", "sw-draw", "sw-cs", "rt-writeback", "scanout",
    "rt-gpu", "rt-store", "cs-bind", "cs-gpu", "cs-wb",
    "rt-load", "d-bind", "d-gpu", "d-compile", "tex-hash", "tex-upload",
    "rt-hit",
    "rt-view", "cs-compile", "cs-resolve", "cs-release", "lock-wait",
    "bql-wait", "spv-fast", "spv-miss", "rt-skip", "rt-lazy", "rt-fetch",
    "cs-keep", "cs-store", "cs-same",
};
static int64_t prof_ns[PROSPERO_PROF_N];
static uint64_t prof_calls[PROSPERO_PROF_N];
static int64_t prof_last_report;

bool prospero_gpu_prof_on(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = g_getenv("PROSPERO_GPU_PROF");
        on = e && *e && strcmp(e, "0") != 0;
    }
    return on;
}

int64_t prospero_gpu_prof_now(void)
{
    return prospero_gpu_prof_on() ? get_clock_realtime() : 0;
}

/*
 * perf-max: which call site asked for each render-target write-back. A
 * flush records its caller (prospero_gpu_cp_flush is a macro carrying
 * __func__/__LINE__); backends name their own sites. Reported with the
 * bucket line as "wb-by: site=count".
 */
static const char *wb_site_fn = "other";
static int wb_site_line;
static struct {
    const char *fn;
    int line;
    uint64_t n;
} wb_sites[24];

void prospero_gpu_prof_wb_site(const char *fn, int line)
{
    wb_site_fn = fn ? fn : "other";
    wb_site_line = line;
}

void prospero_gpu_prof_wb_note(void)
{
    unsigned i;

    if (!prospero_gpu_prof_on()) {
        return;
    }
    for (i = 0; i < G_N_ELEMENTS(wb_sites); i++) {
        if (!wb_sites[i].fn ||
            (wb_sites[i].line == wb_site_line &&
             !strcmp(wb_sites[i].fn, wb_site_fn))) {
            wb_sites[i].fn = wb_site_fn;
            wb_sites[i].line = wb_site_line;
            wb_sites[i].n++;
            return;
        }
    }
}

void prospero_gpu_prof_add(unsigned bucket, int64_t start_ns)
{
    int64_t now;
    unsigned i;

    if (!prospero_gpu_prof_on() || bucket >= PROSPERO_PROF_N) {
        return;
    }
    now = get_clock_realtime();
    prof_ns[bucket] += now - start_ns;
    prof_calls[bucket]++;
    if (!prof_last_report) {
        prof_last_report = now;
    }
    if (now - prof_last_report >= 2000000000LL) {
        GString *g = g_string_new("prospero-prof:");
        for (i = 0; i < PROSPERO_PROF_N; i++) {
            g_string_append_printf(g, " %s=%" PRIu64 "/%" PRId64 "ms",
                                   prof_names[i], prof_calls[i],
                                   prof_ns[i] / 1000000);
            prof_ns[i] = 0;
            prof_calls[i] = 0;
        }
        g_string_append_printf(g, " window=%" PRId64 "ms",
                               (now - prof_last_report) / 1000000);
        if (wb_sites[0].fn) {
            g_string_append(g, " wb-by:");
            for (i = 0; i < G_N_ELEMENTS(wb_sites) && wb_sites[i].fn; i++) {
                g_string_append_printf(g, " %s:%d=%" PRIu64, wb_sites[i].fn,
                                       wb_sites[i].line, wb_sites[i].n);
            }
            memset(wb_sites, 0, sizeof(wb_sites));
        }
        g_string_append_c(g, '\n');
        qemu_log_mask(LOG_UNIMP, "%s", g->str);
        g_string_free(g, true);
        prof_last_report = now;
    }
}

static bool cp_flush_with(ProsperoGpuCp *cp, bool (*fl)(ProsperoGpuCp *cp),
                          const char *fn, int line)
{
    if (fl) {
        int64_t t = prospero_gpu_prof_now();
        bool ok;

        cp_backend_enter(cp);
        prospero_gpu_prof_wb_site(fn, line);
        ok = fl(cp);
        prospero_gpu_prof_wb_site(NULL, 0);
        cp_backend_exit(cp);
        prospero_gpu_prof_add(PROSPERO_PROF_FLUSH, t);
        if (!ok) {
            /* Queue walks are serialized and flush at the end of each
             * slice. Only the running queue can own a resident target. */
            CpQueue *q;
            for (unsigned i = 0; (q = cp_queue_by_index(cp, i)); i++) {
                if (q->running) {
                    q_note_err(cp, q, "render target write-back failed");
                }
            }
            return false;
        }
    }
    return true;
}

bool prospero_gpu_cp_flush_at(ProsperoGpuCp *cp, const char *fn, int line)
{
    return !cp || !cp->backend ||
           cp_flush_with(cp, cp->backend->flush, fn, line);
}

static bool cp_settle_backend(ProsperoGpuCp *cp)
{
    bool ok = cp->backend->settle(cp);

    cp_fetch_wanted(cp);
    return ok;
}

bool prospero_gpu_cp_settle_at(ProsperoGpuCp *cp, const char *fn, int line)
{
    if (!cp || !cp->backend || !cp->backend->settle) {
        return prospero_gpu_cp_flush_at(cp, fn, line);
    }
    /* Most packets come with nothing rendered since the last one. */
    qatomic_inc(&prospero_gpu_texture_gen);
    if (!qatomic_read(&prospero_gpu_target_resident) &&
        !qatomic_read(&cp_pending.want)) {
        return true;
    }
    return cp_flush_with(cp, cp_settle_backend, fn, line);
}

bool prospero_gpu_cp_scanout_read(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                                  uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                  uint32_t fmt, bool swap_rb,
                                  uint32_t *dst_bgra, int dst_stride)
{
    if (cp && cp->backend && cp->backend->scanout_read) {
        bool ok;

        cp_backend_enter(cp);
        ok = cp->backend->scanout_read(cp, vmid, addr, x0, y0, w, h,
                                       fmt, swap_rb, dst_bgra, dst_stride);
        cp_backend_exit(cp);
        return ok;
    }
    return false;
}

static bool cp_at_packet_boundary(ProsperoGpuCp *cp)
{
    unsigned n;
    CpQueue *q;

    if (cp->worker_active) {
        return false;
    }
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        if (q->running || q->drop_pending) {
            return false;
        }
    }
    return true;
}

static int cp_migration_notify(NotifierWithReturn *notifier,
                               MigrationEvent *event, Error **errp)
{
    ProsperoGpuCp *cp = container_of(notifier, ProsperoGpuCp, migration_notifier);

    if (event->type != MIG_EVENT_SETUP) {
        return 0;
    }
    assert(bql_locked());
    cp->checkpoint_prepared = false;
    if (!cp->configured || (!cp->threaded && !cp->backend->prepare_checkpoint)) {
        return 0;
    }
    if (runstate_is_running() || !cp_at_packet_boundary(cp)) {
        error_setg(errp, "prospero-gpu-cp: checkpoint requires a paused VM "
                   "and an idle worker at a packet boundary");
        return -EBUSY;
    }

    cp->checkpoint_frozen = cp->threaded;
    if (cp->backend->prepare_checkpoint) {
        bool prepared;

        /* Finish guest RAM write-back before the migration RAM scan. */
        cp_backend_enter(cp);
        prepared = cp->backend->prepare_checkpoint(cp, errp);
        cp_backend_exit(cp);
        if (!prepared) {
            return -EIO;
        }
    }
    cp->checkpoint_prepared = true;
    return 0;
}

static int cp_precopy_notify(NotifierWithReturn *notifier, void *opaque,
                             Error **errp)
{
    ProsperoGpuCp *cp = container_of(notifier, ProsperoGpuCp, precopy_notifier);
    PrecopyNotifyData *event = opaque;

    if (event->reason == PRECOPY_NOTIFY_CLEANUP) {
        assert(bql_locked());
        cp->checkpoint_prepared = false;
        if (cp->checkpoint_frozen) {
            cp->checkpoint_frozen = false;
            if (cp->kick_pending && !runstate_check(RUN_STATE_POSTMIGRATE)) {
                qemu_event_set(&cp->kick);
            }
        }
    }
    return 0;
}

ProsperoGpuCp *prospero_gpu_cp_create(ProsperoGpuEngine *eng)
{
    ProsperoGpuCp *cp = g_new0(ProsperoGpuCp, 1);
    const char *env = g_getenv("PROSPERO_GPU_BACKEND");
    unsigned p, qi, m;

    cp->eng = eng;
    if (g_strcmp0(g_getenv("PROSPERO_GPU_TRACE_NESTED_IB"), "1") == 0) {
        cp->nested_trace_left = 8192;
    }
    if (g_strcmp0(g_getenv("PROSPERO_GPU_TRACE_PM4"), "1") == 0) {
        cp->pm4_left = 131072;
        cp->pm4_words_left = 1u << 20;
        cp->draw_trace_left = 8192;
    }
    if (cp->pm4_left || cp->nested_trace_left) {
        qemu_log_mask(LOG_UNIMP, "prospero-cp: trace-enabled pm4=%u nested=%u\n",
                      cp->pm4_left, cp->nested_trace_left);
    }
    if (!prospero_gpu_cp_set_backend(cp, env ? env : "auto")) {
        qemu_log_mask(LOG_UNIMP,
                      "prospero-cp: requested backend '%s' unavailable, "
                      "falling back to %s\n",
                      env ? env : "auto", prospero_gpu_sw_backend.name);
        cp->backend = &prospero_gpu_sw_backend;
    }
    cp->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cp_poll_tick, cp);
    qemu_mutex_init(&cp->backend_lock);
    qemu_spin_init(&cp_pending.lock);
    {
        /* PROSPERO_GPU_THREAD=0 restores in-place execution under the BQL. */
        const char *th = g_getenv("PROSPERO_GPU_THREAD");

        cp->threaded = !(th && strcmp(th, "0") == 0);
        if (getenv("PROSPERO_TIMELINE") && !prospero_tl_file) {
            prospero_tl_file = fopen(getenv("PROSPERO_TIMELINE"), "w");
            if (prospero_tl_file) {
                setvbuf(prospero_tl_file, NULL, _IOFBF, 1 << 16);
            }
        }
    }
    if (cp->threaded) {
        qemu_event_init(&cp->kick, false);
        qemu_thread_create(&cp->thread, "prospero-gpu-cp", cp_thread_fn, cp,
                           QEMU_THREAD_DETACHED);
    }
    for (p = 0; p < GFX_N_PIPES; p++) {
        for (qi = 0; qi < GFX_N_QUEUES; qi++) {
            cp->gfx[p][qi].is_mec = false;
            cp->gfx[p][qi].me = 0;
            cp->gfx[p][qi].pipe = p;
            cp->gfx[p][qi].queue = qi;
            prospero_cp_state_defaults(&cp->gfx[p][qi].st);
        }
    }
    for (m = 0; m < MEC_N_MES; m++) {
        for (p = 0; p < MEC_N_PIPES; p++) {
            for (qi = 0; qi < MEC_N_QUEUES; qi++) {
                CpQueue *q = &cp->mec[m * MEC_N_PIPES + p][qi];

                q->is_mec = true;
                q->me = m + 1;
                q->pipe = p;
                q->queue = qi;
                prospero_cp_state_defaults(&q->st);
            }
        }
    }
    migration_add_notifier(&cp->migration_notifier, cp_migration_notify);
    cp->precopy_notifier.notify = cp_precopy_notify;
    precopy_add_notifier(&cp->precopy_notifier);
    return cp;
}

static const VMStateDescription vmstate_cp_color_target = {
    .name = "prospero-gpu-cp/color-target",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base, CpColorTarget),
        VMSTATE_UINT32(pitch, CpColorTarget),
        VMSTATE_UINT32(slice, CpColorTarget),
        VMSTATE_UINT32(view, CpColorTarget),
        VMSTATE_UINT32(info, CpColorTarget),
        VMSTATE_UINT32(attrib, CpColorTarget),
        VMSTATE_UINT32(attrib2, CpColorTarget),
        VMSTATE_UINT32(attrib3, CpColorTarget),
        VMSTATE_UINT32(dcc_control, CpColorTarget),
        VMSTATE_UINT64(dcc_base, CpColorTarget),
        VMSTATE_UINT64(cmask_base, CpColorTarget),
        VMSTATE_UINT64(fmask_base, CpColorTarget),
        VMSTATE_UINT32(clear_word0, CpColorTarget),
        VMSTATE_UINT32(clear_word1, CpColorTarget),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cp_pipeline = {
    .name = "prospero-gpu-cp/pipeline",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base_addr, CpPipelineState),
        VMSTATE_UINT64(cs_pgm_addr, CpPipelineState),
        VMSTATE_UINT32(cs_rsrc1, CpPipelineState),
        VMSTATE_UINT32(cs_rsrc2, CpPipelineState),
        VMSTATE_UINT32(cs_rsrc3, CpPipelineState),
        VMSTATE_UINT32(cs_tmpring_size, CpPipelineState),
        VMSTATE_UINT32_ARRAY(cs_num_threads, CpPipelineState, 3),
        VMSTATE_UINT32_ARRAY(cs_start, CpPipelineState, 3),
        VMSTATE_UINT32(cs_dispatch_initiator, CpPipelineState),
        VMSTATE_UINT32_ARRAY(cs_user_data, CpPipelineState, CP_CS_USER_DATA),
        VMSTATE_UINT64(ps_pgm_addr, CpPipelineState),
        VMSTATE_UINT64(vs_pgm_addr, CpPipelineState),
        VMSTATE_UINT64(gs_pgm_addr, CpPipelineState),
        VMSTATE_UINT64(es_pgm_addr, CpPipelineState),
        VMSTATE_UINT64(hs_pgm_addr, CpPipelineState),
        VMSTATE_UINT64(ls_pgm_addr, CpPipelineState),
        VMSTATE_UINT32(ps_rsrc1, CpPipelineState),
        VMSTATE_UINT32(ps_rsrc2, CpPipelineState),
        VMSTATE_UINT32(vs_rsrc1, CpPipelineState),
        VMSTATE_UINT32(vs_rsrc2, CpPipelineState),
        VMSTATE_UINT32(gs_rsrc1, CpPipelineState),
        VMSTATE_UINT32(gs_rsrc2, CpPipelineState),
        VMSTATE_UINT32(hs_rsrc1, CpPipelineState),
        VMSTATE_UINT32(hs_rsrc2, CpPipelineState),
        VMSTATE_UINT32_ARRAY(ps_user_data, CpPipelineState, CP_GFX_USER_DATA),
        VMSTATE_UINT32_ARRAY(vs_user_data, CpPipelineState, CP_GFX_USER_DATA),
        VMSTATE_UINT32_ARRAY(gs_user_data, CpPipelineState, CP_GFX_USER_DATA),
        VMSTATE_UINT32_ARRAY(hs_user_data, CpPipelineState, CP_GFX_USER_DATA),
        VMSTATE_STRUCT_ARRAY(cb, CpPipelineState, 8, 1,
                             vmstate_cp_color_target, CpColorTarget),
        VMSTATE_UINT32(cb_target_mask, CpPipelineState),
        VMSTATE_UINT32(cb_shader_mask, CpPipelineState),
        VMSTATE_UINT32(cb_color_control, CpPipelineState),
        VMSTATE_UINT32_ARRAY(cb_blend_control, CpPipelineState, 8),
        VMSTATE_UINT32_ARRAY(cb_blend_color, CpPipelineState, 4),
        VMSTATE_UINT32(db_render_control, CpPipelineState),
        VMSTATE_UINT32(db_count_control, CpPipelineState),
        VMSTATE_UINT32(db_depth_control, CpPipelineState),
        VMSTATE_UINT32(db_stencil_control, CpPipelineState),
        VMSTATE_UINT32(db_stencil_refmask, CpPipelineState),
        VMSTATE_UINT32(db_stencil_refmask_bf, CpPipelineState),
        VMSTATE_UINT32(db_shader_control, CpPipelineState),
        VMSTATE_UINT32(db_z_info, CpPipelineState),
        VMSTATE_UINT32(db_stencil_info, CpPipelineState),
        VMSTATE_UINT64(db_z_read_base, CpPipelineState),
        VMSTATE_UINT64(db_z_write_base, CpPipelineState),
        VMSTATE_UINT64(db_stencil_read_base, CpPipelineState),
        VMSTATE_UINT64(db_stencil_write_base, CpPipelineState),
        VMSTATE_UINT64(db_htile_base, CpPipelineState),
        VMSTATE_UINT32(db_depth_size_xy, CpPipelineState),
        VMSTATE_UINT32(db_depth_clear, CpPipelineState),
        VMSTATE_UINT32(db_stencil_clear, CpPipelineState),
        VMSTATE_UINT32(screen_scissor_tl, CpPipelineState),
        VMSTATE_UINT32(screen_scissor_br, CpPipelineState),
        VMSTATE_UINT32(scissor_tl, CpPipelineState),
        VMSTATE_UINT32(scissor_br, CpPipelineState),
        VMSTATE_UINT32(generic_scissor_tl, CpPipelineState),
        VMSTATE_UINT32(generic_scissor_br, CpPipelineState),
        VMSTATE_UINT32(vport_scissor_tl, CpPipelineState),
        VMSTATE_UINT32(vport_scissor_br, CpPipelineState),
        VMSTATE_UINT32_ARRAY(vport, CpPipelineState, 6),
        VMSTATE_UINT32(pa_su_sc_mode_cntl, CpPipelineState),
        VMSTATE_UINT32(pa_cl_clip_cntl, CpPipelineState),
        VMSTATE_UINT32(pa_cl_vte_cntl, CpPipelineState),
        VMSTATE_UINT32(spi_ps_input_ena, CpPipelineState),
        VMSTATE_UINT32(spi_ps_input_addr, CpPipelineState),
        VMSTATE_UINT32_ARRAY(spi_ps_input_cntl, CpPipelineState, 32),
        VMSTATE_UINT32(spi_ps_in_control, CpPipelineState),
        VMSTATE_UINT32(spi_shader_col_format, CpPipelineState),
        VMSTATE_UINT32(spi_vs_out_config, CpPipelineState),
        VMSTATE_UINT32(vgt_shader_stages_en, CpPipelineState),
        VMSTATE_UINT32(vgt_ls_hs_config, CpPipelineState),
        VMSTATE_UINT32(vgt_tf_param, CpPipelineState),
        VMSTATE_UINT64(vgt_tf_memory_base, CpPipelineState),
        VMSTATE_UINT32(vgt_prim_type, CpPipelineState),
        VMSTATE_UINT32(vgt_index_type, CpPipelineState),
        VMSTATE_UINT64(index_base, CpPipelineState),
        VMSTATE_UINT32(index_buffer_size, CpPipelineState),
        VMSTATE_UINT32(num_instances, CpPipelineState),
        VMSTATE_UINT32(draw_base_vertex, CpPipelineState),
        VMSTATE_UINT32(draw_start_instance, CpPipelineState),
        VMSTATE_UINT64(pred_addr, CpPipelineState),
        VMSTATE_UINT32(pred_ctl, CpPipelineState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cp_ib = {
    .name = "prospero-gpu-cp/ib",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base, CpIb),
        VMSTATE_UINT32(size, CpIb),
        VMSTATE_UINT32(rp, CpIb),
        VMSTATE_UINT8(vmid, CpIb),
        VMSTATE_END_OF_LIST()
    },
};

static int cp_queue_post_load(void *opaque, int version_id)
{
    CpQueue *q = opaque;

    if (q->ib_depth > CP_IB_LEVELS ||
        (q->waiting && (q->wait_interval < CP_POLL_MIN_NS ||
                        q->wait_interval > CP_POLL_MAX_NS))) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < q->ib_depth; i++) {
        const CpIb *ib = &q->ib[i];

        if (!ib->size || ib->size > MAX_IB_DWORDS || ib->rp > ib->size ||
            ib->vmid > 15 || (ib->base & 3u)) {
            return -EINVAL;
        }
    }
    q->last_err[sizeof(q->last_err) - 1] = '\0';
    return 0;
}

static const VMStateDescription vmstate_cp_queue = {
    .name = "prospero-gpu-cp/queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cp_queue_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(blocked, CpQueue),
        VMSTATE_BOOL(waiting, CpQueue),
        VMSTATE_BOOL(wait_logged, CpQueue),
        VMSTATE_UINT32_ARRAY(regs, CpQueue, 0x40),
        VMSTATE_UINT32(ib_depth, CpQueue),
        VMSTATE_STRUCT_ARRAY(ib, CpQueue, CP_IB_LEVELS, 1, vmstate_cp_ib, CpIb),
        VMSTATE_INT64(wait_since, CpQueue),
        VMSTATE_INT64(wait_interval, CpQueue),
        VMSTATE_BUFFER_UNSAFE(last_err, CpQueue, 0, sizeof_field(CpQueue, last_err)),
        VMSTATE_STRUCT(st, CpQueue, 1, vmstate_cp_pipeline, CpPipelineState),
        VMSTATE_END_OF_LIST()
    },
};

static bool cp_pre_save(void *opaque, Error **errp)
{
    ProsperoGpuCp *cp = opaque;
    unsigned n;
    CpQueue *q;

    cp->checkpoint_vulkan = cp->configured && cp->backend->prepare_checkpoint;
    cp->checkpoint_threaded = cp->configured && cp->threaded;
    if (((cp->checkpoint_vulkan || cp->checkpoint_threaded) &&
         !cp->checkpoint_prepared) || !cp_at_packet_boundary(cp)) {
        error_setg(errp, "prospero-gpu-cp: checkpoint requires preparation "
                   "at a paused packet boundary before the RAM scan");
        return false;
    }
    cp->checkpoint_wake = cp->checkpoint_threaded && cp->kick_pending;
    cp->lock_slot = 0;
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        if (cp->gfx_lock == q) {
            cp->lock_slot = n + 1;
        }
    }
    return true;
}

static bool cp_post_load(void *opaque, int version_id, Error **errp)
{
    ProsperoGpuCp *cp = opaque;

    cp->draw_completed = cp->draw_skipped = cp->draw_failed = 0;

    if (cp->lock_slot > GFX_N_PIPES * GFX_N_QUEUES ||
        (!cp->configured && (cp->lock_slot || timer_pending(cp->poll_timer))) ||
        (cp->checkpoint_wake && !cp->checkpoint_threaded) ||
        cp->checkpoint_threaded != (cp->configured && cp->threaded) ||
        cp->checkpoint_vulkan != (cp->configured && cp->backend->prepare_checkpoint)) {
        error_setg(errp, "prospero-gpu-cp: invalid or incompatible checkpoint state");
        return false;
    }
    cp->gfx_lock = cp->lock_slot ? cp_queue_by_index(cp, cp->lock_slot - 1) : NULL;
    if (cp->checkpoint_wake) {
        /* Dispatch the migrated wake after the incoming VM starts. */
        cp_arm_timer(cp, 0);
    }
    cp->last_blocker[sizeof(cp->last_blocker) - 1] = '\0';
    return true;
}

static bool cp_checkpoint_config_needed(void *opaque)
{
    ProsperoGpuCp *cp = opaque;

    return cp->checkpoint_vulkan || cp->checkpoint_threaded;
}

static const VMStateDescription vmstate_cp_checkpoint_config = {
    .name = "prospero-gpu-cp/checkpoint-config",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cp_checkpoint_config_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(checkpoint_vulkan, ProsperoGpuCp),
        VMSTATE_BOOL(checkpoint_threaded, ProsperoGpuCp),
        VMSTATE_BOOL(checkpoint_wake, ProsperoGpuCp),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_prospero_gpu_cp = {
    .name = "prospero-gpu-cp",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = cp_pre_save,
    .post_load_errp = cp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(configured, ProsperoGpuCp),
        VMSTATE_UINT8(lock_slot, ProsperoGpuCp),
        VMSTATE_STRUCT_2DARRAY(gfx, ProsperoGpuCp, GFX_N_PIPES, GFX_N_QUEUES,
                               1, vmstate_cp_queue, CpQueue),
        VMSTATE_STRUCT_2DARRAY(mec, ProsperoGpuCp, MEC_N_MES * MEC_N_PIPES,
                               MEC_N_QUEUES, 1, vmstate_cp_queue, CpQueue),
        VMSTATE_TIMER_PTR(poll_timer, ProsperoGpuCp),
        VMSTATE_BUFFER(gds, ProsperoGpuCp),
        VMSTATE_BUFFER(ce_ram, ProsperoGpuCp),
        VMSTATE_UINT64(zpass, ProsperoGpuCp),
        VMSTATE_UINT64(packets, ProsperoGpuCp),
        VMSTATE_UINT64(draws, ProsperoGpuCp),
        VMSTATE_UINT64(dispatches, ProsperoGpuCp),
        VMSTATE_UINT64(dma_ops, ProsperoGpuCp),
        VMSTATE_UINT64(eop_irqs, ProsperoGpuCp),
        VMSTATE_UINT64_ARRAY(vmid_draws, ProsperoGpuCp, 32),
        VMSTATE_UINT64_ARRAY(vmid_dispatches, ProsperoGpuCp, 32),
        VMSTATE_BUFFER_UNSAFE(last_blocker, ProsperoGpuCp, 0,
                              sizeof_field(ProsperoGpuCp, last_blocker)),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_cp_checkpoint_config,
        NULL
    },
};
