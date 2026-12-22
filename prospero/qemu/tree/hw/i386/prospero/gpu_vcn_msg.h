/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Decode message of the 13.20 VCN driver, and the host decoder interface.
 *
 * The layout is AMD's older UVD message (Mesa radeon_uvd.h, struct ruvd_msg),
 * not the VCN one of ac_vcn_dec.h.  Evidence is libSceVdecCore.native.sprx:
 * 0x39450 fills the header and the target, 0x36f10 the HEVC part, 0x37a60 the
 * scaling lists and 0x39bf0 the create message.  Offsets are from the start
 * of the message, which is VCN_MSG_BYTES long.
 */
#ifndef PROSPERO_GPU_VCN_MSG_H
#define PROSPERO_GPU_VCN_MSG_H

#define VCN_MSG_BYTES           0xde8u
#define VCN_SCALING_BYTES       0x3e8u

#define VCN_MSG_SIZE            0x00
#define VCN_MSG_TYPE            0x04    /* 0 create, 1 decode, 2 destroy */
#define VCN_MSG_HANDLE          0x08
#define VCN_MSG_FEEDBACK_NUMBER 0x0c
#define VCN_MSG_STREAM_TYPE     0x10    /* 0, 7: H.264; 0x10: HEVC; 0x11: VP9 */
#define VCN_MSG_WIDTH           0x18    /* decode only; create has 0x1c */
#define VCN_MSG_HEIGHT          0x1c    /* decode only; create has 0x20 */
#define VCN_MSG_BSD_SIZE        0x58    /* rounded up to 64 */
#define VCN_MSG_DT_PITCH        0x70    /* in samples */
#define VCN_MSG_DT_TILING       0x74    /* 0: linear */
#define VCN_MSG_DT_ARRAY        0x78    /* 0: linear */
#define VCN_MSG_DT_FIELD        0x7c
#define VCN_MSG_DT_LUMA         0x80    /* byte offsets in the target */
#define VCN_MSG_DT_CHROMA       0x88
/*
 * The bitstream address is rounded down to 64 bytes.  This is the number of
 * start codes in the bytes before the real data (0x3a1a0), to be skipped.
 */
#define VCN_MSG_STALE_CODES     0x98
#define VCN_MSG_CODEC           0xe4

#define VCN_MSG_CREATE          0
#define VCN_MSG_DECODE          1
#define VCN_MSG_DESTROY         2
#define VCN_STREAM_HEVC         0x10

/* sps_info_flags */
#define VCN_SPS_SCALING_LIST        BIT(0)
#define VCN_SPS_AMP                 BIT(1)
#define VCN_SPS_SAO                 BIT(2)
#define VCN_SPS_PCM                 BIT(3)
#define VCN_SPS_PCM_NO_LOOP_FILTER  BIT(4)
#define VCN_SPS_LONG_TERM           BIT(5)
#define VCN_SPS_TEMPORAL_MVP        BIT(6)
#define VCN_SPS_STRONG_INTRA        BIT(7)
#define VCN_SPS_SEPARATE_PLANES     BIT(8)

/* pps_info_flags */
#define VCN_PPS_DEPENDENT_SLICES    BIT(0)
#define VCN_PPS_OUTPUT_FLAG         BIT(1)
#define VCN_PPS_SIGN_HIDING         BIT(2)
#define VCN_PPS_CABAC_INIT          BIT(3)
#define VCN_PPS_CONSTRAINED_INTRA   BIT(4)
#define VCN_PPS_TRANSFORM_SKIP      BIT(5)
#define VCN_PPS_CU_QP_DELTA         BIT(6)
#define VCN_PPS_SLICE_CHROMA_QP     BIT(7)
#define VCN_PPS_WEIGHTED_PRED       BIT(8)
#define VCN_PPS_WEIGHTED_BIPRED     BIT(9)
#define VCN_PPS_TRANSQUANT_BYPASS   BIT(10)
#define VCN_PPS_TILES               BIT(11)
#define VCN_PPS_ENTROPY_SYNC        BIT(12)
#define VCN_PPS_UNIFORM_SPACING     BIT(13)
#define VCN_PPS_FILTER_TILES        BIT(14)
#define VCN_PPS_FILTER_SLICES       BIT(15)
#define VCN_PPS_DEBLOCK_OVERRIDE    BIT(16)
#define VCN_PPS_DEBLOCK_DISABLED    BIT(17)
#define VCN_PPS_LISTS_MODIFICATION  BIT(18)
#define VCN_PPS_SLICE_EXTENSION     BIT(19)

