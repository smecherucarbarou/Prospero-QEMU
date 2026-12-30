/*
 * Prospero AJM codec 1, the ATRAC9 decoder, on the host with LibAtrac9.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Jobs (the shell's music, runs 318..334, and libSceAjm.sprx of 13.20):
 *  - The instance's flags are the first word of its instance fragment:
 *    [2:0] version, [6:3] channels, [9:7] sample format (0 s16, 1 s32,
 *    2 float; sceAjmInstanceCreate refuses more), 10 gapless loop.
 *  - INITIALIZE: the input sideband starts with the stream's config data,
 *    0xfe | rate index:4 | channel index:3 | 0:1 | frame bytes - 1:11 |
 *    log2(frames per superframe):2 | 0:3.
 *  - A run decodes one frame, or with MULTIPLE_FRAMES as many as the input
 *    holds and the output takes.  A frame needs the rest of its superframe in
 *    the input and consumes its own bytes, the last one of a superframe the
 *    padding too.  Output is interleaved in the stream's block order (5.1:
 *    L R C LFE Ls Rs); no job flag changes it.
 *  - Output sideband: result, internal result, then by flag: stream (input
 *    consumed, output written, u64 total samples), format, gapless, frame
 *    count; codec info with GET_CODEC_INFO.
 *  - Gapless (flag bit 45; the PS4 AJM layout, no recorded job uses it): the
 *    input sideband { u32 total samples (0 = no limit); u16 samples to skip;
 *    u16 reserved }, after the 8 bytes of init parameters in an init job.
 *  - Resampling (libSceAjm.native of 13.20 and RE3's sound engine, which
 *    changes the pitch with it): Ctrl flag 0x10000 with the input sideband
 *    { float ratio, float step, u32 flags: 1 start anew, 2 the input ends }.
 *    The ratio is source samples per output sample, `step` is added to it
 *    with every output sample. Flag bit 44 adds { float ratio, i32 source
 *    samples decoded but not yet played, 32 bytes } to the output sideband.
 *    Whole superframes are decoded, whatever the output takes.
 *    The game gives 256 samples more than it asks for; the total of the
 *    stream sideband counts source samples, and a reset of the decoder keeps
 *    what is not yet played, for loops without a gap. The filter is ours.
 *
 * s16 samples are LibAtrac9's own; s32 and float are its unrounded samples at
 * full scale (the DSP's exact rounding is not known).
 *
 * A frame that does not decode reports INVALID_DATA | CODEC_ERROR with the
 * library's status as internal result and restarts the decoder, so the next
 * superframe decodes again.
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "ajm_at9.h"
#include "libatrac9/decinit.h"
#include "libatrac9/decoder.h"

#define AT9_FRAG        0x400u
#define AT9_CHANNELS    MAX_CHANNEL_COUNT
#define AT9_SAMPLES     MAX_FRAME_SAMPLES
/*
 * The bit reader has no bounds.  A frame starts inside the input and, however
 * corrupt, reads less than this (8 channels of 256 coefficients of 32 bits
 * each, plus scale factors and headers).
 */
#define AT9_SLACK       (16u * 1024)
#define AT9_SIDEBAND    120u    /* every part at once */

#define RS_ZEROS        8u      /* of the filter, to each side */
#define RS_STEPS        512u    /* of its table between two of them */
#define RS_RATIO        8u      /* the highest */
#define RS_REACH        (RS_ZEROS * RS_RATIO)
#define RS_SAMPLES      (8 * AT9_SAMPLES + 3 * RS_REACH)  /* a superframe */

typedef struct AjmResampler {
    bool on, end;
    double ratio, step;
    double pos;                 /* of the next output sample, in pcm[] */
    uint32_t count;             /* samples in pcm[] */
    float pcm[RS_SAMPLES * AT9_CHANNELS];
} AjmResampler;

enum { AT9_S16, AT9_S32, AT9_FLOAT };

struct AjmAt9 {
    bool ready, loop;
    uint32_t format;            /* AT9_S16.. */
    uint8_t config[CONFIG_DATA_SIZE];
    uint32_t left, frame;       /* of the current superframe: bytes, frames */
    uint64_t total;             /* samples written since init or reset */
    uint32_t gapless_total, emitted;
    uint16_t gapless_skip, skipped;
    AjmResampler rs;
    Atrac9Handle h;
};

AjmAt9 *prospero_ajm_at9_new(void)
{
    return g_new0(AjmAt9, 1);
}

void prospero_ajm_at9_free(AjmAt9 *at9)
{
    g_free(at9);
}

