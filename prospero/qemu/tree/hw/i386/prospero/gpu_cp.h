/*
 * Internal declarations for Prospero GFX/MEC Command Processor & Shader Engine.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_CP_H
#define PROSPERO_GPU_CP_H

#include "gpu_tls.h"
#include "hw/i386/prospero.h"
#include "gpu_dirty.h"

#define CP_GFX_USER_DATA 32u
#define CP_CS_USER_DATA  16u

extern const VMStateDescription vmstate_prospero_gpu_cp;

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
    uint64_t base_addr;               /* SET_BASE index 1, graphics */
    uint64_t cs_base_addr;            /* SET_BASE index 1, compute */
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
    uint64_t hs_table_addr;           /* SPI_SHADER_USER_DATA_ADDR_*_HS: s[0:1] */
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
    uint32_t db_count_control;      /* 0xa001; BIT(0) ZPASS_INCREMENT_DISABLE */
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
    uint32_t db_depth_view;     /* applied to the rest before each draw */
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
    uint32_t vgt_reset_en;            /* GE_MULTI_PRIM_IB_RESET_EN */
    uint32_t vgt_reset_indx;          /* VGT_MULTI_PRIM_IB_RESET_INDX */
    uint64_t index_base;
    uint32_t index_buffer_size;
    uint32_t num_instances;
    uint32_t draw_base_vertex;        /* auto-index first vertex */
    uint32_t draw_start_instance;
    /* SET_PREDICATION */
    uint64_t pred_addr;
    uint32_t pred_ctl;
} CpPipelineState;

/*
 * The pixel shader a draw runs, or 0. One that can have no effect does not
 * start unless DB_SHADER_CONTROL.EXEC_ON_NOOP (bit 10) is set: no depth,
 * stencil or mask export, no kill and no colour. RE3's depth-only pipelines
 * leave another pipeline's shader in the registers and rely on this.
 */
static inline uint64_t prospero_cp_ps_addr(const CpPipelineState *st)
{
    return (st->db_shader_control & 0x547u) ||
           (st->cb_shader_mask & st->cb_target_mask) ? st->ps_pgm_addr : 0;
}

/* Resolved hardware vertex stage (legacy VS or NGG primitive shader). */
typedef struct CpVertexStage {
    uint64_t pgm_addr;
    const uint32_t *user_data;
    uint32_t rsrc2;
    bool ngg;
} CpVertexStage;

/*
 * PROSPERO_TIMELINE=FILE: when frames pass each stage, one line an event:
 * host microseconds, tag, two values. A diagnostic; off costs one test.
 */
extern FILE *prospero_tl_file;
void prospero_tl_write(const char *tag, uint64_t a, uint64_t b);
#define PROSPERO_TL(tag, a, b) do {                                     \
        if (unlikely(prospero_tl_file)) {                               \
            prospero_tl_write((tag), (a), (b));                         \
        }                                                               \
    } while (0)

bool prospero_cp_mem_rw(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                        void *buf, unsigned len, bool wr);
/*
 * perf-max: store the dwords of `now` that differ from `old` into guest
 * [va, va + len); everything else in memory is left alone. va, len and both
 * buffers are dword aligned. False on a fault; pages before it are stored.
 */
bool prospero_cp_mem_merge(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           const void *now, const void *old, uint64_t len);
/*
 * perf-max: remember the write state of guest [va, va + len), and later ask
 * whether any of it was written (or remapped) since. Both are false when the
 * range cannot be tracked. *guest (optional) is set when a vCPU wrote to it
 * since it was last looked at. Take the watch before reading the contents.
 */
bool prospero_cp_mem_watch(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           uint64_t len, ProsperoMemWatch *w, bool *guest);
bool prospero_cp_mem_unchanged(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                               uint64_t len, const ProsperoMemWatch *w);
void prospero_cp_watch_fast_record(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                                   uint64_t len, ProsperoWatchFast *f);
bool prospero_cp_mem_unchanged_fast(ProsperoGpuCp *cp, uint8_t vmid,
                                    uint64_t va, uint64_t len,
                                    const ProsperoMemWatch *w,
                                    ProsperoWatchFast *f);
