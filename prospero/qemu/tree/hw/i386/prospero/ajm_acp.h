/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_AJM_ACP_H
#define PROSPERO_AJM_ACP_H

#include <stdbool.h>
#include <stdint.h>
#include <glib.h>
#include "qemu/typedefs.h"

typedef struct AjmAcp AjmAcp;
extern const VMStateDescription vmstate_prospero_ajm;
void prospero_regfn_set_ajm(PCIDevice *dev, AjmAcp *ajm);
void prospero_ajm_acp_exit(AjmAcp *s);

#define AJM_BUF_FRAGS 64u
#define AJM_JOB_BUFS  16u

/* Job result bits (sResult.result), PS4/PS5 AJM ABI. */
#define AJM_RESULT_NOT_INITIALIZED  0x00000001u
#define AJM_RESULT_INVALID_DATA     0x00000002u
#define AJM_RESULT_INVALID_PARAMETER 0x00000004u
#define AJM_RESULT_PARTIAL_INPUT    0x00000008u
#define AJM_RESULT_NOT_ENOUGH_ROOM  0x00000010u
#define AJM_RESULT_UNSUPPORTED_FLAG 0x00000080u
#define AJM_RESULT_SIDEBAND_TRUNCATED 0x00000100u
#define AJM_RESULT_CODEC_ERROR      0x40000000u
#define AJM_RESULT_FATAL            0x80000000u

/* Job control flags (libSceAjmi flag table at 0x8180). */
#define AJM_FLAG_SIDEBAND_CODEC_MASK 0x000007f8u
#define AJM_FLAG_GET_CODEC_INFO     0x00000800u
#define AJM_FLAG_RESET              0x00002000u
#define AJM_FLAG_INITIALIZE         0x00004000u
#define AJM_FLAG_MULTIPLE_FRAMES    0x00001000u
#define AJM_FLAG_RESAMPLE           0x00010000u
#define AJM_FLAG_SIDEBAND_RESAMPLE  (1ull << 44)
#define AJM_FLAG_SIDEBAND_GAPLESS   (1ull << 45)
#define AJM_FLAG_SIDEBAND_FORMAT    (1ull << 46)
#define AJM_FLAG_SIDEBAND_STREAM    (1ull << 47)

typedef struct AjmBuffer {
    bool out, direct;
    uint64_t va;            /* direct: in the game's memory */
    uint32_t start, end, count, len;
    uint16_t frag[AJM_BUF_FRAGS];
} AjmBuffer;

typedef struct AjmJob {
    uint32_t codec, instance;
    uint64_t flags;
    bool has_run;
    AjmBuffer data[AJM_JOB_BUFS], side[AJM_JOB_BUFS];
    uint32_t ndata, nside;
} AjmJob;

bool prospero_ajm_rw(AjmAcp *s, uint64_t off, void *buf, uint32_t len, bool wr);
bool prospero_ajm_buffer_rw(AjmAcp *s, const AjmBuffer *b, uint32_t pos,
                            void *data, uint32_t len, bool wr);

/* Codec dispatch (ajm_celt.c). Returns false only for a malformed job the
 * DSP could not have executed; codec-level errors go into the result. */
bool prospero_ajm_codec_job(AjmAcp *s, GHashTable *instances, const AjmJob *job);
void prospero_ajm_codec_free(gpointer instance);

char *prospero_ajm_state(AjmAcp *s);
char *prospero_ajm_state_global(void);

#endif
