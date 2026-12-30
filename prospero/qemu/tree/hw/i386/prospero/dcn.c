/*
 * Prospero display controller (DCN) scanout model, inside the GPU's
 * BAR5 register file.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register layout.  The display block is addressed as AMD DCN 2.0
 * (Linux dcn_2_0_0_offset.h / _sh_mask.h) with the DMU segment bases of
 * Cyan Skillfish (cyan_skillfish_ip_offset.h: seg1 0xc0, seg2 0x34c0
 * dwords), the APU derived from this SoC.  Evidence that the 07.00 kernel
 * uses exactly this layout: at boot it writes, at these offsets, the
 * per-pipe HUBP viewport/request/TTU set for four pipes with the 0x370
 * HUBP stride, DSCL RECOUT_SIZE and MPC_SIZE = 1080<<16 | 1920 for four
 * DPPs, MPCC gains 0x1f000 (1.0) for five MPCCs, and DPG1_DPG_DIMENSIONS
 * = 1920<<16 | 1080 with DPG_EN set — field-for-field what those headers
 * define.  The offsets below are therefore taken from the headers.
 *
 * What is modelled (hardware behaviour, not guest shortcuts):
 *  - OTG_CONTROL.OTG_CURRENT_MASTER_EN_STATE follows OTG_MASTER_EN;
 *    OTG_BLANK_CONTROL.OTG_CURRENT_BLANK_STATE follows OTG_BLANK_DATA_EN.
 *  - Explicit OPP pipe, ODM input and OTG clock enables expose their ON
 *    status. Transitions are immediate in this virtual clock domain; this
 *    does not model a pixel PLL or certify a programmed frequency.
 *  - An enabled OTG counts frames and lines from the virtual clock
 *    (OTG_STATUS_FRAME_COUNT, OTG_STATUS_POSITION, OTG_STATUS V_BLANK /
 *    V_ACTIVE_DISP).  Frame timing is not derived from DCCG/PLL frequency;
 *    rate is a fixed 60 Hz.  APPROXIMATION. The digital DENTIST divider
 *    register interface is implemented separately by gpu.c.
 *  - Surface flips: high is staged, low triggers the update; immediate
 *    flips latch atomically, synchronous flips latch at the next blank
 *    start (VUPDATE phase/DLG scheduling remains an approximation).
 *    Virtual-clock flip timers operate without guest MMIO polling. The
 *    documented flip occurrence/status, W1C and enable drive IH ring0.
 *    SURFACE_UPDATE_LOCK and the selected OTG master update lock defer
 *    flips. Scanout uses EARLIEST_INUSE and its submitted VMID.
 *  - Scanout to a QEMU graphic console: for the first OTG with
 *    OTG_MASTER_EN and blanking off, ODM segment 0 selects the OPP; if
 *    that OPP's DPG is enabled the pattern is reported but not rendered;
 *    otherwise the MPCC feeding the OPP selects a DPP/HUBP, whose primary
 *    surface (linear, SURFACE_PIXEL_FORMAT 8 = 8:8:8:8 with the HUBPRET
 *    crossbar, 9 = RGBA8, 10 = 2:10:10:10, or 26 = ARGB16 UNORM)
 *    is read through the GPU's DMA address
 *    space.  DCN_VM_FB_LOCATION/OFFSET are applied when programmed;
 *    otherwise the address is used as a bus address.  Tiled surfaces,
 *    scaling, colour management and cursor are not rendered.
 * When no OTG is running the console shows black: that is what a panel
 * would show, not a placeholder image.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"
#include "system/iothread.h"
#include "system/qtest.h"
#include "ui/console.h"
#include "hw/i386/prospero.h"
#include "dma.h"
#include "gpu_vm.h"
#include "gpu_cp.h"
#include "gpu_surface.h"

#define N_OTG   4
#define N_HUBP  4
#define N_MPCC  5
#define N_OPP   4

/* OTGn: stride 0x200 */
#define OTG_H_BLANK_SE(i)   (0x13fac + (i) * 0x200)
#define OTG_H_TOTAL(i)      (0x13fa8 + (i) * 0x200)
#define OTG_V_TOTAL(i)      (0x13fbc + (i) * 0x200)
#define OTG_V_BLANK_SE(i)   (0x13fd8 + (i) * 0x200)
#define OTG_CONTROL(i)      (0x14004 + (i) * 0x200)
#define OTG_BLANK_CTL(i)    (0x14008 + (i) * 0x200)
#define OTG_STATUS(i)       (0x14024 + (i) * 0x200)
#define OTG_STATUS_POS(i)   (0x14028 + (i) * 0x200)
#define OTG_FRAME_COUNT(i)  (0x14030 + (i) * 0x200)
#define OTG_CLOCK_CTL(i)    (0x14118 + (i) * 0x200)
#define OTG_INT_POS(i, n)   (0x14088 + (i) * 0x200 + (n) * 8)
#define OTG_INT_CTL(i, n)   (0x1408c + (i) * 0x200 + (n) * 8)
/* OTG_GLOBAL_SYNC_STATUS (DCN2 mmOTG0 0x1b8a). The 7.00 dce-ih descriptor
 * for event 5 "vready" (82e42a08) names this register: INT_EN bit 18,
 * EVENT_OCCURRED bit 19, EVENT_CLEAR bit 22, IH source 0x42 + OTG, ctx 0xff. */
#define OTG_GLOBAL_SYNC(i)  (0x14128 + (i) * 0x200)
#define OTG_MASTER_LOCK(i)  (0x1412c + (i) * 0x200)
#define OTG_GLOBAL_CTL0(i)  (0x14140 + (i) * 0x200)
#define OTG_LOCK_REQUEST    BIT(0)
#define OTG_LOCK_STATUS     BIT(8)
#define OTG_LOCK_SEL_MASK   (7u << 25)
#define GSS_VREADY_INT_EN   BIT(18)
#define GSS_VREADY_OCCURRED BIT(19)
#define GSS_VREADY_CLEAR    BIT(22)
/* Per-OTG timer channels: vertical INT0..2, then VREADY. */
#define DCN_CH_VREADY       3
#define DCN_IRQ_CHANNELS    4
/* ODMn: stride 0x40 */
#define OPTC_DATA_SRC(i)    (0x13e2c + (i) * 0x40)
#define OPTC_INPUT_CLOCK(i) (0x13e3c + (i) * 0x40)
/* DPGn: stride 0x168 */
#define DPG_CONTROL(i)      (0x13450 + (i) * 0x168)
/* OPP_PIPEn_OPP_PIPE_CONTROL (DCN2 0x188c + n * 0x5a, segment 2) */
#define OPP_PIPE_CONTROL(i) (0x13530 + (i) * 0x168)
/* MPCCn: stride 0x6c */
#define MPCC_TOP_SEL(i)     (0x11cc4 + (i) * 0x6c)
#define MPCC_BOT_SEL(i)     (0x11cc8 + (i) * 0x6c)
#define MPCC_OPP_ID(i)      (0x11ccc + (i) * 0x6c)
#define MPCC_CONTROL(i)     (0x11cd0 + (i) * 0x6c)
/* HUBPn: stride 0x370 */
#define HUBP_SURF_CONFIG(i) (0xea94 + (i) * 0x370)
#define HUBP_TILING(i)      (0xea9c + (i) * 0x370)
#define HUBP_VP_START(i)    (0xeaa4 + (i) * 0x370)
#define HUBP_VP_DIM(i)      (0xeaa8 + (i) * 0x370)
#define HUBP_CNTL(i)        (0xeacc + (i) * 0x370)
#define HUBP_PITCH(i)       (0xeb1c + (i) * 0x370)
#define HUBP_PRI_ADDR(i)    (0xeb28 + (i) * 0x370)
#define HUBP_VMID(i)        (0xeb24 + (i) * 0x370)
#define HUBP_PRI_ADDR_HI(i) (0xeb2c + (i) * 0x370)
#define HUBP_META_ADDR(i)   (0xeb48 + (i) * 0x370)
#define HUBP_META_HI(i)     (0xeb4c + (i) * 0x370)
#define HUBP_SURF_CONTROL(i) (0xeb68 + (i) * 0x370)  /* bit 1: DCC */
#define HUBP_FLIP_CTL(i)    (0xeb6c + (i) * 0x370)
#define HUBP_FLIP_INT(i)    (0xeb80 + (i) * 0x370)
#define HUBP_INUSE(i)       (0xeb94 + (i) * 0x370)
#define HUBP_INUSE_HI(i)    (0xeb98 + (i) * 0x370)
#define HUBPRET_CONTROL(i)  (0xecb0 + (i) * 0x370)
#define DCN_VM_FB_BASE      0xe54c
#define DCN_VM_FB_TOP       0xe550
#define DCN_VM_FB_OFFSET    0xe554

#define DCN_FRAME_NS        (NANOSECONDS_PER_SECOND / 60)

typedef struct DcnIrq {
    ProsperoDcn *d;
    int otg;
    QEMUBH *bh;                 /* in the display thread */
} DcnIrq;

/*
 * Pages of a tiled surface kept while one frame is scanned out. A raster row
 * of a 4K surface in 64 KiB tiles touches about 480 pages.
 */
#define DCN_PAGE_CACHE 512

typedef struct DcnPage {
    uint64_t va;
    bool valid;
    uint8_t data[4096];
} DcnPage;

struct ProsperoDcn {
    PCIDevice *gpu;
    uint32_t *regs;
    QemuConsole *con;
    int64_t *otg_start_ns;          /* N_OTG entries, migrated by gpu.c */
    int64_t *flip_due;             /* -1 means no scheduled update */
    uint64_t *flip_addr;           /* atomic address captured at submission */
    uint8_t flip_vmid[N_HUBP];    /* address space captured at submission */
    uint8_t inuse_vmid[N_HUBP];   /* address space of EARLIEST_INUSE */
    uint64_t flip_keys[N_HUBP];   /* DCC keys of the surface, 0: none */
    uint64_t inuse_keys[N_HUBP];
    QEMUTimer **irq_timers;        /* migrated by gpu.c */
    /* Next edge of each source (-1: off), and what it was computed from. */
    int64_t irq_due[N_OTG][DCN_IRQ_CHANNELS];
    int64_t irq_phase[N_OTG][DCN_IRQ_CHANNELS];
    int64_t irq_start[N_OTG];
    DcnIrq irq[4];
    DcnIrq flip[4];
    QEMUTimer *flip_timers[4];   /* derived from migrated flip_due[] */
    /* live mode: show a latched frame now, not at the next refresh */
    QEMUBH *show_bh;
    QEMUTimer *show_retry;
    int show_thread;            /* the only thread that may draw the window */
    ProsperoGpuEngine *engine;
    char state[256];
    uint32_t last_key;
    DcnPage *pages;                /* DCN_PAGE_CACHE entries, per frame */
    bool surface_is_black;
    bool force_scanout;
    bool live_mode;
    uint32_t live_scale;
    int64_t last_scanout_rt_ms;
    uint64_t last_scanout_addr;
    uint64_t last_below_addr;      /* the same for the planes under it */
    bool one_plane;                /* PROSPERO_DCN_PLANES=0: only the top one */
    bool probe_below;              /* host-only, sample private copies */
    uint8_t *below_buf;
    uint64_t below_cap;
    uint32_t *below_gpu_px[N_MPCC];
    size_t below_gpu_cap[N_MPCC];
    uint32_t *tile_tab;
    uint32_t tile_cpp;
    uint32_t tile_swm;
    uint32_t tile_tw;
    uint32_t tile_th;
    uint32_t tile_tb;
    uint8_t *scan_buf;             /* perf-max: bulk tiled scanout copy */
    size_t scan_cap;
    /* host-only FPS overlay state (not migrated) */
    bool fps_enabled;
    uint32_t fps_guest_cnt;        /* flips latched this interval */
    uint32_t fps_win_cnt;          /* window scanouts this interval */
    int64_t fps_last_rt_ms;
    double fps_guest;
    GString *frame_ms[2];          /* times between flips, between scanouts */
    int64_t frame_last[2];
    double fps_window;
};

