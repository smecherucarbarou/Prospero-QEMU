/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * DTS Coherent Acoustics core encoder, written from ETSI TS 102 114 V1.6.1
 * (clauses 5 and C.3, tables D.1.2, D.2.1, D.6 and D.8).
 *
 * A frame is one subframe of two subsubframes: 16 samples in each of 32
 * subbands, and 8 LFE samples. Each subband takes one scale factor and one of
 * the quantisers that need no code book search: 4-element block codes up to
 * ABITS 7, plain two's complement above. Left out, all optional in the
 * standard: ADPCM prediction, Huffman codes (but for the one-bit "no
 * transient"), transients, high-frequency VQ, joint intensity and
 * sum/difference coding, the perfect-reconstruction filter bank, dynamic range,
 * CRCs, auxiliary data and every extension.
 *
 * The bit allocation shares one noise offset over all subbands, above a floor
 * from the levels of neighbouring subbands and the threshold of hearing. The
 * offset is searched until the frame is full; with a large enough one no
 * subband gets bits, so a frame always fits.
 */
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "dts_enc.h"

#define BANDS     32
#define BLOCKS    16            /* subband samples a frame */
#define TAPS      512
#define HISTORY   DTS_ENC_DELAY
#define MAIN_MAX  5
#define LFE_OUT   8             /* decimated by 64 */
#define ABITS_MAX 22            /* 19 bits a sample, past what s16 needs */
#define LFE_STEP  0.035         /* clause 5.6, LFE */

/*
 * The analysis is the synthesis bank of clause C.3.6 reversed: subband k uses
 * the D.8 prototype times this gain and a cosine. The pseudocode leaves the
 * decoder's output scale (rScale) open; this gain is the one for which
 * FFmpeg's decoder returns the input's level.
 */
#define ANALYSIS_GAIN 2.0
/*
 * The LFE low-pass undoes the decoder's droop up to here, and stops there. At
 * 48 kHz; the decoder's filter, so these too, scale with the sample rate.
 */
#define LFE_FLAT  180.0
#define LFE_STOP  300.0

/* D.8, non-perfect reconstruction: taps 0..255; h[511 - n] = -h[n]. */
static const double qmf_half[256] = {
    -1.390191784e-07, -1.693738625e-07, -2.030677564e-07, -2.404238444e-07,
    -2.818143514e-07, -3.276689142e-07, -3.784752209e-07, -4.347855338e-07,
    -4.972276315e-07, -5.665120852e-07, -6.434325428e-07, -7.288739425e-07,
    -8.238164355e-07, -9.293416952e-07, -1.046637067e-06, -1.176999604e-06,
    -1.321840614e-06, -1.482681114e-06, -1.661159786e-06, -1.859034001e-06,
    -2.078171747e-06, -2.320550948e-06, -2.588257530e-06, -2.883470643e-06,
    -3.208459020e-06, -3.565570978e-06, -3.957220997e-06, -4.385879038e-06,
    -4.854050530e-06, -5.364252502e-06, -5.918994248e-06, -6.520755960e-06,
    -7.171964626e-06, -7.874960829e-06, -8.631964192e-06, -9.445050637e-06,
    -1.031611009e-05, -1.124680875e-05, -1.223855270e-05, -1.329243969e-05,
    -1.440921824e-05, -1.558924305e-05, -1.683242772e-05, -1.813820381e-05,
    -1.950545993e-05, -2.093250441e-05, -2.241701623e-05, -2.395598858e-05,
    -2.554569073e-05, -2.718161704e-05, -2.885844333e-05, -3.056998685e-05,
    -3.230916263e-05, -3.406793985e-05, -3.583733633e-05, -3.760734762e-05,
    -3.936696885e-05, -4.110412556e-05, -4.280570283e-05, -4.445751256e-05,
    -4.604430433e-05, -4.754976908e-05, -4.895655002e-05, -5.024627535e-05,
    5.139957648e-05, 5.239612074e-05, 5.321469871e-05, 5.383323878e-05,
    5.422891263e-05, 5.437819709e-05, 5.425697600e-05, 5.384063843e-05,
    5.310418419e-05, 5.202236207e-05, 5.056979353e-05, 4.872112549e-05,
    4.645117951e-05, 4.373511547e-05, 4.054862075e-05, 3.686808850e-05,
    3.267079956e-05, 2.793515523e-05, 2.264085742e-05, 1.676913780e-05,
    1.030297699e-05, 3.227306706e-06, -4.470633485e-06, -1.280130618e-05,
    -2.177240640e-05, -3.138873581e-05, -4.165195787e-05, -5.256036457e-05,
    -6.410864444e-05, -7.628766616e-05, -8.908427117e-05, -1.024810626e-04,
    -1.164562127e-04, -1.309833024e-04, -1.460311323e-04, -1.615635992e-04,
    -1.775395358e-04, -1.939126523e-04, -2.106313768e-04, -2.276388550e-04,
    -2.448728774e-04, -2.622658503e-04, -2.797449124e-04, -2.972317743e-04,
    -3.146430245e-04, -3.318900708e-04, -3.488793736e-04, -3.655125911e-04,
    -3.816867538e-04, -3.972945851e-04, -4.122247046e-04, -4.263620067e-04,
    -4.395879805e-04, -4.517810594e-04, -4.628172028e-04, -4.725702747e-04,
    -4.809123348e-04, -4.877146275e-04, -4.928477574e-04, -4.961824161e-04,
    -4.975944757e-04, -4.969481961e-04, -4.941228544e-04, -4.889960401e-04,
    4.814492422e-04, 4.713678791e-04, 4.586426076e-04, 4.431701091e-04,
    4.248536134e-04, 4.036037717e-04, 3.793396754e-04, 3.519894381e-04,
    3.214911267e-04, 2.877934603e-04, 2.508567995e-04, 2.106537577e-04,
    1.671699720e-04, 1.204049113e-04, 7.037253090e-05, 1.710198012e-05,
    -3.936182839e-05, -9.895755647e-05, -1.616069785e-04, -2.272142592e-04,
    -2.956659591e-04, -3.668301215e-04, -4.405563814e-04, -5.166754709e-04,
    -5.949990009e-04, -6.753197522e-04, -7.574109477e-04, -8.410271257e-04,
    -9.259034996e-04, -1.011756598e-03, -1.098284614e-03, -1.185167348e-03,
    -1.272067428e-03, -1.358630019e-03, -1.444484224e-03, -1.529243193e-03,
    -1.612505526e-03, -1.693855622e-03, -1.772865304e-03, -1.849094522e-03,
    -1.922092517e-03, -1.991399564e-03, -2.056547208e-03, -2.117061289e-03,
    -2.172462177e-03, -2.222266514e-03, -2.265989315e-03, -2.303145360e-03,
    -2.333251061e-03, -2.355825622e-03, -2.370394068e-03, -2.376487479e-03,
    -2.373647178e-03, -2.361423569e-03, -2.339380793e-03, -2.307097195e-03,
    -2.264167881e-03, -2.210205887e-03, -2.144844970e-03, -2.067740774e-03,
    -1.978572691e-03, -1.877046190e-03, -1.762894331e-03, -1.635878929e-03,
    1.495792647e-03, 1.342460280e-03, 1.175740734e-03, 9.955273708e-04,
    8.017504588e-04, 5.943773431e-04, 3.734139318e-04, 1.389056415e-04,
    -1.090620208e-04, -3.703625989e-04, -6.448282511e-04, -9.322494152e-04,
    -1.232374110e-03, -1.544908970e-03, -1.869517611e-03, -2.205822384e-03,
    -2.553403843e-03, -2.911801683e-03, -3.280514618e-03, -3.659002949e-03,
    -4.046686925e-03, -4.442950245e-03, -4.847140983e-03, -5.258570891e-03,
    -5.676518660e-03, -6.100233644e-03, -6.528933067e-03, -6.961807609e-03,
    -7.398022339e-03, -7.836719044e-03, -8.277016692e-03, -8.718019351e-03,
    -9.158811532e-03, -9.598465636e-03, -1.003604382e-02, -1.047059800e-02,
    -1.090117730e-02, -1.132682897e-02, -1.174659748e-02, -1.215953380e-02,
    -1.256469358e-02, -1.296114177e-02, -1.334795821e-02, -1.372423489e-02,
    -1.408908330e-02, -1.444163360e-02, -1.478104480e-02, -1.510649733e-02,
    -1.541720331e-02, -1.571240649e-02, -1.599138230e-02, -1.625344716e-02,
    -1.649795473e-02, -1.672429405e-02, -1.693190821e-02, -1.712027565e-02,
    -1.728892699e-02, -1.743743755e-02, -1.756543480e-02, -1.767260395e-02,
    -1.775865816e-02, -1.782339066e-02, -1.786663756e-02, -1.788828894e-02,
};

/* D.8, 64 x LFE interpolation: taps 0..255; h[511 - n] = h[n]. */
static const double lfe_half[256] = {
    2.658434387e-04, 8.179365250e-05, 9.439323912e-05, 1.082170274e-04,
    1.233371440e-04, 1.397485757e-04, 1.575958013e-04, 1.769922383e-04,
    1.981738606e-04, 2.211847313e-04, 2.460231190e-04, 2.726115927e-04,
    3.013863170e-04, 3.328395542e-04, 3.658991191e-04, 4.018281470e-04,
    4.401875485e-04, 4.812776169e-04, 5.252459669e-04, 5.721592461e-04,
    6.222130032e-04, 6.755515351e-04, 7.324148901e-04, 7.928516716e-04,
    8.570110658e-04, 9.251192096e-04, 9.974770946e-04, 1.073930296e-03,
    1.155023579e-03, 1.240676851e-03, 1.331258914e-03, 1.426893868e-03,
    1.527829794e-03, 1.634211512e-03, 1.746327500e-03, 1.864377526e-03,
    1.988604199e-03, 2.119151875e-03, 2.256359672e-03, 2.400433412e-03,
    2.551567042e-03, 2.710093278e-03, 2.876190469e-03, 3.050152911e-03,
    3.232272575e-03, 3.422776936e-03, 3.621967277e-03, 3.830091329e-03,
    4.047499038e-03, 4.274417181e-03, 4.511159845e-03, 4.758012015e-03,
    5.015311297e-03, 5.283284001e-03, 5.562345497e-03, 5.852684379e-03,
    6.154712290e-03, 6.468691397e-03, 6.794991903e-03, 7.133882027e-03,
    7.485736627e-03, 7.850865833e-03, 8.229630999e-03, 8.622321300e-03,
    9.029330686e-03, 9.450953454e-03, 9.887560271e-03, 1.033949479e-02,
    1.080708485e-02, 1.129068248e-02, 1.179065090e-02, 1.230732165e-02,
    1.284105983e-02, 1.339218579e-02, 1.396108977e-02, 1.454808749e-02,
    1.515355054e-02, 1.577781141e-02, 1.642123051e-02, 1.708412915e-02,
    1.776690222e-02, 1.846982725e-02, 1.919330470e-02, 1.993762329e-02,
    2.070316114e-02, 2.149021253e-02, 2.229913883e-02, 2.313023806e-02,
    2.398385666e-02, 2.486028522e-02, 2.575986087e-02, 2.668286115e-02,
    2.762960829e-02, 2.860039286e-02, 2.959549613e-02, 3.061520495e-02,
    3.165979683e-02, 3.272953629e-02, 3.382468969e-02, 3.494550660e-02,
    3.609224036e-02, 3.726511076e-02, 3.846437484e-02, 3.969023004e-02,
    4.094288871e-02, 4.222255200e-02, 4.352942482e-02, 4.486365616e-02,
    4.622544348e-02, 4.761491716e-02, 4.903224111e-02, 5.047753453e-02,
    5.195093155e-02, 5.345252529e-02, 5.498242006e-02, 5.654069409e-02,
    5.812742189e-02, 5.974265561e-02, 6.138643622e-02, 6.305878609e-02,
    6.475970894e-02, 6.648923457e-02, 6.824731827e-02, 7.003392279e-02,
    7.184901088e-02, 7.369252294e-02, 7.556436211e-02, 7.746443897e-02,
    7.939263433e-02, 8.134882897e-02, 8.333285898e-02, 8.534456789e-02,
    8.738376945e-02, 8.945026249e-02, 9.154383838e-02, 9.366425127e-02,
    9.581124038e-02, 9.798453748e-02, 1.001838669e-01, 1.024089083e-01,
    1.046593264e-01, 1.069347933e-01, 1.092349365e-01, 1.115593687e-01,
    1.139076948e-01, 1.162794977e-01, 1.186743453e-01, 1.210917681e-01,
    1.235313043e-01, 1.259924471e-01, 1.284746826e-01, 1.309774816e-01,
    1.335003078e-01, 1.360425949e-01, 1.386037618e-01, 1.411831975e-01,
    1.437802613e-01, 1.463943720e-01, 1.490248144e-01, 1.516709626e-01,
    1.543320864e-01, 1.570075154e-01, 1.596965194e-01, 1.623983532e-01,
    1.651122719e-01, 1.678375006e-01, 1.705732346e-01, 1.733186990e-01,
    1.760730892e-01, 1.788355410e-01, 1.816052496e-01, 1.843813360e-01,
    1.871629506e-01, 1.899491698e-01, 1.927391142e-01, 1.955319196e-01,
    1.983266175e-01, 2.011223286e-01, 2.039180547e-01, 2.067128718e-01,
    2.095058411e-01, 2.122959495e-01, 2.150822729e-01, 2.178637981e-01,
    2.206395119e-01, 2.234084606e-01, 2.261696160e-01, 2.289219648e-01,
    2.316644788e-01, 2.343961596e-01, 2.371159792e-01, 2.398228943e-01,
    2.425158769e-01, 2.451938838e-01, 2.478559017e-01, 2.505008876e-01,
    2.531278133e-01, 2.557355762e-01, 2.583232224e-01, 2.608896792e-01,
    2.634339035e-01, 2.659549415e-01, 2.684516609e-01, 2.709231377e-01,
    2.733682692e-01, 2.757860720e-01, 2.781755328e-01, 2.805356979e-01,
    2.828655839e-01, 2.851640880e-01, 2.874303460e-01, 2.896633744e-01,
    2.918621898e-01, 2.940258980e-01, 2.961534858e-01, 2.982441187e-01,
    3.002967536e-01, 3.023106754e-01, 3.042849004e-01, 3.062185347e-01,
    3.081108034e-01, 3.099608123e-01, 3.117676973e-01, 3.135308027e-01,
    3.152491748e-01, 3.169221282e-01, 3.185488880e-01, 3.201287389e-01,
    3.216609657e-01, 3.231448531e-01, 3.245797157e-01, 3.259649575e-01,
    3.272998929e-01, 3.285838962e-01, 3.298164308e-01, 3.309969604e-01,
    3.321248591e-01, 3.331996202e-01, 3.342207968e-01, 3.351879120e-01,
    3.361004293e-01, 3.369580209e-01, 3.377602994e-01, 3.385068178e-01,
    3.391972482e-01, 3.398312926e-01, 3.404086530e-01, 3.409290314e-01,
    3.413922191e-01, 3.417979777e-01, 3.421461284e-01, 3.424364924e-01,
    3.426689506e-01, 3.428434134e-01, 3.429597318e-01, 3.430179358e-01,
};

/* D.1.2, the 7-bit square root table. */
static const uint32_t scale_table[125] = {
    1, 1, 2, 2, 2, 2, 3, 3,
    3, 4, 4, 5, 6, 7, 7, 8,
    10, 11, 12, 14, 16, 18, 20, 23,
    26, 30, 34, 38, 44, 50, 56, 64,
    72, 82, 93, 106, 120, 136, 155, 176,
    200, 226, 257, 292, 331, 376, 427, 484,
    550, 624, 708, 804, 912, 1035, 1175, 1334,
    1514, 1718, 1950, 2213, 2512, 2851, 3236, 3673,
    4169, 4732, 5370, 6095, 6918, 7852, 8913, 10116,
    11482, 13032, 14791, 16788, 19055, 21627, 24547, 27861,
    31623, 35892, 40738, 46238, 52481, 59566, 67608, 76736,
    87096, 98855, 112202, 127350, 144544, 164059, 186209, 211349,
    239883, 272270, 309030, 350752, 398107, 451856, 512861, 582103,
    660693, 749894, 851138, 966051, 1096478, 1244515, 1412538, 1603245,
    1819701, 2065380, 2344229, 2660725, 3019952, 3427678, 3890451, 4415704,
    5011872, 5688529, 6456542, 7328245, 8317638,
};

/* D.2.1, lossy step sizes times 2^22. */
static const uint32_t step_table[ABITS_MAX + 1] = {
    0, 6710886, 4194304, 3355443, 2474639, 2097152, 1761608, 1426063,
    796918, 461373, 251658, 146801, 79692, 46137, 27263, 16777,
    10486, 5872, 3355, 1887, 1258, 713, 336,
};

/* D.6: the block codes of ABITS 1..7, four samples each. */
static const uint8_t block_levels[8] = { 0, 3, 5, 7, 9, 13, 17, 25 };
static const uint8_t block_bits[8] = { 0, 7, 10, 12, 13, 15, 17, 19 };

struct DtsEnc {
    int sfreq, rate;            /* header codes */
    int channels;               /* in the input, LFE included */
    int nmain;                  /* without it */
    bool lfe;
    int frame_bytes;
    double prototype[TAPS];
    double lfe_fir[TAPS];       /* before decimation */
    double cosine[BANDS][64];
    double hearing_db[BANDS];
    int source[MAIN_MAX];       /* stream channel -> input channel */
    float pcm[MAIN_MAX + 1][HISTORY + DTS_ENC_SAMPLES];     /* LFE last */
};

typedef struct Band {
    double peak_db, level_db, floor_db;
    double peak;
    uint8_t abits;
} Band;

typedef struct Bits {
    uint8_t *out;
    size_t pos;                 /* bits */
} Bits;

static void put(Bits *b, unsigned n, uint32_t v)
{
    while (n--) {
        b->out[b->pos >> 3] |= ((v >> n) & 1) << (7 - (b->pos & 7));
        b->pos++;
    }
}

static int sfreq_code(int sample_rate)
{
    switch (sample_rate) {      /* table 5-5 */
    case 32000: return 3;
    case 44100: return 8;
    case 48000: return 13;
    default: return -1;
    }
}

static int rate_code(int bitrate)
{
    switch (bitrate) {          /* table 5-7 */
    case 768000: return 15;
    case 1509000: case 1509750: case 1536000: return 24;
    default: return -1;
    }
}

int dts_enc_check(int sample_rate, int bitrate, int channels, int lfe)
{
    if (sfreq_code(sample_rate) < 0) {
        return DTS_ENC_ERR_SAMPLE_RATE;
    }
    if (rate_code(bitrate) < 0) {
        return DTS_ENC_ERR_BITRATE;
    }
    if (channels != 2 && channels != 6) {
        return DTS_ENC_ERR_CHANNELS;
    }
    if (lfe != (channels == 6)) {
        return DTS_ENC_ERR_LFE;
    }
    return DTS_ENC_OK;
}

/* Gain of the D.8 LFE interpolator, which every decoder applies, at f Hz. */
static double interpolator_gain(double f, int sample_rate, double pi)
{
    double sum = 0;
    int n;

    for (n = 0; n < TAPS / 2; n++) {
        sum += 2 * lfe_half[n] *
               cos(2 * pi * f / sample_rate * (n - (TAPS - 1) / 2.0));
    }
    return fabs(sum) / 64;
}

/*
 * The low-pass before decimation: linear phase, the inverse of the
 * interpolator's droop up to LFE_FLAT, then a raised cosine down to LFE_STOP.
 * Hann windowed, from the response sampled every 2 Hz. Through a decoder it
 * is level within 1 dB from 20 to 120 Hz at 48 kHz (80 Hz at 32 kHz).
 */
static void design_lfe(DtsEnc *e, int sample_rate, double pi)
{
    const double flat = LFE_FLAT * sample_rate / 48000;
    const double stop = LFE_STOP * sample_rate / 48000;
    const double df = 2.0;
    double f, sum = 0;
    int n;

    for (f = df / 2; f < stop; f += df) {
        double want = 1 / interpolator_gain(fmin(f, flat), sample_rate, pi);

        if (f > flat) {
            want *= 0.5 + 0.5 * cos(pi * (f - flat) / (stop - flat));
        }
        for (n = 0; n < TAPS / 2; n++) {
            e->lfe_fir[n] += want * 2 * df / sample_rate *
                cos(2 * pi * f / sample_rate * (n - (TAPS - 1) / 2.0));
        }
    }
    for (n = 0; n < TAPS / 2; n++) {
        e->lfe_fir[n] *= 0.5 - 0.5 * cos(2 * pi * (n + 0.5) / TAPS);
        e->lfe_fir[TAPS - 1 - n] = e->lfe_fir[n];
        sum += 2 * e->lfe_fir[n];
    }
    for (n = 0; n < TAPS; n++) {
        e->lfe_fir[n] /= sum;   /* unity at DC */
    }
}

DtsEnc *dts_enc_new(int sample_rate, int bitrate, int channels, int lfe)
{
    /* AMODE 9 is C L R SL SR; AMODE 2 is L R. */
    static const uint8_t from_51[MAIN_MAX] = { 2, 0, 1, 4, 5 };
    const double pi = acos(-1.0);
    DtsEnc *e;
    int i, k, n;

    if (dts_enc_check(sample_rate, bitrate, channels, lfe) != DTS_ENC_OK) {
        return NULL;
    }
    e = calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->sfreq = sfreq_code(sample_rate);
    e->rate = rate_code(bitrate);
    e->channels = channels;
    e->lfe = lfe;
    e->nmain = channels - lfe;
    for (i = 0; i < e->nmain; i++) {
        e->source[i] = lfe ? from_51[i] : i;
    }
    /* the nominal rate's bytes per 512 samples, a multiple of four */
    if (e->rate == 24) {
        bitrate = 1509750;
    }
    e->frame_bytes = (int)((int64_t)bitrate * DTS_ENC_SAMPLES / 8 /
                           sample_rate) & ~3;

    for (n = 0; n < TAPS / 2; n++) {
        e->prototype[n] = qmf_half[n];
        e->prototype[TAPS - 1 - n] = -qmf_half[n];
    }
    if (e->lfe) {
        design_lfe(e, sample_rate, pi);
    }
    /* the synthesis bank's response to subband k is prototype[n] times a
       multiple of this, of period 64 in n */
    for (k = 0; k < BANDS; k++) {
        double sign = (k + 1) & 2 ? -1.0 : 1.0;

        for (i = 0; i < 64; i++) {
            e->cosine[k][i] = sign * ANALYSIS_GAIN *
                              cos((2 * k + 1) * (2 * i + 33) * pi / 128.0);
        }
    }
    /* threshold of hearing in dB below full scale, taken to be 96 dB SPL */
    for (k = 0; k < BANDS; k++) {
        double khz = (k + 0.5) * sample_rate / 64.0 / 1000.0;
        double spl = 3.64 * pow(khz, -0.8) -
                     6.5 * exp(-0.6 * (khz - 3.3) * (khz - 3.3)) +
                     1e-3 * pow(khz, 4.0);

        e->hearing_db[k] = fmin(spl, 40.0) - 96.0 + 20.0 * log10(8388608.0);
    }
    return e;
}

void dts_enc_free(DtsEnc *enc)
{
    free(enc);
}

/* 32 subband samples from the 512 PCM samples that end with the newest 32. */
static void analyse(const DtsEnc *e, const float *w, float out[BANDS][BLOCKS],
                    int block)
{
    double z[64];
    int i, j, k;

    for (i = 0; i < 64; i++) {
        double sum = 0;

        for (j = i; j < TAPS; j += 64) {
            sum += w[j] * e->prototype[j];
        }
        z[i] = sum;
    }
    for (k = 0; k < BANDS; k++) {
        double sum = 0;

        for (i = 0; i < 64; i++) {
            sum += e->cosine[k][i] * z[i];
        }
        out[k][block] = (float)sum;
    }
}

/* The smallest scale factor index whose value covers v. */
static int scale_index(double v)
{
    int lo = 0, hi = (int)(sizeof(scale_table) / sizeof(scale_table[0])) - 1;

    while (lo < hi) {
        int mid = (lo + hi) / 2;

        if (scale_table[mid] >= v) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

static int quantiser_max(int abits)
{
    return abits <= 7 ? block_levels[abits] / 2 : (1 << (abits - 4)) - 1;
}

/* Bits of a subband's audio, scale factor and transient mode. */
static int band_bits(int abits)
{
    if (!abits) {
        return 0;
    }
    return 1 + 7 + (abits <= 7 ? 4 * block_bits[abits] : BLOCKS * (abits - 3));
}

/* Allocates for a noise level of floor + offset; returns the bits it takes. */
static int allocate(const DtsEnc *e, Band band[MAIN_MAX][BANDS],
                    const double *quant_db, double offset, int *nsubs)
{
    int bits = 0, ch, k;

    for (ch = 0; ch < e->nmain; ch++) {
        nsubs[ch] = 2;          /* SUBS cannot say less */
        for (k = 0; k < BANDS; k++) {
            Band *b = &band[ch][k];
            double noise = b->floor_db + offset;
            int a = 0;

            if (b->peak > 0 && b->level_db > noise) {
                /* error power of a peak-normalised quantiser */
                double need = b->peak_db - 10.8 - noise;

                for (a = 1; a < ABITS_MAX && quant_db[a] < need; a++) {
                }
                bits += band_bits(a);
                if (k >= nsubs[ch]) {
                    nsubs[ch] = k + 1;
                }
            }
            b->abits = (uint8_t)a;
        }
        bits += 6 * nsubs[ch];  /* PMODE and ABITS */
    }
    return bits;
}

static void measure(const DtsEnc *e, float sub[MAIN_MAX][BANDS][BLOCKS],
                    Band band[MAIN_MAX][BANDS])
{
    int ch, k, j, m;

    for (ch = 0; ch < e->nmain; ch++) {
        for (k = 0; k < BANDS; k++) {
            Band *b = &band[ch][k];
            double peak = 0, power = 0;

            for (m = 0; m < BLOCKS; m++) {
                double v = fabs(sub[ch][k][m]);

                peak = fmax(peak, v);
                power += v * v;
            }
            b->peak = peak;
            b->peak_db = 20.0 * log10(peak + 1e-9);
            b->level_db = 10.0 * log10(power / BLOCKS + 1e-18);
        }
        for (k = 0; k < BANDS; k++) {
            double mask = e->hearing_db[k];

            /* what a neighbour masks falls off faster downwards */
            for (j = 0; j < BANDS; j++) {
                double away = k >= j ? 18.0 * (k - j) : 30.0 * (j - k);

                mask = fmax(mask, band[ch][j].level_db - away);
            }
            band[ch][k].floor_db = mask;
        }
    }
}

static void put_headers(const DtsEnc *e, Bits *b, const int *nsubs)
{
    /* SEL of ABITS 1..10: the block code, above ABITS 7 no further coding */
    static const uint8_t sel_bits[10] = { 1, 2, 2, 2, 2, 3, 3, 3, 3, 3 };
    static const uint8_t sel[10] = { 1, 3, 3, 3, 3, 7, 7, 7, 7, 7 };
    int ch, n;

    put(b, 32, 0x7ffe8001);
    put(b, 1, 1);                       /* FTYPE: normal */
    put(b, 5, 31);                      /* SHORT: none */
    put(b, 1, 0);                       /* CPF */
    put(b, 7, BLOCKS - 1);              /* NBLKS */
    put(b, 14, e->frame_bytes - 1);     /* FSIZE */
    put(b, 6, e->lfe ? 9 : 2);          /* AMODE */
    put(b, 4, e->sfreq);
    put(b, 5, e->rate);
    put(b, 1, 0);                       /* fixed */
    put(b, 4, 0);                       /* DYNF, TIMEF, AUXF, HDCD */
    put(b, 3, 0);                       /* EXT_AUDIO_ID */
    put(b, 1, 0);                       /* EXT_AUDIO */
    put(b, 1, 0);                       /* ASPF: DSYNC per subframe */
    put(b, 2, e->lfe ? 2 : 0);          /* LFF: 64 x */
    put(b, 1, 0);                       /* HFLAG */
    put(b, 1, 0);                       /* FILTS: non-perfect */
    put(b, 4, 7);                       /* VERNUM */
    put(b, 2, 0);                       /* CHIST */
    put(b, 3, 0);                       /* PCMR: 16 bit */
    put(b, 2, 0);                       /* SUMF, SUMS */
    put(b, 4, 0);                       /* DIALNORM: 0 dB */

    put(b, 4, 0);                       /* SUBFS: one subframe */
    put(b, 3, e->nmain - 1);            /* PCHS */
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 5, nsubs[ch] - 2);       /* SUBS */
    }
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 5, nsubs[ch] - 1);       /* VQSUB: no VQ subband */
    }
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 3, 0);                   /* JOINX */
    }
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 2, 0);                   /* THUFF: A4 */
    }
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 3, 6);                   /* SHUFF: 7-bit, linear */
    }
    for (ch = 0; ch < e->nmain; ch++) {
        put(b, 3, 6);                   /* BHUFF: 5-bit ABITS */
    }
    for (n = 0; n < 10; n++) {
        for (ch = 0; ch < e->nmain; ch++) {
            put(b, sel_bits[n], sel[n]);
        }
    }
}

