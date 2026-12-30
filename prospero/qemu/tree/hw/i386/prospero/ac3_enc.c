/*
 * AC-3 (Dolby Digital) encoder, written from ATSC A/52 (A/52B). Section,
 * table and pseudo code references are to that document.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What it does: 48, 44.1 and 32 kHz, every bit rate of Table 5.18, audio
 * coding modes 1/0 to 3/2 with or without LFE; long and short (block
 * switched) transforms; D15/D25/D45 exponents with reuse; the parametric bit
 * allocation with fixed parameters and one SNR offset for the whole frame,
 * found by search; grouped mantissas; rematrixing in 2/0; both CRCs.
 *
 * Left out: channel coupling, delta bit allocation, dual mono (1+1), dynamic
 * range words (dynrng, compr), the optional DC high-pass and LFE low-pass
 * input filters, gainrng (always 0), and the bsi extras (time codes, language,
 * audio production, additional data). dialnorm is fixed at -31 dB, so that a
 * decoder does not change the level.
 */
#include "ac3_enc.h"

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define BLOCKS          6
#define BLOCK           256         /* new samples, and coefficients */
#define MAX_FBW         5
#define MAX_CH          6           /* with LFE */
#define LFE_END         7
#define BANDS           50

#define STRATEGY_REUSE  0
#define STRATEGY_D15    1
#define STRATEGY_D25    2
#define STRATEGY_D45    3

/* The fixed bit allocation codes, 8.2.12, and what they stand for. */
#define SDCYCOD         2
#define FDCYCOD         1
#define SGAINCOD        1
#define DBPBCOD         2
#define FLOORCOD        4
#define FGAINCOD        4
#define SDECAY          0x13        /* Table 7.6 */
#define FDECAY          0x53        /* Table 7.7 */
#define SGAIN           0x4d8       /* Table 7.8 */
#define DBKNEE          0x900       /* Table 7.9 */
#define FLOOR           0x1f0       /* Table 7.10 */
#define FGAIN           0x280       /* Table 7.11 */

#define PI              3.14159265358979323846

/* A/52 Table 7.33, transform window, first half. */
static const float window_tab[256] = {
    0.00014f, 0.00024f, 0.00037f, 0.00051f, 0.00067f, 0.00086f, 0.00107f,
    0.00130f, 0.00157f, 0.00187f, 0.00220f, 0.00256f, 0.00297f, 0.00341f,
    0.00390f, 0.00443f, 0.00501f, 0.00564f, 0.00632f, 0.00706f, 0.00785f,
    0.00871f, 0.00962f, 0.01061f, 0.01166f, 0.01279f, 0.01399f, 0.01526f,
    0.01662f, 0.01806f, 0.01959f, 0.02121f, 0.02292f, 0.02472f, 0.02662f,
    0.02863f, 0.03073f, 0.03294f, 0.03527f, 0.03770f, 0.04025f, 0.04292f,
    0.04571f, 0.04862f, 0.05165f, 0.05481f, 0.05810f, 0.06153f, 0.06508f,
    0.06878f, 0.07261f, 0.07658f, 0.08069f, 0.08495f, 0.08935f, 0.09389f,
    0.09859f, 0.10343f, 0.10842f, 0.11356f, 0.11885f, 0.12429f, 0.12988f,
    0.13563f, 0.14152f, 0.14757f, 0.15376f, 0.16011f, 0.16661f, 0.17325f,
    0.18005f, 0.18699f, 0.19407f, 0.20130f, 0.20867f, 0.21618f, 0.22382f,
    0.23161f, 0.23952f, 0.24757f, 0.25574f, 0.26404f, 0.27246f, 0.28100f,
    0.28965f, 0.29841f, 0.30729f, 0.31626f, 0.32533f, 0.33450f, 0.34376f,
    0.35311f, 0.36253f, 0.37204f, 0.38161f, 0.39126f, 0.40096f, 0.41072f,
    0.42054f, 0.43040f, 0.44030f, 0.45023f, 0.46020f, 0.47019f, 0.48020f,
    0.49022f, 0.50025f, 0.51028f, 0.52031f, 0.53033f, 0.54033f, 0.55031f,
    0.56026f, 0.57019f, 0.58007f, 0.58991f, 0.59970f, 0.60944f, 0.61912f,
    0.62873f, 0.63827f, 0.64774f, 0.65713f, 0.66643f, 0.67564f, 0.68476f,
    0.69377f, 0.70269f, 0.71150f, 0.72019f, 0.72877f, 0.73723f, 0.74557f,
    0.75378f, 0.76186f, 0.76981f, 0.77762f, 0.78530f, 0.79283f, 0.80022f,
    0.80747f, 0.81457f, 0.82151f, 0.82831f, 0.83496f, 0.84145f, 0.84779f,
    0.85398f, 0.86001f, 0.86588f, 0.87160f, 0.87716f, 0.88257f, 0.88782f,
    0.89291f, 0.89785f, 0.90264f, 0.90728f, 0.91176f, 0.91610f, 0.92028f,
    0.92432f, 0.92822f, 0.93197f, 0.93558f, 0.93906f, 0.94240f, 0.94560f,
    0.94867f, 0.95162f, 0.95444f, 0.95713f, 0.95971f, 0.96217f, 0.96451f,
    0.96674f, 0.96887f, 0.97089f, 0.97281f, 0.97463f, 0.97635f, 0.97799f,
    0.97953f, 0.98099f, 0.98236f, 0.98366f, 0.98488f, 0.98602f, 0.98710f,
    0.98811f, 0.98905f, 0.98994f, 0.99076f, 0.99153f, 0.99225f, 0.99291f,
    0.99353f, 0.99411f, 0.99464f, 0.99513f, 0.99558f, 0.99600f, 0.99639f,
    0.99674f, 0.99706f, 0.99736f, 0.99763f, 0.99788f, 0.99811f, 0.99831f,
    0.99850f, 0.99867f, 0.99882f, 0.99895f, 0.99908f, 0.99919f, 0.99929f,
    0.99938f, 0.99946f, 0.99953f, 0.99959f, 0.99965f, 0.99969f, 0.99974f,
    0.99978f, 0.99981f, 0.99984f, 0.99986f, 0.99988f, 0.99990f, 0.99992f,
    0.99993f, 0.99994f, 0.99995f, 0.99996f, 0.99997f, 0.99998f, 0.99998f,
    0.99998f, 0.99999f, 0.99999f, 0.99999f, 0.99999f, 1.00000f, 1.00000f,
    1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f, 1.00000f,
    1.00000f, 1.00000f, 1.00000f, 1.00000f,
};