/* Lock-free fast check only (skips pending check; caller verified no other
 * pending object overlaps). Returns false if caller must fall back. */
bool prospero_cp_mem_unchanged_fast_only(ProsperoGpuCp *cp, uint8_t vmid,
                                         uint64_t len,
                                         const ProsperoMemWatch *w,
                                         ProsperoWatchFast *f);
/*
 * Pages of the range written since the watch was taken: 0 none, 1 some (their
 * bits, counted from va's page, are set in `written`), -1 unknown because the
 * range was remapped or cannot be tracked.
 */
int prospero_cp_mem_written(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, const ProsperoMemWatch *w,
                            unsigned long *written);
/*
 * The same for who only reads: as with prospero_cp_mem_unchanged(), a CPU's
 * write counts once the guest has signalled after it. The question above goes
 * to the hypervisor each time, 30 ns a page and 580000 pages a frame of RE3
 * (run 506); it is for who is about to store around those writes.
 */
int prospero_cp_mem_changed(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                            uint64_t len, const ProsperoMemWatch *w,
                            unsigned long *written);

/* Guest-physical runs [lo, hi) behind a GPU VA range. */
typedef struct ProsperoPhysRun {
    uint64_t lo, hi;
} ProsperoPhysRun;
typedef struct ProsperoMapStamp {
    uint64_t vm_gen, leaves_gen, ram_map;
} ProsperoMapStamp;
ProsperoMapStamp prospero_cp_map_stamp(ProsperoGpuCp *cp);
bool prospero_cp_map_unchanged(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoMapStamp stamp);
/*
 * Like prospero_cp_mem_written(), directly on already-translated physical runs
 * against a previous watch epoch (skips GPUVM walks and untouched subranges).
 * Returns 0 if unchanged, 1 if written, -1 if tracking unavailable.
 */
int prospero_cp_phys_written(ProsperoGpuCp *cp, const ProsperoPhysRun *run,
                             int n, uint64_t epoch);
/*
 * Coalesce exact(true) Hyper-V dirty bitmap queries across a batch of physical
 * runs (e.g. store_eager / rt_slot_store) before individual prospero_cp_phys_written()
 * checks. Nesting-safe; always pair begin() with end().
 */
void prospero_cp_exact_batch_begin(ProsperoGpuCp *cp,
                                   const ProsperoPhysRun *runs, int nruns);
void prospero_cp_exact_batch_end(void);
/* memcpy(), with several threads for a long one. */
void prospero_cp_copy(void *to, const void *from, size_t bytes);
/*
 * perf-max: prospero_cp_mem_merge() on guest-physical runs, with `now` and
 * `old` laid out back to back in run order. Does not fetch pending copies.
 */
bool prospero_cp_phys_merge(ProsperoGpuCp *cp, const ProsperoPhysRun *run,
                            int n, const void *now, const void *old);
/*
 * Where guest-physical `pa` lies in this process, if it is plain RAM; [ram,
 * end) is all of that RAM. prospero_cp_host_wrote(): somebody writes there who
 * is neither a vCPU nor one of the functions here.
 */
uint8_t *prospero_cp_host_ram(uint64_t pa, uint8_t **ram, uint8_t **end);
void prospero_cp_host_wrote(uint64_t pa, uint64_t len);
/* ProsperoDirtyOps.foreign() for one range of RAM. */
bool prospero_cp_foreign(uint64_t pa, uint64_t len, const uint32_t *since,
                         unsigned long *stale, uint32_t *now);
/*
 * Set while the question is only whether memory was written, or what comes
 * runs on the host GPU too: stores the host GPU has been given count as done.
 */
#define prospero_gpu_order_only (prospero_gpu_tls()->order_only)
/*
 * Reads of guest memory the host GPU was told to make and may not have made
 * yet. A write of ours that comes after them waits (gpu_vk_guest.c).
 */
