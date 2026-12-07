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
 *  - Explicit ODM input and OTG clock enables expose their read-only ON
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
 *    SURFACE_UPDATE_LOCK defers submission until unlock. Scanout uses
 *    EARLIEST_INUSE, never the unlatched requested address.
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
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/pci/pci_device.h"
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
/* ODMn: stride 0x40 */
#define OPTC_DATA_SRC(i)    (0x13e2c + (i) * 0x40)
#define OPTC_INPUT_CLOCK(i) (0x13e3c + (i) * 0x40)
/* DPGn: stride 0x168 */
#define DPG_CONTROL(i)      (0x13450 + (i) * 0x168)
/* MPCCn: stride 0x6c */
#define MPCC_TOP_SEL(i)     (0x11cc4 + (i) * 0x6c)
#define MPCC_OPP_ID(i)      (0x11ccc + (i) * 0x6c)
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
    QEMUTimer **irq_timers;        /* migrated by gpu.c */
    uint8_t irq_channels[4];       /* derived from deadline and registers */
    DcnIrq irq[4];
    DcnIrq flip[4];
    QEMUTimer *flip_timers[4];   /* derived from migrated flip_due[] */
    ProsperoGpuEngine *engine;
    char state[256];
    uint32_t last_key;
    DcnPage *pages;                /* DCN_PAGE_CACHE entries, per frame */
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
    uint32_t vt, start, end;
    uint32_t line = R(OTG_INT_POS(i, n)) & 0x7fff;
    if (!(R(OTG_CONTROL(i)) & 1) || !(R(OTG_INT_CTL(i, n)) & BIT(8))) {
        return -1;
    }
    dcn_otg_timing(d, i, &vt, &start, &end);
    if (line >= vt) {
        return -1;
    }
    return ((int64_t)line * DCN_FRAME_NS + vt - 1) / vt;
}

static void dcn_irq_schedule(ProsperoDcn *d, int i)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), earliest = INT64_MAX;

    timer_del(d->irq_timers[i]);
    d->irq_channels[i] = 0;
    for (int n = 0; n < 3; n++) {
        int64_t phase = dcn_irq_phase(d, i, n), due;
        if (phase < 0) {
            continue;
        }
        due = d->otg_start_ns[i] +
              ((now - d->otg_start_ns[i]) / DCN_FRAME_NS) * DCN_FRAME_NS + phase;
        if (due <= now) {
            due += DCN_FRAME_NS;
        }
        if (due < earliest) {
            earliest = due;
            d->irq_channels[i] = BIT(n);
        } else if (due == earliest) {
            d->irq_channels[i] |= BIT(n);
        }
    }
    if (earliest != INT64_MAX) {
        timer_mod(d->irq_timers[i], earliest);
    }
}