/* A/52 Table 7.12, band sizes (bndsz[]). */
static const uint8_t bndsz[50] = {
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  3,  3,  3,  3,
     3,  3,  3,  6,  6,  6,  6,  6,  6, 12, 12, 12, 12, 24, 24, 24,
    24, 24,
};

/* A/52 Table 7.14, log-addition. */
static const uint8_t latab[256] = {
    64, 63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53,
    52, 52, 51, 50, 49, 48, 47, 47, 46, 45, 44, 44,
    43, 42, 41, 41, 40, 39, 38, 38, 37, 36, 36, 35,
    35, 34, 33, 33, 32, 32, 31, 30, 30, 29, 29, 28,
    28, 27, 27, 26, 26, 25, 25, 24, 24, 23, 23, 22,
    22, 21, 21, 21, 20, 20, 19, 19, 19, 18, 18, 18,
    17, 17, 17, 16, 16, 16, 15, 15, 15, 14, 14, 14,
    13, 13, 13, 13, 12, 12, 12, 12, 11, 11, 11, 11,
    10, 10, 10, 10, 10,  9,  9,  9,  9,  9,  8,  8,
     8,  8,  8,  8,  7,  7,  7,  7,  7,  7,  6,  6,
     6,  6,  6,  6,  6,  6,  5,  5,  5,  5,  5,  5,
     5,  5,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
     4,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,
     3,  3,  3,  2,  2,  2,  2,  2,  2,  2,  2,  2,
     2,  2,  2,  2,  2,  2,  2,  2,  2,  2,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  1,  0,  0,  0,  0,  0,  0,
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
     0,  0,  0,  0,
};

/* A/52 Table 7.15, hearing threshold for 48, 44.1 and 32 kHz. */
static const uint16_t hth[3][50] = {
    {
        0x04d0, 0x04d0, 0x0440, 0x0400, 0x03e0, 0x03c0, 0x03b0, 0x03b0, 0x03a0,
        0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x0390, 0x0390, 0x0390, 0x0380, 0x0380,
        0x0370, 0x0370, 0x0360, 0x0360, 0x0350, 0x0350, 0x0340, 0x0340, 0x0330,
        0x0320, 0x0310, 0x0300, 0x02f0, 0x02f0, 0x02f0, 0x02f0, 0x0300, 0x0310,
        0x0340, 0x0390, 0x03e0, 0x0420, 0x0460, 0x0490, 0x04a0, 0x0460, 0x0440,
        0x0440, 0x0520, 0x0800, 0x0840, 0x0840,
    },
    {
        0x04f0, 0x04f0, 0x0460, 0x0410, 0x03e0, 0x03d0, 0x03c0, 0x03b0, 0x03b0,
        0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x0390, 0x0390, 0x0390, 0x0380,
        0x0380, 0x0380, 0x0370, 0x0370, 0x0360, 0x0360, 0x0350, 0x0350, 0x0340,
        0x0340, 0x0320, 0x0310, 0x0300, 0x02f0, 0x02f0, 0x02f0, 0x02f0, 0x0300,
        0x0320, 0x0350, 0x0390, 0x03e0, 0x0420, 0x0450, 0x04a0, 0x0490, 0x0460,
        0x0440, 0x0480, 0x0630, 0x0840, 0x0840,
    },
    {
        0x0580, 0x0580, 0x04b0, 0x0450, 0x0420, 0x03f0, 0x03e0, 0x03d0, 0x03c0,
        0x03b0, 0x03b0, 0x03b0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0, 0x03a0,
        0x03a0, 0x03a0, 0x0390, 0x0390, 0x0390, 0x0390, 0x0380, 0x0380, 0x0380,
        0x0370, 0x0360, 0x0350, 0x0340, 0x0330, 0x0320, 0x0310, 0x0300, 0x02f0,
        0x02f0, 0x02f0, 0x0300, 0x0310, 0x0330, 0x0350, 0x03c0, 0x0410, 0x0470,
        0x04a0, 0x0460, 0x0440, 0x0450, 0x04e0,
    },
};

/* A/52 Table 7.16, bit allocation pointers. */
static const uint8_t baptab[64] = {
     0,  1,  1,  1,  1,  1,  2,  2,  3,  3,  3,  4,  4,  5,  5,  6,
     6,  6,  6,  7,  7,  7,  7,  8,  8,  8,  8,  9,  9,  9,  9, 10,
    10, 10, 10, 11, 11, 11, 11, 12, 12, 12, 12, 13, 13, 13, 13, 14,
    14, 14, 14, 14, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15, 15, 15,
};

/* Table 5.18, nominal bit rates in kbit/s. */
static const uint16_t bitrate_kbps[19] = {
    32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
    192, 224, 256, 320, 384, 448, 512, 576, 640,
};

typedef struct Biquad {
    float b0, b1, b2, a1, a2;
} Biquad;

typedef struct Transient {
    float x[2][2], y[2][2];         /* two direct form I sections */
    float last[3];                  /* last segment peak of each level */
} Transient;

struct AC3Enc {
    int sample_rate, fscod, rate_code, acmod, lfeon;
    int nfchans, nchans;            /* nchans counts LFE */
    int padding;                    /* 44.1 kHz: remainder of words so far */
    int chbwcod;                    /* for this bit rate */

    /* Tables computed once. */
    uint8_t masktab[BLOCK];
    uint8_t bndtab[BANDS + 1];
    float twiddle[2][128][2];       /* [short][n]: exp(-i pi (n + 1/8) / M) */
    float roots[64][2];             /* exp(-2 i pi n / 128) */
    Biquad highpass[2];             /* transient detector, 8 kHz */
    uint16_t crc_table[256];

    /* Carried from frame to frame. */
    float history[MAX_CH][BLOCK];
    Transient transient[MAX_FBW];
    uint8_t last_blksw[MAX_FBW];

    /* The frame being made. Channels are in coded order, LFE last. */
    int words, csnroffst, fsnroffst, frame_chbwcod;
    float coef[MAX_CH][BLOCKS][BLOCK];
    uint8_t raw[MAX_CH][BLOCKS][BLOCK];     /* exponents of the signal */
    uint8_t exp[MAX_CH][BLOCKS][BLOCK];     /* as sent, at a set's 1st block */
    uint8_t bap[MAX_CH][BLOCKS][BLOCK];     /* likewise */
    int16_t mask[MAX_CH][BLOCKS][BANDS];    /* likewise */
    uint8_t set[MAX_CH][BLOCKS];            /* first block of the set in use */
    uint8_t strategy[MAX_CH][BLOCKS];
    uint8_t blksw[MAX_FBW][BLOCKS];
    uint8_t dithflag[MAX_FBW][BLOCKS];
    uint8_t rematflg[BLOCKS][4];
};

