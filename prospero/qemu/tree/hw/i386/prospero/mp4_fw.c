/*
 * Prospero MP4 coprocessor: boot handshake, A53MM ready, and A53IO ring/block
 * controller model (EXPERIMENTAL).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *   - Driver "mp4" (attach 80dcea10.., MSI filters 80dd2150..80dd2240),
 *     PCI 20:00.5, BAR2:
 *       +0x10500  firmware status word (boot sig 0x10110000 -> ready 0x10030000
 *                 on +0xf6000 = 0x20113000 | seq, MSI vec 0).
 *       +0xcf000  A53MM init doorbell (=1): reads config at IOVA 0x50800000
 *                 (magic 0xfedcba98), posts ready msg (word0=0x4, wp=1) to
 *                 response ring, raises MSI vec 2.
 *   - Driver "a53io" (mp4_a53io_update_mailbox 80a03b20, a53io_ariel_ring_init
 *     80b79230, a53io_enable_ctrlr 807c18b0, oring consumer 807d62b0, reference
 *     controller 806170a0..806212c0):
 *       +0xee000  A53IO boot-config IOVA low 32 bits (reg 0x2e)
 *       +0xef000  A53IO boot-config IOVA high 32 bits (reg 0x2f):
 *                 parses TLV boot config (magic 0x0abe4001 at +0x04, TLVs at
 *                 +0x40: type 0x11 = input rings, type 0x12 = output ring),
 *                 posts 32-byte boot-complete event (qword0 = 0x4) to oring,
 *                 updates *oring.ptr_iova (low 30 bits), raises MSI vec 1.
 *       +0xc0000 + (mbx << 12)  ring doorbells (reg 0x00..0x2d):
 *                 input rings are uint32_t word rings; w0 bits 6:0 = opcode,
 *                 bits 11:8 = payload_words (total words = 1 + payload_words).
 *                 Ring 0: 0x51 (SetupFlashDevice), 0x52 (Shutdown).
 *                 Rings 2..7: 0x10 (Read 64 KiB block), 0x50 (Write 64 KiB
 *                 block): dma_iova = ((w0 >> 12) << 32) | w1, byte offset =
 *                 (uint64_t)w2 << 16, tag = w3.
 *                 Completions are 32 bytes in oring + MSI vec 1.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "system/block-backend.h"
#include "hw/i386/prospero.h"
#include "dma.h"
#include "titania_ftl.h"

#define MP4_STATUS      0x10500
#define MP4_POST        0xf6000
#define MP4_PARAM_IOVA  0xf7000
#define MP4_SIG_BOOT    0x10110000
#define MP4_SIG_READY   0x10030000
#define MP4_POST_PARAM  0x20113000

#define MP4_A53MM_CFG_IOVA  0x50800000ULL
#define MP4_A53MM_CFG_MAGIC 0xfedcba98ULL

#define MP4_MBX_BASE        0xc0000ULL
#define MP4_MBX_STRIDE      0x1000ULL
#define MP4_A53IO_CFG_LO    0xee000ULL  /* reg 0x2e */
#define MP4_A53IO_CFG_HI    0xef000ULL  /* reg 0x2f */

#define A53IO_MAX_IRINGS    26
#define A53IO_TLV_IRING     0x11
#define A53IO_TLV_ORING     0x12
#define A53IO_ORING_ESIZE   32
#define A53IO_BLOCK_SIZE    0x10000U    /* 64 KiB (128 x 512-byte sectors) */
#define A53IO_ERR_GENERIC   0x3f
#define A53IO_PTR_ACTIVE    (1U << 30)
#define A53IO_PTR_FAULT     (1U << 31)
#define A53IO_PTR_INDEX     0x3fffffffU
#define A53IO_DMA_LIMIT     UINT64_MAX

typedef struct A53IoIRing {
    bool valid;
    bool initialized;
    bool fault;
    bool stopped;
    uint32_t ring_id;
    uint32_t num_words;
    uint64_t ring_iova;
    uint64_t ptr_iova;
    uint16_t mbx_reg;
    uint16_t rp;
    uint16_t wp;
    uint32_t seq;
} A53IoIRing;

typedef struct A53IoORing {
    bool valid;
    uint32_t num_entries;
    uint64_t ring_iova;
    uint64_t ptr_iova;
    uint16_t mbx_reg;
    uint32_t wp;
    uint32_t rp;
} A53IoORing;

typedef struct Mp4FwState {
    PCIDevice *dev;
    BlockBackend *blk;
    bool blk_writable;
    bool a53io_cfg_lo_valid;
    uint32_t a53io_cfg_lo;
    bool a53io_ready;
    bool media_attached;
    /* SceSysCore eventMonitor "scf ebuf" registration (ring-0 opcode 0x70). */
    bool scf_ebuf_registered;
    uint64_t scf_ebuf_iova;
    uint32_t scf_ebuf_count;
    uint64_t scf_ebuf_filter;
    uint32_t scf_polls;
    A53IoIRing irings[A53IO_MAX_IRINGS];
    A53IoORing oring;
} Mp4FwState;

