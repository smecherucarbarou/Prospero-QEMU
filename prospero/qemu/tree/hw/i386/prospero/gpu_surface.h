/*
 * Prospero GPU surface addressing (GFX10 swizzle approximation), mip layout,
 * DCC fast-clear metadata, color buffer access and texture sampling.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_SURFACE_H
#define PROSPERO_GPU_SURFACE_H

#include "gpu_cp.h"
#include "rdna_ir.h"

/* CB_COLOR_INFO.FORMAT subset */
typedef enum ProsperoSurfFmt {
    PS_FMT_INVALID     = 0,
    PS_FMT_8           = 1,
    PS_FMT_16          = 2,
    PS_FMT_8_8         = 3,
    PS_FMT_32          = 4,
    PS_FMT_16_16       = 5,
    PS_FMT_10_11_11    = 6,
    PS_FMT_2_10_10_10  = 9,
    PS_FMT_8_8_8_8     = 10,
    PS_FMT_32_32       = 11,
    PS_FMT_16_16_16_16 = 12,
    PS_FMT_32_32_32_32 = 14,
    PS_FMT_5_6_5       = 16,
} ProsperoSurfFmt;

/* DCC clear codes (one key byte per 256-byte color block) */
#define PS_DCC_CLEAR_0000    0x00u
#define PS_DCC_CLEAR_REG     0x20u
#define PS_DCC_CLEAR_0001    0x40u
#define PS_DCC_CLEAR_1110    0x80u
#define PS_DCC_CLEAR_1111    0xc0u
#define PS_DCC_UNCOMPRESSED  0xffu

/* Unified 2D/mip/slice surface descriptor */
typedef struct ProsperoSurfDesc {
    uint64_t base;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_px;
    uint32_t cpp;
    uint32_t sw_mode;
    uint32_t pipe_bank_xor;
    uint32_t levels;
    uint32_t block;             /* texels per element edge: 4 for BCn */
} ProsperoSurfDesc;

/* Decoded GFX10 image descriptor (T#) */
typedef struct ProsperoImage {
    uint64_t base;
    uint64_t meta;
    uint32_t width, height, depth;
    uint32_t pitch;
    uint32_t sw_mode, pipe_bank_xor;
    uint32_t type;              /* 8..15 */
    uint32_t base_level, last_level, levels;
    uint32_t base_array;
    uint32_t format;            /* unified number */
    RdnaFormat fmt;
    uint8_t dst_sel[4];
    bool compressed, meta_pipe_aligned;
    uint8_t bc;                 /* 0, or 1..7 for BC1..BC7 */
    uint8_t samples_log2;       /* MSAA images */
} ProsperoImage;

/* One tiled 2D plane staged for bulk transfer to and from a linear copy. */
typedef struct ProsperoSurfPlane {
    uint64_t base;              /* pipe/bank XOR bits stripped */
    uint32_t width, height, pitch, bpe, sw_mode, pbx;
    uint64_t size;              /* tiled bytes */
    uint8_t *tiled;             /* guest bytes, fast clears expanded */
    uint8_t *linear;            /* linear shadow of loaded/stored pixels */
    uint64_t dcc_base;          /* 0 without DCC */
    uint8_t *keys;              /* DCC keys as read */
    uint64_t nkeys;
    bool pipe_aligned;
    int8_t keys_final;          /* prospero_surf_plane_keys_final; 0 unknown */
    /* perf-max: guest bytes and keys match tiled/keys while unwritten. */
    ProsperoMemWatch watch, key_watch;
    /* Pages a store must leave alone (borrowed bitmap, counted from base's
     * page), or NULL. */
    const unsigned long *skip;
} ProsperoSurfPlane;

uint32_t prospero_surf_cpp(uint32_t cb_fmt);
/*
 * Are the DCC keys in memory what they will be after any store? A store only
 * marks blocks "uncompressed", so once every block with image pixels is, yes.
 */
bool prospero_surf_plane_keys_final(ProsperoSurfPlane *p);
void prospero_surf_tile_dims(uint32_t cpp, uint32_t sw_mode,
                             uint32_t *tile_w, uint32_t *tile_h,
                             uint32_t *tile_bytes);
uint64_t prospero_surf_pixel_offset(uint32_t x, uint32_t y, uint32_t pitch_px,
                                    uint32_t cpp, uint32_t sw_mode);
uint64_t prospero_surf_pixel_offset_pbx(uint32_t x, uint32_t y,
                                        uint32_t pitch_px, uint32_t cpp,
                                        uint32_t sw_mode,
                                        uint32_t pipe_bank_xor);
uint64_t prospero_surf_addr_2d(const ProsperoSurfDesc *d, uint32_t x, uint32_t y,
                               uint32_t slice, uint32_t mip);
uint64_t prospero_surf_dcc_offset(uint64_t surf_off, uint32_t pipe_bank_xor,
                                  bool pipe_aligned);

/*
 * Color buffers. Pixel values are shader register values in R,G,B,A order
 * (float bits, or integers for UINT/SINT targets).
 */
bool prospero_surf_cb_supported(const CpColorTarget *rt);
bool prospero_surf_read_pixel(ProsperoGpuCp *cp, uint8_t vmid,
                              const CpColorTarget *rt,
                              uint32_t x, uint32_t y, uint32_t rgba[4]);
bool prospero_surf_write_pixel(ProsperoGpuCp *cp, uint8_t vmid,
                               const CpColorTarget *rt,
                               uint32_t x, uint32_t y, const uint32_t rgba[4],
                               uint32_t chan_mask);