#define R(off) (d->regs[(off) >> 2])

static void dcn_otg_timing(ProsperoDcn *d, int i, uint32_t *vtotal,
                           uint32_t *vb_start, uint32_t *vb_end)
{
    *vtotal = (R(OTG_V_TOTAL(i)) & 0x7fff) + 1;
    *vb_start = R(OTG_V_BLANK_SE(i)) & 0x7fff;
    *vb_end = (R(OTG_V_BLANK_SE(i)) >> 16) & 0x7fff;
    if (*vtotal < 2) {
        *vtotal = 1125;             /* unprogrammed: 1080p total lines */
        *vb_start = 1080;
        *vb_end = 0;
    }
}

static uint32_t dcn_otg_line(ProsperoDcn *d, int i, uint32_t *frame)
{
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - d->otg_start_ns[i];
    uint32_t vtotal, vbs, vbe;

    dcn_otg_timing(d, i, &vtotal, &vbs, &vbe);
    *frame = t / DCN_FRAME_NS;
    return (t % DCN_FRAME_NS) * vtotal / DCN_FRAME_NS;
}

static int64_t dcn_irq_phase(ProsperoDcn *d, int i, int n)
{
    uint32_t vt, start, end, line;

    if (!(R(OTG_CONTROL(i)) & 1)) {
        return -1;
    }
    dcn_otg_timing(d, i, &vt, &start, &end);
    if (n == DCN_CH_VREADY) {
        /* VREADY: DCHUB may start fetching the next frame. Modelled at
         * the start of vertical blank; only raised when enabled. */
        if (!(R(OTG_GLOBAL_SYNC(i)) & GSS_VREADY_INT_EN)) {
            return -1;
        }
        line = start;
    } else {
        if (!(R(OTG_INT_CTL(i, n)) & BIT(8))) {
            return -1;
        }
        line = R(OTG_INT_POS(i, n)) & 0x7fff;
    }
    if (line >= vt) {
        return -1;
    }
    return ((int64_t)line * DCN_FRAME_NS + vt - 1) / vt;
}

/* The first edge at `phase` in a frame of OTG i that is after `now`. */
static int64_t dcn_next_edge(ProsperoDcn *d, int i, int64_t phase, int64_t now)
{
    int64_t due = d->otg_start_ns[i] + phase +
        ((now - d->otg_start_ns[i]) / DCN_FRAME_NS) * DCN_FRAME_NS;

    return due <= now ? due + DCN_FRAME_NS : due;
}

/*
 * A source whose programming did not change keeps its deadline, also when that
 * has passed: the timer runs late at times, and an edge moved to the next
 * frame then is an interrupt the guest never gets (15% of them in run 299).
 */
static void dcn_irq_schedule(ProsperoDcn *d, int i)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), earliest = INT64_MAX;

    for (int n = 0; n < DCN_IRQ_CHANNELS; n++) {
        int64_t phase = dcn_irq_phase(d, i, n);

        if (phase < 0) {
            d->irq_due[i][n] = -1;
            continue;
        }
        if (d->irq_due[i][n] < 0 || d->irq_phase[i][n] != phase ||
            d->irq_start[i] != d->otg_start_ns[i]) {
            d->irq_due[i][n] = dcn_next_edge(d, i, phase, now);
            d->irq_phase[i][n] = phase;
        }
        earliest = MIN(earliest, d->irq_due[i][n]);
    }
    d->irq_start[i] = d->otg_start_ns[i];
    if (earliest != INT64_MAX) {
        timer_mod(d->irq_timers[i], earliest);
    } else {
        timer_del(d->irq_timers[i]);
    }
}

static void dcn_irq_tick(void *opaque)
{
    DcnIrq *irq = opaque;
    ProsperoDcn *d = irq->d;
    int i = irq->otg;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t fired = 0;

    for (int n = 0; n < DCN_IRQ_CHANNELS; n++) {
        if (d->irq_due[i][n] >= 0 && d->irq_due[i][n] <= now) {
            fired |= BIT(n);
            d->irq_due[i][n] = dcn_next_edge(d, i, d->irq_phase[i][n], now);
        }
    }
    for (int n = 0; n < 3; n++) {
        if ((fired & BIT(n)) &&
            (R(OTG_CONTROL(i)) & 1) && (R(OTG_INT_CTL(i, n)) & BIT(8))) {
            /* DCN1/2 source 0x1e..0x21, contexts 6/7/8. Native 7.00
             * programs INT1/2 at 14094/1409c with BIT(24) (pulse mode) set
             * and does not W1C BIT(16) on every frame; INT0 can remain
             * disabled. When BIT(24) is clear, sticky BIT(16) suppresses
             * duplicate vectors until W1C'd. */
            if ((R(OTG_INT_CTL(i, n)) & BIT(24)) ||
                !(R(OTG_INT_CTL(i, n)) & BIT(16))) {
                R(OTG_INT_CTL(i, n)) |= BIT(16);
                PROSPERO_TL("vint", i, n);
                bool queued = prospero_gpu_ih_push(d->engine, 4, 0x1e + i, 6 + n);
                qemu_log_mask(LOG_UNIMP,
                              "prospero-dcn: OTG%d vertical INT%d IH source 0x%x "
                              "context %u %s\n", i, n, 0x1e + i, 6 + n,
                              queued ? "queued" : "rejected");
            }
        }
    }
    if ((fired & BIT(DCN_CH_VREADY)) && (R(OTG_CONTROL(i)) & 1) &&
        (R(OTG_GLOBAL_SYNC(i)) & GSS_VREADY_INT_EN)) {
        bool vq;

        R(OTG_GLOBAL_SYNC(i)) |= GSS_VREADY_OCCURRED;
        vq = prospero_gpu_ih_push(d->engine, 4, 0x42 + i, 0xff);
        qemu_log_mask(LOG_UNIMP, "prospero-dcn: OTG%d VREADY IH source 0x%x "
                      "context 0xff %s\n", i, 0x42 + i,
                      vq ? "queued" : "rejected");
    }
    dcn_irq_schedule(d, i);
}

/* In this single-output subset, only the MPCC/OPP route selects an OTG.
 * Do not assume HUBP number equals OTG number. */
static bool dcn_routes(ProsperoDcn *d, int hubp, int otg)
{
    int opp = (R(OPTC_DATA_SRC(otg)) >> 8) & 0xf;

    if (opp >= N_OPP) {
        return false;
    }
    for (int m = 0; m < N_MPCC; m++) {
        if ((R(MPCC_TOP_SEL(m)) & 0xf) == hubp &&
            (R(MPCC_OPP_ID(m)) & 0xf) == opp) {
            return true;
        }
    }
    return false;
}

static int dcn_hubp_otg(ProsperoDcn *d, int hubp)
{
    for (int i = 0; i < N_OTG; i++) {
        if ((R(OTG_CONTROL(i)) & 1) && dcn_routes(d, hubp, i)) {
            return i;
        }
    }
    return -1;
}

static int dcn_master_lock_owner(ProsperoDcn *d, int otg)
{
    unsigned owner;

    if (otg < 0) {
        return -1;
    }
    owner = (R(OTG_GLOBAL_CTL0(otg)) & OTG_LOCK_SEL_MASK) >> 25;
    return owner < N_OTG ? (int)owner : -1;
}

static bool dcn_master_locked(ProsperoDcn *d, int otg)
{
    int owner = dcn_master_lock_owner(d, otg);

    return owner >= 0 && (R(OTG_MASTER_LOCK(owner)) & OTG_LOCK_REQUEST);
}

static void dcn_cancel_flip_timer(ProsperoDcn *d, int h)
{
    d->flip_due[h] = -1;
    timer_del(d->flip_timers[h]);
}

static void dcn_flip_irq(ProsperoDcn *d, int h)
{
    /* DCN2 SURFACE_FLIP_INT_MASK enables this sticky source. Public HUBP0..3
     * flip source IDs are 0x4f..0x52, DCN client 4. */
    uint32_t v = R(HUBP_FLIP_INT(h));

    if ((v & BIT(16)) && (v & BIT(0))) {
        if (!(v & BIT(17))) {
            bool queued = prospero_gpu_ih_push(d->engine, 4, 0x4f + h, 0);
            if (queued) {
                R(HUBP_FLIP_INT(h)) |= BIT(17);
            }
            qemu_log_mask(LOG_UNIMP, "prospero-dcn: HUBP%d flip IH source 0x%x %s\n",
                          h, 0x4f + h, queued ? "queued" : "rejected");
        }
    } else {
        R(HUBP_FLIP_INT(h)) &= ~BIT(17);
    }
}

/*
 * PROSPERO_TUNE_FILE: a file with a number, read every second, to compare two
 * ways of doing something within one run. 1: present under the BQL.
 */
static void dcn_tune(void)
{
    static int last = -1;
    const char *path = getenv("PROSPERO_TUNE_FILE");
    g_autofree char *text = NULL;
    int bits = 0;

    if (path && g_file_get_contents(path, &text, NULL, NULL)) {
        bits = atoi(text);
    }
    dpy_present.hold = bits & 1;
    if (dpy_present.count) {
        qemu_log("prospero-present: tune=%d n=%u %.2f ms each\n", MAX(last, 0),
                 dpy_present.count, dpy_present.us / 1e3 / dpy_present.count);
        dpy_present.count = 0;
        dpy_present.us = 0;
    }
    last = bits;
}

/* The FPS log also lists every frame's time in ms: averages hide late ones. */
static void dcn_frame_time(ProsperoDcn *d, int which)
{
    int64_t now = g_get_monotonic_time();

    if (!d->fps_enabled) {
        return;
    }
    if (!d->frame_ms[which]) {
        d->frame_ms[which] = g_string_new(NULL);
    }
    if (!which) {
        prospero_gpu_prof_frame((now - d->frame_last[0]) / 1000.0);
    }
    if (d->frame_last[which]) {
        g_string_append_printf(d->frame_ms[which], " %.1f",
                               (now - d->frame_last[which]) / 1000.0);
    }
    d->frame_last[which] = now;
}

static void dcn_latch(ProsperoDcn *d, int h)
{
    R(HUBP_INUSE(h)) = d->flip_addr[h];
    R(HUBP_INUSE_HI(h)) = d->flip_addr[h] >> 32;
    d->inuse_vmid[h] = d->flip_vmid[h];
    d->inuse_keys[h] = d->flip_keys[h];
    R(HUBP_FLIP_CTL(h)) &= ~BIT(8);
    dcn_cancel_flip_timer(d, h);
    R(HUBP_FLIP_INT(h)) |= BIT(16);
    d->fps_guest_cnt++;
    dcn_frame_time(d, 0);
    PROSPERO_TL("latch", h, d->flip_addr[h]);
    if (d->live_mode && d->show_bh) {
        qemu_bh_schedule(d->show_bh);
    }
    qemu_log_mask(LOG_UNIMP, "prospero-dcn: HUBP%d latched address 0x%" PRIx64
                  " vmid %u, routed OTG %d\n", h, d->flip_addr[h],
                  d->inuse_vmid[h], dcn_hubp_otg(d, h));
    dcn_flip_irq(d, h);
}

static bool dcn_flip_locked(ProsperoDcn *d, int h, int otg)
{
    return (R(HUBP_FLIP_CTL(h)) & BIT(0)) || dcn_master_locked(d, otg);
}

