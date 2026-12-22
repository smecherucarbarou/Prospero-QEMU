/*
 * Prospero Titania function 0 (40:00.0) and its "RCx1" PCIe hierarchy.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - 104d:90eb, class 0180, at 40:00.0 (bus-0x40 table 81702230); probed
 *    by the kernel's Titania storage driver ("nvme0: <Titania>");
 *  - pci_add_children treats it specially and requires ARI on its bus
 *    (pcib ARI path 80536eb0); the table lists functions up to 0x16;
 *  - pci_read_config_sfc_rcx1_ds (805362a0) / pci_write_config_sfc_rcx1_ds
 *    (805363c0) reach configuration space of a second PCIe hierarchy,
 *    buses 1-31, through Titania f0's own configuration space:
 *        write 0xd10 = 4 (bus 1) or 5 (other buses)
 *        write 0xd00 = bus << 24 | device << 19 | function << 16 |
 *                      (register & 0xf80)
 *        access 0xf00 | (register & 0x7f)        (dword)
 *    under a mutex.  4/5 and that target layout are the CFG0/CFG1 TLP
 *    types and target format of a Synopsys DesignWare PCIe controller's
 *    outbound address translation (as in Linux pcie-designware: CFG0 for
 *    the device directly below the root port, CFG1 beyond); the 128-byte
 *    window at 0xf00 is where that translation is exposed here.
 *  - pcist_load's helper 806dd9c0 scans buses 1-31 through that window
 *    and panics "Not find salina usp" unless one has 104d:910d at 00.0.
 *
 * Model: the window registers are stored in configuration space; window
 * accesses go to a separate PCIe bus owned by this function ("titania-
 * rcx1"), holding the Salina upstream switch port (QEMU's generic switch
 * upstream port with Sony identity, no downstream ports since none is
 * known).  CFG0 addresses that bus directly; CFG1 resolves bus numbers
 * through the bridges below it.
 *
 * Storage (EXPERIMENTAL): the kernel's Titania "nvme" driver (attach
 * 807f8200) maps the controller registers at BAR0 (rid 0x10) and BAR4
 * (rid 0x20) and drives a standard NVMe controller, plus Sony
 * extensions.  The function is therefore QEMU's NVMe controller (hw/nvme)
 * with the Titania identity (104d:90eb, class 0180, as the bus-0x40
 * table lists), the MSI-X table in its own BAR4, the ARI capability and
 * the RCx1 window above.  Its namespace is the drive given as
 * -drive id=titania-nvme (none: a controller without namespaces). The two
 * observed C4 event configuration selectors retain device-side state;
 * An explicit native-ftl-metadata drive enables the experimental clean-media
 * lifecycle/geometry and logical-partition model in titania_ftl.c. Queue state
 * can migrate only while quiescent (patch 0015); event configuration is
 * saved separately and cleared by a controller reset.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pcie.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"
#include "hw/nvme/nvme.h"
#include "hw/pci/msix.h"
#include "system/block-backend.h"
#include "openfw_nand.h"
#include "titania_ftl.h"

#define RC_TARGET       0xd00
#define RC_TYPE         0xd10
#define RC_WINDOW       0xf00
#define RC_WINDOW_SIZE  0x80
#define TLP_CFG0        4
#define TLP_CFG1        5

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoTitaniaF0, PROSPERO_TITANIA_F0)

#define TYPE_TITANIA_RCX1_HOST "prospero-titania-rcx1-host"

struct ProsperoTitaniaF0 {
    NvmeCtrl parent_obj;
    PCIHostState *rc_host;          /* QEMU requires a host for a root bus */
    PCIBus *rc_bus;
    MemoryRegion rc_mem, rc_io;
    uint32_t reported;
    uint64_t event_buffer;
    uint64_t event_table;
    uint32_t event_entries;
    OpenFwNand openfw;
    TitaniaFtl native_ftl;
};

TitaniaFtl *prospero_titania_native_ftl(NvmeCtrl *n)
{
    return &PROSPERO_TITANIA_F0(n)->native_ftl;
}

