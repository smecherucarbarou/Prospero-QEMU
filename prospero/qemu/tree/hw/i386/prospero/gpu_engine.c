/*
 * Bounded, opt-in Navi10 SDMA0 GFX and independent IH ring0 subset.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Public contracts: Linux v6.12 sdma_v5_0.c, navi10_sdma_pkt_open.h,
 * gc_10_1_0_{offset,sh_mask}.h (GC segment 0 = 0x2000 dwords),
 * gfxhub_v2_0.c / amdgpu_vm.h (VMID0 depth-zero GART), navi10_ih.c /
 * amdgpu_ih.c / osssys_5_0_0_* (OSSSYS segment 0 = 0x10a0 dwords).
 * SDMA's applicability to native command submission remains unverified;
 * it requires synthetic-engines=on. Independent IH transport also supports
 * the recovered original 7.00 mirrored GPUVM0 context and ring0 layout.
 *
 * No shaders, microcode execution, graphics CP, nested IBs, tiling, protected
 * memory or nonzero VMIDs. SDMA's GART remains depth-zero; IH's native
 * multilevel subset is in gpu_vm.h. Unsupported packets,
 * flags and DMA failures STOP at that packet: no RPTR advance, fence or
 * interrupt is manufactured. No translations are cached, so a supported
 * invalidation really has nothing to flush. Transfers are limited to
 * 64 KiB per packet, rings to 1 MiB, and 4096 packets per submission.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/lockable.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"
#include "dma.h"
#include "gpu_vm.h"
#include "gpu_sdma.h"
#include "gpu_cp.h"

#define SREG(x) (0x2000 + (x))
#define IREG(x) (0x10a0 + (x))
#define RB_CNTL SREG(0x80)
#define RB_BASE SREG(0x81)
#define RB_RPTR SREG(0x83)
#define RB_WPTR SREG(0x85)
#define RB_RPTR_HI_ADDR SREG(0x88)
#define RB_RPTR_LO_ADDR SREG(0x89)
#define DOORBELL SREG(0x92)
#define DOORBELL_OFFSET SREG(0xab)
#define VM_CNTL 0x3620
#define VM_BASE 0x368b
#define VM_START 0x36ab
#define VM_END 0x36cb
#define IH_CNTL IREG(0x80)
#define IH_BASE IREG(0x81)
#define IH_RPTR IREG(0x83)
#define IH_WPTR IREG(0x84)
#define IH_WB_HI IREG(0x85)
#define IH_WB_LO IREG(0x86)
#define MAX_TRANSFER 65536
#define MAX_ADDRESS 0x0000ffffffffffffULL
#define MAX_IB_BYTES (256 * 1024)
#define IH_WPTR_OFFSET 0x0003fffc

/* Original 7.00 GC/MMHUB VMID0 registers. MC_SPACE=4 support is bounded
 * to the mirrored depth-three, block-size-zero context observed natively.
 * The legacy opt-in SDMA/GART subset above uses a different register map. */
#define IH_GC_VM_CNTL (0xa200 / 4)
#define IH_GC_VM_BASE (0xa3ac / 4)
#define IH_GC_VM_START (0xa42c / 4)
#define IH_GC_VM_END (0xa4ac / 4)
#define IH_MM_VM_CNTL (0x69b00 / 4)
#define IH_MM_VM_BASE (0x69cac / 4)
#define IH_MM_VM_START (0x69d2c / 4)
#define IH_MM_VM_END (0x69dac / 4)

static uint64_t pair(ProsperoGpuEngine *e, uint32_t lo)
{
    return e->r[lo] | (uint64_t)e->r[lo + 1] << 32;
}

static bool report_error(ProsperoGpuEngine *e, const char *why)
{
    if (strcmp(e->blocker, why)) {
        qemu_log_mask(LOG_UNIMP, "prospero-gpu-engine: stopped: %s\n", why);
    }
    g_strlcpy(e->blocker, why, sizeof(e->blocker));
    return false;
}

static bool fail(ProsperoGpuEngine *e, const char *why)
{
    e->poll_active = false;
    if (e->poll_timer) {
        timer_del(e->poll_timer);
    }
    return report_error(e, why);
}