extern uint32_t prospero_gpu_guest_reads;
extern void (*prospero_gpu_guest_read_wait_fn)(uint64_t pa, uint64_t len);
/* Number of runs, or -1: not mapped writable, not GCVM, or more than max. */
int prospero_cp_phys_runs(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint64_t len, ProsperoPhysRun *out, int max);
/* Where the byte at `va` is read from. False: nowhere. */
bool prospero_cp_phys_at(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                         uint64_t *pa);
/* Backend: memory whose newest contents are only on the host GPU. */
#define PROSPERO_PENDING_TARGETS 256
#define PROSPERO_PENDING_BUFFERS 16384
/* What the CP looks through at each access: more are merged first. */
#define PROSPERO_PENDING_MAX 1024
void prospero_gpu_pending_set(const ProsperoPhysRun *runs, int n);
bool prospero_gpu_pending_add(const ProsperoPhysRun *runs, int n);
bool prospero_gpu_pending_hit(uint64_t pa, uint64_t len);
/*
 * For who reads memory with prospero_gpu_pending_bypass(): has all that the
 * host GPU was told to write there arrived? With `wait`, once it has.
 */
bool prospero_cp_mem_arrived(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                             uint64_t len, bool wait);
/* Read-only check: mapped readable and does not overlap any pending GPU write. */
bool prospero_cp_mem_no_pending(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                                uint64_t len);
/* Any thread: the guest invalidated translations of the graphics hub. */
void prospero_gpu_vm_changed(void);
/*
 * Backend: while set on this thread, prospero_cp_* accesses do not fetch
 * pending targets. For checking a target against its own memory.
 */
void prospero_gpu_pending_bypass(bool on);
/*
 * The audio processor (BQL held): memory at an address of the process that
 * uses the GPU. False, and nothing copied, when no context has all of it.
 */
bool prospero_gpu_app_mem_rw(uint64_t va, void *buf, uint32_t len, bool wr);
/* Store everything that is only on the host GPU. */
bool prospero_gpu_cp_fetch_all(ProsperoGpuCp *cp);
/*
 * Display: is [pa, pa + len) current in RAM? If not it is fetched, now or by
 * the GPU thread when that is busy (then false: ask again next refresh).
 */
bool prospero_gpu_cp_scanout_ready(ProsperoGpuCp *cp, uint64_t pa,
                                   uint64_t len);
/*
 * Display: a scaled XRGB8888 copy of the surface at guest-physical `pa`, made
 * by the host GPU from a pending target, so nothing goes through guest RAM.
 */
typedef struct ProsperoScanoutReq {
    uint64_t pa;
    uint32_t w, h, pitch, sw_mode;
    uint32_t fmt;               /* HUBP surface format */
    bool swap_rb;
    uint32_t out_w, out_h;
} ProsperoScanoutReq;
/* 1: dst is filled. 0: ask again next refresh. -1: scan out guest RAM. */
int prospero_gpu_cp_scanout_image(ProsperoGpuCp *cp,
                                  const ProsperoScanoutReq *req,
                                  uint32_t *dst, size_t stride);
/* Backend: a render target is loaded, so the next settle has work to do. */
extern bool prospero_gpu_target_resident;
/* perf-max: a compute buffer's newest contents are only on the host GPU. */
extern bool prospero_gpu_buffers_pending;
/* perf-max: an end-of-pipe signal the guest has not been given yet. */
#define PROSPERO_SIGNAL_DWORDS 64u
#define PROSPERO_SIGNAL_DATA 6u         /* data_sel; not one of the packet's */
typedef struct ProsperoGpuSignal {
    void *queue;
    uint64_t addr, val;
    uint32_t data_sel, int_sel, context;
    uint8_t vmid;
    uint32_t ndata;             /* PROSPERO_SIGNAL_DATA: a small CP write */
    uint32_t data[PROSPERO_SIGNAL_DWORDS];
    bool written;               /* the host GPU has put it in memory itself */
} ProsperoGpuSignal;
/* Bytes at `addr` in guest memory. */
uint32_t prospero_gpu_signal_bytes(const ProsperoGpuSignal *sig);
/* The guest's GPU clock, 100 MHz. */
uint64_t prospero_gpu_clock(void);
/* How many there are. */
extern uint32_t prospero_gpu_signals_pending;
/* Backend, in order: give the oldest one. It failed: stop its queue. A reset
 * dropped it: nothing happens. */
