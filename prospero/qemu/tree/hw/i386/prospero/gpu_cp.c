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
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "system/whpx.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "hw/pci/pci_device.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "cpu.h"
#include "hw/i386/prospero.h"
#include "dma.h"
#include "gpu_vm.h"
#include "gpu_capture.h"
#include "gpu_film_rec.h"
#include "gpu_tls.h"
#include "gpu_cp.h"
#include "gpu_backend.h"
#include "gpu_surface.h"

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
/* CWSR (compute wave save/restore) GFX suspend trigger: write-1, self-clears
 * on real silicon once the save completes.  Sits below GFX_HQD_FIRST, so it is
 * not part of the per-queue HQD block.  See prospero_gpu_cp_write(). */
#define REG_CP_GFX_CWSR_SUSPEND     0x30c8u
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
#define PKT3_DRAW_INDEX_MULTI_INST    0x3au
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
#define PKT3_GET_LOD_STATS            0x8eu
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
#define CP_IB_HEADER_FAULT          (-2)

typedef struct CpIb {
    uint64_t base;
    uint32_t size;
    uint32_t rp;
    uint8_t vmid;
} CpIb;

/*
 * The CP fetches a stream ahead of what it executes. Once it signals the end
 * of some work, the packets right behind that signal are already inside it,
 * and the guest may reuse the buffer. Here a queue can pause between the
 * two, so those words are kept from before the signal.
 */
#define CP_AHEAD_WORDS   512u

typedef struct CpAhead {
    uint32_t from, n;           /* words [from, from + n) of the stream */
    uint32_t w[CP_AHEAD_WORDS]; /* as in memory */
} CpAhead;

typedef struct CpQueue {
    bool is_mec;
    bool blocked;
    bool running;
    bool drop_pending;          /* stream reset requested mid-run */
    bool reset_pending;         /* device reset arrived mid-run */
    bool waiting;
    bool wait_logged;
    bool rung;                  /* registers or doorbell written since */
    ProsperoDirtyRound round;   /* what its work has to see */
    uint8_t me, pipe, queue;
    uint32_t regs[0x40]; /* shadow of GFX_HQD_FIRST..LAST or MEC_HQD_FIRST..LAST */
    /* resumable indirect-buffer stack */
    uint32_t ib_depth;
    CpIb ib[CP_IB_LEVELS];
    CpAhead ahead[CP_IB_LEVELS];
    /* A list item runs a preamble and a body, each at IB depth one. */
    CpIb list_body;
    uint64_t list_base;
    uint32_t list_end;
    bool list_active;           /* list_end can be zero at wrap */
    /* set by the packet handler, consumed by the stream walker */
    bool ib_request;
    bool ib_chain;
    CpIb ib_next;
    uint32_t skip_dwords;
    int64_t wait_since;
    int64_t wait_interval;
    uint64_t wait_value;        /* diagnostic sample from the current poll */
    uint64_t wait_pc;
    uint32_t wait_words[8];     /* header and comparison operands */
    uint8_t wait_vmid, wait_n;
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
    bool fair_gfx;              /* host scheduling policy, not guest state */
    int64_t cs_slice;           /* us a compute queue may keep graphics waiting */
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
    /*
     * perf-max: end-of-pipe signals the backend still holds, oldest first,
     * and those given to memory that need the BQL: an interrupt, or a queue
     * to stop. Under signal_lock.
     */
    QemuSpin signal_lock;
    GArray *signals;
    GArray *given;
    bool to_raise;              /* `given` is not empty */
    bool to_stop;               /* one of them has failed */
    bool raise_alone;           /* cp_raise_soon() without the BQL */
    QemuMutex raise_lock;       /* their order; signal_lock, ih_lock behind it */
    unsigned lock_wanted;       /* have the BQL, wait for backend_lock */
    uint32_t ngiven;            /* counts those given; atomic */
    CpQueue *unsettled_queue;   /* left work behind it without a signal */
    int64_t unsettled_since;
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
    uint64_t last_cb0[32]; /* last completed draw target, not a display flip */
    /* BQL-protected diagnostic snapshot across a synchronous backend call. */
    CpQueue *dispatch_queue;
    uint64_t dispatch_pgm;
    uint32_t dispatch_dim[3];
    uint8_t dispatch_vmid;
    int64_t dispatch_start_us;
    unsigned nested_trace_left; /* host diagnostic budget, never guest state */
    unsigned pm4_left, pm4_words_left, draw_trace_left;
    uint64_t draw_completed, draw_skipped, draw_failed; /* since reset/load */
    char last_blocker[160];
};

/* ------------------------------------------------------------------ memory */

#ifdef _WIN64
unsigned prospero_gpu_tls_slot = TLS_OUT_OF_INDEXES;

static void __attribute__((constructor)) gpu_tls_init(void)
{
    prospero_gpu_tls_slot = TlsAlloc();
}

/* The first use in a thread. The few that come here are never freed. */
ProsperoGpuTls *prospero_gpu_tls_slow(void)
{
    ProsperoGpuTls *t = TlsGetValue(prospero_gpu_tls_slot);

    if (!t) {
        t = g_new0(ProsperoGpuTls, 1);
        if (!TlsSetValue(prospero_gpu_tls_slot, t)) {
            error_setg(&error_abort, "no thread-local slot for the GPU model");
        }
    }
    return t;
}
#else
__thread ProsperoGpuTls prospero_gpu_tls_self;
#endif

#define cp_in_backend  (prospero_gpu_tls()->in_backend)
#define cp_gpu_thread  (prospero_gpu_tls()->queues)
#define cp_tlb_local   (prospero_gpu_tls()->tlb_local)
#define cp_pending_off (prospero_gpu_tls()->pending_off)
#define cp_watching    (prospero_gpu_tls()->watching)

/*
 * The GPU thread keeps translations as the hardware does, but not for as
 * long: until the guest invalidates them or gives it new work, or a packet
 * writes to memory that may be a page table. Page tables have entries of 8 KiB
 * and of 64 KiB and 2 MiB, and RE3 has some thousand buffers and textures
 * looked at in a frame. PROSPERO_GPU_TLB=0 turns it off.
 */
typedef struct CpLeaf {
    uint64_t tag, ctx, bus;
    uint32_t gen;
} CpLeaf;

static struct {
    CpLeaf small[4096], mid[8192], big[1024];
    uint32_t gen;               /* of the entries that count, never 0 */
    uint32_t vm_seen;
    bool on;
} cp_leaves;
static uint32_t cp_vm_gen;      /* atomic */

/*
 * 4096-bit (512-byte, L1-resident) bloom filter of physical 4 KiB pages read
 * as GPUVM page tables under the current cp_leaves.gen (GPU thread only).
 * Avoids flushing cp_leaves & ProsperoWatchFast on CP writes to non-PT RAM.
 */
static struct {
    uint64_t bloom[64];
    bool has_any;
    bool cp_wrote;
} cp_pt;

static inline void cp_pt_reset(void)
{
    cp_pt.has_any = false;
    cp_pt.cp_wrote = false;
    memset(cp_pt.bloom, 0, sizeof(cp_pt.bloom));
}

static inline void cp_pt_record(uint64_t address)
{
    uint32_t bit = (uint32_t)((address >> 12) & 4095u);

    cp_pt.bloom[bit >> 6] |= 1ULL << (bit & 63u);
    cp_pt.has_any = true;
}

static inline void cp_pt_note_write(uint64_t pa, unsigned len)
{
    uint64_t pg, end;

    if (!cp_gpu_thread || !cp_pt.has_any || cp_pt.cp_wrote) {
        return;
    }
    if (len >= 4u * MiB) {
        cp_pt.cp_wrote = true;
        return;
    }
    pg = pa >> 12;
    end = (pa + len - 1u) >> 12;
    for (; pg <= end; pg++) {
        uint32_t bit = (uint32_t)(pg & 4095u);

        if (unlikely(cp_pt.bloom[bit >> 6] & (1ULL << (bit & 63u)))) {
            cp_pt.cp_wrote = true;
            return;
        }
    }
}

void prospero_gpu_vm_changed(void)
{
    qatomic_inc(&cp_vm_gen);
}

static void cp_leaves_forget(void)
{
    if (!++cp_leaves.gen) {
        memset(&cp_leaves.small, 0, sizeof(cp_leaves.small));
        memset(&cp_leaves.mid, 0, sizeof(cp_leaves.mid));
        memset(&cp_leaves.big, 0, sizeof(cp_leaves.big));
        cp_leaves.gen = 1;
    }
    cp_pt_reset();
}

static CpLeaf *cp_leaf_place(uint64_t va, uint64_t leaf)
{
    switch (leaf) {
    case 2 * MiB:
        return &cp_leaves.big[(va >> 21) % ARRAY_SIZE(cp_leaves.big)];
    case 64 * KiB:
        return &cp_leaves.mid[(va >> 16) % ARRAY_SIZE(cp_leaves.mid)];
    case 8 * KiB:
        return &cp_leaves.small[(va >> 13) % ARRAY_SIZE(cp_leaves.small)];
    default:
        return NULL;
    }
}

static uint64_t cp_leaf_tag(uint64_t va, uint64_t leaf, uint8_t vmid, bool wr)
{
    return (va & ~(leaf - 1)) | vmid << 1 | wr;
}

static bool cp_leaf_find(uint64_t va, uint8_t vmid, bool wr, uint64_t ctx,
                         uint64_t *bus, uint64_t *avail)
{
    static const uint64_t size[] = { 2 * MiB, 64 * KiB, 8 * KiB };
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(size); i++) {
        const CpLeaf *l = cp_leaf_place(va, size[i]);

        if (l->gen == cp_leaves.gen && l->ctx == ctx &&
            l->tag == cp_leaf_tag(va, size[i], vmid, wr)) {
            *bus = l->bus | (va & (size[i] - 1));
            *avail = size[i] - (va & (size[i] - 1));
            return true;
        }
    }
    return false;
}

/* New work, or a wait has ended: what the guest wrote before counts now. */
static void cp_latch(void)
{
    if (cp_gpu_thread) {
        if (prospero_dirty_ops) {
            prospero_dirty_ops->latch();
        }
        /* Under WHPX, real PS5 OS issues VM_INVALIDATE_ENG* (cp_vm_gen) before
         * reusing/remapping valid PTEs; keep cp_leaves & WatchFast alive across
         * latches unless a CP packet touched a PT page. Non-WHPX (qtest) keeps
         * the conservative forget. */
        if (!whpx_enabled() || cp_pt.cp_wrote) {
            cp_leaves_forget();
        }
    }
}

/* A signal that a queue has found in memory. */
static void cp_signalled(void)
{
    prospero_dirty_signal();
    cp_latch();
}

/* One stream per run. Serialise the timestamp with the record, never with
 * an operation. Do not enter the backend or take the BQL under this lock. */
static GMutex frame_lock;
static FILE *frame_out;
static uint64_t frame_seq;
/* Some 60000 records a second in RE3. */
static char frame_text[256 * KiB];
static size_t frame_used, frame_most;

/* With the lock */
static void frame_write(void)
{
    fwrite(frame_text, 1, frame_used, frame_out);
    fflush(frame_out);
    frame_used = 0;
}

static void frame_exit(void)
{
    g_mutex_lock(&frame_lock);
    frame_write();
    g_mutex_unlock(&frame_lock);
}

static bool frame_enabled(void)
{
    static gsize once;

    if (g_once_init_enter(&once)) {
        const char *path = g_getenv("PROSPERO_GPU_FRAME_TRACE");

        if (path && *path && strcmp(path, "0")) {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY,
                          0600);

            if (fd >= 0) {
                frame_out = fdopen(fd, "wb");
                if (!frame_out) {
                    close(fd);
                }
            }
            if (!frame_out) {
                fprintf(stderr, "Cannot create new GPU frame trace %s\n", path);
            } else {
                /* A test reads the trace while the emulator runs. */
                frame_most = g_getenv("PROSPERO_GPU_FRAME_FLUSH")
                             ? 0 : sizeof(frame_text) - 320;
                setvbuf(frame_out, NULL, _IONBF, 0);
                fputs("gpu-frame-v1\n", frame_out);
                atexit(frame_exit);
            }
        }
        g_once_init_leave(&once, 1);
    }
    return frame_out != NULL;
}

static char *frame_number(char *to, uint64_t v)
{
    char digits[20];
    int n = 0;

    do {
        digits[n++] = '0' + v % 10u;
        v /= 10u;
    } while (v);
    while (n) {
        *to++ = digits[--n];
    }
    *to++ = ' ';
    return to;
}

/* fprintf() took 6% of the thread's time, fwrite() still 3%. */
static void frame_record(char code, uint64_t parent, const char *kind,
                         uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    char *line = frame_text + frame_used, *to = line;   /* 320 bytes at most */
    ProsperoGpuTls *self = prospero_gpu_tls();

    if (!self->frame_lane) {
        self->frame_lane = frame_seq;
    }
    to = frame_number(to, frame_seq);
    to = frame_number(to, (uint64_t)g_get_monotonic_time() * 1000u);
    to = frame_number(to, self->frame_lane);
    *to++ = self->queues ? 'C' : 'H';
    *to++ = ' ';
    *to++ = code;
    *to++ = ' ';
    to = frame_number(to, self->frame_id);
    to = frame_number(to, parent);
    to = frame_number(to, self->frame_owner);
    while (*kind && to < line + 200) {
        *to++ = *kind++;
    }
    *to++ = ' ';
    to = frame_number(to, a);
    to = frame_number(to, b);
    to = frame_number(to, c);
    to = frame_number(to, d);
    to[-1] = '\n';
    frame_used += to - line;
    if (frame_used >= frame_most) {
        frame_write();
    }
}

uint64_t gpu_frame_owner(void)
{
    return prospero_gpu_tls()->frame_owner;
}

bool gpu_frame_tracing(void)
{
    return frame_enabled();
}

GpuFrameSpan gpu_frame_begin(const char *kind, uint64_t owner, uint64_t a,
                             uint64_t b, uint64_t c, uint64_t d)
{
    ProsperoGpuTls *self = prospero_gpu_tls();
    GpuFrameSpan span = { 0 };

    if (frame_enabled()) {
        g_mutex_lock(&frame_lock);
        span.parent = self->frame_id;
        span.previous = self->frame_owner;
        self->frame_id = span.id = ++frame_seq;
        self->frame_owner = owner == GPU_FRAME_SELF ? self->frame_id : owner;
        frame_record('B', span.parent, kind, a, b, c, d);
        g_mutex_unlock(&frame_lock);
    }
    return span;
}

void gpu_frame_end(GpuFrameSpan *span)
{
    if (span->id) {
        ProsperoGpuTls *self = prospero_gpu_tls();

        g_mutex_lock(&frame_lock);
        ++frame_seq;
        frame_record('E', span->parent, "-", 0, 0, 0, 0);
        self->frame_id = span->parent;
        self->frame_owner = span->previous;
        span->id = 0;           /* allow early close before scope cleanup */
        g_mutex_unlock(&frame_lock);
    }
}

void gpu_frame_mark(const char *kind, uint64_t a, uint64_t b, uint64_t c,
                    uint64_t d)
{
    if (frame_enabled()) {
        g_mutex_lock(&frame_lock);
        ++frame_seq;
        frame_record('M', 0, kind, a, b, c, d);
        if (!strcmp(kind, "vm1-cb0-4k-f58")) {
            frame_write();
        }
        g_mutex_unlock(&frame_lock);
    }
}

/* Unique per queue walk, including retries. Not a guest flip sequence. */
static unsigned frame_queue(const CpQueue *q)
{
    return ((unsigned)q->is_mec << 24) | (q->me << 16) |
           (q->pipe << 8) | q->queue;
}

/*
 * Backend calls run with the BQL released when made from the GPU thread.
 * They touch only backend state, the snapshot of pipeline state and guest
 * RAM, never device registers, IRQs or timers.
 */
/*
 * The guest gives the GPU 50 ms to become idle and resets it after that. The
 * host driver can take seconds to compile a large shader for the first time.
 * Once that takes longer than PROSPERO_GPU_STALL_MS (default 20, 0: off), the
 * guest and its clocks are held until it is done. Only then: work that is slow
 * every time would leave the guest no time to run (run 311).
 */
static struct {
    QemuMutex lock;
    int64_t since;              /* start of the build in us, 0: none */
    int64_t limit;              /* us */
    int64_t frozen;             /* when, 0: not */
} cp_stall;

static void *cp_stall_fn(void *opaque)
{
    for (;;) {
        int64_t since;

        g_usleep(2000);
        since = qatomic_read(&cp_stall.since);
        if (!since || g_get_monotonic_time() - since < cp_stall.limit) {
            continue;
        }
        qemu_mutex_lock(&cp_stall.lock);
        if (qatomic_read(&cp_stall.since) == since && !cp_stall.frozen &&
            x86_accel_freeze(true)) {
            cp_stall.frozen = g_get_monotonic_time();
        }
        qemu_mutex_unlock(&cp_stall.lock);
    }
    return NULL;
}

static void cp_stall_init(void)
{
    const char *e = getenv("PROSPERO_GPU_STALL_MS");
    int64_t ms = e ? atoll(e) : 20;
    QemuThread th;

    if (cp_stall.limit || ms <= 0 || !x86_accel_freeze) {
        return;
    }
    cp_stall.limit = ms * 1000;
    qemu_mutex_init(&cp_stall.lock);
    qemu_thread_create(&th, "prospero-stall", cp_stall_fn, NULL,
                       QEMU_THREAD_DETACHED);
}

void prospero_gpu_stall_begin(void)
{
    if (cp_stall.limit && cp_gpu_thread) {
        qatomic_set(&cp_stall.since, g_get_monotonic_time());
    }
}

void prospero_gpu_stall_end(void)
{
    int64_t since = cp_stall.since, held = 0;

    if (!cp_stall.limit || !cp_gpu_thread) {
        return;
    }
    qemu_mutex_lock(&cp_stall.lock);
    qatomic_set(&cp_stall.since, 0);
    if (cp_stall.frozen) {
        x86_accel_freeze(false);
        held = g_get_monotonic_time() - cp_stall.frozen;
        cp_stall.frozen = 0;
    }
    qemu_mutex_unlock(&cp_stall.lock);
    if (held) {
        qemu_log("prospero-gpu: guest held for %" PRId64 " ms of a %" PRId64
                 " ms pipeline build\n", held / 1000,
                 (g_get_monotonic_time() - since) / 1000);
    }
}

typedef struct CpGiven {
    ProsperoGpuSignal sig;
    bool failed;
} CpGiven;

static void cp_raise_given(ProsperoGpuCp *cp);

static __thread bool cp_walk_unlocked;
static __thread int cp_backend_depth;

static bool cp_walk_bql_lock(ProsperoGpuCp *cp)
{
    if (!cp_walk_unlocked) {
        return false;
    }
    cp_walk_unlocked = false;
    cp_in_backend = false;
    qemu_mutex_unlock(&cp->backend_lock);
    bql_lock();
    cp_raise_given(cp);
    return true;
}

static void cp_walk_bql_unlock(ProsperoGpuCp *cp, bool was_unlocked)
{
    if (!was_unlocked) {
        return;
    }
    bql_unlock();
    qemu_mutex_lock(&cp->backend_lock);
    cp_in_backend = true;
    cp_walk_unlocked = true;
}

static void cp_backend_enter(ProsperoGpuCp *cp)
{
    if (cp_walk_unlocked) {
        cp_backend_depth++;
        return;
    }
    if (cp->threaded && cp_gpu_thread) {
        bql_unlock();
    }
    {
        int64_t t = prospero_gpu_prof_now();
        GPU_FRAME_SCOPE(backend_wait, "backend-lock");
        qemu_mutex_lock(&cp->backend_lock);
        gpu_frame_end(&backend_wait);
        prospero_gpu_prof_add(PROSPERO_PROF_LOCK_WAIT, t);
    }
    cp_in_backend = true;
}

static void cp_backend_exit(ProsperoGpuCp *cp)
{
    if (cp_walk_unlocked) {
        cp_backend_depth--;
        return;
    }
    cp_in_backend = false;
    qemu_mutex_unlock(&cp->backend_lock);
    if (cp->threaded && cp_gpu_thread) {
        int64_t t = prospero_gpu_prof_now();
        GPU_FRAME_SCOPE(bql_wait, "bql-lock");
        bql_lock();
        gpu_frame_end(&bql_wait);
        prospero_gpu_prof_add(PROSPERO_PROF_BQL_WAIT, t);
    }
    cp_raise_given(cp);
}

static uint64_t reg_pair(const uint32_t *r, uint32_t lo)
{
    return (uint64_t)r[lo] | ((uint64_t)r[lo + 1] << 32);
}

