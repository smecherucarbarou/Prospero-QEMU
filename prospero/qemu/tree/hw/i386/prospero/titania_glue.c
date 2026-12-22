/*
 * Prospero Titania function 1 (40:00.1): "Titania PCI Express glue".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - bus-0x40 table 81702230 lists 40:00.1 as 104d:90ec;
 *  - the PCI bus code (805586f0, "found titania pcie_glue") creates several
 *    child devices for this one function, numbered by a Sony field of the
 *    PCI device info (+0x168); pci_add_resources gives every BAR to child 0
 *    only ("special mapping for titania pcie glue");
 *  - driver "tpcie" (probe 80539230: 104d:90ec, child 0, "Titania PCI
 *    Express glue"; attach 805393c0) allocates BAR2 (rid 0x18) and BAR4
 *    (rid 0x20, "Titania Func 1 BAR 4"), builds a resource manager over
 *    BAR4 and reserves 0x1000-byte windows at BAR4 + 0x1142000/0x1143000/
 *    0x1144000;
 *  - driver "hpet_pci" (probe 80df1700: 104d:90ec, revision 1, child 2,
 *    "Titania High Precision Event Timer"; attach 80def2e0) reserves
 *    BAR4 + 0x111000, 0x400 bytes, from that manager: the HPET register
 *    block.  Without it no "HPET" event timer exists and the kernel panics
 *    "failed to find a polling timer hardware" (80564c70).
 *
 * Model (experimental): BAR2 (4 MiB) and BAR4 (32 MiB) are plain register
 * stores, first accesses logged; the BAR sizes are not known, only lower
 * bounds (BAR4 > 0x1145000).  The HPET block at BAR4 + 0x111000 is QEMU's
 * HPET model (the PC board's, also at 0xfed00000), aliased in: the
 * register layout is the standard IA-PC HPET one the FreeBSD driver
 * expects.  hpet_pci allocates MSI of this function (pci_alloc_msi, then
 * PCIB_MAP_MSI for the message): an MSI capability with 32 vectors is
 * provided (the vector count of the real function is not known).
 *
 * Interrupt router (BAR4 + 0x120200): the driver never sets the HPET's FSB
 * enable bit.  It leaves the timers level triggered on routes 18 + n, and
 * 13.20 0x2e85e0 programs this router instead: message address, base data and
 * one 5-bit message number per source at +0x218 + 4 * source.  Sources 0-7
 * are first given the HPET messages in order, then 4 (+0x228) and 6 (+0x230)
 * are overwritten for the two UARTs.  HPET timer 1 is the "hrtimer" clock
 * (0xabda70): without its interrupt no kernel high-resolution timer expires,
 * and the video codec's job scheduler waits forever.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoTitaniaGlue, PROSPERO_TITANIA_GLUE)

#define GLUE_BAR2_SIZE      (4 * MiB)
#define GLUE_BAR4_SIZE      (32 * MiB)
#define GLUE_HPET_OFF       0x111000
/*
 * M.2 expansion slot PEDET (SATA-vs-PCIe presence detect) strap in Titania
 * Func 1 BAR4 +0x115104, bit 30 (active-low): 13.20 kernel helper 0x2e7d20
 * (called by m2storage_ctrl_get_summary_info at 0x9a7e43) reads this bit and
 * treats 0 as "SATA drive attached!" (link_type = -1 -> AutoMounter 0x80f40037
 * blocking M.2 error dialog). Bit 30 = 1 models an empty retail expansion slot.
 */
#define GLUE_M2_PEDET_OFF   0x115104
#define GLUE_M2_PEDET_NONE  (1u << 30)
#define GLUE_UART0_OFF      0x1010100
#define GLUE_MSI_CTRL       0x0120200
#define GLUE_MSI_ADDR_LO    0x0120204
#define GLUE_MSI_ADDR_HI    0x0120208
#define GLUE_MSI_DATA       0x0120210
#define GLUE_MSI_SRC_VEC    0x0120218
#define GLUE_MSI_UART0_VEC  0x0120228
/* HPET timers the router serves as sources 0-3 (4 is UART0) */
#define GLUE_HPET_SOURCES   4
#define GLUE_HPET_ROUTE0    18
#define GLUE_LOG_MAX        128

struct ProsperoTitaniaGlue {
    PCIDevice parent_obj;
    MemoryRegion bar2, bar4, bar4_regs, hpet_alias, uart0_alias;
    uint8_t *store2, *store4;
    uint32_t logged;
    bool uart_irq_level;
    qemu_irq uart_irq_in;
    bool hpet_irq_level[GLUE_HPET_SOURCES];
};

