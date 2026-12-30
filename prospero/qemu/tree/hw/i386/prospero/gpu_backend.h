/*
 * Reusable GPU Execution Backend Interface for Prospero.
 * Separates PM4 command-processor scheduling/decoding from shader execution
 * and rendering (software RDNA reference backend vs. future SPIR-V/Vulkan).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_BACKEND_H
#define PROSPERO_GPU_BACKEND_H

#include "gpu_cp.h"

typedef enum ProsperoShaderStage {
    PROSPERO_STAGE_CS = 0,
    PROSPERO_STAGE_VS = 1,
    PROSPERO_STAGE_PS = 2,
    PROSPERO_STAGE_GS = 3,
    PROSPERO_STAGE_HS = 4,
} ProsperoShaderStage;

/* Cache/translation key for future RDNA-to-SPIR-V / Vulkan pipeline lookup */
typedef struct ProsperoSpirvShaderKey {
    uint8_t vmid;
    ProsperoShaderStage stage;
    uint64_t pgm_addr;
    uint64_t code_hash;
} ProsperoSpirvShaderKey;

/* GPU-side indirect draw parameters (PKT3_DRAW_INDIRECT* / MULTI*). */
typedef struct ProsperoDrawIndirect {
    uint64_t args_va;           /* guest VA of draw argument record(s) */
    uint64_t count_va;          /* guest VA of u32 draw count, or 0 if fixed */
    uint32_t max_count;         /* fixed draw count, or max_count if count_va */
    uint32_t stride;            /* byte stride between records */
    uint32_t vtx_loc;           /* base_vertex user SGPR offset (low 16 bits) */
    uint32_t inst_loc;          /* start_instance user SGPR offset (low 16) */
    uint32_t draw_loc;          /* draw_index user SGPR offset (0 = disabled) */
    bool indexed;               /* true = DRAW_INDEX_INDIRECT* */
} ProsperoDrawIndirect;