static void dcn_irq_tick(void *opaque)
{
    DcnIrq *irq = opaque;
    ProsperoDcn *d = irq->d;
    int i = irq->otg;

    for (int n = 0; n < 3; n++) {
        if ((d->irq_channels[i] & BIT(n)) &&
            (R(OTG_CONTROL(i)) & 1) && (R(OTG_INT_CTL(i, n)) & BIT(8))) {
            /* DCN1/2 source 0x1e..0x21, contexts 6/7/8. Native 7.00
             * programs INT1/2 at 14094/1409c; INT0 can remain disabled.
             * Status is sticky even if the IH DMA transport rejects it. */
            if (!(R(OTG_INT_CTL(i, n)) & BIT(16))) {
                R(OTG_INT_CTL(i, n)) |= BIT(16);
                bool queued = prospero_gpu_ih_push(d->engine, 4, 0x1e + i, 6 + n);
                qemu_log_mask(LOG_UNIMP,
                              "prospero-dcn: OTG%d vertical INT%d IH source 0x%x "
                              "context %u %s\n", i, n, 0x1e + i, 6 + n,
                              queued ? "queued" : "rejected");
            }
        }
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

static void dcn_latch(ProsperoDcn *d, int h)
{
    R(HUBP_INUSE(h)) = d->flip_addr[h];
    R(HUBP_INUSE_HI(h)) = d->flip_addr[h] >> 32;
    R(HUBP_FLIP_CTL(h)) &= ~BIT(8);
    d->flip_due[h] = -1;
    timer_del(d->flip_timers[h]);
    R(HUBP_FLIP_INT(h)) |= BIT(16);
    qemu_log_mask(LOG_UNIMP, "prospero-dcn: HUBP%d latched address 0x%" PRIx64
                  " vmid %u, routed OTG %d\n", h, d->flip_addr[h],
                  R(HUBP_VMID(h)) & 0xfu, dcn_hubp_otg(d, h));
    dcn_flip_irq(d, h);
}

static void dcn_sync(ProsperoDcn *d)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (int h = 0; h < N_HUBP; h++) {
        if (d->flip_due[h] >= 0 && now >= d->flip_due[h]) {
            dcn_latch(d, h);
        }
    }
}

static void dcn_flip_tick(void *opaque)
{
    DcnIrq *flip = opaque;
    dcn_sync(flip->d);
}

static void dcn_submit(ProsperoDcn *d, int h)
{
    uint32_t vt, start, end;
    int i = dcn_hubp_otg(d, h);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), phase;

    d->flip_addr[h] = (uint64_t)(R(HUBP_PRI_ADDR_HI(h)) & 0xffff) << 32 |
                     (R(HUBP_PRI_ADDR(h)) & 0xffffff00u);
    R(HUBP_FLIP_CTL(h)) |= BIT(8);
    d->flip_due[h] = -1;
    timer_del(d->flip_timers[h]);
    if (R(HUBP_FLIP_CTL(h)) & BIT(0)) {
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
            /* A stopped timing generator cannot complete a pending flip. */
            if (!(v & 1)) {
                for (int h = 0; h < N_HUBP; h++) {
                    if (dcn_routes(d, h, i)) {
                        d->flip_due[h] = -1;
                        timer_del(d->flip_timers[h]);
                    }
                }
            }
        }
        if (off == OTG_CONTROL(i) || off == OTG_V_TOTAL(i)) {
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
            /* Pending is hardware-owned. Unlock submits the staged pair. */
            R(off) = (v & ~BIT(8)) | (old & BIT(8));
            if ((old & BIT(0)) && !(v & BIT(0)) && (old & BIT(8))) {
                dcn_submit(d, i);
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

    if (!s || surface_width(s) != w || surface_height(s) != h) {
        s = qemu_create_displaysurface(w, h);
        dpy_gfx_replace_surface(d->con, s);
    }
    memset(surface_data(s), 0, surface_stride(s) * h);
    dpy_gfx_update_full(d->con);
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

static void dcn_gfx_update(void *opaque)
{
    ProsperoDcn *d = opaque;
    int otg = -1, opp, hubp = -1;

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
        uint8_t *row;
        uint32_t vmid = R(HUBP_VMID(hubp)) & 0xfu;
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
                 "%ux%u fmt %u pitch %u sw %u at 0x%" PRIx64 " (bus 0x%"
                 HWADDR_PRIx ")", otg, opp, hubp, w, h, fmt, pitch, swm, addr,
                 bus);
        s = qemu_console_surface(d->con);
        if (!s || surface_width(s) != (int)w || surface_height(s) != (int)h) {
            s = qemu_create_displaysurface(w, h);
            dpy_gfx_replace_surface(d->con, s);
        }
        if (d->engine && d->engine->cp) {
            /* Backends must make completed writes visible to guest RAM.
             * Only the latched display descriptor selects scanout pixels. */
            prospero_gpu_cp_flush(d->engine->cp);
        }
        row = g_malloc(w * cpp);
        for (int i = 0; swm && i < DCN_PAGE_CACHE; i++) {
            d->pages[i].valid = false;
        }
        for (uint32_t y = 0; y < h; y++) {
            uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(s) +
                                         y * surface_stride(s));
            if (swm == 0) {
                uint64_t row_addr = addr + ((uint64_t)(y0 + y) * pitch + x0) * cpp;
                int rrc = dcn_read_row(d, vmid, row_addr, row, w * cpp);
                if (rrc == -1) {
                    g_free(row);
                    dcn_note(d, 0x600 | hubp, "HUBP%d non-RAM/unmapped scanout DMA", hubp);
                    dcn_black(d, w, h);
                    return;
                }
                if (rrc != 0) {
                    g_free(row);
                    dcn_note(d, 0x500 | hubp, "HUBP%d DMA read failed", hubp);
                    dcn_black(d, w, h);
                    return;
                }
            } else {
                for (uint32_t x = 0; x < w; x++) {
                    uint64_t pix_off = prospero_surf_pixel_offset(
                        x0 + x, y0 + y, pitch, cpp, swm);
                    int rrc = dcn_read_element(d, vmid, addr + pix_off,
                                               row + x * cpp, cpp);
                    if (rrc != 0) {
                        g_free(row);
                        dcn_note(d, (rrc == -1 ? 0x600 : 0x500) | hubp,
                                 "HUBP%d tiled scanout DMA failed", hubp);
                        dcn_black(d, w, h);
                        return;
                    }
                }
            }
            for (uint32_t x = 0; x < w; x++) {
                uint32_t p = cpp == 2 ? lduw_le_p(row + x * 2) :
                                        ldl_le_p(row + x * cpp);
                uint32_t r, g, b;

                if (fmt == 8) {
                    b = p & 0xff; g = (p >> 8) & 0xff; r = (p >> 16) & 0xff;
                } else if (fmt == 9) {
                    b = (p >> 8) & 0xff; g = (p >> 16) & 0xff; r = p >> 24;
                } else if (fmt == 26) {
                    /* UNORM16 -> the modeled 8-bit panel. Dithering and
                     * colour-management stages are not modeled. */
                    b = lduw_le_p(row + x * 8) >> 8;
                    g = lduw_le_p(row + x * 8 + 2) >> 8;
                    r = lduw_le_p(row + x * 8 + 4) >> 8;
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
                dst[x] = r << 16 | g << 8 | b;
            }
        }
        g_free(row);
        dpy_gfx_update_full(d->con);
    }
}

static const GraphicHwOps dcn_gfx_ops = {
    .gfx_update = dcn_gfx_update,
};

const char *prospero_dcn_state(ProsperoDcn *d)
{
    return d->state[0] ? d->state : "not yet sampled";
}

ProsperoDcn *prospero_dcn_create(PCIDevice *gpu, uint32_t *regs,
                                 int64_t *otg_start_ns, int64_t *flip_due,
                                 uint64_t *flip_addr, QEMUTimer **irq_timers,
                                 ProsperoGpuEngine *engine)
{
    ProsperoDcn *d = g_new0(ProsperoDcn, 1);

    d->gpu = gpu;
    d->regs = regs;
    d->otg_start_ns = otg_start_ns;
    d->flip_due = flip_due;
    d->flip_addr = flip_addr;
    d->irq_timers = irq_timers;
    d->engine = engine;
    d->pages = g_new0(DcnPage, DCN_PAGE_CACHE);
    for (int i = 0; i < N_OTG; i++) {
        d->irq[i] = (DcnIrq) { d, i };
        d->irq_timers[i] = timer_new_ns(QEMU_CLOCK_VIRTUAL, dcn_irq_tick,
                                       &d->irq[i]);
    }
    for (int h = 0; h < N_HUBP; h++) {
        d->flip[h] = (DcnIrq) { d, h };
        d->flip_timers[h] = timer_new_ns(QEMU_CLOCK_VIRTUAL, dcn_flip_tick,
                                        &d->flip[h]);
    }
    d->con = graphic_console_init(DEVICE(gpu), 0, &dcn_gfx_ops, d);
    dcn_black(d, 1920, 1080);
    return d;
}

void prospero_dcn_reset(ProsperoDcn *d)
{
    for (int h = 0; h < N_HUBP; h++) {
        timer_del(d->flip_timers[h]);
        d->flip_due[h] = -1;
        d->flip_addr[h] = 0;
    }
    memset(d->otg_start_ns, 0, N_OTG * sizeof(*d->otg_start_ns));
    memset(d->irq_channels, 0, sizeof(d->irq_channels));
    for (int i = 0; i < N_OTG; i++) {
        timer_del(d->irq_timers[i]);
    }
    d->state[0] = 0;
    d->last_key = 0;
    dcn_black(d, 1920, 1080);
}

/* No migration format change: timers are derived from the existing v4
 * flip deadlines and register state, including sticky interrupt status. */
void prospero_dcn_restore(ProsperoDcn *d)
{
    for (int i = 0; i < N_OTG; i++) {
        int64_t due = timer_expire_time_ns(d->irq_timers[i]);
        d->irq_channels[i] = 0;
        if (due < 0) {
            continue;
        }
        for (int n = 0; n < 3; n++) {
            int64_t phase = dcn_irq_phase(d, i, n);
            if (phase >= 0 && due >= d->otg_start_ns[i] + phase &&
                (due - d->otg_start_ns[i] - phase) % DCN_FRAME_NS == 0) {
                d->irq_channels[i] |= BIT(n);
            }
        }
    }
    for (int h = 0; h < N_HUBP; h++) {
        timer_del(d->flip_timers[h]);
        if (d->flip_due[h] >= 0) {
            timer_mod(d->flip_timers[h], d->flip_due[h]);
        }
    }
}
