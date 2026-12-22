/*
 * Prospero PCI fabric: the bus/device/function placement the 07.00
 * kernel accepts, with AMD bridge functions.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - device_probe_child (80503810) refuses to probe any child of a "pci"
 *    bus unless 80875270 accepts it; that function returns true for the
 *    bus:slot.function list at 817021e0
 *      00:00.0 00:00.2 00:01.0 00:01.1 00:08.0 00:08.1 00:18.0-7 20:00.0-6
 *    or for a (BDF, vendor, device, class, subclass) entry of the bus-0x40
 *    table at 81702230 (Sony 104d functions and add-in parts);
 *  - otherwise device_probe_child returns ENXIO and the function is
 *    reported "(no driver attached)" without any driver being tried;
 *  - pcist_load (806dd770) panics "Not found soc pci bridge" unless a
 *    1022:13df or 1022:13e4 function exists, then requires Titania
 *    function 0 (104d:90eb, "Not found titania f0").
 * Bus 0x20 with seven functions behind 00:08.1 is the AMD APU internal
 * GPP bridge arrangement (GPU at 00.0); bus 0x40 (Sony functions) hangs
 * off the other GPP bridge, 00:01.1.
 *
 * What is modelled:
 *  - 00:01.0, 00:08.0  host-bridge functions (class 0600, no BARs);
 *  - 00:01.1           PCIe root port 1022:13e4 ("soc pci bridge");
 *  - 00:08.1           PCIe root port, vendor 1022, device ID unknown;
 *  - bus numbers: firmware state.  SeaBIOS numbers secondaries 1 and 2;
 *    the laboratory loader (prospero/boot/loader.S) sets 0x40 and 0x20
 *    for 01.1 and 08.1 before the kernel runs.
 * Unknown: the device IDs of 01.0/08.0/08.1, and which of 13df/13e4 is
 * this part (the kernel accepts either).  No kernel code examined so far
 * reads the unknown IDs.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pcie.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoHostb, PROSPERO_HOSTB)

struct ProsperoHostb {
    PCIDevice parent_obj;
    uint16_t device_id;
};

static void prospero_hostb_realize(PCIDevice *pd, Error **errp)
{
    ProsperoHostb *s = PROSPERO_HOSTB(pd);

    pci_config_set_device_id(pd->config, s->device_id);
}

static const Property prospero_hostb_props[] = {
    DEFINE_PROP_UINT16("device-id", ProsperoHostb, device_id, 0x1632),
};

static const VMStateDescription vmstate_prospero_hostb = {
    .name = TYPE_PROSPERO_HOSTB,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoHostb),
        VMSTATE_END_OF_LIST()
    },
};

static void prospero_hostb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = prospero_hostb_realize;
    k->vendor_id = PCI_VENDOR_ID_AMD;
    k->device_id = 0x1632;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->desc = "Prospero host-bridge function (ID unknown)";
    dc->vmsd = &vmstate_prospero_hostb;
    dc->user_creatable = false;
    device_class_set_props(dc, prospero_hostb_props);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static const TypeInfo prospero_hostb_info = {
    .name = TYPE_PROSPERO_HOSTB,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoHostb),
    .class_init = prospero_hostb_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

/*
 * GPP bridges are PCI Express root ports (QEMU's generic root port with
 * AMD identity): the kernel needs ARI forwarding on the bus-0x40 port,
 * and the generic port advertises it (pcie_cap_arifwd_init).
 */
static void prospero_gpp_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->vendor_id = PCI_VENDOR_ID_AMD;
    k->device_id = (uintptr_t)data;
    dc->desc = "Prospero GPP root port";
    dc->user_creatable = false;
}

static const TypeInfo prospero_gpp_soc_info = {
    .name = TYPE_PROSPERO_GPP_SOC,
    .parent = "pcie-root-port",
    .class_init = prospero_gpp_class_init,
    .class_data = (void *)(uintptr_t)0x13e4,
};

/* Device ID of 00:08.1 is not known; 0x0000 marks it as such. */
static const TypeInfo prospero_gpp_gfx_info = {
    .name = TYPE_PROSPERO_GPP_GFX,
    .parent = "pcie-root-port",
    .class_init = prospero_gpp_class_init,
    .class_data = (void *)(uintptr_t)0x0000,
};

/*
 * A PCI function with an identity and nothing else (no BARs, no
 * capabilities): used where the kernel needs a function to exist and no
 * register contract has been established yet.
 */
OBJECT_DECLARE_SIMPLE_TYPE(ProsperoPciFn, PROSPERO_PCIFN)

struct ProsperoPciFn {
    PCIDevice parent_obj;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t class_code;
    uint8_t revision;
    uint8_t ari_next;
};

/* Shared by the conventional and the PCIe type (same instance layout). */
static void prospero_pcifn_realize(PCIDevice *pd, Error **errp)
{
    ProsperoPciFn *s = container_of(pd, ProsperoPciFn, parent_obj);

    pci_config_set_vendor_id(pd->config, s->vendor_id);
    pci_config_set_device_id(pd->config, s->device_id);
    pci_config_set_class(pd->config, s->class_code >> 8);
    pci_config_set_prog_interface(pd->config, s->class_code & 0xff);
    pci_config_set_revision(pd->config, s->revision);
}

