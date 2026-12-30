/*
 * Prospero GPU ("gc") PCI function: hardware-facing register model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - driver "gc" (driver_t at 820badc0) probes PCI vendor 0x1002 and
 *    device 0x13e9, 0x13f8-0x13fc, 0x13db or 0x13dc (806b0890);
 *  - attach (806b0c80) allocates memory resources rid 0x24 (BAR5,
 *    registers) and rid 0x18 (BAR2), maps them, and passes the BAR5
 *    mapping to gbase initialisation (80ba6320), which creates the
 *    "gbase lock" family and reads FB location/offset at BAR5+0xa600 and
 *    BAR5+0xa5ac;
 *  - attach also maps fixed physical ranges 0xfde00000 (1 MiB, "gc iommu
 *    area" for MP4 SDMA) and 0xc0000 (64 KiB).
 * BAR layout follows AMD discrete Navi functions (BAR0/1 frame buffer,
 * BAR2/3 doorbells, BAR5 registers).  The device ID, class and BAR sizes
 * are laboratory choices (properties) until a Prospero PCI capture exists.
 * Device ID: 0x13f9 is rejected later ("Oberon A0 is not supported",
 * predicate 806b07a0); gbase_gc_hw_init (80a95e30) has golden settings
 * for 0x13fa, 0x13fb, 0x13fc/0x13db and 0x13dc and falls back to "Oberon
 * C0".  The default 0x13fc is the ID sharing the C0 path (inferred from
 * that fallback, not from a capture).
 *
 * Unimplemented registers retain written values (0 after reset). DCN has
 * timed scanout and IH interrupt delivery; synthetic-engines=on enables the
 * bounded public SDMA0/VMID0 subset in gpu_engine.c. No graphics CP or
 * shader executes. Native applicability of that subset is unverified.
 *
 * VM invalidation engines (evidence: gbase_invalidate_tlb_internal,
 * 80bb4e00).  For hub 0 (GC) the driver writes dword 0x28c7/0x28c8
 * (address range lo/hi), then 0x28a3 (request: per-VMID mask in bits
 * 15:0 plus flush/invalidate flags), reads 0x28a3 back and polls 0x28b5
 * until bits 15:0 equal the VMID mask (800 tries, then "gc tlbi err").
 * Hub 1 (MM) uses 0x1a6e3/0x1a6f5/0x1a707/0x1a708.  Request, ack and
 * range blocks are 18 dwords apart, the layout of AMD's
 * xxVM_INVALIDATE_ENGn_{SEM,REQ,ACK,ADDR_RANGE_LO32,HI32} (18 engines;
 * request flags match Linux amdgpu gmc_v10 get_invalidate_req).  This
 * model caches no GPU translations, so an invalidation has nothing to
 * flush: a request write completes at once and sets ENGn_ACK[15:0] to
 * the requested VMID mask.  Semaphores are not modelled.
 *
 * CP instruction-cache operations (evidence: CP microcode load, 80971ea0).
 * The driver copies PFP/CE/ME/MEC images, sets INVALIDATE_CACHE (bit 0)
 * of dwords 0xf843/0xf847/0xf84b/0xf84f and spins until bit 1 is set, then programs
 * the I$ base (lo/hi/cntl at -3..-1) and the jump table through
 * 0xf814/0xf815 (PFP), 0xf816/0xf817 (CE) and 0xf81a-0xf81d (MEC).  This is the sequence and
 * field layout of AMD CP_{PFP,CE,ME,CPC}_IC_OP_CNTL (INVALIDATE_CACHE 0,
 * INVALIDATE_CACHE_COMPLETE 1, PRIME_ICACHE 4, ICACHE_PRIMED 5) in Linux
 * amdgpu gfx_v10_0.c.  No CP executes in this model and it has no
 * instruction cache, so an invalidate or prime request completes at once.  Every distinct register offset is
 * reported once (bounded) so the original driver's actual dependencies
 * can be modelled from evidence.  The "access-log" property returns the
 * most recent accesses. register-state records the final stored value and
 * separate read/write observation flags for every touched dword.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"
#include "acv.h"
#include "gpu_cp.h"
#include "gpu_dirty.h"
#include "gpu_vcn.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoGpu, PROSPERO_GPU)

#define GPU_REG_BYTES   (512 * KiB)
#define GPU_DB_BYTES    (2 * MiB)
#define GPU_RING        64
#define GPU_REPORT_MAX  4096

/* Legacy DENTIST divider interface retained by the original 7.00 ATOM tables:
 * mmDENTIST_DISPCLK_CNTL=0x124, AMD dcn_2_0_0/dce_11_0 masks. The native
 * interpreter first waits for idle CHG_DONE before issuing a divider write.
 * Apply these digital divider transactions synchronously in the virtual clock
 * domain. RDIVIDER and completion toggles reflect the actual requested fields,
 * not guest-written status. This is not analog PLL lock/frequency emulation;
 * DCN's existing fixed-60-Hz timing approximation remains explicit.
 */