static BlockBackend *a53io_get_blk(Mp4FwState *s, bool *writable)
{
    if (s->blk) {
        if (writable) {
            *writable = s->blk_writable;
        }
        return s->blk;
    }
    BlockBackend *blk = blk_by_name("a53io-ssd");
    if (blk) {
        Error *err = NULL;
        if (blk_set_perm(blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, &err) == 0) {
            s->blk = blk;
            s->blk_writable = true;
        } else {
            error_free(err);
            err = NULL;
            if (blk_set_perm(blk, BLK_PERM_CONSISTENT_READ,
                             BLK_PERM_ALL, &err) == 0) {
                s->blk = blk;
                s->blk_writable = false;
            } else {
                error_free(err);
                return NULL;
            }
        }
        if (writable) {
            *writable = s->blk_writable;
        }
        return s->blk;
    }
    blk = blk_by_name("titania-nvme");
    if (writable) {
        *writable = false;
    }
    return blk;
}

static bool a53io_post_completion(Mp4FwState *s, uint64_t qw0,
                                  uint32_t dw2, uint32_t dw3)
{
    A53IoORing *o = &s->oring;
    if (!o->valid || o->num_entries == 0) {
        return false;
    }

    uint8_t pointer[4];
    if (pci_dma_read(s->dev, o->ptr_iova, pointer, sizeof(pointer)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io oring ptr read failed "
                      "at 0x%" PRIx64 "\n", o->ptr_iova);
        return false;
    }
    uint32_t ptr_val = ldl_le_p(pointer);
    uint32_t wp = o->wp;
    uint32_t next_wp = (wp + 1 < o->num_entries) ? (wp + 1) : 0;
    if (next_wp == o->rp) {
        return false;
    }

    uint8_t entry[A53IO_ORING_ESIZE] = { 0 };
    stq_le_p(entry + 0, qw0);
    stl_le_p(entry + 8, dw2);
    stl_le_p(entry + 12, dw3);

    uint64_t slot_iova = o->ring_iova + (uint64_t)wp * A53IO_ORING_ESIZE;
    if (pci_dma_write(s->dev, slot_iova, entry, sizeof(entry)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io oring entry write failed "
                      "at 0x%" PRIx64 "\n", slot_iova);
        return false;
    }

    stl_le_p(pointer, (ptr_val & ~A53IO_PTR_INDEX) | next_wp);
    if (pci_dma_write(s->dev, o->ptr_iova, pointer, sizeof(pointer)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io oring ptr write failed "
                      "at 0x%" PRIx64 "\n", o->ptr_iova);
        return false;
    }
    o->wp = next_wp;
    prospero_regfn_msi(s->dev, 1);
    return true;
}

static bool a53io_publish_rp(Mp4FwState *s, A53IoIRing *r);

static void a53io_post_cmd_completion(Mp4FwState *s, uint32_t ring_id,
                                      uint16_t seq, uint32_t tag,
                                      uint8_t opcode, uint32_t result,
                                      uint8_t err_code)
{
    uint64_t qw0 = 0;
    if (err_code == 0) {
        qw0 = ((uint64_t)(ring_id & 0x1f) << 3) |
              ((uint64_t)seq << 16) |
              ((uint64_t)tag << 32);
    } else {
        /* 807d6f9f..708f inspects the error ring's DMA stop state before
         * scheduling recovery. Reporting an error with a running cursor
         * strands the native deferred credits (807bf4ee -> 807bd023).
         * Complete this consumed command, stop this queue, then notify. */
        if (ring_id < A53IO_MAX_IRINGS && s->irings[ring_id].initialized) {
            A53IoIRing *r = &s->irings[ring_id];
            r->fault = true;
            r->stopped = true;
            if (!a53io_publish_rp(s, r)) {
                return;
            }
        }
        qw0 = 1ULL |
              ((uint64_t)(ring_id & 0x1f) << 3) |
              ((uint64_t)(0x80U | (err_code & 0x7f)) << 8) |
              ((uint64_t)seq << 16) |
              ((uint64_t)tag << 32);
    }
    a53io_post_completion(s, qw0, opcode & 0x7f, result);
}

/* 07.00 80b79230 supplies device IOVAs, not host virtual addresses.
 * IRing +0x20 in the host descriptor points at a controller-owned LE32:
 *   low bits = consumed word index (807d599a..59a8 masks by num_words-1)
 *   bit 30 = initialized/quiescent handshake (807be072, 807bcb65)
 *   bit 31 = stopped on error, cleared by host acknowledgment (807bcd8d).
 * Host producer indexes arrive through the mailbox; do not read our own DMA
 * cursor back as host input. The following dword is not ours to overwrite.
 */
static bool a53io_publish_rp(Mp4FwState *s, A53IoIRing *r)
{
    uint8_t word[4];
    stl_le_p(word, r->rp | (r->initialized ? A53IO_PTR_ACTIVE : 0) |
             (r->fault ? A53IO_PTR_FAULT : 0));
    return pci_dma_write(s->dev, r->ptr_iova, word, sizeof(word)) == MEMTX_OK;
}

static bool a53io_ring_memory(Mp4FwState *s, uint64_t ring, uint64_t count,
                              unsigned entry_size, uint64_t pointer, bool output)
{
    return !(pointer & 3) && !(ring & 3) &&
           prospero_dma_ram_ok(s->dev, pointer, 4, true, A53IO_DMA_LIMIT) &&
           (!count || prospero_dma_ram_ok(s->dev, ring, count * entry_size,
                                          output, A53IO_DMA_LIMIT));
}