/* Send the message the router holds for a source's vector register. */
static void glue_msi_route(ProsperoTitaniaGlue *s, hwaddr vec_reg)
{
    PCIDevice *pd = PCI_DEVICE(s);
    uint32_t ctrl = (uint32_t)ldl_le_p(s->store4 + GLUE_MSI_CTRL);
    uint64_t addr = (uint64_t)(uint32_t)ldl_le_p(s->store4 + GLUE_MSI_ADDR_LO) |
                    ((uint64_t)(uint32_t)ldl_le_p(s->store4 + GLUE_MSI_ADDR_HI) << 32);
    uint32_t vec = (uint32_t)ldl_le_p(s->store4 + vec_reg) & 0x1f;
    uint32_t base = (uint32_t)ldl_le_p(s->store4 + GLUE_MSI_DATA);

    if ((ctrl & 1) && addr != 0) {
        address_space_stl_le(&address_space_memory, addr, base + vec,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    } else if (msi_enabled(pd)) {
        msi_notify(pd, vec);
    }
}

static void glue_uart_irq_cb(void *opaque, int n, int level)
{
    ProsperoTitaniaGlue *s = opaque;

    if (level && !s->uart_irq_level) {
        glue_msi_route(s, GLUE_MSI_UART0_VEC);
    }
    s->uart_irq_level = (level != 0);
}

static void glue_hpet_irq_cb(void *opaque, int n, int level)
{
    ProsperoTitaniaGlue *s = opaque;

    /* The line stays high until the driver clears the timer's status bit. */
    if (level && !s->hpet_irq_level[n]) {
        glue_msi_route(s, GLUE_MSI_SRC_VEC + 4 * n);
    }
    s->hpet_irq_level[n] = (level != 0);
}

static uint64_t glue_read(ProsperoTitaniaGlue *s, uint8_t *st, int bar,
                          hwaddr a, unsigned size)
{
    uint64_t v = ldn_le_p(st + a, size);

    if (s->logged < GLUE_LOG_MAX) {
        s->logged++;
        qemu_log_mask(LOG_UNIMP, "titania-glue: BAR%d read  +0x%07" HWADDR_PRIx
                      " (%u) = 0x%" PRIx64 "\n", bar, a, size, v);
    }
    return v;
}

static void glue_write(ProsperoTitaniaGlue *s, uint8_t *st, int bar,
                       hwaddr a, uint64_t v, unsigned size)
{
    if (s->logged < GLUE_LOG_MAX) {
        s->logged++;
        qemu_log_mask(LOG_UNIMP, "titania-glue: BAR%d write +0x%07" HWADDR_PRIx
                      " (%u) = 0x%" PRIx64 "\n", bar, a, size, v);
    }
    stn_le_p(st + a, size, v);
}

static uint64_t bar2_read(void *o, hwaddr a, unsigned size)
{
    ProsperoTitaniaGlue *s = o;
    return glue_read(s, s->store2, 2, a, size);
}

static void bar2_write(void *o, hwaddr a, uint64_t v, unsigned size)
{
    ProsperoTitaniaGlue *s = o;
    glue_write(s, s->store2, 2, a, v, size);
}

static uint64_t bar4_read(void *o, hwaddr a, unsigned size)
{
    ProsperoTitaniaGlue *s = o;
    return glue_read(s, s->store4, 4, a, size);
}

static void bar4_write(void *o, hwaddr a, uint64_t v, unsigned size)
{
    ProsperoTitaniaGlue *s = o;
    glue_write(s, s->store4, 4, a, v, size);
    if (a < GLUE_M2_PEDET_OFF + 4 && a + size > GLUE_M2_PEDET_OFF) {
        uint32_t pedet = (uint32_t)ldl_le_p(s->store4 + GLUE_M2_PEDET_OFF);
        stl_le_p(s->store4 + GLUE_M2_PEDET_OFF, pedet | GLUE_M2_PEDET_NONE);
    }
}

static const MemoryRegionOps bar2_ops = {
    .read = bar2_read,
    .write = bar2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static const MemoryRegionOps bar4_ops = {
    .read = bar4_read,
    .write = bar4_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void glue_realize(PCIDevice *pd, Error **errp)
{
    ProsperoTitaniaGlue *s = PROSPERO_TITANIA_GLUE(pd);
    Object *hpet = object_resolve_path_type("", "hpet", NULL);

    s->store2 = g_malloc0(GLUE_BAR2_SIZE);
    s->store4 = g_malloc0(GLUE_BAR4_SIZE);
    stl_le_p(s->store4 + GLUE_M2_PEDET_OFF, GLUE_M2_PEDET_NONE);
    memory_region_init_io(&s->bar2, OBJECT(s), &bar2_ops, s,
                          "titania-glue-bar2", GLUE_BAR2_SIZE);
    memory_region_init(&s->bar4, OBJECT(s), "titania-glue-bar4",
                       GLUE_BAR4_SIZE);
    memory_region_init_io(&s->bar4_regs, OBJECT(s), &bar4_ops, s,
                          "titania-glue-bar4-regs", GLUE_BAR4_SIZE);
    memory_region_add_subregion_overlap(&s->bar4, 0, &s->bar4_regs, 0);
    if (hpet) {
        MemoryRegion *hr = sysbus_mmio_get_region(SYS_BUS_DEVICE(hpet), 0);

        memory_region_init_alias(&s->hpet_alias, OBJECT(s), "titania-hpet",
                                 hr, 0, memory_region_size(hr));
        memory_region_add_subregion_overlap(&s->bar4, GLUE_HPET_OFF,
                                            &s->hpet_alias, 1);
        /* The board wired these routes to the (masked) IOAPIC. */
        qemu_irq *in = qemu_allocate_irqs(glue_hpet_irq_cb, s,
                                          GLUE_HPET_SOURCES);
        for (int i = 0; i < GLUE_HPET_SOURCES; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(hpet), GLUE_HPET_ROUTE0 + i,
                               in[i]);
        }
        g_free(in);
    } else {
        warn_report("prospero: no HPET device; Titania HPET block unmapped");
    }
    {
        Object *uart = object_resolve_path_type("", TYPE_PROSPERO_TITANIA, NULL);
        if (uart) {
            MemoryRegion *ur = sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0);

            memory_region_init_alias(&s->uart0_alias, OBJECT(s), "titania-uart0",
                                     ur, 0, memory_region_size(ur));
            memory_region_add_subregion_overlap(&s->bar4, GLUE_UART0_OFF,
                                                &s->uart0_alias, 1);
            s->uart_irq_in = qemu_allocate_irq(glue_uart_irq_cb, s, 0);
            sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0, s->uart_irq_in);
        }
    }
    if (msi_init(pd, 0x50, 32, true, false, errp) < 0) {
        return;
    }
    pci_register_bar(pd, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar2);
    pci_register_bar(pd, 4, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar4);
}