/* The codec part of a decode message for HEVC (at VCN_MSG_CODEC). */
typedef struct VcnHevcMsg {
    uint32_t sps_info_flags;                                    /* 0x00 */
    uint32_t pps_info_flags;
    uint8_t chroma_format;                                      /* 0x08 */
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t log2_max_pic_order_cnt_lsb_minus4;
    uint8_t sps_max_dec_pic_buffering_minus1;
    uint8_t log2_min_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_luma_coding_block_size;
    uint8_t log2_min_transform_block_size_minus2;
    uint8_t log2_diff_max_min_transform_block_size;             /* 0x10 */
    uint8_t max_transform_hierarchy_depth_inter;
    uint8_t max_transform_hierarchy_depth_intra;
    uint8_t pcm_sample_bit_depth_luma_minus1;
    uint8_t pcm_sample_bit_depth_chroma_minus1;
    uint8_t log2_min_pcm_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_pcm_luma_coding_block_size;
    uint8_t num_extra_slice_header_bits;
    uint8_t num_short_term_ref_pic_sets;                        /* 0x18 */
    uint8_t num_long_term_ref_pic_sps;
    uint8_t num_ref_idx_l0_default_active_minus1;
    uint8_t num_ref_idx_l1_default_active_minus1;
    int8_t pps_cb_qp_offset;
    int8_t pps_cr_qp_offset;
    int8_t pps_beta_offset_div2;
    int8_t pps_tc_offset_div2;
    uint8_t diff_cu_qp_delta_depth;                             /* 0x20 */
    uint8_t num_tile_columns_minus1;
    uint8_t num_tile_rows_minus1;
    uint8_t log2_parallel_merge_level_minus2;
    uint16_t column_width_minus1[19];                           /* 0x24 */
    uint16_t row_height_minus1[21];                             /* 0x4a */
    int8_t init_qp_minus26;                                     /* 0x74 */
    uint8_t num_delta_pocs_ref_rps_idx;
    uint8_t curr_idx;
    uint8_t reserved;
    int32_t curr_poc;                                           /* 0x78 */
    uint8_t ref_pic_list[16];                                   /* 0x7c */
    int32_t poc_list[16];                                       /* 0x8c */
    uint8_t ref_pic_set_st_curr_before[8];                      /* 0xcc */
    uint8_t ref_pic_set_st_curr_after[8];
    uint8_t ref_pic_set_lt_curr[8];
    uint8_t scaling_dc_16x16[6];                                /* 0xe4 */
    uint8_t scaling_dc_32x32[2];
    uint8_t highest_tid;                                        /* 0xec */
    uint8_t is_non_ref;
    uint8_t p010_mode;
    uint8_t msb_mode;                   /* 1: high bits of 16 (P010) */
    uint8_t luma_10to8;                                         /* 0xf0 */
    uint8_t chroma_10to8;
    uint8_t sclr_luma10to8;
    uint8_t sclr_chroma10to8;
} VcnHevcMsg;

QEMU_BUILD_BUG_ON(sizeof(VcnHevcMsg) != 0xf4);
QEMU_BUILD_BUG_ON(offsetof(VcnHevcMsg, curr_poc) != 0x78);
QEMU_BUILD_BUG_ON(offsetof(VcnHevcMsg, highest_tid) != 0xec);

/* One slice segment NAL unit, without its start code. */
typedef struct VcnSlice {
    uint32_t offset, size;
} VcnSlice;

/* A picture for the host decoder. Everything in it was range checked. */
typedef struct VcnHevcPicture {
    VcnHevcMsg msg;                     /* host byte order */
    uint32_t width, height;             /* luma samples */
    const uint8_t *scaling;             /* VCN_SCALING_BYTES, or NULL: flat */
    const uint8_t *bits;
    const VcnSlice *slice;
    unsigned slices;
    unsigned nal_type;                  /* of the first slice */
    unsigned st_rps_bits;               /* st_ref_pic_set() in its header */
} VcnHevcPicture;

/* NV12, or P010 (sample in the high bits), mapped for reading. */
typedef struct VcnFrame {
    const uint8_t *luma, *chroma;
    size_t pitch;                       /* bytes, of both planes */
    bool p010;
} VcnFrame;

typedef enum VcnHostResult {
    VCN_HOST_OK,
    VCN_HOST_NO_REF,                    /* a reference was never decoded */
    VCN_HOST_UNSUPPORTED,               /* no decoder for this format */
    VCN_HOST_FAILED,
} VcnHostResult;

/*
 * One decoder per codec instance, used by one thread at a time.  open()
 * returns NULL where the host has none.  decode() leaves 'frame' mapped on
 * VCN_HOST_OK until the next release(); it never waits without a limit.
 * Pictures stay available as references under their curr_idx until that index
 * is decoded again or the instance is closed.
 */
typedef struct VcnHost VcnHost;

VcnHost *vcn_host_open(void);
void vcn_host_close(VcnHost *h);
VcnHostResult vcn_host_hevc(VcnHost *h, const VcnHevcPicture *pic,
                            VcnFrame *frame);
void vcn_host_release(VcnHost *h);

#endif
