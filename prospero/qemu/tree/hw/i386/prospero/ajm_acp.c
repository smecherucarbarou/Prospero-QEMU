/*
 * Prospero AJM/ACP job engine (functional HLE of the ACP DSP's batch service).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The AJM PCI function (1022:13eb) is an AMD ACP with Tensilica Xtensa DSPs.
 * The 07.00 kernel loads its DSP OS ("uOS", embedded at 81960b60) and codec
 * images into the 8 MiB AJM area and exchanges work through shared memory.
 * This file executes the batches the kernel submits, on the host, instead of
 * interpreting the Xtensa code. Contract (kernel 07.00, slide 0):
 *  - AJM area: physical base = firmware DMA source (BAR0 0x000/0x100,
 *    written by the uOS boot 80637190; 0xd38 = base >> 26), 1 KiB
 *    fragments, fragment N at base + N * 0x400 (fragToAddr 80813070).
 *  - shm = the fragments right after the uOS image: the kernel copies the
 *    image to fragment 0 and places shm at ceil(size / 1 KiB) (808f78f4..
 *    808f79c1); BAR0 0x950 holds that rounded size (80637190).
 *  - ring r at shm + r * 0x408: +0x200 SCRATCH index of the read pointer,
 *    +0x204 SCRATCH index of the write pointer, +0x208 256 u32 slots
 *    (submit 80a48e60: slot = arg << 10 | batch id). SCRATCH n = BAR0
 *    0xc00 + 4n. Doorbell: BAR0 0x1390, bit r = ring r (80637b30).
 *  - shm[0x000..0x1ff]: u16 main command fragment per batch id.
 *  - batch commands (decoder ajmBatchDumpAcpBatch 805732b0): opcode =
 *    word >> 28: 0 Job ([27:12] instance fragment, [11:1] length), 1 Data,
 *    2 Sideband ([27] out, [26:17] start, [16:7] end - 1, [6:0] count of
 *    u16 fragment indices that follow), 3 Ctrl ([26:0] flags, [27] extra
 *    word), 4 Run, 5 Flush, 6 Codec (two words: [27:12] codec fragment,
 *    low byte subtype; codec id = first byte of that fragment), 7 Inval,
 *    8 Direct; word 0 = End.
 *  - completion (80a48f80): game ids 0x00..0xcf toggle bit id of the
 *    bitmap at shm + 0x1340, system ids 0xd0..0xff bit (id + 0x30) & 0xff
 *    at shm + 0x1380 (the kernel compares the bit with its phase); batch
 *    status dword at shm + 0x1fdc + id * 0x40 (0 = success); DSP -> host
 *    interrupt: BAR0 0x138c bit 16 (handler 806367c0, write-1-to-clear)
 *    plus MSI vector 0.
 *  - codec 15 = Opus CELT encoder, driven by libSceOpusCeltEnc (see
 *    ajm_celt.c for the job contract).
 * Unknown command forms fail the job or batch with an error status; no
 * completion is reported for work that was not done.
 */
#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "hw/pci/pci_device.h"
#include "system/dma.h"
#include "hw/i386/prospero.h"
#include "ajm_acp.h"

#define AJM_FRAG            0x400u
#define AJM_INST_LIST_WORDS 16u
#define AJM_AREA_BYTES      (8u << 20)
#define AJM_SCRATCH(n)      (0xc00u + 4u * (n))
#define AJM_SCRATCH_N       48u
#define AJM_FW_DMA_LO       0x000u
#define AJM_FW_DMA_HI       0x100u
#define AJM_FW_DMA_GO       0x700u
#define AJM_FW_WINDOW       0x950u
#define AJM_DSP_INTR_STAT   0x138cu
#define AJM_DSP_DOORBELL    0x1390u
#define AJM_INTR_BATCH_DONE (1u << 16)
#define AJM_RINGS           3u
#define AJM_RING_STRIDE     0x408u
#define AJM_CMD_WORDS_MAX   512u     /* two fragments */

typedef struct AjmAcp {
    PCIDevice *dev;
    uint8_t *bar0;
    uint64_t base;          /* physical base of the AJM area (0 = unknown) */
    uint32_t intr_stat;     /* shadow of 0x138c (write-1-to-clear) */
    uint32_t pending_rings;
    QEMUTimer *timer;
    GHashTable *instances;  /* instance fragment -> AjmCodecInstance* */
    uint64_t batches, jobs, failures;
} AjmAcp;

static uint32_t reg(AjmAcp *s, uint32_t off)
{
    return ldl_le_p(s->bar0 + off);
}

