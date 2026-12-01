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
 *  - An enabled OTG counts frames and lines from the virtual clock
 *    (OTG_STATUS_FRAME_COUNT, OTG_STATUS_POSITION, OTG_STATUS V_BLANK /
 *    V_ACTIVE_DISP).  The pixel clock (DCCG/PLL) is not modelled; frame
 *    rate is a fixed 60 Hz.  APPROXIMATION.
 *  - Surface flips: a write of DCSURF_PRIMARY_SURFACE_ADDRESS(_HIGH)
 *    latches at once (immediate flip): DCSURF_SURFACE_EARLIEST_INUSE(_HIGH)
 *    takes the new address and SURFACE_FLIP_PENDING reads 0.  Real
 *    hardware latches at VUPDATE unless an immediate flip is requested.
 *  - Scanout to a QEMU graphic console: for the first OTG with
 *    OTG_MASTER_EN and blanking off, ODM segment 0 selects the OPP; if
 *    that OPP's DPG is enabled the pattern is reported but not rendered;
 *    otherwise the MPCC feeding the OPP selects a DPP/HUBP, whose primary
 *    surface (linear, SURFACE_PIXEL_FORMAT 8 = 8:8:8:8 with the HUBPRET
 *    crossbar, or 10 = 2:10:10:10) is read through the GPU's DMA address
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

#define N_OTG   4
#define N_HUBP  4
#define N_MPCC  5
#define N_OPP   4

/* OTGn: stride 0x200 */
#define OTG_H_BLANK_SE(i)   (0x13fac + (i) * 0x200)
#define OTG_V_TOTAL(i)      (0x13fbc + (i) * 0x200)
#define OTG_V_BLANK_SE(i)   (0x13fd8 + (i) * 0x200)
#define OTG_CONTROL(i)      (0x14004 + (i) * 0x200)
#define OTG_BLANK_CTL(i)    (0x14008 + (i) * 0x200)
#define OTG_STATUS(i)       (0x14024 + (i) * 0x200)
#define OTG_STATUS_POS(i)   (0x14028 + (i) * 0x200)
#define OTG_FRAME_COUNT(i)  (0x14030 + (i) * 0x200)
/* ODMn: stride 0x40 */
#define OPTC_DATA_SRC(i)    (0x13e2c + (i) * 0x40)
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
#define HUBP_PRI_ADDR_HI(i) (0xeb2c + (i) * 0x370)
#define HUBP_FLIP_CTL(i)    (0xeb6c + (i) * 0x370)
#define HUBP_INUSE(i)       (0xeb94 + (i) * 0x370)
#define HUBP_INUSE_HI(i)    (0xeb98 + (i) * 0x370)
#define HUBPRET_CONTROL(i)  (0xecb0 + (i) * 0x370)
#define DCN_VM_FB_BASE      0xe54c
#define DCN_VM_FB_TOP       0xe550
#define DCN_VM_FB_OFFSET    0xe554

#define DCN_FRAME_NS        (NANOSECONDS_PER_SECOND / 60)