int prospero_titania_ftl_geometry(uint32_t *geometry, uint64_t capacity[3])
{
    Object *obj = object_resolve_path_type("", TYPE_PROSPERO_TITANIA_F0, NULL);
    if (!obj) {
        return -ENODEV;
    }
    TitaniaFtl *s = &PROSPERO_TITANIA_F0(obj)->native_ftl;
    if (!s->metadata) {
        return -ENODEV;
    }
    if (!s->opened || s->failed || s->transition || s->committing) {
        return -EBUSY;
    }
    *geometry = s->geometry;
    memcpy(capacity, s->capacity, sizeof(s->capacity));
    return 0;
}

int prospero_titania_ftl_lp(unsigned ns, unsigned lp, TitaniaLpOp op,
                           unsigned blocks, uint64_t *descriptor)
{
    Object *obj = object_resolve_path_type("", TYPE_PROSPERO_TITANIA_F0, NULL);
    if (!obj) {
        return -ENODEV;
    }
    return titania_ftl_lp(&PROSPERO_TITANIA_F0(obj)->native_ftl, ns, lp,
                         op, blocks, descriptor);
}

/* 07.00 manu 80d3e970 encodes set_event_buf as C4/CDW12=44,
 * with its 64-bit device address in CDW13:14. Zero unregisters it.
 * 80d3e8d0 registers the event table with selector 43 and CDW15 count.
 * This implements configuration only: no event records or media readiness
 * are invented. Geometry (C4/CDW12=32) and other selectors still fail.
 * Page alignment and a 65536-entry maximum conservatively bound the
 * modeled configuration; wider hardware support has not been established. */
