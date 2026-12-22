/*
 * Prospero hypervisor-managed IOMMU: DMA translation for the SoC buses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel, iommu driver 80715900.., hypercalls in
 * kern_hv.c 80dc23a0..):
 *   VMMCALL 0x06  RBX/RCX/RDX = command buffer / event log / third buffer
 *                 (physical); returns RDX, ECX = devices the HV already has
 *   VMMCALL 0x07  RBX = device id (bus << 8 | devfn): attach the device
 *   VMMCALL 0x08  RBX = device id, RCX = PASID, RDX = physical root of a
 *                 4-level page table: table entries in x86-64 layout
 *                 (present bit 0, address bits 51:12, 0x67 and bits 52-55
 *                 set), 4 KiB leaves with bit 0 clear, bit 2 and bits 52-53
 *                 set (permission encoding not verified, see below).  Observed for the Titania
 *                 NVMe controller (0x4000), the GPU (0x2000) and MP4
 *                 (0x2005), PASID 0, before their first DMA.
 * On the console the HV programs the AMD IOMMU from these.  QEMU's AMD
 * IOMMU model has no guest (PASID) translation, so this file translates
 * itself: the SoC buses (behind 00:01.1 and 00:08.1) get their own DMA
 * address spaces.  A device with a page table for PASID 0 (else the
 * lowest PASID set) translates through it; a device without one, or a
 * detached one, accesses physical memory directly (assumption: the HV
 * leaves unattached devices in pass-through).  Translations are not
 * cached, so no invalidation is needed.  Faults are logged (bounded) and
 * the access is refused.
 *
 * Command buffer: the kernel queues AMD IOMMU commands (16 bytes each) in
 * the 8 KiB buffer it registered as RCX of VMMCALL 0x06 and writes the tail to
 * IOMMU MMIO +0xe008 ("Command Buffer 3": head +0xe000, tail +0xe008,
 * control +0xe018, status +0xe020; iommu 807141f0, 80713de0).  The HV
 * executes them: COMPLETION_WAIT (opcode 1) with its store bit writes the
 * 64-bit data to the given address (the kernel spins on it); the
 * invalidation commands need no action here (nothing is cached); other
 * opcodes are logged.  The head then equals the tail.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitops.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

#define TYPE_PROSPERO_HV_IOMMU_MR "prospero-hv-iommu-mr"
#define HVIOMMU_SLOTS   64
#define HVIOMMU_LOG_MAX 64

typedef struct HvIommuSlot {
    uint16_t devid;
    uint8_t in_use;
    uint8_t attached;
    uint32_t pasid;
    uint64_t root;
} HvIommuSlot;

typedef struct HvIommuSpace {
    PCIBus *bus;
    int devfn;
    IOMMUMemoryRegion iommu;
    AddressSpace as;
} HvIommuSpace;

typedef struct HvIommuState {
    HvIommuSlot slots[HVIOMMU_SLOTS];
    uint64_t cmdbuf;                    /* PA from VMMCALL 0x06 */
    uint64_t cb3[5];                    /* +0xe000 .. +0xe020 */
} HvIommuState;

#define CB3_BASE    0xfed8e000ULL       /* AMD IOMMU MMIO + 0xe000 */
#define CB3_HEAD    0
#define CB3_TAIL    1
#define CB3_CMDBUF_SIZE 0x2000

static HvIommuState hv_state;
#define hv_slots (hv_state.slots)
static unsigned hv_faults;
static GHashTable *hv_spaces;           /* (bus, devfn) -> HvIommuSpace */

static HvIommuSlot *hv_slot(uint16_t devid, uint32_t pasid, bool create)
{
    HvIommuSlot *free_slot = NULL;

    for (int i = 0; i < HVIOMMU_SLOTS; i++) {
        HvIommuSlot *e = &hv_slots[i];

        if (e->in_use && e->devid == devid && e->pasid == pasid) {
            return e;
        }
        if (!e->in_use && !free_slot) {
            free_slot = e;
        }
    }
    if (create && free_slot) {
        *free_slot = (HvIommuSlot) { .devid = devid, .pasid = pasid,
                                     .in_use = 1 };
        return free_slot;
    }
    return NULL;
}

void prospero_hv_iommu_set_cmdbuf(uint64_t pa)
{
    hv_state.cmdbuf = pa;
}

static unsigned hv_cmd_logged;

