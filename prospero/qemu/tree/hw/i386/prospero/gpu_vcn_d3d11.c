/*
 * Host HEVC decoder of the Prospero VCN: Direct3D 11 video decoding.
 *
 * The guest's message is turned into the DXVA HEVC structures (short slice
 * format) the way FFmpeg's libavcodec/dxva2_hevc.c fills them.  The guest
 * names pictures by its own DPB index; this file keeps them in the slices of
 * a texture array and translates the indices.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"           /* BIT() in gpu_vcn_msg.h */
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "gpu_vcn_msg.h"

#ifdef _WIN32
#define COBJMACROS
#include <d3d11.h>
#include <dxva.h>

/* dxva.h packs to one byte; the driver reads exactly these layouts. */
QEMU_BUILD_BUG_ON(sizeof(DXVA_PicParams_HEVC) != 232);
QEMU_BUILD_BUG_ON(sizeof(DXVA_Slice_HEVC_Short) != 10);
QEMU_BUILD_BUG_ON(sizeof(DXVA_Qmatrix_HEVC) != VCN_SCALING_BYTES);

#define VCN_MIN_SLOTS       6
#define VCN_MAX_SLOTS       17
#define VCN_REFS            15          /* DXVA; the guest's list has 16 */
#define VCN_NO_INDEX        0x7f        /* this and above: no picture */
#define VCN_NO_ENTRY        0xff
#define VCN_BEGIN_US        1000000
#define VCN_MAP_US          2000000
#define VCN_STILL_DRAWING   ((HRESULT)0x8876021cu)  /* d3d9.h's name for it */

/* Own copies, so that no import library or initguid.h is needed. */
static const GUID vcn_iid_video_device = {
    0x10ec4d5b, 0x975a, 0x4689,
    { 0xb9, 0xe4, 0xd0, 0xaa, 0xc3, 0x0f, 0xe3, 0x33 }
};
static const GUID vcn_iid_video_context = {
    0x61f21c45, 0x3c0e, 0x4a74,
    { 0x9c, 0xea, 0x67, 0x10, 0x0d, 0x9a, 0xd5, 0xe4 }
};
static const GUID vcn_hevc_main = {
    0x5b11d51b, 0x2f4c, 0x4452,
    { 0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0 }
};
static const GUID vcn_hevc_main10 = {
    0x107af0e0, 0xef1a, 0x4d19,
    { 0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13 }
};

typedef struct VcnSlot {
    ID3D11VideoDecoderOutputView *view;
    uint8_t index;                      /* guest's, or VCN_NO_INDEX */
    uint64_t age;                       /* for eviction */
} VcnSlot;

struct VcnHost {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;

    ID3D11VideoDecoder *dec;
    ID3D11Texture2D *pictures, *staging;
    VcnSlot slot[VCN_MAX_SLOTS];
    unsigned slots;
    uint32_t width, height;             /* what 'dec' was made for */
    uint32_t tex_height;
    DXGI_FORMAT format;

    uint64_t decodes;
    uint32_t report;
    unsigned logged;                    /* failure kinds already reported */
    bool mapped, dead;
};

enum {
    VCN_LOG_PROFILE,
    VCN_LOG_CONFIG,
    VCN_LOG_RESOURCES,
};

static HMODULE vcn_d3d11_dll;

#define VCN_RELEASE(type, p)        \
    do {                            \
        if (p) {                    \
            type##_Release(p);      \
            (p) = NULL;             \
        }                           \
    } while (0)

static void vcn_log_once(VcnHost *h, unsigned kind, const char *why,
                         HRESULT hr)
{
    if (!(h->logged & (1u << kind))) {
        h->logged |= 1u << kind;
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: %s (0x%08x)\n", why,
                      (unsigned)hr);
    }
}

/* A removed device never comes back; fail all later calls at once. */
static VcnHostResult vcn_failed(VcnHost *h)
{
    if (ID3D11Device_GetDeviceRemovedReason(h->dev) != S_OK) {
        h->dead = true;
    }
    return VCN_HOST_FAILED;
}