#define DENTIST_CNTL       (0x124 * 4)
#define DENTIST_RO         0x005c7f00u

static uint32_t gpu_dentist_read(uint32_t v)
{
    return (v & ~DENTIST_RO) | ((v & 0x7f) << 8) |
           ((v & (BIT(17) | BIT(21))) << 1) | BIT(19) | BIT(20);
}

typedef struct GpuAccess {
    uint32_t offset;
    uint32_t value;
    uint8_t write;
    uint8_t bar;
} GpuAccess;

struct ProsperoGpu {
    PCIDevice parent_obj;
    MemoryRegion regs_bar;
    MemoryRegion doorbell_bar;
    uint32_t regs[GPU_REG_BYTES / 4];
    uint16_t device_id;
    uint8_t revision;
    uint32_t class_code;
    uint64_t reads, writes, doorbells, invalidations;
    uint32_t reported;
    unsigned long seen[BITS_TO_LONGS(GPU_REG_BYTES / 4)];
    unsigned long seen_writes[BITS_TO_LONGS(GPU_REG_BYTES / 4)];
    GpuAccess ring[GPU_RING];
    uint32_t ring_next;
    ProsperoDcn *dcn;
    int64_t dcn_otg_start[PROSPERO_DCN_N_OTG];
    int64_t dcn_flip_due[4];
    uint64_t dcn_flip_addr[4];
    bool synthetic_engines;
    ProsperoGpuEngine *engine;
    QEMUTimer *dcn_irq_timers[4];
    ProsperoAcv *acv;
};

static void gpu_note(ProsperoGpu *s, uint8_t bar, hwaddr off, uint64_t v,
                     bool write)
{
    s->ring[s->ring_next++ % GPU_RING] =
        (GpuAccess) { .offset = off, .value = v, .write = write, .bar = bar };
    if (bar == 5 && !test_and_set_bit(off >> 2,
                                     write ? s->seen_writes : s->seen) &&
        s->reported++ < GPU_REPORT_MAX) {
        qemu_log_mask(LOG_UNIMP, "prospero-gpu: first %s BAR5+0x%05" HWADDR_PRIx
                      " = 0x%08" PRIx64 "\n", write ? "write" : "read", off, v);
    }
}

/*
 * The interrupt handler of the console's GPU driver reads and writes the
 * ring's pointers hundreds of times a second, on the CPU that also takes the
 * sound interrupts. The BQL can be held for 30 ms, and sound cannot wait for
 * that. `ih_lock` protects what these registers need.
 */
#define GPU_IH_RPTR 0x448c
#define GPU_IH_WPTR 0x4490
#define GPU_IH_4588 0x4588          /* read by the handler; plain storage here */

static bool gpu_reg_lockless(hwaddr off, unsigned size)
{
    return size == 4 && (off == GPU_IH_RPTR || off == GPU_IH_WPTR);
}

