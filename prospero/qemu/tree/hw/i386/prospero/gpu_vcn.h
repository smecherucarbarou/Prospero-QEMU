/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_GPU_VCN_H
#define PROSPERO_GPU_VCN_H

/* Called after BAR5 dword 'idx' was stored in 'regs'. */
void prospero_vcn_write(uint32_t *regs, uint32_t idx);

/*
 * Let the current decode job finish and retire the waiting ones without a
 * picture.  At power on, drop them, and forget the streams too.
 */
void prospero_vcn_reset(bool power_on);

#endif