static void glue_exit(PCIDevice *pd)
{
    ProsperoTitaniaGlue *s = PROSPERO_TITANIA_GLUE(pd);

    g_free(s->store2);
    g_free(s->store4);
}

static const VMStateDescription vmstate_glue = {
    .name = TYPE_PROSPERO_TITANIA_GLUE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoTitaniaGlue),
        VMSTATE_BUFFER_POINTER_UNSAFE(store2, ProsperoTitaniaGlue, 0,
                                      GLUE_BAR2_SIZE),
        VMSTATE_BUFFER_POINTER_UNSAFE(store4, ProsperoTitaniaGlue, 0,
                                      GLUE_BAR4_SIZE),
        VMSTATE_UINT32(logged, ProsperoTitaniaGlue),
        VMSTATE_END_OF_LIST()
    },
};

static ResettablePhases glue_parent_phases;

static void glue_reset_hold(Object *obj, ResetType type)
{
    ProsperoTitaniaGlue *s = PROSPERO_TITANIA_GLUE(obj);

    if (glue_parent_phases.hold) {
        glue_parent_phases.hold(obj, type);
    }
    stl_le_p(s->store4 + GLUE_M2_PEDET_OFF,
             (uint32_t)ldl_le_p(s->store4 + GLUE_M2_PEDET_OFF) |
             GLUE_M2_PEDET_NONE);
}

static void glue_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    k->realize = glue_realize;
    k->exit = glue_exit;
    k->vendor_id = 0x104d;
    k->device_id = 0x90ec;
    k->subsystem_vendor_id = 0x104d;
    k->subsystem_id = 0x9103;       /* uart_pci_probe requires 104d:9103 */
    k->revision = 1;                /* hpet_pci & uart_pci require revision 1 */
    k->class_id = 0x0000;           /* bus-0x40 table: class 00/00 */
    dc->vmsd = &vmstate_glue;
    resettable_class_set_parent_phases(rc, NULL, glue_reset_hold, NULL,
                                       &glue_parent_phases);
    dc->desc = "Prospero Titania function 1 (PCIe glue, HPET)";
    dc->user_creatable = false;
}

static const TypeInfo glue_info = {
    .name = TYPE_PROSPERO_TITANIA_GLUE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoTitaniaGlue),
    .class_init = glue_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void glue_register(void)
{
    type_register_static(&glue_info);
}
type_init(glue_register)

PCIDevice *prospero_titania_glue_create(Object *owner, PCIBus *bus)
{
    PCIDevice *d = pci_new_multifunction(PCI_DEVFN(0, 1),
                                         TYPE_PROSPERO_TITANIA_GLUE);

    object_property_add_child(owner, "prospero-titania-glue", OBJECT(d));
    pci_realize_and_unref(d, bus, &error_fatal);
    return d;
}
