/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_ACV_H
#define PROSPERO_ACV_H

#include <stdint.h>
#include <stdbool.h>

/* GC dword indices of the ACV ("audio compute") block, 07.00 kernel ACM. */
#define ACV_WAVE_DESC(w)     (0xc180u + (w))   /* per-wave descriptor */
#define ACV_WAVE_INIT0       0xc182u           /* c182..c189: launch init */
#define ACV_WAVE_INIT_N      8u
#define ACV_WAVE_CMD         0xc192u
#define ACV_INST_BASE(w)     (0xc193u + (w))   /* "ACV_INST0_BASE" */
#define ACV_INST_LIMIT(w)    (0xc195u + (w))   /* "ACV_INST0_LIMIT" */
#define ACV_IND_INDEX        0xc197u
#define ACV_IND_DATA         0xc198u
#define ACV_HOST_DMA_SRC_LO  0xc199u
#define ACV_HOST_DMA_SRC_HI  0xc19au
#define ACV_HOST_DMA_SIZE    0xc19bu
#define ACV_HOST_DMA_DST     0xc19cu
#define ACV_STATUS           0xc1a0u
#define ACV_WAVE_CNTL(w)     (0xcec0u + (w))
#define ACV_VMID             0xceedu

/* ACV_STATUS fields (names/positions from the kernel dump routine 805eaee3). */
#define ACV_ST_HOST_DMA_BUSY     (1u << 0)
#define ACV_ST_HOST_DMA_READY    (1u << 1)
#define ACV_ST_WAVE_CMD_PENDING  (1u << 6)
#define ACV_ST_HOST_XNACK_ERROR  (1u << 9)
#define ACV_ST_WAVE_BUSY_SHIFT   21
#define ACV_ST_WAVE_STATUS_SHIFT 23

#define ACV_WAVES       2u
#define ACV_LOCAL_BYTES 0x20000u  /* host DMA destination offset field 0x1ffe0 */

typedef struct ProsperoAcv ProsperoAcv;
extern const VMStateDescription vmstate_prospero_acv;

typedef struct ProsperoGpuEngine ProsperoGpuEngine;
ProsperoAcv *prospero_acv_create(uint32_t *regs, ProsperoGpuEngine *eng);
void prospero_acv_reset(ProsperoAcv *a);
bool prospero_acv_owns(uint32_t idx);
uint32_t prospero_acv_read(ProsperoAcv *a, uint32_t idx, uint32_t stored);
void prospero_acv_write(ProsperoAcv *a, uint32_t idx, uint32_t v);
char *prospero_acv_state(ProsperoAcv *a);
/* GPU BAR2 doorbell write; true if it belongs to the ACV. */
bool prospero_acv_doorbell(ProsperoAcv *a, uint32_t off, uint64_t v, unsigned size);

#endif