static void a53io_handle_boot_config(Mp4FwState *s, uint64_t cfg_iova)
{
    uint8_t hdr[0x40];
    A53IoIRing rings[A53IO_MAX_IRINGS] = { 0 };
    A53IoORing oring = { 0 };
    uint64_t mailboxes = 0;
    uint64_t pos = sizeof(hdr);
    unsigned iring_cnt = 0;

    /* A new config revokes the previous DMA queue ownership immediately. */
    s->a53io_ready = false;
    s->media_attached = false;
    s->scf_ebuf_registered = false;
    s->scf_ebuf_iova = 0;
    s->scf_ebuf_count = 0;
    s->scf_ebuf_filter = 0;
    s->scf_polls = 0;
    for (unsigned i = 0; i < A53IO_MAX_IRINGS; i++) {
        A53IoIRing *r = &s->irings[i];
        if (r->valid && r->initialized) {
            r->initialized = false;
            if (prospero_dma_ram_ok(s->dev, r->ptr_iova, 4, true,
                                    A53IO_DMA_LIMIT)) {
                a53io_publish_rp(s, r);
            }
        }
    }
    memset(s->irings, 0, sizeof(s->irings));
    memset(&s->oring, 0, sizeof(s->oring));
    if (!prospero_dma_ram_ok(s->dev, cfg_iova, sizeof(hdr), false,
                             A53IO_DMA_LIMIT) ||
        pci_dma_read(s->dev, cfg_iova, hdr, sizeof(hdr)) != MEMTX_OK) {
        goto invalid;
    }
    uint16_t num_tlvs = lduw_le_p(hdr + 2);
    uint64_t total_size = ldq_le_p(hdr + 8);
    if (lduw_le_p(hdr) != 1 || ldl_le_p(hdr + 4) != 0x0abe4001 ||
        total_size < sizeof(hdr) || total_size > 0x10000 || !num_tlvs ||
        !prospero_dma_ram_ok(s->dev, cfg_iova, total_size, false,
                             A53IO_DMA_LIMIT)) {
        goto invalid;
    }

    for (unsigned t = 0; t < num_tlvs; t++) {
        uint8_t thdr[16];
        if (pos > total_size || total_size - pos < sizeof(thdr) ||
            pci_dma_read(s->dev, cfg_iova + pos, thdr, sizeof(thdr)) != MEMTX_OK) {
            goto invalid;
        }
        uint32_t type = ldl_le_p(thdr);
        uint32_t size = ldl_le_p(thdr + 4);
        uint32_t count = ldl_le_p(thdr + 8);
        if (size < sizeof(thdr) || size > total_size - pos) {
            goto invalid;
        }
        if (type == A53IO_TLV_IRING || type == A53IO_TLV_ORING) {
            if (count > (size - sizeof(thdr)) / 0x20 ||
                (type == A53IO_TLV_ORING && (count != 1 || oring.valid))) {
                goto invalid;
            }
            for (unsigned i = 0; i < count; i++) {
                uint8_t desc[0x20];
                if (pci_dma_read(s->dev, cfg_iova + pos + 16 + (uint64_t)i * 32,
                                 desc, sizeof(desc)) != MEMTX_OK) {
                    goto invalid;
                }
                uint32_t rid = ldl_le_p(desc);
                uint32_t n = ldl_le_p(desc + 4);
                uint64_t ring = ldq_le_p(desc + 8);
                uint64_t ptr = ldq_le_p(desc + 16);
                uint16_t mbx = lduw_le_p(desc + 24);
                /* A zero-sized native input-ring descriptor is disabled. */
                if ((n && (n < 2 || n > 65536 || !is_power_of_2(n))) ||
                    mbx > 0x2d || (mailboxes & (1ULL << mbx)) ||
                    !a53io_ring_memory(s, ring, n,
                                      type == A53IO_TLV_IRING ? 4 : 32, ptr,
                                      type == A53IO_TLV_ORING)) {
                    goto invalid;
                }
                mailboxes |= 1ULL << mbx;
                if (type == A53IO_TLV_IRING) {
                    if (rid >= A53IO_MAX_IRINGS || rings[rid].valid) {
                        goto invalid;
                    }
                    rings[rid] = (A53IoIRing) {
                        .valid = true, .ring_id = rid, .num_words = n,
                        .ring_iova = ring, .ptr_iova = ptr, .mbx_reg = mbx,
                    };
                    iring_cnt++;
                } else {
                    if (!n) {
                        goto invalid;
                    }
                    oring = (A53IoORing) {
                        .valid = true, .num_entries = n, .ring_iova = ring,
                        .ptr_iova = ptr, .mbx_reg = mbx,
                    };
                }
            }
        }
        pos += size;
    }
    if (!rings[0].valid || !rings[0].num_words || !oring.valid) {
        goto invalid;
    }

    /* All descriptors and complete RAM ranges have been validated first.
     * Install empty consumer queues and publish their initial DMA cursors.
     * Only active queues advertise acceptance; disabled rings stay inactive.
     * Payload RAM belongs to the host producer and is not cleared here. */
    memcpy(s->irings, rings, sizeof(rings));
    s->oring = oring;
    uint8_t zero[4] = { 0 };
    if (pci_dma_write(s->dev, oring.ptr_iova, zero, sizeof(zero)) != MEMTX_OK) {
        goto invalid;
    }
    for (unsigned i = 0; i < A53IO_MAX_IRINGS; i++) {
        A53IoIRing *r = &s->irings[i];
        if (!r->valid) {
            continue;
        }
        r->initialized = r->num_words != 0;
        if (!a53io_publish_rp(s, r)) {
            goto invalid;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io ring-init id=%u words=%u "
                      "ring=0x%"PRIx64" ptr=0x%"PRIx64" mbx=%u active=%u\n",
                      i, r->num_words, r->ring_iova, r->ptr_iova, r->mbx_reg,
                      r->initialized);
    }
    s->a53io_ready = true;
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io boot config @ 0x%"PRIx64
                  " initialized (tlvs=%u irings=%u oring=%u)\n",
                  cfg_iova, num_tlvs, iring_cnt, oring.num_entries);
    /* DMA cursors precede payload, output producer advance, and MSI vec 1. */
    if (a53io_post_completion(s, 4, 0, 0)) {
        return;
    }
