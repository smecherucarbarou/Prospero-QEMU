/*
 * Prospero VCN 2.0 decode jobs.
 *
 * A job's IB is a list of register writes that name the buffers of one
 * picture: message, target, feedback, bitstream and so on (gpu_vcn_msg.h).
 * HEVC pictures are decoded by the host (gpu_vcn_d3d11.c) and written to the
 * target in the layout the message asks for.  A job that cannot be decoded is
 * retired without a picture, so the driver never waits for it.
 *
 * The work is done on one thread, in ring order and without the BQL.  A job's
 * fence is written after its picture.
 *
 *   PROSPERO_VCN_DECODE=0       decode nothing
 *   PROSPERO_VCN_THREAD=0       work in the register write (default in qtest)
 *   PROSPERO_VCN_TRACE=DIR      write the buffers of the jobs to DIR
 *   PROSPERO_VCN_TRACE_JOBS=N   for the first N decode jobs (default 24)
 *   PROSPERO_VCN_TRACE_PIC=1    and the pictures they made (NV12 or P010)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "system/qtest.h"
#include "system/runstate.h"
#include "gpu_vcn.h"
#include "gpu_vcn_dec.h"
#include "gpu_vcn_msg.h"

/* Register writes in the IB; the kernel builds them at 0x5e26d0. */
#define IB_VMID         0x1fdu
#define IB_CMD          0x503u
#define IB_DATA0        0x504u
#define IB_DATA1        0x505u
#define IB_NOP          0x53fu
#define IB_MAX          256u

/* IB_CMD: the buffer type of Mesa's RDECODE_CMD_*, shifted left by one. */
enum { BUF_MSG, BUF_DPB, BUF_TARGET, BUF_FEEDBACK, BUF_BITS, BUF_SCALING,
       BUF_CONTEXT, BUF_COUNT };
static const struct {
    uint32_t cmd;
    const char *name;
} vcn_buf[BUF_COUNT] = {
    [BUF_MSG] = { 0x000, "msg" },
    [BUF_DPB] = { 0x002, "dpb" },
    [BUF_TARGET] = { 0x004, "target" },
    [BUF_FEEDBACK] = { 0x006, "feedback" },
    [BUF_BITS] = { 0x200, "bits" },
    [BUF_SCALING] = { 0x408, "scaling" },
    [BUF_CONTEXT] = { 0x40c, "context" },
};

#define MAX_JOBS        256u
#define MAX_SESSIONS    8u
#define MAX_SLICES      600u            /* HEVC level 6.2 */
#define MAX_BITS        (32u << 20)
#define FEEDBACK_BYTES  0x800u

typedef struct VcnJob {
    QSIMPLEQ_ENTRY(VcnJob) next;
    VcnVm ring;                         /* for the fence and the message */
    VcnVm vm;                           /* for the job's other buffers */
    unsigned vmid;
    uint64_t fence;
    uint64_t buf[BUF_COUNT];
    uint32_t have;                      /* bit per buf[] */
    uint32_t seq;
    uint32_t ib[IB_MAX];
    unsigned ib_dwords;
    uint8_t msg[VCN_MSG_BYTES];
} VcnJob;

typedef struct VcnSession {
    VcnHost *host;
    uint32_t handle;
    bool used;
    bool lost;                          /* wait for a picture without refs */
    uint64_t last;                      /* job number, to find the oldest */
    unsigned pictures, skipped;
    int64_t ns;
} VcnSession;

static struct {
    bool init, decode, threaded, busy;
    QemuThread thread;
    QemuMutex lock;                     /* queue, busy */
    QemuCond work, idle;
    QSIMPLEQ_HEAD(, VcnJob) queue;
    unsigned queued;
    /* Used only by whoever is 'busy', or with the queue known to be idle. */
    VcnSession session[MAX_SESSIONS];
    uint64_t jobs;
    char *trace;
    bool trace_pic;
    unsigned trace_left, trace_no;
} g_vcn;

static void vcn_note(const char *why, uint32_t value)
{
    static unsigned n;

    if (n++ < 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: no picture: %s (0x%x)\n", why,
                      value);
    }
}

/* ---- bitstream ---------------------------------------------------------- */

