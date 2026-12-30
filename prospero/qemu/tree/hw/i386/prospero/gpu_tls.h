/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * perf-max: what the GPU model keeps for each thread, in one piece.
 *
 * __thread is a function call and two system calls' worth of look-ups with this
 * compiler on Windows (emutls), and reading four bytes of guest memory asked
 * for ten such variables: 7% of the GPU thread's time in RE3 (run 488). The
 * first 64 slots of TlsAlloc() are at a fixed place in the thread's block.
 */
#ifndef PROSPERO_GPU_TLS_H
#define PROSPERO_GPU_TLS_H

typedef struct ProsperoGpuTls {
    bool in_backend;            /* this thread holds backend_lock */
    /* The thread that runs queues; the CP TLB is only used there. */
    bool queues;
    bool tlb_local;
    bool pending_off;
    /* cp_watch_run() asks: see prospero_gpu_order_only. */
    bool watching;
    bool order_only;
    /* gpu_dirty.c: this thread handles the signals it relies on. */
    bool dirty_rounds, dirty_exact;
    uint64_t frame_lane, frame_id, frame_owner;
    /*
     * Where plain RAM is in this process, for the thread that runs the queues:
     * it reads four bytes at a time, tens of thousands of times a frame. Good
     * while `map` is the current one.
     */
    struct {
        uint64_t lo, hi;
        const uint8_t *host;
        unsigned map;
    } ram[4];
} ProsperoGpuTls;

#ifdef _WIN64
extern unsigned prospero_gpu_tls_slot;
ProsperoGpuTls *prospero_gpu_tls_slow(void);

static inline ProsperoGpuTls *prospero_gpu_tls(void)
{
    ProsperoGpuTls *t = NULL;

    if (likely(prospero_gpu_tls_slot < 64u)) {
        t = (ProsperoGpuTls *)(uintptr_t)
            __readgsqword(0x1480u + prospero_gpu_tls_slot * 8u);
    }
    return likely(t) ? t : prospero_gpu_tls_slow();
}
#else
extern __thread ProsperoGpuTls prospero_gpu_tls_self;

static inline ProsperoGpuTls *prospero_gpu_tls(void)
{
    return &prospero_gpu_tls_self;
}
#endif

#endif