invalid:
    s->a53io_ready = false;
    for (unsigned i = 0; i < A53IO_MAX_IRINGS; i++) {
        A53IoIRing *r = &s->irings[i];
        if (r->valid && r->initialized) {
            r->initialized = false;
            a53io_publish_rp(s, r);
        }
    }
    memset(s->irings, 0, sizeof(s->irings));
    memset(&s->oring, 0, sizeof(s->oring));
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io boot config rejected @ 0x%"
                  PRIx64"; no boot completion\n", cfg_iova);
}

static void a53io_exec_block_io(Mp4FwState *s, A53IoIRing *r, uint16_t seq,
                                const uint32_t *cmd, unsigned nwords,
                                bool is_write)
{
    uint8_t opcode = cmd[0] & 0x7f;
    if (nwords < 4) {
        a53io_post_cmd_completion(s, r->ring_id, seq, 0, opcode, 0,
                                  A53IO_ERR_GENERIC);
        return;
    }

    uint64_t dma_iova = ((uint64_t)(cmd[0] >> 12) << 32) | (uint64_t)cmd[1];
    uint64_t byte_off = (uint64_t)cmd[2] << 16;
    uint32_t tag = cmd[3];

    bool blk_writable = false;
    BlockBackend *blk = a53io_get_blk(s, &blk_writable);
    if (!blk || !blk_is_available(blk) || (is_write && !blk_writable)) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io %s ring=%u off=0x%" PRIx64
                      " failed: %s\n",
                      is_write ? "WRITE" : "READ", r->ring_id, byte_off,
                      (!blk || !blk_is_available(blk))
                          ? "no backing block device" : "read-only backing device");
        a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode, 0,
                                  A53IO_ERR_GENERIC);
        return;
    }

    int64_t blk_len = blk_getlength(blk);
    if (blk_len < 0 || byte_off + A53IO_BLOCK_SIZE > (uint64_t)blk_len) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io %s ring=%u off=0x%" PRIx64
                      " out of bounds (len=0x%" PRIx64 ")\n",
                      is_write ? "WRITE" : "READ", r->ring_id, byte_off,
                      (uint64_t)(blk_len > 0 ? blk_len : 0));
        a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode, 0,
                                  A53IO_ERR_GENERIC);
        return;
    }

    g_autofree uint8_t *buf = g_malloc(A53IO_BLOCK_SIZE);
    int rc;
    if (is_write) {
        if (pci_dma_read(s->dev, dma_iova, buf, A53IO_BLOCK_SIZE) != MEMTX_OK) {
            a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode, 0,
                                      A53IO_ERR_GENERIC);
            return;
        }
        rc = blk_pwrite(blk, byte_off, A53IO_BLOCK_SIZE, buf, 0);
    } else {
        rc = blk_pread(blk, byte_off, A53IO_BLOCK_SIZE, buf, 0);
        if (rc >= 0 &&
            pci_dma_write(s->dev, dma_iova, buf, A53IO_BLOCK_SIZE) != MEMTX_OK) {
            rc = -EIO;
        }
    }

    if (rc < 0) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io %s ring=%u off=0x%" PRIx64
                      " I/O error %d\n",
                      is_write ? "WRITE" : "READ", r->ring_id, byte_off, rc);
        a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode, 0,
                                  A53IO_ERR_GENERIC);
        return;
    }

    a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode,
                              A53IO_BLOCK_SIZE, 0);
}

