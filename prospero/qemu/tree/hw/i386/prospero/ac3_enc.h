/*
 * AC-3 (Dolby Digital) encoder, written from ATSC A/52.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_AC3_ENC_H
#define PROSPERO_AC3_ENC_H

#include <stddef.h>
#include <stdint.h>

/* Samples per channel that one frame takes. */
#define AC3_ENC_SAMPLES         1536
/* The largest frame there is: 640 kbit/s at 32 kHz. */
#define AC3_ENC_MAX_FRAME_BYTES 3840

#define AC3_ENC_ERR_SAMPLE_RATE (-1)    /* not 48000, 44100 or 32000 */
#define AC3_ENC_ERR_BITRATE     (-2)    /* not a rate of Table 5.18 */
#define AC3_ENC_ERR_ACMOD       (-3)    /* dual mono (0), or no such mode */
#define AC3_ENC_ERR_LFE         (-4)    /* not 0 or 1 */
#define AC3_ENC_ERR_ARGUMENT    (-5)    /* a NULL pointer */
#define AC3_ENC_ERR_MEMORY      (-6)
#define AC3_ENC_ERR_BUFFER      (-7)    /* too small for this frame */

typedef struct AC3Enc AC3Enc;

/*
 * bitrate is in bit/s. acmod is the audio coding mode of A/52 Table 5.8:
 * 1 (1/0), 2 (2/0), 3 (3/0), 4 (2/1), 5 (3/1), 6 (2/2) or 7 (3/2), and lfe
 * adds the low frequency channel to it. Returns NULL for a setting the
 * encoder does not do, with the AC3_ENC_ERR_* reason in *error when error is
 * not NULL.
 */
AC3Enc *ac3_enc_new(int sample_rate, int bitrate, int acmod, int lfe,
                    int *error);

/* Full bandwidth channels of the mode plus the LFE channel. */
int ac3_enc_channels(const AC3Enc *enc);

/*
 * Encode one frame. pcm holds AC3_ENC_SAMPLES * ac3_enc_channels() samples in
 * [-1, 1], interleaved in WAV order: the front channels (L, R, C as the mode
 * has them; C alone for 1/0), then LFE, then the surrounds (Ls, Rs or S).
 * The LFE channel is taken as already band limited: all above its 7
 * coefficients (about 650 Hz) is dropped, nothing filters it at 120 Hz.
 *
 * Writes one syncframe and returns its length in bytes (it alternates between
 * two lengths at 44.1 kHz), or AC3_ENC_ERR_*. On an error the encoder has not
 * consumed the input. A decoder's output lags the input by 256 samples.
 */
int ac3_enc_frame(AC3Enc *enc, const float *pcm, uint8_t *out, size_t size);

void ac3_enc_free(AC3Enc *enc);

#endif