static void dcn_sync(ProsperoDcn *d)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (int h = 0; h < N_HUBP; h++) {
        if (d->flip_due[h] >= 0 && now >= d->flip_due[h]) {
            if (dcn_flip_locked(d, h, dcn_hubp_otg(d, h))) {
                dcn_cancel_flip_timer(d, h);
            } else {
                dcn_latch(d, h);
            }
        }
    }
}

static void dcn_flip_tick(void *opaque)
{
    DcnIrq *flip = opaque;
    dcn_sync(flip->d);
}

/*
 * The main loop also draws the window, several ms at a time. A vertical
 * interrupt that late reaches the guest together with the flip it announces,
 * and the shell then waits for another frame. So the display's timers run in a
 * thread of their own (PROSPERO_DCN_THREAD=0: in the main loop, as with qtest,
 * which steps the clock there).
 *
 * A timer callback may not wait for the BQL: stopping the machine disables the
 * clock with the BQL held, and that waits for running callbacks. So the
 * callback only schedules the work.
 */
static void dcn_timer_thread(void *opaque)
{
    DcnIrq *irq = opaque;

    qemu_bh_schedule(irq->bh);
}

static void dcn_irq_tick_thread(void *opaque)
{
    BQL_LOCK_GUARD();
    dcn_irq_tick(opaque);
}

static void dcn_flip_tick_thread(void *opaque)
{
    BQL_LOCK_GUARD();
    dcn_flip_tick(opaque);
}

static AioContext *dcn_timer_context(void)
{
    static IOThread *thread;
    const char *e = getenv("PROSPERO_DCN_THREAD");

    if (qtest_enabled() || (e && e[0] == '0')) {
        return NULL;
    }
    if (!thread) {
        thread = iothread_create("prospero-display", &error_abort);
    }
    return iothread_get_aio_context(thread);
}

static void dcn_schedule_flip(ProsperoDcn *d, int h)
{
    uint32_t vt, start, end;
    int i = dcn_hubp_otg(d, h);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), phase;

    dcn_cancel_flip_timer(d, h);
    if (dcn_flip_locked(d, h, i)) {
        return;
    }
    if ((R(HUBP_FLIP_CTL(h)) & BIT(1)) || i < 0) {
        dcn_latch(d, h);
        return;
    }
    dcn_otg_timing(d, i, &vt, &start, &end);
    phase = ((int64_t)MIN(start, vt - 1) * DCN_FRAME_NS + vt - 1) / vt;
    d->flip_due[h] = d->otg_start_ns[i] +
        ((now - d->otg_start_ns[i]) / DCN_FRAME_NS) * DCN_FRAME_NS + phase;
    if (d->flip_due[h] <= now) {
        d->flip_due[h] += DCN_FRAME_NS;
    }
    timer_mod(d->flip_timers[h], d->flip_due[h]);
}

static void dcn_submit(ProsperoDcn *d, int h)
{
    /* The driver programs VMID_SETTINGS_0 with the surface address
     * before submitting the flip. Keep them together through vblank. */
    d->flip_vmid[h] = R(HUBP_VMID(h)) & 0xfu;
    d->flip_addr[h] = (uint64_t)(R(HUBP_PRI_ADDR_HI(h)) & 0xffff) << 32 |
                     (R(HUBP_PRI_ADDR(h)) & 0xffffff00u);
    d->flip_keys[h] = !(R(HUBP_SURF_CONTROL(h)) & BIT(1)) ? 0 :
                      (uint64_t)(R(HUBP_META_HI(h)) & 0xffff) << 32 |
                      (R(HUBP_META_ADDR(h)) & 0xffffff00u);
    R(HUBP_FLIP_CTL(h)) |= BIT(8);
    PROSPERO_TL("flip", h, d->flip_addr[h]);
    dcn_schedule_flip(d, h);
}

static void dcn_master_lock_changed(ProsperoDcn *d, uint32_t off)
{
    for (int h = 0; h < N_HUBP; h++) {
        if (R(HUBP_FLIP_CTL(h)) & BIT(8)) {
            int otg = dcn_hubp_otg(d, h);
            int owner = dcn_master_lock_owner(d, otg);

            if ((otg >= 0 && off == OTG_GLOBAL_CTL0(otg)) ||
                (owner >= 0 && off == OTG_MASTER_LOCK(owner))) {
                dcn_schedule_flip(d, h);
            }
        }
    }
}

uint32_t prospero_dcn_read(ProsperoDcn *d, uint32_t off, uint32_t v)
{
    dcn_sync(d);
    v = R(off);
    for (int i = 0; i < N_OTG; i++) {
        bool en = R(OTG_CONTROL(i)) & 1;
        uint32_t frame, line, vtotal, vbs, vbe;

        /* AMD DCN2: ODM CLK_EN bit 1 -> CLK_ON bit 2; OTG CLK_EN
         * bit 0 -> CLK_ON bit 8. Original 7.00 804cd5b0 writes each
         * enable and polls these status bits before timing programming.
         * No automatic clock-gating or PLL-lock behavior is inferred. */
        if (off == OPTC_INPUT_CLOCK(i)) {
            return (v & ~BIT(2)) | ((v & BIT(1)) ? BIT(2) : 0);
        }
        if (off == OTG_CLOCK_CTL(i)) {
            return (v & ~BIT(8)) | ((v & BIT(0)) ? BIT(8) : 0);
        }
        if (off == OTG_MASTER_LOCK(i)) {
            return (v & ~OTG_LOCK_STATUS) |
                   ((v & OTG_LOCK_REQUEST) ? OTG_LOCK_STATUS : 0);
        }
        if (off == OTG_CONTROL(i)) {
            return (v & ~(1u << 16)) | (en ? 1u << 16 : 0);
        }
        if (off == OTG_BLANK_CTL(i)) {
            return (v & ~1u) | ((v >> 8) & 1);
        }
        for (int n = 0; n < 3; n++) {
            if (off == OTG_INT_CTL(i, n)) {
                uint32_t pos = R(OTG_INT_POS(i, n));
                uint32_t start = pos & 0x7fff, end = (pos >> 16) & 0x7fff;
                uint32_t cur_line = en ? dcn_otg_line(d, i, &frame) : 0;
                bool active = en && (start <= end ?
                    cur_line >= start && cur_line <= end :
                    cur_line >= start || cur_line <= end);
                return (v & ~BIT(12)) | (active ? BIT(12) : 0);
            }
        }
        if (!en) {
            continue;
        }
        if (off == OTG_FRAME_COUNT(i)) {
            dcn_otg_line(d, i, &frame);
            return frame & 0xffffff;
        }
        if (off == OTG_STATUS_POS(i)) {
            uint32_t ht = (R(OTG_H_TOTAL(i)) & 0x7fff) + 1;
            int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                        d->otg_start_ns[i];
            dcn_otg_timing(d, i, &vtotal, &vbs, &vbe);
            return (dcn_otg_line(d, i, &frame) & 0x7fff) |
                (((t % DCN_FRAME_NS) * vtotal * ht / DCN_FRAME_NS % ht) << 16);
        }
        if (off == OTG_STATUS(i)) {
            line = dcn_otg_line(d, i, &frame);
            dcn_otg_timing(d, i, &vtotal, &vbs, &vbe);
            bool blank = vbs > vbe ? line >= vbs || line < vbe :
                                    line >= vbs && line < vbe;
            return blank ? 1 : 2;  /* V_BLANK : V_ACTIVE_DISP */
        }
    }
    for (int i = 0; i < N_OPP; i++) {
        /* OPP_PIPE_CLOCK_EN bit 0 -> read-only OPP_PIPE_CLOCK_ON bit 1.
         * The 13.20 DCE attach (raw 477c95..477d1a) enables pipes 0 and 1
         * and polls ON up to 1000 times each. */
        if (off == OPP_PIPE_CONTROL(i)) {
            return (v & ~BIT(1)) | ((v & BIT(0)) ? BIT(1) : 0);
        }
    }
    for (int i = 0; i < N_HUBP; i++) {
        if (off == HUBP_FLIP_CTL(i)) {
            return R(off);
        }
    }
    return v;
}

void prospero_dcn_write(ProsperoDcn *d, uint32_t off, uint32_t v,
                        uint32_t old)
{
    dcn_sync(d);
    for (int i = 0; i < N_OTG; i++) {
        if (off == OPTC_INPUT_CLOCK(i)) {
            R(off) = v & ~BIT(2);
        }
        if (off == OTG_CLOCK_CTL(i)) {
            R(off) = v & ~BIT(8);
        }
        if (off == OTG_MASTER_LOCK(i)) {
            /* Acknowledge the held update lock. The DB/keepout timing
             * controls are outside the modeled surface-flip subset. */
            R(off) = v & ~OTG_LOCK_STATUS;
            if ((v ^ old) & OTG_LOCK_REQUEST) {
                dcn_master_lock_changed(d, off);
            }
        }
        if (off == OTG_GLOBAL_CTL0(i) && ((v ^ old) & OTG_LOCK_SEL_MASK)) {
            dcn_master_lock_changed(d, off);
        }
        for (int n = 0; n < 3; n++) {
            if (off == OTG_INT_CTL(i, n)) {
                R(off) = (v & ~(BIT(12) | BIT(16) | BIT(20))) |
                         ((v & BIT(20)) ? 0 : (old & BIT(16)));
            }
            if (off == OTG_INT_CTL(i, n) || off == OTG_INT_POS(i, n)) {
                dcn_irq_schedule(d, i);
            }
        }
        if (off == OTG_CONTROL(i) && ((v ^ old) & 1)) {
            d->otg_start_ns[i] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            qemu_log_mask(LOG_UNIMP, "prospero-dcn: OTG%d master %s\n", i,
                          (v & 1) ? "enabled" : "disabled");
            /* Keep the submission across a stop. A restarted OTG has
             * a new phase, so calculate a fresh vblank deadline. */
            for (int h = 0; h < N_HUBP; h++) {
                if (!(R(HUBP_FLIP_CTL(h)) & BIT(8)) || !dcn_routes(d, h, i)) {
                    continue;
                }
                if (dcn_hubp_otg(d, h) < 0) {
                    dcn_cancel_flip_timer(d, h);
                } else {
                    dcn_schedule_flip(d, h);
                }
            }
        }
        if (off == OTG_GLOBAL_SYNC(i)) {
            /* OCCURRED is hardware-owned; CLEAR acknowledges it. */
            R(off) = (v & ~(GSS_VREADY_OCCURRED | GSS_VREADY_CLEAR)) |
                     ((v & GSS_VREADY_CLEAR) ? 0 : (old & GSS_VREADY_OCCURRED));
        }
        if (off == OTG_CONTROL(i) || off == OTG_V_TOTAL(i) ||
            off == OTG_V_BLANK_SE(i) || off == OTG_GLOBAL_SYNC(i)) {
            dcn_irq_schedule(d, i);
        }
    }
    for (int i = 0; i < N_HUBP; i++) {
        if (off == HUBP_FLIP_INT(i)) {
            uint32_t occurred = old & (BIT(16) | BIT(18));
            if (v & BIT(8)) {
                occurred &= ~BIT(16);
            }
            if (v & BIT(9)) {
                occurred &= ~BIT(18);
            }
            R(off) = (v & ~(BIT(8) | BIT(9) | (15u << 16))) | occurred |
                     (old & BIT(17));
            dcn_flip_irq(d, i);
        } else if (off == HUBP_PRI_ADDR(i)) {
            dcn_submit(d, i);
        } else if (off == HUBP_FLIP_CTL(i)) {
            /* Only a low-address write captures a new address/VMID pair.
             * Lock transitions suspend or resume that same submission. */
            R(off) = (v & ~BIT(8)) | (old & BIT(8));
            if (((old ^ v) & BIT(0)) && (old & BIT(8))) {
                dcn_schedule_flip(d, i);
            }
        } else if (off == HUBP_INUSE(i) || off == HUBP_INUSE_HI(i)) {
            R(off) = old;
        }
    }
}