/*
 * PROSPERO_AUDIO_TRACE: a register access that had to wait for the BQL, which
 * may hold up a CPU in the middle of a block of sound.
 */
static void gpu_trace_bql_wait(int64_t from_ns, hwaddr off)
{
    int64_t us;

    if (!from_ns) {
        return;
    }
    us = (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - from_ns) / 1000;
    if (us >= 500) {
        prospero_audio_trace('L', us);
        prospero_audio_trace('o', off);
    }
}

static uint64_t gpu_regs_read(void *opaque, hwaddr off, unsigned size)
{
    ProsperoGpu *s = opaque;
    uint64_t v;

    if (gpu_reg_lockless(off, size) || (off == GPU_IH_4588 && size == 4)) {
        return qatomic_read(&s->regs[off >> 2]);
    }
    int64_t from = prospero_audio_tracing() ?
                   qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    BQL_LOCK_GUARD();
    gpu_trace_bql_wait(from, off);
    v = s->regs[off >> 2];

    if (off == DENTIST_CNTL) {
        v = gpu_dentist_read(v);
    }

    /* SDMA0_STATUS_REG (0x4a14) and SDMA1_STATUS_REG (0x6214): bit 0 = IDLE. */
    if (off == 0x4a14 || off == 0x6214) {
        v |= 1u;
    }

    if (off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) {
        v = prospero_dcn_read(s->dcn, off, v);
    }
    if (prospero_acv_owns(off >> 2)) {
        v = prospero_acv_read(s->acv, off >> 2, v);
    }
    s->reads++;
    gpu_note(s, 5, off, v, false);
    return v;
}

#define VM_INV_ENGINES  18
/* Dword index of xxVM_INVALIDATE_ENG0_REQ for hub 0 (GC) and hub 1 (MM). */
static const uint32_t vm_inv_req0[] = { 0x28a3, 0x1a6e3 };

static void gpu_vm_invalidate(ProsperoGpu *s, uint32_t idx, uint32_t v)
{
    for (int h = 0; h < ARRAY_SIZE(vm_inv_req0); h++) {
        if (idx >= vm_inv_req0[h] && idx < vm_inv_req0[h] + VM_INV_ENGINES) {
            uint32_t ack = idx + VM_INV_ENGINES;

            s->regs[ack] = (s->regs[ack] & ~0xffffu) | (v & 0xffff);
            s->invalidations++;
            prospero_gpu_vm_changed();
            prospero_gpu_shader_invalidate();
        }
    }
}

/* Dword index of CP_{PFP,CE,ME}_IC_OP_CNTL. */
static const uint32_t cp_ic_op_cntl[] = { 0xf843, 0xf847, 0xf84b, 0xf84f };
/* Dword index of RLC_SAFE_MODE (BAR5 + 0x3b014): bit 0 = CMD, bit 1 = MESSAGE. */
#define RLC_SAFE_MODE_IDX 0xec05u

/*
 * VCN 2.0 VCPU boot handshake (AMD vcn_2_0_0 headers, segment 1 = 0x7e00).
 * The driver clears UVD_STATUS, enables the VCPU clock, releases
 * VCPU_SOFT_RESET and waits for VCPU_REPORT.  No VCN firmware runs; the
 * command rings are retired without codec output in gpu_vcn.c.
 */
#define UVD_VCPU_CNTL_IDX   0x8058u
#define UVD_SOFT_RESET_IDX  0x8060u
#define UVD_STATUS_IDX      0x806fu

static void gpu_vcn_write(ProsperoGpu *s, uint32_t idx, uint32_t v, uint32_t old)
{
    if (idx == UVD_SOFT_RESET_IDX && (old & BIT(3)) && !(v & BIT(3)) &&
        (s->regs[UVD_VCPU_CNTL_IDX] & BIT(9))) {
        s->regs[UVD_STATUS_IDX] |= BIT(1);
        qemu_log_mask(LOG_UNIMP, "prospero-gpu: VCN VCPU report set; "
                      "codec firmware is not executed\n");
    }
    prospero_vcn_write(s->regs, idx);
}

