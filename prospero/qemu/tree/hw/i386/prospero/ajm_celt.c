/*
 * Prospero AJM codec jobs: codec 15, "Opus CELT Encoder", on host libopus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Contract (libSceOpusCeltEnc.sprx / libSceAudioSystem.sprx, 07.00):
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
 * The packets are produced by libopus and are not bit-identical to the
 * DSP's encoder; nothing in the guest depends on the exact bytes.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "ajm_acp.h"

#ifdef PROSPERO_HAVE_OPUS
#include <opus.h>
#endif

#define AJM_CODEC_ATRAC9_DEC    1u
#define AJM_CODEC_OPUS_CELT_ENC 15u
#define CELT_SETTINGS_BYTES     56u
#define CELT_STREAM_SIDEBAND    0x58u

typedef struct AjmCodecInstance {
    uint32_t codec;
#ifdef PROSPERO_HAVE_OPUS
    OpusEncoder *enc;
#endif
    int32_t fs, channels, frame;
    uint64_t total;
    uint32_t at9_frame, at9_frames;     /* bytes per frame, frames a superframe */
} AjmCodecInstance;

void prospero_ajm_codec_free(gpointer p)
{
    AjmCodecInstance *in = p;

#ifdef PROSPERO_HAVE_OPUS
    if (in->enc) {
        opus_encoder_destroy(in->enc);
    }
#endif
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

static const AjmBuffer *data(const AjmJob *job, bool out)
{
    for (unsigned i = 0; i < job->ndata; i++) {
        if (job->data[i].out == out) {
            return &job->data[i];
        }
    }
    return NULL;
}

#ifdef PROSPERO_HAVE_OPUS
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

/* Apply a settings block; returns AJM result bits. */
static uint32_t celt_apply(AjmCodecInstance *in, const uint32_t *p, bool init)
{
    int32_t ch = p[0], fs = p[1], bitrate = p[3], mode = p[4], bw = p[5];
    int32_t complexity = p[7], force = p[8], loss = p[9], signal = p[10];
    int32_t frame = p[12], phase = p[13];
    int err = OPUS_OK;

    if (init) {
        if ((fs != 8000 && fs != 12000 && fs != 16000 && fs != 24000 &&
             fs != 48000) || (ch != 1 && ch != 2)) {
            return AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAMETER;
        }
        if (in->enc) {
            opus_encoder_destroy(in->enc);
        }
        in->enc = opus_encoder_create(fs, ch, OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                                      &err);
        if (!in->enc || err != OPUS_OK) {
            in->enc = NULL;
            return AJM_RESULT_FATAL | AJM_RESULT_CODEC_ERROR;
        }
        in->fs = fs;
        in->channels = ch;
        in->total = 0;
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

static uint32_t celt_encode(AjmAcp *s, AjmCodecInstance *in, const AjmJob *job,
                            uint32_t *consumed, uint32_t *written)
{
    const AjmBuffer *src = data(job, false), *dst = data(job, true);
    uint32_t need;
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
    pcm = g_malloc(need);
    pkt = g_malloc(MAX(dst->len, 1));
    if (!prospero_ajm_buffer_rw(s, src, 0, pcm, need, false)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
    }
    for (uint32_t i = 0; i < need / 2; i++) {
        pcm[i] = (int16_t)le16_to_cpu((uint16_t)pcm[i]);
    }
    n = opus_encode(in->enc, pcm, in->frame, pkt, (opus_int32)dst->len);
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

/*
 * Codec 1, "ATRAC9 Decoder": walks the stream and reports what a decoder
 * would, but the samples are silence (the console's sound output goes nowhere
 * yet). Without an answer the shell retries the same packet 1200 times a
 * second. The first four settings bytes are the stream's config data:
 * 0xfe | rate index:4 | channel index:3 | 0:1 | frame bytes - 1:11 |
 * log2(frames per superframe):2 | 0:3.
 */
static uint32_t at9_init(AjmAcp *s, AjmCodecInstance *in, const AjmBuffer *b)
{
    static const int32_t rate[16] = { 11025, 12000, 16000, 22050, 24000, 32000,
        44100, 48000, 44100, 48000, 64000, 88200, 96000, 128000, 176400, 192000 };
    static const uint8_t power[16] = { 6, 6, 7, 7, 7, 8, 8, 8, 6, 6, 7, 7, 7, 8, 8, 8 };
    static const uint8_t chans[8] = { 1, 2, 2, 6, 8, 4, 0, 0 };
    uint8_t c[4];

    if (!b || b->len < 4 || !prospero_ajm_buffer_rw(s, b, 0, c, 4, false)) {
        return AJM_RESULT_FATAL | AJM_RESULT_SIDEBAND_TRUNCATED;
    }
    if (c[0] != 0xfe || (c[1] & 1) || !chans[(c[1] >> 1) & 7]) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAMETER;
    }
    in->fs = rate[c[1] >> 4];
    in->frame = 1 << power[c[1] >> 4];
    in->channels = chans[(c[1] >> 1) & 7];
    in->at9_frame = ((c[2] << 3) | (c[3] >> 5)) + 1;
    in->at9_frames = 1u << ((c[3] >> 3) & 3);
    in->total = 0;
    return 0;
}

static uint32_t at9_run(AjmAcp *s, AjmCodecInstance *in, const AjmJob *job,
                        uint32_t *consumed, uint32_t *written, uint32_t *frames)
{
    static const uint8_t zero[1024];
    uint32_t len[2] = { 0, 0 }, sf = in->at9_frame * in->at9_frames;
    uint32_t pcm = (uint32_t)(in->frame * in->channels) * 2, n, left;

    if (!in->at9_frame) {
        return AJM_RESULT_FATAL | AJM_RESULT_NOT_INITIALIZED;
    }
    for (unsigned i = 0; i < job->ndata; i++) {
        len[job->data[i].out] += job->data[i].len;
    }
    if (len[0] < sf) {
        return AJM_RESULT_PARTIAL_INPUT;
    }
    /* 32-bit samples when the output is exactly that long for this input */
    if (len[1] == len[0] / in->at9_frame * pcm * 2) {
        pcm *= 2;
    }
    n = MIN(len[0] / in->at9_frame, len[1] / pcm);
    if (!n) {
        return AJM_RESULT_NOT_ENOUGH_ROOM;
    }
    if (!(job->flags & AJM_FLAG_MULTIPLE_FRAMES)) {
        n = 1;
    }
    left = n * pcm;
    for (unsigned i = 0; i < job->ndata && left; i++) {
        const AjmBuffer *b = &job->data[i];

        for (uint32_t at = 0; b->out && at < b->len && left;) {
            uint32_t c = MIN(MIN(b->len - at, left), (uint32_t)sizeof(zero));

            if (!prospero_ajm_buffer_rw(s, b, at, (void *)zero, c, true)) {
                return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
            }
            at += c;
            left -= c;
        }
    }
    *frames = n;
    *consumed = n * in->at9_frame;
    *written = n * pcm;
    in->total += (uint64_t)n * in->frame;
    return 0;
}

static bool at9_job(AjmAcp *s, AjmCodecInstance *in, const AjmJob *job,
                    const AjmBuffer *rs)
{
    uint32_t result = 0, consumed = 0, written = 0, frames = 0, n = 8;
    uint8_t sb[72] = { 0 };
    static unsigned logged;

    if (job->flags & AJM_FLAG_INITIALIZE) {
        result = at9_init(s, in, side(job, false, 0));
    } else if (job->flags & AJM_FLAG_RESET) {
        in->total = 0;
    }
    if (!result && job->has_run && data(job, false)) {
        result = at9_run(s, in, job, &consumed, &written, &frames);
    }
    stl_le_p(sb, result);
    if (job->flags & AJM_FLAG_SIDEBAND_STREAM) {
        stl_le_p(sb + n, consumed);
        stl_le_p(sb + n + 4, written);
        stq_le_p(sb + n + 8, in->total);
        n += 16;
    }
    if (job->flags & AJM_FLAG_SIDEBAND_FORMAT) {
        static const uint32_t mask[9] = { 0, 4, 3, 0, 0x33, 0, 0x3f, 0, 0x63f };

        stl_le_p(sb + n, in->channels);
        stl_le_p(sb + n + 4, mask[MIN(in->channels, 8)]);
        stl_le_p(sb + n + 8, in->fs);
        stl_le_p(sb + n + 16, in->frame ? (uint64_t)in->at9_frame * 8 * in->fs /
                                          in->frame : 0);
        n += 24;
    }
    n += job->flags & AJM_FLAG_SIDEBAND_GAPLESS ? 8 : 0;
    if (job->flags & AJM_FLAG_MULTIPLE_FRAMES) {
        stl_le_p(sb + n, frames);
        n += 8;
    }
    if (job->flags & AJM_FLAG_GET_CODEC_INFO) {
        stl_le_p(sb + n, in->at9_frame * in->at9_frames);
        stl_le_p(sb + n + 4, in->at9_frames);
        stl_le_p(sb + n + 8, in->at9_frame);
        stl_le_p(sb + n + 12, in->frame);
        n += 16;
    }
    if (logged < 24u || result) {
        logged++;
        if (logged < 200u) {
            qemu_log_mask(LOG_UNIMP, "prospero-ajm: atrac9 instance %u flags 0x%"
                          PRIx64 "%s result 0x%x in %u out %u frames %u total %"
                          PRIu64 " sideband %u/%u\n", job->instance, job->flags,
                          job->has_run ? " run" : "", result, consumed, written,
                          frames, in->total, rs->len, n);
        }
    }
    return prospero_ajm_buffer_rw(s, rs, 0, sb, MIN(rs->len, n), true);
}

bool prospero_ajm_codec_job(AjmAcp *s, GHashTable *instances, const AjmJob *job)
{
    AjmCodecInstance *in = g_hash_table_lookup(instances,
                                               GUINT_TO_POINTER(job->instance));
    const AjmBuffer *rs = side(job, true, 0), *settings = side(job, false, 0);
    uint32_t result = 0, consumed = 0, written = 0;
    uint8_t sb[CELT_STREAM_SIDEBAND] = { 0 };

    if (!rs) {
        return false;               /* every codec job reports a result */
    }
    if (!in) {
        in = g_new0(AjmCodecInstance, 1);
        in->codec = job->codec;
        g_hash_table_insert(instances, GUINT_TO_POINTER(job->instance), in);
    }
    if (job->codec != UINT32_MAX) {
        in->codec = job->codec;
    }
    if (in->codec == AJM_CODEC_ATRAC9_DEC) {
        return at9_job(s, in, job, rs);
    }
    if (in->codec != AJM_CODEC_OPUS_CELT_ENC) {
        qemu_log_mask(LOG_UNIMP, "prospero-ajm: codec %u jobs not implemented\n",
                      in->codec);
        result = AJM_RESULT_FATAL | AJM_RESULT_UNSUPPORTED_FLAG;
        goto out;
    }
#ifdef PROSPERO_HAVE_OPUS
    {
        uint32_t p[CELT_SETTINGS_BYTES / 4];
        bool init = job->flags & AJM_FLAG_INITIALIZE;
        bool codec_sb = job->flags & AJM_FLAG_SIDEBAND_CODEC_MASK;

        if (init || codec_sb) {
            if (!settings || settings->len < CELT_SETTINGS_BYTES ||
                !prospero_ajm_buffer_rw(s, settings, 0, p, sizeof(p), false)) {
                result = AJM_RESULT_FATAL | AJM_RESULT_SIDEBAND_TRUNCATED;
                goto out;
            }
            for (unsigned i = 0; i < ARRAY_SIZE(p); i++) {
                p[i] = le32_to_cpu(p[i]);
            }
        }
        if ((job->flags & AJM_FLAG_RESET) && in->enc && !init) {
            opus_encoder_ctl(in->enc, OPUS_RESET_STATE);
            in->total = 0;
        }
        if (init || codec_sb) {
            result = celt_apply(in, p, init);
        }
        if (!(result & AJM_RESULT_FATAL) && (job->has_run || data(job, false))) {
            result |= celt_encode(s, in, job, &consumed, &written);
        }
        if (in->enc && rs->len >= CELT_STREAM_SIDEBAND) {
            opus_uint32 range = 0;

            opus_encoder_ctl(in->enc, OPUS_GET_FINAL_RANGE(&range));
            stl_le_p(sb + 0x50, range);
        }
    }
#else
    result = AJM_RESULT_FATAL | AJM_RESULT_CODEC_ERROR;   /* built without libopus */
#endif
out:
    stl_le_p(sb + 0, result);
    stl_le_p(sb + 4, 0);
    stl_le_p(sb + 8, consumed);
    stl_le_p(sb + 0xc, written);
    stq_le_p(sb + 0x10, in->total);
    qemu_log_mask(LOG_UNIMP, "prospero-ajm: codec %u instance %u flags 0x%" PRIx64 "%s "
                  "result 0x%x in %u out %u\n", in->codec, job->instance,
                  job->flags, job->has_run ? " run" : "", result, consumed, written);
    return prospero_ajm_buffer_rw(s, rs, 0, sb, MIN(rs->len, sizeof(sb)), true);
}
