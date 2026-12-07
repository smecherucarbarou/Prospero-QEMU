/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_OPENFW_NAND_H
#define PROSPERO_OPENFW_NAND_H

#include "hw/pci/pci_device.h"
#include "hw/nvme/nvme.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"

/* Authored OpenFW ABI, not a reconstruction of Titania's NAND protocol. */
#define OFND_MAGIC 0x444e464fU
#define OFND_VERSION 1
#define OFND_MAX_DMA 65536U
#define OFND_EVENT_BYTES 32U

typedef struct OpenFwNand {
    PCIDevice *pci;
    BlockBackend *blk;
    bool enabled, writable, wire_writable;
    uint32_t page_size, erase_pages;
    uint32_t wire_page_size, wire_erase_pages;
    uint32_t state, last_error, event_entries;
    uint64_t media_bytes, event_base, producer, consumer;
} OpenFwNand;

extern const VMStateDescription vmstate_openfw_nand;
void openfw_nand_realize(OpenFwNand *s, PCIDevice *pci, Error **errp);
void openfw_nand_reset(OpenFwNand *s);
void openfw_nand_shutdown(OpenFwNand *s);
uint16_t openfw_nand_admin(OpenFwNand *s, NvmeRequest *req);
#endif
