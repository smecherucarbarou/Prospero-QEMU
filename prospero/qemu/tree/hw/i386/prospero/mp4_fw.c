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

typedef struct A53IoIRing {
    bool valid;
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

    uint64_t ptr_val = 0;
    if (pci_dma_read(s->dev, o->ptr_iova, &ptr_val, sizeof(ptr_val)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io oring ptr read failed "
                      "at 0x%" PRIx64 "\n", o->ptr_iova);
        return false;
    }
    uint32_t wp = (uint32_t)(ptr_val & 0x3fffffffULL);
    if (wp >= o->num_entries) {
        wp = 0;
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

    uint32_t next_wp = (wp + 1 < o->num_entries) ? (wp + 1) : 0;
    uint64_t new_ptr = (ptr_val & ~0x3fffffffULL) | (uint64_t)next_wp;
    if (pci_dma_write(s->dev, o->ptr_iova, &new_ptr, sizeof(new_ptr)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io oring ptr write failed "
                      "at 0x%" PRIx64 "\n", o->ptr_iova);
        return false;
    }
    o->wp = next_wp;
    prospero_regfn_msi(s->dev, 1);
    return true;
}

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
        qw0 = 1ULL |
              ((uint64_t)(ring_id & 0x1f) << 3) |
              ((uint64_t)(0x80U | (err_code & 0x7f)) << 8) |
              ((uint64_t)seq << 16) |
              ((uint64_t)tag << 32);
    }
    a53io_post_completion(s, qw0, opcode & 0x7f, result);
}

static void a53io_handle_boot_config(Mp4FwState *s, uint64_t cfg_iova)
{
    uint8_t hdr[0x40] = { 0 };
    if (pci_dma_read(s->dev, cfg_iova, hdr, sizeof(hdr)) != MEMTX_OK) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io cfg header DMA-read "
                      "failed at 0x%" PRIx64 "\n", cfg_iova);
        return;
    }
    uint16_t num_tlvs = lduw_le_p(hdr + 2);
    uint64_t total_size = ldq_le_p(hdr + 8);
    if (total_size < 0x40 || total_size > 0x10000) {
        total_size = 0x8c0;
    }

    memset(s->irings, 0, sizeof(s->irings));
    memset(&s->oring, 0, sizeof(s->oring));

    uint64_t pos = 0x40;
    unsigned iring_cnt = 0;
    for (unsigned t = 0; t < num_tlvs && pos + 16 <= total_size; t++) {
        uint8_t thdr[16] = { 0 };
        if (pci_dma_read(s->dev, cfg_iova + pos, thdr, sizeof(thdr)) != MEMTX_OK) {
            break;
        }
        uint32_t tlv_type = ldl_le_p(thdr + 0);
        uint32_t tlv_size = ldl_le_p(thdr + 4);
        uint32_t tlv_count = ldl_le_p(thdr + 8);
        if (tlv_size < 16 || pos + tlv_size > total_size) {
            break;
        }
        if (tlv_type == A53IO_TLV_IRING) {
            for (unsigned i = 0; i < tlv_count && 16 + (i + 1) * 0x20 <= tlv_size; i++) {
                uint8_t desc[0x20] = { 0 };
                if (pci_dma_read(s->dev, cfg_iova + pos + 16 + (uint64_t)i * 0x20,
                                 desc, sizeof(desc)) != MEMTX_OK) {
                    break;
                }
                uint32_t rid = ldl_le_p(desc + 0);
                if (rid >= A53IO_MAX_IRINGS) {
                    continue;
                }
                A53IoIRing *r = &s->irings[rid];
                r->valid = true;
                r->ring_id = rid;
                r->num_words = ldl_le_p(desc + 4);
                r->ring_iova = ldq_le_p(desc + 8);
                r->ptr_iova = ldq_le_p(desc + 16);
                r->mbx_reg = lduw_le_p(desc + 24);
                r->rp = 0;
                r->wp = 0;
                r->seq = 0;
                iring_cnt++;
            }
        } else if (tlv_type == A53IO_TLV_ORING && tlv_size >= 16 + 0x20) {
            uint8_t desc[0x20] = { 0 };
            if (pci_dma_read(s->dev, cfg_iova + pos + 16, desc, sizeof(desc)) == MEMTX_OK) {
                s->oring.valid = true;
                s->oring.num_entries = ldl_le_p(desc + 4);
                s->oring.ring_iova = ldq_le_p(desc + 8);
                s->oring.ptr_iova = ldq_le_p(desc + 16);
                s->oring.mbx_reg = lduw_le_p(desc + 24);
                s->oring.wp = 0;
                s->oring.rp = 0;
            }
        }
        pos += tlv_size;
    }

    s->a53io_ready = s->oring.valid;
    qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io boot config @ 0x%" PRIx64
                  " parsed (tlvs=%u irings=%u oring=%s entries=%u mbx=0x%x)\n",
                  cfg_iova, num_tlvs, iring_cnt,
                  s->oring.valid ? "ok" : "none",
                  s->oring.num_entries, s->oring.mbx_reg);

    if (s->oring.valid) {
        /* Boot-complete event: type=4 (bits 2:0), subtype=0 (byte 1) -> 0x4 */
        a53io_post_completion(s, 0x00000004ULL, 0, 0);
    }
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

static void a53io_drain_iring(Mp4FwState *s, A53IoIRing *r)
{
    if (!r->valid || r->num_words == 0) {
        return;
    }

    uint16_t rp = r->rp;
    if (r->ptr_iova) {
        uint16_t mem_rp = 0;
        if (pci_dma_read(s->dev, r->ptr_iova, &mem_rp, sizeof(mem_rp)) == MEMTX_OK) {
            rp = mem_rp;
        }
    }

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
        if (r->ptr_iova) {
            uint16_t rp_le = cpu_to_le16(rp);
            pci_dma_write(s->dev, r->ptr_iova, &rp_le, sizeof(rp_le));
        }

        uint16_t seq = (uint16_t)r->seq;
        r->seq += total_words;

        if (r->ring_id == 0 && (opcode == 0x51 || opcode == 0x52)) {
            qemu_log_mask(LOG_UNIMP, "prospero-mp4: a53io admin opc=0x%02x "
                          "ring=0 completed\n", opcode);
            a53io_post_cmd_completion(s, 0, seq, 0, opcode, 0, 0);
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
                    s->irings[i].wp = (uint16_t)(value & 0xffffU);
                    a53io_drain_iring(s, &s->irings[i]);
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

void prospero_mp4_fw_attach(PCIDevice *mp4)
{
    Mp4FwState *s = g_new0(Mp4FwState, 1);
    s->dev = mp4;
    prospero_regfn_preset(mp4, 2, MP4_STATUS, MP4_SIG_BOOT);
    prospero_regfn_add_hook(mp4, mp4_hook, s);
}
