/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental functional Titania FTL, original 7.00 host boundary.
 * Native 7.00: C8/50 op encoding; C4/32 DW0; 8E CDW12/14.
 * NS2/3 SLBA split follows public controller research; 7.00 compatibility
 * remains experimental until the original guest exercises that path.
 * Model choices: host-private dual-slot metadata; clean preformatted media;
 * vendor C0 denotes a completed, validated operation (producer not captured).
 * No physical NAND, firmware execution, implicit format, or progress injection.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "crypto/hash.h"
#include "migration/vmstate.h"
#include "system/block-backend.h"
#include "system/runstate.h"
#include "titania_ftl.h"
#include "dma.h"
#include <zlib.h>

#define FTL_C0 0x7c0
#define FTL_DIRTY 24
#define FTL_HEADER_CRC 68
#define FTL_BODY_CRC 64

typedef struct FtlExtent {
    uint64_t start, bytes;
} FtlExtent;

static int extent_order(const void *a, const void *b)
{
    const FtlExtent *x = a, *y = b;
    return (x->start > y->start) - (x->start < y->start);
}

static uint16_t io_error(TitaniaFtl *s)
{
    s->failed = true;
    return NVME_INTERNAL_DEV_ERROR | NVME_DNR;
}

static bool valid_header(uint8_t *p)
{
    uint32_t crc = ldl_le_p(p + FTL_HEADER_CRC);
    stl_le_p(p + FTL_HEADER_CRC, 0);
    bool ok = !memcmp(p, "PTFTL01", 8) && ldl_le_p(p + 8) == 1 &&
        ldl_le_p(p + 12) == TITANIA_FTL_SLOT &&
        crc == crc32(0, p, 4096) &&
        ldl_le_p(p + FTL_BODY_CRC) ==
            crc32(0, p + 4096, TITANIA_FTL_SLOT - 4096);
    stl_le_p(p + FTL_HEADER_CRC, crc);
    return ok;
}

static bool load_media(TitaniaFtl *s)
{
    g_autofree uint8_t *a = g_malloc(TITANIA_FTL_SLOT);
    g_autofree uint8_t *b = g_malloc(TITANIA_FTL_SLOT);
    bool va, vb;
    uint64_t total = 0, sb;
    uint8_t data_header[4096];
    if (blk_getlength(s->metadata) != 2 * TITANIA_FTL_SLOT) {
        return false;
    }
    va = blk_pread(s->metadata, 0, TITANIA_FTL_SLOT, a, 0) >= 0 && valid_header(a);
    vb = blk_pread(s->metadata, TITANIA_FTL_SLOT, TITANIA_FTL_SLOT, b, 0) >= 0 &&
         valid_header(b);
    if (!va && !vb) {
        return false;
    }
    uint8_t *p = vb && (!va || ldq_le_p(b + 16) > ldq_le_p(a + 16)) ? b : a;
    s->geometry = ldl_le_p(p + 28);
    sb = (uint64_t)(s->geometry & 0xffff) * (s->geometry >> 24) * 16384;
    if (!sb || !((s->geometry >> 16) & 255) ||
        (s->geometry >> 24) % ((s->geometry >> 16) & 255)) {
        return false;
    }
    for (unsigned i = 0; i < 3; i++) {
        s->capacity[i] = ldq_le_p(p + 40 + i * 8);
        if (!s->capacity[i] || s->capacity[i] % (i == 2 ? sb : 3 * sb) ||
            s->capacity[i] > INT64_MAX - total) {
            return false;
        }
        total += s->capacity[i];
    }
    if (total != ldq_le_p(p + 32) || blk_getlength(s->data) != total + 4096 ||
        blk_pread(s->data, 0, sizeof(data_header), data_header, 0) < 0 ||
        memcmp(data_header, "PTDATA01", 8) ||
        memcmp(data_header + 16, p + 80, 16)) {
        return false;
    }
    /* LP IDs may be deleted/reused in any order. Validate physical extents
     * in address order instead of imposing an ordering on guest LP IDs. */
    for (unsigned ns = 1; ns < 3; ns++) {
        uint64_t end = 0;
        unsigned first = ns == 1 ? 0 : 16384, count = ns == 1 ? 16384 : 1024;
        g_autofree FtlExtent *extents = g_new(FtlExtent, count);
        unsigned used = 0;
        for (unsigned i = first; i < first + count; i++) {
            uint8_t *r = p + 4096 + i * 32;
            uint64_t offset = ldq_le_p(r), bytes = ldq_le_p(r + 8);
            uint32_t state = ldl_le_p(r + 16);
            if (!state && !bytes) {
                continue;
            }
            if (!state || state > 2 || !bytes || ((offset | bytes) & 65535) ||
                offset > s->capacity[ns] ||
                bytes > s->capacity[ns] - offset || bytes > (1ULL << 40)) {
                return false;
            }
            extents[used++] = (FtlExtent){ offset, bytes };
        }
        qsort(extents, used, sizeof(*extents), extent_order);
        for (unsigned i = 0; i < used; i++) {
            if (extents[i].start < end) {
                return false;
            }
            end = extents[i].start + extents[i].bytes;
        }
    }
    g_free(s->image);
    s->image = g_memdup2(p, TITANIA_FTL_SLOT);
    s->generation = ldq_le_p(p + 16);
    return true;
}

