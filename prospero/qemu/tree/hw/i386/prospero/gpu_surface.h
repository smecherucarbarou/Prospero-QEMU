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
    uint32_t min_lod;           /* MIN_LOD, 1/256 of a level, from level 0 on */
    uint32_t base_array;
    uint32_t format;            /* unified number */
    RdnaFormat fmt;
    uint8_t dst_sel[4];
    bool compressed, meta_pipe_aligned;
    uint8_t bc;                 /* 0, or 1..7 for BC1..BC7 */
    uint8_t samples_log2;       /* MSAA images */
    uint8_t tail_slot;          /* normalized SW27 2D store, 0 outside tail */
} ProsperoImage;

/* One tiled 2D plane staged for bulk transfer to and from a linear copy. */
typedef struct ProsperoSurfPlane {
    uint64_t base;              /* pipe/bank XOR bits stripped */
    /* pbx: the pipe/bank XOR in bits 7:0. What else to XOR into bits 15:8 of
     * the address (the slice, the place in a mip tail) in its bits 15:8. */
    uint32_t width, height, pitch, bpe, sw_mode, pbx;
    uint64_t size;              /* tiled bytes */
    uint8_t *tiled;             /* guest bytes, fast clears expanded */
    uint8_t *linear;            /* linear shadow of loaded/stored pixels */
    bool shadow_later;          /* build `linear` from `tiled` when stored */
    bool tiled_later;           /* memory has `tiled`: read it when needed */
    /* With tiled_later: the keys say that all of it is this dword instead. */
    bool cleared;
    uint32_t clear_value;
    uint64_t dcc_base;          /* 0 without DCC */
    uint8_t *keys;              /* DCC keys as read */
    uint64_t nkeys;
    bool pipe_aligned;
    bool dcc_rx32;              /* flat 2D 64K_R_X, 4 Bpe, 1xaa, no XOR */
    int8_t keys_final;          /* prospero_surf_plane_keys_final; 0 unknown */
    /* perf-max: guest bytes and keys match tiled/keys while unwritten. */
    ProsperoMemWatch watch, key_watch;
    /* The bytes no pixel reaches are to be this too when it is stored. */
    bool pad_fill;
    uint32_t pad_value;
    /* Pages a store must leave alone (borrowed bitmap, counted from base's
     * page), or NULL. */
    const unsigned long *skip;
    /* And the blocks that `keys` calls cleared: those keys are newer. */
    bool skip_cleared;
} ProsperoSurfPlane;

uint32_t prospero_surf_cpp(uint32_t cb_fmt);
/* Call fn for all of [0, n) in pieces, on several threads when `texels` is
 * large. fn must not access guest memory. */
void prospero_surf_parallel(uint32_t n, uint64_t texels,
                            void (*fn)(void *opaque, uint32_t from,
                                       uint32_t to),
                            void *opaque);
/*
 * Are the DCC keys in memory what they will be after any store? A store only
 * marks blocks "uncompressed", so once every block with image pixels is, yes.
 */
bool prospero_surf_plane_keys_final(ProsperoSurfPlane *p);
/*
 * What the keys are once every block with image pixels is stored so. False:
 * that cannot be told. g_free() them. `edge` gets the offsets (uint64_t) of
 * those among the blocks not stored so yet that are partly outside the image:
 * there memory needs what they were cleared to.
 */
bool prospero_surf_plane_keys_stored(ProsperoSurfPlane *p, uint8_t **keys,
                                     GArray *edge);
/* The keys in memory were written after the plane was drawn on: from now on
 * its store leaves the blocks alone that they clear. */
bool prospero_surf_plane_keys_newer(ProsperoGpuCp *cp, uint8_t vmid,
                                    ProsperoSurfPlane *p);
