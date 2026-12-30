/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_AJM_AT9_H
#define PROSPERO_AJM_AT9_H

#include "ajm_acp.h"

/* The ATRAC9 decoder of one AJM instance (codec 1), over libatrac9/. */
typedef struct AjmAt9 AjmAt9;

AjmAt9 *prospero_ajm_at9_new(void);
void prospero_ajm_at9_free(AjmAt9 *at9);
/* Runs one job; its sideband goes to rs.  False as prospero_ajm_codec_job. */
bool prospero_ajm_at9_job(AjmAcp *s, AjmAt9 *at9, const AjmJob *job,
                          const AjmBuffer *rs);

#endif
