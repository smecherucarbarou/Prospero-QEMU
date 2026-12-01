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
 * -drive id=titania-nvme (none: a controller without namespaces).  Sony
 * vendor commands are not known and fail as invalid opcodes.  QEMU's
 * NVMe model cannot be migrated: a checkpoint is accepted only while the
 * controller is disabled (CC.EN = 0, before the driver starts it), with
 * the PCI, MSI-X and controller register state; afterwards it is refused.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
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
};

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
static const VMStateDescription vmstate_titania_f0_queues = {
    .name = TYPE_PROSPERO_TITANIA_F0 "/nvme-queues",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = nvme_mig_needed,
    .pre_save_errp = nvme_mig_pre_save,
    .post_save = nvme_mig_post_save,
    .post_load_errp = nvme_mig_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_blob_len, NvmeCtrl),
        VMSTATE_VBUFFER_ALLOC_UINT32(mig_blob, NvmeCtrl, 0, NULL,
                                     mig_blob_len),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_titania_f0 = {
    .name = TYPE_PROSPERO_TITANIA_F0,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NvmeCtrl),
        VMSTATE_MSIX(parent_obj, NvmeCtrl),
        VMSTATE_BUFFER_UNSAFE(bar, NvmeCtrl, 1, sizeof(NvmeBar)),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_titania_f0_queues,
        NULL
    },
};

static void titania_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    titania_parent_realize = k->realize;
    titania_parent_config_read = k->config_read;
    titania_parent_config_write = k->config_write;
    k->realize = titania_realize;
    k->config_read = titania_config_read;
    k->config_write = titania_config_write;
    k->class_id = 0x0180;
    dc->vmsd = &vmstate_titania_f0;
    dc->desc = "Prospero Titania function 0 (NVMe controller, RCx1 window)";
    dc->user_creatable = false;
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

static void titania_register(void)
{
    type_register_static(&rcx1_host_info);
    type_register_static(&titania_f0_info);
    type_register_static(&salina_usp_info);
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
