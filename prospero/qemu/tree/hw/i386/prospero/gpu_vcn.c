/*
 * Prospero VCN 2.0 command rings.
 *
 * The 13.20 kernel (SceVcnProc) puts work on one decode ring and three
 * encode-format queues and polls a fence in memory; it uses no interrupt.
 * Closing a codec instance waits, without a time limit, for its CREATE and
 * DESTROY work.  This model consumes the rings and publishes the fences.
 *
 * No codec firmware runs.  Decode jobs go to gpu_vcn_dec.c, which decodes
 * HEVC on the host.  Encode jobs, and decode jobs it cannot do, are retired
 * with nothing written to their picture, bitstream or feedback buffers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qemu/rcu.h"
#include "gpu_vcn.h"
#include "gpu_vcn_dec.h"
#include "gpu_vm.h"

/* Dword indices in BAR5; segment 1 of the public vcn_2_0_0 map is 0x7e00. */
#define UVD_SOFT_RESET      0x8060u     /* bit 3: VCPU_SOFT_RESET */
#define UVD_STATUS          0x806fu     /* bit 1: VCPU_REPORT */
#define RBC_VMID            0x8063u     /* 6 in run 270, like 0x8061, 0x7ffc */
#define RBC_RPTR            0x8064u
#define RBC_WPTR            0x8065u
#define RBC_CNTL            0x8069u     /* bits 4:0: log2 of the ring bytes */
#define RBC_BASE_HI         0x8428u
#define RBC_BASE_LO         0x8429u

/*
 * VM contexts: CNTL + vmid, the others + 2 * vmid.  The driver maps its rings
 * and fences at 0x100000000 in the address space of its own VMID (0x8871c0).
 */
typedef struct VmHub {
    uint32_t cntl, base, start, end;
} VmHub;

static const VmHub mmhub = { 0x1a6c0u, 0x1a72bu, 0x1a74bu, 0x1a76bu };
static const VmHub gchub = { 0x2880u, 0x28ebu, 0x290bu, 0x292bu };

/* Decode ring: PACKET0 writes of one register, by internal offset. */
#define DEC_IB_SIZE         0x1e2u
#define DEC_CONTEXT_ID      0x1fdu
#define DEC_CMD             0x503u
#define DEC_DATA0           0x504u
#define DEC_DATA1           0x505u
#define DEC_ENGINE_CNTL     0x506u
#define DEC_NOP             0x53fu
#define DEC_IB_BAR_HI       0x5a6u
#define DEC_IB_BAR_LO       0x5a7u
#define DEC_UNKNOWN_1BF     0x1bfu      /* written as 0 after each fence */
#define DEC_CMD_KERNEL      BIT(31)

/* Encode-format packets, as the 13.20 kernel builds them (0x5e3010). */
#define ENC_END             0x10000001u
#define ENC_IB              0x10000002u
#define ENC_FENCE           0x10000003u
#define ENC_TRAP            0x10000004u
#define ENC_IB_ALT          0x10000005u
#define ENC_CONTEXT         0x1000000au

typedef struct VcnQueue {
    uint32_t rptr, wptr, base, size;    /* base is lo, base + 1 is hi */
} VcnQueue;

static const VcnQueue vcn_queue[] = {
    { 0x7fdbu, 0x7fdcu, 0x7fddu, 0x7fdfu },
    { 0x83e4u, 0x83e5u, 0x83e1u, 0x83e3u },
    { 0x83e9u, 0x83eau, 0x83e6u, 0x83e8u },
};

static bool vcn_stop(const char *why, uint64_t value)
{
    qemu_log_mask(LOG_UNIMP, "prospero-vcn: stopped: %s (0x%" PRIx64 ")\n",
                  why, value);
    return false;
}

static uint64_t vcn_pair(const uint32_t *r, uint32_t lo)
{
    return r[lo] | (uint64_t)r[lo + 1] << 32;
}