static hwaddr dcn_bus_address(ProsperoDcn *d, uint64_t a)
{
    uint64_t base = (uint64_t)(R(DCN_VM_FB_BASE) & 0xffffff) << 24;
    uint64_t top = (uint64_t)(R(DCN_VM_FB_TOP) & 0xffffff) << 24;
    uint64_t ofs = (uint64_t)(R(DCN_VM_FB_OFFSET) & 0xffffff) << 24;

    if ((R(DCN_VM_FB_BASE) || R(DCN_VM_FB_TOP) || R(DCN_VM_FB_OFFSET)) &&
        top >= base && a >= base && a <= top + 0xffffff) {
        return a - base + ofs;
    }
    return a;
}

static void dcn_note(ProsperoDcn *d, uint32_t key, const char *fmt, ...)
    G_GNUC_PRINTF(3, 4);
static void dcn_note(ProsperoDcn *d, uint32_t key, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(d->state, sizeof(d->state), fmt, ap);
    va_end(ap);
    if (key != d->last_key) {
        d->last_key = key;
        qemu_log_mask(LOG_UNIMP, "prospero-dcn: scanout %s\n", d->state);
    }
}

static void dcn_black(ProsperoDcn *d, int w, int h)
{
    DisplaySurface *s = qemu_console_surface(d->con);

    if (s && surface_width(s) == w && surface_height(s) == h &&
        d->surface_is_black && !d->force_scanout) {
        return;
    }
    if (!s || surface_width(s) != w || surface_height(s) != h) {
        s = qemu_create_displaysurface(w, h);
        dpy_gfx_replace_surface(d->con, s);
    }
    memset(surface_data(s), 0, surface_stride(s) * h);
    d->surface_is_black = true;
    d->force_scanout = false;
    dpy_gfx_update_full(d->con);
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost pixel. */
static const struct {
    char ch;
    uint8_t rows[7];
} dcn_font[] = {
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } },
    { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } },
    { '3', { 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } },
    { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } },
    { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } },
    { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C } },
    { ':', { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 } },
    { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
};

/*
 * Roll the per-second counters and, if the surface is 32bpp, draw
 * "G <guest fps> W <window fps>" (2x scaled, white on black) at (8,8).
 * Called right before dpy_gfx_update_full in the normal scanout path, so
 * it counts exactly the scanouts that copied pixels.
 */
static void dcn_fps_overlay(ProsperoDcn *d, DisplaySurface *s)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    char txt[48];
    int n, w, h, stride;

    if (!d->fps_enabled || !s) {
        return;
    }
    d->fps_win_cnt++;
    dcn_frame_time(d, 1);
    if (d->fps_last_rt_ms == 0) {
        d->fps_last_rt_ms = now;
        d->fps_guest_cnt = 0;
        d->fps_win_cnt = 0;
    } else if (now - d->fps_last_rt_ms >= 1000) {
        double secs = (now - d->fps_last_rt_ms) / 1000.0;

        d->fps_guest = d->fps_guest_cnt / secs;
        d->fps_window = d->fps_win_cnt / secs;
        d->fps_guest_cnt = 0;
        d->fps_win_cnt = 0;
        d->fps_last_rt_ms = now;
        qemu_log_mask(LOG_UNIMP, "prospero-dcn-fps: guest=%.1f window=%.1f\n",
                      d->fps_guest, d->fps_window);
        for (n = 0; n < 2; n++) {
            if (d->frame_ms[n] && d->frame_ms[n]->len) {
                qemu_log("prospero-dcn-frames: %s%s\n", n ? "window" : "guest",
                         d->frame_ms[n]->str);
                g_string_truncate(d->frame_ms[n], 0);
            }
        }
        dcn_tune();
    }
    if (surface_bits_per_pixel(s) != 32) {
        return;
    }
    n = snprintf(txt, sizeof(txt), "G %.1f W %.1f", d->fps_guest,
                 d->fps_window);
    w = surface_width(s);
    h = surface_height(s);
    stride = surface_stride(s);
    for (int y = 4; y < 4 + 14 + 8 && y < h; y++) {
        uint32_t *p = (uint32_t *)((uint8_t *)surface_data(s) + y * stride);

        for (int x = 4; x < 4 + n * 12 + 8 && x < w; x++) {
            p[x] = 0;
        }
    }
    for (int i = 0; i < n; i++) {
        const uint8_t *rows = NULL;

        for (size_t g = 0; g < ARRAY_SIZE(dcn_font); g++) {
            if (dcn_font[g].ch == txt[i]) {
                rows = dcn_font[g].rows;
                break;
            }
        }
        for (int r = 0; rows && r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if (!(rows[r] & (0x10 >> c))) {
                    continue;
                }
                for (int dy = 0; dy < 2; dy++) {
                    int y = 8 + r * 2 + dy;
                    uint32_t *p;

                    if (y >= h) {
                        continue;
                    }
                    p = (uint32_t *)((uint8_t *)surface_data(s) + y * stride);
                    for (int dx = 0; dx < 2; dx++) {
                        int x = 8 + i * 12 + c * 2 + dx;

                        if (x < w) {
                            p[x] = 0x00ffffff;
                        }
                    }
                }
            }
        }
    }
}

static bool dcn_vm_translate(ProsperoDcn *d, uint32_t vmid, uint64_t va,
                             uint64_t *bus)
{
    uint32_t *r = d->regs;
    uint32_t mm_cntl = r[0x1a6c0u + vmid];
    uint32_t cntl_idx = (mm_cntl & 1u) ? (0x1a6c0u + vmid) : (0x2880u + vmid);
    uint32_t base_idx = (mm_cntl & 1u) ? (0x1a72bu + 2u * vmid)
                                       : (0x28ebu + 2u * vmid);
    uint32_t start_idx = (mm_cntl & 1u) ? (0x1a74bu + 2u * vmid)
                                        : (0x290bu + 2u * vmid);
    uint32_t end_idx = (mm_cntl & 1u) ? (0x1a76bu + 2u * vmid)
                                      : (0x292bu + 2u * vmid);
    uint32_t cntl = r[cntl_idx];
    uint64_t root = (uint64_t)r[base_idx] | ((uint64_t)r[base_idx + 1] << 32);
    uint64_t start = (uint64_t)r[start_idx] | ((uint64_t)r[start_idx + 1] << 32);
    uint64_t end = (uint64_t)r[end_idx] | ((uint64_t)r[end_idx + 1] << 32);

    if ((cntl & 0x7fu) != 7u || start > end || end >= (1ULL << 36) ||
        (va >> 12) < start || (va >> 12) > end) {
        return false;
    }
    return prospero_gpuvm_system_lookup(root, va, false, bus);
}

static bool dcn_phys_ram_read(uint64_t pa, void *buf, uint32_t len)
{
    hwaddr translated, rem = len;
    MemoryRegion *mr;

    if (pa > 0x0000ffffffffffffULL || len - 1 > 0x0000ffffffffffffULL - pa) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, pa, &translated,
                                 &rem, false, MEMTXATTRS_UNSPECIFIED);
    if (rem < len || !memory_region_is_ram(mr)) {
        return false;
    }
    return address_space_read(&address_space_memory, pa,
                              MEMTXATTRS_UNSPECIFIED, buf, len) == MEMTX_OK;
}

static int dcn_read_row(ProsperoDcn *d, uint32_t vmid, uint64_t row_va,
                        uint8_t *row, uint32_t len)
{
    if (vmid == 0) {
        hwaddr bus = dcn_bus_address(d, row_va);
        if (dcn_phys_ram_read(bus, row, len)) {
            return 0;
        }
        if (prospero_dma_ram_ok(d->gpu, bus, len, false,
                                0x0000ffffffffffffULL)) {
            return pci_dma_read(d->gpu, bus, row, len) == MEMTX_OK ? 0 : -2;
        }
        return -1;
    }
    while (len) {
        uint64_t bus;
        uint32_t n = MIN(len, 4096u - (uint32_t)(row_va & 4095u));
        if (!dcn_vm_translate(d, vmid, row_va, &bus)) {
            return -1;
        }
        if (!dcn_phys_ram_read(bus, row, n)) {
            if (!prospero_dma_ram_ok(d->gpu, bus, n, false,
                                     0x0000ffffffffffffULL)) {
                return -1;
            }
            if (pci_dma_read(d->gpu, bus, row, n) != MEMTX_OK) {
                return -2;
            }
        }
        row_va += n;
        row += n;
        len -= n;
    }
    return 0;
}

/*
 * perf-max: one physically contiguous run of a bulk scanout read. Tries a
 * single RAM copy first; if the run spans a non-RAM region it falls back to
 * the exact per-page logic of dcn_read_row().
 */
static int dcn_read_run(ProsperoDcn *d, uint64_t bus, uint8_t *buf,
                        uint64_t len)
{
    if (len <= UINT32_MAX && dcn_phys_ram_read(bus, buf, (uint32_t)len)) {
        return 0;
    }
    while (len) {
        uint32_t n = MIN(len, 4096u - (uint32_t)(bus & 4095u));

        if (!dcn_phys_ram_read(bus, buf, n)) {
            if (!prospero_dma_ram_ok(d->gpu, bus, n, false,
                                     0x0000ffffffffffffULL)) {
                return -1;
            }
            if (pci_dma_read(d->gpu, bus, buf, n) != MEMTX_OK) {
                return -2;
            }
        }
        bus += n;
        buf += n;
        len -= n;
    }
    return 0;
}

/*
 * perf-max: read a whole range with one GPUVM translation per page and one
 * copy per physically contiguous run. The per-element path below did a
 * function call, a page-cache probe and a 4-byte memcpy per pixel (2M+
 * calls per 4K frame, on the main loop with the BQL held).
 */
static int dcn_read_bulk(ProsperoDcn *d, uint32_t vmid, uint64_t va,
                         uint8_t *buf, uint64_t len)
{
    uint64_t run_bus = 0, run_len = 0;
    uint8_t *run_buf = buf;
    int rc;

    if (vmid == 0) {
        return len <= UINT32_MAX ? dcn_read_row(d, 0, va, buf, (uint32_t)len)
                                 : -1;
    }
    while (len) {
        uint64_t bus;
        uint32_t n = MIN(len, 4096u - (uint32_t)(va & 4095u));

        if (!dcn_vm_translate(d, vmid, va, &bus)) {
            return -1;
        }
        if (run_len && bus == run_bus + run_len) {
            run_len += n;
        } else {
            if (run_len) {
                rc = dcn_read_run(d, run_bus, run_buf, run_len);
                if (rc) {
                    return rc;
                }
            }
            run_bus = bus;
            run_buf = buf;
            run_len = n;
        }
        va += n;
        buf += n;
        len -= n;
    }
    return run_len ? dcn_read_run(d, run_bus, run_buf, run_len) : 0;
}

/* Tiled scanout reads one element at a time; translate once per page. */
static int dcn_read_element(ProsperoDcn *d, uint32_t vmid, uint64_t va,
                            uint8_t *out, uint32_t len)
{
    uint64_t page = va & ~4095ULL;
    DcnPage *p = &d->pages[(page >> 12) % DCN_PAGE_CACHE];

    if ((va & 4095u) + len > 4096u) {
        return dcn_read_row(d, vmid, va, out, len);
    }
    if (!p->valid || p->va != page) {
        p->valid = dcn_read_row(d, vmid, page, p->data, 4096u) == 0;
        p->va = page;
        if (!p->valid) {
            return dcn_read_row(d, vmid, va, out, len);
        }
    }
    memcpy(out, p->data + (va & 4095u), len);
    return 0;
}