static uint16_t titania_event_admin(NvmeCtrl *n, NvmeRequest *req)
{
    ProsperoTitaniaF0 *s = PROSPERO_TITANIA_F0(n);
    NvmeCmd *cmd = &req->cmd;
    uint64_t addr = le32_to_cpu(cmd->cdw13) |
                    ((uint64_t)le32_to_cpu(cmd->cdw14) << 32);
    uint32_t selector = le32_to_cpu(cmd->cdw12);
    uint32_t entries = le32_to_cpu(cmd->cdw15);

    if (cmd->opcode != 0xc4 || (selector != 0x43 && selector != 0x44)) {
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
    if (cmd->nsid || cmd->cdw10 || cmd->cdw11 ||
        cmd->mptr || cmd->dptr.prp1 || cmd->dptr.prp2 || (addr & 0xfff)) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    if (selector == 0x43) {
        /* Bound this model to the 65536-entry native configuration. The
         * address is in device shared memory, not a host pointer or PRP. */
        if (entries > 0x10000 || (!entries != !addr)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
        s->event_table = addr;
        s->event_entries = entries;
        qemu_log_mask(LOG_UNIMP, "prospero-titania-f0: event table "
                      "address=0x%" PRIx64 " entries=%u\n", addr, entries);
        return NVME_SUCCESS;
    }
    if (entries) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    s->event_buffer = addr;
    qemu_log_mask(LOG_UNIMP, "prospero-titania-f0: event buffer %s "
                  "address=0x%" PRIx64 "\n", addr ? "registered" : "unregistered", addr);
    return NVME_SUCCESS;
}

static uint16_t titania_vendor_admin(NvmeCtrl *n, NvmeRequest *req)
{
    NvmeCmd *cmd = &req->cmd;
    ProsperoTitaniaF0 *s = PROSPERO_TITANIA_F0(n);
    uint16_t status = s->native_ftl.metadata &&
                      (cmd->opcode == 0xc8 ||
                       (cmd->opcode == 0xc4 && le32_to_cpu(cmd->cdw12) == 0x32)) ?
                      titania_ftl_admin(&s->native_ftl, req) :
                      cmd->opcode == 0xc0 ?
                      openfw_nand_admin(&s->openfw, req) :
                      titania_event_admin(n, req);

    /* Record actual command fields and the model's unshifted NVMe status.
     * The common NVMe queue path adds the phase bit and delivers the CQE.
     * In particular, do not infer NAND operation CDW13 from CDW12 alone. */
    qemu_log_mask(LOG_UNIMP, "prospero-titania-f0: vendor-admin "
                  "sqid=%u cid=%u opc=%02x flags=%02x nsid=%08x "
                  "cdw10=%08x cdw11=%08x cdw12=%08x cdw13=%08x "
                  "cdw14=%08x cdw15=%08x status=%04x\n",
                  req->sq->sqid, le16_to_cpu(cmd->cid), cmd->opcode,
                  cmd->flags, le32_to_cpu(cmd->nsid),
                  le32_to_cpu(cmd->cdw10), le32_to_cpu(cmd->cdw11),
                  le32_to_cpu(cmd->cdw12), le32_to_cpu(cmd->cdw13),
                  le32_to_cpu(cmd->cdw14), le32_to_cpu(cmd->cdw15), status);
    return status;
}

static void titania_vendor_reset(NvmeCtrl *n)
{
    titania_ftl_transport_stop(&PROSPERO_TITANIA_F0(n)->native_ftl);
    PROSPERO_TITANIA_F0(n)->event_buffer = 0;
    PROSPERO_TITANIA_F0(n)->event_table = 0;
    PROSPERO_TITANIA_F0(n)->event_entries = 0;
    openfw_nand_reset(&PROSPERO_TITANIA_F0(n)->openfw);
}

static void titania_vendor_shutdown(NvmeCtrl *n)
{
    titania_ftl_transport_stop(&PROSPERO_TITANIA_F0(n)->native_ftl);
    openfw_nand_shutdown(&PROSPERO_TITANIA_F0(n)->openfw);
}

static void rc_set_irq(void *opaque, int irq, int level)
{
    /* Interrupts of the RCx1 hierarchy are not routed (none is known). */
}

static int rc_map_irq(PCIDevice *d, int pin)
{
    return 0;
}

/* Device addressed by the window, and its register; NULL if none. */
static PCIDevice *rc_target(ProsperoTitaniaF0 *s, uint32_t addr, uint32_t *reg)
{
    PCIDevice *pd = PCI_DEVICE(s);
    uint32_t target = pci_get_long(pd->config + RC_TARGET);
    uint32_t type = pci_get_long(pd->config + RC_TYPE) & 0x1f;
    uint8_t bus = target >> 24, devfn = (target >> 16) & 0xff;
    PCIDevice *d = NULL;

    *reg = (target & 0xf80) | (addr & 0x7f);
    if (type == TLP_CFG0) {
        d = s->rc_bus->devices[devfn];      /* the link partner's bus */
    } else if (type == TLP_CFG1) {
        d = pci_find_device(s->rc_bus, bus, devfn);
    }
    if (s->reported < 16) {
        s->reported++;
        qemu_log_mask(LOG_UNIMP, "prospero-titania-f0: rcx1 CFG%d %02x:%02x.%x"
                      "+0x%03x%s\n", type == TLP_CFG0 ? 0 : 1, bus,
                      PCI_SLOT(devfn), PCI_FUNC(devfn), *reg,
                      d ? "" : " (no function)");
    }
    return d;
}

static uint32_t (*titania_parent_config_read)(PCIDevice *, uint32_t, int);
static void (*titania_parent_config_write)(PCIDevice *, uint32_t, uint32_t, int);
static void (*titania_parent_realize)(PCIDevice *, Error **);

static uint32_t titania_config_read(PCIDevice *pd, uint32_t addr, int len)
{
    ProsperoTitaniaF0 *s = PROSPERO_TITANIA_F0(pd);

    if (addr >= RC_WINDOW && addr + len <= RC_WINDOW + RC_WINDOW_SIZE) {
        uint32_t reg;
        PCIDevice *d = rc_target(s, addr, &reg);

        if (!d) {
            return ~0u >> (32 - 8 * len);
        }
        return pci_host_config_read_common(d, reg, pci_config_size(d), len);
    }
    return titania_parent_config_read(pd, addr, len);
}

static void titania_config_write(PCIDevice *pd, uint32_t addr, uint32_t v,
                                 int len)
{
    ProsperoTitaniaF0 *s = PROSPERO_TITANIA_F0(pd);

    if (addr >= RC_WINDOW && addr + len <= RC_WINDOW + RC_WINDOW_SIZE) {
        uint32_t reg;
        PCIDevice *d = rc_target(s, addr, &reg);

        if (d) {
            pci_host_config_write_common(d, reg, pci_config_size(d), v, len);
        }
        return;
    }
    titania_parent_config_write(pd, addr, v, len);
}

static void titania_realize(PCIDevice *pd, Error **errp)
{
    ERRP_GUARD();
    ProsperoTitaniaF0 *s = PROSPERO_TITANIA_F0(pd);

    titania_parent_realize(pd, errp);        /* NVMe controller, PCIe cap */
    if (*errp) {
        return;
    }
    NVME(pd)->vendor_admin = titania_vendor_admin;
    NVME(pd)->vendor_reset = titania_vendor_reset;
    NVME(pd)->vendor_shutdown = titania_vendor_shutdown;
    titania_ftl_realize(&s->native_ftl, NVME(pd), errp);
    if (*errp) {
        return;
    }
    if (s->native_ftl.metadata) {
        NVME(pd)->embedded_admin = titania_ftl_identify;
        NVME(pd)->embedded_io = titania_ftl_io;
        NVME(pd)->cse.acs[0xc8] = cpu_to_le32(NVME_CMD_EFF_CSUPP);
    }
    openfw_nand_realize(&s->openfw, pd, errp);
    if (*errp) {
        return;
    }
    if (s->openfw.enabled) {
        NVME(pd)->cse.acs[0xc0] = cpu_to_le32(NVME_CMD_EFF_CSUPP);
    }
    NVME(pd)->cse.acs[0xc4] = cpu_to_le32(NVME_CMD_EFF_CSUPP);
    object_property_add_uint64_ptr(OBJECT(pd), "event-buffer-address",
                                   &s->event_buffer, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(OBJECT(pd), "event-table-address",
                                   &s->event_table, OBJ_PROP_FLAG_READ);
    object_property_add_uint32_ptr(OBJECT(pd), "event-table-entries",
                                   &s->event_entries, OBJ_PROP_FLAG_READ);
    pci_config_set_vendor_id(pd->config, 0x104d);
    pci_config_set_device_id(pd->config, 0x90eb);
    pci_config_set_class(pd->config, 0x0180);
    pci_config_set_prog_interface(pd->config, 0);
    pcie_ari_init(pd, 0x100);
    /* The window registers are plain read/write configuration words. */
    pci_set_long(pd->wmask + RC_TARGET, 0xffffffff);
    pci_set_long(pd->wmask + RC_TYPE, 0xffffffff);

    memory_region_init(&s->rc_mem, OBJECT(s), "titania-rcx1-mem", UINT64_MAX);
    memory_region_init(&s->rc_io, OBJECT(s), "titania-rcx1-io", 0x10000);
    s->rc_host = PCI_HOST_BRIDGE(qdev_new(TYPE_TITANIA_RCX1_HOST));
    object_property_add_child(OBJECT(s), "rcx1-host", OBJECT(s->rc_host));
    s->rc_bus = pci_root_bus_new(DEVICE(s->rc_host), "titania-rcx1",
                                 &s->rc_mem, &s->rc_io, 0, TYPE_PCIE_BUS);
    s->rc_host->bus = s->rc_bus;
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->rc_host), errp)) {
        return;
    }
    s->rc_bus->flags |= PCI_BUS_EXTENDED_CONFIG_SPACE;
    pci_bus_irqs(s->rc_bus, rc_set_irq, s, PCI_NUM_PINS);
    pci_bus_map_irqs(s->rc_bus, rc_map_irq);
}