static uint16_t commit(TitaniaFtl *s, bool clean)
{
    if (s->committing) {
        return NVME_CMD_SEQ_ERROR | NVME_DNR;
    }
    s->committing = true;
    if (s->failed || !s->image || blk_flush(s->data) < 0) {
        s->committing = false;
        return io_error(s);
    }
    /* Data durable before publishing metadata, alternate checksummed slots. */
    stq_le_p(s->image + 16, ++s->generation);
    stl_le_p(s->image + FTL_DIRTY, !clean);
    stl_le_p(s->image + FTL_BODY_CRC,
             crc32(0, s->image + 4096, TITANIA_FTL_SLOT - 4096));
    stl_le_p(s->image + FTL_HEADER_CRC, 0);
    stl_le_p(s->image + FTL_HEADER_CRC, crc32(0, s->image, 4096));
    if (blk_pwrite(s->metadata, (s->generation & 1) * TITANIA_FTL_SLOT,
                   TITANIA_FTL_SLOT, s->image, BDRV_REQ_FUA) < 0 ||
        blk_flush(s->metadata) < 0) {
        s->committing = false;
        return io_error(s);
    }
    s->committing = false;
    return NVME_SUCCESS;
}

/* Native 7.00 request 47 / 807da2d0 copies qword low16 to output +8
 * (state), bits 20..31 to output +0 (allocated superblocks), and the
 * product of bits 32..47 and 48..63, scaled by GBS, to +4 (64K units).
 * scfslcinit (80a65bf8..5c66) deactivates state 2 before deleting;
 * state 3 is allocated but inactive. Host-private records retain their
 * existing convention: 1=active, 2=inactive, 0=absent.
 * Extent placement and zero-on-create are virtual-media policy, not a
 * recovered physical NAND placement/erase algorithm. */