typedef struct BitReader {
    uint8_t data[1024];                 /* without emulation prevention */
    unsigned len, at;                   /* bytes, bits */
    bool bad;
} BitReader;

static void br_init(BitReader *b, const uint8_t *p, size_t len)
{
    unsigned zeros = 0;

    b->len = b->at = 0;
    b->bad = false;
    for (size_t i = 0; i < len && b->len < sizeof(b->data); i++) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] ? 0 : zeros + 1;
        b->data[b->len++] = p[i];
    }
}

static uint32_t br_u(BitReader *b, unsigned n)
{
    uint32_t v = 0;

    while (n--) {
        if (b->at >= b->len * 8) {
            b->bad = true;
            return 0;
        }
        v = v << 1 | ((b->data[b->at / 8] >> (7 - (b->at & 7))) & 1);
        b->at++;
    }
    return v;
}

static uint32_t br_ue(BitReader *b)
{
    unsigned zeros = 0;

    while (!b->bad && !br_u(b, 1)) {
        if (++zeros > 31) {
            b->bad = true;
        }
    }
    return b->bad ? 0 : (1u << zeros) - 1 + br_u(b, zeros);
}

/*
 * Read the header of the first slice segment (H.265 7.3.6.1) up to its
 * short-term reference picture set and return the bits that set takes.
 */
static bool hevc_first_slice(const VcnHevcMsg *m, const uint8_t *nal,
                             size_t len, unsigned *st_rps_bits)
{
    unsigned type = (nal[0] >> 1) & 63, from;
    g_autofree BitReader *b = g_new(BitReader, 1);

    *st_rps_bits = 0;
    br_init(b, nal, len);
    br_u(b, 16);
    if (!br_u(b, 1)) {
        return false;                   /* the picture's start is missing */
    }
    if (type >= 16 && type <= 23) {
        br_u(b, 1);
    }
    if (br_ue(b) > 63) {
        return false;
    }
    br_u(b, m->num_extra_slice_header_bits);
    if (br_ue(b) > 2) {
        return false;
    }
    if (m->pps_info_flags & VCN_PPS_OUTPUT_FLAG) {
        br_u(b, 1);
    }
    if (m->sps_info_flags & VCN_SPS_SEPARATE_PLANES) {
        br_u(b, 2);
    }
    if (type == 19 || type == 20) {
        return !b->bad;                 /* IDR */
    }
    br_u(b, m->log2_max_pic_order_cnt_lsb_minus4 + 4);
    if (br_u(b, 1)) {
        return !b->bad;                 /* a set of the SPS */
    }
    from = b->at;
    if (m->num_short_term_ref_pic_sets && br_u(b, 1)) {
        br_ue(b);
        br_u(b, 1);
        br_ue(b);
        for (unsigned j = 0; j <= m->num_delta_pocs_ref_rps_idx; j++) {
            if (!br_u(b, 1)) {
                br_u(b, 1);
            }
        }
    } else {
        unsigned n = br_ue(b), p = br_ue(b);

        if (n > 16 || p > 16) {
            return false;
        }
        for (unsigned j = 0; j < n + p; j++) {
            br_ue(b);
            br_u(b, 1);
        }
    }
    *st_rps_bits = b->at - from;
    return !b->bad;
}

/* Find the slice segments of one picture. */
static unsigned hevc_slices(const uint8_t *p, size_t len, unsigned stale,
                            VcnSlice *slice, unsigned *nal_type)
{
    size_t start = 0;
    unsigned n = 0;
    bool in_nal = false;

    for (size_t i = 0; i <= len; ) {
        const uint8_t *z = i < len ? memchr(p + i, 0, len - i) : NULL;
        bool code;

        i = z ? z - p : len;
        code = i + 3 <= len && !p[i + 1] && p[i + 2] == 1;
        if (i < len && !code) {
            i++;
            continue;
        }
        if (in_nal) {
            size_t end = i;
            unsigned type;

            while (end > start && !p[end - 1]) {
                end--;
            }
            type = end - start > 3 ? (p[start] >> 1) & 63 : 63;
            if (type < 32) {
                bool first = p[start + 2] >> 7;

                /*
                 * The size is rounded up to 64, so an old slice can follow
                 * the last one.  It belongs to another picture.
                 */
                if (n && (first || type != *nal_type)) {
                    return n;
                }
                if (n == MAX_SLICES) {
                    return 0;
                }
                *nal_type = type;
                slice[n++] = (VcnSlice) { start, end - start };
            }
            in_nal = false;
        }
        if (i >= len) {
            break;
        }
        i += 3;
        if (stale) {
            stale--;
        } else {
            in_nal = true;
            start = i;
        }
    }
    return n;
}

