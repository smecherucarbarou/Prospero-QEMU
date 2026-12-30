/*
 * Salina ICC link to the EMC (Salina's management controller).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel, driver "icc": attach 80c01d40, send 80c007c0,
 * receive 80c017d0, recovery 80c00b30, Salina = child 0xc of 104d:9107):
 *   doorbell block D = Salina glue BAR2 + 0x108000
 *     D+0x04  host -> EMC: 1 message written, 2 reply consumed,
 *             0x80 recovery request
 *     D+0x14  EMC -> host status, write-1-to-clear: bit 0 EMC wrote a
 *             message, bit 1 EMC read the host message, bit 6 recovered
 *     D+0x24  interrupt enable (the host writes 3)
 *   shared window W = Salina glue BAR4 + 0 (the SPM driver's region)
 *     W+0x000..0x7ef host message   W+0x7f0 "sow" host wrote (host sets)
 *                                   W+0x7f4 "sor" EMC read / ready: the
 *                                   host sends only if sow == 0 and
 *                                   sor != 0 (80c008ac), and clears sor
 *                                   itself before writing a message
 *     W+0x800..0xfef EMC message    W+0xff0 "emw" EMC wrote
 *                                   W+0xff4 "emr" host read (host sets)
 *   message (field names from the kernel's "ICC DUMP"): +0 cpu (0x42),
 *   +1 svc_id, +2 u16 msg_type, +4 u16 xtn (3), +6 u16 trID, +8 u16 len
 *   (header 0x20 included, <= 0x7f0), +0xa u16 cs = sum of all other
 *   bytes, +0xc u16 result, reply data from +0xe (get_dram 80851d10 reads
 *   its u32 there).  The host sends msg_type m and waits for a reply
 *   with svc_id, msg_type m | 0x4000 and trID repeated (80c01c72); 0x8000
 *   marks EMC-initiated notifications.
 *   The interrupt is MSI vector 12 of the glue function (the kernel masks
 *   vectors per child: vector = child index, 805550c8).
 *
 * Front buttons (13.20 kernel "icc_button" 8ab3ccd0..8ab3cf20, dispatch
 * 8ad2fbd0, receive 8ab89670): service 8.  The host sends message 1 with
 * +0xc = button (0 power, 1 eject, 2 reset) and +0xd = enable; the EMC then
 * notifies with msg_type 0x8000 | state, state 0x11 power pressed, 0x10
 * power released, and u16 +0xc = how long, in 100 ms units.  The QEMU
 * powerdown request (HMP system_powerdown) holds the power button for
 * PROSPERO_POWER_HOLD_MS (default 7000) guest milliseconds.
 *
 * EXPERIMENTAL HLE: there is no EMC firmware.  Every query is answered
 * with a reply carrying the same header and a zeroed payload of the
 * query's length, i.e. "success, no data", unless a handler below knows
 * better; queries are logged (bounded) so that real answers can be added.
 * No security-relevant EMC service is emulated.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "system/runstate.h"
#include "hw/pci/pci_device.h"
#include "hw/i386/prospero.h"

#define EMC_D       0x108000
#define EMC_DB      (EMC_D + 0x04)
#define EMC_STS     (EMC_D + 0x14)
#define EMC_IEN     (EMC_D + 0x24)
#define EMC_SHADOW  (EMC_D + 0xf0)  /* model-private: status before W1C */
#define EMC_BUTTONS (EMC_D + 0xf4)  /* model-private: enabled buttons */
#define W_SOW       0x7f0
#define W_SOR       0x7f4
#define W_IN        0x800
#define W_EMW       0xff0
#define W_EMR       0xff4
#define MSG_MAX     0x7f0
#define EMC_VECTOR  12
#define EMC_LOG_MAX 128
#define EMC_SVC_BUTTON  8
#define EMC_SVC_HDMI    0x10
#define HDMI_EVT_PLUG   2
#define HDMI_EDID_LEN   256
#define BTN_POWER_DOWN  0x11
#define BTN_POWER_UP    0x10
#define POWER_HOLD_MS   7000