typedef enum { PROSPERO_SIGNAL_GIVE, PROSPERO_SIGNAL_FAILED,
               PROSPERO_SIGNAL_DROP } ProsperoSignalEnd;
void prospero_gpu_cp_signal_done(ProsperoGpuCp *cp,
                                 const ProsperoGpuSignal *sig,
                                 ProsperoSignalEnd end);
/* A queue has work: do not wait for the host GPU now. */
bool prospero_gpu_cp_kicked(ProsperoGpuCp *cp);
/* Bumped when cached textures must be checked against memory again. */
extern uint32_t prospero_gpu_texture_gen;

bool prospero_cp_mem_equal(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                           const void *buf, uint64_t len);
bool prospero_cp_read_u32(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va,
                          uint32_t *out);
/*
 * Fast-path read pointer to a single 4 KiB GCVM guest RAM page with no pending
 * GPU writes/signals covering it. Returns NULL if fallback read is needed.
 */
const uint8_t *prospero_cp_page_read_ptr(ProsperoGpuCp *cp, uint8_t vmid,
                                         uint64_t va_page);
/* Could the dword there be read? Does not wait for what the host GPU has yet
 * to write there. */
bool prospero_cp_readable(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va);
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
/* Bytes of an index, and whether `*idx` ends a strip, fan or list. */
uint32_t prospero_cp_index_size(const CpPipelineState *st);
bool prospero_cp_restart_index(const CpPipelineState *st, uint32_t *idx);
void prospero_cp_zpass_add(ProsperoGpuCp *cp, uint64_t samples);

bool prospero_gpu_exec_cs(ProsperoGpuCp *cp, uint8_t vmid,
                          const CpPipelineState *st,
                          uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                          char *err, size_t err_len);

bool prospero_gpu_exec_draw(ProsperoGpuCp *cp, uint8_t vmid,
                            const CpPipelineState *st,
                            uint32_t index_count, bool has_index_buf,
                            uint64_t index_addr, const char **skip,
                            char *err, size_t err_len);

bool prospero_gpu_cp_set_backend(ProsperoGpuCp *cp, const char *name);
const char *prospero_gpu_cp_get_backend(const ProsperoGpuCp *cp);
bool prospero_gpu_cp_flush_at(ProsperoGpuCp *cp, const char *fn, int line);
#define prospero_gpu_cp_flush(cp) \
    prospero_gpu_cp_flush_at((cp), __func__, __LINE__)
/*
 * perf-max: end the current rendering; its targets may stay on the host GPU.
 * Enough before anything that reads memory through prospero_cp_mem_rw() and
 * friends, which fetch pending targets on demand. Other readers need a flush.
 */
bool prospero_gpu_cp_settle_at(ProsperoGpuCp *cp, const char *fn, int line);
#define prospero_gpu_cp_settle(cp) \
    prospero_gpu_cp_settle_at((cp), __func__, __LINE__)
/* perf-max: attribute the next render-target write-back (profiling). */
void prospero_gpu_prof_wb_site(const char *fn, int line);
void prospero_gpu_prof_wb_note(void);
bool prospero_cp_packet_keeps_targets(const uint32_t *w, uint32_t nwords);
/* perf-max: may compute buffers stay on the host GPU across this packet? */
bool prospero_cp_packet_small_write(const uint32_t *w, uint32_t nwords,
                                    ProsperoGpuSignal *sig);