void vcn_host_release(VcnHost *h)
{
    if (h && h->mapped) {
        ID3D11DeviceContext_Unmap(h->ctx, (ID3D11Resource *)h->staging, 0);
        h->mapped = false;
    }
}

static void vcn_destroy_decoder(VcnHost *h)
{
    unsigned i;

    vcn_host_release(h);
    for (i = 0; i < VCN_MAX_SLOTS; i++) {
        VCN_RELEASE(ID3D11VideoDecoderOutputView, h->slot[i].view);
    }
    VCN_RELEASE(ID3D11Texture2D, h->staging);
    VCN_RELEASE(ID3D11Texture2D, h->pictures);
    VCN_RELEASE(ID3D11VideoDecoder, h->dec);
}

void vcn_host_close(VcnHost *h)
{
    if (!h) {
        return;
    }
    vcn_destroy_decoder(h);
    VCN_RELEASE(ID3D11VideoContext, h->vctx);
    VCN_RELEASE(ID3D11VideoDevice, h->vdev);
    VCN_RELEASE(ID3D11DeviceContext, h->ctx);
    VCN_RELEASE(ID3D11Device, h->dev);
    g_free(h);
}

VcnHost *vcn_host_open(void)
{
    PFN_D3D11_CREATE_DEVICE create = NULL;
    const char *why = "no d3d11.dll";
    HRESULT hr = E_FAIL;
    VcnHost *h;

    if (!vcn_d3d11_dll) {
        vcn_d3d11_dll = LoadLibraryExA("d3d11.dll", NULL,
                                       LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (vcn_d3d11_dll) {
        create = (PFN_D3D11_CREATE_DEVICE)(void *)
            GetProcAddress(vcn_d3d11_dll, "D3D11CreateDevice");
    }
    h = g_new0(VcnHost, 1);
    if (create) {
        why = "no D3D11 video device";
        hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                    D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0,
                    D3D11_SDK_VERSION, &h->dev, NULL, &h->ctx);
    }
    if (SUCCEEDED(hr)) {
        hr = ID3D11Device_QueryInterface(h->dev, &vcn_iid_video_device,
                                         (void **)&h->vdev);
    }
    if (SUCCEEDED(hr)) {
        hr = ID3D11DeviceContext_QueryInterface(h->ctx, &vcn_iid_video_context,
                                                (void **)&h->vctx);
    }
    if (FAILED(hr)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: %s (0x%08x)\n", why,
                      (unsigned)hr);
        vcn_host_close(h);
        return NULL;
    }
    return h;
}

