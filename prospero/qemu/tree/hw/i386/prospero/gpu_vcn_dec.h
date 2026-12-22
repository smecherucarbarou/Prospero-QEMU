/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Between the VCN rings (gpu_vcn.c) and the decode jobs (gpu_vcn_dec.c). */
#ifndef PROSPERO_GPU_VCN_DEC_H
#define PROSPERO_GPU_VCN_DEC_H

/*
 * One GPU address space, copied from the registers when a job is submitted:
 * the driver may program the same VMID for another client afterwards.
 */
typedef struct VcnVm {
    uint64_t root, start, end;
    uint64_t va, pa, run;       /* last translation */
    bool on, write;
} VcnVm;

void vcn_vm_get(const uint32_t *r, unsigned vmid, VcnVm *vm);
/* These need no BQL. They log and return false on a bad address. */
bool vcn_rw(VcnVm *vm, uint64_t va, void *data, size_t len, bool write);
bool vcn_fence(VcnVm *vm, uint64_t addr, uint32_t seq);
void vcn_retired(const char *ring, uint32_t seq);

/*
 * Take one job of the decode ring; its fence is published when it is done,
 * after those of all earlier jobs.  Returns false if the fence is bad.
 */
bool vcn_dec_job(const uint32_t *r, const VcnVm *ring, uint64_t ib,
                 uint32_t ib_dwords, uint64_t fence, uint32_t seq);

#endif