/* RAM-only DMA avoids interpreting GPU command data as MMIO, including
 * recursive accesses to our own ring registers. Respect PCI bus mastering
 * and the platform IOMMU rather than using cpu_physical_memory_write. */
static bool bus_ok(ProsperoGpuEngine *e, uint64_t addr, uint64_t len, bool wr)
{
    return prospero_dma_ram_ok(e->gpu, addr, len, wr, MAX_ADDRESS);
}

static bool bus_rw(ProsperoGpuEngine *e, uint64_t addr, void *data,
                    unsigned len, bool wr)
{
    return bus_ok(e, addr, len, wr) &&
        (wr ? pci_dma_write(e->gpu, addr, data, len) :
              pci_dma_read(e->gpu, addr, data, len)) == MEMTX_OK;
}

static bool translate(ProsperoGpuEngine *e, uint64_t a, bool wr, uint64_t *bus)
{
    uint64_t start = pair(e, VM_START), end = pair(e, VM_END), pte;

    if (!(e->r[VM_CNTL] & 1)) {
        *bus = a;                 /* physical-address synthetic ring */
        return true;
    }
    if ((e->r[VM_CNTL] & 0x7e) || start > end || end > (MAX_ADDRESS >> 12) ||
        (a >> 12) < start || (a >> 12) > end ||
        pair(e, VM_BASE) > MAX_ADDRESS || (pair(e, VM_BASE) & 0xfff)) {
        return fail(e, "unsupported VM depth/block size or GART range/base");
    }
    uint64_t pte_addr = pair(e, VM_BASE) + ((a >> 12) - start) * 8;
    if (!bus_rw(e, pte_addr, &pte, 8, false)) {
        return fail(e, "GART PTE DMA fault");
    }
    pte = le64_to_cpu(pte);
    /* Only valid, system-memory, 4 KiB PTEs with the requested permission.
     * Fragment/PRT/TMZ/large-page entries are deliberately unsupported. */
    uint64_t allowed = 0x0000fffffffff000ULL | 0x77; /* TMZ bit 3 forbidden */
    uint64_t need = 3 | (wr ? BIT(6) : BIT(5));
    if ((pte & need) != need || (pte & ~allowed)) {
        return fail(e, "invalid, protected or unsupported GART PTE");
    }
    *bus = (pte & 0x0000fffffffff000ULL) | (a & 0xfff);
    return true;
}

static bool mem_check(ProsperoGpuEngine *e, uint64_t a, unsigned len, bool wr)
{
    if (!len || a > MAX_ADDRESS || len - 1 > MAX_ADDRESS - a) {
        return fail(e, "GPU address overflow");
    }
    while (len) {
        uint64_t bus;
        unsigned n = MIN(len, 4096 - (a & 4095));
        if (!translate(e, a, wr, &bus) || !bus_ok(e, bus, n, wr)) {
            return fail(e, "GPU translation/permission/RAM DMA fault");
        }
        a += n;
        len -= n;
    }
    return true;
}

static bool mem_rw(ProsperoGpuEngine *e, uint64_t a, void *buf,
                    unsigned len, bool wr)
{
    /* perf-max: unchanged semantics; mem_check still precedes any copy.
     * Retranslation is kept since translate may have side effects/state. */
    if (!mem_check(e, a, len, wr)) {
        return false;
    }
    while (len) {
        uint64_t bus;
        unsigned n = MIN(len, 4096 - (a & 4095));
        if (!translate(e, a, wr, &bus) || !bus_rw(e, bus, buf, n, wr)) {
            return fail(e, "GPU DMA transaction failed");
        }
        a += n;
        buf = (uint8_t *)buf + n;
        len -= n;
    }
    return true;
}

