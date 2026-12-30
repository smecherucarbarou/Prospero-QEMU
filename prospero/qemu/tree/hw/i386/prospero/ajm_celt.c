/*
 * Prospero AJM codec jobs: codecs 15 and 17, the Opus CELT and SILK encoders,
 * on host libopus, and the dispatch of every codec job (codec 1, the ATRAC9
 * decoder, is in ajm_at9.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Codec ids are the index of the 13.20 kernel's codec name table (image offset
 * 0xe871c8, 22 entries, looked up by id at 0xc7a190): 1 "ATRAC9 Decoder",
 * 7 "AC3 Encoder", 10 "Dts Encoder", 15 "Opus CELT Encoder", 17 "Opus SILK
 * Encoder". libSceOpusSilkEnc, libSceAc3Enc and libSceDtsEnc register the
 * modules 0x11, 7 and 0xa.
 *
 * CELT contract (libSceOpusCeltEnc.sprx / libSceAudioSystem.sprx, 07.00):
 *  - Create (0x2e0..0x4bf) submits a control job, flags 0x6001
 *    (version 1 | RESET 0x2000 | INITIALIZE 0x4000), input sideband =
 *    56-byte settings block, output sideband = { s32 result; s32 internal }.
 *    Success requires result >= 0 (else 0x813f0017).
 *  - settings block (u32): +0x00 channels, +0x04 sample rate, +0x08 ?,
 *    +0x0c bitrate, +0x10 rate mode (0 VBR, 1 CBR, 2 constrained VBR),
 *    +0x14 bandwidth (0 auto, 1101..1105), +0x18 ?, +0x1c complexity,
 *    +0x20 force channels (0 auto), +0x24 packet loss %, +0x28 signal
 *    (0 auto), +0x2c ?, +0x30 frame size (samples per channel), +0x34
 *    phase inversion disabled.
 *  - Ctl changes are sent as a control job with SIDEBAND_CODEC (flags bits
 *    3..10, e.g. 0x0009) carrying the same block; RESET_STATE as 0x2001.
 *  - Encode: s16 interleaved input data buffer, output data buffer (packet
 *    capacity), output sideband 0x58 bytes: result, internal, +0x08 input
 *    bytes consumed, +0x0c output bytes written (the packet length),
 *    +0x10 u64 running total, +0x18 64 bytes codec info of which the
 *    encoder's final range is read from +0x50.
 *  - Application 2051 (OPUS_APPLICATION_RESTRICTED_LOWDELAY), rates
 *    8/12/16/24/48 kHz, 2.5..60 ms frames: regular Opus in CELT-only mode.
 *
 * SILK contract (libSceOpusSilkEnc.sprx, 13.20; the voice assistant's jobs of
 * runs 310 and 322):
 *  - Create (0x2e0) submits flags 0x6001, the 76-byte settings block and an
 *    8-byte result, and requires result >= 0.
 *  - settings block (u32), named by the ctl request that sets each word (jump
 *    table 0x4424): +0x00 application (2048), +0x04 sample rate, +0x08
 *    channels, +0x0c bitrate, +0x10 VBR constraint, +0x14 VBR, +0x18
 *    bandwidth, +0x1c maximum bandwidth (1101..1103), +0x20 largest packet,
 *    +0x24 complexity, +0x28 in-band FEC, +0x2c force channels (0 auto),
 *    +0x30 DTX, +0x34 packet loss %, +0x38 forced mode (1000, SILK only),
 *    +0x3c signal (0 auto, 3001), +0x40 and +0x44 zero, +0x48 frame size
 *    (samples per channel; 10, 20, 40 or 60 ms).
 *  - A ctl change is a settings job (flags 0x0009) before the next encode job;
 *    RESET_STATE is flags 0x2001.
 *  - Encode (flags 0x800000000801): input and output as for CELT, a 0x70-byte
 *    sideband with the same first 24 bytes, final range at +0x68. The library
 *    also returns +0x64 to one ctl; what the DSP puts there is not known, so
 *    it stays 0.
 *
 * The packets are produced by libopus and are not bit-identical to the
 * DSP's encoder; nothing in the guest depends on the exact bytes.
 *
 * Codecs 7 and 10 are refused (FATAL | UNSUPPORTED_FLAG): no AC-3 or DTS
 * encoder is connected to these jobs (ac3_enc.c and dts_enc.c are not wired
 * in, and their settings and encode jobs are not modelled), and a successful
 * create would promise packets that don't come. Audiod asks for each once a boot
 * (runs 310 and 322), logs "sceAc3EncCreateEncoder() failed: 0x80E00000,
 * 0x80000080" (the DTS one 0x80FA0000) and does not retry.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "ajm_acp.h"
#include "ajm_at9.h"

#ifdef PROSPERO_HAVE_OPUS
#include <opus.h>
#endif

#define AJM_CODEC_ATRAC9_DEC    1u
#define AJM_CODEC_AC3_ENC       7u
#define AJM_CODEC_DTS_ENC       10u
#define AJM_CODEC_OPUS_CELT_ENC 15u
#define AJM_CODEC_OPUS_SILK_ENC 17u
#define CELT_SETTINGS_BYTES     56u
#define SILK_SETTINGS_BYTES     76u
#define CELT_STREAM_SIDEBAND    0x58u
#define SILK_STREAM_SIDEBAND    0x70u
/* libopus's private ctl and value (opus_private.h): force SILK-only. */
#define OPUS_FORCE_MODE_REQUEST 11002
#define OPUS_MODE_SILK          1000