static void dcn_ensure_tile_tab(ProsperoDcn *d, uint32_t cpp, uint32_t swm)
{
    uint32_t tw, th, tb;

    if (d->tile_tab && d->tile_cpp == cpp && d->tile_swm == swm) {
        return;
    }
    prospero_surf_tile_dims(cpp, swm, &tw, &th, &tb);
    g_free(d->tile_tab);
    d->tile_tab = g_malloc((size_t)tw * th * sizeof(uint32_t));
    for (uint32_t ly = 0; ly < th; ly++) {
        for (uint32_t lx = 0; lx < tw; lx++) {
            d->tile_tab[ly * tw + lx] =
                (uint32_t)prospero_surf_pixel_offset(lx, ly, tw, cpp, swm);
        }
    }
    d->tile_cpp = cpp;
    d->tile_swm = swm;
    d->tile_tw = tw;
    d->tile_th = th;
    d->tile_tb = tb;
}

/* Is the surface current in RAM, not only in a host GPU image? */
static bool dcn_surface_ready(ProsperoDcn *d, uint32_t vmid, uint64_t va,
                              uint64_t len)
{
    uint64_t off, bus;

    if (!d->engine || !d->engine->cp) {
        return true;
    }
    if (vmid == 0) {
        return prospero_gpu_cp_scanout_ready(d->engine->cp,
                                             dcn_bus_address(d, va), len);
    }
    for (off = 0; off < len; off += 64 * KiB) {
        if (dcn_vm_translate(d, vmid, va + off, &bus) &&
            !prospero_gpu_cp_scanout_ready(d->engine->cp, bus, 1)) {
            return false;
        }
    }
    return true;
}

/*
 * A surface with DCC is cleared through its keys alone, one byte for 256 of
 * the surface; the pixels keep what was drawn before (the system's menus over
 * an application, run 378). Writes the cleared blocks into buf, a copy of the
 * tiled surface from byte first on. Other keys are taken as uncompressed.
 */
static void dcn_resolve_clears(ProsperoDcn *d, int h, uint32_t fmt,
                               uint32_t vmid, uint64_t key_base,
                               uint32_t pitch, bool rx32, uint8_t *buf,
                               uint64_t first, uint64_t len)
{
    uint64_t n = len >> 8;
    uint64_t bytes = n;
    g_autofree uint8_t *keys = NULL;

    /* For a cropped viewport the tile row can start inside a metadata
     * region. Use the full color offset from the surface origin. */
    if (rx32) {
        uint32_t rows = ((first + len) >> 16) / DIV_ROUND_UP(pitch, 128u);

        bytes = prospero_surf_rx32_key_bytes(pitch, rows * 128u);
    }

    if (!key_base || (fmt != 8 && fmt != 10)) {
        return;
    }
    keys = g_try_malloc(bytes);
    if (!keys || dcn_read_bulk(d, vmid, key_base + (rx32 ? 0 : first >> 8),
                               keys, bytes)) {
        if (d->probe_below) {
            qemu_log("prospero-dcn-probe: HUBP%d keys=0x%" PRIx64
                     " read_failed=1\n", h, key_base);
        }
        dcn_note(d, 0xa00 | h, "HUBP%d DCC keys not readable", h);
        return;
    }
    for (uint64_t i = 0; i < n; i++) {
        uint32_t alpha = fmt == 8 ? 0xff000000u : 0xc0000000u, pixel;

        uint64_t k = rx32 ? prospero_surf_rx32_key(first + (i << 8), pitch,
                                                   false) : i;

        switch (keys[k]) {
        case PS_DCC_CLEAR_0000: pixel = 0; break;
        case PS_DCC_CLEAR_0001: pixel = alpha; break;
        case PS_DCC_CLEAR_1110: pixel = ~alpha; break;
        case PS_DCC_CLEAR_1111: pixel = 0xffffffffu; break;
        default: continue;
        }
        for (uint32_t b = 0; b < 256u; b += 4u) {
            stl_le_p(buf + (i << 8) + b, pixel);
        }
    }
}

/* True if the keys say that all of the tiled surface is cleared to nothing. */
static bool dcn_all_clear(ProsperoDcn *d, uint32_t vmid, uint64_t key_base,
                          uint64_t n)
{
    g_autofree uint8_t *keys = NULL;

    if (!key_base) {
        return false;
    }
    keys = g_try_malloc(n);
    return keys && !dcn_read_bulk(d, vmid, key_base, keys, n) &&
           buffer_is_zero(keys, n);
}

/*
 * The planes under the top one. An MPCC lays its DPP's plane (TOP_SEL) over
 * the output of another MPCC (BOT_SEL). The system draws its menus on the top
 * plane, transparent where the foreground application on a lower one shows.
 */
typedef struct DcnBelow {
    int hubp;
    uint32_t control;           /* MPCC_CONTROL, how it lies on the next one */
    uint32_t vmid, fmt, swm, w, h, x0, y0, pitch;
    uint64_t addr, keys;
    bool swap_rb;
} DcnBelow;

/* Sample the same output positions before DCC resolution and after blending.
 * Include the edges: the last visible pixels can lie beyond w*h*4 in a tile.
 * The low 30 bits of ARGB2101010 include colour in the high byte. */
enum { PROBE_COLS = 33, PROBE_ROWS = 19 };
typedef struct DcnBelowProbe {
    uint32_t before[PROBE_ROWS * PROBE_COLS];
    unsigned raw_rgb, open, resolved_rgb, changed, out_rgb;
} DcnBelowProbe;

static void dcn_probe_sample(DcnBelowProbe *p, const DcnBelow *b,
                             const uint8_t *buf, const uint16_t *left,
                             const uint8_t *pixels, int stride,
                             uint32_t out_w, uint32_t out_h)
{
    uint32_t mask = b->fmt == 10 ? 0x3fffffffu : 0xffffffu;

    for (unsigned j = 0; j < PROBE_ROWS; j++) {
        uint32_t y = j * (out_h - 1) / (PROBE_ROWS - 1);
        uint32_t sy = b->y0 + y * b->h / out_h;
        const uint32_t *dst = (const uint32_t *)(pixels + (size_t)y * stride);

        for (unsigned i = 0; i < PROBE_COLS; i++) {
            uint32_t x = i * (out_w - 1) / (PROBE_COLS - 1);
            uint32_t sx = b->x0 + x * b->w / out_w;
            uint64_t off = prospero_surf_pixel_offset(sx, sy, b->pitch,
                                                       4, b->swm);
            uint32_t rgb = ldl_le_p(buf + off) & mask;
            unsigned k = j * PROBE_COLS + i;

            if (left) {
                p->before[k] = dst[x] & 0xffffffu;
                p->open += left[(size_t)y * out_w + x] != 0;
                p->raw_rgb += rgb != 0;
            } else {
                p->resolved_rgb += rgb != 0;
                p->changed += p->before[k] != (dst[x] & 0xffffffu);
                p->out_rgb += (dst[x] & 0xffffffu) != 0;
            }
        }
    }
}

/* How opaque a pixel of a plane is, 0 to 255. */
static uint32_t dcn_opacity(uint32_t control, uint32_t alpha)
{
    if ((control & 3) != 3) {
        return 255;                             /* not blended */
    }
    switch ((control >> 4) & 3) {
    case 0:
        return alpha;
    case 1:
        return alpha * (control >> 24) / 255u;  /* GLOBAL_GAIN */
    default:
        return (control >> 16) & 0xff;          /* GLOBAL_ALPHA */
    }
}

/* The visible planes under MPCC m, from the top down; *addresses tells two
 * pictures apart. */
static int dcn_planes_below(ProsperoDcn *d, int m, DcnBelow *list,
                            uint64_t *addresses)
{
    uint32_t seen = 0;
    int n = 0;

    *addresses = 0;
    while (!d->one_plane && !(seen & BIT(m)) &&
           (R(MPCC_CONTROL(m)) & 3) == 3) {
        DcnBelow *b = &list[n];
        uint32_t hubp;

        seen |= BIT(m);
        m = R(MPCC_BOT_SEL(m)) & 0xf;
        if (m >= N_MPCC || (seen & BIT(m))) {
            break;
        }
        hubp = R(MPCC_TOP_SEL(m)) & 0xf;
        b->control = R(MPCC_CONTROL(m));
        if (hubp >= N_HUBP || (R(HUBP_CNTL(hubp)) & 5) ||
            !dcn_opacity(b->control, 255)) {
            continue;
        }
        b->hubp = hubp;
        b->vmid = d->inuse_vmid[hubp];
        b->keys = d->inuse_keys[hubp];
        b->fmt = R(HUBP_SURF_CONFIG(hubp)) & 0x7f;
        b->swm = R(HUBP_TILING(hubp)) & 0x1f;
        b->w = R(HUBP_VP_DIM(hubp)) & 0x3fff;
        b->h = (R(HUBP_VP_DIM(hubp)) >> 16) & 0x3fff;
        b->x0 = R(HUBP_VP_START(hubp)) & 0x3fff;
        b->y0 = (R(HUBP_VP_START(hubp)) >> 16) & 0x3fff;
        b->pitch = (R(HUBP_PITCH(hubp)) & 0x3fff) + 1;
        b->addr = (uint64_t)(R(HUBP_INUSE_HI(hubp)) & 0xffff) << 32 |
                  R(HUBP_INUSE(hubp));
        b->swap_rb = ((R(HUBPRET_CONTROL(hubp)) >> 22) & 3) == 2;
        if (!b->w || !b->h || b->w > 3840 || b->h > 2160 ||
            b->x0 + b->w > b->pitch || (b->fmt != 8 && b->fmt != 10) ||
            !(b->swm == 0 || (b->swm >= 5 && b->swm <= 11) ||
              (b->swm >= 21 && b->swm <= 27))) {
            dcn_note(d, 0x800 | hubp, "HUBP%u below: format %u swizzle %u "
                     "%ux%u not rendered", hubp, b->fmt, b->swm, b->w, b->h);
            continue;
        }
        *addresses = *addresses * 31 + b->addr + 1;
        n++;
    }
    return n;
}

/* The bytes of a plane below from its base to the last line shown. */
static uint64_t dcn_below_span(const DcnBelow *b)
{
    uint32_t tw = 1, th = 1, tb = 4;

    if (b->swm) {
        prospero_surf_tile_dims(4, b->swm, &tw, &th, &tb);
    }
    return (uint64_t)DIV_ROUND_UP(b->y0 + b->h, th) *
           DIV_ROUND_UP(b->pitch, tw) * tb;
}

/*
 * Whether the pictures of all planes below are ready (via host GPU scanout
 * blit directly into d->below_gpu_px[i], avoiding 32 MiB tiled write-back to
 * RAM, or already in RAM). If a blit is in-flight or RAM write-back is needed,
 * returns false so the caller retries in 3 ms.
 */