static bool ih_translate(ProsperoGpuEngine *e, uint64_t address, uint64_t *bus)
{
    if (((e->r[IH_CNTL] >> 28) & 7) == 1) {
        *bus = address;
        return true;
    }
    uint64_t root = pair(e, IH_MM_VM_BASE);
    uint64_t start = pair(e, IH_MM_VM_START), end = pair(e, IH_MM_VM_END);

    if ((e->r[IH_MM_VM_CNTL] & 0x7f) != 7 ||
        (e->r[IH_GC_VM_CNTL] & 0x7f) != 7 ||
        root != pair(e, IH_GC_VM_BASE) ||
        start != pair(e, IH_GC_VM_START) || end != pair(e, IH_GC_VM_END) ||
        start > end || end >= (1ULL << 36) ||
        (address >> 12) < start || (address >> 12) > end ||
        !prospero_gpuvm_system_lookup(root, address, true, bus)) {
        return report_error(e, "IH GPUVM context, table or write-permission fault");
    }
    return true;
}

static bool ih_phys_ram_ok(ProsperoGpuEngine *e, uint64_t pa, unsigned len)
{
    hwaddr translated, rem = len;
    MemoryRegion *mr;

    if (e->gpu && !(pci_get_word(e->gpu->config + PCI_COMMAND) & PCI_COMMAND_MASTER)) {
        return false;
    }
    if (pa > MAX_ADDRESS || len - 1 > MAX_ADDRESS - pa) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &translated,
                                 &rem, true, MEMTXATTRS_UNSPECIFIED);
    return rem >= len && memory_region_is_ram(mr) && !memory_region_is_rom(mr);
}

static bool ih_check(ProsperoGpuEngine *e, uint64_t address, unsigned len)
{
    bool gpuvm = (((e->r[IH_CNTL] >> 28) & 7) != 1);

    if (!len || address > MAX_ADDRESS || len - 1 > MAX_ADDRESS - address) {
        return report_error(e, "IH address overflow");
    }
    while (len) {
        uint64_t bus;
        unsigned n = MIN(len, 4096 - (address & 4095));
        if (!ih_translate(e, address, &bus)) {
            return false;
        }
        bool ok = gpuvm ? ih_phys_ram_ok(e, bus, n) : bus_ok(e, bus, n, true);
        if (!ok) {
            return report_error(e, "IH downstream PCI/IOMMU RAM write fault");
        }
        address += n;
        len -= n;
    }
    return true;
}

static bool ih_write(ProsperoGpuEngine *e, uint64_t address,
                      const void *buffer, unsigned len)
{
    bool gpuvm = (((e->r[IH_CNTL] >> 28) & 7) != 1);

    while (len) {
        uint64_t bus;
        unsigned n = MIN(len, 4096 - (address & 4095));
        if (!ih_translate(e, address, &bus)) {
            return report_error(e, "IH translated DMA write failed");
        }
        if (gpuvm) {
            if (!ih_phys_ram_ok(e, bus, n) ||
                address_space_write(&address_space_memory, bus,
                                    MEMTXATTRS_UNSPECIFIED, buffer, n) != MEMTX_OK) {
                return report_error(e, "IH translated DMA write failed");
            }
        } else {
            if (!bus_ok(e, bus, n, true) ||
                pci_dma_write(e->gpu, bus, buffer, n) != MEMTX_OK) {
                return report_error(e, "IH translated DMA write failed");
            }
        }
        address += n;
        buffer = (const uint8_t *)buffer + n;
        len -= n;
    }
    return true;
}