/* CB_ELIMINATE_FAST_CLEAR: materialise the block holding (x, y) if cleared. */
bool prospero_surf_resolve_clear(ProsperoGpuCp *cp, uint8_t vmid,
                                 const CpColorTarget *rt,
                                 uint32_t x, uint32_t y);

/*
 * Bulk access used by the host GPU backend. The linear buffer holds
 * width * height elements in guest component order. Loading expands DCC fast
 * clears; storing writes only what differs from what was loaded.
 */
bool prospero_surf_cb_plane(const CpColorTarget *rt, uint32_t width,
                            uint32_t height, ProsperoSurfPlane *plane,
                            RdnaFormat *fmt, uint32_t *swap);
bool prospero_surf_linear_plane(uint64_t base, uint32_t width, uint32_t height,
                                uint32_t pitch, uint32_t bpe, uint32_t sw_mode,
                                ProsperoSurfPlane *plane);
bool prospero_surf_plane_fetch(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *p, const CpColorTarget *rt);
void prospero_surf_plane_detile(ProsperoSurfPlane *p, uint8_t *linear);
/* Element format, RGBA channel per memory component, swizzle, XOR of a CB. */
bool prospero_surf_cb_layout(const CpColorTarget *rt, RdnaFormat *fmt,
                             uint8_t chan[4], uint32_t *sw_mode,
                             uint32_t *pbx);
/*
 * True when fetching `fresh` with `rt` would reproduce cached->tiled/keys.
 * fresh->watch is then set up, for the caller to keep with those bytes.
 */
bool prospero_surf_plane_guest_same(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoSurfPlane *cached,
                                    ProsperoSurfPlane *fresh,
                                    const CpColorTarget *rt);
bool prospero_surf_plane_load(ProsperoGpuCp *cp, uint8_t vmid,
                              ProsperoSurfPlane *plane,
                              const CpColorTarget *rt, uint8_t *linear);
/* perf-max: the plane's tiling table, for tiling on the host GPU. */
typedef struct ProsperoSurfWalkInfo {
    uint32_t tw, th, tb, tpr, tw_shift, tw_mask, th_shift, th_mask;
    uint32_t *tab;              /* tw * th in-tile byte offsets, read only */
} ProsperoSurfWalkInfo;
/* Drops the table; use g_auto(ProsperoSurfWalkInfo) wi = { 0 }. */
void prospero_surf_walk_info_clear(ProsperoSurfWalkInfo *wi);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(ProsperoSurfWalkInfo,
                                 prospero_surf_walk_info_clear)
bool prospero_surf_plane_walk_info(const ProsperoSurfPlane *p,
                                   ProsperoSurfWalkInfo *wi);
bool prospero_surf_plane_store_tiled(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const uint8_t *tiled);
bool prospero_surf_plane_store(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *plane,
                               const uint8_t *linear);
void prospero_surf_plane_free(ProsperoSurfPlane *plane);

/*
 * MSAA. Each sample is stored as its own plane behind sample 0. This is self
 * consistent for rendering, resolving and fetching, but it is not the hardware
 * element order.
 */
uint32_t prospero_surf_cb_samples(const CpColorTarget *rt);
bool prospero_surf_cb_sample(const CpColorTarget *rt, uint32_t height,
                             uint32_t sample, CpColorTarget *out);
void prospero_surf_image_sample_plane(const ProsperoImage *img,
                                      uint32_t sample, ProsperoImage *out);

/* Texture upload: one mip level of one slice, DST_SEL applied. */
typedef enum ProsperoTexelKind {
    PROSPERO_TEXEL_RGBA8 = 0,
    PROSPERO_TEXEL_RGBA32F,
    PROSPERO_TEXEL_BLOCKS,      /* raw BCn blocks, DST_SEL not applied */
} ProsperoTexelKind;
bool prospero_surf_image_read_level(ProsperoGpuCp *cp, uint8_t vmid,
                                    const ProsperoImage *img, uint32_t level,
                                    uint32_t slice, ProsperoTexelKind kind,
                                    uint8_t *out);
/* Fast 64-bit content hash over guest raw mip bytes for sound texture caching. */
bool prospero_surf_image_raw_hash(ProsperoGpuCp *cp, uint8_t vmid,
                                  const ProsperoImage *img, uint32_t first,
                                  uint32_t levels, uint32_t slice,
                                  uint64_t *hash_out, uint64_t *len_out);
/* perf-max: guest range every mip level of one slice is read from. */
bool prospero_surf_image_slice_range(const ProsperoImage *img, uint32_t slice,
                                     uint64_t *start, uint64_t *size);
/* Guest range an image occupies, for hazard checks. */
void prospero_surf_image_range(const ProsperoImage *img, uint64_t *start,
                               uint64_t *size);

/* Images. A null descriptor reads zeros and ignores writes. */
bool prospero_surf_parse_image(const uint32_t tsharp[8], ProsperoImage *img);
bool prospero_surf_image_load(ProsperoGpuCp *cp, uint8_t vmid,
                              const ProsperoImage *img, uint32_t x,
                              uint32_t y, uint32_t slice, uint32_t mip,
                              uint32_t out[4]);
bool prospero_surf_image_store(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint32_t x,
                               uint32_t y, uint32_t slice, uint32_t mip,
                               const uint32_t in[4]);
bool prospero_surf_sample(ProsperoGpuCp *cp, uint8_t vmid,
                          const ProsperoImage *img, const uint32_t ssharp[4],
                          float u, float v, uint32_t slice, float lod,
                          uint32_t out[4]);

#endif