/* ---- jobs --------------------------------------------------------------- */

static void vcn_parse_ib(VcnJob *j, const uint32_t *r)
{
    uint64_t data = 0;
    bool vmid = false;

    for (unsigned i = 0; i + 1 < j->ib_dwords; i += 2) {
        uint32_t v = j->ib[i + 1];

        switch (j->ib[i]) {
        case IB_VMID:
            /* 0x9e6f20 gives this VMID the instance's page table. */
            j->vmid = v & 15;
            vcn_vm_get(r, j->vmid, &j->vm);
            vmid = v < 16;
            break;
        case IB_DATA0:
            data = deposit64(data, 0, 32, v);
            break;
        case IB_DATA1:
            data = deposit64(data, 32, 32, v);
            break;
        case IB_CMD:
            for (unsigned k = 0; k < BUF_COUNT; k++) {
                if (v == vcn_buf[k].cmd) {
                    j->buf[k] = data;
                    j->have |= BIT(k);
                }
            }
            break;
        }
    }
    if (!vmid) {
        j->have = 0;
    }
    /*
     * The message is the driver's, in the address space of the ring, while
     * the other buffers are the client's (250 of 250 jobs in run 281).  Read
     * it now: the driver uses the same address for every job.
     */
    if ((j->have & BIT(BUF_MSG)) &&
        !vcn_rw(&j->ring, j->buf[BUF_MSG], j->msg, sizeof(j->msg), false)) {
        j->have &= ~BIT(BUF_MSG);
    }
}

static void vcn_trace_file(const char *name, const void *data, size_t len)
{
    g_autofree char *path = g_strdup_printf("%s/job-%04u-%s.bin", g_vcn.trace,
                                            g_vcn.trace_no, name);

    g_file_set_contents(path, data, len, NULL);
}

static void vcn_trace_picture(const VcnHevcPicture *pic, const VcnFrame *f)
{
    g_autofree char *path = g_strdup_printf("%s/job-%04u-poc%d.yuv",
                                            g_vcn.trace, g_vcn.trace_no,
                                            pic->msg.curr_poc);
    FILE *out = fopen(path, "wb");

    if (!out) {
        return;
    }
    for (unsigned y = 0; y < pic->height; y++) {
        fwrite(f->luma + y * f->pitch, pic->width << f->p010, 1, out);
    }
    for (unsigned y = 0; y < pic->height / 2; y++) {
        fwrite(f->chroma + y * f->pitch, pic->width << f->p010, 1, out);
    }
    fclose(out);
}