int titania_ftl_lp(TitaniaFtl *s, unsigned ns, unsigned lp, TitaniaLpOp op,
                  unsigned blocks, uint64_t *descriptor)
{
    if (!s->metadata) {
        return -ENODEV;
    }
    if (!s->opened || s->failed || s->transition || s->committing) {
        return -EBUSY;
    }
    if ((ns != 2 && ns != 3) || lp >= (ns == 2 ? 16384 : 512)) {
        return -EINVAL;
    }
    unsigned first = ns == 2 ? 0 : 16384;
    unsigned count = ns == 2 ? 16384 : 1024;
    uint8_t *record = s->image + 4096 + (first + lp) * 32;
    uint32_t state = ldl_le_p(record + 16);
    uint64_t unit = (uint64_t)(s->geometry & 0xffff) *
                    (s->geometry >> 24) * 16384 * (ns == 2 ? 3 : 1);
    uint64_t bytes = ldq_le_p(record + 8), offset = 0;
    if (op == TITANIA_LP_QUERY) {
        if (state && (bytes % unit || bytes / unit > 4095)) {
            return -EINVAL;
        }
        *descriptor = state ? (state == 1 ? 2 : 3) |
            ((bytes / unit) << 20) | ((bytes / unit) << 32) |
            ((uint64_t)(ns == 2 ? 3 : 1) << 48) : 0;
        return 0;
    }
    if (op == TITANIA_LP_CREATE) {
        if (state) {
            return -EEXIST;
        }
        if (!blocks || blocks > 4095) {
            return -EINVAL;
        }
        bytes = unit * blocks;
        g_autofree FtlExtent *extents = g_new(FtlExtent, count);
        unsigned used = 0;
        for (unsigned i = 0; i < count; i++) {
            uint8_t *r = s->image + 4096 + (first + i) * 32;
            if (ldl_le_p(r + 16)) {
                extents[used++] = (FtlExtent){ ldq_le_p(r), ldq_le_p(r + 8) };
            }
        }
        qsort(extents, used, sizeof(*extents), extent_order);
        for (unsigned i = 0; i < used; i++) {
            if (bytes <= extents[i].start - offset) {
                break;
            }
            offset = extents[i].start + extents[i].bytes;
        }
        if (offset > s->capacity[ns - 1] ||
            bytes > s->capacity[ns - 1] - offset || bytes > (1ULL << 40)) {
            return -ENOSPC;
        }
    } else if (!state) {
        return -ENOENT;
    } else if (op == TITANIA_LP_DELETE) {
        if (state == 1) {
            return -EBUSY;
        }
    } else if (op == TITANIA_LP_ACTIVATE) {
        /* Activation carries mode/hints, not a new allocation size. */
        if (state != 2 || blocks) {
            return -EINVAL;
        }
    } else if (op == TITANIA_LP_DEACTIVATE) {
        if (state != 1 || blocks) {
            return -EINVAL;
        }
    } else {
        return -EINVAL;
    }

    s->transition = true;
    if (op == TITANIA_LP_CREATE) {
        uint64_t base = s->capacity[0] + (ns == 3 ? s->capacity[1] : 0);
        if (blk_pwrite_zeroes(s->data, 4096 + base + offset, bytes,
                             BDRV_REQ_MAY_UNMAP | BDRV_REQ_FUA) < 0) {
            io_error(s);
            s->transition = false;
            return -EIO;
        }
        memset(record, 0, 32);
        stq_le_p(record, offset);
        stq_le_p(record + 8, bytes);
        stl_le_p(record + 16, 2);
    } else if (op == TITANIA_LP_DELETE) {
        memset(record, 0, 32);
    } else {
        stl_le_p(record + 16, op == TITANIA_LP_ACTIVATE ? 1 : 2);
    }
    uint16_t status = commit(s, false);
    s->transition = false;
    qemu_log_mask(LOG_UNIMP, "titania-ftl: lp op=%u ns=%u id=%u blocks=%u "
                  "old=%u new=%u offset=%"PRIx64" bytes=%"PRIx64
                  " generation=%"PRIu64" status=%04x\n", op, ns, lp,
                  blocks, state, ldl_le_p(record + 16), ldq_le_p(record),
                  ldq_le_p(record + 8), s->generation, status);
    return status ? -EIO : 0;
}

