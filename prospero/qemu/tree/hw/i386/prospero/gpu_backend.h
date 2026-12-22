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
     * perf-max: optional. Finish the draws submitted without waiting, so that
     * their samples are in the ZPASS counter. Needs the backend lock.
     */
    void (*finish_draws)(void);
    /* Optional: false when no pending target holds exactly this surface.
     * dst takes out_w * out_h packed pixels. */
    bool (*scanout_image)(ProsperoGpuCp *cp, const ProsperoScanoutReq *req,
                          uint32_t *dst);
} ProsperoGpuBackend;

/*
 * Fetch the program at `addr` up to its real end (early s_endpgm paths
 * included). Returns the length in dwords, or -1 on a fetch/decode failure.
 */
int prospero_gpu_load_shader(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                             uint32_t *code, uint32_t max_dwords);

extern const ProsperoGpuBackend prospero_gpu_sw_backend;
extern const ProsperoGpuBackend prospero_gpu_vk_backend;

#endif