/* Queue state of an enabled controller (QEMU patch 0015). */
static bool nvme_queue_blob_bounded(void *opaque, int version_id)
{
    NvmeCtrl *n = opaque;

    /*
     * The NMG1 encoding has 16-bit queue and queued-event counts, and
     * an 8-bit outstanding AER count. Even at their maxima the packed
     * header, 25-byte CQ, 22-byte SQ and 4-byte event records fit here.
     * Check before VMState allocates the incoming variable-size field.
     */
    return n->mig_blob_len <= 4 * MiB;
}

static bool nvme_queues_pre_save(void *opaque, Error **errp)
{
    if (!nvme_mig_pre_save(opaque, errp)) {
        return false;
    }
    if (!nvme_queue_blob_bounded(opaque, 1)) {
        nvme_mig_post_save(opaque);
        error_setg(errp, "nvme: checkpoint queue state exceeds 4 MiB");
        return false;
    }
    return true;
}

static const VMStateDescription vmstate_titania_f0_queues = {
    .name = TYPE_PROSPERO_TITANIA_F0 "/nvme-queues",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = nvme_mig_needed,
    .pre_save_errp = nvme_queues_pre_save,
    .post_save = nvme_mig_post_save,
    .post_load_errp = nvme_mig_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_blob_len, NvmeCtrl),
        VMSTATE_VALIDATE("nvme-queue-blob-size", nvme_queue_blob_bounded),
        VMSTATE_VBUFFER_ALLOC_UINT32(mig_blob, NvmeCtrl, 0, NULL,
                                     mig_blob_len),
        VMSTATE_END_OF_LIST()
    },
};