static bool ih_push_locked(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                           uint8_t ring_id, uint8_t vmid, uint32_t context,
                           bool *msi)
{
    uint32_t ctl = e->r[IH_CNTL], log = (ctl >> 1) & 31;
    uint32_t wp = e->r[IH_WPTR] & IH_WPTR_OFFSET;
    uint32_t rp = e->r[IH_RPTR], size, next;
    uint32_t w0 = (uint32_t)client | ((uint32_t)source << 8) |
                  ((uint32_t)ring_id << 16) | (((uint32_t)(vmid & 0xfu)) << 24);
    uint32_t iv[8] = { cpu_to_le32(w0), 0, 0, 0,
                       cpu_to_le32(context), 0, 0, 0 };
    uint64_t encoded_base = pair(e, IH_BASE), base = encoded_base << 8;
    uint64_t wb = (uint64_t)e->r[IH_WB_HI] << 32 | e->r[IH_WB_LO];

    uint32_t space = (ctl >> 28) & 7;
    if (!(ctl & 1) || (space != 1 && space != 4) ||
        (ctl & ((3u << 18) | (15u << 24))) || log < 4 || log > 16 ||
        encoded_base > (MAX_ADDRESS >> 8)) {
        return report_error(e, "IH disabled or unsupported configuration");
    }
    size = 4u << log;
    next = (wp + 32) & (size - 1);
    if (next == rp) {
        if ((ctl & BIT(16)) && !(ctl & BIT(31))) {
            e->r[IH_WPTR] |= 1;    /* documented RB_OVERFLOW bit, not bit 31 */
            uint32_t status = cpu_to_le32(e->r[IH_WPTR]);
            if ((ctl & BIT(8)) &&
                (!ih_check(e, wb, 4) || !ih_write(e, wb, &status, 4))) {
                return report_error(e, "IH overflow-status writeback DMA fault");
            }
        }
        return report_error(e, "IH full (no vector or completion published)");
    }
    if ((wp | rp) & 31 || wp >= size || rp >= size) {
        return report_error(e, "IH invalid ring pointers");
    }
    if (!ih_check(e, base + wp, sizeof(iv)) ||
        ((ctl & BIT(8)) && !ih_check(e, wb, 4))) {
        return false;
    }
    if (ctl & BIT(7)) {
        /* Public IH_COOKIE1/2: 48-bit timestamp with source field left 0.
         * Use the existing virtual SoC clock's 100 MHz rate. This rate is
         * an approximation; native source polarity is not established.
         * Neither is a measured native GPU oscillator. Native
         * 7.00 DCE uses RDTSC in its worker, not these IV timestamp fields. */
        uint64_t timestamp = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10;
        iv[1] = cpu_to_le32(timestamp);
        iv[2] = cpu_to_le32((timestamp >> 32) & 0xffff);
    }
    if (!ih_write(e, base + wp, iv, sizeof(iv))) {
        return report_error(e, "IH vector DMA failed");
    }
    uint32_t wb_value = cpu_to_le32(next);
    if ((ctl & BIT(8)) && !ih_write(e, wb, &wb_value, 4)) {
        return report_error(e, "IH writeback DMA failed");
    }
    e->r[IH_WPTR] = next | (e->r[IH_WPTR] & 1);
    if ((ctl & BIT(17)) && msi_enabled(e->gpu)) {
        *msi = true;
        e->interrupts++;
    }
    return true;
}

/*
 * Any thread may post a vector: `ih_lock` covers the ring. The interrupt is
 * sent after it is released, because an MSI may need the BQL (not on WHPX).
 */
bool prospero_gpu_ih_push_ex(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                             uint8_t ring_id, uint8_t vmid, uint32_t context)
{
    bool msi = false, ok;

    ok = prospero_gpu_ih_post(e, client, source, ring_id, vmid, context, &msi);
    if (msi) {
        prospero_gpu_ih_notify(e);
    }
    return ok;
}

/* In two steps, for a caller that has a lock of its own around the first. */
bool prospero_gpu_ih_post(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                          uint8_t ring_id, uint8_t vmid, uint32_t context,
                          bool *msi)
{
    QEMU_LOCK_GUARD(&e->ih_lock);

    return ih_push_locked(e, client, source, ring_id, vmid, context, msi);
}

void prospero_gpu_ih_notify(ProsperoGpuEngine *e)
{
    msi_notify(e->gpu, 0);
}

bool prospero_gpu_ih_push(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                          uint32_t context)
{
    return prospero_gpu_ih_push_ex(e, client, source, 0, 0, context);
}

/*
 * perf-max: read 'bytes' (multiple of 4) contiguous ring bytes with one
 * mem_rw per wrap-free chunk instead of one per dword.  Reads have no side
 * effects, so a fault anywhere still yields the same failure.  Data is left
 * in guest (little-endian) byte order.
 */
