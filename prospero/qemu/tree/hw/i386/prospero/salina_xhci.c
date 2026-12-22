/*
 * Salina USB xHCI controller (PCI 40:00.6, 104d:9108, BAR0 + 0x0000).
 *
 * The kernel's xhci0 driver ("Salina USB 2.0 controller") initializes the
 * Salina USB PHY at BAR0 + 0x120000 (handled by usbphy_hook in salina_sflash.c),
 * writes Synopsys DWC3 global registers at BAR0 + 0xc100..0xc208, and then
 * drives a standard xHCI 1.0 host controller at BAR0 + 0x0000.
 *
 * Embeds QEMU's native XHCIState with DMA routed through the PCI function's
 * HV-managed IOMMU address space and interrupts routed through MSI.  When a
 * block backend named @drive_id (e.g. "salina-usb0") is present, attaches a
 * standard usb-storage mass-storage device on the xHCI USB bus so the guest's
 * unmodified umass + scsi_da drivers attach it natively as /dev/da0.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/usb/hcd-xhci.h"
#include "hw/usb/usb.h"
#include "system/block-backend.h"
#include "hw/i386/prospero.h"

typedef struct SalinaXhci {
    XHCIState xhci;
    PCIDevice *pci;
} SalinaXhci;

static bool salina_xhci_intr_raise(XHCIState *xhci, int n, bool level)
{
    SalinaXhci *sx = container_of(xhci, SalinaXhci, xhci);
    static unsigned logged;

    if (logged < 8) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-salina-xhci: intr n=%d level=%d "
                      "msi=%d\n", n, level, msi_enabled(sx->pci));
    }
    if (n == 0 && !msi_enabled(sx->pci)) {
        pci_set_irq(sx->pci, level);
    }
    if (msi_enabled(sx->pci) && level) {
        uint32_t nv = msi_nr_vectors_allocated(sx->pci);
        if (nv > 0) {
            msi_notify(sx->pci, (unsigned)n % nv);
            return true;
        }
    }
    return false;
}

void prospero_salina_xhci_attach(PCIDevice *fn, const char *drive_id)
{
    SalinaXhci *sx = g_new0(SalinaXhci, 1);

    sx->pci = fn;
    object_initialize_child(OBJECT(fn), "xhci-core", &sx->xhci, TYPE_XHCI);
    sx->xhci.numintrs = 1;
    sx->xhci.numslots = 16;
    sx->xhci.intr_update = NULL;
    sx->xhci.intr_raise = salina_xhci_intr_raise;
    object_property_set_link(OBJECT(&sx->xhci), "host", OBJECT(fn),
                             &error_fatal);
    qdev_realize(DEVICE(&sx->xhci), NULL, &error_fatal);
    /* Route all xHCI DMA through the PCI function's HV-managed IOMMU AS. */
    sx->xhci.as = pci_get_address_space(fn);

    memory_region_add_subregion_overlap(prospero_regfn_bar_mr(fn, 0),
                                        0x0, &sx->xhci.mem, 1);

    if (drive_id) {
        BlockBackend *blk = blk_by_name(drive_id);
        if (blk) {
            USBDevice *udev = USB_DEVICE(qdev_new("usb-storage"));
            qdev_prop_set_drive_err(DEVICE(udev), "drive", blk, &error_fatal);
            qdev_realize_and_unref(DEVICE(udev), BUS(&sx->xhci.bus),
                                   &error_fatal);
            qemu_log("prospero-salina-xhci: attached usb-storage '%s'\n",
                     drive_id);
        }
    }
    /*
     * Optional further USB mass-storage drives, attached in order after
     * the primary one: salina-usb1 (/system_ex, /dev/da2) and salina-usb2
     * (/preinst, /dev/da3).
     */
    static const char *const extra[] = { "salina-usb1", "salina-usb2" };
    for (size_t i = 0; i < ARRAY_SIZE(extra); i++) {
        BlockBackend *blk = blk_by_name(extra[i]);
        if (!blk || (drive_id && strcmp(drive_id, extra[i]) == 0)) {
            continue;
        }
        USBDevice *udev = USB_DEVICE(qdev_new("usb-storage"));
        qdev_prop_set_drive_err(DEVICE(udev), "drive", blk, &error_fatal);
        qdev_realize_and_unref(DEVICE(udev), BUS(&sx->xhci.bus),
                               &error_fatal);
        qemu_log("prospero-salina-xhci: attached usb-storage '%s'\n",
                 extra[i]);
    }

    const char *ds_env = getenv("PROSPERO_USB_DUALSENSE");
    if (ds_env && ds_env[0] != '\0' && ds_env[0] != '0') {
        USBDevice *udev = USB_DEVICE(qdev_new("usb-prospero-dualsense"));
        qdev_realize_and_unref(DEVICE(udev), BUS(&sx->xhci.bus), &error_fatal);
        qemu_log("prospero-salina-xhci: attached usb-prospero-dualsense\n");
    }
}