static bool titania_event_buffer_needed(void *opaque)
{
    ProsperoTitaniaF0 *s = opaque;
    return s->event_buffer || s->event_table || s->event_entries;
}

static const VMStateDescription vmstate_titania_events = {
    .name = TYPE_PROSPERO_TITANIA_F0 "/event-buffer",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = titania_event_buffer_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(event_buffer, ProsperoTitaniaF0),
        VMSTATE_UINT64(event_table, ProsperoTitaniaF0),
        VMSTATE_UINT32(event_entries, ProsperoTitaniaF0),
        VMSTATE_END_OF_LIST()
    },
};

static bool titania_openfw_needed(void *opaque)
{
    return ((ProsperoTitaniaF0 *)opaque)->openfw.enabled;
}

static const VMStateDescription vmstate_titania_openfw = {
    .name = TYPE_PROSPERO_TITANIA_F0 "/openfw-nand",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = titania_openfw_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(openfw, ProsperoTitaniaF0, 0,
                       vmstate_openfw_nand, OpenFwNand),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_titania_f0 = {
    .name = TYPE_PROSPERO_TITANIA_F0,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NvmeCtrl),
        VMSTATE_MSIX(parent_obj, NvmeCtrl),
        VMSTATE_BUFFER_UNSAFE(bar, NvmeCtrl, 1, sizeof(NvmeBar)),
        VMSTATE_STRUCT(native_ftl, ProsperoTitaniaF0, 2,
                       vmstate_titania_native_ftl, TitaniaFtl),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_titania_f0_queues,
        &vmstate_titania_events,
        &vmstate_titania_openfw,
        NULL
    },
};

static const Property titania_props[] = {
    DEFINE_PROP_DRIVE("native-ftl-metadata", ProsperoTitaniaF0, native_ftl.metadata),
    DEFINE_PROP_BOOL("openfw-nand", ProsperoTitaniaF0, openfw.enabled, false),
    DEFINE_PROP_UINT32("openfw-page-size", ProsperoTitaniaF0, openfw.page_size, 2048),
    DEFINE_PROP_UINT32("openfw-erase-pages", ProsperoTitaniaF0, openfw.erase_pages, 64),
};

static ResettablePhases titania_parent_phases;