/* A new decoder starts with an empty DPB. */
static VcnHostResult vcn_create_decoder(VcnHost *h, uint32_t width,
                                        uint32_t height, DXGI_FORMAT format,
                                        unsigned slots)
{
    const GUID *profile = format == DXGI_FORMAT_P010 ? &vcn_hevc_main10
                                                     : &vcn_hevc_main;
    D3D11_VIDEO_DECODER_DESC desc = {
        .Guid = *profile,
        .SampleWidth = width,
        .SampleHeight = height,
        .OutputFormat = format,
    };
    D3D11_TEXTURE2D_DESC tex = {
        /* the alignment FFmpeg uses for HEVC surfaces */
        .Width = ROUND_UP(width, 128),
        .Height = ROUND_UP(height, 128),
        .MipLevels = 1,
        .ArraySize = slots,
        .Format = format,
        .SampleDesc.Count = 1,
        .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_DECODER,
    };
    D3D11_VIDEO_DECODER_CONFIG config;
    BOOL supported = FALSE;
    UINT count = 0, i;
    HRESULT hr;

    vcn_destroy_decoder(h);

    hr = ID3D11VideoDevice_CheckVideoDecoderFormat(h->vdev, profile, format,
                                                   &supported);
    if (FAILED(hr) || !supported) {
        vcn_log_once(h, VCN_LOG_PROFILE, "no HEVC decoder profile", hr);
        goto unsupported;
    }
    hr = ID3D11VideoDevice_GetVideoDecoderConfigCount(h->vdev, &desc, &count);
    for (i = 0; SUCCEEDED(hr) && i < count; i++) {
        hr = ID3D11VideoDevice_GetVideoDecoderConfig(h->vdev, &desc, i,
                                                     &config);
        if (SUCCEEDED(hr) && config.ConfigBitstreamRaw == 1) {
            break;
        }
    }
    if (FAILED(hr) || i >= count) {
        vcn_log_once(h, VCN_LOG_CONFIG, "no HEVC decoder for this size", hr);
        goto unsupported;
    }

    hr = ID3D11VideoDevice_CreateVideoDecoder(h->vdev, &desc, &config,
                                              &h->dec);
    if (SUCCEEDED(hr)) {
        hr = ID3D11Device_CreateTexture2D(h->dev, &tex, NULL, &h->pictures);
    }
    for (i = 0; SUCCEEDED(hr) && i < slots; i++) {
        D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC view = {
            .DecodeProfile = *profile,
            .ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D,
            .Texture2D.ArraySlice = i,
        };

        hr = ID3D11VideoDevice_CreateVideoDecoderOutputView(h->vdev,
                (ID3D11Resource *)h->pictures, &view, &h->slot[i].view);
        h->slot[i].index = VCN_NO_INDEX;
        h->slot[i].age = 0;
    }
    if (SUCCEEDED(hr)) {
        tex.ArraySize = 1;
        tex.Usage = D3D11_USAGE_STAGING;
        tex.BindFlags = 0;
        tex.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateTexture2D(h->dev, &tex, NULL, &h->staging);
    }
    if (FAILED(hr)) {
        vcn_log_once(h, VCN_LOG_RESOURCES, "cannot create the decoder", hr);
        vcn_destroy_decoder(h);
        return vcn_failed(h);
    }
    h->slots = slots;
    h->width = width;
    h->height = height;
    h->tex_height = tex.Height;
    h->format = format;
    return VCN_HOST_OK;

unsupported:
    vcn_failed(h);
    return VCN_HOST_UNSUPPORTED;
}

/* The slot that holds the guest's picture 'index', or -1. */
static int vcn_find(const VcnHost *h, uint8_t index)
{
    unsigned i;

    if (index < VCN_NO_INDEX) {
        for (i = 0; i < h->slots; i++) {
            if (h->slot[i].index == index) {
                return i;
            }
        }
    }
    return -1;
}

static void vcn_forget(VcnHost *h, uint8_t index)
{
    int i = vcn_find(h, index);

    if (i >= 0) {
        h->slot[i].index = VCN_NO_INDEX;
    }
}

/*
 * The slot to decode into.  'listed' and 'used' are bit masks of the slots
 * that the picture names and that it predicts from.
 */
static int vcn_target(const VcnHost *h, uint8_t index, uint32_t listed,
                      uint32_t used)
{
    const uint32_t keep[2] = { listed, used };
    int own = vcn_find(h, index);
    unsigned pass, i;

    if (own >= 0 && !(listed & (1u << own))) {
        return own;
    }
    /* Dropping a merely listed picture is the last resort. */
    for (pass = 0; pass < 2; pass++) {
        int best = -1;

        for (i = 0; i < h->slots; i++) {
            if (keep[pass] & (1u << i)) {
                continue;
            }
            if (h->slot[i].index == VCN_NO_INDEX) {
                return i;
            }
            if (best < 0 || h->slot[i].age < h->slot[best].age) {
                best = i;
            }
        }
        if (best >= 0) {
            return best;
        }
    }
    return -1;
}

/*
 * Picks the target slot and fills CurrPic and the reference lists.  The guest's
 * 16 entries are compacted into DXVA's 15, so the RPS arrays are renumbered.
 */
