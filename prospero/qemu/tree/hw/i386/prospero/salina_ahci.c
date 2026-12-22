/*
 * Salina SATA0 AHCI controller (40:00.3, 104d:9105, BAR0 + 0x2000).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 manu kernel, driver "ahci0: <PPR SALINA sata0 AHCI SATA
 * controller> on pci1"):
 *  - After programming the Salina SATA PHY registers in BAR0 +0x0000..+0x0100,
 *    the driver writes GHC = 0x80000001 (AE | HR) at BAR0 + 0x2004 and polls
 *    until HR clears.
 *  - Backing BAR0 + 0x2000 with QEMU's standard AHCIState (using the PCI
 *    function's DMA address space so DMA goes through the HV IOMMU, and
 *    routing interrupts through MSI vector 0 / INTx) lets the kernel's native
 *    AHCI + CAM + GEOM stack discover and read/write the attached SATA disk
 *    (-drive if=none,id=salina-sata0,format=raw,file=...).
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/irq.h"
#include "hw/ide/ahci.h"
#include "../../ide/ahci-internal.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "hw/i386/prospero.h"

#define SALINA_AHCI_BAR0_OFFSET 0x2000

typedef struct SalinaAhci {
    AHCIState ahci;
    PCIDevice *pci;
    qemu_irq irq;
} SalinaAhci;

static void salina_ahci_irq(void *opaque, int n, int level)
{
    SalinaAhci *sa = opaque;

    if (level) {
        prospero_regfn_msi(sa->pci, 0);
    }
}

void prospero_salina_ahci_attach(PCIDevice *fn, const char *drive_id)
{
    SalinaAhci *sa = g_new0(SalinaAhci, 1);
    BlockBackend *blk = drive_id ? blk_by_name(drive_id) : NULL;

    sa->pci = fn;
    sa->irq = qemu_allocate_irq(salina_ahci_irq, sa, 0);
    sa->ahci.ports = 1;
    ahci_init(&sa->ahci, DEVICE(fn));
    sa->ahci.irq = sa->irq;
    ahci_realize(&sa->ahci, DEVICE(fn), pci_get_address_space(fn));
    ahci_reset(&sa->ahci);

    if (blk) {
        DriveInfo *hd[1] = { blk_legacy_dinfo(blk) };
        if (hd[0]) {
            ahci_ide_create_devs(&sa->ahci, hd);
            qemu_log_mask(LOG_UNIMP, "prospero-salina-ahci: attached drive '%s' "
                          "on port 0\n", drive_id);
        }
    }

    memory_region_add_subregion_overlap(prospero_regfn_bar_mr(fn, 0),
                                        SALINA_AHCI_BAR0_OFFSET,
                                        &sa->ahci.mem, 1);
    prospero_regfn_set_ahci(fn, &sa->ahci);
}