typedef struct AjmCodecInstance {
    uint32_t codec;
#ifdef PROSPERO_HAVE_OPUS
    OpusEncoder *enc;
#endif
    int32_t fs, channels, frame;
    uint32_t max_packet;                /* SILK: largest packet, bytes */
    uint64_t total;
    AjmAt9 *at9;                        /* codec 1 */
} AjmCodecInstance;

void prospero_ajm_codec_free(gpointer p)
{
    AjmCodecInstance *in = p;

#ifdef PROSPERO_HAVE_OPUS
    if (in->enc) {
        opus_encoder_destroy(in->enc);
    }
#endif
    prospero_ajm_at9_free(in->at9);
    g_free(in);
}

static const AjmBuffer *side(const AjmJob *job, bool out, unsigned nth)
{
    for (unsigned i = 0; i < job->nside; i++) {
        if (job->side[i].out == out && !nth--) {
            return &job->side[i];
        }
    }
    return NULL;
}

#ifdef PROSPERO_HAVE_OPUS
static const AjmBuffer *data(const AjmJob *job, bool out)
{
    for (unsigned i = 0; i < job->ndata; i++) {
        if (job->data[i].out == out) {
            return &job->data[i];
        }
    }
    return NULL;
}

static bool valid_frame(int32_t fs, int32_t frame)
{
    static const int mult[] = { 1, 2, 4, 8, 16, 24 };

    for (unsigned i = 0; i < ARRAY_SIZE(mult); i++) {
        if (frame == fs / 400 * mult[i]) {
            return true;
        }
    }
    return false;
}

/* A new encoder for a create job; returns AJM result bits. */
static uint32_t opus_open(AjmCodecInstance *in, int32_t fs, int32_t ch,
                          int application)
{
    int err = OPUS_OK;

    if ((fs != 8000 && fs != 12000 && fs != 16000 && fs != 24000 &&
         fs != 48000) || (ch != 1 && ch != 2)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAMETER;
    }
    if (in->enc) {
        opus_encoder_destroy(in->enc);
    }
    in->enc = opus_encoder_create(fs, ch, application, &err);
    if (!in->enc || err != OPUS_OK) {
        in->enc = NULL;
        return AJM_RESULT_FATAL | AJM_RESULT_CODEC_ERROR;
    }
    in->fs = fs;
    in->channels = ch;
    in->total = 0;
    return 0;
}

/* Apply a settings block; returns AJM result bits. */
static uint32_t celt_apply(AjmCodecInstance *in, const uint32_t *p, bool init)
{
    int32_t ch = p[0], fs = p[1], bitrate = p[3], mode = p[4], bw = p[5];
    int32_t complexity = p[7], force = p[8], loss = p[9], signal = p[10];
    int32_t frame = p[12], phase = p[13];

    if (init) {
        uint32_t result = opus_open(in, fs, ch,
                                    OPUS_APPLICATION_RESTRICTED_LOWDELAY);

        if (result) {
            return result;
        }
    } else if (!in->enc) {
        return AJM_RESULT_FATAL | AJM_RESULT_NOT_INITIALIZED;
    } else if (fs != in->fs || ch != in->channels) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    if (!valid_frame(in->fs, frame) || mode < 0 || mode > 2 ||
        (bw && (bw < OPUS_BANDWIDTH_NARROWBAND || bw > OPUS_BANDWIDTH_FULLBAND ||
                bw == OPUS_BANDWIDTH_MEDIUMBAND)) ||
        complexity < 0 || complexity > 10 || force < 0 || force > in->channels ||
        loss < 0 || loss > 100 ||
        (signal && signal != OPUS_SIGNAL_VOICE && signal != OPUS_SIGNAL_MUSIC)) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    in->frame = frame;
    if (opus_encoder_ctl(in->enc, OPUS_SET_BITRATE(bitrate)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_VBR(mode != 1)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_VBR_CONSTRAINT(mode == 2)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_BANDWIDTH(bw ? bw : OPUS_AUTO)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_COMPLEXITY(complexity)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_FORCE_CHANNELS(force ? force : OPUS_AUTO)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_PACKET_LOSS_PERC(loss)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_SIGNAL(signal ? signal : OPUS_AUTO)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_PHASE_INVERSION_DISABLED(phase != 0)) != OPUS_OK) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    return 0;
}