/* ---- Bit writer ---- */

/* With buf NULL it only counts. */
typedef struct BitWriter {
    uint8_t *buf;                   /* zeroed by the caller */
    size_t pos;                     /* in bits */
} BitWriter;

/* bits is at most 16. */
static void put_bits(BitWriter *bw, int bits, unsigned value)
{
    if (bw->buf) {
        /* The bits, placed in the three bytes that can take them. */
        uint32_t window = (value & ((1u << bits) - 1))
                          << (24 - bits - (bw->pos & 7));
        uint8_t *at = bw->buf + (bw->pos >> 3);
        int used = (bw->pos & 7) + bits;

        at[0] |= window >> 16;
        if (used > 8) {
            at[1] |= window >> 8;
        }
        if (used > 16) {
            at[2] |= window;
        }
    }
    bw->pos += bits;
}

/* ---- CRC, 7.10.1: x^16 + x^15 + x^2 + 1 ---- */

static uint16_t crc16(const AC3Enc *enc, const uint8_t *data, size_t len)
{
    uint16_t crc = 0;

    for (size_t i = 0; i < len; i++) {
        crc = (crc << 8) ^ enc->crc_table[(crc >> 8) ^ data[i]];
    }
    return crc;
}

/*
 * crc1 stands before the data it covers and must bring the register to zero
 * at the 5/8 point: it is the CRC of the data after it, divided by x once for
 * each bit of that data and of the CRC itself.
 */
static void write_crcs(const AC3Enc *enc, uint8_t *frame, size_t words)
{
    size_t len = words * 2;
    size_t five_eighths = ((words >> 1) + (words >> 3)) * 2;
    uint32_t crc = crc16(enc, frame + 4, five_eighths - 4);
    uint16_t crc2;

    for (size_t i = 0; i < (five_eighths - 4) * 8 + 16; i++) {
        crc = (crc & 1 ? crc ^ 0x18005 : crc) >> 1;
    }
    frame[2] = crc >> 8;
    frame[3] = crc;

    crc2 = crc16(enc, frame + 2, len - 4);
    if (crc2 == 0x0b77) {           /* would look like a syncword */
        frame[len - 3] ^= 1;        /* crcrsv */
        crc2 = crc16(enc, frame + 2, len - 4);
    }
    frame[len - 2] = crc2 >> 8;
    frame[len - 1] = crc2;
}

/* ---- Transform, 8.2.3 ---- */

static void fft(float (*z)[2], int n, float (*roots)[2])
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;

        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float re = z[i][0], im = z[i][1];

            z[i][0] = z[j][0];
            z[i][1] = z[j][1];
            z[j][0] = re;
            z[j][1] = im;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < len / 2; k++) {
                const float *w = roots[k * (128 / len)];
                float *a = z[i + k], *b = z[i + k + len / 2];
                float re = b[0] * w[0] - b[1] * w[1];
                float im = b[0] * w[1] + b[1] * w[0];

                b[0] = a[0] - re;
                b[1] = a[1] - im;
                a[0] += re;
                a[1] += im;
            }
        }
    }
}

/*
 * X[k] = -2/N sum x[n] cos(2 pi/(4N) (2n+1)(2k+1) + pi/4 (2k+1)(1+alpha)),
 * with N = 2M inputs and M outputs. The sum is folded into a DCT-IV of M
 * points, which is done with a complex FFT of M/2 points.
 */
static void mdct(AC3Enc *enc, const float *x, int m, int alpha, float *out,
                 int stride)
{
    float (*tw)[2] = enc->twiddle[m != BLOCK];
    float u[BLOCK] = { 0 };
    float z[BLOCK / 2][2];
    int shift = m * (1 + alpha) / 2;

    /* Each stretch of m indices folds onto u[] with one order and sign. */
    for (int n = 0, q = shift / m, r = shift % m; n < 2 * m; q++, r = 0) {
        float sign = q == 1 || q == 2 ? -1 : 1;

        for (; r < m && n < 2 * m; r++, n++) {
            u[q & 1 ? m - 1 - r : r] += sign * x[n];
        }
    }
    for (int n = 0; n < m / 2; n++) {
        float re = u[2 * n], im = u[m - 1 - 2 * n];

        z[n][0] = re * tw[n][0] - im * tw[n][1];
        z[n][1] = re * tw[n][1] + im * tw[n][0];
    }
    fft(z, m / 2, enc->roots);
    for (int k = 0; k < m / 2; k++) {
        float re = z[k][0] * tw[k][0] - z[k][1] * tw[k][1];
        float im = z[k][0] * tw[k][1] + z[k][1] * tw[k][0];

        out[2 * k * stride] = -re / m;
        out[(m - 1 - 2 * k) * stride] = im / m;
    }
}

/* ---- Transient detection, 8.2.2 ---- */

/* True when the 256 new samples of a channel hold an attack. */
static bool detect_transient(const AC3Enc *enc, Transient *t, const float *in)
{
    static const float threshold[3] = { 0.1f, 0.075f, 0.05f };
    float high[BLOCK];
    float overall = 0;
    bool found = false;

    for (int i = 0; i < BLOCK; i++) {
        float v = in[i];

        for (int s = 0; s < 2; s++) {
            const Biquad *f = &enc->highpass[s];
            float y = f->b0 * v + f->b1 * t->x[s][0] + f->b2 * t->x[s][1]
                      - f->a1 * t->y[s][0] - f->a2 * t->y[s][1];

            if (fabsf(y) < 1e-15f) {
                y = 0;              /* no denormals in the tail */
            }
            t->x[s][1] = t->x[s][0];
            t->x[s][0] = v;
            t->y[s][1] = t->y[s][0];
            t->y[s][0] = y;
            v = y;
        }
        high[i] = v;
    }
    for (int level = 0; level < 3; level++) {
        int size = BLOCK >> level;

        for (int start = 0; start < BLOCK; start += size) {
            float peak = 0;

            for (int i = start; i < start + size; i++) {
                peak = fmaxf(peak, fabsf(high[i]));
            }
            if (peak * threshold[level] > t->last[level]) {
                found = true;
            }
            t->last[level] = peak;
            if (level == 0) {
                overall = peak;
            }
        }
    }
    return found && overall >= 100.0f / 32768;
}