/* The host GPU has stored it like that, before prospero_surf_plane_stored(). */
void prospero_surf_plane_keys_take(ProsperoSurfPlane *p, const uint8_t *keys);
/* Do four such keys say that their blocks are cleared? */
bool prospero_surf_keys_clear(uint32_t keys);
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
/* GFX10 16-pipe RX32. off is the byte address relative to color origin. */
uint64_t prospero_surf_rx32_key(uint64_t off, uint32_t pitch, bool aligned);
uint64_t prospero_surf_rx32_key_bytes(uint32_t pitch, uint32_t height);
uint64_t prospero_surf_plane_key_bytes(const ProsperoSurfPlane *p);
uint64_t prospero_surf_image_key_bytes(const ProsperoImage *img, uint64_t size);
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
/* Memory for `tiled` and `linear`, reused: NULL when there is none. */
void *prospero_surf_buf_new(size_t bytes);
void prospero_surf_buf_free(void *ptr);
/* The host GPU loaded p->tiled: a store compares with it all the same. */
void prospero_surf_plane_shadow_later(ProsperoSurfPlane *p);
void prospero_surf_plane_shadow_now(ProsperoSurfPlane *p);
/*
 * All of the plane's memory is to hold `value`, and the caller puts it into the
 * pixels: the next store sees to the bytes between them. False: not possible.
 */
bool prospero_surf_plane_fill(ProsperoSurfPlane *p, uint32_t value);
/* The host GPU was told to store the plane: memory has it, `tiled` does not. */
void prospero_surf_plane_stored(ProsperoGpuCp *cp, uint8_t vmid,
                                ProsperoSurfPlane *p);
/*
 * As prospero_surf_plane_fetch(), but the bytes stay in memory; only the DCC
 * keys are read. They have to be final for the bytes to be the plane.
 */
bool prospero_surf_plane_fetch_later(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const CpColorTarget *rt);
/* `tiled`, read now if it was left in memory. False: there is none. */
bool prospero_surf_plane_tiled_now(ProsperoGpuCp *cp, uint8_t vmid,
                                   ProsperoSurfPlane *p);
bool prospero_surf_plane_store_tiled(ProsperoGpuCp *cp, uint8_t vmid,
                                     ProsperoSurfPlane *p,
                                     const uint8_t *tiled);
bool prospero_surf_plane_store(ProsperoGpuCp *cp, uint8_t vmid,
                               ProsperoSurfPlane *plane,
                               const uint8_t *linear);
void prospero_surf_plane_free(ProsperoSurfPlane *plane);

/*
 * MSAA colour. Each sample is stored as its own plane behind sample 0. This is self
 * consistent for rendering, resolving and fetching, but it is not the hardware
 * element order.
 */
uint32_t prospero_surf_cb_samples(const CpColorTarget *rt);
bool prospero_surf_cb_sample(const CpColorTarget *rt, uint32_t height,
                             uint32_t sample, CpColorTarget *out);
/* Whether the samples of an element lie side by side: depth and stencil. */
bool prospero_surf_samples_adjoin(uint32_t cpp, uint32_t sw_mode,
                                  uint32_t samples_log2);
bool prospero_surf_image_load_sample(ProsperoGpuCp *cp, uint8_t vmid,
                                     const ProsperoImage *img, uint32_t x,
                                     uint32_t y, uint32_t sample,
                                     uint32_t out[4]);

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
/*
 * One level of a tiled, uncompressed image for the GPU detile pass: where its
 * elements lie in guest memory and how they become the host's texels. False
 * when the CPU has to read it (linear, DCC, or texels that need unpacking).
 */
typedef struct ProsperoSurfLevel {
    uint64_t addr;              /* guest address of the level */
    uint32_t bytes;             /* that may be read from it */
    uint32_t width, height, bpe;        /* in elements */
    bool rgba8;                 /* pick 8-bit channels into RGBA8 */
    /* A byte per channel: source byte 0..3, 4 for 0, 5 for 255. */
    uint32_t sel;
} ProsperoSurfLevel;
bool prospero_surf_image_clear_exact(const ProsperoImage *img);
/* Raw bytes of an image, with the clears of a compressed one written out. */
bool prospero_surf_image_fetch(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoImage *img, uint64_t va,
                               uint8_t *raw, uint64_t n);
bool prospero_surf_image_level_tiled(const ProsperoImage *img, uint32_t level,
                                     uint32_t slice, ProsperoTexelKind kind,
                                     ProsperoSurfLevel *out,
                                     ProsperoSurfWalkInfo *walk);
/* Fast 64-bit content hash over guest raw mip bytes for sound texture caching. */
bool prospero_surf_image_raw_hash(ProsperoGpuCp *cp, uint8_t vmid,
                                  const ProsperoImage *img, uint32_t first,
                                  uint32_t levels, uint32_t slice,
                                  uint64_t *hash_out, uint64_t *len_out);