static bool ring_fetch_raw(ProsperoGpuEngine *e, uint64_t base, uint64_t rp,
                           uint32_t size, uint8_t *dst, unsigned bytes)
{
    unsigned done = 0;

    while (done < bytes) {
        uint64_t off = size ? ((rp + done) & (size - 1)) : rp + done;
        unsigned n = bytes - done;

        if (size && n > size - off) {
            n = size - off;
        }
        if (base > MAX_ADDRESS || off > MAX_ADDRESS - base ||
            !mem_rw(e, base + off, dst + done, n, false)) {
            fail(e, "command fetch address/DMA fault");
            return false;
        }
        done += n;
    }
    return true;
}

static bool ring_fetch(ProsperoGpuEngine *e, uint64_t base, uint64_t rp,
                        uint32_t size, uint32_t *data, unsigned words)
{
    /* perf-max: bulk fetch (split only at the ring wrap) */
    if (!ring_fetch_raw(e, base, rp, size, (uint8_t *)data, words * 4)) {
        return false;
    }
    for (unsigned i = 0; i < words; i++) {
        data[i] = le32_to_cpu(data[i]);
    }
    return true;
}

static bool retire(ProsperoGpuEngine *e, uint64_t rp, uint32_t ctl)
{
    e->r[RB_RPTR] = rp;
    e->r[RB_RPTR + 1] = rp >> 32;
    if (ctl & BIT(12)) {
        uint64_t wb = (uint64_t)e->r[RB_RPTR_HI_ADDR] << 32 |
                      e->r[RB_RPTR_LO_ADDR];
        uint64_t value = cpu_to_le64(rp);
        if (!mem_rw(e, wb, &value, 8, true)) {
            return fail(e, "SDMA RPTR writeback DMA fault");
        }
    }
    return true;
}