/* ---- Input: transform the six blocks of every channel ---- */

/* Where a coded channel sits in the interleaved input. */
static int input_index(const AC3Enc *enc, int ch)
{
    int front = enc->acmod & 1 ? (enc->acmod == 1 ? 1 : 3) : 2;

    if (ch == enc->nfchans) {       /* LFE */
        return front;
    }
    if (ch >= front) {              /* surrounds follow LFE */
        return ch + enc->lfeon;
    }
    return front == 3 && ch ? 3 - ch : ch;      /* coded L C R, input L R C */
}

static void analyse(AC3Enc *enc, const float *pcm)
{
    for (int ch = 0; ch < enc->nchans; ch++) {
        const float *in = pcm + input_index(enc, ch);
        bool lfe = ch == enc->nfchans;

        for (int blk = 0; blk < BLOCKS; blk++) {
            float fresh[BLOCK], x[2 * BLOCK];
            bool shortened = false;

            for (int i = 0; i < BLOCK; i++) {
                float v = in[(size_t)(blk * BLOCK + i) * enc->nchans];

                /* Clip; a NaN becomes silence. */
                fresh[i] = v >= 1 ? 1 : v <= -1 ? -1 : v == v ? v : 0;
            }
            if (!lfe) {
                shortened = detect_transient(enc, &enc->transient[ch], fresh);
                enc->blksw[ch][blk] = shortened;
                /* 8.2.9: no dither in a switched block and the one after. */
                enc->dithflag[ch][blk] = !shortened &&
                    !(blk ? enc->blksw[ch][blk - 1] : enc->last_blksw[ch]);
            }
            for (int i = 0; i < BLOCK; i++) {
                x[i] = enc->history[ch][i] * window_tab[i];
                x[BLOCK + i] = fresh[i] * window_tab[BLOCK - 1 - i];
            }
            memcpy(enc->history[ch], fresh, sizeof(fresh));
            if (shortened) {
                mdct(enc, x, BLOCK / 2, -1, enc->coef[ch][blk], 2);
                mdct(enc, x + BLOCK, BLOCK / 2, 1, enc->coef[ch][blk] + 1, 2);
            } else {
                mdct(enc, x, BLOCK, 0, enc->coef[ch][blk], 1);
            }
        }
        if (!lfe) {
            enc->last_blksw[ch] = enc->blksw[ch][BLOCKS - 1];
        }
    }
}

/* ---- Rematrixing, 7.5 ---- */

static void rematrix(AC3Enc *enc)
{
    static const int edge[5] = { 13, 25, 37, 61, 253 };     /* Table 7.25 */
    int end = 73 + 3 * enc->chbwcod;

    for (int blk = 0; blk < BLOCKS; blk++) {
        float *left = enc->coef[0][blk], *right = enc->coef[1][blk];

        for (int band = 0; band < 4; band++) {
            int high = edge[band + 1] < end ? edge[band + 1] : end;
            float l = 0, r = 0, s = 0, d = 0;

            for (int i = edge[band]; i < high; i++) {
                l += left[i] * left[i];
                r += right[i] * right[i];
                s += (left[i] + right[i]) * (left[i] + right[i]);
                d += (left[i] - right[i]) * (left[i] - right[i]);
            }
            /* 7.5.3: rematrix when the smallest power is L+R's or L-R's. */
            enc->rematflg[blk][band] = fminf(s, d) < fminf(l, r);
            if (enc->rematflg[blk][band]) {
                for (int i = edge[band]; i < edge[band + 1]; i++) {
                    float a = left[i], b = right[i];

                    left[i] = 0.5f * (a + b);
                    right[i] = 0.5f * (a - b);
                }
            }
        }
    }
}

/* ---- Exponents, 7.1 and 8.2.7 to 8.2.10 ---- */

static void extract_exponents(AC3Enc *enc)
{
    for (int ch = 0; ch < enc->nchans; ch++) {
        for (int blk = 0; blk < BLOCKS; blk++) {
            for (int i = 0; i < BLOCK; i++) {
                int e = 24;

                if (enc->coef[ch][blk][i] != 0) {
                    frexpf(enc->coef[ch][blk][i], &e);
                    e = -e;
                    e = e < 0 ? 0 : e > 24 ? 24 : e;
                }
                enc->raw[ch][blk][i] = e;
            }
        }
    }
}

static int channel_end(const AC3Enc *enc, int ch)
{
    return ch == enc->nfchans ? LFE_END : 73 + 3 * enc->frame_chbwcod;
}

static int group_size(int strategy)
{
    return strategy == STRATEGY_D45 ? 4 : strategy;
}

/* Groups of three differentials, 7.1.3. */
static int group_count(int end, int strategy)
{
    int size = group_size(strategy);

    return (end - 1 + 3 * size - 3) / (3 * size);
}

/*
 * Choose where a channel gets new exponents. Level 0 sends a set whenever the
 * spectral envelope moves. The higher levels are for a frame that is short of
 * bits: level 1 sends one only for a large move, level 2 and 3 one for all
 * six blocks, and the sets get coarser.
 */
static void choose_strategies(AC3Enc *enc, int ch, int level)
{
    int end = channel_end(enc, ch);
    bool lfe = ch == enc->nfchans;
    int first = 0;

    for (int blk = 0; blk < BLOCKS; blk++) {
        bool fresh = blk == 0;

        if (blk && level < 2) {
            int moved = 0;

            for (int i = 0; i < end; i++) {
                moved += abs(enc->raw[ch][blk][i] - enc->raw[ch][first][i]);
            }
            /* The mean move of an exponent, in steps of 6 dB. */
            fresh = moved > (level ? 6 : 2) * end ||
                    (!lfe && enc->blksw[ch][blk] != enc->blksw[ch][blk - 1]);
        }
        if (fresh) {
            first = blk;
        }
        enc->set[ch][blk] = first;
        enc->strategy[ch][blk] = STRATEGY_REUSE;
    }
    for (int blk = 0; blk < BLOCKS; blk++) {
        int run = 0, strategy;

        if (enc->set[ch][blk] != blk) {
            continue;
        }
        while (blk + run < BLOCKS && enc->set[ch][blk + run] == blk) {
            run++;
        }
        /* 8.2.8: the longer a set lasts, the finer it is. */
        strategy = run == 1 ? STRATEGY_D45 :
                   run <= 3 ? STRATEGY_D25 : STRATEGY_D15;
        if (level >= 2) {
            strategy = STRATEGY_D45;
        } else if (level == 1) {
            strategy = run == 1 ? STRATEGY_D45 : STRATEGY_D25;
        } else if (!lfe && enc->blksw[ch][blk]) {
            strategy = STRATEGY_D45;
        }
        enc->strategy[ch][blk] = lfe ? STRATEGY_D15 : strategy;
    }
}