static VcnHostResult vcn_references(const VcnHost *h, const VcnHevcMsg *m,
                                    DXVA_PicParams_HEVC *pp, int *target)
{
    uint8_t rps[3][8], remap[16];
    uint32_t used_entries = 0, long_entries = 0, listed = 0, used = 0;
    int slot[16];
    unsigned i, j, n = 0, pending;

    memcpy(rps[0], m->ref_pic_set_st_curr_before, 8);
    memcpy(rps[1], m->ref_pic_set_st_curr_after, 8);
    memcpy(rps[2], m->ref_pic_set_lt_curr, 8);
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 8; j++) {
            if (rps[i][j] < 16) {
                used_entries |= 1u << rps[i][j];
                long_entries |= (i == 2) << rps[i][j];
            }
        }
    }
    for (i = 0; i < 16; i++) {
        slot[i] = vcn_find(h, m->ref_pic_list[i]);
        remap[i] = VCN_NO_ENTRY;
        if (slot[i] >= 0) {
            listed |= 1u << slot[i];
            if (used_entries & (1u << i)) {
                used |= 1u << slot[i];
            }
        } else if (used_entries & (1u << i)) {
            return VCN_HOST_NO_REF;
        }
    }

    *target = vcn_target(h, m->curr_idx, listed, used);
    pending = ctpop32(used_entries);
    if (*target < 0 || pending > VCN_REFS) {
        return VCN_HOST_FAILED;
    }
    pp->CurrPic.bPicEntry = *target;
    pp->CurrPicOrderCntVal = m->curr_poc;

    for (i = 0; i < 16; i++) {
        bool needed = used_entries & (1u << i);

        if (slot[i] < 0 || slot[i] == *target ||
            (!needed && n + pending >= VCN_REFS)) {
            continue;
        }
        pending -= needed;
        remap[i] = n;
        pp->RefPicList[n].bPicEntry = slot[i] |
                                      (long_entries & (1u << i) ? 0x80 : 0);
        pp->PicOrderCntValList[n] = m->poc_list[i];
        n++;
    }
    for (; n < VCN_REFS; n++) {
        pp->RefPicList[n].bPicEntry = VCN_NO_ENTRY;
    }
    for (j = 0; j < 8; j++) {
        pp->RefPicSetStCurrBefore[j] =
            rps[0][j] < 16 ? remap[rps[0][j]] : VCN_NO_ENTRY;
        pp->RefPicSetStCurrAfter[j] =
            rps[1][j] < 16 ? remap[rps[1][j]] : VCN_NO_ENTRY;
        pp->RefPicSetLtCurr[j] =
            rps[2][j] < 16 ? remap[rps[2][j]] : VCN_NO_ENTRY;
    }
    return VCN_HOST_OK;
}