typedef struct SalinaEmc {
    PCIDevice *glue;
    uint8_t *bar2, *bar4;
    unsigned logged;
    Notifier powerdown;
    QEMUTimer *button_timer;
    unsigned hold_ms;
    /* Button notifications waiting for the message window. */
    struct { uint8_t state; uint16_t time; } note[4];
    unsigned nnotes;
    /* Opt-in HDMI EDID mode via PROSPERO_HDMI_RES (0 = disabled, 1080/1440). */
    unsigned hdmi_res;
    bool hdmi_edid_pending;
} SalinaEmc;

static SalinaEmc the_emc;

static uint16_t emc_cksum(const uint8_t *m, unsigned len)
{
    uint32_t sum = 0;

    for (unsigned i = 0; i < len; i++) {
        if (i != 0xa && i != 0xb) {
            sum += m[i];
        }
    }
    return sum;
}

/* The status lives in the (migrated) register store. */
#define ST(e)       ldl_le_p((e)->bar2 + EMC_SHADOW)
#define ST_SET(e, v) stl_le_p((e)->bar2 + EMC_SHADOW, (v))

static void emc_update_irq(SalinaEmc *e)
{
    stl_le_p(e->bar2 + EMC_STS, ST(e));
    if (ST(e) & ldl_le_p(e->bar2 + EMC_IEN) & 0x43) {
        prospero_regfn_msi(e->glue, EMC_VECTOR);
    }
}

/*
 * Build a valid 256-byte EDID (Base EDID 1.3 + CTA-861 rev 3) for the
 * requested opt-in PROSPERO_HDMI_RES target (1080 or 1440).
 */
static void emc_edid_cksum(uint8_t *blk)
{
    uint32_t sum = 0;

    for (unsigned i = 0; i < 127; i++) {
        sum += blk[i];
    }
    blk[127] = (uint8_t)(256u - (sum & 0xffu));
}

static void emc_build_edid(unsigned res, uint8_t *edid)
{
    /* 1920x1080@60Hz (CTA-861 VIC 16, 148.50 MHz) */
    static const uint8_t dtd_1080p[18] = {
        0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58,
        0x2c, 0x45, 0x00, 0x58, 0x51, 0x21, 0x00, 0x00, 0x1e,
    };
    /* 2560x1440@60Hz (CVT-RB, 241.50 MHz) */
    static const uint8_t dtd_1440p[18] = {
        0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30,
        0x20, 0x35, 0x00, 0x58, 0x51, 0x21, 0x00, 0x00, 0x1a,
    };
    /* 1280x720@60Hz (CTA-861 VIC 4, 74.25 MHz) */
    static const uint8_t dtd_720p[18] = {
        0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e,
        0x28, 0x55, 0x00, 0x58, 0x51, 0x21, 0x00, 0x00, 0x1e,
    };
    static const uint8_t header[8] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
    };
    static const uint8_t chroma[10] = {
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54,
    };
    static const uint8_t range_limits[18] = {
        0x00, 0x00, 0x00, 0xfd, 0x00, 0x30, 0x3e, 0x1e, 0x6e,
        0x1e, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
    };
    static const uint8_t monitor_name[18] = {
        0x00, 0x00, 0x00, 0xfc, 0x00, 'P', 'S', '5', ' ', 'E',
        'M', 'U', '\n', ' ', ' ', ' ', ' ', ' ',
    };
    /* CTA-861 data blocks: Video(VIC 16*,4,1), Audio(LPCM), Speaker, HDMI VSDB */
    static const uint8_t cta_blocks[] = {
        0x43, 0x90, 0x04, 0x01,                         /* Video Data Block */
        0x23, 0x09, 0x07, 0x07,                         /* Audio: LPCM 2ch */
        0x83, 0x01, 0x00, 0x00,                         /* Speaker: FL/FR */
        0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x3c, /* HDMI 1.4 VSDB 300MHz */
    };
    const uint8_t *dtd1 = (res == 1440) ? dtd_1440p : dtd_1080p;
    const uint8_t *dtd2 = (res == 1440) ? dtd_1080p : dtd_720p;
    uint8_t *b0 = edid;
    uint8_t *b1 = edid + 128;

    memset(edid, 0, HDMI_EDID_LEN);

    /* Block 0: VESA EDID 1.3 */
    memcpy(b0, header, sizeof(header));
    b0[0x08] = 0x4d; b0[0x09] = 0xd9;   /* Manufacturer "SNY" */
    b0[0x0a] = 0x01; b0[0x0b] = 0x00;   /* Product code */
    b0[0x0c] = 0x01;                    /* Serial */
    b0[0x10] = 0x01; b0[0x11] = 0x1e;   /* Week 1, Year 2020 */
    b0[0x12] = 0x01; b0[0x13] = 0x03;   /* EDID 1.3 */
    b0[0x14] = 0x80;                    /* Digital input */
    b0[0x15] = 0x3c; b0[0x16] = 0x22;   /* 60 cm x 34 cm (16:9) */
    b0[0x17] = 0x78;                    /* Gamma 2.2 */
    b0[0x18] = 0x0a;                    /* RGB 4:4:4, preferred DTD1 */
    memcpy(b0 + 0x19, chroma, sizeof(chroma));
    b0[0x23] = 0x20;                    /* 640x480@60 */
    for (unsigned i = 0x26; i < 0x36; i++) {
        b0[i] = 0x01;                   /* Unused standard timings */
    }
    memcpy(b0 + 0x36, dtd1, 18);
    memcpy(b0 + 0x48, dtd2, 18);
    memcpy(b0 + 0x5a, range_limits, 18);
    memcpy(b0 + 0x6c, monitor_name, 18);
    b0[0x7e] = 1;                       /* 1 extension block (CTA-861) */
    emc_edid_cksum(b0);

    /* Block 1: CTA-861 Extension rev 3 */
    b1[0] = 0x02;                       /* CTA-861 tag */
    b1[1] = 0x03;                       /* Revision 3 */
    b1[2] = 4 + sizeof(cta_blocks);     /* DTD offset */
    b1[3] = 0x71;                       /* Audio + YCbCr444/422 + 1 native DTD */
    memcpy(b1 + 4, cta_blocks, sizeof(cta_blocks));
    memcpy(b1 + 4 + sizeof(cta_blocks), dtd1, 18);
    emc_edid_cksum(b1);
}