/*
 * The exponents a decoder will have for the set that starts at block first:
 * no larger than any mantissa it serves needs, one per group of 1, 2 or 4
 * bins, and no more than 2 apart from their neighbours.
 */
static void encode_exponents(AC3Enc *enc, int ch, int first)
{
    int end = channel_end(enc, ch);
    int strategy = enc->strategy[ch][first];
    int size = group_size(strategy);
    int count = 3 * group_count(end, strategy);
    uint8_t low[BLOCK], value[BLOCK];
    uint8_t *out = enc->exp[ch][first];

    memcpy(low, enc->raw[ch][first], end);
    for (int blk = first + 1;
         blk < BLOCKS && enc->set[ch][blk] == first; blk++) {
        for (int i = 0; i < end; i++) {
            if (enc->raw[ch][blk][i] < low[i]) {
                low[i] = enc->raw[ch][blk][i];
            }
        }
    }
    value[0] = low[0] < 15 ? low[0] : 15;       /* sent in 4 bits */
    for (int g = 1; g <= count; g++) {
        value[g] = 24;
        for (int i = 1 + (g - 1) * size; i < 1 + g * size && i < end; i++) {
            if (low[i] < value[g]) {
                value[g] = low[i];
            }
        }
    }
    for (int g = 1; g <= count; g++) {
        if (value[g] > value[g - 1] + 2) {
            value[g] = value[g - 1] + 2;
        }
    }
    for (int g = count - 1; g >= 0; g--) {
        if (value[g] > value[g + 1] + 2) {
            value[g] = value[g + 1] + 2;
        }
    }
    out[0] = value[0];
    for (int i = 0; i < count * size; i++) {
        out[1 + i] = value[1 + i / size];
    }
}

/* ---- Parametric bit allocation, 7.2.2 ---- */

static int logadd(int a, int b)
{
    int c = a - b;
    int address = abs(c) >> 1;

    return (c >= 0 ? a : b) + latab[address < 255 ? address : 255];
}

static int calc_lowcomp(int a, int b0, int b1, int bin)
{
    if (bin < 20) {
        if (b0 + 256 == b1) {
            return bin < 7 ? 384 : 320;
        }
        if (b0 > b1) {
            return a > 64 ? a - 64 : 0;
        }
        return a;
    }
    return a > 128 ? a - 128 : 0;
}

static int max_int(int a, int b)
{
    return a > b ? a : b;
}

/* Steps 7.2.2.2 to 7.2.2.5: the masking curve before the SNR offset. */
static void masking_curve(const AC3Enc *enc, const uint8_t *exp, int end,
                          int16_t *mask)
{
    int bndpsd[BANDS] = { 0 }, excite[BANDS] = { 0 };
    int bndend = enc->masktab[end - 1] + 1;
    int fastleak = 0, slowleak = 0, lowcomp = 0, begin = 7, bin;

    for (int band = 0, j = 0; band < bndend; band++) {
        int last = enc->bndtab[band + 1] < end ? enc->bndtab[band + 1] : end;

        bndpsd[band] = 3072 - (exp[j++] << 7);
        while (j < last) {
            bndpsd[band] = logadd(bndpsd[band], 3072 - (exp[j++] << 7));
        }
    }

    lowcomp = calc_lowcomp(lowcomp, bndpsd[0], bndpsd[1], 0);
    excite[0] = bndpsd[0] - FGAIN - lowcomp;
    lowcomp = calc_lowcomp(lowcomp, bndpsd[1], bndpsd[2], 1);
    excite[1] = bndpsd[1] - FGAIN - lowcomp;
    for (bin = 2; bin < 7; bin++) {
        bool last_of_lfe = bndend == 7 && bin == 6;

        if (!last_of_lfe) {
            lowcomp = calc_lowcomp(lowcomp, bndpsd[bin], bndpsd[bin + 1], bin);
        }
        fastleak = bndpsd[bin] - FGAIN;
        slowleak = bndpsd[bin] - SGAIN;
        excite[bin] = fastleak - lowcomp;
        if (!last_of_lfe && bndpsd[bin] <= bndpsd[bin + 1]) {
            begin = bin + 1;
            break;
        }
    }
    for (bin = begin; bin < (bndend < 22 ? bndend : 22); bin++) {
        if (!(bndend == 7 && bin == 6)) {
            lowcomp = calc_lowcomp(lowcomp, bndpsd[bin], bndpsd[bin + 1], bin);
        }
        fastleak = max_int(fastleak - FDECAY, bndpsd[bin] - FGAIN);
        slowleak = max_int(slowleak - SDECAY, bndpsd[bin] - SGAIN);
        excite[bin] = max_int(fastleak - lowcomp, slowleak);
    }
    for (bin = 22; bin < bndend; bin++) {
        fastleak = max_int(fastleak - FDECAY, bndpsd[bin] - FGAIN);
        slowleak = max_int(slowleak - SDECAY, bndpsd[bin] - SGAIN);
        excite[bin] = max_int(fastleak, slowleak);
    }

    for (bin = 0; bin < bndend; bin++) {
        if (bndpsd[bin] < DBKNEE) {
            excite[bin] += (DBKNEE - bndpsd[bin]) >> 2;
        }
        mask[bin] = max_int(excite[bin], hth[enc->fscod][bin]);
    }
}

/* Step 7.2.2.7. snr is csnroffst * 16 + fsnroffst, 0 to 1023. */
static void allocate(const AC3Enc *enc, const uint8_t *exp,
                     const int16_t *mask, int end, int snr, uint8_t *bap)
{
    int snroffset = (snr - 15 * 16) * 4;

    if (snr == 0) {                 /* 7.2.2.1.1 */
        memset(bap, 0, end);
        return;
    }
    for (int i = 0, band = 0; i < end; band++) {
        int last = enc->bndtab[band + 1] < end ? enc->bndtab[band + 1] : end;
        int m = mask[band] - snroffset - FLOOR;

        m = (max_int(m, 0) & 0x1fe0) + FLOOR;
        for (; i < last; i++) {
            int address = (3072 - (exp[i] << 7) - m) >> 5;

            bap[i] = baptab[address < 0 ? 0 : address > 63 ? 63 : address];
        }
    }
}