/* A decoder with no history, at the start of a superframe. */
static bool at9_restart(AjmAt9 *at9)
{
    memset(&at9->h, 0, sizeof(at9->h));
    if (InitDecoder(&at9->h, at9->config, 16) != ERR_SUCCESS) {
        return false;
    }
    at9->left = at9->h.Config.SuperframeBytes;
    at9->frame = 0;
    return true;
}

static void at9_clear_stream(AjmAt9 *at9)
{
    at9->total = 0;
    at9->gapless_total = at9->emitted = 0;
    at9->gapless_skip = at9->skipped = 0;
}

static const AjmBuffer *settings_buffer(const AjmJob *job)
{
    for (unsigned i = 0; i < job->nside; i++) {
        if (!job->side[i].out) {
            return &job->side[i];
        }
    }
    return NULL;
}

static uint32_t data_len(const AjmJob *job, bool out)
{
    uint32_t len = 0;

    for (unsigned i = 0; i < job->ndata; i++) {
        len += job->data[i].out == out ? job->data[i].len : 0;
    }
    return len;
}

/* Copy to or from byte `pos` of the job's data buffers of one direction. */
static bool data_rw(AjmAcp *s, const AjmJob *job, bool out, uint32_t pos,
                    uint8_t *p, uint32_t len)
{
    for (unsigned i = 0; i < job->ndata && len; i++) {
        const AjmBuffer *b = &job->data[i];
        uint32_t n;

        if (b->out != out) {
            continue;
        }
        if (pos >= b->len) {
            pos -= b->len;
            continue;
        }
        n = MIN(len, b->len - pos);
        if (!prospero_ajm_buffer_rw(s, b, pos, p, n, out)) {
            return false;
        }
        pos = 0;
        p += n;
        len -= n;
    }
    return !len;
}

static uint32_t at9_init(AjmAcp *s, AjmAt9 *at9, const AjmJob *job)
{
    const AjmBuffer *b = settings_buffer(job);
    uint32_t flags;
    uint8_t *c = at9->config;

    at9->ready = false;
    at9->rs.on = false;
    at9_clear_stream(at9);
    if (!b || b->len < CONFIG_DATA_SIZE ||
        !prospero_ajm_buffer_rw(s, b, 0, c, CONFIG_DATA_SIZE, false)) {
        return AJM_RESULT_FATAL | AJM_RESULT_SIDEBAND_TRUNCATED;
    }
    if (!prospero_ajm_rw(s, (uint64_t)job->instance * AT9_FRAG, &flags, 4,
                         false)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
    }
    flags = le32_to_cpu(flags);
    at9->format = (flags >> 7) & 7;
    at9->loop = (flags >> 10) & 1;
    /* LibAtrac9 does not check the channel index against its six layouts. */
    if (at9->format > AT9_FLOAT || c[0] != 0xfe || (c[1] & 1) ||
        ((c[1] >> 1) & 7) > 5 || !at9_restart(at9)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_PARAMETER;
    }
    at9->ready = true;
    return 0;
}

static uint32_t at9_gapless(AjmAcp *s, AjmAt9 *at9, const AjmJob *job)
{
    const AjmBuffer *b = settings_buffer(job);
    uint32_t at = job->flags & AJM_FLAG_INITIALIZE ? 8 : 0;
    uint8_t p[8];

    /* Without its input the flag only asks for the output sideband. */
    if (!b || (at && b->len < at + sizeof(p))) {
        return 0;
    }
    if (b->len < at + sizeof(p) ||
        !prospero_ajm_buffer_rw(s, b, at, p, sizeof(p), false)) {
        return AJM_RESULT_SIDEBAND_TRUNCATED;
    }
    at9->gapless_total = ldl_le_p(p);
    at9->gapless_skip = lduw_le_p(p + 4);
    return 0;
}

static uint32_t at9_resample(AjmAcp *s, AjmAt9 *at9, const AjmJob *job)
{
    const AjmBuffer *b = settings_buffer(job);
    uint32_t at = (job->flags & AJM_FLAG_INITIALIZE ? 8 : 0) +
                  (job->flags & AJM_FLAG_SIDEBAND_GAPLESS ? 8 : 0);
    AjmResampler *rs = &at9->rs;
    uint32_t p[3];
    float ratio, step;

    if (!b || b->len < at + sizeof(p) ||
        !prospero_ajm_buffer_rw(s, b, at, p, sizeof(p), false)) {
        return AJM_RESULT_SIDEBAND_TRUNCATED;
    }
    p[0] = le32_to_cpu(p[0]);
    p[1] = le32_to_cpu(p[1]);
    p[2] = le32_to_cpu(p[2]);
    memcpy(&ratio, &p[0], 4);
    memcpy(&step, &p[1], 4);
    if (!(ratio > 0 && ratio <= RS_RATIO) || !isfinite(step)) {
        return AJM_RESULT_INVALID_PARAMETER;
    }
    if (!rs->on || (p[2] & 1)) {
        rs->pos = 0;
        rs->count = 0;
    }
    rs->on = true;
    rs->end = p[2] & 2;
    rs->ratio = ratio;
    rs->step = step;
    return 0;
}