/* Everything but the pictures' names, which vcn_references() fills. */
static void vcn_params(const VcnHevcPicture *pic, DXVA_PicParams_HEVC *pp)
{
    const VcnHevcMsg *m = &pic->msg;
    unsigned min_cb = m->log2_min_luma_coding_block_size_minus3 + 3;
    uint32_t sps = m->sps_info_flags, pps = m->pps_info_flags;
    bool pcm = sps & VCN_SPS_PCM;
    bool tiles = pps & VCN_PPS_TILES;
    bool irap = pic->nal_type >= 16 && pic->nal_type <= 23;
    unsigned i;

    pp->PicWidthInMinCbsY = pic->width >> min_cb;
    pp->PicHeightInMinCbsY = pic->height >> min_cb;
    pp->chroma_format_idc = m->chroma_format;
    pp->bit_depth_luma_minus8 = m->bit_depth_luma_minus8;
    pp->bit_depth_chroma_minus8 = m->bit_depth_chroma_minus8;
    pp->log2_max_pic_order_cnt_lsb_minus4 =
        m->log2_max_pic_order_cnt_lsb_minus4;

    pp->sps_max_dec_pic_buffering_minus1 = m->sps_max_dec_pic_buffering_minus1;
    pp->log2_min_luma_coding_block_size_minus3 =
        m->log2_min_luma_coding_block_size_minus3;
    pp->log2_diff_max_min_luma_coding_block_size =
        m->log2_diff_max_min_luma_coding_block_size;
    pp->log2_min_transform_block_size_minus2 =
        m->log2_min_transform_block_size_minus2;
    pp->log2_diff_max_min_transform_block_size =
        m->log2_diff_max_min_transform_block_size;
    pp->max_transform_hierarchy_depth_inter =
        m->max_transform_hierarchy_depth_inter;
    pp->max_transform_hierarchy_depth_intra =
        m->max_transform_hierarchy_depth_intra;
    pp->num_short_term_ref_pic_sets = m->num_short_term_ref_pic_sets;
    pp->num_long_term_ref_pics_sps = m->num_long_term_ref_pic_sps;
    pp->num_ref_idx_l0_default_active_minus1 =
        m->num_ref_idx_l0_default_active_minus1;
    pp->num_ref_idx_l1_default_active_minus1 =
        m->num_ref_idx_l1_default_active_minus1;
    pp->init_qp_minus26 = m->init_qp_minus26;
    pp->ucNumDeltaPocsOfRefRpsIdx = m->num_delta_pocs_ref_rps_idx;
    pp->wNumBitsForShortTermRPSInSlice = pic->st_rps_bits;

    pp->scaling_list_enabled_flag = !!(sps & VCN_SPS_SCALING_LIST);
    pp->amp_enabled_flag = !!(sps & VCN_SPS_AMP);
    pp->sample_adaptive_offset_enabled_flag = !!(sps & VCN_SPS_SAO);
    pp->pcm_enabled_flag = pcm;
    if (pcm) {
        pp->pcm_sample_bit_depth_luma_minus1 =
            m->pcm_sample_bit_depth_luma_minus1;
        pp->pcm_sample_bit_depth_chroma_minus1 =
            m->pcm_sample_bit_depth_chroma_minus1;
        pp->log2_min_pcm_luma_coding_block_size_minus3 =
            m->log2_min_pcm_luma_coding_block_size_minus3;
        pp->log2_diff_max_min_pcm_luma_coding_block_size =
            m->log2_diff_max_min_pcm_luma_coding_block_size;
        pp->pcm_loop_filter_disabled_flag =
            !!(sps & VCN_SPS_PCM_NO_LOOP_FILTER);
    }
    pp->long_term_ref_pics_present_flag = !!(sps & VCN_SPS_LONG_TERM);
    pp->sps_temporal_mvp_enabled_flag = !!(sps & VCN_SPS_TEMPORAL_MVP);
    pp->strong_intra_smoothing_enabled_flag = !!(sps & VCN_SPS_STRONG_INTRA);
    pp->dependent_slice_segments_enabled_flag =
        !!(pps & VCN_PPS_DEPENDENT_SLICES);
    pp->output_flag_present_flag = !!(pps & VCN_PPS_OUTPUT_FLAG);
    pp->num_extra_slice_header_bits = m->num_extra_slice_header_bits;
    pp->sign_data_hiding_enabled_flag = !!(pps & VCN_PPS_SIGN_HIDING);
    pp->cabac_init_present_flag = !!(pps & VCN_PPS_CABAC_INIT);

    pp->constrained_intra_pred_flag = !!(pps & VCN_PPS_CONSTRAINED_INTRA);
    pp->transform_skip_enabled_flag = !!(pps & VCN_PPS_TRANSFORM_SKIP);
    pp->cu_qp_delta_enabled_flag = !!(pps & VCN_PPS_CU_QP_DELTA);
    pp->pps_slice_chroma_qp_offsets_present_flag =
        !!(pps & VCN_PPS_SLICE_CHROMA_QP);
    pp->weighted_pred_flag = !!(pps & VCN_PPS_WEIGHTED_PRED);
    pp->weighted_bipred_flag = !!(pps & VCN_PPS_WEIGHTED_BIPRED);
    pp->transquant_bypass_enabled_flag = !!(pps & VCN_PPS_TRANSQUANT_BYPASS);
    pp->tiles_enabled_flag = tiles;
    pp->entropy_coding_sync_enabled_flag = !!(pps & VCN_PPS_ENTROPY_SYNC);
    pp->uniform_spacing_flag = !!(pps & VCN_PPS_UNIFORM_SPACING);
    pp->loop_filter_across_tiles_enabled_flag =
        tiles && (pps & VCN_PPS_FILTER_TILES);
    pp->pps_loop_filter_across_slices_enabled_flag =
        !!(pps & VCN_PPS_FILTER_SLICES);
    pp->deblocking_filter_override_enabled_flag =
        !!(pps & VCN_PPS_DEBLOCK_OVERRIDE);
    pp->pps_deblocking_filter_disabled_flag =
        !!(pps & VCN_PPS_DEBLOCK_DISABLED);
    pp->lists_modification_present_flag =
        !!(pps & VCN_PPS_LISTS_MODIFICATION);
    pp->slice_segment_header_extension_present_flag =
        !!(pps & VCN_PPS_SLICE_EXTENSION);
    pp->IrapPicFlag = irap;
    pp->IdrPicFlag = pic->nal_type == 19 || pic->nal_type == 20;
    pp->IntraPicFlag = irap;

    pp->pps_cb_qp_offset = m->pps_cb_qp_offset;
    pp->pps_cr_qp_offset = m->pps_cr_qp_offset;
    if (tiles) {
        pp->num_tile_columns_minus1 = m->num_tile_columns_minus1;
        pp->num_tile_rows_minus1 = m->num_tile_rows_minus1;
        for (i = 0; i <= m->num_tile_columns_minus1 &&
                    i < ARRAY_SIZE(pp->column_width_minus1); i++) {
            pp->column_width_minus1[i] = m->column_width_minus1[i];
        }
        for (i = 0; i <= m->num_tile_rows_minus1 &&
                    i < ARRAY_SIZE(pp->row_height_minus1); i++) {
            pp->row_height_minus1[i] = m->row_height_minus1[i];
        }
    }
    pp->diff_cu_qp_delta_depth = m->diff_cu_qp_delta_depth;
    pp->pps_beta_offset_div2 = m->pps_beta_offset_div2;
    pp->pps_tc_offset_div2 = m->pps_tc_offset_div2;
    pp->log2_parallel_merge_level_minus2 = m->log2_parallel_merge_level_minus2;
}

