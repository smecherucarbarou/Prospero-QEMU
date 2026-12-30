/*
 * One frame of a guest, written down draw by draw: a diagnostic.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PROSPERO_GPU_CAPTURE=DIR. When DIR/go appears (its text is the VMID; "1 new":
 * and the draws of that frame use no buffer copied for an earlier draw), the
 * next frame of that VMID goes to DIR/<n>.jsonl and DIR/<n>.bin, <n> being
 * the host's seconds. A frame lies between two draws that leave a 3840 wide
 * 10:10:10:2 target. scripts/gpu-frame/capture.py reads the files.
 */
#ifndef PROSPERO_GPU_CAPTURE_H
#define PROSPERO_GPU_CAPTURE_H

#include "gpu_surface.h"

/* The VMID whose frame is wanted or being written, or 0. */
extern int prospero_capture_vmid;
extern bool prospero_capture_new;

static inline bool prospero_capturing(uint8_t vmid)
{
    return unlikely(prospero_capture_vmid) && prospero_capture_vmid == vmid;
}

/* Once per submission: look for DIR/go. */
void prospero_capture_poll(void);
/*
 * Around a draw. The one before says whether the targets of the draws until
 * now are to be written down: then settle and call prospero_capture_pass().
 */
bool prospero_capture_draw_begin(const CpPipelineState *st, uint32_t count,
                                 bool indexed);
void prospero_capture_pass(ProsperoGpuCp *cp, uint8_t vmid);
void prospero_capture_draw_end(const CpPipelineState *st, const char *result);
/* A draw's arguments from memory, with no instances too. */
void prospero_capture_args(uint64_t va, const uint32_t *a, uint32_t n);
/* After a dispatch; true: settle and call prospero_capture_stored(). */
bool prospero_capture_dispatch(const CpPipelineState *st,
                               const uint32_t dim[3]);
void prospero_capture_stored(ProsperoGpuCp *cp, uint8_t vmid);
/* What a stage uses, from the backend. */
void prospero_capture_image(const ProsperoImage *img, uint32_t set,
                            bool stored);
void prospero_capture_buffer(ProsperoGpuCp *cp, uint8_t vmid, uint32_t set,
                             uint64_t base, uint64_t span, uint32_t stride,
                             bool written, bool draw);
/* The constants of a stage, or the indices of a draw. */
void prospero_capture_words(const char *name, uint32_t set,
                            const uint32_t *w, uint32_t n);

#endif