/* Half a sinc under a Hann window, RS_STEPS entries for each zero. */
static const float *rs_table(void)
{
    static float t[RS_ZEROS * RS_STEPS + 2];

    if (!t[0]) {
        for (uint32_t i = 1; i < RS_ZEROS * RS_STEPS; i++) {
            double x = M_PI * i / RS_STEPS;

            t[i] = i % RS_STEPS ? sin(x) / x * (0.5 + 0.5 * cos(x / RS_ZEROS))
                                : 0;
        }
        t[0] = 1;
    }
    return t;
}

/* Room for a frame: forget what no output sample needs any more. */
static float *rs_room(AjmResampler *rs, uint32_t channels)
{
    double from = floor(rs->pos) - RS_REACH;
    uint32_t drop = from > 0 ? MIN((uint32_t)from, rs->count) : 0;

    memmove(rs->pcm, rs->pcm + drop * channels,
            (size_t)(rs->count - drop) * channels * sizeof(float));
    rs->count -= drop;
    rs->pos -= drop;
    return rs->pcm + rs->count * channels;
}

/*
 * Output samples while there is `room` for them and input around them; with
 * `rest` up to the last one, with silence behind it. Returns how many.
 */
static uint32_t rs_play(AjmAt9 *at9, uint8_t *out, uint32_t room, bool rest)
{
    AjmResampler *rs = &at9->rs;
    uint32_t channels = at9->h.Config.ChannelCount, done = 0;
    const float *t = rs_table();

    for (; done < room; done++) {
        double cut = MIN(1.0, 1.0 / rs->ratio), sum[AT9_CHANNELS] = { 0 };
        double weight = 0, reach = RS_ZEROS / cut;
        int32_t first = (int32_t)floor(rs->pos - reach) + 1;
        int32_t last = (int32_t)floor(rs->pos + reach);

        if (rest ? rs->pos >= rs->count : last >= (int32_t)rs->count) {
            break;
        }
        for (int32_t i = first; i <= last; i++) {
            double at = fabs(rs->pos - i) * cut * RS_STEPS;
            uint32_t n = MIN((uint32_t)at, RS_ZEROS * RS_STEPS);
            double w = t[n] + (t[n + 1] - t[n]) * (at - n);

            weight += w;
            if (i >= 0 && i < (int32_t)rs->count) {
                for (uint32_t c = 0; c < channels; c++) {
                    sum[c] += w * rs->pcm[i * channels + c];
                }
            }
        }
        for (uint32_t c = 0; c < channels; c++) {
            double v = sum[c] / weight;

            if (at9->format == AT9_S16) {
                v = floor(v + 0.5);
                stw_le_p(out, (int16_t)MIN(MAX(v, INT16_MIN), INT16_MAX));
                out += 2;
            } else if (at9->format == AT9_S32) {
                v = floor(v * 65536.0 + 0.5);
                stl_le_p(out, (int32_t)MIN(MAX(v, (double)INT32_MIN),
                                           (double)INT32_MAX));
                out += 4;
            } else {
                float f = v / 32768.0;

                stl_le_p(out, ldl_he_p(&f));
                out += 4;
            }
        }
        rs->pos += rs->ratio;
        rs->ratio = MIN(MAX(rs->ratio + rs->step, 1.0 / 256), RS_RATIO);
    }
    return done;
}

/* The frame just decoded, samples [first, first + count), as guest bytes. */
static void at9_samples(const AjmAt9 *at9, const int16_t *s16, uint32_t first,
                        uint32_t count, uint8_t *out)
{
    uint32_t channels = at9->h.Config.ChannelCount;

    for (uint32_t i = first; i < first + count; i++) {
        for (uint32_t c = 0; c < channels; c++) {
            double v = at9->h.Frame.Channels[c]->Pcm[i];

            if (at9->format == AT9_S16) {
                stw_le_p(out, s16[i * channels + c]);
                out += 2;
            } else if (at9->format == AT9_S32) {
                v = floor(v * 65536.0 + 0.5);
                stl_le_p(out, v >= INT32_MAX ? INT32_MAX :
                              v > INT32_MIN ? (int32_t)v : INT32_MIN);
                out += 4;
            } else {
                float f = v / 32768.0;

                stl_le_p(out, ldl_he_p(&f));
                out += 4;
            }
        }
    }
}