void titania_ftl_realize(TitaniaFtl *s, NvmeCtrl *n, Error **errp)
{
    if (!s->metadata) {
        return;
    }
    s->migration_has_media = 1;
    s->data = n->namespace.blkconf.blk;
    if (blk_set_perm(s->metadata, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_CONSISTENT_READ, errp) < 0) {
        return;
    }
    if (!s->data || !blk_is_writable(s->data) || !blk_is_writable(s->metadata) ||
        !load_media(s)) {
        error_setg(errp, "Titania native FTL requires valid provisioned data and metadata drives");
        return;
    }
    /* A checkpoint can carry an open medium. Its VMState must match the
     * committed slot before the destination is allowed to use that medium. */
    if (ldl_le_p(s->image + FTL_DIRTY) && !runstate_check(RUN_STATE_INMIGRATE)) {
        error_setg(errp, "Titania native FTL: dirty media recovery is unsupported");
    }
}

uint16_t titania_ftl_admin(TitaniaFtl *s, NvmeRequest *req)
{
    NvmeCmd *c = &req->cmd;
    uint32_t sel = le32_to_cpu(c->cdw12), op = le32_to_cpu(c->cdw13);
    uint16_t status;
    if (!s->metadata) {
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
    if (s->failed) {
        return NVME_INTERNAL_DEV_ERROR | NVME_DNR;
    }
    if (s->transition || s->committing) {
        return NVME_CMD_SEQ_ERROR | NVME_DNR;
    }
    if (c->nsid || c->cdw10 || c->cdw11 || c->mptr ||
        c->dptr.prp1 || c->dptr.prp2 || c->cdw14 || c->cdw15) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    if (c->opcode == 0xc4 && sel == 0x32) {
        if (!s->opened) {
            return NVME_NS_NOT_READY;
        }
        req->cqe.result = cpu_to_le32(s->geometry);
        return FTL_C0;
    }
    if (c->opcode != 0xc8 || sel != 0x50 || op > 1) {
        /* Safe-open/format differences are not guessed. */
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
    if (!op) {
        if (s->opened) {
            return NVME_CMD_SEQ_ERROR | NVME_DNR;
        }
        s->transition = true;
        if (!load_media(s) || ldl_le_p(s->image + FTL_DIRTY)) {
            s->transition = false;
            return NVME_NS_NOT_READY;
        }
        status = commit(s, false);
        if (!status) {
            s->opened = true;
        }
    } else {
        s->transition = true;
        status = commit(s, true);
        if (!status) {
            s->opened = false;
        }
    }
    s->transition = false;
    qemu_log_mask(LOG_UNIMP, "titania-ftl: %s generation=%"PRIu64
                  " open=%u status=%04x\n", op ? "close" : "open",
                  s->generation, s->opened, status);
    return status ? status : FTL_C0;
}

/* Owner lookup stays in Titania, avoiding an NVMe dependency on this device. */

static uint16_t transfer(NvmeCtrl *n, void *p, uint32_t len,
                         NvmeTxDirection dir, NvmeRequest *req)
{
    uint64_t prp1 = le64_to_cpu(req->cmd.dptr.prp1);
    uint64_t prp2 = le64_to_cpu(req->cmd.dptr.prp2);
    uint32_t first = MIN(len, n->page_size - (prp1 & (n->page_size - 1)));
    uint32_t remaining = len - first;
    bool write = dir == NVME_TX_DIRECTION_FROM_DEVICE;
    /* Validate list pages before the generic mapper reads them: MMIO is not
     * a PRP list. The remaining-byte counter also bounds cyclic list walks. */
    if (!prospero_dma_ram_ok(PCI_DEVICE(n), prp1, first, write, UINT64_MAX)) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    while (remaining > n->page_size) {
        unsigned entries = n->page_size / 8;
        uint64_t list = prp2;
        if ((list & (n->page_size - 1)) ||
            !prospero_dma_ram_ok(PCI_DEVICE(n), list, n->page_size, false,
                                 UINT64_MAX)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
        for (unsigned i = 0; i < entries && remaining; i++) {
            uint64_t raw;
            if (pci_dma_read(PCI_DEVICE(n), list + i * 8, &raw, 8)) {
                return NVME_DATA_TRAS_ERROR;
            }
            prp2 = le64_to_cpu(raw);
            if (i == entries - 1 && remaining > n->page_size) {
                break;
            }
            uint32_t bytes = MIN(remaining, n->page_size);
            if ((prp2 & (n->page_size - 1)) ||
                !prospero_dma_ram_ok(PCI_DEVICE(n), prp2, bytes, write,
                                     UINT64_MAX)) {
                return NVME_INVALID_FIELD | NVME_DNR;
            }
            remaining -= bytes;
        }
    }
    if (remaining && ((prp2 & (n->page_size - 1)) ||
        !prospero_dma_ram_ok(PCI_DEVICE(n), prp2, remaining, write, UINT64_MAX))) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    uint16_t status = nvme_map_dptr(n, &req->sg, len, &req->cmd);
    if (status) {
        return status;
    }
    if (!(req->sg.flags & NVME_SG_DMA)) {
        return NVME_INVALID_FIELD | NVME_DNR;
    }
    for (unsigned i = 0; i < req->sg.qsg.nsg; i++) {
        ScatterGatherEntry *e = &req->sg.qsg.sg[i];
        if (!prospero_dma_ram_ok(PCI_DEVICE(n), e->base, e->len,
                dir == NVME_TX_DIRECTION_FROM_DEVICE, UINT64_MAX)) {
            return NVME_INVALID_FIELD | NVME_DNR;
        }
    }
    return nvme_embedded_transfer(n, p, len, dir, req);
}

bool titania_ftl_identify(NvmeCtrl *n, NvmeRequest *req, uint16_t *status)
{
    TitaniaFtl *s = prospero_titania_native_ftl(n);
    uint32_t cns = le32_to_cpu(req->cmd.cdw10) & 255;
    uint32_t ns = le32_to_cpu(req->cmd.nsid);
    uint8_t page[4096] = { 0 };
    if (!s->metadata) {
        return false;
    }
    if (req->cmd.opcode != NVME_ADM_CMD_IDENTIFY) {
        /* Generic format/firmware/namespace mutation bypasses FTL ownership. */
        switch (req->cmd.opcode) {
        case NVME_ADM_CMD_FORMAT_NVM:
        case NVME_ADM_CMD_ACTIVATE_FW:
        case NVME_ADM_CMD_DOWNLOAD_FW:
        case NVME_ADM_CMD_NS_ATTACHMENT:
        case NVME_ADM_CMD_DIRECTIVE_SEND:
        case NVME_ADM_CMD_DIRECTIVE_RECV:
            *status = NVME_INVALID_OPCODE | NVME_DNR;
            return true;
        default:
            return false;
        }
    }
    if (cns == 1) {
        memcpy(page, &n->id_ctrl, sizeof(n->id_ctrl));
        memset(page + 24, ' ', 40);
        memcpy(page + 24, "t3.virtual.Titania.FTL", 21);
        memcpy(page + 64, "VFTL0001", 8);
        stl_le_p(page + 516, 3);
        stw_le_p(page + 256, lduw_le_p(page + 256) &
                 ~(NVME_OACS_SECURITY | NVME_OACS_FORMAT | NVME_OACS_FW |
                   NVME_OACS_NMS | NVME_OACS_DIRECTIVES | NVME_OACS_VMS));
        stq_le_p(page + 280, s->capacity[0] + s->capacity[1] + s->capacity[2]);
        stq_le_p(page + 288, 0);
        memset(page + 296, 0, 16); /* all pool space reserved by provisioning */
        /* Do not advertise operations bypassing this model's allocation layer. */
        stw_le_p(page + 520, 0);
        stw_le_p(page + 526, 0);
        stw_le_p(page + 528, 0);
    } else if (cns == 0 && ns >= 1 && ns <= 3) {
        stq_le_p(page, s->capacity[ns - 1] / 512);
        stq_le_p(page + 8, s->capacity[ns - 1] / 512);
        /* Fully reserved pools; host-file sparse allocation is not NVMe NUSE. */
        stq_le_p(page + 16, s->capacity[ns - 1] / 512);
        page[25] = 0; /* one LBA format */
        page[26] = 0;
        page[128 + 2] = 9;
    } else if (cns == 2) {
        unsigned j = 0;
        for (unsigned i = ns + 1; i <= 3 && i > ns; i++) {
            stl_le_p(page + 4 * j++, i);
        }
    } else {
        *status = NVME_INVALID_FIELD | NVME_DNR;
        return true;
    }
    *status = transfer(n, page, sizeof(page),
                              NVME_TX_DIRECTION_FROM_DEVICE, req);
    qemu_log_mask(LOG_UNIMP, "titania-ftl: identify cns=%u ns=%u status=%04x\n",
                  cns, ns, *status);
    return true;
}

bool titania_ftl_io(NvmeCtrl *n, NvmeRequest *req, uint16_t *status)
{
    TitaniaFtl *s = prospero_titania_native_ftl(n);
    NvmeCmd *c = &req->cmd;
    uint32_t ns = le32_to_cpu(c->nsid);
    uint64_t slba = le32_to_cpu(c->cdw10) |
                    ((uint64_t)le32_to_cpu(c->cdw11) << 32);
    uint64_t offset, limit, base = 0;
    uint32_t bytes = ((le32_to_cpu(c->cdw12) & 0xffff) + 1) * 512;
    g_autofree uint8_t *buf = NULL;
    if (!s->metadata) {
        return false;
    }
    *status = NVME_INVALID_OPCODE | NVME_DNR;
    if (s->transition || s->committing) {
        *status = NVME_CMD_SEQ_ERROR | NVME_DNR;
        return true;
    }
    if (c->opcode == 0x8e) {
        qemu_log_mask(LOG_UNIMP, "titania-ftl: unsupported ctrlr-info "
                      "ns=%u cdw12=%08x cdw14=%08x\n", ns,
                      le32_to_cpu(c->cdw12), le32_to_cpu(c->cdw14));
        return true;
    }
    if (!s->opened || s->failed) {
        *status = s->failed ? NVME_INTERNAL_DEV_ERROR : NVME_NS_NOT_READY;
        return true;
    }
    if (c->opcode == NVME_CMD_FLUSH &&
        ((ns >= 1 && ns <= 3) || ns == NVME_NSID_BROADCAST)) {
        *status = commit(s, false);
        return true;
    }
    if (c->opcode != NVME_CMD_READ && c->opcode != NVME_CMD_WRITE) {
        return true;
    }
    if (ns < 1 || ns > 3) {
        *status = NVME_INVALID_NSID | NVME_DNR;
        return true;
    }
    limit = s->capacity[ns - 1];
    for (unsigned i = 1; i < ns; i++) {
        base += s->capacity[i - 1];
    }
    if (ns > 1) {
        uint64_t lp = slba >> 32;
        unsigned max = ns == 2 ? 16384 : 1024;
        if (lp >= max || (slba & 0x80000000)) {
            *status = NVME_INVALID_FIELD | NVME_DNR;
            return true;
        }
        uint8_t *r = s->image + 4096 + (lp + (ns == 3 ? 16384 : 0)) * 32;
        if (ldl_le_p(r + 16) != 1) {
            *status = NVME_NS_NOT_READY;
            return true;
        }
        base += ldq_le_p(r);
        limit = ldq_le_p(r + 8);
        slba &= 0x7fffffff;
    }
    if (slba >= limit / 512 || bytes > limit - slba * 512) {
        *status = NVME_LBA_RANGE | NVME_DNR;
        return true;
    }
    if (bytes > 16 * 1024 * 1024 ||
        (n->id_ctrl.mdts && bytes > ((uint64_t)n->page_size << n->id_ctrl.mdts)) ||
        c->mptr ||
        (le32_to_cpu(c->cdw12) & 0xbc000000)) {
        *status = NVME_INVALID_FIELD | NVME_DNR;
        return true;
    }
    offset = 4096 + base + slba * 512;
    buf = g_malloc(bytes);
    if (c->opcode == NVME_CMD_READ) {
        *status = blk_pread(s->data, offset, bytes, buf, 0) < 0 ? io_error(s) :
            transfer(n, buf, bytes, NVME_TX_DIRECTION_FROM_DEVICE, req);
    } else {
        *status = transfer(n, buf, bytes, NVME_TX_DIRECTION_TO_DEVICE, req);
        /* Stronger durability than requested is allowed; never ignore FUA. */
        if (!*status && blk_pwrite(s->data, offset, bytes, buf, BDRV_REQ_FUA) < 0) {
            *status = io_error(s);
        }
    }
    qemu_log_mask(LOG_UNIMP, "titania-ftl: io opc=%02x ns=%u slba=%"PRIx64
                  " bytes=%u offset=%"PRIu64" status=%04x\n",
                  c->opcode, ns, slba, bytes, offset, *status);
    return true;
}

void titania_ftl_transport_stop(TitaniaFtl *s)
{
    /* Native 805e2c80 detaches the NVMe host transport before A53 takes
     * over. CC.EN/SHN are queue controls, not C8/50 close operations.
     * Flush actual data while retaining the mounted medium and dirty marker. */
    if (s->metadata && s->opened) {
        uint16_t status = commit(s, false);
        qemu_log_mask(LOG_UNIMP, "titania-ftl: transport-stop generation=%"
                      PRIu64" open=%u status=%04x\n", s->generation,
                      s->opened, status);
    }
}

void titania_ftl_reset(TitaniaFtl *s)
{
    if (s->metadata && s->opened) {
        if (commit(s, true)) {
            s->failed = true;
        }
        s->opened = false;
    }
}

static bool titania_ftl_fingerprint(TitaniaFtl *s, uint8_t hash[32], Error **errp)
{
    size_t bytes = 32;

    return qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, s->image,
                              TITANIA_FTL_SLOT, &hash, &bytes, errp) == 0;
}

static bool titania_ftl_pre_save(void *opaque, Error **errp)
{
    TitaniaFtl *s = opaque;

    if (!s->metadata) {
        return true;
    }
    if (s->committing || s->transition || s->failed || !s->image ||
        ldl_le_p(s->image + FTL_DIRTY) != s->opened) {
        error_setg(errp, "Titania native FTL checkpoint requires a committed, healthy slot");
        return false;
    }
    /* Block inactivation has already flushed the backend by this point. */
    return titania_ftl_fingerprint(s, s->migration_fingerprint, errp);
}

static bool titania_ftl_post_load(void *opaque, int version_id, Error **errp)
{
    TitaniaFtl *s = opaque;
    uint8_t hash[sizeof(s->migration_fingerprint)];

    if (!s->metadata && !s->opened) {
        return true;
    }
    if (!s->image || ldl_le_p(s->image + FTL_DIRTY) != s->opened) {
        error_setg(errp, "Titania native FTL checkpoint does not match media open state");
        return false;
    }
    if (!titania_ftl_fingerprint(s, hash, errp)) {
        return false;
    }
    if (memcmp(hash, s->migration_fingerprint, sizeof(hash))) {
        error_setg(errp, "Titania native FTL checkpoint metadata slot differs from media");
        return false;
    }
    return true;
}

const VMStateDescription vmstate_titania_native_ftl = {
    .name = "prospero-titania/native-ftl",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = titania_ftl_pre_save,
    .post_load_errp = titania_ftl_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_EQUAL(migration_has_media, TitaniaFtl,
                            "Titania native FTL media configuration"),
        VMSTATE_BOOL(opened, TitaniaFtl),
        VMSTATE_BUFFER(migration_fingerprint, TitaniaFtl),
        VMSTATE_END_OF_LIST()
    },
};