bool prospero_surf_layered_mips(const ProsperoImage *img);
/* A thick 3D tile interleaves multiple Z slices in the same bytes. */
bool prospero_surf_image_thick_volume(const ProsperoImage *img);
/* For a thick volume this covers the containing slab, not a slice stride. */
bool prospero_surf_image_slice_range(const ProsperoImage *img, uint32_t slice,
                                     uint64_t *start, uint64_t *size);
/*
 * Padded upload range for one mip of a parsed 2D image. Packed levels
 * share the entire first tile. On false keep the whole image range, which
 * cache invalidation and write tracking still need in either case.
 */
bool prospero_surf_image_view_range(const ProsperoImage *img, uint64_t *start,
                                    uint64_t *size);
/* Prove that a normalized write and a single read use different texels
 * in a shared tile. Does not narrow physical tracking or invalidation. */
bool prospero_surf_image_tail_disjoint(const ProsperoImage *store,
                                       const ProsperoImage *read);
/*
 * Apply a T#'s MIN_LOD to the S# it is sampled with. A game that streams its
 * textures leaves the memory of the levels below unmapped.
 */
void prospero_surf_sampler_min_lod(const ProsperoImage *img,
                                   uint32_t ssharp[4]);
/* Guest range of a level and all smaller ones, in one slice. */
bool prospero_surf_image_levels_range(const ProsperoImage *img, uint32_t level,
                                      uint32_t slice, uint64_t *start,
                                      uint64_t *size);
/* Is the place of every mip level of an image with several slices known? */
bool prospero_surf_array_mips(const ProsperoImage *img);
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
/*
 * perf-max: the plane of a single-level 2D image, pipe/bank XOR set; what
 * image stores and a resident host image cover. False for other images.
 */
bool prospero_surf_image_plane(const ProsperoImage *img, ProsperoSurfPlane *p);
/* Rebase a mip of a 2D storage image, retaining its packed tail location. */
bool prospero_surf_store_level(ProsperoImage *img);
/*
 * An image of which one level is seen, as the image of that level alone, laid
 * out as prospero_surf_cb_plane() has it for a target. False: more levels.
 */
bool prospero_surf_image_one_level(const ProsperoImage *img,
                                   ProsperoImage *one);
/*
 * The same for many texels of level 0 of a 2D image: `rec` holds one record of
 * `dwords` dwords per texel, row by row, with the shader's channels and then a
 * marker that is not 0 where a texel was stored. Counts those in *stored.
 * Two dwords: a texel of 4 bytes as it goes to memory, and the marker.
 */
/*
 * Layers of a T# a layered store reaches, 0: none can be described. The store
 * goes to the T#'s base level, texel by texel as prospero_surf_image_store().
 */
uint32_t prospero_surf_store_layers(const ProsperoImage *img, bool sliced);
bool prospero_surf_store_slice(ProsperoImage *img, bool sliced);
/* Where each texel of the layers lies, in dwords from `base`; false: not so. */
bool prospero_surf_layers_table(const ProsperoImage *img, uint32_t layers,
                                uint64_t base, uint64_t span, uint32_t *tab);
void prospero_surf_layers_range(const ProsperoImage *img, uint32_t layers,
                                uint64_t *start, uint64_t *size);
/* `read` shows other levels of the image that `store` stores a level of. */
bool prospero_surf_levels_disjoint(const ProsperoImage *store,
                                   const ProsperoImage *read);
/*
 * Where one level of one slice of a depth or stencil surface starts, from the
 * surface's base. False in the mip tail, which has no plane of its own.
 */
bool prospero_surf_depth_view(uint32_t width, uint32_t height, uint32_t bpe,
                              uint32_t sw_mode, uint32_t levels, uint32_t level,
                              uint32_t slice, uint64_t *off);
bool prospero_surf_layers_store_marked(ProsperoGpuCp *cp, uint8_t vmid,
                                       const ProsperoImage *img,
                                       uint32_t layers, const uint8_t *rec,
                                       uint32_t dwords, uint32_t *stored);
bool prospero_surf_image_store_marked(ProsperoGpuCp *cp, uint8_t vmid,
                                      const ProsperoImage *img,
                                      const uint8_t *rec, uint32_t dwords,
                                      uint32_t *stored);
bool prospero_surf_sample(ProsperoGpuCp *cp, uint8_t vmid,
                          const ProsperoImage *img, const uint32_t ssharp[4],
                          float u, float v, uint32_t slice, float lod,
                          uint32_t out[4]);

#endif
