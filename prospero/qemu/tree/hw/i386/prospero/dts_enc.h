/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * DTS Coherent Acoustics core encoder, from ETSI TS 102 114 V1.6.1.
 * One frame is 512 samples per channel (10.7 ms at 48 kHz).
 *
 * Supported: 48000, 44100 and 32000 Hz; 768000 bit/s, and 1509000 (also
 * accepted as 1509750 or 1536000, the names of the same stream: 2012 bytes a
 * frame at 48 kHz); stereo, and 5.1 with LFE.
 *
 * Input is interleaved s16 in WAVE order: L R, or L R C LFE Ls Rs. A decoder's
 * output lags it by DTS_ENC_DELAY samples; the history before the first frame
 * is silence.
 */
#ifndef PROSPERO_DTS_ENC_H
#define PROSPERO_DTS_ENC_H

#include <stddef.h>
#include <stdint.h>

#define DTS_ENC_SAMPLES   512   /* per channel, in one frame */
#define DTS_ENC_DELAY     480
#define DTS_ENC_MAX_FRAME 3016  /* 1509 kbit/s at 32 kHz */

enum {
    DTS_ENC_OK = 0,
    DTS_ENC_ERR_SAMPLE_RATE = -1,
    DTS_ENC_ERR_BITRATE = -2,
    DTS_ENC_ERR_CHANNELS = -3,   /* channels counts the LFE one: 2 or 6 */
    DTS_ENC_ERR_LFE = -4,        /* lfe must be 0 for stereo, 1 for 5.1 */
    DTS_ENC_ERR_ARGUMENT = -5,   /* a null pointer */
    DTS_ENC_ERR_BUFFER = -6,     /* smaller than the frame */
};

typedef struct DtsEnc DtsEnc;

/* DTS_ENC_OK, or why dts_enc_new() would refuse these settings. */
int dts_enc_check(int sample_rate, int bitrate, int channels, int lfe);
/* NULL for unsupported settings, or without memory. */
DtsEnc *dts_enc_new(int sample_rate, int bitrate, int channels, int lfe);
/* Encodes DTS_ENC_SAMPLES per channel; returns the bytes written or an error */
int dts_enc_frame(DtsEnc *enc, const int16_t *pcm, uint8_t *out, size_t size);
void dts_enc_free(DtsEnc *enc);

#endif