static bool dcn_below_ready(ProsperoDcn *d, const DcnBelow *list, int n,
                            uint32_t out_w, uint32_t out_h,
                            bool *gpu_ok)
{
    size_t need = (size_t)out_w * out_h * 4u;

    for (int i = 0; i < n; i++) {
        const DcnBelow *b = &list[i];

        gpu_ok[i] = false;
        if (b->swm != 0 && !b->x0 && !b->y0 && b->w && b->h &&
            d->engine && d->engine->cp) {
            ProsperoScanoutReq req = {
                .pa = b->vmid ? 0 : dcn_bus_address(d, b->addr),
                .w = b->w, .h = b->h, .pitch = b->pitch, .sw_mode = b->swm,
                .fmt = b->fmt, .swap_rb = b->swap_rb,
                .out_w = out_w, .out_h = out_h,
            };

            if (!b->vmid || dcn_vm_translate(d, b->vmid, b->addr, &req.pa)) {
                int st;

                if (d->below_gpu_cap[i] < need) {
                    g_free(d->below_gpu_px[i]);
                    d->below_gpu_px[i] = g_try_malloc(need);
                    d->below_gpu_cap[i] = d->below_gpu_px[i] ? need : 0;
                }
                if (d->below_gpu_px[i]) {
                    bql_unlock();
                    st = prospero_gpu_cp_scanout_image(d->engine->cp, &req,
                                                       d->below_gpu_px[i],
                                                       out_w * 4u);
                    bql_lock();
                    if (st == 0) {
                        return false;
                    }
                    if (st > 0) {
                        gpu_ok[i] = true;
                        continue;
                    }
                }
            }
        }
        if (!dcn_surface_ready(d, b->vmid, b->addr, dcn_below_span(b))) {
            return false;
        }
    }
    return true;
}

/*
 * Lays the picture of the top plane, whose alpha is still in the high byte of
 * each pixel, over the planes below. Each of those is taken to fill the
 * screen, as the DPP scaler does for applications; its nearest pixel is shown.
 */
static void dcn_blend_below(ProsperoDcn *d, DisplaySurface *s, uint32_t control,
                            const DcnBelow *list, int n, const char *top,
                            const bool *gpu_ok)
{
    uint32_t out_w = surface_width(s), out_h = surface_height(s);
    uint8_t *pixels = surface_data(s);
    int stride = surface_stride(s);
    g_autofree uint16_t *left = g_new(uint16_t, (size_t)out_w * out_h);
    g_autofree uint32_t *column = g_new(uint32_t, out_w);
    g_autofree uint32_t *tile = g_new(uint32_t, out_w);

    /*
     * Up to 18 ms for a 4K picture, 9% of the time in run 483, in which the
     * GPU thread and the vCPUs waited. Nothing here needs the BQL: only this
     * thread replaces the surface or uses the buffers, guest memory is read
     * under RCU, and what the registers say may have changed a moment later
     * just as well.
     */
    if (d->live_mode) {
        bql_unlock();
    }
    /* left: how much of the light from below still gets through, 0 to 255 */
    for (uint32_t y = 0; y < out_h; y++) {
        uint32_t *dst = (uint32_t *)(pixels + (size_t)y * stride);

        for (uint32_t x = 0; x < out_w; x++) {
            uint32_t p = dst[x], a = dcn_opacity(control, p >> 24);

            left[(size_t)y * out_w + x] = 255u - a;
            if (a != 255u && !(control & 0x40)) {   /* not multiplied yet */
                p = (((p & 0xff00ff) * a / 255u) & 0xff0000) |
                    ((p & 0xff) * a / 255u) |
                    ((((p >> 8) & 0xff) * a / 255u) << 8);
            }
            dst[x] = p & 0xffffff;
        }
    }
    for (int i = 0; i < n; i++) {
        const DcnBelow *b = &list[i];
        uint32_t tw = 1, th = 1, tb = 4, per_row = b->pitch;
        g_autofree DcnBelowProbe *probe = NULL;
        bool ready;
        uint64_t bus = 0, keys = 0;
        uint64_t len;

        if (gpu_ok && gpu_ok[i] && d->below_gpu_px[i]) {
            const uint32_t *src_px = d->below_gpu_px[i];

            for (uint32_t y = 0; y < out_h; y++) {
                uint32_t *dst = (uint32_t *)(pixels + (size_t)y * stride);
                const uint32_t *src = src_px + (size_t)y * out_w;
                uint16_t *through = left + (size_t)y * out_w;

                for (uint32_t x = 0; x < out_w; x++) {
                    uint32_t t = through[x], p, r, g, bl, a, gain;

                    if (!t) {
                        continue;
                    }
                    p = src[x];
                    if (t == 255u && !dst[x] && (b->control & 3) != 3) {
                        dst[x] = p & 0xffffff;
                        through[x] = 0;
                        continue;
                    }
                    bl = p & 0xff;
                    g = (p >> 8) & 0xff;
                    r = (p >> 16) & 0xff;
                    a = dcn_opacity(b->control, p >> 24);
                    gain = (b->control & 3) == 3 && (b->control & 0x40)
                           ? t : t * a / 255u;
                    r = MIN(255u, ((dst[x] >> 16) & 0xff) + r * gain / 255u);
                    g = MIN(255u, ((dst[x] >> 8) & 0xff) + g * gain / 255u);
                    bl = MIN(255u, (dst[x] & 0xff) + bl * gain / 255u);
                    dst[x] = r << 16 | g << 8 | bl;
                    through[x] = t * (255u - a) / 255u;
                }
            }
            if (d->probe_below) {
                bus = b->vmid ? b->addr : dcn_bus_address(d, b->addr);
                qemu_log("prospero-dcn-below: HUBP%d addr=0x%" PRIx64
                         " %s=0x%" PRIx64 " vmid=%u gpu_scanout=1"
                         " %ux%u+%u+%u pitch=%u sw=%u fmt=%u swap=%d"
                         " top=%s ctl=0x%x/0x%x out=%ux%u ms=%" PRId64 "\n",
                         b->hubp, b->addr, b->vmid ? "va" : "bus", bus,
                         b->vmid, b->w, b->h, b->x0, b->y0, b->pitch, b->swm,
                         b->fmt, b->swap_rb, top, control, b->control,
                         out_w, out_h, g_get_monotonic_time() / 1000);
            }
            continue;
        }
        if (b->swm) {
            dcn_ensure_tile_tab(d, 4, b->swm);
            tw = d->tile_tw;
            th = d->tile_th;
            tb = d->tile_tb;
            per_row = (b->pitch + tw - 1u) / tw;
        }
        len = (uint64_t)DIV_ROUND_UP(b->y0 + b->h, th) * per_row * tb;
        if (d->below_cap < len) {
            g_free(d->below_buf);
            d->below_buf = g_try_malloc(len);
            d->below_cap = d->below_buf ? len : 0;
        }
        /* Only a forced picture gets here before this is so. */
        if (d->live_mode) {
            bql_lock();
        }
        ready = dcn_surface_ready(d, b->vmid, b->addr, len);
        if (d->live_mode) {
            bql_unlock();
        }
        if (!d->below_buf ||
            dcn_read_bulk(d, b->vmid, b->addr, d->below_buf, len)) {
            if (d->probe_below) {
                qemu_log("prospero-dcn-below: HUBP%d addr=0x%" PRIx64
                         " vmid=%u ready=%d read_failed=1\n",
                         b->hubp, b->addr, b->vmid, ready);
            }
            dcn_note(d, 0x900 | b->hubp, "HUBP%d below: DMA read failed",
                     b->hubp);
            continue;
        }
        if (d->probe_below) {
            probe = g_new0(DcnBelowProbe, 1);
            bus = b->vmid ? b->addr : dcn_bus_address(d, b->addr);
            keys = b->keys;
            dcn_probe_sample(probe, b, d->below_buf, left, pixels, stride,
                             out_w, out_h);
        }
        if (b->swm) {
            bool rx32 = b->swm == 27 && !(b->addr & 0xffffu);

            dcn_resolve_clears(d, b->hubp, b->fmt, b->vmid, b->keys,
                               b->pitch, rx32, d->below_buf, 0, len);
        }
        for (uint32_t x = 0; x < out_w; x++) {
            uint32_t sx = b->x0 + (uint32_t)((uint64_t)x * b->w / out_w);

            column[x] = b->swm ? sx % tw : 0;
            tile[x] = sx / tw * tb;             /* linear: tiles of a pixel */
        }
        for (uint32_t y = 0; y < out_h; y++) {
            uint32_t *dst = (uint32_t *)(pixels + (size_t)y * stride);
            uint32_t sy = b->y0 + (uint32_t)((uint64_t)y * b->h / out_h);
            const uint8_t *from = d->below_buf +
                                  (uint64_t)(sy / th) * per_row * tb;
            const uint32_t *table = b->swm ? d->tile_tab + (sy % th) * tw : NULL;
            uint16_t *through = left + (size_t)y * out_w;

            for (uint32_t x = 0; x < out_w; x++) {
                uint32_t t = through[x], p, r, g, bl, a, gain;

                if (!t) {
                    continue;
                }
                p = ldl_le_p(from + tile[x] + (table ? table[column[x]] : 0));
                if (t == 255u && b->fmt == 8 && !b->swap_rb && !dst[x] &&
                    (b->control & 3) != 3) {
                    dst[x] = p & 0xffffff;      /* the usual case, all of it */
                    through[x] = 0;
                    continue;
                }
                if (b->fmt == 8) {
                    bl = p & 0xff; g = (p >> 8) & 0xff; r = (p >> 16) & 0xff;
                    a = p >> 24;
                } else {
                    bl = (p >> 2) & 0xff; g = (p >> 12) & 0xff;
                    r = (p >> 22) & 0xff; a = (p >> 30) * 85u;
                }
                if (b->swap_rb) {
                    uint32_t swap = r; r = bl; bl = swap;
                }
                a = dcn_opacity(b->control, a);
                gain = (b->control & 3) == 3 && (b->control & 0x40)
                       ? t : t * a / 255u;
                r = MIN(255u, ((dst[x] >> 16) & 0xff) + r * gain / 255u);
                g = MIN(255u, ((dst[x] >> 8) & 0xff) + g * gain / 255u);
                bl = MIN(255u, (dst[x] & 0xff) + bl * gain / 255u);
                dst[x] = r << 16 | g << 8 | bl;
                through[x] = t * (255u - a) / 255u;
            }
        }
        if (probe) {
            dcn_probe_sample(probe, b, d->below_buf, NULL, pixels, stride,
                             out_w, out_h);
            qemu_log("prospero-dcn-below: HUBP%d addr=0x%" PRIx64
                     " %s=0x%" PRIx64 " vmid=%u ready=%d keys=0x%" PRIx64
                     " %ux%u+%u+%u pitch=%u sw=%u fmt=%u swap=%d len=0x%" PRIx64
                     " top=%s ctl=0x%x/0x%x out=%ux%u ms=%" PRId64 " samples=%u"
                     " raw_rgb=%u resolved_rgb=%u open=%u changed=%u out_rgb=%u\n",
                     b->hubp, b->addr, b->vmid ? "va" : "bus", bus,
                     b->vmid, ready, keys, b->w, b->h, b->x0, b->y0, b->pitch,
                     b->swm, b->fmt, b->swap_rb, len, top, control, b->control,
                     out_w, out_h, g_get_monotonic_time() / 1000,
                     (unsigned)ARRAY_SIZE(probe->before),
                     probe->raw_rgb, probe->resolved_rgb, probe->open,
                     probe->changed, probe->out_rgb);
        }
    }
    if (d->live_mode) {
        bql_lock();
    }
}