static void run(void *opaque)
{
    ProsperoGpuEngine *e = opaque;
    uint32_t ctl = e->r[RB_CNTL], log = (ctl >> 1) & 31;
    uint64_t rp = pair(e, RB_RPTR), wp = pair(e, RB_WPTR);
    uint64_t encoded_base = pair(e, RB_BASE), base = encoded_base << 8;
    uint32_t size, p[7];
    uint8_t buf[MAX_TRANSFER];
    int64_t retry_at = 0;

    /* A doorbell can re-enter before the pending poll timer fires. */
    if (e->poll_active && timer_pending(e->poll_timer)) {
        retry_at = timer_expire_time_ns(e->poll_timer);
    }
    timer_del(e->poll_timer);
    if (!e->enabled || !(ctl & 1) || (e->r[SREG(0x2a)] & 1)) {
        return;
    }
    if (log < 4 || log > 18 || (ctl & (BIT(9) | BIT(13) | (15u << 24))) ||
        encoded_base > (MAX_ADDRESS >> 8)) {
        fail(e, "unsupported SDMA ring size, endian mode or VMID");
        return;
    }
    size = 4u << log;
    if ((rp | wp) & 3 || wp < rp || wp - rp > size) {
        fail(e, "invalid SDMA producer/consumer pointers");
        return;
    }
    if (e->ib_active && (e->ib_parent != rp || e->ib_ring != base || wp - rp < 24 ||
        e->ib_pos > e->ib_bytes || e->ib_bytes > MAX_IB_BYTES ||
        ((e->ib_pos | e->ib_bytes) & 3))) {
        fail(e, "active IB parent ring changed");
        return;
    }
    if (ctl & BIT(12)) {
        uint64_t wb = (uint64_t)e->r[RB_RPTR_HI_ADDR] << 32 |
                      e->r[RB_RPTR_LO_ADDR];
        if ((wb & 3) || !mem_check(e, wb, 8, true)) {
            fail(e, "SDMA RPTR writeback address/DMA fault");
            return;
        }
    }
    e->blocker[0] = 0;
    for (unsigned budget = 0; rp < wp && budget < 4096; budget++) {
        if (e->ib_active && e->ib_pos == e->ib_bytes) {
            e->ib_active = false;
            rp += 24;
            e->packets++;
            if (!retire(e, rp, ctl)) {
                return;
            }
            continue;
        }
        uint64_t stream = e->ib_active ? e->ib_base : base;
        uint64_t pos = e->ib_active ? e->ib_pos : rp;
        uint64_t avail = e->ib_active ? e->ib_bytes - e->ib_pos : wp - rp;
        uint32_t wrap = e->ib_active ? 0 : size;
        uint32_t words = 1, bytes = 0, op;
        if (!ring_fetch(e, stream, pos, wrap, p, 1)) {
            return;
        }
        op = p[0] & 255;
        if (op == 0) {
            if (p[0] & 0xc000ffffu) {
                fail(e, "unsupported SDMA NOP flags"); return;
            }
            words = 1 + (p[0] >> 16);
        } else if (op == 1 && p[0] == 1) {
            words = 7;            /* COPY LINEAR */
        } else if (op == 2 && p[0] == 2) {
            words = 4;            /* WRITE LINEAR header */
        } else if (op == 5 && !(p[0] & ~0x70005u)) {
            words = 4;            /* FENCE, cache policy only */
        } else if (op == 6 && p[0] == 6) {
            words = 2;            /* TRAP */
        } else if (op == 11 && p[0] == 11) {
            words = 5;            /* default dword CONSTANT_FILL */
        } else if (op == 4 && p[0] == 4 && !e->ib_active) {
            words = 6;            /* one-level INDIRECT, VMID0 / no CSA */
        } else if (p[0] == 0xb0000008u) {
            words = 6;            /* POLL_REGMEM, memory equality */
        } else {
            fail(e, "unsupported SDMA opcode/subopcode/flags"); return;
        }
        if ((uint64_t)words * 4 > avail) {
            fail(e, "incomplete SDMA packet"); return;
        }
        if (op && !ring_fetch(e, stream, pos, wrap, p, words)) {
            return;
        }
        if (op == 1) {
            uint64_t src = p[3] | (uint64_t)p[4] << 32;
            uint64_t dst = p[5] | (uint64_t)p[6] << 32;
            bytes = (p[1] & 0x3fffff) + 1;
            if (p[2] || (p[1] & ~0x3fffff) || bytes > MAX_TRANSFER) {
                fail(e, "unsupported SDMA COPY flags or length"); return;
            }
            if (!mem_check(e, dst, bytes, true) ||
                !mem_rw(e, src, buf, bytes, false) ||
                !mem_rw(e, dst, buf, bytes, true)) {
                return;
            }
        } else if (op == 2) {
            uint64_t dst = p[1] | (uint64_t)p[2] << 32;
            bytes = ((p[3] & 0xfffff) + 1) * 4;
            if ((dst & 3) || (p[3] & ~0xfffff) || bytes > MAX_TRANSFER ||
                bytes + 16 > avail) {
                fail(e, "invalid/incomplete SDMA WRITE"); return;
            }
            /* perf-max: bulk payload fetch straight into buf (LE bytes) */
            if (!ring_fetch_raw(e, stream, pos + 16, wrap, buf, bytes)) {
                return;
            }
            if (!mem_rw(e, dst, buf, bytes, true)) {
                return;
            }
            words += bytes / 4;
        } else if (op == 5) {
            uint64_t dst = p[1] | (uint64_t)p[2] << 32;
            stl_le_p(buf, p[3]);
            if ((dst & 3) || !mem_rw(e, dst, buf, 4, true)) {
                fail(e, "SDMA fence address/DMA fault"); return;
            }
        } else if (op == 6) {
            if (p[1] & 0xf0000000) {
                fail(e, "unsupported SDMA TRAP context flags"); return;
            }
            if ((e->r[SREG(0x1c)] & 1) &&
                !prospero_gpu_ih_push(e, 8, 224, p[1])) {
                return;
            }
        } else if (op == 11) {
            uint64_t dst = p[1] | (uint64_t)p[2] << 32;
            bytes = (p[4] & 0x3fffff) + 1;
            if ((dst & 3) || (bytes & 3) || bytes > MAX_TRANSFER ||
                (p[4] & ~0x3fffff)) {
                fail(e, "unsupported SDMA FILL alignment/length/flags"); return;
            }
            for (unsigned i = 0; i < bytes; i += 4) {
                stl_le_p(buf + i, p[3]);
            }
            if (!mem_rw(e, dst, buf, bytes, true)) {
                return;
            }
        } else if (op == 4) {
            uint64_t ib = p[1] | (uint64_t)p[2] << 32;
            if (e->r[SREG(0x8a)] != 1 || (ib & 31) || ((rp + 24) & 31) || !p[3] ||
                p[3] > MAX_IB_BYTES / 4 || p[4] || p[5]) {
                fail(e, "unsupported SDMA IB address/size/CSA/alignment"); return;
            }
            if (!mem_check(e, ib, p[3] * 4, false)) {
                return;
            }
            e->ib_base = ib;
            e->ib_bytes = p[3] * 4;
            e->ib_pos = 0;
            e->ib_parent = rp;
            e->ib_ring = base;
            e->ib_active = true;
            continue;
        } else if (op == 8) {
            uint64_t addr = p[1] | (uint64_t)p[2] << 32;
            uint32_t got;
            if ((addr & 3) || p[4] != 0xffffffffu || (p[5] & 0xf0000000u)) {
                fail(e, "unsupported SDMA POLL alignment/mask/flags"); return;
            }
            if (!mem_rw(e, addr, &got, 4, false)) {
                return;
            }
            if (le32_to_cpu(got) != p[3]) {
                int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

                if (!e->poll_active) {
                    e->poll_left = (p[5] >> 16) & 0xfff;
                    e->poll_active = true;
                } else if (now < retry_at) {
                    /* Accept an early match, but keep the original deadline
                     * and retry budget on a mismatch, even on the last wait. */
                    timer_mod(e->poll_timer, retry_at);
                    return;
                }
                if (!e->poll_left) {
                    e->poll_active = false;
                    fail(e, "SDMA memory poll retry limit reached"); return;
                }
                e->poll_left--;
                /* Clock-unit approximation: one interval unit = 1 us.
                 * No guest/host spinning; bounded retries on virtual time. */
                timer_mod(e->poll_timer, now +
                          (int64_t)MAX(1, p[5] & 0xffff) * 1000);
                return;
            }
        }
        e->poll_active = false;
        e->packets++;
        e->bytes += bytes;
        if (e->ib_active) {
            e->ib_pos += words * 4;
        } else {
            rp += words * 4;
            if (!retire(e, rp, ctl)) {
                return;
            }
        }
    }
    if (rp < wp) {
        fail(e, "SDMA submission exceeds execution budget");
    }
}