static void vcn_trace_job(VcnJob *j, const uint8_t *msg)
{
    g_autoptr(GString) s = g_string_new(NULL);
    uint8_t feedback[FEEDBACK_BYTES], scaling[VCN_SCALING_BYTES];

    for (unsigned k = 0; k < BUF_COUNT; k++) {
        if (j->have & BIT(k)) {
            g_string_append_printf(s, " %s=0x%" PRIx64, vcn_buf[k].name,
                                   j->buf[k]);
        }
    }
    qemu_log("prospero-vcn: trace %u: seq=%u vmid=%u type=%u stream=0x%x "
             "%ux%u pitch=%u tiling=%u array=%u field=%u luma=0x%x chroma=0x%x "
             "bsd=0x%x stale=%u%s\n", g_vcn.trace_no, j->seq, j->vmid,
             ldl_le_p(msg + VCN_MSG_TYPE), ldl_le_p(msg + VCN_MSG_STREAM_TYPE),
             ldl_le_p(msg + VCN_MSG_WIDTH), ldl_le_p(msg + VCN_MSG_HEIGHT),
             ldl_le_p(msg + VCN_MSG_DT_PITCH),
             ldl_le_p(msg + VCN_MSG_DT_TILING),
             ldl_le_p(msg + VCN_MSG_DT_ARRAY), ldl_le_p(msg + VCN_MSG_DT_FIELD),
             ldl_le_p(msg + VCN_MSG_DT_LUMA), ldl_le_p(msg + VCN_MSG_DT_CHROMA),
             ldl_le_p(msg + VCN_MSG_BSD_SIZE),
             ldl_le_p(msg + VCN_MSG_STALE_CODES), s->str);
    vcn_trace_file("ib", j->ib, j->ib_dwords * 4);
    vcn_trace_file("msg", msg, VCN_MSG_BYTES);
    if ((j->have & BIT(BUF_FEEDBACK)) &&
        vcn_rw(&j->vm, j->buf[BUF_FEEDBACK], feedback, sizeof(feedback),
               false)) {
        vcn_trace_file("feedback", feedback, sizeof(feedback));
    }
    if ((j->have & BIT(BUF_SCALING)) &&
        vcn_rw(&j->vm, j->buf[BUF_SCALING], scaling, sizeof(scaling), false)) {
        vcn_trace_file("scaling", scaling, sizeof(scaling));
    }
}

static void vcn_session_close(VcnSession *s)
{
    if (s->used) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: stream 0x%x closed: %u "
                      "pictures, %u skipped, %" PRId64 " us each\n", s->handle,
                      s->pictures, s->skipped,
                      s->ns / 1000 / MAX(s->pictures, 1));
        if (s->host) {
            vcn_host_close(s->host);
        }
    }
    *s = (VcnSession) { 0 };
}

static VcnSession *vcn_session(uint32_t handle, bool create)
{
    VcnSession *s = NULL, *old = &g_vcn.session[0];

    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        VcnSession *c = &g_vcn.session[i];

        if (c->used && c->handle == handle) {
            return c;
        }
        if (!c->used) {
            s = s ?: c;
        } else if (c->last < old->last) {
            old = c;
        }
    }
    if (!create) {
        return NULL;
    }
    if (!s) {
        vcn_session_close(old);
        s = old;
    }
    *s = (VcnSession) {
        .used = true, .handle = handle, .host = vcn_host_open(), .lost = true,
    };
    qemu_log_mask(LOG_UNIMP, "prospero-vcn: stream 0x%x: %s\n", handle,
                  s->host ? "decoded by the host" : "no host decoder");
    return s;
}