static void dcn_gfx_update(void *opaque)
{
    ProsperoDcn *d = opaque;
    int otg = -1, opp, hubp = -1, mpcc = 0, n_below;
    DcnBelow below[N_MPCC];
    uint64_t below_addr;

    /*
     * The window is drawn with the BQL released. A vCPU that waits in
     * aio_poll() meanwhile runs the main context's bottom halves, and would
     * enter the UI library a second time. Leave the picture to the main loop,
     * whose timers no other thread runs.
     */
    if (qemu_get_thread_id() != d->show_thread) {
        timer_mod(d->show_retry, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
        return;
    }

    dcn_sync(d);

    for (int i = 0; i < N_OTG; i++) {
        if ((R(OTG_CONTROL(i)) & 1) && !(R(OTG_BLANK_CTL(i)) & 0x100)) {
            otg = i;
            break;
        }
    }
    if (otg < 0) {
        dcn_note(d, 1, "no OTG running (no signal)");
        dcn_black(d, 1920, 1080);
        return;
    }
    opp = (R(OPTC_DATA_SRC(otg)) >> 8) & 0xf;
    if (opp < N_OPP && (R(DPG_CONTROL(opp)) & 1)) {
        dcn_note(d, 0x100 | otg << 4 | opp,
                 "OTG%d <- OPP%d DPG pattern mode %u (not rendered)", otg, opp,
                 (R(DPG_CONTROL(opp)) >> 4) & 7);
        dcn_black(d, 1920, 1080);
        return;
    }
    for (int m = 0; m < N_MPCC; m++) {
        uint32_t top = R(MPCC_TOP_SEL(m)) & 0xf;

        if ((R(MPCC_OPP_ID(m)) & 0xf) == opp && top < N_HUBP) {
            hubp = top;
            mpcc = m;
            break;
        }
    }
    if (hubp < 0 || (R(HUBP_CNTL(hubp)) & 5)) {  /* HUBP_BLANK_EN|HUBP_DISABLE */
        dcn_note(d, 0x200 | otg << 4 | opp, "OTG%d <- OPP%d: no unblanked plane",
                 otg, opp);
        dcn_black(d, 1920, 1080);
        return;
    }
    {
        uint32_t fmt = R(HUBP_SURF_CONFIG(hubp)) & 0x7f;
        uint32_t cpp = (fmt == 1 || fmt == 3) ? 2 : fmt == 26 ? 8 : 4;
        uint32_t swm = R(HUBP_TILING(hubp)) & 0x1f;
        /* PRI_VIEWPORT_WIDTH/HEIGHT hold the size (dcn10 hubp1_program_size) */
        uint32_t w = (R(HUBP_VP_DIM(hubp)) & 0x3fff);
        uint32_t h = (R(HUBP_VP_DIM(hubp)) >> 16) & 0x3fff;
        uint32_t x0 = R(HUBP_VP_START(hubp)) & 0x3fff;
        uint32_t y0 = (R(HUBP_VP_START(hubp)) >> 16) & 0x3fff;
        uint32_t pitch = (R(HUBP_PITCH(hubp)) & 0x3fff) + 1;
        uint64_t addr = (uint64_t)(R(HUBP_INUSE_HI(hubp)) & 0xffff) << 32 |
                        R(HUBP_INUSE(hubp));
        /* HUBPRET_CONTROL.CROSSBAR_SRC_CR_R: 2 selects the ABGR order */
        bool swap_rb = ((R(HUBPRET_CONTROL(hubp)) >> 22) & 3) == 2;
        DisplaySurface *s;
        uint32_t control = R(MPCC_CONTROL(mpcc));
        bool moved;
        uint8_t *row;
        uint32_t vmid = d->inuse_vmid[hubp];
        uint64_t key_base = d->inuse_keys[hubp];
        bool rx32 = swm == 27 && (fmt == 8 || fmt == 10) && !(addr & 0xffffu);
        hwaddr bus = vmid ? addr : dcn_bus_address(d, addr);

        bool swm_ok = (swm == 0) || (swm >= 5 && swm <= 11) ||
                      (swm >= 21 && swm <= 27);
        if (!w || !h || w > 3840 || h > 2160 || x0 + w > pitch || !swm_ok ||
            (fmt != 1 && fmt != 3 && fmt != 8 && fmt != 9 &&
             fmt != 10 && fmt != 26)) {
            dcn_note(d, 0x300 | hubp, "OTG%d <- HUBP%d format %u swizzle %u "
                     "%ux%u not rendered", otg, hubp, fmt, swm, w, h);
            dcn_black(d, 1920, 1080);
            return;
        }
        dcn_note(d, 0x400 | hubp << 4 | otg, "OTG%d <- OPP%d <- HUBP%d "
                 "%ux%u fmt %u pitch %u sw %u at 0x%" PRIx64 " (%s 0x%"
                 HWADDR_PRIx ", vmid %u)", otg, opp, hubp, w, h, fmt, pitch,
                 swm, addr, vmid ? "va" : "bus", bus, vmid);
        n_below = dcn_planes_below(d, mpcc, below, &below_addr);
        moved = addr != d->last_scanout_addr || below_addr != d->last_below_addr;
        uint32_t scale = (d->live_scale > 1 && w > 1920 && h > 1080) ?
                         d->live_scale : 1u;
        uint32_t out_w = MAX(1u, w / scale);
        uint32_t out_h = MAX(1u, h / scale);
        s = qemu_console_surface(d->con);
        bool resized = (!s || surface_width(s) != (int)out_w ||
                        surface_height(s) != (int)out_h);
        int64_t now_rt = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        bool forced = d->force_scanout;
        d->force_scanout = false;
        /*
         * Under interactive displays (-display sdl), gfx_update is invoked at
         * 30-60 Hz on the main loop.  Throttle periodic CPU scanout so the
         * main thread does not starve the BQL or contend with the GPU worker
         * thread.  In live mode (PROSPERO_DCN_LIVE=1) completed frames are
         * already flushed to guest RAM on RELEASE_MEM/flip, so periodic SDL
         * refreshes also skip the synchronous CP flush.
         */
        if (!forced && !resized && d->last_scanout_rt_ms != 0) {
            int64_t min_ms = 0;
            if (d->live_mode) {
                if (swm != 0 && w >= 1920) {
                    min_ms = (scale >= 2)
                             ? (moved ? 0 : 150)
                             : (moved ? 125 : 250);
                } else {
                    min_ms = moved ? 100 : 250;
                }
            } else if (swm != 0 && w >= 1920) {
                min_ms = 250;
            }
            if (min_ms > 0 && (now_rt - d->last_scanout_rt_ms) < min_ms) {
                return;
            }
        }
        bool below_gpu_ok[N_MPCC] = { false };

        if (d->live_mode && !forced && !resized &&
            !dcn_below_ready(d, below, n_below, out_w, out_h, below_gpu_ok)) {
            /* keep the last picture; the GPU thread stores or blits it */
            timer_mod(d->show_retry, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 3);
            return;
        }
        if (d->probe_below && !n_below) {
            qemu_log("prospero-dcn-probe: top=HUBP%d addr=0x%" PRIx64
                     " mpcc=%d ctl=0x%x below=0 ms=%" PRId64 "\n",
                     hubp, addr, mpcc, control, g_get_monotonic_time() / 1000);
        }
        if (d->live_mode && !forced && !resized && swm != 0 && !x0 && !y0 &&
            d->engine && d->engine->cp) {
            ProsperoScanoutReq req = {
                .pa = bus, .w = w, .h = h, .pitch = pitch, .sw_mode = swm,
                .fmt = fmt, .swap_rb = swap_rb,
                .out_w = out_w, .out_h = out_h,
            };
            int st = -1;

            if (w == out_w * scale && h == out_h * scale &&
                (!vmid || dcn_vm_translate(d, vmid, addr, &req.pa))) {
                /*
                 * Several ms, on the host GPU. Only this thread replaces the
                 * surface; the backend has a lock of its own.
                 */
                bql_unlock();
                st = prospero_gpu_cp_scanout_image(d->engine->cp, &req,
                                                   surface_data(s),
                                                   surface_stride(s));
                bql_lock();
            }
            if (st == 0) {
                /* the GPU thread is making the picture */
                timer_mod(d->show_retry,
                          qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 3);
                return;
            }
            if (st > 0) {
                d->last_scanout_rt_ms = now_rt;
                d->last_scanout_addr = addr;
                d->last_below_addr = below_addr;
                d->surface_is_black = false;
                if (n_below) {
                    dcn_blend_below(d, s, control, below, n_below, "host",
                                    below_gpu_ok);
                }
                dcn_fps_overlay(d, s);
                dpy_gfx_update_full(d->con);
                return;
            }
        }
        if (d->live_mode && !forced && !resized) {
            uint64_t span = (uint64_t)pitch * (y0 + h) * cpp;

            if (swm) {
                uint32_t tw, th, tb;

                prospero_surf_tile_dims(cpp, swm, &tw, &th, &tb);
                span = (uint64_t)DIV_ROUND_UP(y0 + h, th) *
                       DIV_ROUND_UP(pitch, tw) * tb;
            }
            if (!dcn_surface_ready(d, vmid, addr, span)) {
                return;         /* the GPU thread stores it; next refresh */
            }
        }
        d->last_scanout_rt_ms = now_rt;
        d->last_scanout_addr = addr;
        d->last_below_addr = below_addr;
        d->surface_is_black = false;
        if (resized) {
            s = qemu_create_displaysurface(out_w, out_h);
            dpy_gfx_replace_surface(d->con, s);
        }
        if (d->engine && d->engine->cp && (!d->live_mode || forced || resized)) {
            /* Backends must make completed writes visible to guest RAM.
             * Only the latched display descriptor selects scanout pixels. */
            if (!prospero_gpu_cp_flush(d->engine->cp)) {
                dcn_note(d, 0x700 | hubp, "HUBP%d write-back failed", hubp);
                return;
            }
        }
        if (n_below && swm != 0 && cpp == 4) {
            uint32_t tw, th, tb;

            uint64_t nkeys;

            prospero_surf_tile_dims(cpp, swm, &tw, &th, &tb);
            nkeys = rx32 ? prospero_surf_rx32_key_bytes(pitch, y0 + h) :
                    (uint64_t)DIV_ROUND_UP(y0 + h, th) *
                    DIV_ROUND_UP(pitch, tw) * (tb >> 8);
            if (dcn_all_clear(d, vmid, key_base, nkeys)) {
                /* The menus are away: only the application shows. */
                memset(surface_data(s), 0, (size_t)surface_stride(s) * out_h);
                dcn_blend_below(d, s, control, below, n_below, "clear",
                                below_gpu_ok);
                dcn_fps_overlay(d, s);
                dpy_gfx_update_full(d->con);
                return;
            }
        }
        row = g_malloc((swm == 0 ? w : out_w) * cpp);
        uint32_t tw = 1, th = 1, tb = 1, tw_shift = 0, tw_mask = 0, th_mask = 0;
        uint32_t tiles_per_row = 1;
        if (swm != 0) {
            dcn_ensure_tile_tab(d, cpp, swm);
            tw = d->tile_tw;
            th = d->tile_th;
            tb = d->tile_tb;
            tw_shift = ctz32(tw);
            tw_mask = tw - 1u;
            th_mask = th - 1u;
            tiles_per_row = MAX(1u, (pitch + tw - 1u) / tw);
        }
        for (int i = 0; swm && i < DCN_PAGE_CACHE; i++) {
            d->pages[i].valid = false;
        }
        /*
         * perf-max: fetch every tile row the viewport touches in one bulk
         * read, then gather from host memory. On any read failure fall back
         * to the per-element path, which keeps the old error reporting.
         */
        const uint8_t *surf = NULL;
        uint64_t surf_first = 0;
        if (swm != 0) {
            uint32_t ty0 = y0 / th;
            uint32_t ty1 = (y0 + (out_h - 1u) * scale) / th;
            uint64_t surf_len = (uint64_t)(ty1 - ty0 + 1u) * tiles_per_row * tb;

            surf_first = (uint64_t)ty0 * tiles_per_row * tb;
            if (surf_len <= 256u * MiB) {
                if (d->scan_cap < surf_len) {
                    g_free(d->scan_buf);
                    d->scan_buf = g_try_malloc(surf_len);
                    d->scan_cap = d->scan_buf ? surf_len : 0;
                }
                if (d->scan_buf &&
                    dcn_read_bulk(d, vmid, addr + surf_first, d->scan_buf,
                                  surf_len) == 0) {
                    dcn_resolve_clears(d, hubp, fmt, vmid, key_base, pitch,
                                       rx32, d->scan_buf, surf_first, surf_len);
                    surf = d->scan_buf;
                }
            }
        }
        uint32_t raw_nz = 0, rgb_nz = 0, max_rgb = 0, first_raw = 0;
        for (uint32_t y = 0; y < out_h; y++) {
            uint32_t sy = y0 + y * scale;
            uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(s) +
                                         y * surface_stride(s));
            if (swm == 0) {
                uint64_t row_addr = addr + ((uint64_t)sy * pitch + x0) * cpp;
                int rrc = dcn_read_row(d, vmid, row_addr, row, w * cpp);
                if (rrc == -1) {
                    g_free(row);
                    dcn_note(d, 0x600 | hubp, "HUBP%d non-RAM/unmapped scanout DMA", hubp);
                    dcn_black(d, out_w, out_h);
                    return;
                }
                if (rrc != 0) {
                    g_free(row);
                    dcn_note(d, 0x500 | hubp, "HUBP%d DMA read failed", hubp);
                    dcn_black(d, out_w, out_h);
                    return;
                }
            } else {
                uint64_t ty_base = (uint64_t)(sy / th) * tiles_per_row;
                const uint32_t *trow = d->tile_tab + (sy & th_mask) * tw;
                if (surf) {
                    const uint8_t *tbase = surf + ty_base * tb - surf_first;

                    for (uint32_t x = 0; x < out_w; x++) {
                        uint32_t sx = x0 + x * scale;

                        memcpy(row + x * cpp,
                               tbase + (uint64_t)(sx >> tw_shift) * tb +
                               trow[sx & tw_mask], cpp);
                    }
                }
                for (uint32_t x = 0; !surf && x < out_w; x++) {
                    uint32_t sx = x0 + x * scale;
                    uint64_t pix_off = (ty_base + (sx >> tw_shift)) * tb +
                                       trow[sx & tw_mask];
                    int rrc = dcn_read_element(d, vmid, addr + pix_off,
                                               row + x * cpp, cpp);
                    if (rrc != 0) {
                        g_free(row);
                        dcn_note(d, (rrc == -1 ? 0x600 : 0x500) | hubp,
                                 "HUBP%d tiled scanout DMA failed", hubp);
                        dcn_black(d, out_w, out_h);
                        return;
                    }
                }
            }
            for (uint32_t x = 0; x < out_w; x++) {
                const uint8_t *px = row + (swm == 0 ? x * scale : x) * cpp;
                uint32_t p = cpp == 2 ? lduw_le_p(px) : ldl_le_p(px);
                uint32_t r, g, b;

                if (p) {
                    if (!raw_nz) {
                        first_raw = p;
                    }
                    raw_nz++;
                }
                if (fmt == 8) {
                    b = p & 0xff; g = (p >> 8) & 0xff; r = (p >> 16) & 0xff;
                } else if (fmt == 9) {
                    b = (p >> 8) & 0xff; g = (p >> 16) & 0xff; r = p >> 24;
                } else if (fmt == 26) {
                    /* UNORM16 -> the modeled 8-bit panel. Dithering and
                     * colour-management stages are not modeled. */
                    b = lduw_le_p(px) >> 8;
                    g = lduw_le_p(px + 2) >> 8;
                    r = lduw_le_p(px + 4) >> 8;
                } else if (fmt == 10) {
                    b = (p >> 2) & 0xff; g = (p >> 12) & 0xff; r = (p >> 22) & 0xff;
                } else {
                    b = p & 31;
                    g = (p >> 5) & (fmt == 3 ? 63 : 31);
                    r = (p >> (fmt == 3 ? 11 : 10)) & 31;
                    b = (b << 3) | (b >> 2);
                    r = (r << 3) | (r >> 2);
                    g = fmt == 3 ? (g << 2) | (g >> 4) : (g << 3) | (g >> 2);
                }
                if (swap_rb) {
                    uint32_t t = r; r = b; b = t;
                }
                if (r || g || b) {
                    rgb_nz++;
                    uint32_t m = MAX(r, MAX(g, b));
                    if (m > max_rgb) {
                        max_rgb = m;
                    }
                }
                dst[x] = r << 16 | g << 8 | b;
                if (n_below) {
                    dst[x] |= fmt == 8 ? p & 0xff000000u : 0xff000000u;
                }
            }
        }
        qemu_log_mask(LOG_UNIMP,
            "prospero-dcn-px: HUBP%d addr=0x%" PRIx64 " %ux%u fmt=%u sw=%u "
            "raw_nz=%u rgb_nz=%u max_rgb=%u first_raw=0x%08x\n",
            hubp, addr, w, h, fmt, swm, raw_nz, rgb_nz, max_rgb, first_raw);
        g_free(row);
        if (n_below) {
            dcn_blend_below(d, s, control, below, n_below, "ram", below_gpu_ok);
        }
        dcn_fps_overlay(d, s);
        dpy_gfx_update_full(d->con);
    }
}