/* The guest has read the interrupt ring up to here. Any thread, no BQL. */
void prospero_gpu_ih_rptr_write(ProsperoGpuEngine *e, uint32_t v)
{
    QEMU_LOCK_GUARD(&e->ih_lock);

    e->r[IH_RPTR] = v;
}

void prospero_gpu_engine_write(ProsperoGpuEngine *e, uint32_t off, uint32_t old)
{
    uint32_t idx = off / 4;
    /* Public IH init writes both pointers while disabled. While enabled,
     * WPTR is hardware-owned. The driver asserts then deasserts CLEAR. */
    if (idx == IH_WPTR || idx == IH_CNTL) {
        QEMU_LOCK_GUARD(&e->ih_lock);

        if (idx == IH_WPTR && (e->r[IH_CNTL] & 1)) {
            e->r[idx] = old;
        }
        if (idx == IH_CNTL && (e->r[idx] & BIT(31))) {
            e->r[IH_WPTR] &= ~1u;
        }
    }
    if (e->cp) {
        prospero_gpu_cp_write(e->cp, off, old);
    }
    prospero_gpu_sdma_write(e->sdma, off);
    if (idx == RB_BASE || idx == RB_BASE + 1 ||
        idx == RB_RPTR || idx == RB_RPTR + 1) {
        e->ib_active = e->poll_active = false;
        timer_del(e->poll_timer);
    }
    if ((idx == RB_CNTL && !(e->r[idx] & 1)) ||
        (idx == SREG(0x2a) && (e->r[idx] & 1))) {
        timer_del(e->poll_timer);
    }
    if (off / 4 == RB_WPTR && !(e->r[DOORBELL] & BIT(28))) {
        run(e);
    } else if ((idx == RB_CNTL && (e->r[idx] & 1)) ||
               (idx == SREG(0x2a) && !(e->r[idx] & 1))) {
        run(e);
    }
}