static void a53io_geometry(Mp4FwState *s, A53IoIRing *r, uint16_t seq,
                           const uint32_t *cmd, unsigned nwords)
{
    uint32_t geometry;
    uint64_t capacity[3];
    uint8_t result[16];
    /* Builder 807d23a7..23ca: high IOVA bits in header[31:16], low
     * IOVA in w1; w2 is the requesting PID, not a transfer length. */
    uint64_t iova = ((uint64_t)(cmd[0] & 0xffff0000U) << 16) | (cmd[1] & ~7U);
    if (nwords != 3 || !s->media_attached ||
        prospero_titania_ftl_geometry(&geometry, capacity) ||
        !prospero_dma_ram_ok(s->dev, iova, sizeof(result), false, A53IO_DMA_LIMIT) ||
        !prospero_dma_ram_ok(s->dev, iova, sizeof(result), true, A53IO_DMA_LIMIT) ||
        pci_dma_read(s->dev, iova, result, sizeof(result)) != MEMTX_OK) {
        goto failed;
    }
    /* Native reference producer 8061a197..a1db, a4f5..a56d. Only the
     * defined fields are changed; preserve the caller's reserved bits. */
    unsigned unit = (geometry >> 16) & 0xff;
    unsigned lanes = geometry >> 24;
    uint64_t slc_sb = (uint64_t)(geometry & 0xffff) * lanes * 16384;
    uint64_t blocks = capacity[0] >> 16;
    if (!unit || !slc_sb || blocks > 0x0fffffff ||
        capacity[2] % slc_sb || capacity[0] % (3 * slc_sb) ||
        capacity[2] / slc_sb > 0xffff || capacity[0] / (3 * slc_sb) > 0xffff) {
        goto failed;
    }
    unsigned kind = unit == 1 ? 0 : unit == 2 ? 1 : unit == 4 ? 2 : 3;
    uint64_t q0 = (ldq_le_p(result) & 0xf0000000ULL) | blocks |
                 (capacity[0] / (3 * slc_sb) << 32) |
                 (capacity[2] / slc_sb << 48);
    uint64_t q1 = (ldq_le_p(result + 8) & ~0xffffffULL) |
                 (((geometry & 0xffff) * unit / 4) & 0xffff) |
                 ((uint64_t)((lanes / unit) & 0x3f) << 16) |
                 ((uint64_t)kind << 22);
    stq_le_p(result, q0);
    stq_le_p(result + 8, q1);
    if (pci_dma_write(s->dev, iova, result, sizeof(result)) != MEMTX_OK) {
        goto failed;
    }
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io geometry iova=0x%"PRIx64
                  " q0=%016"PRIx64" q1=%016"PRIx64"\n", iova, q0, q1);
    a53io_post_cmd_completion(s, r->ring_id, seq, 0, 0x60, 0, 0);
    return;
failed:
    a53io_post_cmd_completion(s, r->ring_id, seq, 0, 0x60, 0, A53IO_ERR_GENERIC);
}

/* Original 7.00 named builders: 807ce300/create, e530/delete,
 * e950/activate, ebb0/deactivate; 807d2170/query. Ring 1 carries LP
 * mutations and ring 3 queries. Activation and deactivation share 23/33;
 * bit 28 distinguishes them. Opcode 21/31 is expand, not activate.
 * Complete only after actual metadata/data work; query DMA precedes CQ/MSI. */
static void a53io_exec_lp(Mp4FwState *s, A53IoIRing *r, uint16_t seq,
                          const uint32_t *cmd, unsigned nwords)
{
    uint8_t opcode = cmd[0] & 0x7f;
    bool query = opcode == 0x1e || opcode == 0x1f;
    unsigned ns = query ? (opcode == 0x1e ? 2 : 3) :
                         (opcode < 0x30 ? 2 : 3);
    unsigned id = (cmd[0] >> 12) & (ns == 2 ? 0x3fff : 0x1ff);
    unsigned blocks = 0;
    TitaniaLpOp op = TITANIA_LP_QUERY;
    uint32_t tag = nwords > 1 ? cmd[nwords - 1] : 0;
    uint64_t descriptor = 0;
    int status = -EINVAL;
    if (!s->media_attached) {
        goto done;
    }
    if (query) {
        if (nwords != 4 || (cmd[2] & 0xffff0000)) {
            goto done;
        }
        uint64_t iova = cmd[1] | ((uint64_t)cmd[2] << 32);
        if (!prospero_dma_ram_ok(s->dev, iova, 4096, true, A53IO_DMA_LIMIT)) {
            goto done;
        }
        status = prospero_titania_ftl_lp(ns, id, op, 0, &descriptor);
        if (!status) {
            uint8_t response[4096] = { 0 };
            stq_le_p(response, descriptor);
            if (pci_dma_write(s->dev, iova, response, sizeof(response)) != MEMTX_OK) {
                status = -EIO;
            }
        }
    } else {
        switch (opcode & 0xf) {
        case 0: op = TITANIA_LP_CREATE; break;
        case 2: op = TITANIA_LP_DELETE; break;
        case 3:
            op = cmd[0] & (1U << 28) ? TITANIA_LP_ACTIVATE : TITANIA_LP_DEACTIVATE;
            break;
        default: goto done;
        }
        bool sized = op == TITANIA_LP_CREATE;
        if (nwords != (sized && ns == 2 ? 3 : 2)) {
            goto done;
        }
        if (sized) {
            unsigned mask = ns == 2 ? 0xffff : 0x1ff;
            unsigned value = ns == 2 ? cmd[1] : (cmd[0] >> 21);
            if (value & ~mask) {
                goto done;
            }
            blocks = (value & mask) + 1;
        } else if (op == TITANIA_LP_ACTIVATE || op == TITANIA_LP_DEACTIVATE) {
            /* Mode 0. Activation also carries a synchronous/async hint at
             * bit 27; synchronous durability satisfies either request.
             * NS2 adds bit 30 for activation and bit 31 for deactivation. */
            uint32_t mask = op == TITANIA_LP_ACTIVATE ? 0xf0000000 : 0xf8000000;
            uint32_t flags = op == TITANIA_LP_ACTIVATE ? 0x10000000 : 0;
            if (ns == 2) {
                flags |= op == TITANIA_LP_ACTIVATE ? 0x40000000 : 0x80000000;
            }
            if ((cmd[0] & mask) != flags) {
                goto done;
            }
        }
        status = prospero_titania_ftl_lp(ns, id, op, blocks, &descriptor);
    }
done:
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io lp opc=%02x ns=%u id=%u "
                  "blocks=%u descriptor=%016"PRIx64" status=%d\n",
                  opcode, ns, id, blocks, descriptor, status);
    /* Native converter 816f87fc: 30->EINVAL, 3a->ENOENT, 3b->EEXIST.
     * Other failures retain the established generic-I/O recovery path;
     * do not invent the additional firmware context needed by code 7a. */
    uint8_t error = status ? A53IO_ERR_GENERIC : 0;
    if (status == -EINVAL) error = 0x30;
    if (status == -ENOENT) error = 0x3a;
    if (status == -EEXIST) error = 0x3b;
    a53io_post_cmd_completion(s, r->ring_id, seq, tag, opcode, 0,
                              error);
}

