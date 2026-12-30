/*
 * Prospero PCI Express enhanced configuration access (ECAM).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel): pci_add_children (around 80561200) treats
 * Titania function 0 (104d:90eb) specially and panics "Error: ARI is not
 * enabled (funchigh 7)" unless Alternative Routing-ID Interpretation is
 * on for its bus; the bus-0x40 table at 81702230 lists functions up to
 * 0x16 on device 0, which only ARI can address.  ARI lives in PCIe
 * extended configuration space (offset >= 0x100), which the kernel can
 * reach only through ECAM described by an ACPI MCFG table; legacy
 * 0xcf8/0xcfc reaches 256 bytes.
 *
 * The i440FX board has no ECAM, so this device decodes one: offset
 * bits 27:20 bus, 19:12 devfn, 11:0 register, forwarded to the function
 * through the same path as 0xcf8/0xcfc (pci_host_config_*_common, limited
 * to the function's configuration space size).  Unpopulated functions read
 * all ones.  The window is published as the host bridge's MCFG
 * properties, so QEMU's ACPI builder emits the MCFG table and excludes
 * the window from PCI0._CRS.  Base and size are laboratory choices (the
 * console's ECAM base is not known): 128 MiB (buses 0-127) at 0xd0000000,
 * inside the PCI hole of the 16 GiB i440FX layout.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pcie_host.h"
#include "hw/pci-host/i440fx.h"
#include "hw/i386/prospero.h"

#define ECAM_SIZE   (128 * 1024 * 1024)

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoEcam, PROSPERO_ECAM)

struct ProsperoEcam {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    PCIBus *root;
    uint64_t base;
    uint64_t size;
    uint32_t reported;
    PCIDevice *rc;      /* the root complex, once its SMN window was used */
};

/* The first accesses are reported (bounded) to show the guest uses ECAM. */
static void ecam_note(ProsperoEcam *s, hwaddr addr, bool write, uint64_t v)
{
    if (s->reported < 16) {
        s->reported++;
        qemu_log_mask(LOG_UNIMP, "prospero-ecam: %s %02x:%02x.%x+0x%03x = 0x%" PRIx64
                      "\n", write ? "write" : "read", (unsigned)(addr >> 20) & 0xff,
                      (unsigned)(addr >> 15) & 0x1f, (unsigned)(addr >> 12) & 7,
                      (unsigned)(addr & 0xfff), v);
    }
}

static PCIDevice *ecam_dev(ProsperoEcam *s, hwaddr addr)
{
    return pci_find_device(s->root, (addr >> 20) & 0xff, (addr >> 12) & 0xff);
}

/*
 * An access to the SMN window of the root complex (00:00.0) needs no BQL.
 * The first one takes it, finds the device and keeps it.
 */
static PCIDevice *ecam_smn(ProsperoEcam *s, hwaddr addr, unsigned size)
{
    PCIDevice *d = addr < 0x1000 ? qatomic_load_acquire(&s->rc) : NULL;

    return d && prospero_rc_smn(d, addr, size) ? d : NULL;
}

static uint64_t ecam_read(void *opaque, hwaddr addr, unsigned size)
{
    ProsperoEcam *s = opaque;
    uint32_t reg = addr & 0xfff;
    PCIDevice *d = ecam_smn(s, addr, size);

    if (d) {
        return d->config_read(d, reg, size);
    }
    BQL_LOCK_GUARD();
    d = ecam_dev(s, addr);
    if (d && addr < 0x1000 && prospero_rc_smn(d, reg, size)) {
        qatomic_store_release(&s->rc, d);
    }

    uint64_t v = ~0ULL >> (64 - 8 * size);

    if (d && reg + size <= pci_config_size(d)) {
        v = pci_host_config_read_common(d, reg, pci_config_size(d), size);
    }
    ecam_note(s, addr, false, v);
    return v;
}

static void ecam_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    ProsperoEcam *s = opaque;
    uint32_t reg = addr & 0xfff;
    PCIDevice *d = ecam_smn(s, addr, size);

    if (d) {
        d->config_write(d, reg, v, size);
        return;
    }
    BQL_LOCK_GUARD();
    d = ecam_dev(s, addr);
    ecam_note(s, addr, true, v);
    if (d && reg + size <= pci_config_size(d)) {
        pci_host_config_write_common(d, reg, pci_config_size(d), v, size);
    }
}

static const MemoryRegionOps ecam_ops = {
    .read = ecam_read,
    .write = ecam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ecam_realize(DeviceState *dev, Error **errp)
{
    ProsperoEcam *s = PROSPERO_ECAM(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), &ecam_ops, s,
                          "prospero-ecam", ECAM_SIZE);
    memory_region_enable_lockless_io(&s->mmio);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void ecam_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ecam_realize;
    dc->desc = "Prospero PCIe ECAM decoder";
    dc->user_creatable = false;
}

static const TypeInfo ecam_info = {
    .name = TYPE_PROSPERO_ECAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ProsperoEcam),
    .class_init = ecam_class_init,
};

static void ecam_register(void)
{
    type_register_static(&ecam_info);
}
type_init(ecam_register)

void prospero_ecam_create(Object *owner, PCIBus *root)
{
    DeviceState *dev = qdev_new(TYPE_PROSPERO_ECAM);
    ProsperoEcam *s = PROSPERO_ECAM(dev);
    Object *host = object_resolve_path_type("", TYPE_I440FX_PCI_HOST_BRIDGE,
                                            NULL);

    s->root = root;
    /*
     * With ECAM the root bus reaches extended configuration space; PCIe
     * buses below inherit this when they are realized, so this must run
     * before any bridge is created.
     */
    root->flags |= PCI_BUS_EXTENDED_CONFIG_SPACE;
    s->base = PROSPERO_ECAM_BASE;
    s->size = ECAM_SIZE;
    object_property_add_child(owner, "prospero-ecam", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, PROSPERO_ECAM_BASE);
    /* Read by QEMU's ACPI builder (acpi_get_mcfg) to emit MCFG. */
    object_property_add_uint64_ptr(host, PCIE_HOST_MCFG_BASE, &s->base,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(host, PCIE_HOST_MCFG_SIZE, &s->size,
                                   OBJ_PROP_FLAG_READ);
}