static void titania_reset_hold(Object *obj, ResetType type)
{
    if (titania_parent_phases.hold) {
        titania_parent_phases.hold(obj, type);
    }
    /* Device/system reset revokes the mount; CC.EN transport disable doesn't. */
    titania_ftl_reset(&PROSPERO_TITANIA_F0(obj)->native_ftl);
}

static void titania_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    titania_parent_realize = k->realize;
    titania_parent_config_read = k->config_read;
    titania_parent_config_write = k->config_write;
    k->realize = titania_realize;
    k->config_read = titania_config_read;
    k->config_write = titania_config_write;
    k->class_id = 0x0180;
    dc->vmsd = &vmstate_titania_f0;
    resettable_class_set_parent_phases(rc, NULL, titania_reset_hold, NULL,
                                       &titania_parent_phases);
    dc->desc = "Prospero Titania function 0 (NVMe controller, RCx1 window)";
    dc->user_creatable = false;
    device_class_set_props(dc, titania_props);
}

/* Host-bridge object owning the RCx1 root bus; it has no host registers. */
static void rcx1_host_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Prospero Titania RCx1 hierarchy (no host registers)";
    dc->user_creatable = false;
}

static const TypeInfo rcx1_host_info = {
    .name = TYPE_TITANIA_RCX1_HOST,
    .parent = TYPE_PCI_HOST_BRIDGE,
    .class_init = rcx1_host_class_init,
};

static const TypeInfo titania_f0_info = {
    .name = TYPE_PROSPERO_TITANIA_F0,
    .parent = TYPE_NVME,
    .instance_size = sizeof(ProsperoTitaniaF0),
    .class_init = titania_class_init,
};

/*
 * Salina upstream switch port (104d:910d), the device pcist_load looks
 * for on RCx1 bus 1.
 */
static void salina_usp_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->vendor_id = 0x104d;
    k->device_id = 0x910d;
    dc->desc = "Prospero Salina upstream switch port";
    dc->user_creatable = false;
}

static const TypeInfo salina_usp_info = {
    .name = "prospero-salina-usp",
    .parent = "x3130-upstream",
    .class_init = salina_usp_class_init,
};

/*
 * Microchip Switchtec_x28 (11f8:4028, class 068000) at 40:00.15 (devfn 0x15).
 * The 07.00 kernel's nvme driver attaches it as nvme1 with BAR0 = Switchtec
 * GAS (NTB partition config at 0x10000/0x14000) and BAR4 = NVMe registers.
 * MSI-X is placed on BAR2 so it does not collide with BAR0 or BAR4.
 */
OBJECT_DECLARE_SIMPLE_TYPE(ProsperoSwitchtec, PROSPERO_SWITCHTEC)

struct ProsperoSwitchtec {
    NvmeCtrl parent_obj;
    MemoryRegion gas_iomem;
    uint32_t part_op;
    uint32_t part_status;
};

static void (*switchtec_parent_realize)(PCIDevice *pd, Error **errp);
static ResettablePhases switchtec_parent_phases;

#define SWITCHTEC_GAS_SIZE      0x100000u
#define SWITCHTEC_NTB_INFO      0x10000u
#define SWITCHTEC_PART_CFG0     0x14000u
#define SWITCHTEC_PART_STATUS_IDLE 1u
#define SWITCHTEC_PART_STATUS_DONE 2u

static uint64_t switchtec_gas_read(void *opaque, hwaddr addr, unsigned size)
{
    ProsperoSwitchtec *s = PROSPERO_SWITCHTEC(opaque);
    uint64_t val = 0;

    if (addr >= SWITCHTEC_NTB_INFO && addr < SWITCHTEC_NTB_INFO + 0x10) {
        uint32_t off = addr - SWITCHTEC_NTB_INFO;
        uint32_t req_id = pci_requester_id(PCI_DEVICE(s));
        uint8_t ntb_info[16] = {
            2,                          /* +0x00: partition_count */
            0,                          /* +0x01: partition_id */
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            (uint8_t)(req_id & 0xff),   /* +0x0c: requester_id lo */
            (uint8_t)(req_id >> 8),     /* +0x0d: requester_id hi */
            0, 0,
        };
        for (unsigned i = 0; i < size && off + i < sizeof(ntb_info); i++) {
            val |= (uint64_t)ntb_info[off + i] << (8 * i);
        }
        return val;
    }
    if (addr >= SWITCHTEC_PART_CFG0 && addr < SWITCHTEC_PART_CFG0 + 0x2000) {
        uint32_t off = addr - SWITCHTEC_PART_CFG0;
        switch (off) {
        case 0x00:
            return s->part_status;
        case 0x04:
            return s->part_op;
        case 0x1c:
            return 2;                   /* vep_count >= 2 */
        default:
            return 0;
        }
    }
    return 0;
}