/*
 * SceSysCore eventMonitorInit "scf ebuf" interface (ring-0 opcode 0x70).
 * Three sub-commands, distinguished by
 * word0[15:12] (the kernel sub-code 0x43/0x44 the dispatcher encodes there):
 *     3 = buffer-register : event-buffer IOVA (w1 | w3<<32), count w4  (seq 1)
 *     4 = filter-set      : event filter mask (w1 | w2<<32)            (seq 6)
 *   else (0xe) = event-poll : request pending events (token in w2)     (repeats)
 *
 * The kernel registration path (807c2070 -> submit 8087ba30 -> wait 8087e520
 * with a NULL result pointer) reads only the 16-bit completion status and
 * requires it to be 0; no data is DMA'd back. Every other opcode-0x70 completion
 * the model emitted so far was the generic error (0x3f -> guest 0x5), and the
 * guest correlated those to the right requests ("set_scf_ebuf_buffer/filter:
 * failed: 0x5"). Keeping the same seq/tag and only clearing the error therefore
 * yields a completion the guest reads as success.
 *
 * The emulated platform generates no real storage hotplug/error events, so the
 * honest reply to a poll is "no event pending" (result 0). This accepts a
 * registration the device genuinely honours and reports the true empty-event
 * state. No event, link, device identity or credential is fabricated, and the
 * recorded buffer is never written (there is nothing real to deposit).
 */
static void a53io_scf_event(Mp4FwState *s, A53IoIRing *r, uint16_t seq,
                            const uint32_t *cmd, unsigned nwords)
{
    unsigned sub = (cmd[0] >> 12) & 0xf;
    uint32_t tag = nwords >= 4 ? cmd[3] : 0;

    if (sub == 3 && nwords >= 5) {              /* buffer-register */
        s->scf_ebuf_iova = (uint64_t)cmd[1] | ((uint64_t)cmd[3] << 32);
        s->scf_ebuf_count = cmd[4];
        s->scf_ebuf_registered = true;
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io scf ebuf buffer "
                      "iova=0x%" PRIx64 " count=%u -> ok\n",
                      s->scf_ebuf_iova, s->scf_ebuf_count);
    } else if (sub == 4 && nwords >= 3) {       /* filter-set */
        s->scf_ebuf_filter = (uint64_t)cmd[1] | ((uint64_t)cmd[2] << 32);
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io scf ebuf filter "
                      "mask=0x%" PRIx64 " -> ok\n", s->scf_ebuf_filter);
    } else if (sub == 0xe || s->scf_ebuf_registered) { /* event-poll */
        if (s->scf_polls < 4) {
            qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io scf ebuf poll sub=%u "
                          "w0=0x%08x token=0x%x -> no event\n", sub, cmd[0],
                          nwords >= 3 ? cmd[2] : 0);
        }
        s->scf_polls++;
    } else {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io scf ebuf unknown sub=%u "
                      "w0=0x%08x -> err\n", sub, cmd[0]);
        a53io_post_cmd_completion(s, r->ring_id, seq, tag, 0x70, 0,
                                  A53IO_ERR_GENERIC);
        return;
    }
    /* Success, empty result: registration checks only status 0; a poll with no
     * pending event returns result 0. Success (unlike the error path) does not
     * stop the ring, so real storage traffic on ring 0 is unaffected. */
    a53io_post_cmd_completion(s, r->ring_id, seq, tag, 0x70, 0, 0);
}