static void set_reg(AjmAcp *s, uint32_t off, uint32_t v)
{
    stl_le_p(s->bar0 + off, v);
}

bool prospero_ajm_rw(AjmAcp *s, uint64_t off, void *buf, uint32_t len, bool wr)
{
    if (!s->base || off > AJM_AREA_BYTES || len > AJM_AREA_BYTES - off) {
        return false;
    }
    if ((wr ? pci_dma_write(s->dev, s->base + off, buf, len)
            : pci_dma_read(s->dev, s->base + off, buf, len)) != MEMTX_OK) {
        static unsigned logged;

        if (logged++ < 16) {
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-ajm: DMA %s 0x%" PRIx64
                          " (+0x%x) failed\n", wr ? "write" : "read",
                          s->base + off, len);
        }
        return false;
    }
    return true;
}

static bool rd32(AjmAcp *s, uint64_t off, uint32_t *v)
{
    uint32_t x;

    if (!prospero_ajm_rw(s, off, &x, 4, false)) {
        return false;
    }
    *v = le32_to_cpu(x);
    return true;
}

static bool wr32(AjmAcp *s, uint64_t off, uint32_t v)
{
    v = cpu_to_le32(v);
    return prospero_ajm_rw(s, off, &v, 4, true);
}

static uint64_t shm_off(AjmAcp *s)
{
    return reg(s, AJM_FW_WINDOW) & ~(AJM_FRAG - 1);
}

/* A sideband/data buffer: byte range across a list of fragments. */
static bool parse_buffer(const uint32_t *w, uint32_t n, uint32_t *used,
                         AjmBuffer *b)
{
    uint32_t count = w[0] & 0x7f, words = (count + 1) / 2;

    if (!count || count > AJM_BUF_FRAGS || 1 + words > n) {
        return false;
    }
    b->out = (w[0] >> 27) & 1;
    b->start = (w[0] >> 17) & 0x3ff;
    b->end = ((w[0] >> 7) & 0x3ff) + 1;
    b->count = count;
    for (uint32_t i = 0; i < count; i++) {
        b->frag[i] = (w[1 + i / 2] >> (16 * (i & 1))) & 0xffff;
    }
    if (count == 1 && b->end < b->start) {
        return false;
    }
    b->len = count == 1 ? b->end - b->start
                        : (AJM_FRAG - b->start) + (count - 2) * AJM_FRAG + b->end;
    *used = 1 + words;
    return true;
}

bool prospero_ajm_buffer_rw(AjmAcp *s, const AjmBuffer *b, uint32_t pos,
                            void *data, uint32_t len, bool wr)
{
    uint8_t *p = data;

    if (pos > b->len || len > b->len - pos) {
        return false;
    }
    pos += b->start;
    while (len) {
        uint32_t i = pos / AJM_FRAG, o = pos % AJM_FRAG;
        uint32_t lim = i + 1 == b->count ? b->end : AJM_FRAG;
        uint32_t n = MIN(len, lim - o);

        if (i >= b->count || o >= lim ||
            !prospero_ajm_rw(s, (uint64_t)b->frag[i] * AJM_FRAG + o, p, n, wr)) {
            return false;
        }
        p += n;
        pos += n;
        len -= n;
    }
    return true;
}

static void log_hex(const char *what, const uint8_t *p, uint32_t n)
{
    g_autoptr(GString) t = g_string_new(NULL);

    for (uint32_t i = 0; i + 4 <= n; i += 4) {
        g_string_append_printf(t, " %08x", ldl_le_p(p + i));
    }
    qemu_log_mask(LOG_UNIMP, "prospero-ajm:   %s%s\n", what, t->str);
}

