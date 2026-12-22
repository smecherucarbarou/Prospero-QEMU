/*
 * Native SDMA queues of the Prospero GPU (gpu_sdma.c).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_SDMA_H
#define PROSPERO_GPU_SDMA_H

#include "hw/i386/prospero.h"

extern const VMStateDescription vmstate_prospero_gpu_sdma;
ProsperoGpuSdma *prospero_gpu_sdma_create(ProsperoGpuEngine *eng);
void prospero_gpu_sdma_reset(ProsperoGpuSdma *s);
/* A BAR5 register at byte offset `off` was written. */
void prospero_gpu_sdma_write(ProsperoGpuSdma *s, uint32_t off);
void prospero_gpu_sdma_doorbell(ProsperoGpuSdma *s, uint32_t off,
                                uint64_t value, unsigned size);

#endif