static void gpu_cp_icache(ProsperoGpu *s, uint32_t idx, uint32_t v)
{
    for (int i = 0; i < ARRAY_SIZE(cp_ic_op_cntl); i++) {
        if (idx == cp_ic_op_cntl[i]) {
            if (v & BIT(0)) {
                s->regs[idx] |= BIT(1);     /* INVALIDATE_CACHE_COMPLETE */
                prospero_gpu_shader_invalidate();
            }
            if (v & BIT(4)) {
                s->regs[idx] |= BIT(5);     /* ICACHE_PRIMED */
            }
        }
    }
}

static void gpu_regs_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ProsperoGpu *s = opaque;
    uint32_t old;

    if (gpu_reg_lockless(off, size) && off == GPU_IH_RPTR) {
        /* the guest has handled interrupts, the ACV's among them */
        prospero_audio_trace('r', (uint32_t)v);
        prospero_gpu_ih_rptr_write(s->engine, v);
        return;
    }
    int64_t from = prospero_audio_tracing() ?
                   qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    BQL_LOCK_GUARD();
    gpu_trace_bql_wait(from, off);
    old = s->regs[off >> 2];

    if (off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) {
        old = prospero_dcn_read(s->dcn, off, old);
    }

    s->writes++;
    if (!(off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) &&
        !prospero_acv_owns(off >> 2) &&
        (off >> 2) != RLC_SAFE_MODE_IDX &&
        (off >> 2) != 0x27e1u) {
        prospero_dirty_signal();
    }
    s->regs[off >> 2] = v;
    if (off == DENTIST_CNTL) {
        s->regs[off >> 2] = v & ~DENTIST_RO;
    }
    if (off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) {
        prospero_dcn_write(s->dcn, off, v, old);
    }
    gpu_note(s, 5, off, v, true);
    gpu_vm_invalidate(s, off >> 2, v);
    gpu_cp_icache(s, off >> 2, v);
    gpu_vcn_write(s, off >> 2, v, old);
    if ((off >> 2) == RLC_SAFE_MODE_IDX) {
        /* Bit 0 = CMD (self-clearing), bit 1 = MESSAGE (1 = enter, 0 = exit).
         * 13.20 gc_enter/exit_rlc_safe_mode writes 3 and polls 2, then writes
         * 1 and polls 0. */
        s->regs[RLC_SAFE_MODE_IDX] = v & 2u;
    }
    if ((off >> 2) == 0x27e1u) {
        /* GCR_PIO_CNTL (BAR5+0x9f84): bit 31 = READY, bit 30 = RSP_DONE. */
        s->regs[0x27e1u] |= 0xc0000000u;
    }
    if (prospero_acv_owns(off >> 2)) {
        prospero_acv_write(s->acv, off >> 2, v);
    }
    prospero_gpu_engine_write(s->engine, off, old);
}

static const MemoryRegionOps gpu_regs_ops = {
    .read = gpu_regs_read,
    .write = gpu_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t gpu_db_read(void *opaque, hwaddr off, unsigned size)
{
    gpu_note(opaque, 2, off, 0, false);
    return 0;
}

static void gpu_db_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    ProsperoGpu *s = opaque;

    s->doorbells++;
    gpu_note(s, 2, off, v, true);
    if (prospero_acv_doorbell(s->acv, off, v, size)) {
        return;
    }
    prospero_dirty_signal();
    BQL_LOCK_GUARD();
    prospero_gpu_engine_doorbell(s->engine, off, v, size);
}