/* Allocate every set and count the mantissa bits of each block. */
static void mantissa_bits(AC3Enc *enc, int snr, int bits[BLOCKS])
{
    static const uint8_t single[16] = {     /* bits of an ungrouped mantissa */
        0, 0, 0, 3, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16,
    };
    int count[MAX_CH][BLOCKS][16];

    for (int blk = 0; blk < BLOCKS; blk++) {
        int total[16] = { 0 };

        for (int ch = 0; ch < enc->nchans; ch++) {
            int first = enc->set[ch][blk];

            if (first == blk) {
                int end = channel_end(enc, ch);

                allocate(enc, enc->exp[ch][blk], enc->mask[ch][blk], end, snr,
                         enc->bap[ch][blk]);
                memset(count[ch][blk], 0, sizeof(count[ch][blk]));
                for (int i = 0; i < end; i++) {
                    count[ch][blk][enc->bap[ch][blk][i]]++;
                }
            }
            for (int b = 1; b < 16; b++) {
                total[b] += count[ch][first][b];
            }
        }
        bits[blk] = (total[1] + 2) / 3 * 5 + (total[2] + 2) / 3 * 7 +
                    (total[4] + 1) / 2 * 7;
        for (int b = 3; b < 16; b++) {
            bits[blk] += total[b] * single[b];
        }
    }
}

/* ---- Bit stream, 5.3 ---- */

/* syncinfo and bsi; crc1 is filled in at the end. */
static void write_header(const AC3Enc *enc, BitWriter *bw, int frmsizecod)
{
    put_bits(bw, 16, 0x0b77);
    put_bits(bw, 16, 0);                        /* crc1 */
    put_bits(bw, 2, enc->fscod);
    put_bits(bw, 6, frmsizecod);
    put_bits(bw, 5, 8);                         /* bsid */
    put_bits(bw, 3, 0);                         /* bsmod: complete main */
    put_bits(bw, 3, enc->acmod);
    if ((enc->acmod & 1) && enc->acmod != 1) {
        put_bits(bw, 2, 1);                     /* cmixlev: -4.5 dB */
    }
    if (enc->acmod & 4) {
        put_bits(bw, 2, 1);                     /* surmixlev: -6 dB */
    }
    if (enc->acmod == 2) {
        put_bits(bw, 2, 0);                     /* dsurmod: not indicated */
    }
    put_bits(bw, 1, enc->lfeon);
    put_bits(bw, 5, 31);                        /* dialnorm: -31 dB */
    put_bits(bw, 3, 0);             /* compre, langcode, audprodie */
    put_bits(bw, 1, 0);                         /* copyrightb */
    put_bits(bw, 1, 1);                         /* origbs */
    put_bits(bw, 3, 0);             /* timecod1e, timecod2e, addbsie */
}

static void write_exponents(BitWriter *bw, const uint8_t *exp, int end,
                            int strategy)
{
    int size = group_size(strategy);
    int previous = exp[0];

    put_bits(bw, 4, previous);
    for (int g = 0, i = 1; g < group_count(end, strategy); g++) {
        unsigned code = 0;

        for (int k = 0; k < 3; k++, i += size) {
            code = code * 5 + (exp[i] - previous + 2);
            previous = exp[i];
        }
        put_bits(bw, 7, code);
    }
}

/* audblk up to the mantissas; skip is its count of fill bytes. */
static void write_side_info(const AC3Enc *enc, BitWriter *bw, int blk, int skip)
{
    for (int ch = 0; ch < enc->nfchans; ch++) {
        put_bits(bw, 1, enc->blksw[ch][blk]);
    }
    for (int ch = 0; ch < enc->nfchans; ch++) {
        put_bits(bw, 1, enc->dithflag[ch][blk]);
    }
    put_bits(bw, 1, 0);                         /* dynrnge */
    put_bits(bw, 1, blk == 0);                  /* cplstre */
    if (blk == 0) {
        put_bits(bw, 1, 0);                     /* cplinu */
    }
    if (enc->acmod == 2) {
        bool send = blk == 0 || memcmp(enc->rematflg[blk],
                                       enc->rematflg[blk - 1], 4);

        put_bits(bw, 1, send);                  /* rematstr */
        for (int band = 0; send && band < 4; band++) {
            put_bits(bw, 1, enc->rematflg[blk][band]);
        }
    }
    for (int ch = 0; ch < enc->nfchans; ch++) {
        put_bits(bw, 2, enc->strategy[ch][blk]);
    }
    if (enc->lfeon) {
        put_bits(bw, 1, enc->strategy[enc->nfchans][blk] != STRATEGY_REUSE);
    }
    for (int ch = 0; ch < enc->nfchans; ch++) {
        if (enc->strategy[ch][blk] != STRATEGY_REUSE) {
            put_bits(bw, 6, enc->frame_chbwcod);
        }
    }
    for (int ch = 0; ch < enc->nchans; ch++) {
        if (enc->strategy[ch][blk] != STRATEGY_REUSE) {
            write_exponents(bw, enc->exp[ch][blk], channel_end(enc, ch),
                            enc->strategy[ch][blk]);
            if (ch < enc->nfchans) {
                put_bits(bw, 2, 0);             /* gainrng */
            }
        }
    }
    put_bits(bw, 1, blk == 0);                  /* baie */
    if (blk == 0) {
        put_bits(bw, 2, SDCYCOD);
        put_bits(bw, 2, FDCYCOD);
        put_bits(bw, 2, SGAINCOD);
        put_bits(bw, 2, DBPBCOD);
        put_bits(bw, 3, FLOORCOD);
    }
    put_bits(bw, 1, blk == 0);                  /* snroffste */
    if (blk == 0) {
        put_bits(bw, 6, enc->csnroffst);
        for (int ch = 0; ch < enc->nchans; ch++) {
            put_bits(bw, 4, enc->fsnroffst);
            put_bits(bw, 3, FGAINCOD);
        }
    }
    put_bits(bw, 1, 0);                         /* deltbaie */
    put_bits(bw, 1, skip > 0);                  /* skiple */
    if (skip > 0) {
        put_bits(bw, 9, skip);
        for (int i = 0; i < skip; i++) {
            put_bits(bw, 8, 0);
        }
    }
}

/* ---- Mantissas, 7.3 ---- */