static uint32_t at9_run(AjmAcp *s, AjmAt9 *at9, const AjmJob *job,
                        uint32_t *internal, uint32_t *consumed,
                        uint32_t *written, uint32_t *frames)
{
    bool multiple = job->flags & AJM_FLAG_MULTIPLE_FRAMES;
    uint32_t channels, samples, bytes, take, room = data_len(job, true);
    g_autofree uint8_t *in = NULL;

    if (!at9->ready) {
        return AJM_RESULT_FATAL | AJM_RESULT_NOT_INITIALIZED;
    }
    channels = at9->h.Config.ChannelCount;
    samples = at9->h.Config.FrameSamples;
    bytes = channels * (at9->format == AT9_S16 ? 2 : 4);    /* per sample */
    take = data_len(job, false);
    if (!multiple) {
        take = MIN(take, at9->left);
    }
    in = g_malloc0((size_t)take + AT9_SLACK);
    if (!data_rw(s, job, false, 0, in, take)) {
        return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
    }
    for (;;) {
        int16_t s16[AT9_SAMPLES * AT9_CHANNELS];
        uint8_t out[AT9_SAMPLES * AT9_CHANNELS * 4];
        uint32_t skip = 0, emit;
        int used = 0;
        At9Status status;

        if (at9->rs.on) {
            bool more = take - *consumed >= at9->left &&
                        (multiple || !*frames);
            uint32_t n = MIN((room - *written) / bytes, AT9_SAMPLES);

            n = rs_play(at9, out, n, at9->rs.end && !more);
            if (!data_rw(s, job, true, *written, out, n * bytes)) {
                return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
            }
            *written += n * bytes;
            if (n) {
                continue;
            }
            /*
             * What is begun of a superframe is finished: the next job may
             * not hold a whole one behind the rest of this.
             */
            if (room - *written < bytes && !(more && at9->frame)) {
                return *written ? 0 : AJM_RESULT_NOT_ENOUGH_ROOM;
            }
            if (!more) {
                return *frames || *written || at9->rs.end
                       ? 0 : AJM_RESULT_PARTIAL_INPUT;
            }
        }
        if (take - *consumed < at9->left) {
            return *frames ? 0 : AJM_RESULT_PARTIAL_INPUT;
        }
        if (at9->gapless_skip > at9->skipped) {
            skip = MIN((uint32_t)(at9->gapless_skip - at9->skipped), samples);
        }
        emit = samples - skip;
        if (at9->gapless_total) {
            emit = MIN(emit, at9->gapless_total -
                             MIN(at9->emitted, at9->gapless_total));
        }
        if (!at9->rs.on && room - *written < emit * bytes) {
            return *frames ? 0 : AJM_RESULT_NOT_ENOUGH_ROOM;
        }
        status = Decode(&at9->h, in + *consumed, (unsigned char *)s16, &used);
        if (status != ERR_SUCCESS || used <= 0 || (uint32_t)used > at9->left) {
            *internal = status;
            at9_restart(at9);
            return AJM_RESULT_INVALID_DATA | AJM_RESULT_CODEC_ERROR;
        }
        if (++at9->frame == at9->h.Config.FramesPerSuperframe) {
            used = at9->left;       /* and the padding after it */
            at9->left = at9->h.Config.SuperframeBytes;
            at9->frame = 0;
        } else {
            at9->left -= used;
        }
        if (at9->rs.on) {
            float *to = rs_room(&at9->rs, channels);

            for (uint32_t i = skip; i < skip + emit; i++) {
                for (uint32_t c = 0; c < channels; c++) {
                    *to++ = at9->h.Frame.Channels[c]->Pcm[i];
                }
            }
            at9->rs.count += emit;
        } else {
            at9_samples(at9, s16, skip, emit, out);
            if (!data_rw(s, job, true, *written, out, emit * bytes)) {
                return AJM_RESULT_FATAL | AJM_RESULT_INVALID_DATA;
            }
            *written += emit * bytes;
        }
        *consumed += used;
        *frames += 1;
        at9->skipped += skip;
        at9->emitted += emit;
        at9->total += emit;
        if (at9->loop && at9->gapless_total &&
            at9->emitted >= at9->gapless_total) {
            at9->emitted = 0;       /* the next pass skips again */
            at9->skipped = 0;
        }
        if (!at9->rs.on && (!multiple || *consumed >= take)) {
            return 0;
        }
    }
}