static const MemoryRegionOps gpu_db_ops = {
    .read = gpu_db_read,
    .write = gpu_db_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void gpu_realize(PCIDevice *pdev, Error **errp)
{
    ProsperoGpu *s = PROSPERO_GPU(pdev);

    pci_config_set_device_id(pdev->config, s->device_id);
    pci_config_set_revision(pdev->config, s->revision);
    pci_config_set_class(pdev->config, s->class_code >> 8);
    pci_config_set_prog_interface(pdev->config, s->class_code & 0xff);
    memory_region_init_io(&s->regs_bar, OBJECT(s), &gpu_regs_ops, s,
                          "prospero-gpu-regs", GPU_REG_BYTES);
    memory_region_enable_lockless_io(&s->regs_bar);
    memory_region_init_io(&s->doorbell_bar, OBJECT(s), &gpu_db_ops, s,
                          "prospero-gpu-doorbell", GPU_DB_BYTES);
    /* The audio wave's doorbell only needs that wave's own lock. */
    memory_region_enable_lockless_io(&s->doorbell_bar);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->doorbell_bar);
    pci_register_bar(pdev, 5, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->regs_bar);
    pci_config_set_interrupt_pin(pdev->config, 1);
    /*
     * One MSI vector: gbase IH setup (80c98780) asks pci_msi_count /
     * pci_alloc_msi for one message and allocates SYS_RES_IRQ rid 1;
     * without an MSI capability it fails ("Can't allocate interrupt
     * resource"). Supported DCN and opt-in SDMA sources use IH ring0.
     */
    if (msi_init(pdev, 0, 1, true, false, errp) < 0) {
        return;
    }
    s->engine = prospero_gpu_engine_create(pdev, s->regs, s->synthetic_engines);
    s->acv = prospero_acv_create(s->regs, s->engine);
    s->dcn = prospero_dcn_create(pdev, s->regs, s->dcn_otg_start,
                                s->dcn_flip_due, s->dcn_flip_addr,
                                s->dcn_irq_timers, s->engine);
}

