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
 * Known answers (reply data at +0xe).  Values are documented assumptions,
 * not read from an EMC.
 */
static void emc_fill(uint8_t svc, uint16_t msg, uint8_t *r)
{
    switch (svc << 16 | msg) {
    case 0x020009:
        /*
         * get_dram (fcram attach 80e33160): size of Titania's DRAM; the
         * driver accepts 512 MiB or 1 GiB.  512 MiB assumed.
         */
        stl_le_p(r + 0xe, 0x20000000);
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
    rlen = len;
    memset(r, 0, MSG_MAX);
    r[0] = 0x42;
    r[1] = major;
    stw_le_p(r + 2, minor | 0x4000);
    stw_le_p(r + 4, 3);
    stw_le_p(r + 6, seq);
    stw_le_p(r + 8, rlen);
    emc_fill(major, minor, r);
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

    if (!e->nnotes || emc_window_busy(e)) {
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
    timer_del(e->button_timer);
}

void prospero_salina_emc_attach(PCIDevice *glue)
{
    const char *hold = getenv("PROSPERO_POWER_HOLD_MS");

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