/* A driver buffer of at least 'need' bytes, or NULL (nothing to release). */
static void *vcn_get_buffer(VcnHost *h, D3D11_VIDEO_DECODER_BUFFER_TYPE type,
                            size_t need, UINT *size)
{
    void *data = NULL;
    UINT have = 0;

    if (FAILED(ID3D11VideoContext_GetDecoderBuffer(h->vctx, h->dec, type,
                                                   &have, &data))) {
        return NULL;
    }
    if (!data || have < need) {
        ID3D11VideoContext_ReleaseDecoderBuffer(h->vctx, h->dec, type);
        return NULL;
    }
    if (size) {
        *size = have;
    }
    return data;
}

static bool vcn_put_buffer(VcnHost *h, D3D11_VIDEO_DECODER_BUFFER_DESC *desc,
                           D3D11_VIDEO_DECODER_BUFFER_TYPE type, size_t size)
{
    desc->BufferType = type;
    desc->DataSize = size;
    return SUCCEEDED(ID3D11VideoContext_ReleaseDecoderBuffer(h->vctx, h->dec,
                                                             type));
}

static bool vcn_fill_buffer(VcnHost *h, D3D11_VIDEO_DECODER_BUFFER_DESC *desc,
                            D3D11_VIDEO_DECODER_BUFFER_TYPE type,
                            const void *data, size_t size)
{
    void *p = vcn_get_buffer(h, type, size, NULL);

    if (!p) {
        return false;
    }
    memcpy(p, data, size);
    return vcn_put_buffer(h, desc, type, size);
}