static void hv_cb3_run(void)
{
    uint64_t head = hv_state.cb3[CB3_HEAD] & (CB3_CMDBUF_SIZE - 0x10);
    uint64_t tail = hv_state.cb3[CB3_TAIL] & (CB3_CMDBUF_SIZE - 0x10);

    if (!hv_state.cmdbuf) {
        return;
    }
    while (head != tail) {
        uint32_t c[4];
        unsigned op;

        address_space_read(&address_space_memory, hv_state.cmdbuf + head,
                           MEMTXATTRS_UNSPECIFIED, c, sizeof(c));
        for (int i = 0; i < 4; i++) {
            c[i] = le32_to_cpu(c[i]);
        }
        op = c[1] >> 28;
        if (op == 1 && (c[0] & 1)) {        /* COMPLETION_WAIT, store */
            uint64_t addr = (c[0] & ~7u) | (uint64_t)(c[1] & 0xfffff) << 32;
            uint64_t data = cpu_to_le64(c[2] | (uint64_t)c[3] << 32);

            address_space_write(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, &data, 8);
        } else if (op < 2 || op > 7) {
            if (hv_cmd_logged++ < 32) {
                qemu_log_mask(LOG_UNIMP, "prospero-hv-iommu: command %08x "
                              "%08x %08x %08x not executed\n", c[0], c[1],
                              c[2], c[3]);
            }
        }
        head = (head + 0x10) & (CB3_CMDBUF_SIZE - 0x10);
    }
    hv_state.cb3[CB3_HEAD] = head;
}

static uint64_t hv_cb3_read(void *o, hwaddr a, unsigned size)
{
    return (a >> 3) < ARRAY_SIZE(hv_state.cb3) ?
           hv_state.cb3[a >> 3] >> (8 * (a & 7)) : 0;
}

static void hv_cb3_write(void *o, hwaddr a, uint64_t v, unsigned size)
{
    unsigned r = a >> 3;

    if (r >= ARRAY_SIZE(hv_state.cb3) || (a & 7)) {
        return;
    }
    hv_state.cb3[r] = size == 8 ? v : deposit64(hv_state.cb3[r], 0, 32, v);
    if (r == CB3_TAIL) {
        hv_cb3_run();
    }
}

static const MemoryRegionOps hv_cb3_ops = {
    .read = hv_cb3_read,
    .write = hv_cb3_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static MemoryRegion hv_cb3_mr;

bool prospero_hv_iommu_attach(uint16_t devid)
{
    HvIommuSlot *e = hv_slot(devid, 0, true);

    if (!e) {
        return false;
    }
    e->attached = 1;
    return true;
}

bool prospero_hv_iommu_set_root(uint16_t devid, uint32_t pasid, uint64_t root)
{
    HvIommuSlot *e = hv_slot(devid, pasid, true);

    if (!e || (root & 0xfff)) {
        return false;
    }
    e->root = root;
    qemu_log_mask(LOG_UNIMP, "prospero-hv-iommu: device %04x pasid %u page "
                  "table 0x%" PRIx64 "\n", devid, pasid, root);
    return true;
}

/* Page-table root used for untagged DMA of devid, 0 for pass-through. */
static uint64_t hv_root(uint16_t devid)
{
    HvIommuSlot *best = NULL;

    for (int i = 0; i < HVIOMMU_SLOTS; i++) {
        HvIommuSlot *e = &hv_slots[i];

        if (e->in_use && e->devid == devid && e->root &&
            (!best || e->pasid < best->pasid)) {
            best = e;
        }
    }
    return best ? best->root : 0;
}

static IOMMUTLBEntry hv_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                  IOMMUAccessFlags flag, int iommu_idx)
{
    HvIommuSpace *sp = container_of(iommu, HvIommuSpace, iommu);
    uint16_t devid = pci_bus_num(sp->bus) << 8 | sp->devfn;
    uint64_t table = hv_root(devid);
    IOMMUTLBEntry r = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .translated_addr = addr & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = IOMMU_RW,
    };
    int level = 0;
    uint64_t e = 0;

    if (!table || (addr >= 0xfee00000 && addr <= 0xfeefffff)) {
        /* pass-through; MSI writes to the interrupt range are not remapped */
        return r;
    }
    for (level = 0; level < 4; level++) {
        int shift = 39 - 9 * level;

        if (address_space_read(&address_space_memory,
                               table + 8 * ((addr >> shift) & 0x1ff),
                               MEMTXATTRS_UNSPECIFIED, &e, 8) != MEMTX_OK) {
            goto fault;
        }
        e = le64_to_cpu(e);
        table = e & 0x000ffffffffff000ULL;
        if (level < 3 && (e & 1) && !(e & 0x80)) {
            continue;                   /* table entry */
        }
        if (level == 0) {
            goto fault;
        }
        /*
         * Leaf (4 KiB at the last level, else a large page): observed
         * leaves have bit 0 clear, bit 2 set and bits 52-53 set (0x3);
         * table entries have 0x67 and bits 52-55 set.  Taken here: bit 52
         * readable, bit 53 writable (not verified), or the x86 present/
         * write bits.
         */
        {
            uint64_t mask = (1ULL << shift) - 1;
            bool rd = (e & (1ULL << 52)) || (e & 1);
            bool wr = (e & (1ULL << 53)) || ((e & 3) == 3);

            if (!rd && !wr) {
                goto fault;
            }
            if (((e >> 52) & 3) == 1 || ((e >> 52) & 3) == 2) {
                static bool noted;
                if (!noted) {
                    noted = true;
                    qemu_log_mask(LOG_UNIMP, "prospero-hv-iommu: leaf with "
                                  "one permission bit: 0x%" PRIx64 "\n", e);
                }
            }
            r.iova = addr & ~mask;
            r.translated_addr = table & ~mask;
            r.addr_mask = mask;
            r.perm = wr ? (rd ? IOMMU_RW : IOMMU_WO) : IOMMU_RO;
            if (((flag & IOMMU_WO) && !wr) || ((flag & IOMMU_RO) && !rd)) {
                goto fault;
            }
            return r;
        }
    }
