/*
 * A recording of RE3's film decoder: the packets of its queue and all memory
 * that its dispatches use, for a replay outside of the console.
 *
 * PROSPERO_FILM_RECORD=DIR: a file DIR/go holding "N [SKIP]" starts it at the
 * next picture after SKIP of them, for N pictures; DIR/TIME.film gets it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_FILM_REC_H
#define PROSPERO_GPU_FILM_REC_H

#include "gpu_cp.h"
#include "gpu_surface.h"

typedef struct ProsperoFilmUse {
    uint64_t base, span;
    uint32_t image, written;    /* flags */
    uint32_t stride, size_word;
    uint32_t w, h, d, pitch, sw, type, format, slice, level;
} ProsperoFilmUse;

/* 0 off, 1 waiting for the picture, 2 writing */
extern int prospero_film_recording;
/* the queue of the packet that is being executed, while that is not 0 */
extern uint32_t prospero_film_queue;

/* The CP, before it executes a packet. `queue` tells the queues apart. */
void prospero_film_rec_packet(uint32_t queue, uint8_t vmid, uint32_t depth,
                              const uint32_t *w, uint32_t n);
/* A dispatch whose descriptors are known, before it runs. */
void prospero_film_rec_dispatch(ProsperoGpuCp *cp, uint8_t vmid,
                                const CpPipelineState *st,
                                const uint32_t dim[3], uint32_t queue,
                                const ProsperoFilmUse *use, uint32_t nuse,
                                const uint64_t *read, uint32_t nread);
/* FNV-1a of a program's first 256 dwords, 0: unmapped. */
uint64_t prospero_film_code_hash(ProsperoGpuCp *cp, uint8_t vmid,
                                 uint64_t pgm);
void prospero_film_rec_poll(void);

#endif