static uint32_t silk_apply(AjmCodecInstance *in, const uint32_t *p, bool init)
{
    int32_t application = p[0], fs = p[1], ch = p[2], bitrate = p[3];
    int32_t constraint = p[4], vbr = p[5], bw = p[6], max_bw = p[7];
    int32_t packet = p[8], complexity = p[9], fec = p[10], force = p[11];
    int32_t dtx = p[12], loss = p[13], mode = p[14], signal = p[15];
    int32_t frame = p[18];

    if (application != OPUS_APPLICATION_VOIP) {
        return (init ? AJM_RESULT_FATAL : 0) | AJM_RESULT_INVALID_PARAMETER;
    }
    if (init) {
        uint32_t result = opus_open(in, fs, ch, OPUS_APPLICATION_VOIP);

        if (result) {
            return result;
        }
    } else if (!in->enc) {
        return AJM_RESULT_FATAL | AJM_RESULT_NOT_INITIALIZED;
    } else if (fs != in->fs || ch != in->channels) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    if ((frame != in->fs / 100 && frame != in->fs / 50 &&
         frame != in->fs / 25 && frame != in->fs / 50 * 3) ||
        bitrate <= 0 || constraint < 0 || constraint > 1 ||
        vbr < 0 || vbr > 1 ||
        bw < OPUS_BANDWIDTH_NARROWBAND || bw > OPUS_BANDWIDTH_WIDEBAND ||
        max_bw < OPUS_BANDWIDTH_NARROWBAND ||
        max_bw > OPUS_BANDWIDTH_WIDEBAND || packet <= 0 ||
        complexity < 0 || complexity > 10 || fec < 0 || fec > 1 ||
        force < 0 || force > in->channels || dtx < 0 || dtx > 1 ||
        loss < 0 || loss > 100 || mode != OPUS_MODE_SILK ||
        (signal && signal != OPUS_SIGNAL_VOICE) || p[16] || p[17]) {
        /* A create that fails leaves no encoder to encode with. */
        if (init) {
            opus_encoder_destroy(in->enc);
            in->enc = NULL;
            return AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAMETER;
        }
        return AJM_RESULT_INVALID_PARAMETER;
    }
    in->frame = frame;
    in->max_packet = packet;
    force = force ? force : OPUS_AUTO;
    signal = signal ? signal : OPUS_AUTO;
    if (opus_encoder_ctl(in->enc, OPUS_SET_BITRATE(bitrate)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_VBR(vbr)) != OPUS_OK ||
        opus_encoder_ctl(in->enc,
                         OPUS_SET_VBR_CONSTRAINT(constraint)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_BANDWIDTH(bw)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_MAX_BANDWIDTH(max_bw)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_COMPLEXITY(complexity)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_INBAND_FEC(fec)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_FORCE_CHANNELS(force)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_DTX(dtx)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_PACKET_LOSS_PERC(loss)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_SET_SIGNAL(signal)) != OPUS_OK ||
        opus_encoder_ctl(in->enc, OPUS_FORCE_MODE_REQUEST,
                         (opus_int32)OPUS_MODE_SILK) != OPUS_OK) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    return 0;
}

static uint32_t encode_run(AjmAcp *s, AjmCodecInstance *in, const AjmJob *job,
                           uint32_t *consumed, uint32_t *written)
{
    const AjmBuffer *src = data(job, false), *dst = data(job, true);
    uint32_t need, room;
    g_autofree int16_t *pcm = NULL;
    g_autofree uint8_t *pkt = NULL;
    int n;

    if (!in->enc) {
        return AJM_RESULT_FATAL | AJM_RESULT_NOT_INITIALIZED;
    }
    if (!src || !dst) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    need = (uint32_t)in->frame * in->channels * 2;
    if (src->len < need) {
        return AJM_RESULT_PARTIAL_INPUT;
    }
    room = in->max_packet ? MIN(dst->len, in->max_packet) : dst->len;
    pcm = g_malloc(need);
    pkt = g_malloc(MAX(room, 1));
    if (!prospero_ajm_buffer_rw(s, src, 0, pcm, need, false)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
    }
    for (uint32_t i = 0; i < need / 2; i++) {
        pcm[i] = (int16_t)le16_to_cpu((uint16_t)pcm[i]);
    }
    n = opus_encode(in->enc, pcm, in->frame, pkt, (opus_int32)room);
    if (n == OPUS_BUFFER_TOO_SMALL) {
        return AJM_RESULT_NOT_ENOUGH_ROOM;
    }
    if (n < 0) {
        return AJM_RESULT_CODEC_ERROR;
    }
    if (!prospero_ajm_buffer_rw(s, dst, 0, pkt, n, true)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
    }
    *consumed = need;
    *written = n;
    in->total += in->frame;
    return 0;
}
#endif