struct ProsperoDcn {
    PCIDevice *gpu;
    uint32_t *regs;
    QemuConsole *con;
    int64_t *otg_start_ns;          /* N_OTG entries, migrated by gpu.c */
    char state[256];
    uint32_t last_key;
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

uint32_t prospero_dcn_read(ProsperoDcn *d, uint32_t off, uint32_t v)
{
    for (int i = 0; i < N_OTG; i++) {
        bool en = R(OTG_CONTROL(i)) & 1;
        uint32_t frame, line, vtotal, vbs, vbe;

        if (off == OTG_CONTROL(i)) {
            return (v & ~(1u << 16)) | (en ? 1u << 16 : 0);
        }
        if (off == OTG_BLANK_CTL(i)) {
            return (v & ~1u) | ((v >> 8) & 1);
        }
        if (!en) {
            continue;
        }
        if (off == OTG_FRAME_COUNT(i)) {
            dcn_otg_line(d, i, &frame);
            return frame & 0xffffff;
        }
        if (off == OTG_STATUS_POS(i)) {
            return dcn_otg_line(d, i, &frame) & 0x7fff;
        }
        if (off == OTG_STATUS(i)) {
            line = dcn_otg_line(d, i, &frame);
            dcn_otg_timing(d, i, &vtotal, &vbs, &vbe);
            return (line >= vbs || line < vbe) ? 1 : 2;  /* V_BLANK : V_ACTIVE_DISP */
        }
    }
    for (int i = 0; i < N_HUBP; i++) {
        if (off == HUBP_FLIP_CTL(i)) {
            return v & ~(1u << 8);  /* SURFACE_FLIP_PENDING: flips latch at once */
        }
    }
    return v;
}

void prospero_dcn_write(ProsperoDcn *d, uint32_t off, uint32_t v,
                        uint32_t old)
{
    for (int i = 0; i < N_OTG; i++) {
        if (off == OTG_CONTROL(i) && ((v ^ old) & 1)) {
            d->otg_start_ns[i] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            qemu_log_mask(LOG_UNIMP, "prospero-dcn: OTG%d master %s\n", i,
                          (v & 1) ? "enabled" : "disabled");
        }
    }
    for (int i = 0; i < N_HUBP; i++) {
        if (off == HUBP_PRI_ADDR(i)) {
            R(HUBP_INUSE(i)) = v;
        } else if (off == HUBP_PRI_ADDR_HI(i)) {
            R(HUBP_INUSE_HI(i)) = v;
        }
    }
}

static hwaddr dcn_bus_address(ProsperoDcn *d, uint64_t a)
{
    uint64_t base = (uint64_t)(R(DCN_VM_FB_BASE) & 0xffffff) << 24;
    uint64_t top = (uint64_t)(R(DCN_VM_FB_TOP) & 0xffffff) << 24;
    uint64_t ofs = (uint64_t)(R(DCN_VM_FB_OFFSET) & 0xffffff) << 24;

    if (top > base && a >= base && a <= top + 0xffffff) {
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

static void dcn_gfx_update(void *opaque)
{
    ProsperoDcn *d = opaque;
    int otg = -1, opp, hubp = -1;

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
        uint32_t swm = R(HUBP_TILING(hubp)) & 0x1f;
        /* PRI_VIEWPORT_WIDTH/HEIGHT hold the size (dcn10 hubp1_program_size) */
        uint32_t w = (R(HUBP_VP_DIM(hubp)) & 0x3fff);
        uint32_t h = (R(HUBP_VP_DIM(hubp)) >> 16) & 0x3fff;
        uint32_t x0 = R(HUBP_VP_START(hubp)) & 0x3fff;
        uint32_t y0 = (R(HUBP_VP_START(hubp)) >> 16) & 0x3fff;
        uint32_t pitch = (R(HUBP_PITCH(hubp)) & 0x3fff) + 1;
        uint64_t addr = (uint64_t)(R(HUBP_PRI_ADDR_HI(hubp)) & 0xffff) << 32 |
                        R(HUBP_PRI_ADDR(hubp));
        /* HUBPRET_CONTROL.CROSSBAR_SRC_CR_R: 2 selects the ABGR order */
        bool swap_rb = ((R(HUBPRET_CONTROL(hubp)) >> 22) & 3) == 2;
        DisplaySurface *s;
        uint32_t *row;
        hwaddr bus = dcn_bus_address(d, addr);

        if (!w || !h || (fmt != 8 && fmt != 10) || swm) {
            dcn_note(d, 0x300 | hubp, "OTG%d <- HUBP%d format %u swizzle %u "
                     "%ux%u not rendered", otg, hubp, fmt, swm, w, h);
            dcn_black(d, 1920, 1080);
            return;
        }
        dcn_note(d, 0x400 | hubp << 4 | otg, "OTG%d <- OPP%d <- HUBP%d "
                 "%ux%u fmt %u pitch %u at 0x%" PRIx64 " (bus 0x%" HWADDR_PRIx
                 ")", otg, opp, hubp, w, h, fmt, pitch, addr, bus);
        s = qemu_console_surface(d->con);
        if (!s || surface_width(s) != (int)w || surface_height(s) != (int)h) {
            s = qemu_create_displaysurface(w, h);
            dpy_gfx_replace_surface(d->con, s);
        }
        row = g_new(uint32_t, w);
        for (uint32_t y = 0; y < h; y++) {
            uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(s) +
                                         y * surface_stride(s));
            pci_dma_read(d->gpu, bus + ((uint64_t)(y0 + y) * pitch + x0) * 4,
                         row, w * 4);
            for (uint32_t x = 0; x < w; x++) {
                uint32_t p = le32_to_cpu(row[x]), r, g, b;

                if (fmt == 8) {
                    b = p & 0xff; g = (p >> 8) & 0xff; r = (p >> 16) & 0xff;
                } else {
                    b = (p >> 2) & 0xff; g = (p >> 12) & 0xff; r = (p >> 22) & 0xff;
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
                                 int64_t *otg_start_ns)
{
    ProsperoDcn *d = g_new0(ProsperoDcn, 1);

    d->gpu = gpu;
    d->regs = regs;
    d->otg_start_ns = otg_start_ns;
    d->con = graphic_console_init(DEVICE(gpu), 0, &dcn_gfx_ops, d);
    dcn_black(d, 1920, 1080);
    return d;
}