/*
 * Known answers (reply data at +0xe).  Values are documented assumptions,
 * not read from an EMC.
 */
static void emc_fill(SalinaEmc *e, uint8_t svc, uint16_t msg,
                     const uint8_t *q, uint8_t *r)
{
    switch (svc << 16 | msg) {
    case 0x020009:
        /*
         * get_dram (fcram attach 80e33160): size of Titania's DRAM; the
         * driver accepts 512 MiB or 1 GiB.  512 MiB assumed.
         */
        stl_le_p(r + 0xe, 0x20000000);
        break;
    case 0x010000:
        if (e->hdmi_res && q[0xc] == 0x10) {
            /* EMC HDMI version check (13.20 kernel 0x960dc0/0x960de0). */
            r[0xe] = 1;
        }
        break;
    case 0x020006:
        if (e->hdmi_res) {
            /* EMC available for HDMI kernel module (13.20 kernel 0x960cc0). */
            stl_le_p(r + 0xe, 1);
        }
        break;
    case 0x020016:
        if (e->hdmi_res && q[0xc] == 0x10) {
            /*
             * Get HDMI Configuration (13.20 kernel 0x2bb690):
             * +0xe != 0 -> HDMI Output Enable, +0xf = 1 -> VERDE IC.
             */
            r[0xe] = 1;
            r[0xf] = 1;
        }
        break;
    }
}

