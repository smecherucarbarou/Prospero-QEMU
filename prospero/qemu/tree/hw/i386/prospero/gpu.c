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
 * Register semantics: a register file.  Writes are stored, reads return
 * the stored value (0 after reset).  This is NOT a GPU: no engine runs,
 * no status bit changes by itself, except the VM invalidation engines:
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
 * model holds no GPU translations, so an invalidation has nothing to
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
 * most recent accesses.  A host rendering backend (Kyty-derived) will
 * attach behind ProsperoGpuBackend; none is connected in this build.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoGpu, PROSPERO_GPU)

#define GPU_REG_BYTES   (512 * KiB)
#define GPU_DB_BYTES    (2 * MiB)
#define GPU_RING        64
#define GPU_REPORT_MAX  4096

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
    GpuAccess ring[GPU_RING];
    uint32_t ring_next;
    ProsperoDcn *dcn;
    int64_t dcn_otg_start[PROSPERO_DCN_N_OTG];
};

static void gpu_note(ProsperoGpu *s, uint8_t bar, hwaddr off, uint64_t v,
                     bool write)
{
    s->ring[s->ring_next++ % GPU_RING] =
        (GpuAccess) { .offset = off, .value = v, .write = write, .bar = bar };
    if (bar == 5 && !test_and_set_bit(off >> 2, s->seen) &&
        s->reported++ < GPU_REPORT_MAX) {
        qemu_log_mask(LOG_UNIMP, "prospero-gpu: first %s BAR5+0x%05" HWADDR_PRIx
                      " = 0x%08" PRIx64 "\n", write ? "write" : "read", off, v);
    }
}

static uint64_t gpu_regs_read(void *opaque, hwaddr off, unsigned size)
{
    ProsperoGpu *s = opaque;
    uint64_t v = s->regs[off >> 2];

    if (off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) {
        v = prospero_dcn_read(s->dcn, off, v);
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
        }
    }
}

/* Dword index of CP_{PFP,CE,ME}_IC_OP_CNTL. */
static const uint32_t cp_ic_op_cntl[] = { 0xf843, 0xf847, 0xf84b, 0xf84f };

static void gpu_cp_icache(ProsperoGpu *s, uint32_t idx, uint32_t v)
{
    for (int i = 0; i < ARRAY_SIZE(cp_ic_op_cntl); i++) {
        if (idx == cp_ic_op_cntl[i]) {
            if (v & BIT(0)) {
                s->regs[idx] |= BIT(1);     /* INVALIDATE_CACHE_COMPLETE */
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

    uint32_t old = s->regs[off >> 2];

    s->writes++;
    s->regs[off >> 2] = v;
    if (off >= PROSPERO_DCN_FIRST && off < PROSPERO_DCN_END) {
        prospero_dcn_write(s->dcn, off, v, old);
    }
    gpu_note(s, 5, off, v, true);
    gpu_vm_invalidate(s, off >> 2, v);
    gpu_cp_icache(s, off >> 2, v);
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

    s->doorbells++;                 /* no command processor attached */
    gpu_note(s, 2, off, v, true);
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
    memory_region_init_io(&s->doorbell_bar, OBJECT(s), &gpu_db_ops, s,
                          "prospero-gpu-doorbell", GPU_DB_BYTES);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->doorbell_bar);
    pci_register_bar(pdev, 5, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->regs_bar);
    pci_config_set_interrupt_pin(pdev->config, 1);
    /*
     * One MSI vector: gbase IH setup (80c98780) asks pci_msi_count /
     * pci_alloc_msi for one message and allocates SYS_RES_IRQ rid 1;
     * without an MSI capability it fails ("Can't allocate interrupt
     * resource").  No interrupt source is connected yet.
     */
    if (msi_init(pdev, 0, 1, true, false, errp) < 0) {
        return;
    }
    s->dcn = prospero_dcn_create(pdev, s->regs, s->dcn_otg_start);
}

static void gpu_reset(DeviceState *dev)
{
    ProsperoGpu *s = PROSPERO_GPU(dev);

    memset(s->regs, 0, sizeof(s->regs));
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

    g_string_append_printf(g, "{\"reads\":%" PRIu64 ",\"writes\":%" PRIu64
                           ",\"doorbells\":%" PRIu64 ",\"vm_invalidations\":%" PRIu64
                           ",\"distinct_registers\":%u,\"recent\":[",
                           s->reads, s->writes, s->doorbells, s->invalidations,
                           s->reported);
    for (uint32_t i = 0; i < n; i++) {
        GpuAccess *a = &s->ring[(s->ring_next - n + i) % GPU_RING];
        g_string_append_printf(g, "%s[\"%c\",%u,%u,%u]", i ? "," : "",
                               a->write ? 'w' : 'r', a->bar, a->offset, a->value);
    }
    g_string_append(g, "]}");
    return g_string_free(g, false);
}

static const VMStateDescription vmstate_gpu = {
    .name = TYPE_PROSPERO_GPU,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoGpu),
        VMSTATE_UINT32_ARRAY(regs, ProsperoGpu, GPU_REG_BYTES / 4),
        VMSTATE_INT64_ARRAY(dcn_otg_start, ProsperoGpu, PROSPERO_DCN_N_OTG),
        VMSTATE_END_OF_LIST()
    },
};

static const Property gpu_props[] = {
    DEFINE_PROP_UINT16("device-id", ProsperoGpu, device_id, 0x13fc),
    DEFINE_PROP_UINT8("revision", ProsperoGpu, revision, 0),
    DEFINE_PROP_UINT32("class-code", ProsperoGpu, class_code, 0x038000),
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
    dc->desc = "Prospero GPU register model (no engines)";
    device_class_set_props(dc, gpu_props);
    object_class_property_add_str(klass, "access-log", gpu_get_log, NULL);
    object_class_property_add_str(klass, "scanout", gpu_get_scanout, NULL);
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
