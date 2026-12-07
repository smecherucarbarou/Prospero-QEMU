/*
 * Internal declarations for Prospero GFX/MEC Command Processor & Shader Engine.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_CP_H
#define PROSPERO_GPU_CP_H

#include "hw/i386/prospero.h"

#define CP_GFX_USER_DATA 32u
#define CP_CS_USER_DATA  16u

typedef struct CpColorTarget {
    uint64_t base;
    uint32_t pitch;
    uint32_t slice;
    uint32_t view;
    uint32_t info;
    uint32_t attrib;
    uint32_t attrib2;      /* GFX10: MIP0_HEIGHT[13:0], MIP0_WIDTH[27:14] */
    uint32_t attrib3;      /* GFX10: COLOR_SW_MODE[18:14], DCC_PIPE_ALIGNED[30] */
    uint32_t dcc_control;
    uint64_t dcc_base;
    uint64_t cmask_base;
    uint64_t fmask_base;
    uint32_t clear_word0;
    uint32_t clear_word1;
} CpColorTarget;

/*
 * Per-queue register-derived pipeline state. Hardware keeps context state per
 * graphics pipe and compute state per queue; sharing one copy between all
 * queues let a MEC submission clobber an in-flight graphics state.
 */
typedef struct CpPipelineState {
    uint64_t base_addr;               /* SET_BASE (indirect argument base) */
    /* Compute (SH 0x2e00..) */
    uint64_t cs_pgm_addr;
    uint32_t cs_rsrc1;
    uint32_t cs_rsrc2;
    uint32_t cs_rsrc3;
    uint32_t cs_tmpring_size;
    uint32_t cs_num_threads[3];
    uint32_t cs_start[3];
    uint32_t cs_dispatch_initiator;
    uint32_t cs_user_data[CP_CS_USER_DATA];
    /* Graphics shaders (SH 0x2c00..) */
    uint64_t ps_pgm_addr;
    uint64_t vs_pgm_addr;
    uint64_t gs_pgm_addr;
    uint64_t es_pgm_addr;             /* GFX10 NGG primitive shader */
    uint64_t hs_pgm_addr;
    uint64_t ls_pgm_addr;
    uint32_t ps_rsrc1, ps_rsrc2;
    uint32_t vs_rsrc1, vs_rsrc2;
    uint32_t gs_rsrc1, gs_rsrc2;
    uint32_t hs_rsrc1, hs_rsrc2;
    uint32_t ps_user_data[CP_GFX_USER_DATA];
    uint32_t vs_user_data[CP_GFX_USER_DATA];
    uint32_t gs_user_data[CP_GFX_USER_DATA];
    uint32_t hs_user_data[CP_GFX_USER_DATA];
    /* Render targets & depth (context 0xa000..) */
    CpColorTarget cb[8];
    uint32_t cb_target_mask;
    uint32_t cb_shader_mask;
    uint32_t cb_color_control;
    uint32_t cb_blend_control[8];
    uint32_t cb_blend_color[4];
    uint32_t db_render_control;
    uint32_t db_depth_control;
    uint32_t db_stencil_control;
    uint32_t db_stencil_refmask;
    uint32_t db_stencil_refmask_bf;
    uint32_t db_shader_control;
    uint32_t db_z_info;
    uint32_t db_stencil_info;
    uint64_t db_z_read_base;
    uint64_t db_z_write_base;
    uint64_t db_stencil_read_base;
    uint64_t db_stencil_write_base;
    uint64_t db_htile_base;
    uint32_t db_depth_size_xy;
    uint32_t db_depth_clear;
    uint32_t db_stencil_clear;
    /* Scissors, viewport, rasterizer */
    uint32_t screen_scissor_tl, screen_scissor_br;
    uint32_t scissor_tl, scissor_br;  /* PA_SC_WINDOW_SCISSOR */
    uint32_t generic_scissor_tl, generic_scissor_br;
    uint32_t vport_scissor_tl, vport_scissor_br;
    uint32_t vport[6];                /* xscale,xoff,yscale,yoff,zscale,zoff */
    uint32_t pa_su_sc_mode_cntl;
    uint32_t pa_cl_clip_cntl;
    uint32_t pa_cl_vte_cntl;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t spi_ps_input_cntl[32];
    uint32_t spi_ps_in_control;
    uint32_t spi_shader_col_format;
    uint32_t spi_vs_out_config;
    uint32_t vgt_shader_stages_en;
    /* Tessellation */
    uint32_t vgt_ls_hs_config;        /* NUM_PATCHES, input/output points */
    uint32_t vgt_tf_param;            /* TYPE, PARTITIONING, TOPOLOGY */
    uint64_t vgt_tf_memory_base;
    /* Primitive/index state */
    uint32_t vgt_prim_type;
    uint32_t vgt_index_type;
    uint64_t index_base;
    uint32_t index_buffer_size;
    uint32_t num_instances;
    uint32_t draw_base_vertex;        /* auto-index first vertex */
    uint32_t draw_start_instance;
    /* SET_PREDICATION */
    uint64_t pred_addr;
    uint32_t pred_ctl;
} CpPipelineState;

/* Resolved hardware vertex stage (legacy VS or NGG primitive shader). */
typedef struct CpVertexStage {
    uint64_t pgm_addr;
    const uint32_t *user_data;
    uint32_t rsrc2;
    bool ngg;
} CpVertexStage;

bool prospero_cp_mem_rw(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                        void *buf, unsigned len, bool wr);
bool prospero_cp_read_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint32_t *out);
bool prospero_cp_write_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint32_t val);
bool prospero_cp_write_u64(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint64_t val);

void prospero_cp_state_defaults(CpPipelineState *st);
void prospero_cp_track_reg(CpPipelineState *st, uint32_t idx, uint32_t val);
void prospero_cp_cb_extent(const CpPipelineState *st, uint32_t slot,
                           uint32_t *width, uint32_t *height);
bool prospero_cp_scissor(const CpPipelineState *st, uint32_t rt_w,
                         uint32_t rt_h, uint32_t *x0, uint32_t *y0,
                         uint32_t *x1, uint32_t *y1);
void prospero_cp_vertex_stage(const CpPipelineState *st, CpVertexStage *out);
void prospero_cp_zpass_add(ProsperoGpuCp *cp, uint64_t samples);

bool prospero_gpu_exec_cs(ProsperoGpuCp *cp, uint8_t vmid,
                          const CpPipelineState *st,
                          uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                          char *err, size_t err_len);

bool prospero_gpu_exec_draw(ProsperoGpuCp *cp, uint8_t vmid,
                            const CpPipelineState *st,
                            uint32_t index_count, bool has_index_buf,
                            uint64_t index_addr, char *err, size_t err_len);

bool prospero_gpu_cp_set_backend(ProsperoGpuCp *cp, const char *name);
const char *prospero_gpu_cp_get_backend(const ProsperoGpuCp *cp);
void prospero_gpu_cp_flush(ProsperoGpuCp *cp);
bool prospero_gpu_cp_scanout_read(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                                  uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                  uint32_t fmt, bool swap_rb,
                                  uint32_t *dst_bgra, int dst_stride);

#endif