void vcn_vm_get(const uint32_t *r, unsigned vmid, VcnVm *vm)
{
    const VmHub *hub;

    vmid &= 15;
    hub = r[mmhub.cntl + vmid] & 1 ? &mmhub : &gchub;
    *vm = (VcnVm) {
        .root = vcn_pair(r, hub->base + 2 * vmid),
        .start = vcn_pair(r, hub->start + 2 * vmid),
        .end = vcn_pair(r, hub->end + 2 * vmid),
        .on = (r[hub->cntl + vmid] & 0x7f) == 7,
    };
}

/* Physical address of 'va', and how many bytes from there are contiguous. */
static bool vcn_translate(const VcnVm *vm, uint64_t va, bool write,
                          uint64_t *pa, uint64_t *run)
{
    uint64_t leaf;

    if (!vm->on || vm->start > vm->end || vm->end >= (1ULL << 36) ||
        (va >> 12) < vm->start || (va >> 12) > vm->end ||
        !prospero_gpuvm_system_lookup_leaf(vm->root, va, write, pa, &leaf)) {
        return false;
    }
    *run = MIN(leaf - (va & (leaf - 1)), ((vm->end + 1) << 12) - va);
    return true;
}

/* RAM only, so that a bad ring can never reach a device register. */
bool vcn_rw(VcnVm *vm, uint64_t va, void *data, size_t len, bool write)
{
    uint8_t *p = data;

    while (len) {
        hwaddr xlat, rem;
        uint64_t pa, n;
        MemoryRegion *mr;

        if (vm->run && vm->write == write && va >= vm->va &&
            va - vm->va < vm->run) {
            pa = vm->pa + (va - vm->va);
            n = vm->run - (va - vm->va);
        } else if (vcn_translate(vm, va, write, &pa, &n)) {
            vm->va = va;
            vm->pa = pa;
            vm->run = n;
            vm->write = write;
        } else {
            return vcn_stop("address not mapped for the VCN VMID", va);
        }
        n = MIN(n, len);
        rem = n;
        RCU_READ_LOCK_GUARD();
        mr = address_space_translate(&address_space_memory, pa, &xlat, &rem,
                                     write, MEMTXATTRS_UNSPECIFIED);
        if (!rem || !memory_region_is_ram(mr) ||
            (write && memory_region_is_rom(mr)) ||
            address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                             p, rem, write) != MEMTX_OK) {
            return vcn_stop("address is not RAM", pa);
        }
        va += rem;
        p += rem;
        len -= rem;
    }
    return true;
}

/*
 * A completion record is a 16-byte header, whose first dword is the last
 * finished sequence number, and 32 entries of 16 bytes.  The driver reads an
 * entry's first dword as the time the job took.
 */
bool vcn_fence(VcnVm *vm, uint64_t addr, uint32_t seq)
{
    uint32_t entry[4] = { 0 }, le = cpu_to_le32(seq);

    if (addr & 15) {
        return vcn_stop("unaligned fence", addr);
    }
    if (!vcn_rw(vm, addr + 16 + (seq & 31) * 16, entry, sizeof(entry), true)) {
        return false;
    }
    smp_wmb();
    return vcn_rw(vm, addr, &le, sizeof(le), true);
}

void vcn_retired(const char *ring, uint32_t seq)
{
    static unsigned count;
    unsigned n = qatomic_fetch_inc(&count);     /* from two threads */

    if (n < 32 || !(n & 255)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: %s job %u retired; "
                      "no picture or bitstream was produced\n", ring, seq);
    }
}