fault:
    if (hv_faults++ < HVIOMMU_LOG_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-hv-iommu: device %04x "
                      "%s fault at 0x%" HWADDR_PRIx " (level %d entry 0x%"
                      PRIx64 ", root 0x%" PRIx64 ")\n", devid,
                      (flag & IOMMU_WO) ? "write" : "read", addr, level, e,
                      hv_root(devid));
    }
    r.perm = IOMMU_NONE;
    return r;
}

static guint hv_space_hash(gconstpointer k)
{
    const HvIommuSpace *s = k;
    return g_direct_hash(s->bus) ^ s->devfn;
}

static gboolean hv_space_equal(gconstpointer a, gconstpointer b)
{
    const HvIommuSpace *x = a, *y = b;
    return x->bus == y->bus && x->devfn == y->devfn;
}

static AddressSpace *hv_get_address_space(PCIBus *bus, void *opaque, int devfn)
{
    HvIommuSpace key = { .bus = bus, .devfn = devfn }, *sp;
    char *name;

    sp = g_hash_table_lookup(hv_spaces, &key);
    if (sp) {
        return &sp->as;
    }
    sp = g_new0(HvIommuSpace, 1);
    sp->bus = bus;
    sp->devfn = devfn;
    name = g_strdup_printf("prospero-hv-iommu-%p-%02x", bus, devfn);
    memory_region_init_iommu(&sp->iommu, sizeof(sp->iommu),
                             TYPE_PROSPERO_HV_IOMMU_MR, OBJECT(opaque),
                             name, UINT64_MAX);
    address_space_init(&sp->as, MEMORY_REGION(&sp->iommu), name);
    g_free(name);
    g_hash_table_insert(hv_spaces, sp, sp);
    return &sp->as;
}

static const PCIIOMMUOps hv_iommu_ops = {
    .get_address_space = hv_get_address_space,
};

static const VMStateDescription vmstate_hv_iommu_slot = {
    .name = "prospero-hv-iommu-slot",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(devid, HvIommuSlot),
        VMSTATE_UINT8(in_use, HvIommuSlot),
        VMSTATE_UINT8(attached, HvIommuSlot),
        VMSTATE_UINT32(pasid, HvIommuSlot),
        VMSTATE_UINT64(root, HvIommuSlot),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_hv_iommu = {
    .name = "prospero-hv-iommu",
    .version_id = 1,
    .minimum_version_id = 1,
    .priority = MIG_PRI_IOMMU,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(slots, HvIommuState, HVIOMMU_SLOTS, 1,
                             vmstate_hv_iommu_slot, HvIommuSlot),
        VMSTATE_UINT64(cmdbuf, HvIommuState),
        VMSTATE_UINT64_ARRAY(cb3, HvIommuState, 5),
        VMSTATE_END_OF_LIST()
    },
};

void prospero_hv_iommu_cover(Object *owner, PCIBus *bus)
{
    if (!hv_spaces) {
        hv_spaces = g_hash_table_new(hv_space_hash, hv_space_equal);
        vmstate_register(NULL, 0, &vmstate_hv_iommu, &hv_state);
        memory_region_init_io(&hv_cb3_mr, owner, &hv_cb3_ops, NULL,
                              "prospero-hv-iommu-cb3", 0x1000);
        memory_region_add_subregion_overlap(get_system_memory(), CB3_BASE,
                                            &hv_cb3_mr, 1);
    }
    pci_setup_iommu(bus, &hv_iommu_ops, owner);
}

static void hv_iommu_mr_class_init(ObjectClass *klass, const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = hv_translate;
}

static const TypeInfo hv_iommu_mr_info = {
    .parent = TYPE_IOMMU_MEMORY_REGION,
    .name = TYPE_PROSPERO_HV_IOMMU_MR,
    .class_init = hv_iommu_mr_class_init,
};

static void hv_iommu_register(void)
{
    type_register_static(&hv_iommu_mr_info);
}
type_init(hv_iommu_register)
