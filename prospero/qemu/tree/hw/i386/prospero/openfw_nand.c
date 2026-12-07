/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental OpenFW raw NAND behind Titania's existing NVMe transport.
 * C0 + "OFND" + version is an independently authored protocol. C4/C8 and
 * Sony event addresses are never interpreted here. No ECC/OOB/FTL/wear model.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "openfw_nand.h"
#include "dma.h"

enum { OFND_OFFLINE, OFND_READY, OFND_FAILED, OFND_NO_MEDIA, OFND_INITIALIZING };
enum { OFND_INFO, OFND_INIT, OFND_READ, OFND_PROGRAM, OFND_ERASE,
       OFND_FLUSH, OFND_SHUTDOWN, OFND_EVENTS, OFND_ACK };

static bool ram_ok(OpenFwNand *s, uint64_t addr, uint64_t len, bool write)
{
    return addr && len && addr <= UINT64_MAX - len &&
           prospero_dma_ram_ok(s->pci, addr, len, write, UINT64_MAX);
}

static bool overlaps(uint64_t a, uint64_t len, uint64_t b, uint64_t size)
{
    return size && a < b + size && b < a + len;
}

static uint16_t io_failed(OpenFwNand *s)
{
    s->state = OFND_FAILED;
    return NVME_INTERNAL_DEV_ERROR | NVME_DNR;
}

static uint16_t probe(OpenFwNand *s)
{
    int64_t bytes;
    uint8_t sample[512];

    s->state = OFND_INITIALIZING;
    s->media_bytes = 0;
    if (!s->blk || !blk_is_available(s->blk)) {
        s->state = OFND_NO_MEDIA;
        return NVME_NS_NOT_READY;
    }
    bytes = blk_getlength(s->blk);
    if (bytes <= 0 || bytes % ((uint64_t)s->page_size * s->erase_pages) ||
        blk_pread(s->blk, 0, sizeof(sample), sample, 0) < 0) {
        return io_failed(s);
    }
    s->media_bytes = bytes;
    s->state = OFND_READY;
    return NVME_SUCCESS;
}

static uint16_t flush(OpenFwNand *s, bool shutdown)
{
    if (!s->blk || !blk_is_available(s->blk) ||
        blk_getlength(s->blk) != s->media_bytes || blk_flush(s->blk) < 0) {
        return io_failed(s);
    }
    if (shutdown) {
        s->state = OFND_OFFLINE;
    }
    return NVME_SUCCESS;
}

/* CC.SHN covers this controller's separate flash backend as well as its
 * ordinary namespaces. This is not a Sony NAND shutdown/event protocol.
 * Keep pending operation records intact; no command was submitted to OFND. */
void openfw_nand_shutdown(OpenFwNand *s)
{
    if (s->enabled && s->state == OFND_READY) {
        s->last_error = flush(s, true);
    }
}

/* A completion event is produced only for an attempted media operation.
 * Core NVMe CQ/MSI-X delivery notifies the driver to inspect this ring.
 * Registration and ACK have their own CQE and never produce ring events. */
static uint16_t event(OpenFwNand *s, uint32_t op, uint64_t index,
                      uint32_t count, uint16_t status)
{
    uint8_t record[OFND_EVENT_BYTES] = { 0 };

    s->last_error = status;
    if (!s->event_entries) {
        return status;
    }
    stq_le_p(record, s->producer + 1);
    stl_le_p(record + 8, op);
    stw_le_p(record + 12, status);
    stw_le_p(record + 14, s->state);
    stq_le_p(record + 16, index);
    stl_le_p(record + 24, count);
    if (pci_dma_write(s->pci, s->event_base +
                      (s->producer % s->event_entries) * sizeof(record),
                      record, sizeof(record)) != MEMTX_OK) {
        s->state = OFND_FAILED;
        s->last_error = NVME_DATA_TRAS_ERROR | NVME_DNR;
        return s->last_error;
    }
    s->producer++;
    return status;
}