/* A job this model can't run: its words, its instance and its buffers. */
static void explain_job(AjmAcp *s, uint32_t codec, uint32_t inst,
                        const uint32_t *w, uint32_t n)
{
    static uint32_t logged;
    uint8_t buf[64];

    if (!qemu_loglevel_mask(LOG_UNIMP) || logged >= 48u) {
        return;
    }
    logged++;
    qemu_log_mask(LOG_UNIMP, "prospero-ajm: job codec=%d instance=%u words=%u\n",
                  (int32_t)codec, inst, n);
    for (uint32_t i = 0; i < n; i += 8) {
        g_autofree char *at = g_strdup_printf("w%02u", i);

        log_hex(at, (const uint8_t *)(w + i), MIN(8u, n - i) * 4);
    }
    if (prospero_ajm_rw(s, (uint64_t)inst * AJM_FRAG, buf, sizeof(buf), false)) {
        log_hex("instance", buf, sizeof(buf));
    }
    for (uint32_t i = 0; i < n;) {
        uint32_t op = w[i] >> 28, used = 1;
        AjmBuffer b;

        if ((op == 1 || op == 2) && parse_buffer(w + i, n - i, &used, &b)) {
            uint32_t len = MIN(b.len, (uint32_t)sizeof(buf)) & ~3u;

            qemu_log_mask(LOG_UNIMP, "prospero-ajm:   %s %s %u bytes\n",
                          op == 1 ? "data" : "sideband", b.out ? "out" : "in", b.len);
            if (!b.out && prospero_ajm_buffer_rw(s, &b, 0, buf, len, false)) {
                log_hex("in", buf, len);
            }
        } else if (op == 3 || op == 4) {
            used = (w[i] & (1u << 27) ? 2 : 1) + (op == 4);
        }
        i += used;
    }
}

static bool run_job(AjmAcp *s, uint32_t codec, uint32_t inst,
                    const uint32_t *w, uint32_t n)
{
    AjmJob job = { .codec = codec, .instance = inst };

    for (uint32_t i = 0; i < n;) {
        uint32_t op = w[i] >> 28, used = 1;

        switch (op) {
        case 1:     /* Data */
        case 2: {   /* Sideband */
            AjmBuffer b;

            if (!parse_buffer(w + i, n - i, &used, &b)) {
                return false;
            }
            if (op == 1 && job.ndata < AJM_JOB_BUFS) {
                job.data[job.ndata++] = b;
            } else if (op == 2 && job.nside < AJM_JOB_BUFS) {
                job.side[job.nside++] = b;
            } else {
                return false;
            }
            break;
        }
        case 3:     /* Ctrl */
        case 4:     /* Run */
            job.flags |= w[i] & 0x7ffffff;
            job.has_run |= op == 4;
            if (w[i] & (1u << 27)) {        /* flag bits 27 and up */
                if (i + 1 >= n) {
                    return false;
                }
                job.flags |= (uint64_t)(w[i + 1] & 0x1fffff) << 27;
                used = 2;
            }
            used += op == 4 && i + used < n;    /* Run: one more word */
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "prospero-ajm: job op %u (0x%08x) not "
                          "modelled\n", op, w[i]);
            return false;
        }
        i += used;
    }
    s->jobs++;
    if (codec != UINT32_MAX && codec != 15) {
        explain_job(s, codec, inst, w, n);
    }
    return prospero_ajm_codec_job(s, s->instances, &job);
}

/* Execute one batch; returns the batch status for shm+0x1fdc+id*0x40. */
/*
 * The batch's main fragment (shm u16 table, also the slot argument) starts
 * with a fragment list { u16 count; u16 fragment[count] } naming the
 * fragments that hold the command words in order (the kernel's dumper
 * iterates exactly such a list, 80666d70/80574450: 1 KiB per fragment).
 */
static bool load_commands(AjmAcp *s, uint32_t id, uint32_t arg, uint32_t *w)
{
    uint16_t main, list[1 + 8];
    uint32_t n;

    if (!prospero_ajm_rw(s, shm_off(s) + id * 2, &main, 2, false)) {
        return false;
    }
    main = le16_to_cpu(main);
    if (arg != main) {
        qemu_log_mask(LOG_UNIMP, "prospero-ajm: batch %u slot fragment %u != "
                      "table fragment %u\n", id, arg, main);
    }
    if (!prospero_ajm_rw(s, (uint64_t)main * AJM_FRAG, list, sizeof(list), false)) {
        return false;
    }
    n = le16_to_cpu(list[0]);
    if (n < 1 || n > 8) {
        return false;
    }
    for (uint32_t i = 0; i < n && i * (AJM_FRAG / 4) < AJM_CMD_WORDS_MAX; i++) {
        uint32_t words = MIN(AJM_FRAG / 4, AJM_CMD_WORDS_MAX - i * (AJM_FRAG / 4));

        if (!prospero_ajm_rw(s, (uint64_t)le16_to_cpu(list[1 + i]) * AJM_FRAG,
                             w + i * (AJM_FRAG / 4), words * 4, false)) {
            return false;
        }
    }
    for (uint32_t i = 0; i < AJM_CMD_WORDS_MAX; i++) {
        w[i] = i < n * (AJM_FRAG / 4) ? le32_to_cpu(w[i]) : 0;
    }
    return true;
}