/* Build the EMC's reply in W+0x800 for the host message in W+0. */
static void emc_answer(SalinaEmc *e)
{
    uint8_t *q = e->bar4, *r = e->bar4 + W_IN;
    unsigned len = lduw_le_p(q + 8);
    uint8_t major = q[1];
    uint16_t minor = lduw_le_p(q + 2), seq = lduw_le_p(q + 6);
    unsigned rlen;

    if (len < 0x20 || len > MSG_MAX || q[0] != 0x42) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-emc: malformed host message "
                      "(magic %02x len %u)\n", q[0], len);
        return;
    }
    if (e->logged < EMC_LOG_MAX) {
        e->logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-emc: query %02x-%04x seq %04x len "
                      "%u payload %02x %02x %02x %02x %02x %02x %02x %02x\n",
                      major, minor, seq, len, q[0x20], q[0x21], q[0x22],
                      q[0x23], q[0x24], q[0x25], q[0x26], q[0x27]);
    }
    if (major == EMC_SVC_BUTTON && minor == 1 && q[0xc] < 3) {
        uint32_t on = ldl_le_p(e->bar2 + EMC_BUTTONS);

        stl_le_p(e->bar2 + EMC_BUTTONS,
                 deposit32(on, q[0xc], 1, q[0xd] != 0));
    }
    if (e->hdmi_res && major == EMC_SVC_HDMI && minor == 0 && len >= 0x20 &&
        q[0xc] == 4 && lduw_le_p(q + 0xd) == 9 && q[0xf] == 1 &&
        q[0x10] == 5 && q[0x11] == 5 && q[0x12] == 4 && q[0x13] == 1 &&
        q[0x14] == 1) {
        /* sceControlHdmiEvent(enable=1): push synthetic EDID plug event. */
        e->hdmi_edid_pending = true;
        qemu_log_mask(LOG_UNIMP, "prospero-emc: HDMI %up EDID plug queued\n",
                      e->hdmi_res);
    }
    rlen = len;
    memset(r, 0, MSG_MAX);
    r[0] = 0x42;
    r[1] = major;
    stw_le_p(r + 2, minor | 0x4000);
    stw_le_p(r + 4, 3);
    stw_le_p(r + 6, seq);
    stw_le_p(r + 8, rlen);
    emc_fill(e, major, minor, q, r);
    stw_le_p(r + 0xa, emc_cksum(r, rlen));
    stw_le_p(e->bar4 + W_EMW, 1);
    ST_SET(e, ST(e) | 1);
}

/* The window holds one message: wait until the host has taken the last one. */
static bool emc_window_busy(SalinaEmc *e)
{
    return lduw_le_p(e->bar4 + W_EMW) != 0;
}

static void emc_send_note(SalinaEmc *e)
{
    uint8_t *r = e->bar4 + W_IN;

    if (emc_window_busy(e)) {
        return;
    }
    if (e->hdmi_edid_pending) {
        unsigned rlen = 0x10 + HDMI_EDID_LEN;

        e->hdmi_edid_pending = false;
        memset(r, 0, MSG_MAX);
        r[0] = 0x42;
        r[1] = EMC_SVC_HDMI;
        stw_le_p(r + 2, 0x8000);
        stw_le_p(r + 4, 3);
        stw_le_p(r + 8, rlen);
        r[0xd] = HDMI_EVT_PLUG;
        stw_le_p(r + 0xe, HDMI_EDID_LEN);
        emc_build_edid(e->hdmi_res, r + 0x10);
        stw_le_p(r + 0xa, emc_cksum(r, rlen));
        stw_le_p(e->bar4 + W_EMW, 1);
        ST_SET(e, ST(e) | 1);
        return;
    }
    if (!e->nnotes) {
        return;
    }
    memset(r, 0, MSG_MAX);
    r[0] = 0x42;
    r[1] = EMC_SVC_BUTTON;
    stw_le_p(r + 2, 0x8000 | e->note[0].state);
    stw_le_p(r + 4, 3);
    stw_le_p(r + 8, 0x20);
    stw_le_p(r + 0xc, e->note[0].time);
    stw_le_p(r + 0xa, emc_cksum(r, 0x20));
    stw_le_p(e->bar4 + W_EMW, 1);
    ST_SET(e, ST(e) | 1);
    e->nnotes--;
    memmove(&e->note[0], &e->note[1], e->nnotes * sizeof(e->note[0]));
}

static bool emc_button(SalinaEmc *e, uint8_t state, unsigned ms)
{
    if (!(ldl_le_p(e->bar2 + EMC_BUTTONS) & 1)) {
        qemu_log_mask(LOG_UNIMP, "prospero-emc: power button ignored, "
                      "notifications are off\n");
        return false;
    }
    if (e->nnotes == ARRAY_SIZE(e->note)) {
        return false;
    }
    qemu_log_mask(LOG_UNIMP, "prospero-emc: power button %s (%u ms)\n",
                  state & 1 ? "pressed" : "released", ms);
    e->note[e->nnotes].state = state;
    e->note[e->nnotes++].time = MIN(ms / 100, UINT16_MAX);
    emc_send_note(e);
    emc_update_irq(e);
    return true;
}