bool prospero_ajm_codec_job(AjmAcp *s, GHashTable *instances, const AjmJob *job)
{
    gpointer key = GUINT_TO_POINTER(job->instance);
    AjmCodecInstance *in = g_hash_table_lookup(instances, key);
    const AjmBuffer *rs = side(job, true, 0), *settings = side(job, false, 0);
    uint32_t codec = job->codec != UINT32_MAX ? job->codec :
                     in ? in->codec : UINT32_MAX;
    uint32_t result = 0, consumed = 0, written = 0, size = CELT_STREAM_SIDEBAND;
    uint8_t sb[SILK_STREAM_SIDEBAND] = { 0 };
    uint64_t total = 0;

    if (!rs) {
        return false;               /* every codec job reports a result */
    }
    /* An instance fragment given to another codec starts over. */
    if (in && in->codec != codec) {
        g_hash_table_remove(instances, key);
        in = NULL;
    }
    if (codec != AJM_CODEC_ATRAC9_DEC && codec != AJM_CODEC_OPUS_CELT_ENC &&
        codec != AJM_CODEC_OPUS_SILK_ENC) {
        qemu_log_mask(LOG_UNIMP,
                      "prospero-ajm: codec %u jobs not implemented%s\n",
                      codec, codec == AJM_CODEC_AC3_ENC ? " (AC-3 encoder)" :
                      codec == AJM_CODEC_DTS_ENC ? " (DTS encoder)" : "");
        result = AJM_RESULT_FATAL | AJM_RESULT_UNSUPPORTED_FLAG;
        goto out;
    }
    if (!in) {
        in = g_new0(AjmCodecInstance, 1);
        in->codec = codec;
        g_hash_table_insert(instances, key, in);
    }
    if (codec == AJM_CODEC_ATRAC9_DEC) {
        if (!in->at9) {
            in->at9 = prospero_ajm_at9_new();
        }
        return prospero_ajm_at9_job(s, in->at9, job, rs);
    }
    if (codec == AJM_CODEC_OPUS_SILK_ENC) {
        size = SILK_STREAM_SIDEBAND;
    }
#ifdef PROSPERO_HAVE_OPUS
    {
        bool silk = codec == AJM_CODEC_OPUS_SILK_ENC;
        uint32_t need = silk ? SILK_SETTINGS_BYTES : CELT_SETTINGS_BYTES;
        uint32_t p[SILK_SETTINGS_BYTES / 4];
        bool init = job->flags & AJM_FLAG_INITIALIZE;
        bool codec_sb = job->flags & AJM_FLAG_SIDEBAND_CODEC_MASK;

        if (init || codec_sb) {
            if (!settings || settings->len < need ||
                !prospero_ajm_buffer_rw(s, settings, 0, p, need, false)) {
                result = AJM_RESULT_FATAL | AJM_RESULT_SIDEBAND_TRUNCATED;
                goto out;
            }
            for (unsigned i = 0; i < need / 4; i++) {
                p[i] = le32_to_cpu(p[i]);
            }
        }
        if ((job->flags & AJM_FLAG_RESET) && in->enc && !init) {
            opus_encoder_ctl(in->enc, OPUS_RESET_STATE);
            in->total = 0;
        }
        if (init || codec_sb) {
            result = silk ? silk_apply(in, p, init) : celt_apply(in, p, init);
        }
        if (!(result & AJM_RESULT_FATAL) && (job->has_run || data(job, false))) {
            result |= encode_run(s, in, job, &consumed, &written);
        }
        if (in->enc && rs->len >= size) {
            opus_uint32 range = 0;

            opus_encoder_ctl(in->enc, OPUS_GET_FINAL_RANGE(&range));
            stl_le_p(sb + (silk ? 0x68 : 0x50), range);
        }
    }
#else
    result = AJM_RESULT_FATAL | AJM_RESULT_CODEC_ERROR;   /* built without libopus */
#endif
out:
    total = in ? in->total : 0;
    stl_le_p(sb + 0, result);
    stl_le_p(sb + 4, 0);
    stl_le_p(sb + 8, consumed);
    stl_le_p(sb + 0xc, written);
    stq_le_p(sb + 0x10, total);
    qemu_log_mask(LOG_UNIMP, "prospero-ajm: codec %u instance %u flags 0x%" PRIx64 "%s "
                  "result 0x%x in %u out %u\n", codec, job->instance,
                  job->flags, job->has_run ? " run" : "", result, consumed, written);
    return prospero_ajm_buffer_rw(s, rs, 0, sb, MIN(rs->len, size), true);
}