static uint32_t run_batch(AjmAcp *s, uint32_t id, uint32_t arg)
{
    uint32_t w[AJM_CMD_WORDS_MAX], codec = UINT32_MAX;

    memset(w, 0, sizeof(w));
    if (!load_commands(s, id, arg, w)) {
        qemu_log_mask(LOG_UNIMP, "prospero-ajm: batch %u: no command fragment list\n", id);
        return 1;
    }
    for (uint32_t i = 0; i < AJM_CMD_WORDS_MAX;) {
        uint32_t op = w[i] >> 28;

        if (w[i] == 0) {
            return 0;                                   /* End */
        }
        if (op == 6 && i + 1 < AJM_CMD_WORDS_MAX) {     /* Codec load */
            uint8_t id8;

            if (!prospero_ajm_rw(s, (uint64_t)((w[i] >> 12) & 0xffff) * AJM_FRAG,
                                 &id8, 1, false)) {
                return 1;
            }
            codec = (w[i] & 0xff) == 0 ? id8 : codec;   /* subtype 0 = codec */
            i += 2;
        } else if (op == 0) {                           /* Job */
            uint32_t inst = (w[i] >> 12) & 0xffff, len = (w[i] >> 1) & 0x7ff;
            uint32_t list = 0;

            /*
             * Jobs of /dev/ajm carry the number of words of a fragment list
             * here (two fragments each, dumper 13.20 0x32759b), those of
             * /dev/ajmi the only fragment. Fragments this low are the uOS
             * image, never an instance.
             */
            if (inst && inst <= AJM_INST_LIST_WORDS && inst <= len &&
                i + 1 + inst < AJM_CMD_WORDS_MAX) {
                list = inst;
                inst = w[i + 1] & 0xffff;
                i += list;
                len -= list;
            }
            if (i + 1 + len > AJM_CMD_WORDS_MAX ||
                !run_job(s, codec, inst, w + i + 1, len)) {
                explain_job(s, codec, inst, w + i + 1,
                            MIN(len, AJM_CMD_WORDS_MAX - i - 1));
                qemu_log_mask(LOG_UNIMP, "prospero-ajm: batch %u job at word %u"
                              " (0x%08x) failed\n", id, i - list, w[i - list]);
                return 1;
            }
            i += 1 + len;
        } else {
            qemu_log_mask(LOG_UNIMP, "prospero-ajm: batch %u command 0x%08x not "
                          "modelled\n", id, w[i]);
            return 1;
        }
    }
    return 1;                                           /* no End */
}

static void complete(AjmAcp *s, uint32_t id, uint32_t status)
{
    uint64_t shm = shm_off(s), word;
    uint32_t bit = id < 0xd0 ? id : (id + 0x30) & 0xff;
    uint64_t at = shm + (id < 0xd0 ? 0x1340 : 0x1380) + (bit >> 6) * 8;

    wr32(s, shm + 0x1fdc + (uint64_t)id * 0x40, status);
    if (prospero_ajm_rw(s, at, &word, 8, false)) {
        word = cpu_to_le64(le64_to_cpu(word) ^ (1ULL << (bit & 63)));
        prospero_ajm_rw(s, at, &word, 8, true);
    }
}

static void service_ring(AjmAcp *s, unsigned r)
{
    uint64_t ring = shm_off(s) + r * AJM_RING_STRIDE;
    uint32_t rpi, wpi;

    if (!rd32(s, ring + 0x200, &rpi) || !rd32(s, ring + 0x204, &wpi) ||
        rpi >= AJM_SCRATCH_N || wpi >= AJM_SCRATCH_N || rpi == wpi) {
        qemu_log_mask(LOG_UNIMP, "prospero-ajm: doorbell for unconfigured ring %u\n", r);
        return;
    }
    for (unsigned guard = 0; guard < 256; guard++) {
        uint32_t rp = reg(s, AJM_SCRATCH(rpi)) & 0xff, wp = reg(s, AJM_SCRATCH(wpi)) & 0xff;
        uint32_t slot, id, status;

        if (rp == wp || !rd32(s, ring + 0x208 + rp * 4, &slot)) {
            break;
        }
        id = slot & 0x3ff;
        if (id > 0xff) {
            status = 1;
        } else if ((slot >> 10) == 0x3fffff) {
            status = 0;     /* cancel request: nothing queued in this model */
            id = UINT32_MAX;
        } else {
            status = run_batch(s, id, slot >> 10);
        }
        if (id != UINT32_MAX && id <= 0xff) {
            complete(s, id, status);
            s->batches++;
            s->failures += status != 0;
            qemu_log_mask(LOG_UNIMP, "prospero-ajm: ring %u batch %u done status %u\n",
                          r, id, status);
        }
        set_reg(s, AJM_SCRATCH(rpi), (rp + 1) & 0xff);
    }
    s->intr_stat |= AJM_INTR_BATCH_DONE;
    set_reg(s, AJM_DSP_INTR_STAT, s->intr_stat);
    prospero_regfn_msi(s->dev, 0);
}