static void vcn_hevc_msg(VcnHevcMsg *m, const uint8_t *msg)
{
    memcpy(m, msg + VCN_MSG_CODEC, sizeof(*m));
    le32_to_cpus(&m->sps_info_flags);
    le32_to_cpus(&m->pps_info_flags);
    le32_to_cpus((uint32_t *)&m->curr_poc);
    for (unsigned i = 0; i < ARRAY_SIZE(m->poc_list); i++) {
        le32_to_cpus((uint32_t *)&m->poc_list[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(m->column_width_minus1); i++) {
        le16_to_cpus(&m->column_width_minus1[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(m->row_height_minus1); i++) {
        le16_to_cpus(&m->row_height_minus1[i]);
    }
}

/* The limits of H.265 7.4.3; the host driver must not see anything else. */
static bool hevc_msg_ok(const VcnHevcMsg *m, uint32_t w, uint32_t h)
{
    unsigned min_cb = m->log2_min_luma_coding_block_size_minus3 + 3;
    unsigned ctb = min_cb + m->log2_diff_max_min_luma_coding_block_size;
    unsigned min_tb = m->log2_min_transform_block_size_minus2 + 2;
    unsigned max_tb = min_tb + m->log2_diff_max_min_transform_block_size;
    unsigned cols = 0, rows = 0;

    if (min_cb > 6 || ctb < 4 || ctb > 6 || min_tb >= min_cb ||
        max_tb > MIN(ctb, 5) || !w || !h || w > 8192 || h > 8192 ||
        (w | h) & ((1u << min_cb) - 1) ||
        m->max_transform_hierarchy_depth_inter > ctb - min_tb ||
        m->max_transform_hierarchy_depth_intra > ctb - min_tb ||
        m->chroma_format > 3 || m->bit_depth_luma_minus8 > 8 ||
        m->bit_depth_chroma_minus8 > 8 ||
        m->log2_max_pic_order_cnt_lsb_minus4 > 12 ||
        m->sps_max_dec_pic_buffering_minus1 > 15 ||
        m->num_extra_slice_header_bits > 7 ||
        m->num_short_term_ref_pic_sets > 64 ||
        m->num_long_term_ref_pic_sps > 32 ||
        m->num_ref_idx_l0_default_active_minus1 > 14 ||
        m->num_ref_idx_l1_default_active_minus1 > 14 ||
        m->num_delta_pocs_ref_rps_idx > 16 ||
        m->diff_cu_qp_delta_depth >
            m->log2_diff_max_min_luma_coding_block_size ||
        m->log2_parallel_merge_level_minus2 + 2 > ctb ||
        m->num_tile_columns_minus1 > 18 || m->num_tile_rows_minus1 > 20 ||
        m->curr_idx >= 0x7f) {
        return false;
    }
    if (m->sps_info_flags & VCN_SPS_PCM) {
        unsigned pcm = m->log2_min_pcm_luma_coding_block_size_minus3 + 3;

        if (pcm + m->log2_diff_max_min_pcm_luma_coding_block_size >
            MIN(ctb, 5) ||
            m->pcm_sample_bit_depth_luma_minus1 >
                m->bit_depth_luma_minus8 + 7 ||
            m->pcm_sample_bit_depth_chroma_minus1 >
                m->bit_depth_chroma_minus8 + 7) {
            return false;
        }
    }
    if (m->pps_info_flags & VCN_PPS_TILES) {
        for (unsigned i = 0; i < m->num_tile_columns_minus1; i++) {
            cols += m->column_width_minus1[i] + 1;
        }
        for (unsigned i = 0; i < m->num_tile_rows_minus1; i++) {
            rows += m->row_height_minus1[i] + 1;
        }
        if (cols >= DIV_ROUND_UP(w, 1u << ctb) ||
            rows >= DIV_ROUND_UP(h, 1u << ctb)) {
            return false;
        }
    }
    return true;
}

/*
 * Write a picture as the linear NV12 or 16-bit surface of 0x39450: the
 * chroma plane has the luma plane's pitch.  Confirmed there: the offsets, and
 * that the pitch is in samples.  msb_mode and *_10to8 are only read the way
 * Mesa sets them (P010; 10 bits in, 8 out with rounding): a guess.
 */
static bool vcn_write_target(VcnJob *j, const uint8_t *msg,
                             const VcnHevcPicture *pic, const VcnFrame *f)
{
    uint64_t base = j->buf[BUF_TARGET];
    bool to8 = f->p010 && pic->msg.luma_10to8 && pic->msg.chroma_10to8;
    unsigned bytes = f->p010 && !to8 ? 2 : 1;
    size_t row = (size_t)pic->width * bytes;
    uint64_t pitch = (uint64_t)ldl_le_p(msg + VCN_MSG_DT_PITCH) * bytes;
    uint64_t luma = ldl_le_p(msg + VCN_MSG_DT_LUMA);
    uint64_t chroma = ldl_le_p(msg + VCN_MSG_DT_CHROMA);
    unsigned shift = pic->msg.msb_mode ? 0 :
        8 - MAX(pic->msg.bit_depth_luma_minus8,
                pic->msg.bit_depth_chroma_minus8);
    g_autofree uint8_t *line = f->p010 ? g_malloc(row) : NULL;

    if (pitch < row || pitch > 65536 || chroma < luma + pitch * pic->height) {
        vcn_note("target pitch or chroma offset", pitch);
        return false;
    }
    for (unsigned y = 0; y < pic->height + pic->height / 2; y++) {
        bool uv = y >= pic->height;
        unsigned at = uv ? y - pic->height : y;
        const uint8_t *src = (uv ? f->chroma : f->luma) + at * f->pitch;
        uint64_t dst = base + (uv ? chroma : luma) + at * pitch;

        if (to8) {
            for (unsigned x = 0; x < pic->width; x++) {
                line[x] = MIN((lduw_le_p(src + x * 2) + 0x80) >> 8, 255);
            }
            src = line;
        } else if (f->p010 && shift) {
            for (unsigned x = 0; x < pic->width; x++) {
                stw_le_p(line + x * 2, lduw_le_p(src + x * 2) >> shift);
            }
            src = line;
        }
        if (!vcn_rw(&j->vm, dst, (void *)src, row, true)) {
            return false;
        }
    }
    return true;
}

static bool vcn_decode_hevc(VcnJob *j, const uint8_t *msg, bool trace)
{
    const uint32_t need = BIT(BUF_TARGET) | BIT(BUF_BITS);
    uint32_t size = ldl_le_p(msg + VCN_MSG_BSD_SIZE);
    uint32_t tiling = ldl_le_p(msg + VCN_MSG_DT_TILING);
    uint8_t scaling[VCN_SCALING_BYTES];
    g_autofree uint8_t *bits = NULL;
    g_autofree VcnSlice *slice = NULL;
    VcnHevcPicture pic = {
        .width = ldl_le_p(msg + VCN_MSG_WIDTH),
        .height = ldl_le_p(msg + VCN_MSG_HEIGHT),
    };
    VcnSession *s;
    VcnFrame frame;
    bool refs = false, ok;
    VcnHostResult res;
    int64_t t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    if ((j->have & need) != need || size < 8 || size > MAX_BITS) {
        vcn_note("target or bitstream missing", size);
        return false;
    }
    bits = g_try_malloc(size);
    if (!bits || !vcn_rw(&j->vm, j->buf[BUF_BITS], bits, size, false)) {
        return false;
    }
    if (trace) {
        vcn_trace_file("bits", bits, size);
    }
    if (!g_vcn.decode) {
        return false;
    }
    vcn_hevc_msg(&pic.msg, msg);
    if (!hevc_msg_ok(&pic.msg, pic.width, pic.height)) {
        vcn_note("message out of range", pic.msg.sps_info_flags);
        return false;
    }
    if (tiling || ldl_le_p(msg + VCN_MSG_DT_ARRAY) ||
        ldl_le_p(msg + VCN_MSG_DT_FIELD)) {
        vcn_note("tiled target", tiling << 8 | msg[VCN_MSG_DT_ARRAY]);
        return false;
    }
    slice = g_new(VcnSlice, MAX_SLICES);
    pic.slices = hevc_slices(bits, size, ldl_le_p(msg + VCN_MSG_STALE_CODES),
                             slice, &pic.nal_type);
    if (!pic.slices ||
        !hevc_first_slice(&pic.msg, bits + slice[0].offset, slice[0].size,
                          &pic.st_rps_bits)) {
        /* Also what an encrypted stream looks like. It stays undecoded. */
        vcn_note("no HEVC slice in the bitstream", ldl_be_p(bits));
        return false;
    }
    pic.bits = bits;
    pic.slice = slice;
    if (pic.msg.sps_info_flags & VCN_SPS_SCALING_LIST) {
        if (!(j->have & BIT(BUF_SCALING)) ||
            !vcn_rw(&j->vm, j->buf[BUF_SCALING], scaling, sizeof(scaling),
                    false)) {
            vcn_note("scaling lists missing", 0);
            return false;
        }
        pic.scaling = scaling;
    }

    s = vcn_session(ldl_le_p(msg + VCN_MSG_HANDLE), true);
    s->last = g_vcn.jobs;
    for (unsigned i = 0; i < 8; i++) {
        refs |= (pic.msg.ref_pic_set_st_curr_before[i] &
                 pic.msg.ref_pic_set_st_curr_after[i] &
                 pic.msg.ref_pic_set_lt_curr[i]) != 0xff;
    }
    if (!s->host || (s->lost && refs)) {
        s->skipped++;
        return false;
    }
    res = vcn_host_hevc(s->host, &pic, &frame);
    if (res != VCN_HOST_OK) {
        s->skipped++;
        vcn_note(res == VCN_HOST_NO_REF ? "a reference is missing" :
                 res == VCN_HOST_UNSUPPORTED ? "format not supported" :
                 "the host decoder failed", pic.msg.curr_poc);
        return false;
    }
    s->lost = false;
    ok = vcn_write_target(j, msg, &pic, &frame);
    if (trace && g_vcn.trace_pic) {
        vcn_trace_picture(&pic, &frame);
    }
    vcn_host_release(s->host);
    s->ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
    if (ok && (!s->pictures++ || !(s->pictures & 255))) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: stream 0x%x: %u pictures of "
                      "%ux%u, %" PRId64 " us each, %u skipped\n", s->handle,
                      s->pictures, pic.width, pic.height,
                      s->ns / 1000 / s->pictures, s->skipped);
    }
    return ok;
}

/* Returns false for a decode job that left no picture. */
static bool vcn_run_job(VcnJob *j)
{
    const uint8_t *msg = j->msg;
    uint32_t type, stream;
    VcnSession *s;
    bool trace, ok = false;

    g_vcn.jobs++;
    if (!(j->have & BIT(BUF_MSG)) || (!g_vcn.decode && !g_vcn.trace)) {
        return false;
    }
    type = ldl_le_p(msg + VCN_MSG_TYPE);
    stream = ldl_le_p(msg + VCN_MSG_STREAM_TYPE);
    trace = g_vcn.trace && (type != VCN_MSG_DECODE || g_vcn.trace_left);
    if (trace) {
        vcn_trace_job(j, msg);
    }
    switch (type) {
    case VCN_MSG_CREATE:
    case VCN_MSG_DESTROY:
        s = vcn_session(ldl_le_p(msg + VCN_MSG_HANDLE), false);
        if (s) {
            vcn_session_close(s);
        }
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: %s job %u: stream 0x%x\n",
                      type == VCN_MSG_CREATE ? "create" : "destroy", j->seq,
                      ldl_le_p(msg + VCN_MSG_HANDLE));
        ok = true;
        break;
    case VCN_MSG_DECODE:
        if (stream == VCN_STREAM_HEVC) {
            ok = vcn_decode_hevc(j, msg, trace);
        } else {
            vcn_note("not HEVC, stream type", stream);
        }
        if (trace) {
            g_vcn.trace_left--;
        }
        break;
    default:
        vcn_note("message type", type);
    }
    g_vcn.trace_no += trace;
    return ok;
}

static void vcn_finish_job(VcnJob *j)
{
    if (!vcn_run_job(j)) {
        vcn_retired("decode", j->seq);
    }
    /* The address was good when the job was queued. */
    vcn_fence(&j->ring, j->fence, j->seq);
    g_free(j);
}

static void *vcn_thread_fn(void *opaque)
{
    rcu_register_thread();
    qemu_mutex_lock(&g_vcn.lock);
    for (;;) {
        VcnJob *j = QSIMPLEQ_FIRST(&g_vcn.queue);

        if (!j) {
            qemu_cond_wait(&g_vcn.work, &g_vcn.lock);
            continue;
        }
        QSIMPLEQ_REMOVE_HEAD(&g_vcn.queue, next);
        g_vcn.queued--;
        g_vcn.busy = true;
        qemu_mutex_unlock(&g_vcn.lock);
        vcn_finish_job(j);
        qemu_mutex_lock(&g_vcn.lock);
        g_vcn.busy = false;
        qemu_cond_broadcast(&g_vcn.idle);
    }
    return NULL;
}

/*
 * A stopped VM must not change, so finish what was submitted.  The host's
 * reference pictures are not part of the saved state: loading one resets the
 * device, and a stream has no pictures until its next one without references.
 */
static void vcn_vm_state(void *opaque, bool running, RunState state)
{
    if (running) {
        return;
    }
    qemu_mutex_lock(&g_vcn.lock);
    while (g_vcn.busy || g_vcn.queued) {
        qemu_cond_wait(&g_vcn.idle, &g_vcn.lock);
    }
    qemu_mutex_unlock(&g_vcn.lock);
}

static bool vcn_env(const char *name, bool fallback)
{
    const char *e = getenv(name);

    return e && *e ? strcmp(e, "0") != 0 : fallback;
}

static void vcn_init(void)
{
    const char *dir = getenv("PROSPERO_VCN_TRACE");
    const char *jobs = getenv("PROSPERO_VCN_TRACE_JOBS");

    if (g_vcn.init) {
        return;
    }
    g_vcn.init = true;
    g_vcn.decode = vcn_env("PROSPERO_VCN_DECODE", true);
    g_vcn.threaded = vcn_env("PROSPERO_VCN_THREAD",
                             !(qtest_enabled() || qtest_driver()));
    if (dir && *dir && !g_mkdir_with_parents(dir, 0755)) {
        g_vcn.trace = g_strdup(dir);
        g_vcn.trace_pic = vcn_env("PROSPERO_VCN_TRACE_PIC", false);
        g_vcn.trace_left = jobs ? strtoul(jobs, NULL, 0) : 24;
    }
    qemu_mutex_init(&g_vcn.lock);
    qemu_cond_init(&g_vcn.work);
    qemu_cond_init(&g_vcn.idle);
    QSIMPLEQ_INIT(&g_vcn.queue);
    qemu_add_vm_change_state_handler(vcn_vm_state, NULL);
    if (g_vcn.threaded) {
        qemu_thread_create(&g_vcn.thread, "prospero-vcn", vcn_thread_fn, NULL,
                           QEMU_THREAD_DETACHED);
    }
}

bool vcn_dec_job(const uint32_t *r, const VcnVm *ring, uint64_t ib,
                 uint32_t ib_dwords, uint64_t fence, uint32_t seq)
{
    VcnJob *j = g_new0(VcnJob, 1);
    uint32_t head[4];

    vcn_init();
    j->ring = *ring;
    j->fence = fence;
    j->seq = seq;
    /* A bad fence stops the ring here, before the job is taken. */
    if ((fence & 15) || !vcn_rw(&j->ring, fence, head, sizeof(head), false)) {
        qemu_log_mask(LOG_UNIMP, "prospero-vcn: stopped: bad decode fence "
                      "(0x%" PRIx64 ")\n", fence);
        g_free(j);
        return false;
    }
    if (ib_dwords && ib_dwords <= IB_MAX) {
        VcnVm vm = *ring;

        if (vcn_rw(&vm, ib, j->ib, ib_dwords * 4, false)) {
            j->ib_dwords = ib_dwords;
            for (unsigned i = 0; i < ib_dwords; i++) {
                le32_to_cpus(&j->ib[i]);
            }
            vcn_parse_ib(j, r);
        }
    }
    if (!g_vcn.threaded) {
        vcn_finish_job(j);
        return true;
    }
    qemu_mutex_lock(&g_vcn.lock);
    while (g_vcn.queued >= MAX_JOBS) {
        qemu_cond_wait(&g_vcn.idle, &g_vcn.lock);
    }
    QSIMPLEQ_INSERT_TAIL(&g_vcn.queue, j, next);
    g_vcn.queued++;
    qemu_cond_signal(&g_vcn.work);
    qemu_mutex_unlock(&g_vcn.lock);
    return true;
}

void prospero_vcn_reset(bool power_on)
{
    QSIMPLEQ_HEAD(, VcnJob) waiting = QSIMPLEQ_HEAD_INITIALIZER(waiting);
    VcnJob *j;

    if (!g_vcn.init) {
        return;
    }
    qemu_mutex_lock(&g_vcn.lock);
    QSIMPLEQ_CONCAT(&waiting, &g_vcn.queue);
    g_vcn.queued = 0;
    while (g_vcn.busy) {
        qemu_cond_wait(&g_vcn.idle, &g_vcn.lock);
    }
    while ((j = QSIMPLEQ_FIRST(&waiting))) {
        QSIMPLEQ_REMOVE_HEAD(&waiting, next);
        if (!power_on) {
            /* The driver may still wait for this one, without a time limit. */
            vcn_retired("decode", j->seq);
            vcn_fence(&j->ring, j->fence, j->seq);
        }
        g_free(j);
    }
    /* The reference pictures survive a VCPU reset: they are in memory. */
    for (unsigned i = 0; power_on && i < MAX_SESSIONS; i++) {
        vcn_session_close(&g_vcn.session[i]);
    }
    qemu_mutex_unlock(&g_vcn.lock);
}
