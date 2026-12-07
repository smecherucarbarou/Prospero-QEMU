/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_RAM_DMA_H
#define PROSPERO_RAM_DMA_H

#include "hw/pci/pci_device.h"

/* Common PCI/IOMMU-aware, RAM-only DMA validation for storage and graphics.
 * Validate the entire range before any transaction; never read MMIO as data.
 * Callers supply their implemented device address width, not a host pointer. */
static inline bool prospero_dma_ram_ok(PCIDevice *pci, uint64_t addr,
                                      uint64_t len, bool write, uint64_t limit)
{
    if (!(pci_get_word(pci->config + PCI_COMMAND) & PCI_COMMAND_MASTER) ||
        !len || addr > limit || len - 1 > limit - addr) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, n = len;
        MemoryRegion *mr = address_space_translate(pci_get_address_space(pci),
                              addr, &xlat, &n, write, MEMTXATTRS_UNSPECIFIED);
        if (!n || !memory_region_is_ram(mr) || (write && mr->readonly)) {
            return false;
        }
        addr += n;
        len -= n;
    }
    return true;
}
#endif