/*
 * The slices go into the bitstream buffer as annex B, padded to 128 bytes;
 * the padding counts as part of the last slice.
 */
static bool vcn_bitstream(VcnHost *h, const VcnHevcPicture *pic,
                          DXVA_Slice_HEVC_Short *slices,
                          D3D11_VIDEO_DECODER_BUFFER_DESC *desc)
{
    static const uint8_t start_code[] = { 0, 0, 1 };
    size_t need = 0, used = 0, pad;
    UINT size;
    uint8_t *p;
    unsigned i;

    for (i = 0; i < pic->slices; i++) {
        need += sizeof(start_code) + (size_t)pic->slice[i].size;
    }
    p = vcn_get_buffer(h, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, need, &size);
    if (!p) {
        return false;
    }
    for (i = 0; i < pic->slices; i++) {
        const VcnSlice *s = &pic->slice[i];

        slices[i].BSNALunitDataLocation = used;
        slices[i].SliceBytesInBuffer = sizeof(start_code) + s->size;
        slices[i].wBadSliceChopping = 0;
        memcpy(p + used, start_code, sizeof(start_code));
        memcpy(p + used + sizeof(start_code), pic->bits + s->offset, s->size);
        used += sizeof(start_code) + s->size;
    }
    pad = MIN(-used & 127, size - used);
    memset(p + used, 0, pad);
    slices[pic->slices - 1].SliceBytesInBuffer += pad;
    return vcn_put_buffer(h, desc, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM,
                          used + pad);
}

/* One frame into 'target'. */
static bool vcn_decode(VcnHost *h, const VcnHevcPicture *pic,
                       const DXVA_PicParams_HEVC *pp, int target)
{
    D3D11_VIDEO_DECODER_BUFFER_DESC desc[4] = { 0 };
    g_autofree DXVA_Slice_HEVC_Short *slices = NULL;
    int64_t limit = g_get_monotonic_time() + VCN_BEGIN_US;
    unsigned n = 0;
    HRESULT hr;
    bool ok;

    slices = g_new(DXVA_Slice_HEVC_Short, pic->slices);
    for (;;) {
        hr = ID3D11VideoContext_DecoderBeginFrame(h->vctx, h->dec,
                h->slot[target].view, 0, NULL);
        if ((hr != E_PENDING && hr != DXGI_ERROR_WAS_STILL_DRAWING &&
             hr != VCN_STILL_DRAWING) ||
            g_get_monotonic_time() >= limit) {
            break;
        }
        g_usleep(1000);
    }
    if (FAILED(hr)) {
        return false;
    }

    ok = vcn_fill_buffer(h, &desc[n++],
                         D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
                         pp, sizeof(*pp));
    /* Without scaling_list_enabled_flag there is no matrix to send. */
    if (ok && (pic->msg.sps_info_flags & VCN_SPS_SCALING_LIST)) {
        ok = vcn_fill_buffer(h, &desc[n++],
                D3D11_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
                pic->scaling, sizeof(DXVA_Qmatrix_HEVC));
    }
    ok = ok && vcn_bitstream(h, pic, slices, &desc[n++]);
    ok = ok && vcn_fill_buffer(h, &desc[n++],
                               D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
                               slices, pic->slices * sizeof(*slices));
    ok = ok && SUCCEEDED(ID3D11VideoContext_SubmitDecoderBuffers(h->vctx,
                                                            h->dec, n, desc));
    hr = ID3D11VideoContext_DecoderEndFrame(h->vctx, h->dec);
    return ok && SUCCEEDED(hr);
}