typedef struct ProsperoGpuBackend {
    const char *name;
    bool (*probe)(void);
    bool (*exec_cs)(ProsperoGpuCp *cp, uint8_t vmid,
                    const CpPipelineState *st,
                    uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                    char *err, size_t err_len);
    /* A successful early exit sets *skip to a static reason. A completed
     * backend call alone does not establish that any pixel changed. */
    bool (*exec_draw)(ProsperoGpuCp *cp, uint8_t vmid,
                      const CpPipelineState *st,
                      uint32_t index_count, bool has_index_buf,
                      uint64_t index_addr, const char **skip,
                      char *err, size_t err_len);
    bool (*scanout_read)(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                         uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                         uint32_t fmt, bool swap_rb,
                         uint32_t *dst_bgra, int dst_stride);
    /* May run without the backend lock: only bumps atomic counters. */
    void (*invalidate)(void);
    /* False if an already executed draw could not reach guest RAM. */
    bool (*flush)(ProsperoGpuCp *cp);
    bool (*prepare_checkpoint)(ProsperoGpuCp *cp, Error **errp);
    /*
     * perf-max: lazy write-back. settle() ends the current rendering like
     * flush(), but finished targets may stay on the host GPU ("pending", see
     * prospero_gpu_pending_set) until something reads their memory; then
     * sync_range() stores the ones touching a guest-physical range. Optional:
     * without them every settle is a flush.
     */
    bool (*settle)(ProsperoGpuCp *cp);
    bool (*sync_range)(ProsperoGpuCp *cp, uint64_t pa, uint64_t len);
    /*
     * perf-max: optional. Store every pending compute buffer; called before
     * anything can tell the guest CPU, or another engine, that work is done.
     */
    bool (*store_buffers)(ProsperoGpuCp *cp);
    /*
     * perf-max: optional, all three or none. signal() takes an end-of-pipe
     * signal to be given with prospero_gpu_cp_signal_done() once everything
     * before it is done and stored; false: store_buffers() and do it now.
     * signals() gives those that are due; with `wait` and none due, it waits
     * for the first, or until a queue has work.
     */
    bool (*signal)(ProsperoGpuCp *cp, const ProsperoGpuSignal *sig);
    void (*signals)(ProsperoGpuCp *cp, bool wait);
    /*
     * perf-max: optional. The host GPU is told to store what store_buffers()
     * would. With `wait` it waits for that, or until a queue has work. False:
     * store_buffers() has to end it.
     */
    bool (*store_soon)(ProsperoGpuCp *cp, bool wait);
    /* perf-max: optional. Finish the dispatches that the host GPU has done,
     * without waiting; sync_range() then honours prospero_gpu_order_only. */
    void (*retire)(ProsperoGpuCp *cp);
    /*
     * perf-max: optional. exec_cs() with the three group counts at `args`,
     * which the host GPU has yet to write: it reads them itself. 0: the caller
     * has to read them, and nothing was done. -1: failed, see `err`.
     */
    int (*exec_cs_indirect)(ProsperoGpuCp *cp, uint8_t vmid,
                            const CpPipelineState *st, uint64_t args,
                            char *err, size_t err_len);
    /*
     * perf-max: optional. Execute PKT3_DRAW_INDIRECT* / MULTI* directly on the
     * host GPU without reading args/count back to the CPU.
     * 1: done on GPU, 0: caller reads args on CPU (nothing done), -1: failed.
     */
    int (*exec_draw_indirect)(ProsperoGpuCp *cp, uint8_t vmid,
                              const CpPipelineState *st,
                              const ProsperoDrawIndirect *req,
                              char *err, size_t err_len);
    /*
     * perf-max: optional. Read <= 64 bytes directly from a pending host buffer
     * without flushing the entire buffer back to guest RAM. False: fall back
     * to normal sync_range + guest RAM read.
     */
    bool (*read_small)(ProsperoGpuCp *cp, uint64_t pa, void *buf, uint32_t len);
    /* perf-max: optional. May the targets that are bound for drawing hold
     * something of this memory that settle() has yet to give? */
    bool (*bound)(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va, uint64_t len);
    /* perf-max: optional. Is what the host GPU was told to put into this
     * memory there? With `wait`, once it is. Nothing else is stored. */
    bool (*arrived)(ProsperoGpuCp *cp, uint64_t pa, uint64_t len, bool wait);
    /*
     * perf-max: optional. Finish the draws submitted without waiting, so that
     * their samples are in the ZPASS counter. Needs the backend lock.
     */
    void (*finish_draws)(void);
    /*
     * Optional. The GPU thread, between two rounds of its queues, under the
     * BQL and without the backend lock. It may stop the vCPUs for a moment.
     */
    void (*share)(void);
    /*
     * A device reset: forget everything that is only on the host, without
     * writing guest memory. Optional.
     */
    void (*discard)(void);
    /*
     * perf-max: optional. Copies guest memory after everything before it,
     * without waiting. False: nothing was done, the caller copies.
     */
    bool (*copy)(ProsperoGpuCp *cp, uint8_t vmid, uint64_t src, uint64_t dst,
                 uint64_t len);
    /*
     * Memory becomes `dword` all over, in order and without waiting. False:
     * nothing has happened. May be NULL.
     */
    bool (*fill)(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va, uint64_t len,
                 uint32_t dword);
    /* Optional: 1 when copied into dst (out_w * out_h packed pixels),
     * 0 when a GPU blit is submitted/in-flight (retry later without waiting),
     * -1 when no pending target holds exactly this surface. */
    int (*scanout_image)(ProsperoGpuCp *cp, const ProsperoScanoutReq *req,
                         uint32_t *dst);
} ProsperoGpuBackend;

/*
 * Fetch the program at `addr` up to its real end (early s_endpgm paths
 * included). Returns the length in dwords, or -1 on a fetch/decode failure.
 */
int prospero_gpu_load_shader(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                             uint32_t *code, uint32_t max_dwords);

/* The GPU thread is there and calls share(). */
extern bool prospero_gpu_shares;
extern const ProsperoGpuBackend prospero_gpu_sw_backend;
extern const ProsperoGpuBackend prospero_gpu_vk_backend;
/* PROSPERO_SW_TABLES: note what the software draw or dispatch at `pgm` used. */
void prospero_sw_tables_done(ProsperoGpuCp *cp, uint8_t vmid, uint64_t pgm,
                             int64_t ns);

#endif