#define MAX_MANTISSAS   (MAX_FBW * 253 + LFE_END)

typedef struct Mantissas {
    int n;
    uint16_t code[MAX_MANTISSAS];
    uint8_t bits[MAX_MANTISSAS];
    struct {
        int at, left, weight;
    } group[3];                     /* for bap 1, 2 and 4 */
} Mantissas;

static void add_grouped(Mantissas *m, int which, int levels, int members,
                        int bits, int code)
{
    if (!m->group[which].left) {
        m->group[which].at = m->n;
        m->group[which].left = members;
        m->group[which].weight = members == 3 ? levels * levels : levels;
        m->code[m->n] = 0;
        m->bits[m->n++] = bits;
    }
    m->code[m->group[which].at] += code * m->group[which].weight;
    m->group[which].weight /= levels;
    m->group[which].left--;
}

static void add_mantissa(Mantissas *m, int bap, float value)
{
    static const uint8_t levels[6] = { 0, 3, 5, 7, 11, 15 };
    static const uint8_t width[16] = {
        0, 0, 0, 3, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 16,
    };
    int code;

    if (bap >= 6) {                 /* two's complement, rounded */
        int limit = 1 << (width[bap] - 1);
        long q = lrintf(value * limit);

        q = q >= limit ? limit - 1 : q < -limit ? -limit : q;
        m->code[m->n] = q & (2 * limit - 1);
        m->bits[m->n++] = width[bap];
        return;
    }
    /* Symmetric: the nearest of (2 code - (L - 1)) / L. */
    code = (int)((value + 1) * levels[bap] * 0.5f);
    code = code < 0 ? 0 : code >= levels[bap] ? levels[bap] - 1 : code;
    switch (bap) {
    case 1:
        add_grouped(m, 0, 3, 3, 5, code);
        break;
    case 2:
        add_grouped(m, 1, 5, 3, 7, code);
        break;
    case 4:
        add_grouped(m, 2, 11, 2, 7, code);
        break;
    default:
        m->code[m->n] = code;
        m->bits[m->n++] = width[bap];
        break;
    }
}

static void write_mantissas(const AC3Enc *enc, BitWriter *bw, int blk)
{
    Mantissas m;

    m.n = 0;
    memset(m.group, 0, sizeof(m.group));
    for (int ch = 0; ch < enc->nchans; ch++) {
        int first = enc->set[ch][blk];

        for (int i = 0; i < channel_end(enc, ch); i++) {
            int bap = enc->bap[ch][first][i];

            if (bap) {
                float scale = (float)(1 << enc->exp[ch][first][i]);

                add_mantissa(&m, bap, enc->coef[ch][blk][i] * scale);
            }
        }
    }
    for (int i = 0; i < m.n; i++) {
        put_bits(bw, m.bits[i], m.code[i]);
    }
}

/* ---- A frame ---- */

/*
 * Settle the exponents and the SNR offset for this frame. Sets side[] and
 * mant[] to the bits of each block, and returns the header's bits.
 */
static int fit_frame(AC3Enc *enc, int frmsizecod, int side[BLOCKS],
                     int mant[BLOCKS])
{
    /* The least SNR offset (csnroffst * 16 + fsnroffst) a level may end at. */
    static const int wanted[4] = { 9 * 16, 7 * 16, 5 * 16, 0 };
    int five_eighths = ((enc->words >> 1) + (enc->words >> 3)) * 16;
    int frame = enc->words * 16;
    BitWriter count = { NULL, 0 };
    int header;

    write_header(enc, &count, frmsizecod);
    header = count.pos;

    for (int level = 0; ; level++) {
        int low = -1, high = 1023, side_total = 0;

        enc->frame_chbwcod = level < 3 ? enc->chbwcod : 0;
        for (int ch = 0; ch < enc->nchans; ch++) {
            choose_strategies(enc, ch, level);
            for (int blk = 0; blk < BLOCKS; blk++) {
                if (enc->set[ch][blk] == blk) {
                    encode_exponents(enc, ch, blk);
                    masking_curve(enc, enc->exp[ch][blk], channel_end(enc, ch),
                                  enc->mask[ch][blk]);
                }
            }
        }
        for (int blk = 0; blk < BLOCKS; blk++) {
            count.pos = 0;
            write_side_info(enc, &count, blk, 0);
            side[blk] = count.pos;
            side_total += count.pos;
        }
        /*
         * The largest offset whose frame fits, with the two limits of 5.5:
         * blocks 0 and 1 end within the first 5/8, and block 5's mantissas
         * with auxdata and errorcheck (18 bits) within the last 3/8.
         */
        while (low < high) {
            int mid = (low + high + 1) / 2;
            int used = header + side_total + 18;

            mantissa_bits(enc, mid, mant);
            for (int blk = 0; blk < BLOCKS; blk++) {
                used += mant[blk];
            }
            if (used <= frame &&
                header + side[0] + mant[0] + side[1] + mant[1] <=
                five_eighths && mant[5] + 18 <= frame - five_eighths) {
                low = mid;
            } else {
                high = mid - 1;
            }
        }
        /* Level 3 fits every mode at every rate, at offset 0 if need be. */
        if (low >= wanted[level] || level == 3) {
            int snr = max_int(low, 0);

            /* This size ignores the signal: a frame can't run over. */
            assert(low >= 0);
            enc->csnroffst = snr >> 4;
            enc->fsnroffst = snr & 15;
            mantissa_bits(enc, snr, mant);
            return header;
        }
    }
}

/*
 * Unused bits go to auxdata at the end of the frame, but 5.5 lets no more
 * than 3/8 of the frame hold block 5's mantissas and what follows. The rest
 * is filled into the skip fields of earlier blocks.
 */
static void place_fill(const AC3Enc *enc, int header, const int side[BLOCKS],
                       const int mant[BLOCKS], int skip[BLOCKS])
{
    int five_eighths = ((enc->words >> 1) + (enc->words >> 3)) * 16;
    int spare = enc->words * 16 - header - 18;
    int head_room = five_eighths - header - side[0] - mant[0] - side[1] -
                    mant[1];
    int excess;

    for (int blk = 0; blk < BLOCKS; blk++) {
        spare -= side[blk] + mant[blk];
    }
    excess = mant[5] + spare + 18 - (enc->words * 16 - five_eighths);
    for (int blk = BLOCKS - 1; blk >= 0; blk--) {
        int bytes = (excess + 7) / 8;
        int room = blk < 2 ? head_room : spare;

        skip[blk] = 0;
        room = room < spare ? room : spare;
        if (excess <= 0 || room < 9 + 8) {
            continue;
        }
        bytes = bytes > 511 ? 511 : bytes;
        bytes = bytes > (room - 9) / 8 ? (room - 9) / 8 : bytes;
        skip[blk] = bytes;
        spare -= 9 + 8 * bytes;
        excess -= 9 + 8 * bytes;
        if (blk < 2) {
            head_room -= 9 + 8 * bytes;
        }
    }
}