uint16_t openfw_nand_admin(OpenFwNand *s, NvmeRequest *req)
{
    NvmeCmd *c = &req->cmd;
    uint32_t op = le32_to_cpu(c->cdw12), count = le32_to_cpu(c->cdw15);
    uint64_t index = le32_to_cpu(c->cdw13) |
                     ((uint64_t)le32_to_cpu(c->cdw14) << 32);
    uint64_t dma = le64_to_cpu(c->dptr.prp1), bytes, offset;
    uint16_t status = NVME_SUCCESS;
    g_autofree uint8_t *buf = NULL;
    g_autofree uint8_t *old = NULL;

    if (!s->enabled || c->opcode != 0xc0 ||
        le32_to_cpu(c->cdw10) != OFND_MAGIC) {
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
    if (le32_to_cpu(c->cdw11) != OFND_VERSION || c->nsid || c->mptr ||
        c->dptr.prp2 || c->flags || op > OFND_ACK) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    if (op == OFND_INFO) {
        uint8_t info[64] = { 0 };
        if (index || count || !ram_ok(s, dma, sizeof(info), true) ||
            overlaps(dma, sizeof(info), s->event_base,
                     s->event_entries * OFND_EVENT_BYTES)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
        stl_le_p(info, OFND_MAGIC);
        stl_le_p(info + 4, OFND_VERSION);
        stl_le_p(info + 8, s->page_size);
        stl_le_p(info + 12, s->erase_pages);
        stq_le_p(info + 16, s->media_bytes);
        stl_le_p(info + 24, s->state);
        stl_le_p(info + 28, !s->writable);
        stq_le_p(info + 32, s->producer);
        stq_le_p(info + 40, s->consumer);
        stl_le_p(info + 48, s->last_error);
        stl_le_p(info + 52, OFND_MAX_DMA);
        return pci_dma_write(s->pci, dma, info, sizeof(info)) == MEMTX_OK ?
               NVME_SUCCESS : NVME_DATA_TRAS_ERROR | NVME_DNR;
    }
    if (op == OFND_EVENTS) {
        /* Do not silently drop events when replacing or unregistering. */
        if (index || count > 256 || s->producer != s->consumer ||
            ((!count) != (!dma)) || (dma & 31) ||
            (count && !ram_ok(s, dma, count * OFND_EVENT_BYTES, true))) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
        s->event_base = dma;
        s->event_entries = count;
        s->producer = s->consumer = 0;
        return NVME_SUCCESS;
    }
    if (op == OFND_ACK) {
        if (dma || count || index < s->consumer || index > s->producer) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
        s->consumer = index;
        return NVME_SUCCESS;
    }
    if (op == OFND_READ || op == OFND_PROGRAM) {
        bytes = (uint64_t)count * s->page_size;
        if (!count || bytes > OFND_MAX_DMA ||
            !ram_ok(s, dma, bytes, op == OFND_READ) ||
            overlaps(dma, bytes, s->event_base,
                     s->event_entries * OFND_EVENT_BYTES)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
    } else {
        bytes = 0;
        if (dma || count || (op != OFND_ERASE && index)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
    }
    /* Backpressure before media side effects. Reset is the only operation
     * allowed to discard unconsumed events. Validate ring DMA on every use. */
    if (s->event_entries &&
        (s->producer == UINT64_MAX ||
         s->producer - s->consumer >= s->event_entries ||
         !ram_ok(s, s->event_base, s->event_entries * OFND_EVENT_BYTES, true))) {
        return NVME_CMD_SEQ_ERROR | NVME_DNR;
    }
    if (op == OFND_INIT) {
        status = probe(s);
    } else if (s->state != OFND_READY) {
        status = NVME_NS_NOT_READY;
    } else if (!s->blk || !blk_is_available(s->blk) ||
               blk_getlength(s->blk) != s->media_bytes) {
        status = io_failed(s);
    } else if (op == OFND_FLUSH || op == OFND_SHUTDOWN) {
        status = flush(s, op == OFND_SHUTDOWN);
    } else {
        uint64_t unit = s->page_size;
        if (op == OFND_ERASE) {
            unit *= s->erase_pages;
            bytes = unit;
        }
        if (index >= s->media_bytes / unit ||
            bytes > s->media_bytes - index * unit) {
            status = NVME_LBA_RANGE | NVME_DNR;
            goto done;
        }
        offset = index * unit;
        buf = g_malloc(bytes);
        if (op == OFND_READ) {
            if (blk_pread(s->blk, offset, bytes, buf, 0) < 0) {
                status = io_failed(s);
            } else if (pci_dma_write(s->pci, dma, buf, bytes) != MEMTX_OK) {
                status = NVME_DATA_TRAS_ERROR | NVME_DNR;
            }
        } else if (!s->writable) {
            status = NVME_WRITE_FAULT | NVME_DNR;
        } else {
            if (op == OFND_PROGRAM) {
                old = g_malloc(bytes);
                if (pci_dma_read(s->pci, dma, buf, bytes) != MEMTX_OK) {
                    status = NVME_DATA_TRAS_ERROR | NVME_DNR;
                    goto done;
                }
                if (blk_pread(s->blk, offset, bytes, old, 0) < 0) {
                    status = io_failed(s);
                    goto done;
                }
                for (uint32_t i = 0; i < bytes; i++) {
                    if ((buf[i] & old[i]) != buf[i]) {
                        status = NVME_WRITE_FAULT | NVME_DNR;
                        goto done;
                    }
                }
            } else {
                memset(buf, 0xff, bytes);
            }
            if (blk_pwrite(s->blk, offset, bytes, buf, BDRV_REQ_FUA) < 0) {
                status = io_failed(s);
            }
        }
    }
done:
    qemu_log_mask(LOG_UNIMP, "openfw-nand: op=%u index=%" PRIu64
                  " count=%u state=%u status=%04x\n",
                  op, index, count, s->state, status);
    return event(s, op, index, count, status);
}

void openfw_nand_reset(OpenFwNand *s)
{
    s->state = OFND_OFFLINE;
    s->last_error = 0;
    s->media_bytes = 0;
    s->event_base = s->producer = s->consumer = 0;
    s->event_entries = 0;
}

void openfw_nand_realize(OpenFwNand *s, PCIDevice *pci, Error **errp)
{
    Error *err = NULL;
    s->pci = pci;
    if (!s->enabled) {
        return;
    }
    if (!is_power_of_2(s->page_size) || s->page_size < 512 ||
        s->page_size > 16384 || !is_power_of_2(s->erase_pages) ||
        s->erase_pages < 2 || (uint64_t)s->page_size * s->erase_pages > 1048576) {
        error_setg(errp, "openfw-nand: invalid explicit page/erase geometry");
        return;
    }
    s->blk = blk_by_name("openfw-nand");
    if (!s->blk) {
        return; /* Absence is observable, never an implicit ready medium. */
    }
    /* Incoming block nodes are inactive: requesting WRITE permission can
     * succeed there even for a configured read-only node. Check the stable
     * backend configuration as well, before accepting writable media. */
    if (blk_supports_write_perm(s->blk) &&
        !blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                      BLK_PERM_ALL, &err)) {
        s->writable = true;
    } else {
        error_free(err);
        if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ,
                         BLK_PERM_ALL, errp)) {
            return;
        }
    }
}

static bool ofnd_pre_save(void *opaque, Error **errp)
{
    OpenFwNand *s = opaque;
    s->wire_page_size = s->page_size;
    s->wire_erase_pages = s->erase_pages;
    s->wire_writable = s->writable;
    if (s->state == OFND_READY && blk_flush(s->blk) < 0) {
        error_setg(errp, "openfw-nand: flush failed before migration");
        return false;
    }
    return true;
}

static bool ofnd_post_load(void *opaque, int version, Error **errp)
{
    OpenFwNand *s = opaque;
    if (!s->enabled || s->writable != s->wire_writable ||
        s->page_size != s->wire_page_size ||
        s->erase_pages != s->wire_erase_pages || s->state > OFND_NO_MEDIA ||
        s->event_entries > 256 || (!s->event_entries != !s->event_base) ||
        (s->event_base & 31) || s->event_base > UINT64_MAX -
         (uint64_t)s->event_entries * OFND_EVENT_BYTES ||
        s->media_bytes > INT64_MAX ||
        s->media_bytes % ((uint64_t)s->page_size * s->erase_pages) ||
        (s->state == OFND_READY && !s->media_bytes) ||
        s->consumer > s->producer || s->producer - s->consumer > s->event_entries ||
        (s->state == OFND_READY &&
         (!s->blk || blk_getlength(s->blk) != s->media_bytes))) {
        error_setg(errp, "openfw-nand: incompatible media/configuration in migration");
        return false;
    }
    return true;
}

const VMStateDescription vmstate_openfw_nand = {
    .name = "openfw-nand-v1",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = ofnd_pre_save,
    .post_load_errp = ofnd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(wire_page_size, OpenFwNand),
        VMSTATE_UINT32(wire_erase_pages, OpenFwNand),
        VMSTATE_BOOL(wire_writable, OpenFwNand),
        VMSTATE_UINT32(state, OpenFwNand),
        VMSTATE_UINT32(last_error, OpenFwNand),
        VMSTATE_UINT64(media_bytes, OpenFwNand),
        VMSTATE_UINT64(event_base, OpenFwNand),
        VMSTATE_UINT32(event_entries, OpenFwNand),
        VMSTATE_UINT64(producer, OpenFwNand),
        VMSTATE_UINT64(consumer, OpenFwNand),
        VMSTATE_END_OF_LIST()
    },
};