static void vcn_decode_ring(uint32_t *r)
{
    unsigned log = r[RBC_CNTL] & 31;
    uint64_t base = (uint64_t)r[RBC_BASE_HI] << 32 | r[RBC_BASE_LO];
    uint32_t dwords, rp = r[RBC_RPTR], wp = r[RBC_WPTR];
    uint32_t data0 = 0, data1 = 0, context = 0, ib_lo = 0, ib_hi = 0;
    uint32_t ib_dwords = 0;
    VcnVm vm;

    vcn_vm_get(r, r[RBC_VMID], &vm);
    if (log < 8 || log > 20) {
        vcn_stop("decode ring size", log);
        return;
    }
    dwords = 1u << (log - 2);
    if (rp >= dwords || wp >= dwords || ((rp | wp) & 1)) {
        vcn_stop("decode ring pointers", (uint64_t)rp << 32 | wp);
        return;
    }
    while (rp != wp) {
        uint32_t p[2];

        if (!vcn_rw(&vm, base + rp * 4, p, sizeof(p), false)) {
            return;
        }
        p[0] = le32_to_cpu(p[0]);
        p[1] = le32_to_cpu(p[1]);
        switch (p[0]) {
        case DEC_NOP:
        case DEC_ENGINE_CNTL:
        case DEC_UNKNOWN_1BF:
            break;
        case DEC_IB_BAR_LO:
            ib_lo = p[1];
            break;
        case DEC_IB_BAR_HI:
            ib_hi = p[1];
            break;
        case DEC_IB_SIZE:
            ib_dwords = p[1];
            break;
        case DEC_CONTEXT_ID:
            context = p[1];
            break;
        case DEC_DATA0:
            data0 = p[1];
            break;
        case DEC_DATA1:
            data1 = p[1];
            break;
        case DEC_CMD:
            if (p[1] != DEC_CMD_KERNEL) {
                vcn_stop("decode ring command", p[1]);
                return;
            }
            if (!vcn_dec_job(r, &vm, ib_lo | (uint64_t)ib_hi << 32, ib_dwords,
                             data0 | (uint64_t)data1 << 32, context)) {
                return;
            }
            ib_dwords = 0;
            break;
        default:
            vcn_stop("decode ring packet", p[0]);
            return;
        }
        rp = (rp + 2) & (dwords - 1);
        r[RBC_RPTR] = rp;
    }
}

static void vcn_encode_queue(uint32_t *r, unsigned i)
{
    const VcnQueue *q = &vcn_queue[i];
    uint64_t base = vcn_pair(r, q->base);
    uint32_t dwords = r[q->size], rp = r[q->rptr], wp = r[q->wptr];
    VcnVm vm;

    vcn_vm_get(r, r[RBC_VMID], &vm);
    /* The driver submits one 16-dword slot at a time. */
    if (!dwords || dwords > 0x4000 || (dwords & 15) || rp >= dwords ||
        wp >= dwords || ((rp | wp) & 15)) {
        vcn_stop("encode queue pointers", (uint64_t)rp << 32 | wp);
        return;
    }
    while (rp != wp) {
        uint32_t p[16];
        unsigned at = 0;

        if (!vcn_rw(&vm, base + rp * 4, p, sizeof(p), false)) {
            return;
        }
        for (unsigned k = 0; k < ARRAY_SIZE(p); k++) {
            p[k] = le32_to_cpu(p[k]);
        }
        while (at < 16 && p[at] != ENC_END) {
            if (p[at] == ENC_CONTEXT) {
                at += 2;
            } else if (p[at] == ENC_IB || p[at] == ENC_IB_ALT) {
                at += 4;
            } else if (p[at] == ENC_FENCE && at + 4 <= 16) {
                if (!vcn_fence(&vm, p[at + 1] | (uint64_t)p[at + 2] << 32,
                               p[at + 3])) {
                    return;
                }
                vcn_retired("encode", p[at + 3]);
                at += 4;
            } else if (p[at] == ENC_TRAP) {
                at++;           /* the 13.20 driver polls the fence */
            } else {
                vcn_stop("encode queue packet", p[at]);
                return;
            }
        }
        rp += 16;
        rp = rp == dwords ? 0 : rp;
        r[q->rptr] = rp;
    }
}

void prospero_vcn_write(uint32_t *regs, uint32_t idx)
{
    if (idx == UVD_SOFT_RESET && (regs[idx] & BIT(3))) {
        prospero_vcn_reset(false);      /* the VCPU is held in reset */
    }
    if (!(regs[UVD_STATUS] & BIT(1))) {
        return;     /* also covers the pointer clears of the boot sequence */
    }
    if (idx == RBC_WPTR) {
        vcn_decode_ring(regs);
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(vcn_queue); i++) {
        if (idx == vcn_queue[i].wptr) {
            vcn_encode_queue(regs, i);
        }
    }
}