bool prospero_cp_packet_keeps_buffers(const uint32_t *w, uint32_t nwords);

/*
 * Host-time accounting for GPU work (PROSPERO_GPU_PROF=1). Buckets are
 * reported to the QEMU log about every two seconds of host time.
 */
enum {
    PROSPERO_PROF_DRAW, PROSPERO_PROF_CS, PROSPERO_PROF_FLUSH,
    PROSPERO_PROF_SW_DRAW, PROSPERO_PROF_SW_CS, PROSPERO_PROF_RT_WRITEBACK,
    PROSPERO_PROF_SCANOUT, PROSPERO_PROF_RT_GPU, PROSPERO_PROF_RT_STORE,
    PROSPERO_PROF_CS_BIND, PROSPERO_PROF_CS_GPU, PROSPERO_PROF_CS_WB,
    /* perf-max: draw breakdown */
    PROSPERO_PROF_RT_LOAD, PROSPERO_PROF_DRAW_BIND, PROSPERO_PROF_DRAW_GPU,
    PROSPERO_PROF_DRAW_COMPILE, PROSPERO_PROF_TEX_HASH, PROSPERO_PROF_TEX_UPLOAD,
    PROSPERO_PROF_RT_HIT,
    PROSPERO_PROF_RT_VIEW, PROSPERO_PROF_CS_COMPILE, PROSPERO_PROF_CS_RESOLVE,
    PROSPERO_PROF_CS_RELEASE, PROSPERO_PROF_LOCK_WAIT, PROSPERO_PROF_BQL_WAIT,
    PROSPERO_PROF_SPV_FAST, PROSPERO_PROF_SPV_MISS, PROSPERO_PROF_RT_SKIP,
    PROSPERO_PROF_RT_LAZY,      /* target left on the host GPU */
    PROSPERO_PROF_RT_FETCH,     /* ... and stored because it was read */
    PROSPERO_PROF_CS_KEEP,      /* dispatch buffer still valid in VRAM */
    PROSPERO_PROF_CS_STORE,     /* ... stored to memory */
    PROSPERO_PROF_CS_SAME,      /* dispatch known to change nothing: skipped */
    PROSPERO_PROF_IDLE,         /* graphics thread without work */
    PROSPERO_PROF_N
};
bool prospero_gpu_prof_on(void);
int64_t prospero_gpu_prof_now(void);
void prospero_gpu_prof_add(unsigned bucket, int64_t start_ns);
void prospero_gpu_prof_frame(double ms);

/* Optional host wall-time trace. Owners are event numbers, never guest IDs. */
typedef struct GpuFrameSpan {
    uint64_t id, parent, previous;
} GpuFrameSpan;

#define GPU_FRAME_SELF UINT64_MAX
bool gpu_frame_tracing(void);
uint64_t gpu_frame_owner(void);
GpuFrameSpan gpu_frame_begin(const char *kind, uint64_t owner, uint64_t a,
                             uint64_t b, uint64_t c, uint64_t d);
void gpu_frame_end(GpuFrameSpan *span);
void gpu_frame_mark(const char *kind, uint64_t a, uint64_t b, uint64_t c,
                    uint64_t d);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(GpuFrameSpan, gpu_frame_end)
#define GPU_FRAME_SCOPE(var, kind) \
    g_auto(GpuFrameSpan) var = gpu_frame_begin(kind, gpu_frame_owner(), \
                                                0, 0, 0, 0)
#define GPU_FRAME_OWNED(var, kind, owner, value) \
    g_auto(GpuFrameSpan) var = gpu_frame_begin(kind, owner, value, 0, 0, 0)

/* Around a pipeline build: hold the guest if it takes long (cp_stall). */
void prospero_gpu_stall_begin(void);
void prospero_gpu_stall_end(void);
bool prospero_gpu_cp_scanout_read(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                                  uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                  uint32_t fmt, bool swap_rb,
                                  uint32_t *dst_bgra, int dst_stride);

#endif