static const Property prospero_pcifn_props[] = {
    DEFINE_PROP_UINT16("vendor-id", ProsperoPciFn, vendor_id, 0),
    DEFINE_PROP_UINT16("device-id", ProsperoPciFn, device_id, 0),
    DEFINE_PROP_UINT32("class-code", ProsperoPciFn, class_code, 0),
    DEFINE_PROP_UINT8("revision", ProsperoPciFn, revision, 0),
    DEFINE_PROP_UINT8("ari-next", ProsperoPciFn, ari_next, 0),
};

static const VMStateDescription vmstate_prospero_pcifn = {
    .name = TYPE_PROSPERO_PCIFN,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoPciFn),
        VMSTATE_END_OF_LIST()
    },
};

static void prospero_pcifn_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = prospero_pcifn_realize;
    dc->desc = "Prospero PCI function (identity only)";
    dc->vmsd = &vmstate_prospero_pcifn;
    dc->user_creatable = false;
    device_class_set_props(dc, prospero_pcifn_props);
}

static const TypeInfo prospero_pcifn_info = {
    .name = TYPE_PROSPERO_PCIFN,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoPciFn),
    .class_init = prospero_pcifn_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

/* The same, as a PCI Express endpoint with an ARI capability at 0x100. */
static void prospero_pciefn_realize(PCIDevice *pd, Error **errp)
{
    ProsperoPciFn *s = container_of(pd, ProsperoPciFn, parent_obj);

    prospero_pcifn_realize(pd, errp);
    if (pcie_endpoint_cap_init(pd, 0x80) < 0) {
        error_setg(errp, "prospero: PCIe capability");
        return;
    }
    pcie_ari_init(pd, 0x100);
    pci_set_long(pd->config + 0x100 + PCI_ARI_CAP, (uint32_t)s->ari_next << 8);
}

static void prospero_pciefn_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = prospero_pciefn_realize;
    dc->desc = "Prospero PCIe function (identity, PCIe and ARI only)";
    dc->vmsd = &vmstate_prospero_pcifn;
    dc->user_creatable = false;
    device_class_set_props(dc, prospero_pcifn_props);
}

static const TypeInfo prospero_pciefn_info = {
    .name = TYPE_PROSPERO_PCIE_FN,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoPciFn),
    .class_init = prospero_pciefn_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

PCIDevice *prospero_pcifn_create(Object *owner, const char *name, PCIBus *bus,
                                 int devfn, uint16_t vendor, uint16_t device,
                                 uint32_t class_code, bool pcie)
{
    const char *type = pcie ? TYPE_PROSPERO_PCIE_FN : TYPE_PROSPERO_PCIFN;
    PCIDevice *d = pci_new_multifunction(devfn, type);

    qdev_prop_set_uint16(DEVICE(d), "vendor-id", vendor);
    qdev_prop_set_uint16(DEVICE(d), "device-id", device);
    qdev_prop_set_uint32(DEVICE(d), "class-code", class_code);
    object_property_add_child(owner, name, OBJECT(d));
    pci_realize_and_unref(d, bus, &error_fatal);
    return d;
}

static void prospero_fabric_register(void)
{
    type_register_static(&prospero_pcifn_info);
    type_register_static(&prospero_hostb_info);
    type_register_static(&prospero_gpp_soc_info);
    type_register_static(&prospero_gpp_gfx_info);
    type_register_static(&prospero_pciefn_info);
}
type_init(prospero_fabric_register)

static PCIBus *gpp_create(Object *owner, PCIBus *root, int slot,
                          const char *gpp_type, uint8_t chassis,
                          const char *hb_name, const char *gpp_name)
{
    PCIDevice *hostb, *gpp;

    hostb = pci_new_multifunction(PCI_DEVFN(slot, 0), TYPE_PROSPERO_HOSTB);
    object_property_add_child(owner, hb_name, OBJECT(hostb));
    pci_realize_and_unref(hostb, root, &error_fatal);

    gpp = pci_new_multifunction(PCI_DEVFN(slot, 1), gpp_type);
    qdev_prop_set_uint8(DEVICE(gpp), "chassis", chassis);
    qdev_prop_set_uint16(DEVICE(gpp), "slot", 0);
    object_property_add_child(owner, gpp_name, OBJECT(gpp));
    pci_realize_and_unref(gpp, root, &error_fatal);
    return pci_bridge_get_sec_bus(PCI_BRIDGE(gpp));
}

void prospero_fabric_create(Object *owner, PCIBus *root, PCIBus **soc_bus,
                            PCIBus **gpu_bus)
{
    *soc_bus = gpp_create(owner, root, 1, TYPE_PROSPERO_GPP_SOC, 1,
                          "prospero-hostb-01.0", "prospero-gpp-01.1");
    *gpu_bus = gpp_create(owner, root, 8, TYPE_PROSPERO_GPP_GFX, 2,
                          "prospero-hostb-08.0", "prospero-gpp-08.1");
}