static void a53io_drain_iring(Mp4FwState *s, A53IoIRing *r)
{
    if (!r->valid || r->num_words == 0) {
        return;
    }

    if (!r->initialized || r->stopped || r->wp >= r->num_words) {
        return;
    }
    uint16_t rp = r->rp;

    unsigned budget = r->num_words;
    while (rp != r->wp && budget-- > 0) {
        uint32_t w0 = 0;
        if (pci_dma_read(s->dev, r->ring_iova + (uint64_t)rp * 4,
                         &w0, sizeof(w0)) != MEMTX_OK) {
            break;
        }
        uint8_t opcode = w0 & 0x7f;
        unsigned payload_words = (w0 >> 8) & 0xf;
        unsigned total_words = 1 + payload_words;

        uint32_t avail = (r->wp >= rp) ? (r->wp - rp)
                                       : (r->num_words - rp + r->wp);
        if (avail < total_words) {
            break;
        }

        uint32_t cmd[16] = { 0 };
        uint16_t cur = rp;
        for (unsigned i = 0; i < total_words; i++) {
            if (pci_dma_read(s->dev, r->ring_iova + (uint64_t)cur * 4,
                             &cmd[i], sizeof(uint32_t)) != MEMTX_OK) {
                return;
            }
            cur = (cur + 1 < r->num_words) ? (cur + 1) : 0;
        }

        rp = cur;
        r->rp = rp;
        if (!a53io_publish_rp(s, r)) {
            r->initialized = false;
            return;
        }

        uint16_t seq = (uint16_t)r->seq;
        r->seq += total_words;
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io consume ring=%u seq=%u "
                      "rp=%u wp=%u words=%u cmd=%08x %08x %08x %08x "
                      "%08x %08x %08x %08x\n", r->ring_id, seq, r->rp,
                      r->wp, total_words, cmd[0], cmd[1], cmd[2], cmd[3],
                      cmd[4], cmd[5], cmd[6], cmd[7]);

        if (r->ring_id == 0 && (opcode == 0x51 || opcode == 0x52)) {
            uint32_t geometry;
            uint64_t capacity[3];
            int media = prospero_titania_ftl_geometry(&geometry, capacity);
            bool writable;
            BlockBackend *legacy = media == -ENODEV ? a53io_get_blk(s, &writable) : NULL;
            bool available = !media || (legacy && blk_getlength(legacy) > 0);
            if (opcode == 0x51 && !available) {
                qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io attach medium "
                              "unavailable status=%d\n", media);
                a53io_post_cmd_completion(s, 0, seq, 0, opcode, 0, A53IO_ERR_GENERIC);
                return;
            }
            s->media_attached = opcode == 0x51;
            qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io admin opc=0x%02x "
                          "ring=0 completed\n", opcode);
            a53io_post_cmd_completion(s, 0, seq, 0, opcode, 0, 0);
        } else if (r->ring_id == 0 && opcode == 0x60) {
            a53io_geometry(s, r, seq, cmd, total_words);
        } else if (r->ring_id == 0 && opcode == 0x70) {
            a53io_scf_event(s, r, seq, cmd, total_words);
        } else if ((r->ring_id == 1 &&
                    ((opcode >= 0x20 && opcode <= 0x23) ||
                     (opcode >= 0x30 && opcode <= 0x33))) ||
                   (r->ring_id == 3 && (opcode == 0x1e || opcode == 0x1f))) {
            a53io_exec_lp(s, r, seq, cmd, total_words);
        } else if (r->ring_id >= 2 && r->ring_id <= 7 && opcode == 0x10) {
            a53io_exec_block_io(s, r, seq, cmd, total_words, false);
        } else if (r->ring_id >= 2 && r->ring_id <= 7 && opcode == 0x50) {
            a53io_exec_block_io(s, r, seq, cmd, total_words, true);
        } else {
            qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io unhandled ring=%u "
                          "opc=0x%02x words=%u\n", r->ring_id, opcode, total_words);
            a53io_post_cmd_completion(s, r->ring_id, seq,
                                      total_words >= 4 ? cmd[3] : 0,
                                      opcode, 0, A53IO_ERR_GENERIC);
        }
        if (r->stopped) {
            return;
        }
    }
}

static void mp4_a53mm_post_ready(PCIDevice *d)
{
    uint64_t cfg[6] = { 0 };
    if (pci_dma_read(d, MP4_A53MM_CFG_IOVA, cfg, sizeof(cfg)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53mm cfg DMA-read failed at "
                      "0x%" PRIx64 "\n", MP4_A53MM_CFG_IOVA);
        return;
    }
    if ((cfg[5] & 0xffffffffULL) != MP4_A53MM_CFG_MAGIC) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53mm cfg unexpected magic "
                      "0x%" PRIx64 "\n", cfg[5]);
        return;
    }
    uint64_t rsp_ring = ((cfg[1] & 0xffffffffffffULL) + 0x3fULL) & ~0x3fULL;
    uint32_t rsp_shift = (uint32_t)((cfg[2] >> 24) & 0xf);
    uint64_t rsp_bytes = 0x40ULL << rsp_shift;
    uint64_t rsp_wp = rsp_ring + rsp_bytes + 0x50ULL;

    /* 32-byte A53MM ready message: (word0 & 0xff07) == 4, subtype (byte1) == 0 */
    uint8_t msg[32] = { 0 };
    stl_le_p(msg, 0x00000004);
    uint64_t wp = 1;

    if (pci_dma_write(d, rsp_ring, msg, sizeof(msg)) != MEMTX_OK ||
        pci_dma_write(d, rsp_wp, &wp, sizeof(wp)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53mm ready DMA-write failed "
                      "(ring=0x%" PRIx64 " wp=0x%" PRIx64 ")\n",
                      rsp_ring, rsp_wp);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53mm ready posted "
                  "(ring=0x%" PRIx64 " wp=0x%" PRIx64 " shift=%u), raising MSI vec 2\n",
                  rsp_ring, rsp_wp, rsp_shift);
    prospero_regfn_msi(d, 2);
}