int ac3_enc_frame(AC3Enc *enc, const float *pcm, uint8_t *out, size_t size)
{
    int side[BLOCKS], mant[BLOCKS], skip[BLOCKS];
    int words, padding, pad = 0, frmsizecod, header;
    BitWriter bw = { out, 0 };

    if (!enc || !pcm || !out) {
        return AC3_ENC_ERR_ARGUMENT;
    }
    /* 1536 samples at this rate; only 44.1 kHz leaves a remainder. */
    words = bitrate_kbps[enc->rate_code] * 96000 / enc->sample_rate;
    padding = enc->padding +
              bitrate_kbps[enc->rate_code] * 96000 % enc->sample_rate;
    if (padding >= enc->sample_rate) {
        padding -= enc->sample_rate;
        pad = 1;
    }
    words += pad;
    if (size < (size_t)words * 2) {
        return AC3_ENC_ERR_BUFFER;
    }
    enc->padding = padding;
    enc->words = words;
    frmsizecod = enc->rate_code * 2 + pad;

    analyse(enc, pcm);
    if (enc->acmod == 2) {
        rematrix(enc);
    }
    extract_exponents(enc);
    header = fit_frame(enc, frmsizecod, side, mant);
    place_fill(enc, header, side, mant, skip);

    memset(out, 0, (size_t)words * 2);
    write_header(enc, &bw, frmsizecod);
    for (int blk = 0; blk < BLOCKS; blk++) {
        write_side_info(enc, &bw, blk, skip[blk]);
        write_mantissas(enc, &bw, blk);
    }
    /* auxbits, auxdatae, crcrsv and crc2 are already zero. */
    write_crcs(enc, out, words);
    return words * 2;
}

/* ---- Setup ---- */

static void init_tables(AC3Enc *enc)
{
    static const double q[2] = { 0.54119610, 1.30656296 };     /* Butterworth */
    double w0 = 2 * PI * 8000 / enc->sample_rate;

    for (int band = 0, bin = 0; band < BANDS; band++) {
        enc->bndtab[band] = bin;
        for (int i = 0; i < bndsz[band]; i++) {
            enc->masktab[bin++] = band;
        }
        enc->bndtab[band + 1] = bin;
    }
    for (int s = 0; s < 2; s++) {
        int m = s ? BLOCK / 2 : BLOCK;

        for (int n = 0; n < m / 2; n++) {
            double angle = PI * (n + 0.125) / m;

            enc->twiddle[s][n][0] = cos(angle);
            enc->twiddle[s][n][1] = -sin(angle);
        }
    }
    for (int n = 0; n < 64; n++) {
        enc->roots[n][0] = cos(2 * PI * n / 128);
        enc->roots[n][1] = -sin(2 * PI * n / 128);
    }
    for (int i = 0; i < 256; i++) {
        uint32_t crc = i << 8;

        for (int bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ (crc & 0x8000 ? 0x18005 : 0);
        }
        enc->crc_table[i] = crc;
    }
    for (int s = 0; s < 2; s++) {
        double alpha = sin(w0) / (2 * q[s]), a0 = 1 + alpha;
        Biquad *f = &enc->highpass[s];

        f->b0 = f->b2 = (1 + cos(w0)) / 2 / a0;
        f->b1 = -(1 + cos(w0)) / a0;
        f->a1 = -2 * cos(w0) / a0;
        f->a2 = (1 - alpha) / a0;
    }
}

/*
 * The upper frequency coded, by the bit rate each full bandwidth channel
 * has: a narrower band leaves more bits for what is in it.
 */
static int bandwidth_code(int sample_rate, int kbps_per_channel)
{
    int cutoff = kbps_per_channel >= 90 ? 20300 :
                 kbps_per_channel >= 64 ? 18000 :
                 kbps_per_channel >= 48 ? 15500 :
                 kbps_per_channel >= 32 ? 13000 :
                 kbps_per_channel >= 20 ? 10000 : 8000;
    int code = (cutoff * 512 / sample_rate - 73) / 3;

    return code < 0 ? 0 : code > 60 ? 60 : code;
}

AC3Enc *ac3_enc_new(int sample_rate, int bitrate, int acmod, int lfe,
                    int *error)
{
    static const int channels[8] = { 2, 1, 2, 3, 3, 4, 4, 5 };  /* Table 5.8 */
    int fscod = sample_rate == 48000 ? 0 : sample_rate == 44100 ? 1 :
                sample_rate == 32000 ? 2 : -1;
    int rate_code = -1, reason = 0;
    AC3Enc *enc = NULL;

    for (int i = 0; i < 19; i++) {
        if (bitrate == bitrate_kbps[i] * 1000) {
            rate_code = i;
        }
    }
    if (fscod < 0) {
        reason = AC3_ENC_ERR_SAMPLE_RATE;
    } else if (rate_code < 0) {
        reason = AC3_ENC_ERR_BITRATE;
    } else if (acmod < 1 || acmod > 7) {
        reason = AC3_ENC_ERR_ACMOD;
    } else if (lfe != 0 && lfe != 1) {
        reason = AC3_ENC_ERR_LFE;
    } else if (!(enc = calloc(1, sizeof(*enc)))) {
        reason = AC3_ENC_ERR_MEMORY;
    } else {
        enc->sample_rate = sample_rate;
        enc->fscod = fscod;
        enc->rate_code = rate_code;
        enc->acmod = acmod;
        enc->lfeon = lfe;
        enc->nfchans = channels[acmod];
        enc->nchans = enc->nfchans + lfe;
        enc->chbwcod = bandwidth_code(sample_rate,
                                      bitrate_kbps[rate_code] / enc->nfchans);
        init_tables(enc);
    }
    if (error) {
        *error = reason;
    }
    return enc;
}

int ac3_enc_channels(const AC3Enc *enc)
{
    return enc ? enc->nchans : AC3_ENC_ERR_ARGUMENT;
}

void ac3_enc_free(AC3Enc *enc)
{
    free(enc);
}