static void dcn_gfx_invalidate(void *opaque)
{
    ProsperoDcn *d = opaque;
    d->force_scanout = true;
}

static const GraphicHwOps dcn_gfx_ops = {
    .invalidate = dcn_gfx_invalidate,
    .gfx_update = dcn_gfx_update,
};

const char *prospero_dcn_state(ProsperoDcn *d)
{
    return d->state[0] ? d->state : "not yet sampled";
}

static void dcn_show(void *opaque)
{
    ProsperoDcn *d = opaque;

    if (d->con) {
        graphic_hw_update(d->con);
    }
}

ProsperoDcn *prospero_dcn_create(PCIDevice *gpu, uint32_t *regs,
                                 int64_t *otg_start_ns, int64_t *flip_due,
                                 uint64_t *flip_addr, QEMUTimer **irq_timers,
                                 ProsperoGpuEngine *engine)
{
    ProsperoDcn *d = g_new0(ProsperoDcn, 1);
    AioContext *ctx;

    d->gpu = gpu;
    d->regs = regs;
    d->otg_start_ns = otg_start_ns;
    d->flip_due = flip_due;
    d->flip_addr = flip_addr;
    d->irq_timers = irq_timers;
    d->engine = engine;
    d->pages = g_new0(DcnPage, DCN_PAGE_CACHE);
    {
        const char *live_env = getenv("PROSPERO_DCN_LIVE");
        const char *scale_env = getenv("PROSPERO_DCN_SCALE");
        d->live_mode = live_env && *live_env != '\0' &&
                       strcmp(live_env, "0") != 0;
        {
            const char *fps_env = getenv("PROSPERO_DCN_FPS");

            d->fps_enabled = (fps_env && *fps_env != '\0') ?
                             strcmp(fps_env, "0") != 0 : d->live_mode;
        }
        d->one_plane = g_strcmp0(getenv("PROSPERO_DCN_PLANES"), "0") == 0;
        d->probe_below = g_strcmp0(getenv("PROSPERO_DCN_PROBE"), "1") == 0;
        d->live_scale = 1;
        if (scale_env && *scale_env) {
            long sc = strtol(scale_env, NULL, 10);
            if (sc >= 1 && sc <= 4) {
                d->live_scale = (uint32_t)sc;
            }
        }
        if (d->live_mode || d->live_scale > 1) {
            qemu_log("prospero-dcn: live_mode=%u live_scale=%u\n",
                     (unsigned)d->live_mode, d->live_scale);
        }
    }
    memset(d->irq_due, 0xff, sizeof(d->irq_due));
    ctx = dcn_timer_context();
    for (int i = 0; i < N_OTG; i++) {
        d->irq[i] = (DcnIrq) { d, i };
        if (ctx) {
            d->irq[i].bh = aio_bh_new(ctx, dcn_irq_tick_thread, &d->irq[i]);
        }
        d->irq_timers[i] = ctx ?
            aio_timer_new(ctx, QEMU_CLOCK_VIRTUAL, SCALE_NS,
                          dcn_timer_thread, &d->irq[i]) :
            timer_new_ns(QEMU_CLOCK_VIRTUAL, dcn_irq_tick, &d->irq[i]);
    }
    for (int h = 0; h < N_HUBP; h++) {
        d->flip[h] = (DcnIrq) { d, h };
        if (ctx) {
            d->flip[h].bh = aio_bh_new(ctx, dcn_flip_tick_thread, &d->flip[h]);
        }
        d->flip_timers[h] = ctx ?
            aio_timer_new(ctx, QEMU_CLOCK_VIRTUAL, SCALE_NS,
                          dcn_timer_thread, &d->flip[h]) :
            timer_new_ns(QEMU_CLOCK_VIRTUAL, dcn_flip_tick, &d->flip[h]);
    }
    d->show_thread = qemu_get_thread_id();
    d->show_bh = qemu_bh_new(dcn_show, d);
    d->show_retry = timer_new_ms(QEMU_CLOCK_REALTIME, dcn_show, d);
    d->con = graphic_console_init(DEVICE(gpu), 0, &dcn_gfx_ops, d);
    dcn_black(d, 1920, 1080);
    return d;
}

void prospero_dcn_reset(ProsperoDcn *d)
{
    for (int h = 0; h < N_HUBP; h++) {
        dcn_cancel_flip_timer(d, h);
        d->flip_addr[h] = 0;
        d->flip_vmid[h] = 0;
        d->inuse_vmid[h] = 0;
        d->flip_keys[h] = d->inuse_keys[h] = 0;
    }
    memset(d->otg_start_ns, 0, N_OTG * sizeof(*d->otg_start_ns));
    memset(d->irq_due, 0xff, sizeof(d->irq_due));
    for (int i = 0; i < N_OTG; i++) {
        timer_del(d->irq_timers[i]);
    }
    d->state[0] = 0;
    d->last_key = 0;
    dcn_black(d, 1920, 1080);
}

const VMStateDescription vmstate_prospero_dcn_flip_vmids = {
    .name = "prospero-gpu/dcn-flip-vmids",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(flip_vmid, ProsperoDcn, N_HUBP),
        VMSTATE_UINT8_ARRAY(inuse_vmid, ProsperoDcn, N_HUBP),
        VMSTATE_END_OF_LIST()
    },
};

int prospero_dcn_restore(ProsperoDcn *d, bool has_flip_vmids)
{
    for (int h = 0; h < N_HUBP; h++) {
        if (!has_flip_vmids) {
            /* Older streams used the same live register for both. */
            d->inuse_vmid[h] = d->flip_vmid[h] = R(HUBP_VMID(h)) & 0xfu;
        }
        if (d->inuse_vmid[h] > 0xfu || d->flip_vmid[h] > 0xfu) {
            return -EINVAL;
        }
    }

    for (int i = 0; i < N_OTG; i++) {
        int64_t due = timer_expire_time_ns(d->irq_timers[i]);

        for (int n = 0; n < DCN_IRQ_CHANNELS; n++) {
            int64_t phase = due < 0 ? -1 : dcn_irq_phase(d, i, n);

            d->irq_phase[i][n] = phase;
            d->irq_due[i][n] = phase < 0 ? -1 :
                               dcn_next_edge(d, i, phase, due - 1);
        }
        d->irq_start[i] = d->otg_start_ns[i];
    }
    for (int h = 0; h < N_HUBP; h++) {
        timer_del(d->flip_timers[h]);
        if (d->flip_due[h] >= 0) {
            if (dcn_flip_locked(d, h, dcn_hubp_otg(d, h))) {
                d->flip_due[h] = -1;
            } else {
                timer_mod(d->flip_timers[h], d->flip_due[h]);
            }
        }
    }
    return 0;
}