static void mp4_hook(void *opaque, int bar, uint64_t offset, uint64_t value,
                     unsigned size, uint8_t *store)
{
    Mp4FwState *s = opaque;
    PCIDevice *d = s->dev;

    if (bar != 2 || size != 4) {
        return;
    }

    if (offset == MP4_A53IO_CFG_LO) {
        s->a53io_cfg_lo = (uint32_t)value;
        s->a53io_cfg_lo_valid = true;
        return;
    }
    if (offset == MP4_A53IO_CFG_HI) {
        if (s->a53io_cfg_lo_valid) {
            uint64_t cfg_iova = ((uint64_t)(uint32_t)value << 32) |
                                (uint64_t)s->a53io_cfg_lo;
            s->a53io_cfg_lo_valid = false;
            a53io_handle_boot_config(s, cfg_iova);
        }
        return;
    }

    if (offset >= MP4_MBX_BASE && offset < MP4_A53IO_CFG_LO &&
        ((offset - MP4_MBX_BASE) & (MP4_MBX_STRIDE - 1)) == 0) {
        uint16_t reg = (uint16_t)((offset - MP4_MBX_BASE) >> 12);
        if (s->a53io_ready) {
            if (s->oring.valid && reg == s->oring.mbx_reg) {
                s->oring.rp = (uint32_t)(value & 0x3fffffffU);
                return;
            }
            for (unsigned i = 0; i < A53IO_MAX_IRINGS; i++) {
                if (s->irings[i].valid && s->irings[i].mbx_reg == reg) {
                    A53IoIRing *r = &s->irings[i];
                    unsigned control = ((uint32_t)value >> 30);
                    uint16_t wp = value & 0xffffU;
                    if (!r->initialized || wp >= r->num_words) {
                        return;
                    }
                    /* Original recovery 807bcc88 advances past discarded
                     * queued words with control=3; 807bce24 acknowledges
                     * the fault with control=0; 807bcfd7 resumes with 1.
                     * These are cursor/ownership operations, not successful
                     * completions for the discarded commands. */
                    if (r->fault && control == 3) {
                        r->rp = wp;
                        /* Recovery copies pending commands to the discarded
                         * producer position and reassigns their RIDs to that
                         * ring index (807bcf66..99); 807bcfbd..fc5 likewise
                         * rebases the host sequence. Reset our sequence too.
                         * Keeping its previous epoch loses native completions. */
                        r->seq = wp;
                        a53io_publish_rp(s, r);
                    } else if (r->fault && control == 0) {
                        r->fault = false;
                        a53io_publish_rp(s, r);
                    } else if (control == 2) {
                        r->stopped = true;
                        a53io_publish_rp(s, r);
                    } else if (!r->fault) {
                        if (control == 1) {
                            r->stopped = false;
                        }
                        r->wp = wp;
                        a53io_drain_iring(s, r);
                        return;
                    }
                    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io ring-control "
                                  "id=%u control=%u rp=%u wp=%u fault=%u stopped=%u\n",
                                  i, control, r->rp, wp, r->fault, r->stopped);
                    return;
                }
            }
        }
        if (offset == 0xcf000 && value == 1) {
            mp4_a53mm_post_ready(d);
            return;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: BAR2 ring/doorbell +0x%06"
                      PRIx64 " = 0x%08" PRIx64 "\n", offset, value);
        return;
    }

    if (offset != MP4_POST) {
        return;
    }
    if ((value & 0xfffff000) == MP4_POST_PARAM) {
        uint64_t iova = ldl_le_p(store + MP4_PARAM_IOVA);
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: parameter block posted "
                      "(0x%08" PRIx64 ", reg_f7=0x%" PRIx64 "), HLE ready\n",
                      value, iova);
        stl_le_p(store + MP4_STATUS, MP4_SIG_READY | (value & 0xfff));
        prospero_regfn_msi(d, 0);
    } else {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: post 0x%08" PRIx64
                      " not emulated\n", value);
    }
}

static void mp4_fw_reset(void *opaque)
{
    Mp4FwState *s = opaque;

    /* A machine/device reset revokes the old guest DMA configuration.
     * Keep the backing medium and its permissions; reset never erases it.
     * Other register-store devices retain their existing reset behavior. */
    s->a53io_cfg_lo_valid = false;
    s->a53io_cfg_lo = 0;
    s->a53io_ready = false;
    s->media_attached = false;
    memset(s->irings, 0, sizeof(s->irings));
    memset(&s->oring, 0, sizeof(s->oring));
    for (unsigned mbx = 0; mbx <= 0x2f; mbx++) {
        prospero_regfn_preset(s->dev, 2, MP4_MBX_BASE +
                             mbx * MP4_MBX_STRIDE, 0);
    }
    prospero_regfn_preset(s->dev, 2, MP4_POST, 0);
    prospero_regfn_preset(s->dev, 2, MP4_PARAM_IOVA, 0);
    prospero_regfn_preset(s->dev, 2, MP4_STATUS, MP4_SIG_BOOT);
}

void prospero_mp4_fw_attach(PCIDevice *mp4)
{
    Mp4FwState *s = g_new0(Mp4FwState, 1);
    s->dev = mp4;
    mp4_fw_reset(s);
    prospero_regfn_add_hook(mp4, mp4_hook, s);
    prospero_regfn_add_reset_hook(mp4, mp4_fw_reset, s);
}