static void emc_button_release(void *opaque)
{
    SalinaEmc *e = opaque;

    emc_button(e, BTN_POWER_UP, e->hold_ms);
}

static void emc_powerdown_req(Notifier *n, void *opaque)
{
    SalinaEmc *e = container_of(n, SalinaEmc, powerdown);

    if (timer_pending(e->button_timer)) {       /* still held */
        return;
    }
    if (emc_button(e, BTN_POWER_DOWN, 0)) {
        timer_mod(e->button_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + e->hold_ms);
    }
}

static void emc_hook(void *opaque, int bar, uint64_t offset, uint64_t value,
                     unsigned size, uint8_t *store)
{
    SalinaEmc *e = opaque;

    if (bar != 2) {
        return;
    }
    switch (offset) {
    case EMC_STS:                       /* write 1 to clear */
        ST_SET(e, ST(e) & ~(uint32_t)value);
        stl_le_p(store + EMC_STS, ST(e));
        return;
    case EMC_IEN:
        emc_update_irq(e);
        return;
    case EMC_DB:
        break;
    default:
        return;
    }
    if (value & 0x80) {                 /* recovery */
        stw_le_p(e->bar4 + W_SOW, 0);
        stw_le_p(e->bar4 + W_SOR, 1);       /* ready again */
        stw_le_p(e->bar4 + W_EMW, 0);
        stw_le_p(e->bar4 + W_EMR, 0);
        ST_SET(e, ST(e) | 0x40);
    }
    if (value & 2) {                    /* host consumed our message */
        stw_le_p(e->bar4 + W_EMR, 0);
    }
    /*
     * A host message that crossed a notification stays in its window until
     * the host has taken the notification; its answer needs our window.
     */
    if ((value & 3) && lduw_le_p(e->bar4 + W_SOW) && !emc_window_busy(e)) {
        stw_le_p(e->bar4 + W_SOW, 0);   /* consumed */
        stw_le_p(e->bar4 + W_SOR, 1);
        ST_SET(e, ST(e) | 2);
        emc_answer(e);
    }
    emc_send_note(e);
    emc_update_irq(e);
}

static void emc_reset(void *opaque)
{
    SalinaEmc *e = opaque;

    stw_le_p(e->bar4 + W_SOW, 0);
    stw_le_p(e->bar4 + W_SOR, 1);
    stw_le_p(e->bar4 + W_EMW, 0);
    stw_le_p(e->bar4 + W_EMR, 0);
    ST_SET(e, 0);
    stl_le_p(e->bar2 + EMC_STS, 0);
    stl_le_p(e->bar2 + EMC_BUTTONS, 0);
    e->nnotes = 0;
    e->hdmi_edid_pending = false;
    timer_del(e->button_timer);
}

void prospero_salina_emc_attach(PCIDevice *glue)
{
    const char *hold = getenv("PROSPERO_POWER_HOLD_MS");
    const char *hres = getenv("PROSPERO_HDMI_RES");

    the_emc.hdmi_res = 0;
    if (hres && *hres) {
        if (!strcmp(hres, "1080p") || !strcmp(hres, "1080") ||
            !strcmp(hres, "1920x1080")) {
            the_emc.hdmi_res = 1080;
        } else if (!strcmp(hres, "1440p") || !strcmp(hres, "1440") ||
                   !strcmp(hres, "2560x1440")) {
            the_emc.hdmi_res = 1440;
        }
    }
    the_emc.hdmi_edid_pending = false;

    the_emc.hold_ms = POWER_HOLD_MS;
    if (hold && qemu_strtoui(hold, NULL, 0, &the_emc.hold_ms) < 0) {
        the_emc.hold_ms = POWER_HOLD_MS;
    }
    the_emc.button_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                        emc_button_release, &the_emc);
    the_emc.powerdown.notify = emc_powerdown_req;
    qemu_register_powerdown_notifier(&the_emc.powerdown);
    the_emc.glue = glue;
    the_emc.bar2 = prospero_regfn_store(glue, 2);
    the_emc.bar4 = prospero_regfn_store(glue, 4);
    prospero_regfn_add_hook(glue, emc_hook, &the_emc);
    prospero_regfn_add_reset_hook(glue, emc_reset, &the_emc);
    prospero_regfn_preset(glue, 4, W_SOR, 1);   /* EMC up and idle */
}