static void gpu_reset(DeviceState *dev)
{
    ProsperoGpu *s = PROSPERO_GPU(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* Oberon GB_ADDR_CONFIG (0x263e): 16 pipes (log2=4), 256B interleave (0),
     * 2 compressed frags (log2=1) from 7.00 kernel.elf golden table. */
    s->regs[0x263e] = 0x00000044u;
    /* Oberon boots in native Gen 2 mode (BAR5+0x80e8, dword 0x203a bits[1:0]). */
    s->regs[0x203a] = 2u;
    /* GCR_PIO_CNTL (0x27e1, BAR5+0x9f84): bit 31 = READY, bit 30 = RSP_DONE. */
    s->regs[0x27e1] = 0xc0000000u;
    prospero_vcn_reset(true);
    prospero_dcn_reset(s->dcn);
    prospero_acv_reset(s->acv);
    prospero_gpu_engine_reset(s->engine);
}

static char *gpu_get_engine(Object *obj, Error **errp)
{
    return prospero_gpu_engine_state(PROSPERO_GPU(obj)->engine);
}

static char *gpu_get_register_state(Object *obj, Error **errp)
{
    ProsperoGpu *s = PROSPERO_GPU(obj);
    GString *g = g_string_new("[");
    bool first = true;

    for (int i = 0; i < GPU_REG_BYTES / 4; i++) {
        bool r = test_bit(i, s->seen), w = test_bit(i, s->seen_writes);
        if (r || w) {
            g_string_append_printf(g, "%s[%u,%u,%u,%u]", first ? "" : ",",
                                   i * 4, s->regs[i], r, w);
            first = false;
        }
    }
    g_string_append(g, "]");
    return g_string_free(g, false);
}

static char *gpu_get_acv(Object *obj, Error **errp)
{
    return prospero_acv_state(PROSPERO_GPU(obj)->acv);
}

static char *gpu_get_scanout(Object *obj, Error **errp)
{
    ProsperoGpu *s = PROSPERO_GPU(obj);

    return g_strdup(s->dcn ? prospero_dcn_state(s->dcn) : "no DCN");
}

static char *gpu_get_log(Object *obj, Error **errp)
{
    ProsperoGpu *s = PROSPERO_GPU(obj);
    GString *g = g_string_new(NULL);
    uint32_t n = MIN(s->ring_next, GPU_RING);
    uint32_t distinct = 0;

    for (int i = 0; i < GPU_REG_BYTES / 4; i++) {
        distinct += test_bit(i, s->seen) || test_bit(i, s->seen_writes);
    }

    g_string_append_printf(g, "{\"reads\":%" PRIu64 ",\"writes\":%" PRIu64
                           ",\"doorbells\":%" PRIu64 ",\"vm_invalidations\":%" PRIu64
                           ",\"distinct_registers\":%u,\"recent\":[",
                           s->reads, s->writes, s->doorbells, s->invalidations,
                           distinct);
    for (uint32_t i = 0; i < n; i++) {
        GpuAccess *a = &s->ring[(s->ring_next - n + i) % GPU_RING];
        g_string_append_printf(g, "%s[\"%c\",%u,%u,%u]", i ? "," : "",
                               a->write ? 'w' : 'r', a->bar, a->offset, a->value);
    }
    g_string_append(g, "]}");
    return g_string_free(g, false);
}

static int gpu_post_load(void *opaque, int version_id)
{
    return prospero_dcn_restore(((ProsperoGpu *)opaque)->dcn, version_id >= 6);
}

static const VMStateDescription vmstate_gpu = {
    .name = TYPE_PROSPERO_GPU,
    .version_id = 6,
    .minimum_version_id = 5,
    .post_load = gpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoGpu),
        VMSTATE_UINT32_ARRAY(regs, ProsperoGpu, GPU_REG_BYTES / 4),
        VMSTATE_INT64_ARRAY(dcn_otg_start, ProsperoGpu, PROSPERO_DCN_N_OTG),
        VMSTATE_INT64_ARRAY(dcn_flip_due, ProsperoGpu, 4),
        VMSTATE_UINT64_ARRAY(dcn_flip_addr, ProsperoGpu, 4),
        VMSTATE_TIMER_PTR_ARRAY(dcn_irq_timers, ProsperoGpu, 4),
        VMSTATE_STRUCT_POINTER(engine, ProsperoGpu,
                               vmstate_prospero_gpu_engine, ProsperoGpuEngine),
        VMSTATE_STRUCT_POINTER(acv, ProsperoGpu, vmstate_prospero_acv,
                               ProsperoAcv),
        VMSTATE_STRUCT_POINTER_V(dcn, ProsperoGpu, 6,
                                 vmstate_prospero_dcn_flip_vmids, ProsperoDcn),
        VMSTATE_END_OF_LIST()
    },
};

static const Property gpu_props[] = {
    DEFINE_PROP_UINT16("device-id", ProsperoGpu, device_id, 0x13fc),
    DEFINE_PROP_UINT8("revision", ProsperoGpu, revision, 0),
    DEFINE_PROP_UINT32("class-code", ProsperoGpu, class_code, 0x038000),
    DEFINE_PROP_BOOL("synthetic-engines", ProsperoGpu, synthetic_engines, false),
};

static void gpu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = gpu_realize;
    k->vendor_id = 0x1002;
    k->device_id = 0x13fc;
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    device_class_set_legacy_reset(dc, gpu_reset);
    dc->vmsd = &vmstate_gpu;
    dc->desc = "Prospero GPU/DCN/IH model (opt-in synthetic SDMA subset)";
    device_class_set_props(dc, gpu_props);
    object_class_property_add_str(klass, "access-log", gpu_get_log, NULL);
    object_class_property_add_str(klass, "scanout", gpu_get_scanout, NULL);
    object_class_property_add_str(klass, "acv-state", gpu_get_acv, NULL);
    object_class_property_add_str(klass, "command-state", gpu_get_engine, NULL);
    object_class_property_add_str(klass, "register-state", gpu_get_register_state, NULL);
}

static const TypeInfo gpu_info = {
    .name = TYPE_PROSPERO_GPU,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoGpu),
    .class_init = gpu_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void gpu_register(void)
{
    type_register_static(&gpu_info);
}
type_init(gpu_register)