static uint64_t make_u64(uint32_t lo, uint32_t hi)
{
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

static bool cp_ram_find(ProsperoGpuTls *self, uint64_t pa);
static unsigned cp_ram_map;

/* As prospero_gpuvm_entry(); the GPU thread knows where RAM is. */
static bool cp_gpuvm_entry(uint64_t address, uint64_t *entry)
{
    ProsperoGpuTls *self = prospero_gpu_tls();
    typeof(self->ram[0]) *r = &self->ram[(address >> 30) & 3u];

    if (self->queues && address <= (1ULL << 48) - 8 && !(address & 7u)) {
        cp_pt_record(address);
    }
    if (!self->queues || address > (1ULL << 48) - 8 || (address & 7u) ||
        (unlikely(r->map != qatomic_read(&cp_ram_map) || address < r->lo ||
                  address >= r->hi) && !cp_ram_find(self, address)) ||
        r->hi - address < 8u) {
        return prospero_gpuvm_entry(address, entry);
    }
    prospero_ram_use(r->host + (address - r->lo), 8, false);
    *entry = le64_to_cpu(qatomic_read((const uint64_t *)
                                      (r->host + (address - r->lo))));
    return *entry & 1u;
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
    uint64_t root, start, end, leaf = 4096, ctx = 0;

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
    if (cp_gpu_thread && cp_leaves.on) {
        ctx = reg_pair(r, REG_GCVM_CTX_BASE(vmid)) ^
              reg_pair(r, REG_GCVM_CTX_START(vmid)) * 0x9e3779b97f4a7c15ULL ^
              reg_pair(r, REG_GCVM_CTX_END(vmid)) * 0xc2b2ae3d27d4eb4fULL ^
              (uint64_t)cntl << 32;
        if (cp_leaf_find(va, vmid, wr, ctx, bus, avail)) {
            return true;
        }
    } else if (cp->tlb_active && cp_tlb_local) {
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
        !prospero_gpuvm_lookup_leaf_by(cp_gpuvm_entry, root, va, wr, bus,
                                       &leaf)) {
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
    if (cp_gpu_thread && cp_leaves.on) {
        CpLeaf *l = cp_leaf_place(va, leaf);

        if (l) {
            *l = (CpLeaf) {
                .tag = cp_leaf_tag(va, leaf, vmid, wr),
                .ctx = ctx,
                .bus = *bus & ~(leaf - 1),
                .gen = cp_leaves.gen,
            };
        }
    } else if (cp->tlb_active && cp_tlb_local) {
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

/* A whole target or texture, 4K pages by the thousand: with several threads. */
#define CP_COPY_UNIT (256u * KiB)

typedef struct CpCopy {
    uint8_t *to;
    const uint8_t *from;
    size_t bytes;
} CpCopy;

static void cp_copy_units(void *opaque, uint32_t from, uint32_t to)
{
    const CpCopy *c = opaque;
    size_t at = (size_t)from * CP_COPY_UNIT;

    memcpy(c->to + at, c->from + at,
           MIN(c->bytes, (size_t)to * CP_COPY_UNIT) - at);
}

void prospero_cp_copy(void *to, const void *from, size_t bytes)
{
    CpCopy c = { .to = to, .from = from, .bytes = bytes };

    if (bytes < 1u * MiB) {
        memcpy(to, from, bytes);
        return;
    }
    prospero_surf_parallel(DIV_ROUND_UP(bytes, CP_COPY_UNIT), bytes,
                           cp_copy_units, &c);
}

/* Counts the changes of the memory map; see ProsperoGpuTls. */
static unsigned cp_ram_map = 1;         /* atomic */

static void cp_ram_commit(MemoryListener *listener)
{
    qatomic_inc(&cp_ram_map);
}

static MemoryListener cp_ram_listener = {
    .name = "prospero-gpu-ram",
    .commit = cp_ram_commit,
};

/*
 * All plain RAM there is, in order of address, for the GPU thread: it goes
 * from one part to another thousands of times a frame.
 */
typedef struct CpRam {
    uint64_t lo, hi;
    const uint8_t *host;
} CpRam;

static struct {
    CpRam *part;
    unsigned n, room;
    unsigned map;
} cp_ram_all;

static bool cp_ram_part(Int128 start, Int128 len, const MemoryRegion *mr,
                        hwaddr at, void *opaque)
{
    MemoryRegion *ram = (MemoryRegion *)mr;
    CpRam p, *last;

    if (!memory_region_is_ram(ram) || memory_region_is_ram_device(ram) ||
        int128_getlo(int128_rshift(int128_add(start, len), 64)) ||
        !int128_nz(len)) {
        return false;
    }
    p.lo = int128_get64(start);
    p.hi = p.lo + int128_get64(len);
    p.host = (const uint8_t *)memory_region_get_ram_ptr(ram) + at;
    last = cp_ram_all.n ? &cp_ram_all.part[cp_ram_all.n - 1u] : NULL;
    if (last && last->hi == p.lo && last->host + (last->hi - last->lo) ==
        p.host) {
        last->hi = p.hi;
        return false;
    }
    if (cp_ram_all.n == cp_ram_all.room) {
        cp_ram_all.room = MAX(64u, cp_ram_all.room * 2u);
        cp_ram_all.part = g_renew(CpRam, cp_ram_all.part, cp_ram_all.room);
    }
    cp_ram_all.part[cp_ram_all.n++] = p;
    return false;
}

/* The GPU thread only: it alone has self->queues. */
static bool cp_ram_find(ProsperoGpuTls *self, uint64_t pa)
{
    unsigned map = qatomic_read(&cp_ram_map), lo = 0, hi;

    if (unlikely(cp_ram_all.map != map)) {
        smp_mb();
        RCU_READ_LOCK_GUARD();
        cp_ram_all.n = 0;
        flatview_for_each_range(address_space_to_flatview(
                                    &address_space_memory), cp_ram_part, NULL);
        cp_ram_all.map = map;
    }
    hi = cp_ram_all.n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2u;

        if (cp_ram_all.part[mid].hi <= pa) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < cp_ram_all.n && cp_ram_all.part[lo].lo <= pa) {
        typeof(self->ram[0]) *r = &self->ram[(pa >> 30) & 3u];

        r->lo = cp_ram_all.part[lo].lo;
        r->hi = cp_ram_all.part[lo].hi;
        r->host = cp_ram_all.part[lo].host;
        r->map = map;
        return true;
    }
    return false;
}

static inline bool cp_ram_read(ProsperoGpuTls *self, uint64_t pa, void *buf,
                               unsigned len)
{
    typeof(self->ram[0]) *r = &self->ram[(pa >> 30) & 3u];

    if (unlikely(r->map != qatomic_read(&cp_ram_map) || pa < r->lo ||
                 pa >= r->hi) && !cp_ram_find(self, pa)) {
        return false;
    }
    if (len > r->hi - pa) {
        return false;
    }
    prospero_ram_use(r->host + (pa - r->lo), len, false);
    if (len == 4u) {
        *(uint32_t *)buf = qatomic_read((const uint32_t *)
                                        (r->host + (pa - r->lo)));
    } else {
        memcpy(buf, r->host + (pa - r->lo), len);
    }
    return true;
}

static bool cp_phys_ram_rw(uint64_t pa, void *buf, unsigned len, bool wr)
{
    ProsperoGpuTls *self = prospero_gpu_tls();
    hwaddr translated, rem = len;
    MemoryRegion *mr;
    MemTxResult res;

    if (pa > MAX_ADDRESS || len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    if (!wr && len < 2u * MiB && self->queues && !(pa & 3u) &&
        !((uintptr_t)buf & 3u) && cp_ram_read(self, pa, buf, len)) {
        return true;
    }
    if (wr) {
        cp_pt_note_write(pa, len);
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
        if (!wr && rem >= 2u * MiB) {
            CpCopy c = {
                .to = buf,
                .from = (uint8_t *)memory_region_get_ram_ptr(mr) + translated,
                .bytes = rem,
            };

            prospero_ram_use(c.from, rem, false);
            prospero_surf_parallel(DIV_ROUND_UP(rem, CP_COPY_UNIT), rem,
                                   cp_copy_units, &c);
            res = MEMTX_OK;
        } else {
            res = wr
                ? address_space_write(&address_space_memory, pa,
                                      MEMTXATTRS_UNSPECIFIED, buf, rem)
                : address_space_read(&address_space_memory, pa,
                                     MEMTXATTRS_UNSPECIFIED, buf, rem);
        }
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
uint32_t prospero_gpu_signals_pending;
uint32_t prospero_gpu_texture_gen;

#define PENDING_PIECES     65536u
#define PENDING_PIECE_BITS 18

static struct {
    QemuSpin lock;
    int n;
    ProsperoPhysRun run[PROSPERO_PENDING_MAX];
    /* Where any of them is, in pieces of memory: most questions end here. */
    unsigned long filter[BITS_TO_LONGS(PENDING_PIECES)];
    /* A range the display waits for while the GPU thread is busy. */
    bool want, want_image;
    uint64_t want_pa, want_len;
    ProsperoScanoutReq want_req;
} cp_pending;

void prospero_gpu_pending_set(const ProsperoPhysRun *runs, int n)
{
    int i;

    assert(n >= 0 && n <= PROSPERO_PENDING_MAX);
    qemu_spin_lock(&cp_pending.lock);
    if (n || cp_pending.n) {
        bitmap_zero(cp_pending.filter, PENDING_PIECES);
    }
    for (i = 0; i < n; i++) {
        uint64_t at = runs[i].lo >> PENDING_PIECE_BITS;
        uint64_t left = runs[i].hi <= runs[i].lo ? 0
                        : ((runs[i].hi - 1u) >> PENDING_PIECE_BITS) - at + 1u;

        /* Addresses that far apart share a piece. */
        for (left = MIN(left, PENDING_PIECES); left;) {
            uint64_t from = at % PENDING_PIECES;
            uint64_t some = MIN(left, PENDING_PIECES - from);

            bitmap_set(cp_pending.filter, from, some);
            at += some;
            left -= some;
        }
    }
    for (i = 0; i < n; i++) {
        /* An empty one is nowhere, for the filter as for the list. */
        cp_pending.run[i] = runs[i].hi > runs[i].lo ? runs[i]
                                                    : (ProsperoPhysRun) { 0 };
    }
    qatomic_set(&cp_pending.n, n);
    qemu_spin_unlock(&cp_pending.lock);
}

bool prospero_gpu_pending_add(const ProsperoPhysRun *runs, int n)
{
    int i;

    if (n <= 0) {
        return true;
    }
    qemu_spin_lock(&cp_pending.lock);
    for (i = 0; i < n; i++) {
        uint64_t lo = runs[i].lo, hi = runs[i].hi;
        uint64_t at, left;

        if (hi <= lo) {
            continue;
        }
        at = lo >> PENDING_PIECE_BITS;
        left = ((hi - 1u) >> PENDING_PIECE_BITS) - at + 1u;
        if (left == 1u && test_bit(at % PENDING_PIECES, cp_pending.filter)) {
            bool covered = false;
            int j;

            for (j = cp_pending.n - 1; j >= 0 && j >= cp_pending.n - 64; j--) {
                if (cp_pending.run[j].lo <= lo && cp_pending.run[j].hi >= hi) {
                    covered = true;
                    break;
                }
            }
            if (covered) {
                continue;
            }
        }
        if (cp_pending.n >= PROSPERO_PENDING_MAX) {
            qemu_spin_unlock(&cp_pending.lock);
            return false;
        }
        for (left = MIN(left, PENDING_PIECES); left;) {
            uint64_t from = at % PENDING_PIECES;
            uint64_t some = MIN(left, PENDING_PIECES - from);

            bitmap_set(cp_pending.filter, from, some);
            at += some;
            left -= some;
        }
        cp_pending.run[cp_pending.n] = runs[i];
        qatomic_set(&cp_pending.n, cp_pending.n + 1);
    }
    qemu_spin_unlock(&cp_pending.lock);
    return true;
}

bool prospero_cp_mem_no_pending(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                                uint64_t len)
{
    if (!len || va > MAX_ADDRESS || len - 1u > MAX_ADDRESS - va) {
        return false;
    }
    if (!prospero_gpu_pending_hit(0, UINT64_MAX)) {
        return true;
    }
    while (len) {
        uint64_t bus, avail, n;

        if (!cp_translate_leaf(cp, vmid, va, false, &bus, &avail)) {
            return false;
        }
        n = MIN(len, avail);
        if (prospero_gpu_pending_hit(bus, n)) {
            return false;
        }
        va += n;
        len -= n;
    }
    return true;
}

bool prospero_cp_mem_arrived(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                             uint64_t len, bool wait)
{
    ProsperoPhysRun run[64];
    int n, i;

    if (!cp->backend || !cp->backend->arrived) {
        return true;
    }
    n = prospero_cp_phys_runs(cp, vmid, va, len, run, ARRAY_SIZE(run));
    for (i = 0; i < n; i++) {
        if (!cp->backend->arrived(cp, run[i].lo, run[i].hi - run[i].lo,
                                  wait)) {
            return false;
        }
    }
    return n > 0;
}

void prospero_gpu_pending_bypass(bool on)
{
    cp_pending_off = on;
}

bool prospero_gpu_pending_hit(uint64_t pa, uint64_t len)
{
    bool hit = false, maybe;
    uint64_t at, last;
    int i;

    if (likely(!qatomic_read(&cp_pending.n))) {
        return false;
    }
    if (!len) {
        return false;
    }
    qemu_spin_lock(&cp_pending.lock);
    at = pa >> PENDING_PIECE_BITS;
    last = (pa + len - 1u) >> PENDING_PIECE_BITS;
    for (maybe = last < at || last - at >= PENDING_PIECES;
         !maybe && at <= last; at++) {
        maybe = test_bit(at % PENDING_PIECES, cp_pending.filter);
    }
    for (i = 0; maybe && i < cp_pending.n && !hit; i++) {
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
uint32_t prospero_gpu_guest_reads;
void (*prospero_gpu_guest_read_wait_fn)(uint64_t pa, uint64_t len);

static inline void cp_before_write(uint64_t pa, uint64_t len)
{
    if (unlikely(qatomic_read(&prospero_gpu_guest_reads))) {
        prospero_gpu_guest_read_wait_fn(pa, len);
    }
}

static bool cp_fetch_pending(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    bool ok, outer = prospero_gpu_order_only, order = cp_watching;

    cp_watching = false;                /* not for what that reads itself */

    if (likely(!qatomic_read(&cp_pending.n)) || cp_pending_off ||
        !prospero_gpu_pending_hit(pa, len)) {
        return true;
    }
    prospero_gpu_order_only = order;
    if (cp_in_backend) {
        ok = cp->backend->sync_range(cp, pa, len);
        prospero_gpu_order_only = outer;
        return ok;
    }
    qatomic_inc(&cp->lock_wanted);      /* the GPU thread makes way */
    qemu_mutex_lock(&cp->backend_lock);
    qatomic_dec(&cp->lock_wanted);
    cp_in_backend = true;
    ok = cp->backend->sync_range(cp, pa, len);
    cp_in_backend = false;
    qemu_mutex_unlock(&cp->backend_lock);
    prospero_gpu_order_only = outer;
    cp_raise_given(cp);
    return ok;
}

uint8_t *prospero_cp_host_ram(uint64_t pa, uint8_t **ram, uint8_t **end)
{
    hwaddr xlat, len = 4;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &xlat, &len, true,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || memory_region_is_ram_device(mr) ||
        mr->readonly) {
        return NULL;
    }
    *ram = memory_region_get_ram_ptr(mr);
    *end = *ram + memory_region_size(mr);
    return *ram + xlat;
}

void prospero_cp_host_wrote(uint64_t pa, uint64_t len)
{
    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, n = len;
        MemoryRegion *mr = address_space_translate(&address_space_memory, pa,
                                                   &xlat, &n, true,
                                                   MEMTXATTRS_UNSPECIFIED);

        n = MIN(n, (hwaddr)len);
        if (!n) {
            return;
        }
        if (memory_region_is_ram(mr) &&
            !(prospero_dirty_ops && prospero_dirty_ops->own(mr, xlat, n))) {
            memory_region_set_dirty(mr, xlat, n);
        }
        pa += n;
        len -= n;
    }
}

bool prospero_cp_foreign(uint64_t pa, uint64_t len, const uint32_t *since,
                         unsigned long *stale, uint32_t *now)
{
    hwaddr xlat, n = len;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &xlat, &n, true,
                                 MEMTXATTRS_UNSPECIFIED);
    return prospero_dirty_ops && n >= len && memory_region_is_ram(mr) &&
           prospero_dirty_ops->foreign(mr, xlat, pa, len, since, stale, now);
}

bool prospero_gpu_cp_fetch_all(ProsperoGpuCp *cp)
{
    return cp_fetch_pending(cp, 0, UINT64_MAX);
}

/*
 * Have the host GPU put a picture into memory for the display, which looks
 * again a few ms later: the GPU thread waited 6 ms for each picture of RE3,
 * and the display with the BQL held. True: it is there.
 */
static bool cp_display_range(ProsperoGpuCp *cp, uint64_t pa, uint64_t len)
{
    bool ok, outer = prospero_gpu_order_only;

    prospero_gpu_order_only = cp->backend->retire != NULL;
    ok = cp->backend->sync_range(cp, pa, len);
    prospero_gpu_order_only = outer;
    if (cp->backend->retire) {
        cp->backend->retire(cp);
        ok &= !prospero_gpu_pending_hit(pa, len);
    }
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
        ok = cp_display_range(cp, pa, len);
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
        cp_raise_given(cp);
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
        ret = cp_shot_room(req)
              ? cp->backend->scanout_image(cp, req, cp_shot.px)
              : -1;
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
        cp_raise_given(cp);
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
        int st;

        /* The display never holds this lock while waiting for backend_lock. */
        g_mutex_lock(&cp_shot.lock);
        st = cp_shot_room(&req)
             ? cp->backend->scanout_image(cp, &req, cp_shot.px)
             : -1;
        if (st > 0) {
            cp_shot.req = req;
            cp_shot.ready = true;
            cp_shot.refused = false;
            cp_shot.made_ms = g_get_monotonic_time() / 1000;
        } else if (st < 0) {
            cp_shot.req = req;
            cp_shot.ready = false;
            cp_shot.refused = true;
            cp_shot.made_ms = g_get_monotonic_time() / 1000;
        }
        /* st == 0: GPU blit is in-flight; display retries in 3 ms without blocking lane 8. */
        g_mutex_unlock(&cp_shot.lock);
        return;                 /* refused: the display then asks for RAM */
    }
    if (prospero_gpu_pending_hit(pa, len)) {
        cp_display_range(cp, pa, len);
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
    if (wr) {
        cp_before_write(gpuvm_en ? bus : 0, gpuvm_en ? n : UINT64_MAX);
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

static ProsperoGpuCp *cp_only;

bool prospero_gpu_app_mem_rw(uint64_t va, void *buf, uint32_t len, bool wr)
{
    ProsperoGpuCp *cp = cp_only;

    if (!cp || !len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va) {
        return false;
    }
    for (uint8_t vmid = 1; vmid < 16; vmid++) {
        uint64_t at = 0, bus, avail;

        if (!(cp->eng->r[REG_GCVM_CTX_CNTL(vmid)] & 1u)) {
            continue;
        }
        while (at < len &&
               cp_translate_leaf(cp, vmid, va + at, wr, &bus, &avail)) {
            at += avail;
        }
        if (at >= len) {
            return prospero_cp_mem_rw(cp, vmid, va, buf, len, wr);
        }
    }
    return false;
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

typedef struct CpMerge {
    uint8_t *host;
    const uint8_t *now, *old;
    uint64_t bytes;
    unsigned long *changed;     /* a bit per 4 KiB */
} CpMerge;

static void cp_merge_units(void *opaque, uint32_t from, uint32_t to)
{
    const CpMerge *m = opaque;
    uint64_t at = (uint64_t)from * CP_COPY_UNIT;
    uint64_t end = MIN(m->bytes, (uint64_t)to * CP_COPY_UNIT);

    for (; at < end; at += 4096u) {
        unsigned n = MIN(end - at, 4096u), i;
        const uint32_t *now = (const uint32_t *)(m->now + at);
        const uint32_t *old = (const uint32_t *)(m->old + at);
        uint32_t *host = (uint32_t *)(m->host + at);

        if (!memcmp(now, old, n)) {
            continue;
        }
        for (i = 0; i < n / 4u; i++) {
            if (now[i] != old[i]) {     /* as cp_merge_mapped() */
                qatomic_set(&host[i], now[i]);
            }
        }
        set_bit_atomic(at >> 12, m->changed);
    }
}

/* A long run, with several threads. False, with nothing written: page by page. */
static bool cp_merge_long(uint64_t pa, const uint8_t *now, const uint8_t *old,
                          uint64_t len)
{
    g_autofree unsigned long *changed = NULL;
    unsigned long pages = DIV_ROUND_UP(len, 4096u), first, last;
    hwaddr xlat, plen = len;
    MemoryRegion *mr;

    if (len < 1u * MiB || tcg_enabled() || pa > MAX_ADDRESS ||
        len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &xlat, &plen, true,
                                 MEMTXATTRS_UNSPECIFIED);
    if (plen < len || !memory_region_is_ram(mr) || memory_region_is_rom(mr) ||
        memory_region_is_ram_device(mr)) {
        return false;
    }
    changed = bitmap_new(pages);
    {
        CpMerge m = {
            .host = (uint8_t *)memory_region_get_ram_ptr(mr) + xlat,
            .now = now, .old = old, .bytes = len, .changed = changed,
        };

        prospero_ram_use(m.host, len, true);
        prospero_surf_parallel(DIV_ROUND_UP(len, CP_COPY_UNIT), len,
                               cp_merge_units, &m);
    }
    /* After the writes: the write tracker relies on it. */
    for (first = find_first_bit(changed, pages); first < pages;
         first = find_next_bit(changed, pages, last)) {
        last = find_next_zero_bit(changed, pages, first);
        memory_region_set_dirty(mr, xlat + first * 4096ull,
                                MIN(len, last * 4096ull) - first * 4096ull);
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
        cp_before_write(pa, len);
        if (cp_merge_long(pa, src, was, len)) {
            src += len;
            was += len;
            continue;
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
typedef struct CpEqual {
    const uint8_t *a, *b;
    size_t bytes;
    int differ;                 /* atomic */
} CpEqual;

static void cp_equal_units(void *opaque, uint32_t from, uint32_t to)
{
    CpEqual *c = opaque;

    for (; from < to && !qatomic_read(&c->differ); from++) {
        size_t at = (size_t)from * CP_COPY_UNIT;

        if (memcmp(c->a + at, c->b + at, MIN(c->bytes - at, CP_COPY_UNIT))) {
            qatomic_set(&c->differ, 1);
        }
    }
}

static bool cp_equal(const void *a, const void *b, size_t bytes)
{
    CpEqual c = { .a = a, .b = b, .bytes = bytes };

    /* Most that differ do so at once. */
    if (bytes < 1u * MiB) {
        return !memcmp(a, b, bytes);
    }
    if (memcmp(a, b, CP_COPY_UNIT)) {
        return false;
    }
    prospero_surf_parallel(DIV_ROUND_UP(bytes, CP_COPY_UNIT), bytes,
                           cp_equal_units, &c);
    return !c.differ;
}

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
        prospero_ram_use(host, rem, false);
        if (!cp_equal(host, buf, rem)) {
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
    bool pending;

    if (pa > MAX_ADDRESS || len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    /*
     * The range's newest contents may still be on the host GPU. What that is
     * already copying here was marked as written when it was told to.
     */
    cp_watching = true;
    pending = cp_fetch_pending(cp, pa, len);
    cp_watching = false;
    if (!pending) {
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
    bool ok, outer;

    if (!w->epoch || !prospero_dirty_ops) {
        return -1;
    }
    /* Callers store around these writes: they need the latest. */
    outer = prospero_dirty_ops->exact(true);
    ok = cp_mem_watch(cp, vmid, va, len, &now, NULL, w->epoch, written);
    prospero_dirty_ops->exact(outer);
    return ok && now.map == w->map ? now.epoch != w->epoch : -1;
}

ProsperoMapStamp prospero_cp_map_stamp(ProsperoGpuCp *cp)
{
    (void)cp;
    return (ProsperoMapStamp){
        .vm_gen = qatomic_read(&cp_vm_gen),
        .leaves_gen = cp_leaves.gen,
        .ram_map = qatomic_read(&cp_ram_map),
    };
}

bool prospero_cp_map_unchanged(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoMapStamp stamp)
{
    return stamp.ram_map &&
           (cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) &&
           qatomic_read(&cp_vm_gen) == stamp.vm_gen &&
           cp_leaves.gen == stamp.leaves_gen &&
           qatomic_read(&cp_ram_map) == stamp.ram_map;
}

#define CP_EXACT_BATCH_MAX   256
#define CP_EXACT_BATCH_MERGED 128
#define CP_EXACT_BATCH_GAP   (256u * 1024u)
#define CP_EXACT_BATCH_SPAN  (32u * 1024u * 1024u)

static __thread struct {
    int depth;
    bool active;
    int nm;
    ProsperoPhysRun merged[CP_EXACT_BATCH_MERGED];
} cp_exact_batch;

static bool cp_exact_batch_covers(uint64_t lo, uint64_t hi)
{
    int i;

    for (i = 0; i < cp_exact_batch.nm; i++) {
        if (lo >= cp_exact_batch.merged[i].lo &&
            hi <= cp_exact_batch.merged[i].hi) {
            return true;
        }
    }
    return false;
}

static bool cp_exact_ram_contiguous(uint64_t lo, uint64_t hi)
{
    hwaddr xlat, rem = hi - lo;
    MemoryRegion *mr;

    if (hi <= lo) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, lo, &xlat, &rem, false,
                                 MEMTXATTRS_UNSPECIFIED);
    return memory_region_is_ram(mr) && !memory_region_is_ram_device(mr) &&
           !mr->readonly && rem >= hi - lo;
}

void prospero_cp_exact_batch_begin(ProsperoGpuCp *cp,
                                   const ProsperoPhysRun *runs, int nruns)
{
    ProsperoPhysRun sorted[CP_EXACT_BATCH_MAX];
    int ns = 0, nm = 0, i, j;
    bool outer;

    cp_exact_batch.depth++;
    if (cp_exact_batch.depth > 1 || !prospero_dirty_ops ||
        !prospero_dirty_ops->exact_cached || nruns <= 1) {
        return;
    }
    for (i = 0; i < nruns && ns < CP_EXACT_BATCH_MAX; i++) {
        uint64_t lo = runs[i].lo & ~4095ULL;
        uint64_t hi = (runs[i].hi + 4095ULL) & ~4095ULL;

        if (hi <= lo) {
            continue;
        }
        /* Insertion sort by lo. */
        j = ns++;
        while (j > 0 && sorted[j - 1].lo > lo) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = (ProsperoPhysRun){ lo, hi };
    }
    if (ns <= 1) {
        return;
    }
    /* Merge overlapping or nearby runs within CP_EXACT_BATCH_GAP in RAM. */
    cp_exact_batch.merged[0] = sorted[0];
    nm = 1;
    for (i = 1; i < ns; i++) {
        ProsperoPhysRun *cur = &cp_exact_batch.merged[nm - 1];
        uint64_t new_hi = MAX(cur->hi, sorted[i].hi);

        if (sorted[i].lo <= cur->hi + CP_EXACT_BATCH_GAP &&
            new_hi - cur->lo <= CP_EXACT_BATCH_SPAN &&
            cp_exact_ram_contiguous(cur->lo, new_hi)) {
            cur->hi = new_hi;
        } else if (nm < CP_EXACT_BATCH_MERGED) {
            cp_exact_batch.merged[nm++] = sorted[i];
        } else {
            break;
        }
    }
    /* Only worth batching if merging actually cut the number of queries. */
    if (nm >= ns) {
        return;
    }
    outer = prospero_dirty_ops->exact(true);
    {
        int out_n = 0;

        RCU_READ_LOCK_GUARD();
        for (i = 0; i < nm; i++) {
            uint64_t lo = cp_exact_batch.merged[i].lo;
            uint64_t hi = cp_exact_batch.merged[i].hi;
            uint64_t cur = lo, left = hi - lo, dummy_epoch = 0;
            bool wrote = false, ok = true;

            while (left) {
                hwaddr xlat, rem = left;
                MemoryRegion *mr = address_space_translate(
                    &address_space_memory, cur, &xlat, &rem, false,
                    MEMTXATTRS_UNSPECIFIED);

                rem = MIN(rem, (hwaddr)left);
                if (!rem || !memory_region_is_ram(mr) ||
                    !prospero_dirty_ops->sync(mr, xlat, cur, rem, &dummy_epoch,
                                              &wrote, 0, NULL, 0)) {
                    ok = false;
                    break;
                }
                cur += rem;
                left -= rem;
            }
            if (ok) {
                cp_exact_batch.merged[out_n++] = (ProsperoPhysRun){ lo, hi };
            }
        }
        cp_exact_batch.nm = out_n;
        cp_exact_batch.active = out_n > 0;
    }
    prospero_dirty_ops->exact(outer);
}

void prospero_cp_exact_batch_end(void)
{
    if (cp_exact_batch.depth > 0 && --cp_exact_batch.depth == 0) {
        cp_exact_batch.active = false;
        cp_exact_batch.nm = 0;
    }
}

int prospero_cp_phys_written(ProsperoGpuCp *cp, const ProsperoPhysRun *run,
                             int n, uint64_t epoch)
{
    ProsperoMemWatch now = { .map = 14695981039346656037ULL };
    bool ok = true, outer, wrote = false;
    int i;

    if (!epoch || !prospero_dirty_ops || n <= 0) {
        return -1;
    }
    if (cp_exact_batch.active && prospero_dirty_ops->exact_cached) {
        uint64_t newest = 0;
        bool all_cached = true;

        for (i = 0; i < n; i++) {
            uint64_t lo = run[i].lo, hi = run[i].hi;
            uint64_t len = hi > lo ? hi - lo : 0;
            bool pending;

            if (!len) {
                continue;
            }
            if (!cp_exact_batch_covers(lo & ~4095ULL,
                                       (hi + 4095ULL) & ~4095ULL)) {
                all_cached = false;
                break;
            }
            cp_watching = true;
            pending = cp_fetch_pending(cp, lo, len);
            cp_watching = false;
            if (!pending) {
                all_cached = false;
                break;
            }
            RCU_READ_LOCK_GUARD();
            while (len) {
                hwaddr xlat, rem = len;
                MemoryRegion *mr = address_space_translate(
                    &address_space_memory, lo, &xlat, &rem, false,
                    MEMTXATTRS_UNSPECIFIED);

                rem = MIN(rem, (hwaddr)len);
                if (!rem || !prospero_dirty_ops->exact_cached(mr, xlat, rem,
                                                              &newest)) {
                    all_cached = false;
                    break;
                }
                lo += rem;
                len -= rem;
            }
            if (!all_cached) {
                break;
            }
        }
        if (all_cached) {
            return newest > epoch ? 1 : 0;
        }
    }
    outer = prospero_dirty_ops->exact(true);
    for (i = 0; i < n; i++) {
        uint64_t len = run[i].hi - run[i].lo;

        if (len && !cp_watch_run(cp, run[i].lo, len, &now, &wrote, epoch,
                                 NULL, 0)) {
            ok = false;
            break;
        }
    }
    prospero_dirty_ops->exact(outer);
    return ok ? (now.epoch > epoch ? 1 : 0) : -1;
}

int prospero_cp_mem_changed(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, const ProsperoMemWatch *w,
                            unsigned long *written)
{
    ProsperoMemWatch now;

    if (!w->epoch || !prospero_dirty_ops) {
        return -1;
    }
    return cp_mem_watch(cp, vmid, va, len, &now, NULL, w->epoch, written) &&
           now.map == w->map ? now.epoch != w->epoch : -1;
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

bool prospero_cp_phys_at(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         uint64_t *pa)
{
    uint64_t avail;

    return va <= MAX_ADDRESS && cp_translate_leaf(cp, vmid, va, false, pa,
                                                  &avail);
}

bool prospero_cp_mem_unchanged(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                               uint64_t len, const ProsperoMemWatch *w)
{
    ProsperoMemWatch now;

    return w->epoch && prospero_cp_mem_watch(cp, vmid, va, len, &now, NULL) &&
           now.map == w->map && now.epoch == w->epoch;
}

void prospero_cp_watch_fast_record(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                                   uint64_t len, ProsperoWatchFast *f)
{
    uint64_t cur_va = va, left = len, round = 0, floor = 0;
    uint64_t pa[PROSPERO_WATCH_FAST_RUNS], rlen[PROSPERO_WATCH_FAST_RUNS];
    uint64_t xlat[PROSPERO_WATCH_FAST_RUNS];
    uint8_t nruns = 0, i;

    f->round = 0;
    if (!prospero_dirty_ops || !prospero_dirty_ops->fast_init ||
        !len || va > MAX_ADDRESS || len - 1 > MAX_ADDRESS - va ||
        !(cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u)) {
        return;
    }
    while (left) {
        uint64_t bus, avail, n;

        if (!cp_translate_leaf(cp, vmid, cur_va, false, &bus, &avail)) {
            return;
        }
        n = MIN(left, avail);
        if (nruns && bus == pa[nruns - 1u] + rlen[nruns - 1u]) {
            rlen[nruns - 1u] += n;
        } else {
            if (nruns >= PROSPERO_WATCH_FAST_RUNS) {
                return;
            }
            pa[nruns] = bus;
            rlen[nruns] = n;
            nruns++;
        }
        cur_va += n;
        left -= n;
    }
    RCU_READ_LOCK_GUARD();
    for (i = 0; i < nruns; i++) {
        hwaddr xl, rem = rlen[i];
        MemoryRegion *mr;
        uint64_t r = 0, fl = 0;

        if (pa[i] > MAX_ADDRESS || rlen[i] - 1u > MAX_ADDRESS - pa[i]) {
            return;
        }
        mr = address_space_translate(&address_space_memory, pa[i], &xl, &rem,
                                     false, MEMTXATTRS_UNSPECIFIED);
        if (!mr || rem < rlen[i] || !memory_region_is_ram(mr) ||
            !prospero_dirty_ops->fast_init(mr, xl, rlen[i], &r, &fl)) {
            return;
        }
        xlat[i] = xl;
        if (i == 0) {
            round = r;
            floor = fl;
        }
    }
    f->round = round;
    f->floor = floor;
    f->total_len = len;
    f->nruns = nruns;
    for (i = 0; i < nruns; i++) {
        f->xlat[i] = xlat[i];
        f->pa[i] = pa[i];
        f->rlen[i] = rlen[i];
    }
    f->vm_gen = qatomic_read(&cp_vm_gen);
    f->leaves_gen = cp_leaves.gen;
    f->ram_map = qatomic_read(&cp_ram_map);
}

static inline bool cp_watch_fast_hit(ProsperoGpuCp *cp, uint8_t vmid,
                                     uint64_t len, const ProsperoMemWatch *w,
                                     ProsperoWatchFast *f, bool skip_pending)
{
    uint64_t r, fl;
    uint8_t i;

    if (!f->round || !w->epoch || f->total_len != len || !f->nruns ||
        !(cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) ||
        qatomic_read(&cp_vm_gen) != f->vm_gen ||
        cp_leaves.gen != f->leaves_gen ||
        qatomic_read(&cp_ram_map) != f->ram_map ||
        !prospero_dirty_ops || !prospero_dirty_ops->fast_clean) {
        return false;
    }
    r = f->round;
    fl = f->floor;
    for (i = 0; i < f->nruns; i++) {
        uint64_t ri = f->round, fli = f->floor;

        if (!skip_pending && prospero_gpu_pending_hit(f->pa[i], f->rlen[i])) {
            return false;
        }
        if (!prospero_dirty_ops->fast_clean(f->xlat[i], f->pa[i], f->rlen[i],
                                            w->epoch, &ri, &fli)) {
            return false;
        }
        r = ri;
        fl = fli;
    }
    f->round = r;
    f->floor = fl;
    return true;
}

bool prospero_cp_mem_unchanged_fast_only(ProsperoGpuCp *cp, uint8_t vmid,
                                         uint64_t len,
                                         const ProsperoMemWatch *w,
                                         ProsperoWatchFast *f)
{
    return cp_watch_fast_hit(cp, vmid, len, w, f, true);
}

bool prospero_cp_mem_unchanged_fast(ProsperoGpuCp *cp, uint8_t vmid,
                                    uint64_t va, uint64_t len,
                                    const ProsperoMemWatch *w,
                                    ProsperoWatchFast *f)
{
    if (cp_watch_fast_hit(cp, vmid, len, w, f, false)) {
        return true;
    }
    if (prospero_cp_mem_unchanged(cp, vmid, va, len, w)) {
        prospero_cp_watch_fast_record(cp, vmid, va, len, f);
        return true;
    }
    f->round = 0;
    return false;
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

const uint8_t *prospero_cp_page_read_ptr(ProsperoGpuCp *cp, uint8_t vmid,
                                         uint64_t va_page)
{
    ProsperoGpuTls *self = prospero_gpu_tls();
    uint64_t bus, avail;
    typeof(self->ram[0]) *r;
    const uint8_t *host;

    if (!self->queues || (va_page & 4095u) || va_page > MAX_ADDRESS - 4095u ||
        !(cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u)) {
        return NULL;
    }
    if (!cp_translate_leaf(cp, vmid, va_page, false, &bus, &avail) ||
        avail < 4096u || bus > MAX_ADDRESS - 4095u ||
        prospero_gpu_pending_hit(bus, 4096u)) {
        return NULL;
    }
    r = &self->ram[(bus >> 30) & 3u];
    if (unlikely(r->map != qatomic_read(&cp_ram_map) || bus < r->lo ||
                 bus >= r->hi) && !cp_ram_find(self, bus)) {
        return NULL;
    }
    if (4096u > r->hi - bus) {
        return NULL;
    }
    host = r->host + (bus - r->lo);
    prospero_ram_use(host, 4096u, false);
    return host;
}

bool prospero_cp_readable(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va)
{
    uint64_t bus, avail;
    uint32_t v;

    if (va > MAX_ADDRESS - 3u) {
        return false;
    }
    if (cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) {
        hwaddr xlat, len = 4;
        MemoryRegion *mr;

        if (!cp_translate_leaf(cp, vmid, va, false, &bus, &avail)) {
            return false;
        }
        RCU_READ_LOCK_GUARD();
        mr = bus > MAX_ADDRESS - 3u ? NULL
             : address_space_translate(&address_space_memory, bus, &xlat, &len,
                                       false, MEMTXATTRS_UNSPECIFIED);
        if (mr && len >= 4u && memory_region_is_ram(mr) &&
            !memory_region_is_ram_device(mr)) {
            return true;
        }
    }
    return prospero_cp_read_u32(cp, vmid, va, &v);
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
uint64_t prospero_gpu_clock(void)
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
    st->db_depth_view = 0;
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
    st->vgt_reset_indx = 0;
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
    case 0x2d02u:
        st->hs_table_addr = deposit64(st->hs_table_addr, 0, 32, val);
        break;
    case 0x2d03u:
        st->hs_table_addr = deposit64(st->hs_table_addr, 32, 32, val);
        break;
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
    case 0xa002u: st->db_depth_view = val; break;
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
    case 0xa103u: st->vgt_reset_indx = val; break;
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
    } else if (idx == 0xc24bu) {
        st->vgt_reset_en = val;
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

uint32_t prospero_cp_index_size(const CpPipelineState *st)
{
    uint32_t type = st->vgt_index_type & 3u;

    return type == 1u ? 4u : type == 2u ? 1u : 2u;
}

/* The indices are compared as fetched, zero-extended, before any offset. */
bool prospero_cp_restart_index(const CpPipelineState *st, uint32_t *idx)
{
    uint32_t mask = 0xffffffffu >> (32u - 8u * prospero_cp_index_size(st));

    if (!(st->vgt_reset_en & BIT(0)) ||
        ((st->vgt_reset_en & BIT(1)) && (st->vgt_reset_indx & ~mask))) {
        return false;           /* MATCH_ALL_BITS: no short index is equal */
    }
    *idx = st->vgt_reset_indx & mask;
    return true;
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
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-gpu-cp: %s%u.%u.%u stopped: %s\n",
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
    qemu_log_mask(LOG_GUEST_ERROR,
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

static void q_forget_ahead(CpQueue *q)
{
    for (unsigned i = 0; i < CP_IB_LEVELS; i++) {
        q->ahead[i].n = 0;
    }
}

static void q_drop_stream_state(CpQueue *q)
{
    q_forget_ahead(q);
    q->ib_depth = 0;
    q->list_active = false;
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
        qatomic_set(&q->drop_pending, true);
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
    if (idx == REG_SRBM_GFX_CNTL ||
        (idx >= GFX_HQD_FIRST && idx <= GFX_HQD_LAST) ||
        (idx >= MEC_HQD_FIRST && idx <= MEC_HQD_LAST)) {
        bool was = cp_walk_bql_lock(cp);
        cp->eng->r[idx] = val;
        if (idx == REG_SRBM_GFX_CNTL) {
            cp_sync_aperture_to_regs(cp);
        } else if (idx >= GFX_HQD_FIRST && idx <= GFX_HQD_LAST) {
            CpQueue *sel = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
            if (sel && !sel->is_mec) {
                sel->regs[idx - GFX_HQD_FIRST] = val;
            }
        } else {
            CpQueue *sel = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
            if (sel && sel->is_mec) {
                sel->regs[idx - MEC_HQD_FIRST] = val;
            }
        }
        cp_walk_bql_unlock(cp, was);
        return;
    }
    qatomic_set(&cp->eng->r[idx], val);
    if (idx >= 0x2800u && idx <= 0x29ffu) {
        prospero_gpu_vm_changed();
    }
    prospero_cp_track_reg(&q->st, idx, val);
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

static bool cp_late_signals(ProsperoGpuCp *cp);
static bool cp_queue_signal(ProsperoGpuCp *cp, const ProsperoGpuSignal *sig);
static bool cp_store_buffers_at(ProsperoGpuCp *cp, const char *fn, int line);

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
    gpu_frame_mark("copy-data", flags, src_addr, dst_addr, vmid);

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
        val = prospero_gpu_clock();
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
        /* The CPU may poll it, as any other small write: behind the results
         * of what came before. */
        ProsperoGpuSignal sig = {
            .queue = q, .vmid = vmid, .addr = dst_addr & ~3ULL,
            .data_sel = PROSPERO_SIGNAL_DATA, .ndata = is_64 ? 2u : 1u,
            .data = { (uint32_t)val, (uint32_t)(val >> 32) },
        };

        if (src_sel == 9u && is_64) {
            sig.data_sel = 3;               /* the clock when it is written */
        }
        if (cp_late_signals(cp) &&
            qatomic_read(&prospero_gpu_buffers_pending)) {
            if (cp_queue_signal(cp, &sig)) {
                return CP_OK;
            }
            if (!cp_store_buffers_at(cp, "pkt3-op", PKT3_COPY_DATA)) {
                return CP_FAULT;
            }
        }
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

/*
 * A depth surface's HTile holds a word per 8x8 tile. ZMask 0 (and, where the
 * tile has stencil too, SMem 0) says the tile holds the clear value of
 * DB_DEPTH_CLEAR (DB_STENCIL_CLEAR). The expanded values are those the open
 * AMD drivers initialise HTile with for a surface whose data is in memory.
 */
#define HTILE_ZMASK         0x0000000fu
#define HTILE_SMEM          0x00000300u
/* What is depth's and what is stencil's in a word that holds both. */
#define HTILE_Z_FIELDS      0xfffff00fu     /* ZMask, ZRange */
#define HTILE_S_FIELDS      0x000003f0u     /* SResults, SMem */
#define HTILE_Z_EXPANDED    0xfffc000fu
#define HTILE_ZS_EXPANDED   0xfffff3ffu

/* Every element of a tiled surface gets the same bytes: no address needed. */
static bool cp_fill_surface(ProsperoGpuCp *cp, uint8_t vmid, uint64_t base,
                            uint32_t width, uint32_t height, uint32_t bpe,
                            uint32_t sw_mode, uint32_t value)
{
    enum { CHUNK = 256 * 1024 };        /* a whole number of elements */
    ProsperoSurfPlane p;
    g_autofree uint32_t *words = NULL;
    uint64_t i, n;

    if (!base || !prospero_surf_linear_plane(base, width, height, width, bpe,
                                             sw_mode, &p)) {
        return false;
    }
    words = g_try_malloc(CHUNK);
    if (!words) {
        return false;
    }
    if (bpe == 1u) {
        value = (value & 0xffu) * 0x01010101u;
    } else if (bpe == 2u) {
        value = (value & 0xffffu) * 0x00010001u;
    }
    if (cp->backend && cp->backend->fill) {
        bool filled;

        /*
         * What it held is on the host GPU, as a rule. By the CPU, that is a
         * wait for all the work before, only to write over it (RE3: 12 ms a
         * frame in run 507).
         */
        cp_backend_enter(cp);
        filled = cp->backend->fill(cp, vmid, base, p.size, value);
        cp_backend_exit(cp);
        if (filled) {
            return true;
        }
    }
    for (i = 0; i < CHUNK / 4u; i++) {
        words[i] = cpu_to_le32(value);
    }
    /* A 4K depth surface takes 33 MB: in pieces that stay in the CPU's cache. */
    for (i = 0; i < p.size; i += n) {
        n = MIN(p.size - i, (uint64_t)CHUNK);
        if (!prospero_cp_mem_rw(cp, vmid, base + i, words, n, true)) {
            return false;
        }
    }
    return true;
}

/*
 * DB_DEPTH_VIEW: SLICE_START[10:0] and [12:11], Z_READ_ONLY[24],
 * STENCIL_READ_ONLY[25], MIPID[29:26]. The renderers know one plane that may be
 * written: give them the state of a surface that is just that slice and level.
 * Returns `st` when there is nothing to change.
 */
#define DB_VIEW_SLICE       0x1fffu
#define DB_VIEW_Z_RO        BIT(24)
#define DB_VIEW_S_RO        BIT(25)
#define DB_VIEW_MIP(v)      (((v) >> 26) & 15u)

static const CpPipelineState *cp_depth_view(const CpPipelineState *st,
                                            CpPipelineState *own)
{
    uint32_t view = st->db_depth_view, slice = view & DB_VIEW_SLICE;
    uint32_t mip = DB_VIEW_MIP(view), zfmt = st->db_z_info & 3u;
    uint32_t w = (st->db_depth_size_xy & 0x3fffu) + 1u;
    uint32_t h = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    uint32_t levels = ((st->db_z_info >> 16) & 15u) + 1u;
    uint32_t samples = 1u << ((st->db_z_info >> 2) & 3u);
    static uint32_t seen[32], nseen;
    uint64_t z = 0, s = 0;
    uint32_t i;
    bool ok;

    /* The levels are stored smallest first: level 0 moves as well. */
    if ((levels == 1u &&
         !(view & (DB_VIEW_SLICE | DB_VIEW_Z_RO | DB_VIEW_S_RO | 15u << 26))) ||
        (!zfmt && !(st->db_stencil_info & 1u))) {
        return st;
    }
    *own = *st;
    if (view & DB_VIEW_Z_RO) {
        own->db_depth_control &= ~BIT(2);               /* Z_WRITE_ENABLE */
        own->db_render_control &= ~BIT(0);              /* DEPTH_CLEAR */
    }
    if (view & DB_VIEW_S_RO) {
        own->db_stencil_refmask &= ~0xff0000u;          /* WRITEMASK */
        own->db_stencil_refmask_bf &= ~0xff0000u;
        own->db_render_control &= ~BIT(1);              /* STENCIL_CLEAR */
    }
    ok = (samples == 1u || !mip) &&
         prospero_surf_depth_view(w, h, zfmt == 1u ? 2u : 4u,
                                  (st->db_z_info >> 4) & 0x1fu, levels, mip,
                                  slice, &z) &&
         prospero_surf_depth_view(w, h, 1u, (st->db_stencil_info >> 4) & 0x1fu,
                                  levels, mip, slice, &s);
    if (!ok) {
        own->db_z_info &= ~3u;
        own->db_stencil_info &= ~1u;
    } else {
        uint64_t *base[] = { &own->db_z_read_base, &own->db_z_write_base,
                             &own->db_stencil_read_base,
                             &own->db_stencil_write_base };

        for (i = 0; i < ARRAY_SIZE(base); i++) {
            if (*base[i]) {
                *base[i] += (i < 2u ? z : s) * samples;
            }
        }
        if (levels > 1u) {
            own->db_depth_size_xy = (MAX(1u, h >> mip) - 1u) << 16 |
                                    (MAX(1u, w >> mip) - 1u);
            own->db_z_info &= ~BIT(29);     /* its HTile is not modelled */
        } else if (own->db_htile_base) {
            /* 16 KiB of HTile for 512x512 pixels */
            own->db_htile_base += (uint64_t)slice * DIV_ROUND_UP(w, 512u) *
                                  DIV_ROUND_UP(h, 512u) * 16384u;
        }
    }
    for (i = 0; i < nseen && seen[i] != view; i++) {
    }
    if (i == nseen && nseen < ARRAY_SIZE(seen)) {
        seen[nseen++] = view;
        qemu_log_mask(LOG_UNIMP, "prospero-cp: depth view slice %u level %u of "
                      "%u%s%s, %ux%u at 0x%" PRIx64 "%s\n", slice, mip, levels,
                      view & DB_VIEW_Z_RO ? ", depth read only" : "",
                      view & DB_VIEW_S_RO ? ", stencil read only" : "", w, h,
                      st->db_z_read_base, ok ? "" : ": not supported, no depth");
    }
    return own;
}

/* DB_RENDER_CONTROL: STENCIL_COMPRESS_DISABLE, DEPTH_COMPRESS_DISABLE */
#define DB_EXPAND_S         BIT(5)
#define DB_EXPAND_Z         BIT(6)
#define DB_EXPAND           (DB_EXPAND_S | DB_EXPAND_Z)

/* Bytes of a depth or stencil surface with all its samples, 0: unknown. */
static uint64_t cp_depth_bytes(const CpPipelineState *st, uint32_t bpe,
                               uint32_t sw_mode)
{
    uint32_t width = (st->db_depth_size_xy & 0x3fffu) + 1u;
    uint32_t height = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    uint32_t log2 = (st->db_z_info >> 2) & 3u;
    bool adjoin = prospero_surf_samples_adjoin(bpe, sw_mode, log2);
    ProsperoSurfPlane p;

    if (!prospero_surf_linear_plane(65536, width, height, width,
                                    adjoin ? bpe << log2 : bpe, sw_mode, &p)) {
        return 0;
    }
    return adjoin ? p.size : p.size << log2;
}

static bool cp_copy_memory(ProsperoGpuCp *cp, uint8_t vmid, uint64_t src,
                           uint64_t dst, uint64_t len)
{
    enum { CHUNK = 256 * 1024 };
    g_autofree uint8_t *buf = NULL;
    uint64_t i, n;

    if (cp->backend->copy && cp->backend->copy(cp, vmid, src, dst, len)) {
        return true;
    }
    if (cp->backend->settle ? !cp->backend->settle(cp)
        : cp->backend->flush && !cp->backend->flush(cp)) {
        return false;
    }
    buf = g_try_malloc(CHUNK);
    for (i = 0; buf && i < len; i += n) {
        n = MIN(len - i, (uint64_t)CHUNK);
        if (!prospero_cp_mem_rw(cp, vmid, src + i, buf, n, false) ||
            !prospero_cp_mem_rw(cp, vmid, dst + i, buf, n, true)) {
            return false;
        }
    }
    return buf != NULL;
}

/*
 * A pass that expands compressed depth reads the tiles at the read address and
 * stores them at the write address. The model keeps depth expanded, so there is
 * nothing to do unless these differ: RE3 makes the copy its lighting reads that
 * way, with a draw that neither tests nor writes depth. Under the backend lock.
 */
static bool cp_depth_expand(ProsperoGpuCp *cp, const CpPipelineState *st,
                            uint8_t vmid)
{
    static uint32_t logged;
    uint32_t zfmt = st->db_z_info & 3u, i;
    uint32_t width = (st->db_depth_size_xy & 0x3fffu) + 1u;
    uint32_t height = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    uint32_t x0, y0, x1, y1;
    struct {
        bool on;
        uint64_t from, to;
        uint32_t bpe, sw_mode;
    } plane[2] = {
        { (st->db_render_control & DB_EXPAND_Z) && zfmt &&
          !(st->db_depth_view & DB_VIEW_Z_RO),
          st->db_z_read_base, st->db_z_write_base, zfmt == 1u ? 2u : 4u,
          (st->db_z_info >> 4) & 0x1fu },
        { (st->db_render_control & DB_EXPAND_S) && (st->db_stencil_info & 1u) &&
          !(st->db_depth_view & DB_VIEW_S_RO),
          st->db_stencil_read_base, st->db_stencil_write_base, 1u,
          (st->db_stencil_info >> 4) & 0x1fu },
    };

    if (!(st->db_render_control & DB_EXPAND) ||
        (st->db_render_control & 3u) ||         /* clears */
        (st->db_depth_control & 7u) || !st->db_depth_size_xy) {
        return true;
    }
    for (i = 0; i < 2u; i++) {
        uint64_t bytes;
        bool whole;

        if (!plane[i].on || !plane[i].from || !plane[i].to ||
            plane[i].from == plane[i].to) {
            continue;
        }
        whole = prospero_cp_scissor(st, width, height, &x0, &y0, &x1, &y1) &&
                !x0 && !y0 && x1 == width && y1 == height;
        bytes = cp_depth_bytes(st, plane[i].bpe, plane[i].sw_mode);
        if (logged < 16u) {
            logged++;
            qemu_log_mask(LOG_UNIMP, "prospero-cp: %s of %ux%u expanded from "
                          "0x%" PRIx64 " to 0x%" PRIx64 "%s\n",
                          i ? "stencil" : "depth", width, height,
                          plane[i].from, plane[i].to,
                          !whole ? ": a part of it, not supported"
                          : !bytes ? ": unknown layout" : "");
        }
        if (whole && bytes && !cp_copy_memory(cp, vmid, plane[i].from,
                                              plane[i].to, bytes)) {
            return false;
        }
    }
    return true;
}

/*
 * A fast clear done by the guest's own compute or DMA only writes HTile. The
 * model keeps depth uncompressed and reads no HTile while it draws, so the
 * clear is applied to the surfaces before the first draw that could see them,
 * and HTile is left "expanded", as drawing leaves it on hardware. Only a clear
 * of the whole surface is recognised. What is only sampled, never drawn to,
 * after such a clear still reads the old depth.
 */
static void cp_htile_clear(ProsperoGpuCp *cp, const CpPipelineState *st,
                           uint8_t vmid)
{
    uint32_t zfmt = st->db_z_info & 3u;
    /* DB_Z_INFO.TILE_SURFACE_ENABLE, DB_STENCIL_INFO.TILE_STENCIL_DISABLE */
    bool stencil = (st->db_stencil_info & 1u) &&
                   !(st->db_stencil_info & BIT(29));
    uint32_t width = (st->db_depth_size_xy & 0x3fffu) + 1u;
    uint32_t height = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    uint32_t first, expanded, ntiles, i;
    g_autofree uint32_t *tiles = NULL;
    bool z_clear, s_clear;
    /* A pass that expands it reads it, and may leave the result elsewhere. */
    bool expand = !(st->db_depth_control & 7u) &&
                  (st->db_render_control & DB_EXPAND);
    static uint32_t logged;

    if (!(st->db_z_info & BIT(29)) || !st->db_htile_base ||
        !st->db_depth_size_xy || (!zfmt && !stencil) ||
        !((st->db_depth_control & 7u) || expand) ||
        !prospero_cp_read_u32(cp, vmid, st->db_htile_base, &first)) {
        return;
    }
    z_clear = zfmt && !(first & HTILE_ZMASK);
    s_clear = stencil && !(first & HTILE_SMEM);
    if (!z_clear && !s_clear) {
        return;                     /* one word read per draw, as a rule */
    }
    ntiles = DIV_ROUND_UP(width, 8u) * DIV_ROUND_UP(height, 8u);
    tiles = g_try_new(uint32_t, ntiles);
    if (!tiles || !prospero_cp_mem_rw(cp, vmid, st->db_htile_base, tiles,
                                      (uint64_t)ntiles * 4u, false)) {
        return;
    }
    for (i = 0; i < ntiles; i++) {
        z_clear &= !(le32_to_cpu(tiles[i]) & HTILE_ZMASK);
        s_clear &= !(le32_to_cpu(tiles[i]) & HTILE_SMEM);
    }
    if (z_clear) {
        /* Z_16 or Z_32_FLOAT; DB_DEPTH_CLEAR is a float. */
        float depth;
        uint32_t value = st->db_depth_clear;

        memcpy(&depth, &value, sizeof(depth));
        if (zfmt == 1u) {
            value = depth > 0.0f ? MIN(depth, 1.0f) * 65535.0f + 0.5f : 0;
        }
        z_clear = cp_fill_surface(cp, vmid,
                                  st->db_z_write_base && !expand
                                  ? st->db_z_write_base : st->db_z_read_base,
                                  width, height, zfmt == 1u ? 2u : 4u,
                                  (st->db_z_info >> 4) & 0x1fu, value);
    }
    if (s_clear) {
        s_clear = cp_fill_surface(cp, vmid,
                                  st->db_stencil_write_base && !expand
                                  ? st->db_stencil_write_base
                                  : st->db_stencil_read_base,
                                  width, height, 1u,
                                  (st->db_stencil_info >> 4) & 0x1fu,
                                  st->db_stencil_clear & 0xffu);
    }
    if (!z_clear && !s_clear) {
        return;
    }
    /* A surface that was not filled keeps saying that it is cleared. */
    expanded = stencil ? HTILE_ZS_EXPANDED : HTILE_Z_EXPANDED;
    for (i = 0; i < ntiles; i++) {
        uint32_t word = le32_to_cpu(tiles[i]);
        uint32_t mask = (z_clear ? HTILE_Z_FIELDS : 0) |
                        (s_clear ? HTILE_S_FIELDS : 0);

        word = stencil ? (word & ~mask) | (expanded & mask) : expanded;
        tiles[i] = cpu_to_le32(word);
    }
    prospero_cp_mem_rw(cp, vmid, st->db_htile_base, tiles,
                       (uint64_t)ntiles * 4u, true);
    if (logged < 8u) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-cp: HTile fast clear applied to "
                      "%ux%u%s%s\n", width, height, z_clear ? " depth" : "",
                      s_clear ? " stencil" : "");
    }
}

static bool cp_settle_for_cpu(ProsperoGpuCp *cp, const char *fn, int line);

static int cp_draw(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                   uint32_t count, bool indexed, uint64_t index_addr)
{
    char err[160] = { 0 };
    static uint32_t draw_log_cnt;
    const char *skip = NULL;
    bool ok = true;

    g_auto(GpuFrameSpan) draw_span = { 0 };

    if (frame_enabled()) {
        CpVertexStage vertex;

        prospero_cp_vertex_stage(&q->st, &vertex);
        draw_span = gpu_frame_begin("draw", GPU_FRAME_SELF, vmid,
                                    q->st.ps_pgm_addr, vertex.pgm_addr,
                                    frame_queue(q));
    }
    prospero_capture_poll();
    if (prospero_capturing(vmid) &&
        prospero_capture_draw_begin(&q->st, count, indexed)) {
        if (!cp_settle_for_cpu(cp, __func__, __LINE__)) {
            return CP_FAULT;
        }
        prospero_capture_pass(cp, vmid);
    }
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
    {
        /* Each way of assembling primitives, once: which ones a title uses. */
        static uint32_t seen[32][2][4];
        uint32_t prim = q->st.vgt_prim_type & 31u;
        uint32_t *s = &seen[vmid & 31u][indexed ? 1 : 0][q->st.vgt_reset_en & 3u];

        if (!(*s & BIT(prim))) {
            *s |= BIT(prim);
            qemu_log_mask(LOG_UNIMP, "prospero-cp: PRIM vmid=%u prim=%u idx=%d "
                          "index-type=%u reset-en=%u reset=0x%x cnt=%u inst=%u "
                          "ps=0x%" PRIx64 "\n", vmid, prim, indexed,
                          q->st.vgt_index_type & 3u, q->st.vgt_reset_en,
                          q->st.vgt_reset_indx, count, q->st.num_instances,
                          q->st.ps_pgm_addr);
        }
    }
    cp->draws++;
    cp->vmid_draws[vmid & 31u]++;
    if (!count) {
        skip = "zero-count";
    } else {
        CpPipelineState own;
        const CpPipelineState *st = cp_depth_view(&q->st, &own);
        int64_t t;

        if (!qatomic_read(&q->reset_pending)) {
            cp_htile_clear(cp, st, vmid);
        }
        t = prospero_gpu_prof_now();
        cp_backend_enter(cp);
        if (qatomic_read(&q->reset_pending)) {
            skip = "reset";
        } else if (!cp_depth_expand(cp, st, vmid)) {
            snprintf(err, sizeof(err), "depth copy failed");
            ok = false;
        } else {
            ok = cp->backend->exec_draw(cp, vmid, st, count, indexed,
                                        index_addr, &skip, err, sizeof(err));
        }
        cp_backend_exit(cp);
        prospero_gpu_prof_add(PROSPERO_PROF_DRAW, t);
        if (!ok && cp_skip_bad_shader(cp, q, vmid, err)) {
            ok = true;
            skip = "bad-shader";
        }
    }
    if (prospero_capturing(vmid)) {
        prospero_capture_draw_end(&q->st, !ok ? "failed" :
                                  skip ? skip : "completed");
    }
    if (!ok) {
        cp->draw_failed++;
    } else if (skip) {
        cp->draw_skipped++;
    } else {
        cp->draw_completed++;
        cp->last_cb0[vmid & 31u] = q->st.cb[0].base;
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

static void cp_load_draw_sgpr(ProsperoGpuCp *cp, CpQueue *q, uint32_t loc,
                              uint32_t val)
{
    if (loc & 0xffffu) {
        cp_write_gc_reg(cp, q, 0x2c00u + (loc & 0xffffu), val);
    }
}

/*
 * Execute PKT3_DRAW_INDIRECT* / MULTI* directly on the host GPU when the
 * arguments or draw count are still pending in host VRAM/GPU-stores, avoiding
 * a mid-frame cs_wait() pipeline stall. Returns: 1 = done, 0 = read on CPU,
 * 2 = fatal fault.
 */
static uint32_t cp_draw_unread(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                               const ProsperoDrawIndirect *req)
{
    static int on = -1;
    uint32_t min_stride = req->indexed ? 20u : 16u;
    uint32_t stride = req->max_count > 1u ? req->stride : min_stride;
    uint64_t args_bytes;
    bool pending;
    char err[160] = { 0 };
    CpPipelineState own;
    const CpPipelineState *st;
    int rc;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_DRAW_INDIRECT"), "0") != 0;
    }
    if (!on || prospero_capturing(vmid) || !req->max_count ||
        !cp->backend || !cp->backend->exec_draw_indirect ||
        (req->args_va & 3u) || (req->count_va & 3u) ||
        stride < min_stride || (stride & 3u) || req->max_count > 4096u) {
        return 0;
    }
    args_bytes = (uint64_t)(req->max_count - 1u) * stride + min_stride;
    if (args_bytes > 256u * KiB) {
        static bool logged_big;
        if (!logged_big) {
            logged_big = true;
            qemu_log("prospero-cp: DRAW_INDIRECT skipped (args_bytes=%" PRIu64
                     " max=%u stride=%u)\n", args_bytes, req->max_count,
                     stride);
        }
        return 0;
    }
    pending = !prospero_cp_mem_arrived(cp, vmid, req->args_va, args_bytes,
                                       false) ||
              (req->count_va &&
               !prospero_cp_mem_arrived(cp, vmid, req->count_va, 4, false));
    if (!pending) {
        return 0;
    }
    st = cp_depth_view(&q->st, &own);
    if (!qatomic_read(&q->reset_pending)) {
        cp_htile_clear(cp, st, vmid);
    }
    {
        g_auto(GpuFrameSpan) draw_span =
            gpu_frame_begin("draw", GPU_FRAME_SELF, vmid, st->ps_pgm_addr,
                            st->vs_pgm_addr ? st->vs_pgm_addr : st->es_pgm_addr,
                            frame_queue(q));
        int64_t t = prospero_gpu_prof_now();

        cp_backend_enter(cp);
        if (qatomic_read(&q->reset_pending)) {
            rc = 1;
        } else if (!cp_depth_expand(cp, st, vmid)) {
            snprintf(err, sizeof(err), "depth copy failed");
            rc = -1;
        } else {
            rc = cp->backend->exec_draw_indirect(cp, vmid, st, req,
                                                 err, sizeof(err));
        }
        cp_backend_exit(cp);
        if (rc > 0) {
            prospero_gpu_prof_add(PROSPERO_PROF_DRAW, t);
            cp->draws++;
            cp->vmid_draws[vmid & 31u]++;
            cp->draw_completed++;
            cp->last_cb0[vmid & 31u] = q->st.cb[0].base;
            return 1;
        }
        if (rc < 0) {
            cp->draws++;
            cp->vmid_draws[vmid & 31u]++;
            cp->draw_failed++;
            q_fault(cp, q, err[0] ? err : "indirect draw failed");
            return 2;
        }
    }
    return 0;
}

/* Read <= 64 bytes of indirect draw args/count, trying targeted VRAM readback first. */
static bool cp_read_indirect_small(ProsperoGpuCp *cp, uint8_t vmid,
                                   uint64_t va, void *buf, uint32_t len)
{
    uint64_t pa;

    if (len > 0 && len <= 64u && !cp_pending_off &&
        qatomic_read(&cp_pending.n) && cp->backend &&
        cp->backend->read_small && ((va & 4095u) + len <= 4096u) &&
        prospero_cp_phys_at(cp, vmid, va, &pa) &&
        prospero_gpu_pending_hit(pa, len)) {
        bool ok;

        if (cp_in_backend) {
            ok = cp->backend->read_small(cp, pa, buf, len);
        } else {
            qatomic_inc(&cp->lock_wanted);
            qemu_mutex_lock(&cp->backend_lock);
            qatomic_dec(&cp->lock_wanted);
            cp_in_backend = true;
            ok = cp->backend->read_small(cp, pa, buf, len);
            cp_in_backend = false;
            qemu_mutex_unlock(&cp->backend_lock);
            cp_raise_given(cp);
        }
        if (ok) {
            return true;
        }
    }
    return prospero_cp_mem_rw(cp, vmid, va, buf, len, false);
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

    if (!cp_read_indirect_small(cp, vmid, args, a, n * 4u)) {
        return q_fault(cp, q, "indirect draw argument fault");
    }
    for (i = 0; i < n; i++) {
        a[i] = le32_to_cpu(a[i]);
    }
    if (prospero_capturing(vmid)) {
        prospero_capture_args(args, a, n);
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
                     q->st.index_base + (uint64_t)a[2] * prospero_cp_index_size(&q->st));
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
        g_auto(GpuFrameSpan) cs_span =
            gpu_frame_begin("cs", GPU_FRAME_SELF, vmid, q->st.cs_pgm_addr,
                            0, frame_queue(q));
        int64_t t = prospero_gpu_prof_now();

        cp->dispatch_queue = q;
        cp->dispatch_vmid = vmid;
        cp->dispatch_pgm = q->st.cs_pgm_addr;
        memcpy(cp->dispatch_dim, dim, sizeof(dim));
        cp->dispatch_start_us = g_get_monotonic_time();
        cp_backend_enter(cp);
        /* A device reset may have come while the lock was waited for. */
        ok = qatomic_read(&q->reset_pending) ||
             cp->backend->exec_cs(cp, vmid, &q->st, dim[0], dim[1], dim[2],
                                  err, sizeof(err));
        cp_backend_exit(cp);
        cp->dispatch_queue = NULL;
        prospero_gpu_prof_add(PROSPERO_PROF_CS, t);
        if (ok && !q->reset_pending && prospero_capturing(vmid) &&
            prospero_capture_dispatch(&q->st, dim) &&
            cp_settle_for_cpu(cp, __func__, __LINE__)) {
            prospero_capture_stored(cp, vmid);
        }
    }
    memcpy(q->st.cs_start, saved_start, sizeof(saved_start));
    return ok ? CP_OK : q_fault(cp, q, err);
}

static bool cp_flush_with(ProsperoGpuCp *cp, bool (*fl)(ProsperoGpuCp *cp),
                          const char *fn, int line);

/* perf-max: pending compute buffers go to memory before the CPU can be told. */
/*
 * Programs dispatched with counts from memory. The host GPU reads those itself
 * only once a program has shown that they are sane: too many groups would cost
 * the device, and there is nobody left to look at them.
 */
#define CP_INDIRECT_GROUPS 4096u        /* in each direction, or */
#define CP_INDIRECT_TOTAL  65535u       /* together: RE3 has rows of 16200 */
#define CP_INDIRECT_RUNS   4

static int *cp_indirect_runs(const CpQueue *q)
{
    static struct {
        uint64_t pgm;
        int runs;
    } seen[256];
    uint32_t i = (q->st.cs_pgm_addr >> 8) % ARRAY_SIZE(seen);

    if (seen[i].pgm != q->st.cs_pgm_addr) {
        seen[i].pgm = q->st.cs_pgm_addr;
        seen[i].runs = 0;
    }
    return &seen[i].runs;
}

static void cp_dispatch_read(ProsperoGpuCp *cp, const CpQueue *q,
                             const uint32_t dims[3])
{
    int *runs = cp_indirect_runs(q);
    uint32_t most = MAX(MAX(dims[0], dims[1]), dims[2]);

    if (most > CP_INDIRECT_TOTAL ||
        (most > CP_INDIRECT_GROUPS &&
         (uint64_t)dims[0] * dims[1] * dims[2] > CP_INDIRECT_TOTAL)) {
        *runs = INT_MIN / 2;
    } else {
        *runs += *runs < INT_MAX;
    }
}

/*
 * A dispatch whose group counts the host GPU has yet to write. RE3 waited 10
 * to 13 ms for them once a frame. 1: done, 0: read them, 2: failed.
 */
static uint32_t cp_dispatch_unread(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                                   uint64_t args, uint32_t init)
{
    static int on = -1;
    uint32_t saved_start[3];
    char err[160] = { 0 };
    int rc;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_CS_INDIRECT"), "0") != 0;
    }
    if (!on || prospero_capturing(vmid) ||
        !cp->backend || !cp->backend->exec_cs_indirect || (args & 3u) ||
        /* COMPUTE_SHADER_EN alone, no thread counts, no partial groups */
        (init & (1u | 2u | BIT(5))) != 1u ||
        (!(init & BIT(2)) &&
         (q->st.cs_start[0] | q->st.cs_start[1] | q->st.cs_start[2])) ||
        *cp_indirect_runs(q) < CP_INDIRECT_RUNS ||
        prospero_cp_mem_arrived(cp, vmid, args, 12, false)) {
        return 0;
    }
    memcpy(saved_start, q->st.cs_start, sizeof(saved_start));
    memset(q->st.cs_start, 0, sizeof(q->st.cs_start));
    q->st.cs_dispatch_initiator = init;
    {
        g_auto(GpuFrameSpan) cs_span =
            gpu_frame_begin("cs", GPU_FRAME_SELF, vmid, q->st.cs_pgm_addr,
                            0, frame_queue(q));

        cp->dispatch_queue = q;
        cp->dispatch_vmid = vmid;
        cp->dispatch_pgm = q->st.cs_pgm_addr;
        memset(cp->dispatch_dim, 0, sizeof(cp->dispatch_dim));
        cp->dispatch_start_us = g_get_monotonic_time();
        cp_backend_enter(cp);
        rc = q->reset_pending ? 1 :
             cp->backend->exec_cs_indirect(cp, vmid, &q->st, args, err,
                                           sizeof(err));
        cp_backend_exit(cp);
        cp->dispatch_queue = NULL;
    }
    memcpy(q->st.cs_start, saved_start, sizeof(saved_start));
    if (rc > 0) {
        cp->dispatches++;
        cp->vmid_dispatches[vmid & 31u]++;
    } else if (rc < 0) {
        q_fault(cp, q, err);
    }
    return rc < 0 ? 2u : (uint32_t)rc;
}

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

/* True: the interrupt is still to be sent, prospero_gpu_ih_notify(). */
static bool cp_post_eop(ProsperoGpuCp *cp, const CpQueue *q, uint8_t vmid,
                        uint32_t context)
{
    /* GFX10 EOP ring_id: pipe[1:0], me[3:2], queue[6:4]. */
    uint8_t ring_id = (uint8_t)((q->pipe & 3u) | ((q->me & 3u) << 2) |
                                ((q->queue & 7u) << 4));
    bool msi = false;

    prospero_gpu_ih_post(cp->eng, IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP_DONE,
                         ring_id, vmid, context, &msi);
    PROSPERO_TL("eop", cp_tl_queue(q), vmid);
    qatomic_inc(&cp->eop_irqs);
    return msi;
}

static void cp_raise_eop(ProsperoGpuCp *cp, const CpQueue *q, uint8_t vmid,
                         uint32_t context)
{
    bool was = cp_walk_bql_lock(cp);

    if (cp_post_eop(cp, q, vmid, context)) {
        prospero_gpu_ih_notify(cp->eng);
    }
    cp_walk_bql_unlock(cp, was);
}

/* Keep what follows in every open stream; words already kept stay as is. */
static void cp_fetch_ahead(ProsperoGpuCp *cp, CpQueue *q)
{
    for (unsigned i = 0; i < q->ib_depth; i++) {
        const CpIb *ib = &q->ib[i];
        CpAhead *a = &q->ahead[i];
        uint32_t n = MIN(ib->size - ib->rp, CP_AHEAD_WORDS), have = 0;

        if (a->n && ib->rp >= a->from && ib->rp < a->from + a->n) {
            have = MIN(n, a->from + a->n - ib->rp);
            if (have >= MIN(n, 256u)) {
                continue;
            }
            memmove(a->w, a->w + (ib->rp - a->from), have * 4u);
        }
        a->from = ib->rp;
        a->n = have;
        /* A page at a time: the stream may end just before an unmapped one. */
        while (a->n < n) {
            uint64_t va = ib->base + (uint64_t)(ib->rp + a->n) * 4u;
            uint32_t run = MIN(n - a->n, (uint32_t)((4096u - (va & 4095u)) / 4u));

            if (!prospero_cp_mem_rw(cp, ib->vmid, va, a->w + a->n, run * 4u,
                                    false)) {
                break;
            }
            a->n += run;
        }
    }
}

static inline uint32_t pm4_packet_words(uint32_t hdr)
{
    uint32_t ptype = hdr >> 30;

    if (ptype == 3u) {
        uint32_t count = (hdr >> 16) & 0x3fffu;

        return (count == 0x3fffu && ((hdr >> 8) & 0xffu) == PKT3_NOP)
               ? 1u : count + 2u;
    }
    return 1u;
}

/* The kept words at `pos`, or 0. Says so when the guest has replaced them. */
static uint32_t cp_take_ahead(ProsperoGpuCp *cp, CpQueue *q,
                              unsigned level, uint32_t pos, uint32_t *w,
                              uint32_t max)
{
    CpAhead *a = &q->ahead[level];
    const CpIb *ib = &q->ib[level];
    static int check_ahead = -1;
    static uint32_t logged;
    uint32_t n, want, now, hdr;

    if (!a->n) {
        return 0;
    }
    if (pos < a->from || pos >= a->from + a->n) {
        a->n = 0;
        return 0;
    }
    hdr = le32_to_cpu(a->w[pos - a->from]);
    want = pm4_packet_words(hdr);
    n = MIN(MIN(want, max), a->from + a->n - pos);
    memcpy(w, a->w + (pos - a->from), n * 4u);
    if (check_ahead < 0) {
        check_ahead = g_strcmp0(getenv("PROSPERO_CP_CHECK_AHEAD"), "1") == 0;
    }
    if (check_ahead && logged < 32u && qemu_loglevel_mask(LOG_UNIMP) &&
        prospero_cp_mem_rw(cp, ib->vmid, ib->base + (uint64_t)pos * 4u, &now, 4,
                           false) && now != w[0]) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: %s%u.%u.%u stream reused "
                      "behind its signal: vmid=%u base=0x%" PRIx64 " dw=%u "
                      "pos=%u kept=0x%08x now=0x%08x\n",
                      q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                      ib->vmid, ib->base, ib->size, pos, le32_to_cpu(w[0]),
                      le32_to_cpu(now));
    }
    return n;
}

/*
 * perf-max: a signal goes behind the work it stands for, instead of the CP
 * waiting for the host GPU there. In a level of RE3 that wait took 110 ms of
 * a frame, nearly always with more work ready. Only on the GPU thread, which
 * gives them when they are due (cp_finish). PROSPERO_GPU_LATE_SIGNAL=0 waits.
 */
static bool cp_late_signals(ProsperoGpuCp *cp)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("PROSPERO_GPU_LATE_SIGNAL");
        const char *f = getenv("PROSPERO_VK_LAZY_WB");
        on = !(e && e[0] == '0') && !(f && !strcmp(f, "fence"));
    }
    return on && cp->threaded && cp_gpu_thread && cp->backend &&
           cp->backend->signal;
}

static bool cp_queue_signal(ProsperoGpuCp *cp, const ProsperoGpuSignal *sig)
{
    CpQueue *q = sig->queue;
    bool ok;

    if (!cp_late_signals(cp) ||
        !qatomic_read(&prospero_gpu_buffers_pending)) {
        gpu_frame_mark("signal-now", sig->addr, 1, sig->data_sel,
                       sig->int_sel);
        return false;
    }
    /* First: the backend may give it before it returns. */
    qemu_spin_lock(&cp->signal_lock);
    g_array_append_vals(cp->signals, sig, 1);
    qemu_spin_unlock(&cp->signal_lock);
    cp_backend_enter(cp);
    ok = !qatomic_read(&q->reset_pending) && cp->backend->signal(cp, sig);
    if (!ok) {
        qemu_spin_lock(&cp->signal_lock);
        g_array_set_size(cp->signals, cp->signals->len - 1u);
        qemu_spin_unlock(&cp->signal_lock);
    }
    cp_backend_exit(cp);
    return ok;
}

static bool cp_signal_later(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                            uint32_t data_sel, uint32_t int_sel,
                            uint64_t addr, uint64_t val, uint32_t context)
{
    ProsperoGpuSignal sig = {
        .queue = q, .addr = addr, .val = val, .data_sel = data_sel,
        .int_sel = int_sel, .context = context, .vmid = vmid,
    };

    return data_sel <= 4u && cp_queue_signal(cp, &sig);
}

/* A packet that only writes a few dwords of memory: which, and where. */
bool prospero_cp_packet_small_write(const uint32_t *w, uint32_t nwords,
                                    ProsperoGpuSignal *sig)
{
    uint32_t i, n;

    if (nwords < 5u || (w[0] & 1u)) {           /* predicated */
        return false;
    }
    switch ((w[0] >> 8) & 0xffu) {
    case PKT3_WRITE_DATA: {
        uint32_t dst = (w[1] >> 8) & 0xfu;

        n = nwords - 4u;
        if ((dst != 1u && dst != 2u && dst != 5u) || (w[1] & BIT(15)) ||
            n > PROSPERO_SIGNAL_DWORDS) {
            return false;
        }
        sig->addr = make_u64(w[2] & ~3u, w[3]);
        memcpy(sig->data, w + 4, n * 4u);
        break;
    }
    case PKT3_DMA_DATA: {
        uint32_t dst = nwords >= 7u ? (w[1] >> 20) & 3u : 1u;
        uint32_t bytes = nwords >= 7u ? w[6] & 0x3ffffffu : 0;

        /* A fill of memory; no register space, nor one address again. */
        if (((w[1] >> 29) & 3u) != 2u || (dst != 0u && dst != 3u) ||
            !bytes || bytes > PROSPERO_SIGNAL_DWORDS * 4u || (bytes & 3u) ||
            (w[4] & 3u) || (w[6] & (BIT(27) | BIT(29)))) {
            return false;
        }
        n = bytes / 4u;
        sig->addr = make_u64(w[4], w[5]);
        for (i = 0; i < n; i++) {
            sig->data[i] = w[2];
        }
        break;
    }
    default:
        return false;
    }
    sig->data_sel = PROSPERO_SIGNAL_DATA;
    sig->ndata = n;
    return true;
}

/*
 * perf-max: such a write joins the results it comes after. A guest CPU that
 * polls it finds them in memory, and what reads it on the GPU asks for it, as
 * for any pending range.
 */
static bool cp_write_later(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                           const uint32_t *w, uint32_t nwords, int *rc)
{
    ProsperoGpuSignal sig = { .queue = q, .vmid = vmid };

    if (!cp_late_signals(cp) ||
        !qatomic_read(&prospero_gpu_buffers_pending) ||
        !prospero_cp_packet_small_write(w, nwords, &sig)) {
        return false;
    }
    *rc = CP_OK;
    if (!prospero_gpu_cp_settle_at(cp, __func__, __LINE__)) {
        *rc = CP_FAULT;
        return true;
    }
    if (q->reset_pending) {
        return true;
    }
    if (!cp_queue_signal(cp, &sig)) {
        return false;
    }
    if (((w[0] >> 8) & 0xffu) == PKT3_DMA_DATA) {
        cp->dma_ops++;
    }
    return true;
}

uint32_t prospero_gpu_signal_bytes(const ProsperoGpuSignal *sig)
{
    static const uint8_t bytes[5] = { 0, 4, 8, 8, 8 };

    return sig->data_sel == PROSPERO_SIGNAL_DATA ? sig->ndata * 4u
           : sig->data_sel < ARRAY_SIZE(bytes) ? bytes[sig->data_sel] : 0;
}

static bool cp_signal_write(ProsperoGpuCp *cp, uint8_t vmid,
                            uint32_t data_sel, uint64_t addr, uint64_t val)
{
    switch (data_sel) {
    case 1:
        return prospero_cp_write_u32(cp, vmid, addr, (uint32_t)val);
    case 2:
        return prospero_cp_write_u64(cp, vmid, addr, val);
    case 3:                                  /* GPU clock */
    case 4:                                  /* CP perf counter */
        return prospero_cp_write_u64(cp, vmid, addr, prospero_gpu_clock());
    default:                                 /* no data */
        return true;
    }
}

/* Backend lock held, perhaps not the BQL. */
void prospero_gpu_cp_signal_done(ProsperoGpuCp *cp,
                                 const ProsperoGpuSignal *sig,
                                 ProsperoSignalEnd end)
{
    CpGiven given = { .sig = *sig, .failed = end == PROSPERO_SIGNAL_FAILED };

    if (end == PROSPERO_SIGNAL_GIVE && sig->written) {
        /* Something newer may be there by now. */
    } else if (end == PROSPERO_SIGNAL_GIVE &&
               sig->data_sel == PROSPERO_SIGNAL_DATA) {
        uint32_t le[PROSPERO_SIGNAL_DWORDS], i;

        for (i = 0; i < sig->ndata; i++) {
            le[i] = cpu_to_le32(sig->data[i]);
        }
        given.failed = !prospero_cp_mem_rw(cp, sig->vmid, sig->addr, le,
                                           sig->ndata * 4u, true);
    } else if (end == PROSPERO_SIGNAL_GIVE &&
               !cp_signal_write(cp, sig->vmid, sig->data_sel, sig->addr,
                                sig->val)) {
        given.failed = true;
    }
    qemu_spin_lock(&cp->signal_lock);
    g_array_remove_index(cp->signals, 0);
    if (end == PROSPERO_SIGNAL_DROP) {
        /* It never happened. */
    } else if (given.failed || sig->int_sel == 1u || sig->int_sel == 2u) {
        g_array_append_val(cp->given, given);
        if (given.failed) {
            qatomic_set(&cp->to_stop, true);
        }
        qatomic_set(&cp->to_raise, true);
    } else {
        /* It is in memory, and that is all: no reason to take the BQL. */
        qatomic_inc(&cp->ngiven);
    }
    qemu_spin_unlock(&cp->signal_lock);
    qatomic_dec(&prospero_gpu_signals_pending);
}

/*
 * Interrupts of the signals given, by whoever comes first. Failures only with
 * the BQL: false if there is one and `bql` is not set.
 */
static bool cp_raise_all(ProsperoGpuCp *cp, bool bql)
{
    g_autoptr(GArray) given = NULL;
    uint32_t i, msi = 0;

    qemu_mutex_lock(&cp->raise_lock);
    qemu_spin_lock(&cp->signal_lock);
    if (!bql && qatomic_read(&cp->to_stop)) {
        qemu_spin_unlock(&cp->signal_lock);
        qemu_mutex_unlock(&cp->raise_lock);
        return false;
    }
    given = g_steal_pointer(&cp->given);
    cp->given = g_array_new(false, false, sizeof(CpGiven));
    qatomic_set(&cp->to_raise, false);
    qatomic_set(&cp->to_stop, false);
    qemu_spin_unlock(&cp->signal_lock);
    for (i = 0; i < given->len; i++) {
        const CpGiven *g = &g_array_index(given, CpGiven, i);
        CpQueue *q = g->sig.queue;

        qatomic_inc(&cp->ngiven);
        if (g->failed) {
            q_note_err(cp, q, "end-of-pipe work or fence write failed");
        } else if (g->sig.int_sel == 1u || g->sig.int_sel == 2u) {
            msi += cp_post_eop(cp, q, g->sig.vmid, g->sig.context);
        }
    }
    qemu_mutex_unlock(&cp->raise_lock);
    while (msi--) {
        prospero_gpu_ih_notify(cp->eng);
    }
    return true;
}

static void cp_raise_given(ProsperoGpuCp *cp)
{
    if (likely(!qatomic_read(&cp->to_raise))) {
        return;
    }
    if (!bql_locked()) {
        qemu_event_set(&cp->kick);      /* the GPU thread does it */
        return;
    }
    cp_raise_all(cp, true);
}

/*
 * GPU thread, between two packets: raise what was given before going on. That
 * takes no BQL, for which the queue waited 9 ms a frame in RE3. It does take
 * it after a failure, as the queue then has to stop before its next packet,
 * and when somebody who has it waits for the backend: nothing else would let
 * them in before the end of the walk. PROSPERO_CP_RAISE_ALONE=0: always.
 */
static void cp_raise_soon(ProsperoGpuCp *cp)
{
    if (cp->raise_alone && cp_walk_unlocked &&
        !qatomic_read(&cp->lock_wanted)) {
        bool done;

        cp_walk_unlocked = false;
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
        done = cp_raise_all(cp, false);
        qemu_mutex_lock(&cp->backend_lock);
        cp_in_backend = true;
        cp_walk_unlocked = true;
        if (done) {
            return;
        }
    }
    cp_walk_bql_unlock(cp, cp_walk_bql_lock(cp));
}

bool prospero_gpu_cp_kicked(ProsperoGpuCp *cp)
{
    return qatomic_read(&cp->kick_pending) &&
           !qatomic_read(&cp->checkpoint_frozen);
}

/*
 * What a held signal will leave at `addr`. For the CP it is there: whatever
 * follows runs, and touches memory, behind the same work. The CPU learns
 * nothing from that, as a packet that writes memory waits for all of it.
 */
static bool cp_signal_ahead(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                            bool wide, uint64_t *val)
{
    uint32_t i, size = wide ? 8u : 4u;
    bool found = false;

    if (likely(!qatomic_read(&prospero_gpu_signals_pending))) {
        return false;
    }
    qemu_spin_lock(&cp->signal_lock);
    for (i = cp->signals->len; i && !found; i--) {
        const ProsperoGpuSignal *s = &g_array_index(cp->signals,
                                                    ProsperoGpuSignal, i - 1u);

        uint64_t end = s->addr + prospero_gpu_signal_bytes(s);
        uint32_t at = (addr - s->addr) / 4u, w[2];

        if (s->vmid != vmid || addr >= end || addr + size <= s->addr) {
            continue;
        }
        /* The newest that touches it, or memory once that is given. */
        if (addr < s->addr || addr + size > end || ((addr - s->addr) & 3u) ||
            s->data_sel == 3u || s->data_sel == 4u) {
            break;
        }
        if (s->data_sel == PROSPERO_SIGNAL_DATA) {
            w[0] = s->data[at];
            w[1] = wide ? s->data[at + 1u] : 0;
        } else {
            w[0] = (uint32_t)(s->val >> (32u * at));
            w[1] = wide ? (uint32_t)(s->val >> 32) : 0;
        }
        *val = make_u64(w[0], w[1]);
        found = true;
    }
    qemu_spin_unlock(&cp->signal_lock);
    return found;
}

/* A queue is taken away, or its work forgotten: the guest gets what is due. */
static void cp_drain_signals(ProsperoGpuCp *cp)
{
    if (qatomic_read(&prospero_gpu_signals_pending)) {
        cp_store_buffers_at(cp, __func__, __LINE__);
    }
}

static int cp_end_of_pipe(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                          uint32_t data_sel, uint32_t int_sel,
                          uint64_t addr, uint64_t val, uint32_t context)
{
    bool ok = true;

    if (cp_late_signals(cp)) {
        if (!prospero_gpu_cp_settle_at(cp, __func__, __LINE__)) {
            return CP_FAULT;
        }
        if (q->reset_pending) {
            return CP_OK;
        }
        cp_fetch_ahead(cp, q);
        if (cp_signal_later(cp, q, vmid, data_sel, int_sel, addr, val,
                            context)) {
            return CP_OK;
        }
    }
    if (!cp_settle_for_cpu(cp, __func__, __LINE__)) {
        return CP_FAULT;
    }
    if (q->reset_pending) {
        return CP_OK;               /* no fence for work that was dropped */
    }
    cp_fetch_ahead(cp, q);
    switch (data_sel) {
    case 0:                                  /* no data */
    case 1:
    case 2:
    case 3:
    case 4:
        ok = cp_signal_write(cp, vmid, data_sel, addr, val);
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
        if (q->reset_pending) {
            return CP_OK;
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
        for (i = 0; !q->reset_pending && i < n; i++) {
            if (!prospero_cp_write_u64(cp, vmid, addr + i * 8u, BIT_ULL(63))) {
                return q_fault(cp, q, "EVENT_WRITE statistics fault");
            }
        }
    }
    return CP_OK;
}

/*
 * 13.20 GFX ring, INDIRECT_BUFFER control (VMID << 24) | 0xa01fff.
 * The ring VM owns the descriptor queue. The selected VM owns both PM4
 * streams. The queue indices and record layout are inferred from live
 * submissions, including repeated use of the same list address.
 * Observed layout: 16-byte header with consumer/producer indices, then
 * five 16-byte slots per submission. The header is outside the 0x1fff
 * slots. A record starting at 0x1ffe continues at slot zero and ends at 4.
 */
#define CP_GFX_LIST_SLOTS 0x1fffu

static int cp_request_ib_list(ProsperoGpuCp *cp, CpQueue *q, uint64_t base,
                              uint8_t vmid)
{
    static const uint32_t empty[4] = { 0 };
    static const uint32_t end[4] = { 0, 0, UINT32_MAX, 0 };
    uint32_t head, tail, available, first, slots[5][4];
    CpIb streams[2];

    if (base >> 48 || (base & 15) ||
        !prospero_cp_read_u32(cp, 0, base, &head) ||
        !prospero_cp_read_u32(cp, 0, base + 4, &tail) ||
        head >= CP_GFX_LIST_SLOTS || tail >= CP_GFX_LIST_SLOTS) {
        return q_fault(cp, q, "invalid GFX IB list");
    }
    /* A doorbell can precede publication. Retry the same ring packet. */
    available = (tail + CP_GFX_LIST_SLOTS - head) % CP_GFX_LIST_SLOTS;
    if (available < ARRAY_SIZE(slots)) {
        q->wait_value = available;
        return CP_WAIT;
    }
    first = MIN(CP_GFX_LIST_SLOTS - head, ARRAY_SIZE(slots));
    if (!prospero_cp_mem_rw(cp, 0, base + (head + 1) * sizeof(slots[0]),
                            slots, first * sizeof(slots[0]), false) ||
        (first < ARRAY_SIZE(slots) &&
         !prospero_cp_mem_rw(cp, 0, base + sizeof(slots[0]), slots + first,
                             sizeof(slots) - first * sizeof(slots[0]), false))) {
        return q_fault(cp, q, "GFX IB list read fault");
    }
    if (memcmp(slots[0], empty, sizeof(empty)) ||
        memcmp(slots[2], empty, sizeof(empty)) ||
        memcmp(slots[4], end, sizeof(end))) {
        return q_fault(cp, q, "unsupported GFX IB list record");
    }
    for (unsigned i = 0; i < ARRAY_SIZE(streams); i++) {
        const uint32_t *d = slots[2 * i + 1];
        uint64_t addr = ldq_le_p(d);
        uint32_t size = le32_to_cpu(d[2]);

        if (addr >> 48 || (addr & 3) || !size || size > MAX_IB_DWORDS || d[3]) {
            return q_fault(cp, q, "invalid GFX IB list stream");
        }
        streams[i] = (CpIb) { .base = addr, .size = size, .vmid = vmid };
    }
    q->list_base = base;
    q->list_end = (head + ARRAY_SIZE(slots)) % CP_GFX_LIST_SLOTS;
    q->list_active = true;
    q->list_body = streams[1];
    q->ib_next = streams[0];
    q->ib_chain = false;
    q->ib_request = true;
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

/* A queue found what it waits for: a signal, if a vCPU may have written it. */
static void cp_note_waited(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va)
{
    hwaddr xlat, rem = 4;
    uint64_t pa, avail;
    MemoryRegion *mr;
    bool wrote = true;

    if (!prospero_dirty_ops) {
        return;
    }
    if ((cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u) &&
        cp_translate_leaf(cp, vmid, va, false, &pa, &avail)) {
        RCU_READ_LOCK_GUARD();
        mr = address_space_translate(&address_space_memory, pa, &xlat, &rem,
                                     false, MEMTXATTRS_UNSPECIFIED);
        wrote = !memory_region_is_ram(mr) ||
                prospero_dirty_ops->waited(mr, xlat, pa);
    }
    if (wrote) {
        cp_signalled();
    }
}

static int cp_wait_reg_mem(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                           const uint32_t *w, uint32_t nwords, bool wide)
{
    uint32_t func, mem_space, operation;
    uint64_t val = 0, ref, mask;
    bool ahead = false;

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

        ahead = cp_signal_ahead(cp, vmid, addr, wide, &val);
        if (ahead) {
            v32 = (uint32_t)val;
        } else if (wide ? !cp_read_u64(cp, vmid, addr, &val)
                        : !prospero_cp_read_u32(cp, vmid, addr, &v32)) {
            return q_fault(cp, q, "WAIT_REG_MEM DMA read fault");
        }
        if (!wide) {
            val = v32;
        }
    }
    if (cp_eval_cmp(func, val & mask, ref)) {
        /* Or another queue did, which may have seen more than this one. */
        if (cp_gpu_thread && prospero_dirty_ops) {
            prospero_dirty_ops->join();
        }
        if (mem_space && !ahead) {
            cp_note_waited(cp, vmid, make_u64(w[2] & ~3u, w[3]));
        }
        return CP_OK;
    }
    q->wait_value = val;
    return CP_WAIT;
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
    case PKT3_DRAW_INDEX_MULTI_INST:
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
    case PKT3_EVENT_WRITE:
        /*
         * PIXEL_PIPE_STAT_CONTROL: which counters to use, not an address. RE3
         * and the shell send some twenty a frame, and each waited for the host.
         */
        return nwords >= 4u && (w[1] & 0x3fu) == 0x38u;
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
    /* What these read asks for the results it needs (cp_fetch_pending). */
    case PKT3_COND_EXEC:
    case PKT3_DRAW_INDIRECT:
    case PKT3_DRAW_INDEX_INDIRECT:
    case PKT3_DRAW_INDIRECT_MULTI:
    case PKT3_DRAW_INDEX_INDIRECT_MULTI:
    /* Neither memory nor anything the CPU sees. */
    case PKT3_GFX_PIPE_LOCK:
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

/*
 * An indirect draw whose arguments lie elsewhere is a draw like any other. In
 * RE3 28 of them a frame had the targets put aside, which waited for all that
 * was drawn before.
 */
static bool cp_indirect_keeps_targets(ProsperoGpuCp *cp, const CpQueue *q,
                                      uint8_t vmid, const uint32_t *w,
                                      uint32_t nwords)
{
    uint64_t args, len = 20u;

    if (!cp_dispatch_keeps_targets() || !cp->backend || !cp->backend->bound ||
        nwords < 5u || (w[0] & 1u)) {
        return false;
    }
    args = q->st.base_addr + w[1];
    switch ((w[0] >> 8) & 0xffu) {
    case PKT3_DRAW_INDIRECT:
    case PKT3_DRAW_INDEX_INDIRECT:
        break;
    case PKT3_DRAW_INDIRECT_MULTI:
    case PKT3_DRAW_INDEX_INDIRECT_MULTI:
        if (nwords < 10u ||
            ((w[4] & BIT(30)) &&
             cp->backend->bound(cp, vmid, make_u64(w[6] & ~3u, w[7]), 4u))) {
            return false;
        }
        len += (uint64_t)MIN(w[5], 4096u) * w[8];
        break;
    default:
        return false;
    }
    return !cp->backend->bound(cp, vmid, args, len);
}

/* Return CP_OK, CP_WAIT (retry this packet later) or CP_FAULT. */
static int cp_exec_pkt3(ProsperoGpuCp *cp, CpQueue *q, uint8_t vmid,
                        const uint32_t *w, uint32_t nwords, unsigned depth)
{
    uint32_t hdr = w[0];
    uint32_t op = (hdr >> 8) & 0xffu;
    static uint32_t pkt_trace_cnt;
    int done;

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
    if (cp_write_later(cp, q, vmid, w, nwords, &done)) {
        return done;
    }
    if (op == PKT3_EVENT_WRITE && nwords >= 4u) {
        gpu_frame_mark("event-write", w[1], make_u64(w[2], w[3]), vmid, nwords);
    }
    if (!prospero_cp_packet_keeps_buffers(w, nwords) &&
        !((op == PKT3_RELEASE_MEM || op == PKT3_EVENT_WRITE_EOP ||
           op == PKT3_COPY_DATA) && cp_late_signals(cp)) &&
        !cp_store_buffers_at(cp, "pkt3-op", (int)op)) {
        return CP_FAULT;
    }
    if (!prospero_cp_packet_keeps_targets(w, nwords) &&
        !(op == PKT3_DISPATCH_DIRECT && cp_dispatch_keeps_targets()) &&
        !cp_indirect_keeps_targets(cp, q, vmid, w, nwords) &&
        !prospero_gpu_cp_settle_at(cp, "pkt3-op", (int)op)) {
        return CP_FAULT;
    }
    /* A device reset may have come meanwhile: the packet is gone with it. */
    if (q->reset_pending) {
        return CP_OK;
    }

    /* Header bit 0: packet is predicated. */
    if ((hdr & 1u) && !cp_predicate_passes(cp, q, vmid)) {
        return CP_OK;
    }

    switch (op) {
    case PKT3_NOP:
    case PKT3_CONTEXT_CONTROL:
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

    case PKT3_PFP_SYNC_ME:            /* what follows may just be written */
        q_forget_ahead(q);
        return CP_OK;

    case PKT3_REWIND:
        /* The CP re-reads this packet until software sets VALID. */
        q_forget_ahead(q);
        q->wait_value = nwords >= 2 ? w[1] : 0;
        return (nwords >= 2 && !(w[1] >> 31)) ? CP_WAIT : CP_OK;

    case PKT3_SET_BASE:
        if (nwords >= 4 && (w[1] & 0xfu) == 1u) {
            /* Patch table bases are banked by SET_BASE.SHADER_TYPE. */
            uint64_t addr = make_u64(w[2] & ~7u, w[3] & 0xffffu);
            if (w[0] & 2u) {
                q->st.cs_base_addr = addr;
            } else {
                q->st.base_addr = addr;
            }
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
                q->wait_value = v;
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
            q->wait_value = cur;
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
            /* The dispatch itself can have SHADER_TYPE clear. */
            addr = q->st.cs_base_addr + w[1];
            init = w[2];
        }
        i = cp_dispatch_unread(cp, q, vmid, addr, init);
        if (i) {
            return i == 1u ? CP_OK : CP_FAULT;
        }
        for (i = 0; i < 3u; i++) {
            if (!prospero_cp_read_u32(cp, vmid, addr + i * 4u, &dims[i])) {
                return q_fault(cp, q, "DISPATCH_INDIRECT DMA read fault");
            }
        }
        cp_dispatch_read(cp, q, dims);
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
                       (uint64_t)w[2] * prospero_cp_index_size(&q->st));

    case PKT3_DRAW_INDEX_MULTI_INST: {
        /*
         * DRAW_INDEX_2 with an instance count of its own: instances, two words
         * of an object ID table (not modelled), most indices, index address,
         * indices, draw initiator. Layout as KytyPS5 reads it (pm4Handlers.cpp,
         * CpOpDrawIndexMultiInst, commit d3e3251); AMD publishes none.
         */
        uint32_t saved = q->st.num_instances;
        int rc;

        if (nwords < 9) {
            return q_fault(cp, q, "DRAW_INDEX_MULTI_INST packet too short");
        }
        if (!w[1]) {
            return CP_OK;
        }
        q->st.num_instances = w[1];
        rc = cp_draw(cp, q, vmid, MIN(w[7], w[4] ? w[4] : w[7]), true,
                     make_u64(w[5], w[6]));
        q->st.num_instances = saved;
        return rc;
    }

    case PKT3_DRAW_INDIRECT:
    case PKT3_DRAW_INDEX_INDIRECT: {
        ProsperoDrawIndirect req;
        uint32_t urc;

        if (nwords < 5) {
            return q_fault(cp, q, "DRAW_INDIRECT packet too short");
        }
        req = (ProsperoDrawIndirect){
            .args_va = q->st.base_addr + w[1],
            .count_va = 0,
            .max_count = 1u,
            .stride = op == PKT3_DRAW_INDEX_INDIRECT ? 20u : 16u,
            .vtx_loc = w[2],
            .inst_loc = w[3],
            .draw_loc = 0,
            .indexed = op == PKT3_DRAW_INDEX_INDIRECT,
        };
        urc = cp_draw_unread(cp, q, vmid, &req);
        if (urc) {
            return urc == 1u ? CP_OK : CP_FAULT;
        }
        return cp_draw_indirect_one(cp, q, vmid, q->st.base_addr + w[1],
                                    op == PKT3_DRAW_INDEX_INDIRECT,
                                    w[2], w[3]);
    }

    case PKT3_DRAW_INDIRECT_MULTI:
    case PKT3_DRAW_INDEX_INDIRECT_MULTI: {
        ProsperoDrawIndirect req;
        uint32_t count, stride, i, urc;
        if (nwords < 10) {
            return q_fault(cp, q, "DRAW_INDIRECT_MULTI packet too short");
        }
        count = w[5];
        stride = w[8];
        req = (ProsperoDrawIndirect){
            .args_va = q->st.base_addr + w[1],
            .count_va = (w[4] & BIT(30)) ? make_u64(w[6] & ~3u, w[7]) : 0,
            .max_count = count,
            .stride = stride,
            .vtx_loc = w[2],
            .inst_loc = w[3],
            .draw_loc = (w[4] & BIT(31)) ? (w[4] & 0xffffu) : 0,
            .indexed = op == PKT3_DRAW_INDEX_INDIRECT_MULTI,
        };
        urc = cp_draw_unread(cp, q, vmid, &req);
        if (urc) {
            return urc == 1u ? CP_OK : CP_FAULT;
        }
        if (w[4] & BIT(30)) {                 /* count comes from memory */
            uint32_t mem_count = 0;
            if (!cp_read_indirect_small(cp, vmid,
                                        make_u64(w[6] & ~3u, w[7]),
                                        &mem_count, 4)) {
                return q_fault(cp, q, "DRAW_INDIRECT_MULTI count fault");
            }
            mem_count = le32_to_cpu(mem_count);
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

    case PKT3_GET_LOD_STATS: {
        /*
         * A report of the mip levels textures were sampled at: the buffer's
         * bytes, its address (64-byte aligned), control. Layout as KytyPS5
         * reads it (pm4Handlers.cpp, CpOpGetLodStats, commit d3e3251); AMD
         * publishes none. No statistics are collected here: the report is
         * complete, and every slot says mip 0 was reached, so that a
         * streaming title does not drop detail.
         */
        uint32_t report[16 + 2 * 256] = { 0 };
        uint32_t size, slots, i;
        uint64_t addr;

        if (nwords < 5) {
            return q_fault(cp, q, "GET_LOD_STATS packet too short");
        }
        size = w[1];
        addr = make_u64(w[2] & ~63u, w[3]);
        if (!addr || size < 64u) {
            return CP_OK;
        }
        if (!cp_settle_for_cpu(cp, __func__, __LINE__)) {
            return CP_FAULT;
        }
        if (q->reset_pending) {
            return CP_OK;
        }
        slots = MIN((size - 64u) / 8u, 256u);
        for (i = 0; i < slots; i++) {
            report[16u + 2u * i] = cpu_to_le32(i << 24);
        }
        /* The word that says "complete" goes last. */
        if (!prospero_cp_mem_rw(cp, vmid, addr + 4u, report + 1,
                                60u + slots * 8u, true) ||
            !prospero_cp_write_u32(cp, vmid, addr, 1u)) {
            return q_fault(cp, q, "GET_LOD_STATS write fault");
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
        if (op == PKT3_INDIRECT_BUFFER && !depth && !q->is_mec && !vmid &&
            (w[3] & 0xf0ffffffu) == 0x00a01fffu) {
            return cp_request_ib_list(cp, q, make_u64(w[1], w[2]), w[3] >> 24);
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
        if (!q->reset_pending && (w[3] >> 29) == 2u &&
            !prospero_cp_write_u32(cp, vmid,
                                   make_u64(w[2] & ~3u, w[3] & 0xffffu),
                                   w[4])) {
            return q_fault(cp, q, "EVENT_WRITE_EOS fence write fault");
        }
        return CP_OK;

    case PKT3_GFX_PIPE_LOCK: {
        bool was;
        if (q->is_mec) {
            return q_fault(cp, q, "pipe lock on a compute queue");
        }
        was = cp_walk_bql_lock(cp);
        if (w[1] & 1u) {
            if (cp->gfx_lock && cp->gfx_lock != q) {
                q->wait_value = cp->gfx_lock->pipe;
                cp_walk_bql_unlock(cp, was);
                return CP_WAIT;
            }
            cp->gfx_lock = q;
        } else if (cp->gfx_lock == q) {
            cp->gfx_lock = NULL;
            timer_mod(cp->poll_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        cp_walk_bql_unlock(cp, was);
        qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: gfx%u.%u.%u pipe %s "
                      "(0x%x)\n", q->me, q->pipe, q->queue,
                      (w[1] & 1u) ? "lock" : "unlock", w[1]);
        return CP_OK;
    }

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

/* Test for competing graphics work under the BQL. An active HQD by
 * itself need not have anything to execute. The queue walker still owns
 * all validation, polling, ring and IB completion, including wrap. */
static bool cp_other_gfx_pending(ProsperoGpuCp *cp, const CpQueue *q)
{
    if (cp->gfx_lock) {
        return false;
    }
    for (unsigned i = 0; i < GFX_N_PIPES * GFX_N_QUEUES; i++) {
        const CpQueue *p = cp_queue_by_index(cp, i);
        uint32_t size, diff;

        if (p == q || p->blocked || p->running ||
            !(q_reg(p, REG_CP_GFX_HQD_ACTIVE) & 1u)) {
            continue;
        }
        size = q_reg(p, REG_CP_GFX_HQD_CNTL) & 0x3fu;
        diff = q_reg(p, REG_CP_GFX_HQD_CSMD_RPTR) ^
               q_reg(p, REG_CP_GFX_HQD_WPTR);
        if (size <= 27u && (p->ib_depth || (diff & ((2u << size) - 1u)))) {
            return true;
        }
    }
    return false;
}

/*
 * Packets that write to memory at an address of their own may write page
 * tables, or ask for an invalidation. Draws and dispatches do not: a shader's
 * writes to page tables count, as on the hardware, once invalidated.
 */
static bool cp_packet_keeps_leaves(uint32_t op)
{
    switch (op) {
    case PKT3_WRITE_DATA:
    case PKT3_COPY_DATA:
    case PKT3_DMA_DATA:
    case PKT3_ATOMIC_MEM:
    case PKT3_COND_WRITE:
    case PKT3_DUMP_CONST_RAM:
        return false;
    default:
        return true;
    }
}

/*
 * Execute at most CP_BUDGET_PKTS packets from the queue's ring and IB stack.
 * *ring_rp is advanced only past completed ring packets. Returns CP_OK when
 * drained or out of budget, CP_WAIT, CP_FAULT or CP_IB_HEADER_FAULT otherwise.
 */
static int cp_walk(ProsperoGpuCp *cp, CpQueue *q, uint8_t ring_vmid,
                   uint64_t ring_base, uint32_t ring_dwords,
                   uint32_t *ring_rp, uint32_t wptr, unsigned *executed)
{
    uint32_t mask = ring_dwords - 1u;
    uint32_t *w = cp->packet_words;
    unsigned budget;
    int64_t start = cp->fair_gfx ? g_get_monotonic_time() : 0;
    bool check_fair = false;
    struct {
        bool valid;
        bool owed_ok;
        uint8_t vmid;
        uint64_t va_page, pa_page;
        const uint8_t *host;
        uint32_t vm_gen;
        uint64_t ram_map;
    } ib_pgs[4] = { { 0 } };

    for (budget = 0; budget < CP_BUDGET_PKTS; budget++) {
        CpIb *ib = NULL;
        uint64_t base;
        uint32_t pos, avail, hdr = 0, ptype, count, nwords, i, advance;
        uint32_t prefetched;
        uint8_t vmid;
        unsigned depth;
        int rc;

        if (qatomic_read(&q->drop_pending)) {
            return CP_OK;
        }
        while (q->ib_depth && q->ib[q->ib_depth - 1u].rp >=
                              q->ib[q->ib_depth - 1u].size) {
            if (q->ib_depth == 1 && q->list_active) {
                if (q->list_body.size) {
                    q->ib[0] = q->list_body;
                    q->ahead[0].n = 0;
                    q->list_body.size = 0;
                    break;
                }
                if (!prospero_cp_write_u32(cp, 0, q->list_base, q->list_end)) {
                    return q_fault(cp, q, "GFX IB list writeback fault");
                }
                q->list_active = false;
            }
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
        /* A costly packet can monopolize the worker long before its
         * 4096-packet budget runs out. Yield through the ordinary slice
         * path, only with an outstanding IB for cp_any_busy(). Never split
         * a packet or yield while a pipe lock is held. Compute gets longer
         * slices: each one ends in a round over every other queue, and RE3's
         * film decoder waited 9 ms for each 6 ms it ran. */
        if (cp->fair_gfx && depth && budget &&
            (check_fair || (budget & 31u) == 0) &&
            g_get_monotonic_time() - start >= (q->is_mec ? cp->cs_slice : 2000)) {
            bool was, other;

            check_fair = false;
            /*
             * Without the BQL at first: that is asked at every draw once the
             * time is up, and most often nobody waits (RE3: 7 ms a frame for
             * the lock alone). Who starts to wait meanwhile is seen a packet
             * later.
             */
            other = cp_other_gfx_pending(cp, q);
            if (other) {
                was = cp_walk_bql_lock(cp);
                other = cp_other_gfx_pending(cp, q);
                cp_walk_bql_unlock(cp, was);
            }
            if (other) {
                qemu_log_mask(LOG_UNIMP, "prospero-gpu-cp: fair yield %s%u.%u.%u "
                              "vmid=%u packets=%u us=%" PRId64 "\n",
                              q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
                              vmid, budget, g_get_monotonic_time() - start);
                return CP_OK;
            }
        }
        check_fair = false;
        /*
         * perf-max: fast register-write / NOP burst directly out of either
         * q->ahead[] or the cached direct-mapped IB page, avoiding per-packet
         * memcpy, GPUVM walks, and dispatch overhead.
         */
        if (ib && !q->waiting &&
            !unlikely(prospero_film_recording) && !unlikely(cp->pm4_left)) {
            CpAhead *ah = &q->ahead[depth - 1u];

            if (ah->n && (pos < ah->from || pos >= ah->from + ah->n)) {
                ah->n = 0;
            }
            if (ah->n) {
                uint32_t burst = 0;

                while (burst < 256u && budget < CP_BUDGET_PKTS &&
                       ib->rp < ib->size && ib->rp >= ah->from &&
                       ib->rp < ah->from + ah->n) {
                    uint32_t win_ah = MIN(ib->size - ib->rp,
                                          ah->from + ah->n - ib->rp);
                    const uint32_t *src32 = ah->w + (ib->rp - ah->from);
                    uint32_t h = le32_to_cpu(src32[0]);
                    uint32_t pt = h >> 30, nw;

                    if (pt == 2u) {
                        nw = 1u;
                    } else if (pt == 3u) {
                        uint32_t op = (h >> 8) & 0xffu;
                        uint32_t cnt = (h >> 16) & 0x3fffu;

                        if (op == PKT3_NOP) {
                            nw = (cnt == 0x3fffu) ? 1u : cnt + 2u;
                            if (nw > win_ah) {
                                break;
                            }
                        } else if (op == PKT3_SET_SH_REG ||
                                   op == PKT3_SET_SH_REG_INDEX ||
                                   op == PKT3_SET_CONTEXT_REG ||
                                   op == PKT3_SET_CONTEXT_REG_INDEX ||
                                   op == PKT3_SET_UCONFIG_REG ||
                                   op == PKT3_SET_UCONFIG_REG_INDEX) {
                            uint32_t reg_base =
                                (op == PKT3_SET_SH_REG ||
                                 op == PKT3_SET_SH_REG_INDEX) ? 0x2c00u :
                                (op == PKT3_SET_CONTEXT_REG ||
                                 op == PKT3_SET_CONTEXT_REG_INDEX) ? 0xa000u :
                                0xc000u;
                            uint32_t reg, k, nd;

                            nw = cnt + 2u;
                            if (nw < 2u || nw > win_ah) {
                                break;
                            }
                            reg = reg_base + (le32_to_cpu(src32[1]) & 0xffffu);
                            nd = nw - 2u;
                            if (reg + nd > 0x20000u) {
                                break;
                            }
                            if (reg + nd <= GFX_HQD_FIRST ||
                                reg > MEC_HQD_LAST) {
                                for (k = 0; k < nd; k++) {
                                    uint32_t v = le32_to_cpu(src32[k + 2u]);

                                    qatomic_set(&cp->eng->r[reg + k], v);
                                    prospero_cp_track_reg(&q->st, reg + k, v);
                                }
                            } else {
                                for (k = 0; k < nd; k++) {
                                    cp_write_gc_reg(cp, q, reg + k,
                                                    le32_to_cpu(src32[k + 2u]));
                                }
                            }
                        } else {
                            break;
                        }
                    } else {
                        break;
                    }
                    ib->rp += nw;
                    cp->packets++;
                    (*executed)++;
                    budget++;
                    burst++;
                }
                if (ib->rp >= ah->from + ah->n) {
                    ah->n = 0;
                }
                if (burst) {
                    if (cp_walk_unlocked) {
                        if (unlikely(qatomic_read(&cp_pending.want))) {
                            cp_fetch_wanted(cp);
                        }
                        if (unlikely(qatomic_read(&cp->to_raise) ||
                                     qatomic_read(&cp->lock_wanted))) {
                            cp_raise_soon(cp);
                        }
                    }
                    if (qatomic_read(&q->blocked)) {
                        return CP_FAULT;
                    }
                    if (budget >= CP_BUDGET_PKTS || ib->rp >= ib->size) {
                        if (budget >= CP_BUDGET_PKTS) {
                            break;
                        }
                        continue;
                    }
                    pos = ib->rp;
                    avail = ib->size - ib->rp;
                }
            }
            if (!ah->n && ib_pgs[depth & 3u].valid &&
                ib_pgs[depth & 3u].vmid == vmid) {
                typeof(&ib_pgs[0]) pg = &ib_pgs[depth & 3u];
                uint64_t a0 = base + (uint64_t)pos * 4u;

                if (pg->va_page == (a0 & ~4095ULL) &&
                    pg->vm_gen == qatomic_read(&cp_vm_gen) &&
                    pg->ram_map == qatomic_read(&cp_ram_map) &&
                    (pg->owed_ok ||
                     !prospero_gpu_pending_hit(pg->pa_page, 4096u))) {
                    uint32_t burst = 0;

                    if (!pg->owed_ok) {
                        prospero_ram_use(pg->host, 4096u, false);
                        pg->owed_ok = true;
                    }
                    while (burst < 256u && budget < CP_BUDGET_PKTS &&
                           ib->rp < ib->size) {
                        uint64_t ca = base + (uint64_t)ib->rp * 4u;
                        uint32_t off_in_pg, win_pg, h, pt, nw;
                        const uint8_t *src;

                        if ((ca & ~4095ULL) != pg->va_page) {
                            break;
                        }
                        off_in_pg = (uint32_t)(ca & 4095u);
                        win_pg = MIN(ib->size - ib->rp,
                                     (4096u - off_in_pg) / 4u);
                        src = pg->host + off_in_pg;
                        h = ldl_le_p(src);
                        pt = h >> 30;
                        if (pt == 2u) {
                            nw = 1u;
                        } else if (pt == 3u) {
                            uint32_t op = (h >> 8) & 0xffu;
                            uint32_t cnt = (h >> 16) & 0x3fffu;

                            if (op == PKT3_NOP) {
                                nw = (cnt == 0x3fffu) ? 1u : cnt + 2u;
                                if (nw > win_pg) {
                                    break;
                                }
                            } else if (op == PKT3_SET_SH_REG ||
                                       op == PKT3_SET_SH_REG_INDEX ||
                                       op == PKT3_SET_CONTEXT_REG ||
                                       op == PKT3_SET_CONTEXT_REG_INDEX ||
                                       op == PKT3_SET_UCONFIG_REG ||
                                       op == PKT3_SET_UCONFIG_REG_INDEX) {
                                uint32_t reg_base =
                                    (op == PKT3_SET_SH_REG ||
                                     op == PKT3_SET_SH_REG_INDEX) ? 0x2c00u :
                                    (op == PKT3_SET_CONTEXT_REG ||
                                     op == PKT3_SET_CONTEXT_REG_INDEX) ? 0xa000u :
                                    0xc000u;
                                uint32_t reg, k, nd;

                                nw = cnt + 2u;
                                if (nw < 2u || nw > win_pg) {
                                    break;
                                }
                                reg = reg_base + (ldl_le_p(src + 4u) & 0xffffu);
                                nd = nw - 2u;
                                if (reg + nd > 0x20000u) {
                                    break;
                                }
                                if (reg + nd <= GFX_HQD_FIRST ||
                                    reg > MEC_HQD_LAST) {
                                    for (k = 0; k < nd; k++) {
                                        uint32_t v =
                                            ldl_le_p(src + (k + 2u) * 4u);

                                        qatomic_set(&cp->eng->r[reg + k], v);
                                        prospero_cp_track_reg(&q->st, reg + k,
                                                              v);
                                    }
                                } else {
                                    for (k = 0; k < nd; k++) {
                                        cp_write_gc_reg(
                                            cp, q, reg + k,
                                            ldl_le_p(src + (k + 2u) * 4u));
                                    }
                                }
                            } else {
                                break;
                            }
                        } else {
                            break;
                        }
                        ib->rp += nw;
                        cp->packets++;
                        (*executed)++;
                        budget++;
                        burst++;
                    }
                    if (burst) {
                        if (cp_walk_unlocked) {
                            if (unlikely(qatomic_read(&cp_pending.want))) {
                                cp_fetch_wanted(cp);
                            }
                            if (unlikely(qatomic_read(&cp->to_raise) ||
                                         qatomic_read(&cp->lock_wanted))) {
                                cp_raise_soon(cp);
                            }
                        }
                        if (qatomic_read(&q->blocked)) {
                            return CP_FAULT;
                        }
                        if (budget >= CP_BUDGET_PKTS || ib->rp >= ib->size) {
                            if (budget >= CP_BUDGET_PKTS) {
                                break;
                            }
                            continue;
                        }
                        pos = ib->rp;
                        avail = ib->size - ib->rp;
                    }
                }
            }
        }
        prefetched = 0;
        {
            uint64_t a0 = base + (uint64_t)(ib ? pos : pos & mask) * 4u;
            uint32_t win = MIN(avail, (uint32_t)((4096u - (a0 & 4095u)) / 4u));

            if (!ib) {
                win = MIN(win, ring_dwords - (pos & mask));
            }
            win = MAX(1u, MIN(win, CP_PM4_MAX_WORDS));
            if (ib) {
                prefetched = cp_take_ahead(cp, q, depth - 1u, pos, w, win);
            }
            if (prefetched) {
                hdr = le32_to_cpu(w[0]);
            } else if (ib && ib_pgs[depth & 3u].valid &&
                       ib_pgs[depth & 3u].vmid == vmid &&
                       ib_pgs[depth & 3u].va_page == (a0 & ~4095ULL) &&
                       ib_pgs[depth & 3u].vm_gen == qatomic_read(&cp_vm_gen) &&
                       ib_pgs[depth & 3u].ram_map == qatomic_read(&cp_ram_map) &&
                       (ib_pgs[depth & 3u].owed_ok ||
                        !prospero_gpu_pending_hit(ib_pgs[depth & 3u].pa_page,
                                                  4096u))) {
                typeof(&ib_pgs[0]) pg = &ib_pgs[depth & 3u];
                const uint8_t *src = pg->host + (a0 & 4095u);
                uint32_t want, n;

                if (!pg->owed_ok) {
                    prospero_ram_use(pg->host, 4096u, false);
                    pg->owed_ok = true;
                }
                hdr = ldl_le_p(src);
                want = pm4_packet_words(hdr);
                n = MIN(want, win);
                if (n > 1u) {
                    memcpy(w, src, n * 4u);
                } else {
                    w[0] = cpu_to_le32(hdr);
                }
                prefetched = n;
            } else {
                uint32_t fetch = ib ? MIN(win, 64u) : win;

                if (prospero_cp_mem_rw(cp, vmid, a0, w, fetch * 4u, false)) {
                    prefetched = fetch;
                    hdr = le32_to_cpu(w[0]);
                    if (ib && (cp->eng->r[REG_GCVM_CTX_CNTL(vmid & 0xfu)] & 1u)) {
                        uint64_t vp = a0 & ~4095ULL, bus_p = 0, av = 0;

                        if (cp_translate_leaf(cp, vmid, vp, false, &bus_p, &av) &&
                            av >= 4096u) {
                            hwaddr xlat, xlen = 4096u;
                            MemoryRegion *mr;

                            RCU_READ_LOCK_GUARD();
                            mr = address_space_translate(&address_space_memory,
                                                         bus_p, &xlat, &xlen, false,
                                                         MEMTXATTRS_UNSPECIFIED);
                            if (mr && xlen >= 4096u && memory_region_is_ram(mr) &&
                                !memory_region_is_ram_device(mr)) {
                                typeof(&ib_pgs[0]) pg = &ib_pgs[depth & 3u];

                                pg->valid = true;
                                pg->owed_ok = false;
                                pg->vmid = vmid;
                                pg->va_page = vp;
                                pg->pa_page = bus_p;
                                pg->host = (const uint8_t *)
                                           memory_region_get_ram_ptr(mr) + xlat;
                                pg->vm_gen = qatomic_read(&cp_vm_gen);
                                pg->ram_map = qatomic_read(&cp_ram_map);
                            }
                        }
                    }
                }
            }
        }
        if (!prefetched &&
            !prospero_cp_read_u32(cp, vmid,
                                  base + (uint64_t)(ib ? pos : pos & mask) * 4u,
                                  &hdr)) {
            cp_explain_fetch(cp, q, depth, vmid,
                             base + (uint64_t)(ib ? pos : pos & mask) * 4u,
                             pos, avail);
            q_note_err(cp, q, "ring/IB header fetch DMA fault");
            return ib ? CP_IB_HEADER_FAULT : CP_FAULT;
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
        if (cp_gpu_thread && cp_leaves.on) {
            uint32_t vm = qatomic_read(&cp_vm_gen);

            if (vm != cp_leaves.vm_seen) {
                cp_leaves.vm_seen = vm;
                cp_leaves_forget();
            }
        } else {
            memset(cp->tlb, 0, sizeof(cp->tlb));
        }
        cp->tlb_active = true;
        cp_tlb_local = true;
        if (unlikely(prospero_film_recording) && !q->waiting) {
            prospero_film_rec_packet(frame_queue(q), vmid, depth, w, nwords);
        }
        rc = (ptype == 3u && nwords > 1u)
             ? cp_exec_pkt3(cp, q, vmid, w, nwords, depth) : CP_OK;
        cp_tlb_local = false;
        cp->tlb_active = false;
        if (cp_gpu_thread && !cp_packet_keeps_leaves((hdr >> 8) & 0xffu)) {
            if (cp_pt.cp_wrote) {
                cp_leaves_forget();
            }
            for (i = 0; i < ARRAY_SIZE(ib_pgs); i++) {
                ib_pgs[i].valid = false;
                ib_pgs[i].owed_ok = false;
            }
        } else if (ptype == 3u && ((hdr >> 8) & 0xffu) == PKT3_PFP_SYNC_ME) {
            for (i = 0; i < ARRAY_SIZE(ib_pgs); i++) {
                ib_pgs[i].valid = false;
                ib_pgs[i].owed_ok = false;
            }
        } else if (ptype == 3u && (((hdr >> 8) & 0xffu) == PKT3_DISPATCH_DIRECT ||
                                   ((hdr >> 8) & 0xffu) == PKT3_DISPATCH_INDIRECT ||
                                   ((hdr >> 8) & 0xffu) == PKT3_DMA_DATA ||
                                   ((hdr >> 8) & 0xffu) == PKT3_COPY_DATA ||
                                   ((hdr >> 8) & 0xffu) == PKT3_WRITE_DATA)) {
            for (i = 0; i < ARRAY_SIZE(ib_pgs); i++) {
                ib_pgs[i].owed_ok = false;
            }
        }
        if (ptype == 3u) {
            uint32_t op = (hdr >> 8) & 0xffu;

            if (op == PKT3_DISPATCH_DIRECT || op == PKT3_DISPATCH_INDIRECT ||
                op == PKT3_DRAW_INDEX_2 || op == PKT3_DRAW_INDEX_AUTO ||
                op == PKT3_DRAW_INDEX_INDIRECT ||
                op == PKT3_DRAW_INDEX_INDIRECT_MULTI ||
                op == PKT3_DRAW_INDIRECT || op == PKT3_DRAW_INDIRECT_MULTI ||
                op == PKT3_DMA_DATA || op == PKT3_COPY_DATA) {
                check_fair = true;
            }
        }
        if (cp_walk_unlocked) {
            if (unlikely(qatomic_read(&cp_pending.want))) {
                cp_fetch_wanted(cp);
            }
            if (unlikely(qatomic_read(&cp->to_raise) ||
                         qatomic_read(&cp->lock_wanted))) {
                cp_raise_soon(cp);
            }
        }
        /* DCN can flush the resident plane while a worker has dropped
         * the BQL. Do not retire a packet after that flush failed. */
        if (qatomic_read(&q->blocked)) {
            rc = CP_FAULT;
        }
        if (unlikely(cp->pm4_left)) {
            cp_trace_packet(cp, q, vmid, depth, base, ib ? ib->size : ring_dwords,
                            pos, w, nwords, rc);
        }
        /* QOM diagnostics use the original poll, never a second guest read. */
        if (rc == CP_WAIT) {
            q->wait_vmid = vmid;
            q->wait_pc = base + (uint64_t)pos * 4;
            q->wait_n = MIN(nwords, ARRAY_SIZE(q->wait_words));
            memcpy(q->wait_words, w, q->wait_n * sizeof(*w));
        }
        if (rc != CP_OK) {
            return rc;
        }
        /* A successful retry retires the wait now. A later packet in this
         * slice may drop the BQL for a long dispatch before cp_walk returns. */
        if (ptype == 3u) {
            uint32_t op = (hdr >> 8) & 0xffu;

            /* WAIT_REG_MEM has looked at who wrote it; MEM_SEMAPHORE wait checks
             * whether a vCPU wrote the semaphore (signal is GPU->GPU only). */
            if (op == PKT3_MEM_SEMAPHORE) {
                if ((w[2] >> 29) == 7u) {
                    cp_note_waited(cp, vmid, make_u64(w[1] & ~7u,
                                                      w[2] & 0xffffu));
                }
            } else if (op == PKT3_COND_WRITE ||
                       (op == PKT3_ATOMIC_MEM && ((w[1] >> 8) & 0xfu) == 1u) ||
                       (q->waiting && op != PKT3_WAIT_REG_MEM &&
                        op != PKT3_WAIT_REG_MEM64)) {
                cp_signalled();
            }
        }
        q->waiting = false;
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
            q->ahead[q->ib_depth - 1u].n = 0;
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
    return qatomic_read(&prospero_gpu_signals_pending) != 0;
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

    ProsperoDirtyRound round = q->round, outer = { 0 };

    if (cp_gpu_thread && prospero_dirty_ops) {
        outer = prospero_dirty_ops->work(round);
    }
    if (q->rung || !round.round) {
        q->rung = false;
        cp_latch();
    }
    g_auto(GpuFrameSpan) walk_span =
        gpu_frame_begin("queue-walk", 0, frame_queue(q), base, rp, wp);

    cp->checkpoint_prepared = false;
    q->running = true;
    cp->eng->r[REG_GRBM_STATUS] |= BIT(31) | BIT(29);
    if (!q->waiting) {
        PROSPERO_TL("run", cp_tl_queue(q), wp);
    }
    if (cp->threaded && cp_gpu_thread) {
        bql_unlock();
        qemu_mutex_lock(&cp->backend_lock);
        cp_in_backend = true;
        cp_walk_unlocked = true;
        rc = cp_walk(cp, q, vmid, base, ring_dwords, &rp, wp, &executed);
        cp_walk_unlocked = false;
        cp_in_backend = false;
        qemu_mutex_unlock(&cp->backend_lock);
        bql_lock();
        cp_raise_given(cp);
    } else {
        rc = cp_walk(cp, q, vmid, base, ring_dwords, &rp, wp, &executed);
    }
    if (cp_gpu_thread && prospero_dirty_ops) {
        /* What comes between the queues sees as much as any of them. */
        q->round = prospero_dirty_ops->work(outer);
        if (q->round.round > outer.round) {
            prospero_dirty_ops->work(q->round);
        }
    }
    if (executed || !q->waiting) {
        PROSPERO_TL(rc == CP_WAIT ? "wait" : "stop", cp_tl_queue(q), executed);
    }
    /* The CPU and other engines may look at memory from here on: once they
     * are told, that is, which the GPU thread does (cp_finish). */
    bool late = cp_late_signals(cp) && (rc == CP_OK || rc == CP_WAIT) &&
                !q->drop_pending;
    bool settled = !q->reset_pending &&
                   (late ? prospero_gpu_cp_settle_at(cp, __func__, __LINE__)
                    : cp_settle_for_cpu(cp, __func__, __LINE__));
    if (late && executed && qatomic_read(&prospero_gpu_buffers_pending)) {
        cp->unsettled_queue = q;
        if (!cp->unsettled_since) {
            cp->unsettled_since = g_get_monotonic_time();
        }
    }
    if (!q->reset_pending && !settled) {
        rc = CP_FAULT;
    }
    q->running = false;
    /* A terminally blocked owner cannot execute its unlock packet. Once
     * earlier writes are settled, let the other pipe poll its own labels.
     * Preserve the fault, failed cursor and IB stack for diagnosis/reset.
     * A normal wait or a slice boundary still owns the critical section. */
    if (settled && rc == CP_IB_HEADER_FAULT && q->blocked &&
        !q->drop_pending && !q->reset_pending && cp->gfx_lock == q) {
        cp->gfx_lock = NULL;
        cp_arm_timer(cp, 0);
        qemu_log_mask(LOG_GUEST_ERROR,
                      "prospero-gpu-cp: gfx%u.%u.%u fault released pipe lock\n",
                      q->me, q->pipe, q->queue);
    }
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

    prospero_film_rec_poll();
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        cp_run_queue(cp, q);
    }
}

static bool cp_take_kick(ProsperoGpuCp *cp)
{
    if (!cp->kick_pending || cp->checkpoint_frozen ||
        runstate_check(RUN_STATE_INMIGRATE) ||
        runstate_check(RUN_STATE_POSTMIGRATE)) {
        return false;
    }
    cp->kick_pending = false;
    return true;
}

/*
 * GPU thread, BQL held, after the queues ran: give the guest the signals due
 * and the results behind them. True as soon as a queue has work: the host GPU
 * is waited for only when there is nothing else to do.
 */
static bool cp_finish(ProsperoGpuCp *cp)
{
    if (!cp_late_signals(cp)) {
        return false;                   /* each walk left nothing behind */
    }
    while (qatomic_read(&prospero_gpu_buffers_pending)) {
        uint32_t given = qatomic_read(&cp->ngiven), n;
        bool stored = false, kicked;
        CpQueue *q;

        if (qatomic_read(&prospero_gpu_signals_pending)) {
            cp_backend_enter(cp);
            cp->backend->signals(cp, !prospero_gpu_cp_kicked(cp));
            cp_backend_exit(cp);
        } else if (!(kicked = prospero_gpu_cp_kicked(cp)) ||
                   g_get_monotonic_time() - cp->unsettled_since > 5000) {
            /* Without a signal: soon all the same, as a CPU may just look. */
            cp->unsettled_since = 0;
            if (cp->backend->store_soon) {
                cp_backend_enter(cp);
                stored = cp->backend->store_soon(cp, !kicked);
                cp_backend_exit(cp);
                if (stored && cp_take_kick(cp)) {
                    return true;
                }
            }
            stored = true;
            if (!cp_store_buffers_at(cp, __func__, __LINE__) &&
                cp->unsettled_queue) {
                q_note_err(cp, cp->unsettled_queue,
                           "render target write-back failed");
            }
        }
        /* What was just given may be what another queue waits for. */
        for (n = 0; qatomic_read(&cp->ngiven) != given &&
             (q = cp_queue_by_index(cp, n)) != NULL; n++) {
            if (q->waiting) {
                q->wait_interval = CP_POLL_MIN_NS;
                cp->kick_pending = true;
            }
        }
        if (cp_take_kick(cp)) {
            return true;
        }
        if (stored) {
            break;              /* an image may stay: see store_eager() */
        }
    }
    cp->unsettled_since = 0;
    return false;
}

bool prospero_gpu_shares;

static void *cp_thread_fn(void *opaque)
{
    ProsperoGpuCp *cp = opaque;
    int64_t idle;

    rcu_register_thread();
    cp_gpu_thread = true;
    cp_leaves.on = g_strcmp0(getenv("PROSPERO_GPU_TLB"), "0") != 0;
    cp_leaves_forget();
    qatomic_set(&prospero_gpu_shares, true);
    if (prospero_dirty_ops) {
        prospero_dirty_ops->use_rounds();
    }
    for (;;) {
        qemu_event_reset(&cp->kick);
        GPU_FRAME_SCOPE(start_wait, "bql-lock");
        bql_lock();
        gpu_frame_end(&start_wait);
        cp_raise_given(cp);
        if (cp_take_kick(cp)) {
            cp->worker_active = true;
            do {
                if (cp->backend && cp->backend->share) {
                    cp->backend->share();
                }
                cp_run_all(cp);
            } while (cp_finish(cp));
            cp->worker_active = false;
            if (!cp_any_busy(cp)) {
                cp->eng->r[REG_GRBM_STATUS] &= ~(BIT(31) | BIT(29));
            }
        }
        bql_unlock();
        idle = prospero_gpu_prof_now();
        GPU_FRAME_SCOPE(idle_span, "cp-event");
        qemu_event_wait(&cp->kick);
        gpu_frame_end(&idle_span);
        prospero_gpu_prof_add(PROSPERO_PROF_IDLE, idle);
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
    cp_drain_signals(cp);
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

    if (idx == REG_CP_GFX_CWSR_SUSPEND) {
        /*
         * gc_acq_cwsr_suspend_internal (13.20 kernel 0xffffffff80c07c40) writes
         * this trigger =1 and then polls both it and CP_GFX_HQD_ACTIVE until
         * each reads 0, up to 500 times, before declaring the GPU wedged and
         * issuing a full GPU reset (which aborts the launch, swaps the app out
         * and panics in swap_ssd_write).  The CP runs synchronously here, so the
         * save/restore is already complete: dequeue the selected GFX queue and
         * report the HQD drained, then self-clear the trigger so the poll exits
         * on its first iteration.
         */
        if (val & 1u) {
            q = cp_select_queue(cp, cp->eng->r[REG_SRBM_GFX_CNTL]);
            if (q && !q->is_mec) {
                cp_deactivate(cp, q);
            }
            cp->eng->r[REG_CP_GFX_HQD_ACTIVE] &= ~1u;
        }
        cp->eng->r[REG_CP_GFX_CWSR_SUSPEND] = 0;
        return;
    }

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
        q->rung = true;
        q->regs[idx - GFX_HQD_FIRST] = val;
        if (idx == REG_CP_GFX_HQD_DEQUEUE && (val & 1u)) {
            cp_deactivate(cp, q);
        } else if (idx == REG_CP_GFX_HQD_BASE ||
                   idx == REG_CP_GFX_HQD_BASE_HI ||
                   idx == REG_CP_GFX_HQD_CSMD_RPTR) {
            q_request_drop(q);
        } else if (idx == REG_CP_GFX_HQD_ACTIVE) {
            if (val & 1u) {
                q_request_drop(q);
                cp_kick(cp, q);
            } else {
                cp_deactivate(cp, q);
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
        q->rung = true;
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
        q->rung = true;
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
    g_autoptr(GString) waits = g_string_new(NULL);
    g_autoptr(GString) targets = g_string_new(NULL);
    g_autofree char *dispatch = NULL;

    q = cp->dispatch_queue;
    if (q) {
        /* Host elapsed time includes acquiring the backend lock and BQL. */
        dispatch = g_strdup_printf(
            "{\"queue\":\"%s%u.%u.%u\",\"vmid\":%u,\"pgm\":%" PRIu64
            ",\"dim\":[%u,%u,%u],\"elapsed_us\":%" PRId64 "}",
            q->is_mec ? "mec" : "gfx", q->me, q->pipe, q->queue,
            cp->dispatch_vmid, cp->dispatch_pgm, cp->dispatch_dim[0],
            cp->dispatch_dim[1], cp->dispatch_dim[2],
            g_get_monotonic_time() - cp->dispatch_start_us);
    }

    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        waiting += q->waiting;
        blocked += q->blocked;
        if (q->waiting && q->wait_n) {
            g_string_append_printf(waits,
                "%s{\"queue\":\"%s%u.%u.%u\",\"vmid\":%u,\"depth\":%u,"
                "\"pc\":%" PRIu64 ",\"value\":%" PRIu64 ",\"packet\":[",
                waits->len ? "," : "", q->is_mec ? "mec" : "gfx",
                q->me, q->pipe, q->queue, q->wait_vmid, q->ib_depth,
                q->wait_pc, q->wait_value);
            for (unsigned i = 0; i < q->wait_n; i++) {
                g_string_append_printf(waits, "%s%u", i ? "," : "",
                                       q->wait_words[i]);
            }
            g_string_append(waits, "]}");
        }
    }
    for (n = 0; n < 32u; n++) {
        g_string_append_printf(vd, "%s%" PRIu64, n ? "," : "",
                               cp->vmid_draws[n]);
        g_string_append_printf(vc, "%s%" PRIu64, n ? "," : "",
                               cp->vmid_dispatches[n]);
        g_string_append_printf(targets, "%s%" PRIu64, n ? "," : "",
                               cp->last_cb0[n]);
    }
    return g_strdup_printf(
        "{\"backend\":\"%s\",\"packets\":%" PRIu64 ",\"draws\":%" PRIu64
        ",\"dispatches\":%" PRIu64 ",\"dma_ops\":%" PRIu64
        ",\"eop_irqs\":%" PRIu64 ",\"waiting_queues\":%u,"
        "\"blocked_queues\":%u,\"blocker\":\"%s\","
        "\"draw_completed\":%" PRIu64 ",\"draw_skipped\":%" PRIu64
        ",\"draw_failed\":%" PRIu64 ",\"pm4_left\":%u,\"nested_left\":%u,"
        "\"trace_unimp\":%s,\"vmid_draws\":[%s],\"vmid_dispatches\":[%s],"
        "\"waits\":[%s],\"last_cb0\":[%s],\"active_dispatch\":%s}",
        prospero_gpu_cp_get_backend(cp),
        cp->packets, cp->draws, cp->dispatches, cp->dma_ops,
        cp->eop_irqs, waiting, blocked, cp->last_blocker,
        cp->draw_completed, cp->draw_skipped, cp->draw_failed,
        cp->pm4_left, cp->nested_trace_left,
        qemu_loglevel_mask(LOG_UNIMP) ? "true" : "false", vd->str, vc->str,
        waits->str, targets->str, dispatch ? dispatch : "null");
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
    /*
     * First: a queue running on the GPU thread must not start host work or
     * write memory for its old stream once this returns.
     */
    for (n = 0; (q = cp_queue_by_index(cp, n)) != NULL; n++) {
        q->drop_pending = q->reset_pending = q->running;
    }
    if (cp->backend && cp->backend->invalidate) {
        cp_backend_enter(cp);
        if (cp->backend->discard) {
            cp->backend->discard();
        } else if (cp->backend->finish_draws) {
            cp->backend->finish_draws();
        }
        cp->backend->invalidate();
        cp_backend_exit(cp);
    }
    cp->packets = cp->draws = cp->dispatches = cp->dma_ops = cp->eop_irqs = 0;
    cp->draw_completed = cp->draw_skipped = cp->draw_failed = 0;
    memset(cp->vmid_draws, 0, sizeof(cp->vmid_draws));
    memset(cp->vmid_dispatches, 0, sizeof(cp->vmid_dispatches));
    memset(cp->last_cb0, 0, sizeof(cp->last_cb0));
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
    "cs-keep", "cs-store", "cs-same", "idle",
};
static int64_t prof_ns[PROSPERO_PROF_N];
static int64_t prof_total[PROSPERO_PROF_N];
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

/* Between two flips: what the graphics thread did, if the second was late. */
void prospero_gpu_prof_frame(double ms)
{
    static const uint8_t show[] = {
        PROSPERO_PROF_IDLE, PROSPERO_PROF_DRAW, PROSPERO_PROF_CS,
        PROSPERO_PROF_FLUSH, PROSPERO_PROF_SCANOUT, PROSPERO_PROF_BQL_WAIT,
        PROSPERO_PROF_LOCK_WAIT, PROSPERO_PROF_DRAW_COMPILE,
        PROSPERO_PROF_TEX_UPLOAD, PROSPERO_PROF_RT_LOAD,
    };
    static int64_t last[PROSPERO_PROF_N];
    g_autoptr(GString) g = NULL;
    unsigned i;

    if (!prospero_gpu_prof_on()) {
        return;
    }
    if (ms > 25 && ms < 200) {
        g = g_string_new(NULL);
        for (i = 0; i < G_N_ELEMENTS(show); i++) {
            g_string_append_printf(g, " %s=%.1f", prof_names[show[i]],
                (prof_total[show[i]] - last[show[i]]) / 1e6);
        }
        qemu_log("prospero-late: %.1f ms%s\n", ms, g->str);
    }
    memcpy(last, prof_total, sizeof(last));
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
    prof_total[bucket] += now - start_ns;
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

static bool cp_settle_backend(ProsperoGpuCp *cp);

static bool cp_flush_with(ProsperoGpuCp *cp, bool (*fl)(ProsperoGpuCp *cp),
                          const char *fn, int line)
{
    if (fl) {
        /* Which line, or for "pkt3-op" which packet, and what it goes for. */
        g_auto(GpuFrameSpan) flush_span =
            gpu_frame_begin("flush", gpu_frame_owner(), line,
                            !strcmp(fn, "pkt3-op"),
                            fl == cp_settle_backend, 0);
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
        /* An in-flight descriptor pair is not part of the checkpoint ABI. */
        if (q->running || q->drop_pending || q->list_active) {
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
    cp_only = cp;
    qemu_spin_init(&cp->signal_lock);
    qemu_mutex_init(&cp->raise_lock);
    cp->signals = g_array_new(false, false, sizeof(ProsperoGpuSignal));
    cp->given = g_array_new(false, false, sizeof(CpGiven));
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
        cp->fair_gfx = cp->threaded &&
                       !g_strcmp0(g_getenv("PROSPERO_CP_FAIR_GFX"), "1");
        th = g_getenv("PROSPERO_CP_CS_SLICE");
        cp->cs_slice = CLAMP(th && *th ? atoi(th) : 8000, 0, 100000);
        if (getenv("PROSPERO_TIMELINE") && !prospero_tl_file) {
            prospero_tl_file = fopen(getenv("PROSPERO_TIMELINE"), "w");
            if (prospero_tl_file) {
                setvbuf(prospero_tl_file, NULL, _IOFBF, 1 << 16);
            }
        }
    }
    if (cp->threaded) {
        cp_stall_init();
        qemu_event_init(&cp->kick, false);
        cp->raise_alone = g_strcmp0(g_getenv("PROSPERO_CP_RAISE_ALONE"), "0");
        if (!cp_ram_listener.address_space) {
            memory_listener_register(&cp_ram_listener, &address_space_memory);
        }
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

static bool cp_distinct_bases(void *opaque)
{
    CpPipelineState *st = opaque;
    return st->cs_base_addr != st->base_addr;
}

static const VMStateDescription vmstate_cp_compute_base = {
    .name = "prospero-gpu-cp/pipeline/compute-base",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cp_distinct_bases,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(cs_base_addr, CpPipelineState),
        VMSTATE_END_OF_LIST()
    },
};

static bool cp_restart_needed(void *opaque)
{
    CpPipelineState *st = opaque;
    return st->vgt_reset_en || st->vgt_reset_indx;
}

static const VMStateDescription vmstate_cp_restart = {
    .name = "prospero-gpu-cp/pipeline/restart",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cp_restart_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(vgt_reset_en, CpPipelineState),
        VMSTATE_UINT32(vgt_reset_indx, CpPipelineState),
        VMSTATE_END_OF_LIST()
    },
};

static int cp_pipeline_pre_load(void *opaque)
{
    CpPipelineState *st = opaque;
    st->cs_base_addr = UINT64_MAX; /* impossible for an aligned 48-bit VA */
    st->vgt_reset_en = st->vgt_reset_indx = 0;
    return 0;
}

static int cp_pipeline_post_load(void *opaque, int version_id)
{
    CpPipelineState *st = opaque;
    if (st->cs_base_addr == UINT64_MAX) {
        /* Older checkpoints recorded a single shared base. */
        st->cs_base_addr = st->base_addr;
    }
    return 0;
}

static const VMStateDescription vmstate_cp_pipeline = {
    .name = "prospero-gpu-cp/pipeline",
    .pre_load = cp_pipeline_pre_load,
    .post_load = cp_pipeline_post_load,
    .version_id = 3,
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
        VMSTATE_UINT64_V(hs_table_addr, CpPipelineState, 2),
        VMSTATE_UINT32(vgt_prim_type, CpPipelineState),
        VMSTATE_UINT32(vgt_index_type, CpPipelineState),
        VMSTATE_UINT64(index_base, CpPipelineState),
        VMSTATE_UINT32(index_buffer_size, CpPipelineState),
        VMSTATE_UINT32(num_instances, CpPipelineState),
        VMSTATE_UINT32(draw_base_vertex, CpPipelineState),
        VMSTATE_UINT32(draw_start_instance, CpPipelineState),
        VMSTATE_UINT64(pred_addr, CpPipelineState),
        VMSTATE_UINT32(pred_ctl, CpPipelineState),
        VMSTATE_UINT32_V(db_depth_view, CpPipelineState, 3),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_cp_compute_base,
        &vmstate_cp_restart,
        NULL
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

    q->wait_n = 0; /* A fresh poll will repopulate the diagnostic sample. */
    q_forget_ahead(q);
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

    memset(cp->last_cb0, 0, sizeof(cp->last_cb0));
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