static void ajm_tick(void *opaque)
{
    AjmAcp *s = opaque;
    uint32_t rings = s->pending_rings;

    s->pending_rings = 0;
    for (unsigned r = 0; r < AJM_RINGS; r++) {
        if (rings & (1u << r)) {
            service_ring(s, r);
        }
    }
}

static void ajm_hook(void *opaque, int bar, uint64_t off, uint64_t v,
                     unsigned size, uint8_t *store)
{
    AjmAcp *s = opaque;

    if (bar != 0) {
        return;
    }
    s->bar0 = store;
    switch (off) {
    case AJM_FW_DMA_GO:
        if (v & 2) {
            /* uOS image DMA: source = AJM area base (80637190). */
            s->base = reg(s, AJM_FW_DMA_LO) | ((uint64_t)reg(s, AJM_FW_DMA_HI) << 32);
        }
        break;
    case AJM_DSP_INTR_STAT:
        s->intr_stat &= ~(uint32_t)v;
        set_reg(s, AJM_DSP_INTR_STAT, s->intr_stat);
        break;
    case AJM_DSP_DOORBELL:
        if (v & ((1u << AJM_RINGS) - 1) && s->base) {
            s->pending_rings |= v & ((1u << AJM_RINGS) - 1);
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000);
        }
        break;
    }
}

static void ajm_reset(void *opaque)
{
    AjmAcp *s = opaque;

    s->base = 0;
    s->intr_stat = 0;
    s->pending_rings = 0;
    timer_del(s->timer);
    g_hash_table_remove_all(s->instances);
}

static bool ajm_pre_save(void *opaque, Error **errp)
{
    AjmAcp *s = opaque;

    if (g_hash_table_size(s->instances)) {
        error_setg(errp, "prospero-ajm: codec instances are live; "
                   "save before codec initialization or after device reset");
        return false;
    }
    return true;
}

static int ajm_post_load(void *opaque, int version_id)
{
    AjmAcp *s = opaque;

    if (s->pending_rings & ~((1u << AJM_RINGS) - 1) ||
        (s->pending_rings && (!s->base || !timer_pending(s->timer)))) {
        return -EINVAL;
    }
    return 0;
}

const VMStateDescription vmstate_prospero_ajm = {
    .name = "prospero-ajm",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = ajm_pre_save,
    .post_load = ajm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base, AjmAcp),
        VMSTATE_UINT32(intr_stat, AjmAcp),
        VMSTATE_UINT32(pending_rings, AjmAcp),
        VMSTATE_TIMER_PTR(timer, AjmAcp),
        VMSTATE_UINT64(batches, AjmAcp),
        VMSTATE_UINT64(jobs, AjmAcp),
        VMSTATE_UINT64(failures, AjmAcp),
        VMSTATE_END_OF_LIST()
    },
};

char *prospero_ajm_state(AjmAcp *s)
{
    return g_strdup_printf("{\"base\":%" PRIu64 ",\"batches\":%" PRIu64
                           ",\"jobs\":%" PRIu64 ",\"failures\":%" PRIu64
                           ",\"instances\":%u}", s->base, s->batches, s->jobs,
                           s->failures, g_hash_table_size(s->instances));
}

static AjmAcp *ajm_singleton;

char *prospero_ajm_state_global(void)
{
    return ajm_singleton ? prospero_ajm_state(ajm_singleton) : g_strdup("{}");
}

void prospero_ajm_acp_attach(PCIDevice *ajm)
{
    AjmAcp *s = g_new0(AjmAcp, 1);

    s->dev = ajm;
    s->bar0 = prospero_regfn_store(ajm, 0);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ajm_tick, s);
    s->instances = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                         prospero_ajm_codec_free);
    prospero_regfn_add_hook(ajm, ajm_hook, s);
    prospero_regfn_add_reset_hook(ajm, ajm_reset, s);
    prospero_regfn_set_ajm(ajm, s);
    ajm_singleton = s;
}