static void switchtec_gas_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    ProsperoSwitchtec *s = PROSPERO_SWITCHTEC(opaque);

    if (addr == SWITCHTEC_PART_CFG0 + 0x04) {
        s->part_op = (uint32_t)val;
        /* Kernel switchtec_ntb_part_op (0xffffffff80922052, 0xffffffff8092216b):
         * op=1 (lock) expects status=2; op=2 (commit/unlock) expects status=1. */
        s->part_status = (s->part_op == 2) ? SWITCHTEC_PART_STATUS_IDLE
                                           : SWITCHTEC_PART_STATUS_DONE;
    }
}

static const MemoryRegionOps switchtec_gas_ops = {
    .read = switchtec_gas_read,
    .write = switchtec_gas_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void switchtec_realize(PCIDevice *pd, Error **errp)
{
    ERRP_GUARD();
    ProsperoSwitchtec *s = PROSPERO_SWITCHTEC(pd);
    NvmeCtrl *n = NVME(pd);
    uint16_t qsize = n->params.msix_qsize;
    uint32_t msix_table_off = (uint32_t)memory_region_size(&n->iomem);
    uint32_t msix_pba_off = msix_table_off +
        QEMU_ALIGN_UP(qsize * PCI_MSIX_ENTRY_SIZE, 0x1000);

    switchtec_parent_realize(pd, errp);
    if (*errp) {
        return;
    }
    msix_table_off = (uint32_t)memory_region_size(&n->iomem);
    msix_pba_off = msix_table_off +
        QEMU_ALIGN_UP(qsize * PCI_MSIX_ENTRY_SIZE, 0x1000);

    pci_config_set_vendor_id(pd->config, 0x11f8);
    pci_config_set_device_id(pd->config, 0x4028);
    pci_config_set_class(pd->config, 0x0680);
    pci_config_set_prog_interface(pd->config, 0);
    pcie_ari_init(pd, 0x100);

    s->part_status = SWITCHTEC_PART_STATUS_DONE;
    msix_uninit(pd, &n->bar0, &n->bar0);
    pd->io_regions[0].size = 0;

    memory_region_init_io(&s->gas_iomem, OBJECT(s), &switchtec_gas_ops, s,
                          "prospero-switchtec-gas", SWITCHTEC_GAS_SIZE);
    pci_register_bar(pd, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->gas_iomem);
    pci_register_bar(pd, 4, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &n->bar0);
    if (msix_init(pd, qsize, &n->bar0, 4, msix_table_off,
                  &n->bar0, 4, msix_pba_off, 0, errp) < 0) {
        return;
    }
}

static void switchtec_reset_hold(Object *obj, ResetType type)
{
    ProsperoSwitchtec *s = PROSPERO_SWITCHTEC(obj);

    if (switchtec_parent_phases.hold) {
        switchtec_parent_phases.hold(obj, type);
    }
    s->part_op = 0;
    s->part_status = SWITCHTEC_PART_STATUS_DONE;
}

/* Reuse the existing quiescent NVMe serialization, including its refusal
 * to save outstanding DMA. The GAS partition words are separate state. */
static const VMStateDescription vmstate_switchtec_queues = {
    .name = TYPE_PROSPERO_SWITCHTEC "/nvme-queues",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = nvme_mig_needed,
    .pre_save_errp = nvme_queues_pre_save,
    .post_save = nvme_mig_post_save,
    .post_load_errp = nvme_mig_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_blob_len, NvmeCtrl),
        VMSTATE_VALIDATE("nvme-queue-blob-size", nvme_queue_blob_bounded),
        VMSTATE_VBUFFER_ALLOC_UINT32(mig_blob, NvmeCtrl, 0, NULL, mig_blob_len),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_switchtec = {
    .name = TYPE_PROSPERO_SWITCHTEC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NvmeCtrl),
        VMSTATE_MSIX(parent_obj, NvmeCtrl),
        VMSTATE_BUFFER_UNSAFE(bar, NvmeCtrl, 1, sizeof(NvmeBar)),
        /* NvmeCtrl is the first member, so these offsets share the base. */
        VMSTATE_UINT32(part_op, ProsperoSwitchtec),
        VMSTATE_UINT32(part_status, ProsperoSwitchtec),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_switchtec_queues,
        NULL
    },
};