/* Copies the slot out and maps it, without ever blocking in the driver. */
static VcnHostResult vcn_readback(VcnHost *h, int slot, VcnFrame *frame)
{
    D3D11_MAPPED_SUBRESOURCE map;
    int64_t limit;
    HRESULT hr;

    ID3D11DeviceContext_CopySubresourceRegion(h->ctx,
            (ID3D11Resource *)h->staging, 0, 0, 0, 0,
            (ID3D11Resource *)h->pictures, slot, NULL);
    ID3D11DeviceContext_Flush(h->ctx);

    limit = g_get_monotonic_time() + VCN_MAP_US;
    for (;;) {
        hr = ID3D11DeviceContext_Map(h->ctx, (ID3D11Resource *)h->staging, 0,
                                     D3D11_MAP_READ,
                                     D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
            break;
        }
        if (g_get_monotonic_time() >= limit) {
            /* A hung engine: do not make the guest wait for it again. */
            h->dead = true;
            return VCN_HOST_FAILED;
        }
        g_usleep(200);
    }
    if (FAILED(hr)) {
        return vcn_failed(h);
    }
    h->mapped = true;
    frame->luma = map.pData;
    frame->chroma = frame->luma + (size_t)map.RowPitch * h->tex_height;
    frame->pitch = map.RowPitch;
    frame->p010 = h->format == DXGI_FORMAT_P010;
    return VCN_HOST_OK;
}

VcnHostResult vcn_host_hevc(VcnHost *h, const VcnHevcPicture *pic,
                            VcnFrame *frame)
{
    const VcnHevcMsg *m = &pic->msg;
    DXVA_PicParams_HEVC pp = { 0 };
    DXGI_FORMAT format;
    VcnHostResult r;
    unsigned slots;
    int target;

    vcn_host_release(h);
    if (h->dead) {
        return VCN_HOST_FAILED;
    }
    if (m->chroma_format != 1 ||
        (m->sps_info_flags & VCN_SPS_SEPARATE_PLANES) ||
        m->bit_depth_luma_minus8 > 2 || m->bit_depth_chroma_minus8 > 2 ||
        ((m->sps_info_flags & VCN_SPS_SCALING_LIST) && !pic->scaling)) {
        r = VCN_HOST_UNSUPPORTED;
        goto fail;
    }
    if (m->curr_idx >= VCN_NO_INDEX || !pic->slices) {
        return VCN_HOST_FAILED;
    }

    format = m->bit_depth_luma_minus8 || m->bit_depth_chroma_minus8
             ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    slots = MIN(MAX(m->sps_max_dec_pic_buffering_minus1 + 3, VCN_MIN_SLOTS),
                VCN_MAX_SLOTS);
    if (!h->dec || h->width != pic->width || h->height != pic->height ||
        h->format != format || h->slots != slots) {
        r = vcn_create_decoder(h, pic->width, pic->height, format, slots);
        if (r != VCN_HOST_OK) {
            return r;
        }
    }

    vcn_params(pic, &pp);
    r = vcn_references(h, m, &pp, &target);
    if (r != VCN_HOST_OK) {
        goto fail;
    }
    if (!++h->report) {
        h->report = 1;
    }
    pp.StatusReportFeedbackNumber = h->report;

    /* Both the old picture of this index and the target's are gone now. */
    vcn_forget(h, m->curr_idx);
    h->slot[target].index = VCN_NO_INDEX;

    r = vcn_decode(h, pic, &pp, target) ? vcn_readback(h, target, frame)
                                        : vcn_failed(h);
    if (r == VCN_HOST_OK) {
        h->slot[target].index = m->curr_idx;
        h->slot[target].age = ++h->decodes;
    }
    return r;

fail:
    /* A later picture must not predict from what this index held before. */
    vcn_forget(h, m->curr_idx);
    return r;
}

#else /* !_WIN32 */

VcnHost *vcn_host_open(void)
{
    return NULL;
}

void vcn_host_close(VcnHost *h)
{
}

VcnHostResult vcn_host_hevc(VcnHost *h, const VcnHevcPicture *pic,
                            VcnFrame *frame)
{
    return VCN_HOST_UNSUPPORTED;
}

void vcn_host_release(VcnHost *h)
{
}

#endif