/* The decimated LFE channel and its one scale factor. */
static void put_lfe(const DtsEnc *e, Bits *b)
{
    const float *x = e->pcm[e->nmain];
    double v[LFE_OUT], peak = 0;
    int m, n, index;

    for (m = 0; m < LFE_OUT; m++) {
        double sum = 0;

        for (n = 0; n < TAPS; n++) {
            sum += x[64 * m + n] * e->lfe_fir[n];
        }
        v[m] = sum;
        peak = fmax(peak, fabs(v[m]));
    }
    index = scale_index(peak / (127 * LFE_STEP));
    for (m = 0; m < LFE_OUT; m++) {
        long q = lrint(v[m] / (scale_table[index] * LFE_STEP));

        q = q > 127 ? 127 : q < -127 ? -127 : q;
        put(b, 8, (uint32_t)q & 0xff);
    }
    put(b, 8, index);
}

int dts_enc_frame(DtsEnc *enc, const int16_t *pcm, uint8_t *out, size_t size)
{
    float sub[MAIN_MAX][BANDS][BLOCKS];
    Band band[MAIN_MAX][BANDS];
    int32_t wide[MAIN_MAX][BANDS][BLOCKS];
    int scale[MAIN_MAX][BANDS];
    double quant_db[ABITS_MAX + 1] = { 0 };
    int nsubs[MAIN_MAX], capacity, ch, k, m, i, s, a;
    double low = -200.0, high = 300.0;
    Bits bits;

    if (!enc || !pcm || !out) {
        return DTS_ENC_ERR_ARGUMENT;
    }
    if (size < (size_t)enc->frame_bytes) {
        return DTS_ENC_ERR_BUFFER;
    }

    /* the new samples, in 24-bit units, behind each channel's history */
    for (ch = 0; ch < enc->nmain + enc->lfe; ch++) {
        int from = ch < enc->nmain ? enc->source[ch] : 3;

        for (i = 0; i < DTS_ENC_SAMPLES; i++) {
            enc->pcm[ch][HISTORY + i] = pcm[i * enc->channels + from] * 256.0f;
        }
    }
    for (ch = 0; ch < enc->nmain; ch++) {
        for (m = 0; m < BLOCKS; m++) {
            analyse(enc, &enc->pcm[ch][BANDS * m], sub[ch], m);
        }
    }

    measure(enc, sub, band);
    for (a = 1; a <= ABITS_MAX; a++) {
        quant_db[a] = 20.0 * log10(quantiser_max(a));
    }
    /* header, coding header, SSC and PSC, LFE, DSYNC */
    capacity = enc->frame_bytes * 8 -
               (104 + 7 + 45 * enc->nmain + 5 + (enc->lfe ? 72 : 0) + 16);
    for (i = 0; i < 16; i++) {
        double mid = (low + high) / 2;

        if (allocate(enc, band, quant_db, mid, nsubs) > capacity) {
            low = mid;
        } else {
            high = mid;
        }
    }
    allocate(enc, band, quant_db, high, nsubs);

    memset(out, 0, enc->frame_bytes);
    bits.out = out;
    bits.pos = 0;
    put_headers(enc, &bits, nsubs);

    put(&bits, 2, 1);                   /* SSC: two subsubframes */
    put(&bits, 3, 0);                   /* PSC */
    for (ch = 0; ch < enc->nmain; ch++) {
        put(&bits, nsubs[ch], 0);       /* PMODE: no prediction */
    }
    for (ch = 0; ch < enc->nmain; ch++) {
        for (k = 0; k < nsubs[ch]; k++) {
            put(&bits, 5, band[ch][k].abits);
        }
    }
    for (ch = 0; ch < enc->nmain; ch++) {
        for (k = 0; k < nsubs[ch]; k++) {
            if (band[ch][k].abits) {
                put(&bits, 1, 0);       /* TMODE: no transient */
            }
        }
    }
    for (ch = 0; ch < enc->nmain; ch++) {
        for (k = 0; k < nsubs[ch]; k++) {
            double step;
            int max;

            a = band[ch][k].abits;
            if (!a) {
                continue;
            }
            step = step_table[a] / 4194304.0;
            max = quantiser_max(a);
            scale[ch][k] = scale_index(band[ch][k].peak / (step * max));
            put(&bits, 7, scale[ch][k]);
            step *= scale_table[scale[ch][k]];
            for (m = 0; m < BLOCKS; m++) {
                long v = lrint(sub[ch][k][m] / step);

                wide[ch][k][m] = v > max ? max : v < -max ? -max : (int32_t)v;
            }
        }
    }
    if (enc->lfe) {
        put_lfe(enc, &bits);
    }
    for (s = 0; s < 2; s++) {
        for (ch = 0; ch < enc->nmain; ch++) {
            for (k = 0; k < nsubs[ch]; k++) {
                const int32_t *v = &wide[ch][k][8 * s];

                a = band[ch][k].abits;
                if (!a) {
                    continue;
                }
                if (a > 7) {
                    for (m = 0; m < 8; m++) {
                        put(&bits, a - 3, (uint32_t)v[m]);
                    }
                    continue;
                }
                for (i = 0; i < 2; i++) {
                    uint32_t code = 0;

                    /* the first sample is the lowest digit */
                    for (m = 3; m >= 0; m--) {
                        code = code * block_levels[a] + v[4 * i + m] +
                               quantiser_max(a);
                    }
                    put(&bits, block_bits[a], code);
                }
            }
        }
    }
    put(&bits, 16, 0xffff);             /* DSYNC */

    for (ch = 0; ch < enc->nmain + enc->lfe; ch++) {
        memmove(enc->pcm[ch], enc->pcm[ch] + DTS_ENC_SAMPLES,
                HISTORY * sizeof(float));
    }
    return enc->frame_bytes;
}