void prospero_gpu_engine_doorbell(ProsperoGpuEngine *e, uint32_t off,
                                  uint64_t value, unsigned size)
{
    if (e->cp) {
        prospero_gpu_cp_doorbell(e->cp, off, value, size);
    }
    prospero_gpu_sdma_doorbell(e->sdma, off, value, size);
    if (e->enabled && size == 8 && (e->r[DOORBELL] & BIT(28)) &&
        (e->r[DOORBELL_OFFSET] & 0xffffffc) == off) {
        e->r[RB_WPTR] = value;
        e->r[RB_WPTR + 1] = value >> 32;
        run(e);
    }
}

char *prospero_gpu_engine_state(ProsperoGpuEngine *e)
{
    g_autofree char *cp_state = e->cp ? prospero_gpu_cp_state(e->cp)
                                      : g_strdup("{}");
    return g_strdup_printf("{\"enabled\":%s,\"packets\":%" PRIu64
        ",\"bytes\":%" PRIu64 ",\"msi_deliveries\":%" PRIu64
        ",\"blocker\":\"%s\",\"ib_active\":%s,\"ib_position\":%u,"
        "\"poll_waiting\":%s,\"poll_retries_left\":%u,\"cp\":%s}",
        e->enabled ? "true" : "false", e->packets, e->bytes, e->interrupts,
        e->blocker, e->ib_active ? "true" : "false", e->ib_pos,
        e->poll_active ? "true" : "false", e->poll_left, cp_state);
}

void prospero_gpu_engine_reset(ProsperoGpuEngine *e)
{
    e->packets = e->bytes = e->interrupts = 0;
    e->blocker[0] = 0;
    e->ib_active = e->poll_active = false;
    e->ib_base = e->ib_parent = e->ib_ring = 0;
    e->ib_pos = e->ib_bytes = e->poll_left = 0;
    timer_del(e->poll_timer);
    if (e->cp) {
        prospero_gpu_cp_reset(e->cp);
    }
    prospero_gpu_sdma_reset(e->sdma);
}

ProsperoGpuEngine *prospero_gpu_engine_create(PCIDevice *gpu, uint32_t *regs,
                                              bool enabled)
{
    ProsperoGpuEngine *e = g_new0(ProsperoGpuEngine, 1);
    qemu_mutex_init(&e->ih_lock);
    e->gpu = gpu;
    e->r = regs;
    e->enabled = enabled;
    e->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, run, e);
    e->cp = prospero_gpu_cp_create(e);
    e->sdma = prospero_gpu_sdma_create(e);
    return e;
}

const VMStateDescription vmstate_prospero_gpu_engine = {
    .name = "prospero-gpu-execution",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(ib_active, ProsperoGpuEngine),
        VMSTATE_BOOL(poll_active, ProsperoGpuEngine),
        VMSTATE_UINT64(ib_base, ProsperoGpuEngine),
        VMSTATE_UINT64(ib_parent, ProsperoGpuEngine),
        VMSTATE_UINT64(ib_ring, ProsperoGpuEngine),
        VMSTATE_UINT32(ib_pos, ProsperoGpuEngine),
        VMSTATE_UINT32(ib_bytes, ProsperoGpuEngine),
        VMSTATE_UINT32(poll_left, ProsperoGpuEngine),
        VMSTATE_TIMER_PTR(poll_timer, ProsperoGpuEngine),
        VMSTATE_STRUCT_POINTER(sdma, ProsperoGpuEngine,
                               vmstate_prospero_gpu_sdma, ProsperoGpuSdma),
        VMSTATE_STRUCT_POINTER(cp, ProsperoGpuEngine,
                               vmstate_prospero_gpu_cp, ProsperoGpuCp),
        VMSTATE_END_OF_LIST()
    }
};
