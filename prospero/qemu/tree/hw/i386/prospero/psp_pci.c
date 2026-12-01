/*
 * Prospero PSP PCI function (20:00.2, 1022:13ec, "Oberon PSP").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - driver "sbl" (driver_t 820b6ed8, bus "pci") probes 1022:13ec
 *    ("Oberon PSP", 806708d0); its attach (80670a40) initialises the
 *    SblDrv locks, enables bus mastering and allocates memory rid 0x18
 *    (BAR2).  Without the function, later SBL users take an
 *    uninitialised "SblDrvHdlrSx" (page fault in sx_xlock);
 *  - the early-boot mailbox helper uses the constant physical address
 *    0xfdc10570 (808c4580) before any PCI enumeration, which is CMDRESP
 *    of the AMD PSP mailbox (Linux ccp: cmdresp_reg 0x10570) in a BAR2
 *    based at 0xfdc00000.  Boot firmware therefore leaves BAR2 there; the
 *    laboratory loader does the same (prospero/boot/loader.S).
 *  - 20:00.2 is in the kernel's PCI whitelist (817021e0).
 *
 * BAR2 is a 1 MiB container (size not known; it must at least reach
 * 0x10578) with the existing C2P mailbox model (psp.c) at 0x10000.  The
 * rest of the BAR is not modelled: accesses are reported (bounded) and
 * read 0.  One MSI vector is offered; the SBL model raises it when it
 * posts a reply (prospero_psp_pci_notify, see sbl_hle.c).
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

#define PSP_BAR2_SIZE   (1 * MiB)
#define PSP_MBOX_OFFSET 0x10000

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoPspPci, PROSPERO_PSP_PCI)

struct ProsperoPspPci {
    PCIDevice parent_obj;
    MemoryRegion bar2;
    MemoryRegion rest;
    SysBusDevice *mbox;
    uint32_t reported;
};

static uint64_t rest_read(void *opaque, hwaddr addr, unsigned size)
{
    ProsperoPspPci *s = opaque;

    if (s->reported++ < 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-psp-pci: read BAR2+0x%05" HWADDR_PRIx
                      " (not modelled)\n", addr);
    }
    return 0;
}

static void rest_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    ProsperoPspPci *s = opaque;

    if (s->reported++ < 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-psp-pci: write BAR2+0x%05" HWADDR_PRIx
                      " = 0x%" PRIx64 " (not modelled)\n", addr, v);
    }
}

static const MemoryRegionOps rest_ops = {
    .read = rest_read,
    .write = rest_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void psp_pci_realize(PCIDevice *pd, Error **errp)
{
    ProsperoPspPci *s = PROSPERO_PSP_PCI(pd);

    memory_region_init(&s->bar2, OBJECT(s), "prospero-psp-bar2", PSP_BAR2_SIZE);
    memory_region_init_io(&s->rest, OBJECT(s), &rest_ops, s,
                          "prospero-psp-bar2-rest", PSP_BAR2_SIZE);
    memory_region_add_subregion_overlap(&s->bar2, 0, &s->rest, -1);
    pci_register_bar(pd, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar2);
    pci_config_set_interrupt_pin(pd->config, 1);
    if (msi_init(pd, 0, 1, true, false, errp) < 0) {
        return;
    }
}

static const VMStateDescription vmstate_psp_pci = {
    .name = TYPE_PROSPERO_PSP_PCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoPspPci),
        VMSTATE_END_OF_LIST()
    },
};

static void psp_pci_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = psp_pci_realize;
    k->vendor_id = PCI_VENDOR_ID_AMD;
    k->device_id = 0x13ec;
    k->class_id = 0x1080;           /* encryption controller, as AMD PSP/CCP */
    dc->vmsd = &vmstate_psp_pci;
    dc->desc = "Prospero PSP PCI function (BAR2 holds the C2P mailbox)";
    dc->user_creatable = false;
}

static const TypeInfo psp_pci_info = {
    .name = TYPE_PROSPERO_PSP_PCI,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoPspPci),
    .class_init = psp_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void psp_pci_register(void)
{
    type_register_static(&psp_pci_info);
}
type_init(psp_pci_register)

static ProsperoPspPci *the_psp_pci;

/* PSP -> host interrupt (MSI if enabled, else a pulse on INTA). */
void prospero_psp_pci_notify(void)
{
    PCIDevice *pd = the_psp_pci ? PCI_DEVICE(the_psp_pci) : NULL;

    if (!pd) {
        return;
    }
    if (msi_enabled(pd)) {
        msi_notify(pd, 0);
    } else {
        pci_set_irq(pd, 1);
        pci_set_irq(pd, 0);
    }
}

void prospero_psp_pci_create(Object *owner, PCIBus *bus, SysBusDevice *mbox)
{
    PCIDevice *pd = pci_new_multifunction(PCI_DEVFN(0, 2), TYPE_PROSPERO_PSP_PCI);
    ProsperoPspPci *s = PROSPERO_PSP_PCI(pd);

    object_property_add_child(owner, "prospero-psp-pci", OBJECT(pd));
    pci_realize_and_unref(pd, bus, &error_fatal);
    s->mbox = mbox;
    the_psp_pci = s;
    memory_region_add_subregion(&s->bar2, PSP_MBOX_OFFSET,
                                sysbus_mmio_get_region(mbox, 0));
}