bool prospero_ajm_at9_job(AjmAcp *s, AjmAt9 *at9, const AjmJob *job,
                          const AjmBuffer *rs)
{
    static const uint32_t mask[9] = { 0, 4, 3, 0, 0x33, 0, 0x3f, 0, 0x63f };
    uint32_t result = 0, internal = 0, consumed = 0, written = 0, frames = 0;
    uint32_t n = 8, channels, samples, rate, frame_bytes;
    uint8_t sb[AT9_SIDEBAND] = { 0 };
    int64_t start, took = 0;
    static unsigned logged;

    if (job->flags & AJM_FLAG_INITIALIZE) {
        result = at9_init(s, at9, job);
    } else if ((job->flags & AJM_FLAG_RESET) && at9->ready) {
        at9_clear_stream(at9);
        at9_restart(at9);
    }
    if (!result && (job->flags & AJM_FLAG_SIDEBAND_GAPLESS)) {
        result = at9_gapless(s, at9, job);
    }
    if (!result && (job->flags & AJM_FLAG_RESAMPLE)) {
        result = at9_resample(s, at9, job);
    }
    if (!result && job->has_run &&
        (data_len(job, false) || (at9->rs.on && data_len(job, true)))) {
        start = get_clock();
        result = at9_run(s, at9, job, &internal, &consumed, &written, &frames);
        took = get_clock() - start;
    }
    channels = at9->ready ? at9->h.Config.ChannelCount : 0;
    samples = at9->ready ? at9->h.Config.FrameSamples : 0;
    rate = at9->ready ? at9->h.Config.SampleRate : 0;
    frame_bytes = at9->ready ? at9->h.Config.FrameBytes : 0;
    stl_le_p(sb, result);
    stl_le_p(sb + 4, internal);
    if (job->flags & AJM_FLAG_SIDEBAND_STREAM) {
        stl_le_p(sb + n, consumed);
        stl_le_p(sb + n + 4, written);
        stq_le_p(sb + n + 8, at9->total);
        n += 16;
    }
    if (job->flags & AJM_FLAG_SIDEBAND_FORMAT) {
        stl_le_p(sb + n, channels);
        stl_le_p(sb + n + 4, mask[MIN(channels, 8)]);
        stl_le_p(sb + n + 8, rate);
        stl_le_p(sb + n + 12, at9->ready ? at9->format : 0);
        stl_le_p(sb + n + 16, samples ? (uint64_t)frame_bytes * 8 * rate /
                                        samples : 0);
        n += 24;
    }
    if (job->flags & AJM_FLAG_SIDEBAND_GAPLESS) {
        stl_le_p(sb + n, at9->gapless_total);
        stw_le_p(sb + n + 4, at9->gapless_skip);
        stw_le_p(sb + n + 6, at9->skipped);
        n += 8;
    }
    if (job->flags & AJM_FLAG_SIDEBAND_RESAMPLE) {
        float ratio = at9->rs.on ? at9->rs.ratio : 1;

        stl_le_p(sb + n, ldl_he_p(&ratio));
        stl_le_p(sb + n + 4, at9->rs.on ? (int32_t)at9->rs.count -
                                          (int32_t)floor(at9->rs.pos) : 0);
        n += 40;
    }
    if (job->flags & AJM_FLAG_MULTIPLE_FRAMES) {
        stl_le_p(sb + n, frames);
        n += 8;
    }
    if (job->flags & AJM_FLAG_GET_CODEC_INFO) {
        uint32_t per = at9->ready ? at9->h.Config.FramesPerSuperframe : 0;

        stl_le_p(sb + n, frame_bytes * per);
        stl_le_p(sb + n + 4, per);
        stl_le_p(sb + n + 8, frame_bytes);
        stl_le_p(sb + n + 12, samples);
        n += 16;
    }
    if (logged < 24u || result) {
        logged++;
        if (logged < 200u) {
            qemu_log_mask(LOG_UNIMP, "prospero-ajm: atrac9 instance %u flags 0x%"
                          PRIx64 "%s result 0x%x in %u out %u frames %u total %"
                          PRIu64 " sideband %u/%u ns %" PRId64 "\n",
                          job->instance, job->flags, job->has_run ? " run" : "",
                          result, consumed, written, frames, at9->total,
                          rs->len, n, took);
        }
    }
    return prospero_ajm_buffer_rw(s, rs, 0, sb, MIN(rs->len, n), true);
}