static void switchtec_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    switchtec_parent_realize = k->realize;
    k->realize = switchtec_realize;
    k->class_id = 0x0680;
    dc->vmsd = &vmstate_switchtec;
    resettable_class_set_parent_phases(rc, NULL, switchtec_reset_hold, NULL,
                                       &switchtec_parent_phases);
    dc->desc = "Prospero Switchtec_x28 (BAR0 GAS, BAR4 NVMe+MSI-X)";
    dc->user_creatable = false;
}

static const TypeInfo switchtec_info = {
    .name = TYPE_PROSPERO_SWITCHTEC,
    .parent = TYPE_NVME,
    .instance_size = sizeof(ProsperoSwitchtec),
    .class_init = switchtec_class_init,
};

static void titania_register(void)
{
    type_register_static(&rcx1_host_info);
    type_register_static(&titania_f0_info);
    type_register_static(&salina_usp_info);
    type_register_static(&switchtec_info);
}
type_init(titania_register)

PCIDevice *prospero_titania_f0_create(Object *owner, PCIBus *bus)
{
    PCIDevice *f0 = pci_new_multifunction(PCI_DEVFN(0, 0),
                                          TYPE_PROSPERO_TITANIA_F0);
    PCIDevice *usp;
    BlockBackend *blk = blk_by_name("titania-nvme");

    qdev_prop_set_string(DEVICE(f0), "serial", "PROSPERO-TITANIA");
    qdev_prop_set_bit(DEVICE(f0), "msix-exclusive-bar", true);
    if (blk) {
        qdev_prop_set_drive_err(DEVICE(f0), "drive", blk, &error_fatal);
    }

    object_property_add_child(owner, "prospero-titania-f0", OBJECT(f0));
    pci_realize_and_unref(f0, bus, &error_fatal);

    usp = pci_new(PCI_DEVFN(0, 0), "prospero-salina-usp");
    object_property_add_child(owner, "prospero-salina-usp", OBJECT(usp));
    pci_realize_and_unref(usp, PROSPERO_TITANIA_F0(f0)->rc_bus, &error_fatal);
    return f0;
}

PCIDevice *prospero_switchtec_create(Object *owner, PCIBus *bus)
{
    PCIDevice *d = pci_new_multifunction(0x15, TYPE_PROSPERO_SWITCHTEC);
    BlockBackend *blk = blk_by_name("switchtec-nvme");

    qdev_prop_set_string(DEVICE(d), "serial", "PROSPERO-SWITCHTEC");
    qdev_prop_set_bit(DEVICE(d), "msix-exclusive-bar", false);
    qdev_prop_set_uint16(DEVICE(d), "msix_qsize", 16);
    qdev_prop_set_uint32(DEVICE(d), "max_ioqpairs", 15);
    if (blk) {
        qdev_prop_set_drive_err(DEVICE(d), "drive", blk, &error_fatal);
    }
    object_property_add_child(owner, "prospero-titania-f15", OBJECT(d));
    pci_realize_and_unref(d, bus, &error_fatal);
    return d;
}
