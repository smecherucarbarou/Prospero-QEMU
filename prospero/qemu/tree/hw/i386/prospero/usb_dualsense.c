/*
 * Virtual Sony DualSense Wireless Controller (USB HID 054c:0ce6) for the
 * Prospero (PS5) machine.
 *
 * Accepts input from:
 *   1. Host keyboard via QEMU's QemuInputHandler (SDL/GTK/VNC window)
 *   2. Optional PROSPERO_PAD_SCRIPT wall-clock button script (headless tests)
 *   3. Optional external ProsperoPadState feed (future Xbox One S / XInput)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "ui/input.h"
#include "system/runstate.h"
#include "hw/usb/usb.h"
#include "hw/usb/hid.h"
#include "hw/usb/desc.h"
#include "qemu/bswap.h"
#include "prospero_pad.h"
#include "prospero_xinput.h"

#define TYPE_USB_PROSPERO_DUALSENSE "usb-prospero-dualsense"
OBJECT_DECLARE_SIMPLE_TYPE(USBProsperoDualSense, USB_PROSPERO_DUALSENSE)

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
    STR_SERIAL,
};

static const USBDescStrings desc_strings = {
    [STR_MANUFACTURER] = "Sony Interactive Entertainment",
    [STR_PRODUCT]      = "DualSense Wireless Controller",
    [STR_SERIAL]       = "001122334455",
};

static const uint8_t dualsense_hid_desc[9] = {
    0x09,                                    /* bLength */
    USB_DT_HID,                              /* bDescriptorType */
    0x11, 0x01,                              /* bcdHID 1.11 */
    0x00,                                    /* bCountryCode */
    0x01,                                    /* bNumDescriptors */
    USB_DT_REPORT,                           /* bDescriptorType: Report */
    (uint8_t)(PROSPERO_DUALSENSE_RDESC_LEN & 0xffu),
    (uint8_t)((PROSPERO_DUALSENSE_RDESC_LEN >> 8) & 0xffu),
};

/*
 * The controller is a USB Audio 1.0 device as well: a 4-channel speaker and
 * haptics stream, and a 2-channel microphone. The guest binds a controller to
 * a user together with its microphone (/dev/aoutN) and disconnects it when
 * that fails, so a HID-only model cannot be used after login.
 */
#define DUALSENSE_EP_SPEAKER    1u
#define DUALSENSE_EP_MIC        2u
#define DUALSENSE_SPEAKER_PKT   392u    /* 49 frames, 4 x 16 bit */
#define DUALSENSE_MIC_PKT       196u    /* 49 frames, 2 x 16 bit */
#define DUALSENSE_MIC_MS        192u    /* 1 ms at 48 kHz */
#define DUALSENSE_UNIT_SPEAKER  2u
#define DUALSENSE_UNIT_MIC      5u

static const USBDescOther dualsense_ac_descs[] = {
    { .data = (const uint8_t[]) {       /* header: 73 bytes, interfaces 1, 2 */
        0x0a, 0x24, 0x01, 0x00, 0x01, 0x49, 0x00, 0x02, 0x01, 0x02 } },
    { .data = (const uint8_t[]) {       /* terminal 1: USB stream, 4 channels */
        0x0c, 0x24, 0x02, 0x01, 0x01, 0x01, 0x06, 0x04, 0x33, 0x00, 0x00, 0x00 } },
    { .data = (const uint8_t[]) {       /* unit 2: mute, volume */
        0x0c, 0x24, 0x06, 0x02, 0x01, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00 } },
    { .data = (const uint8_t[]) {       /* terminal 3: speaker */
        0x09, 0x24, 0x03, 0x03, 0x01, 0x03, 0x04, 0x02, 0x00 } },
    { .data = (const uint8_t[]) {       /* terminal 4: headset, 2 channels */
        0x0c, 0x24, 0x02, 0x04, 0x02, 0x04, 0x03, 0x02, 0x03, 0x00, 0x00, 0x00 } },
    { .data = (const uint8_t[]) {       /* unit 5: mute, volume */
        0x09, 0x24, 0x06, 0x05, 0x04, 0x01, 0x03, 0x00, 0x00 } },
    { .data = (const uint8_t[]) {       /* terminal 6: USB stream */
        0x09, 0x24, 0x03, 0x06, 0x01, 0x01, 0x01, 0x05, 0x00 } },
};

static const USBDescOther dualsense_speaker_descs[] = {
    { .data = (const uint8_t[]) { 0x07, 0x24, 0x01, 0x01, 0x01, 0x01, 0x00 } },
    { .data = (const uint8_t[]) {       /* 4 channels, 16 bit, 48 kHz */
        0x0b, 0x24, 0x02, 0x01, 0x04, 0x02, 0x10, 0x01, 0x80, 0xbb, 0x00 } },
};

static const USBDescOther dualsense_mic_descs[] = {
    { .data = (const uint8_t[]) { 0x07, 0x24, 0x01, 0x06, 0x01, 0x01, 0x00 } },
    { .data = (const uint8_t[]) {       /* 2 channels, 16 bit, 48 kHz */
        0x0b, 0x24, 0x02, 0x01, 0x02, 0x02, 0x10, 0x01, 0x80, 0xbb, 0x00 } },
};

#define DUALSENSE_AUDIO_STREAM(num, descs_, address, attributes, packet,    \
                               interval)                                    \
    {                                                                       \
        .bInterfaceNumber   = (num),                                        \
        .bAlternateSetting  = 0,                                            \
        .bNumEndpoints      = 0,                                            \
        .bInterfaceClass    = USB_CLASS_AUDIO,                              \
        .bInterfaceSubClass = 0x02,                                         \
    }, {                                                                    \
        .bInterfaceNumber   = (num),                                        \
        .bAlternateSetting  = 1,                                            \
        .bNumEndpoints      = 1,                                            \
        .bInterfaceClass    = USB_CLASS_AUDIO,                              \
        .bInterfaceSubClass = 0x02,                                         \
        .ndesc              = ARRAY_SIZE(descs_),                           \
        .descs              = (USBDescOther *)(descs_),                     \
        .eps = (USBDescEndpoint[]) {                                        \
            {                                                               \
                .bEndpointAddress = (address),                              \
                .bmAttributes     = (attributes),                           \
                .wMaxPacketSize   = (packet),                               \
                .bInterval        = (interval),                             \
                .is_audio         = 1,                                      \
                .extra = (uint8_t[]) {                                      \
                    0x07, 0x25, 0x01, 0x00, 0x00, 0x00, 0x00 },             \
            },                                                              \
        },                                                                  \
    }

#define DUALSENSE_HID_BODY(num, interval)                                   \
    .bInterfaceNumber   = (num),                                            \
    .bNumEndpoints      = 2,                                                \
    .bInterfaceClass    = USB_CLASS_HID,                                    \
    .ndesc              = 1,                                                \
    .descs = (USBDescOther[]) {                                             \
        { .data = dualsense_hid_desc },                                     \
    },                                                                      \
    .eps = (USBDescEndpoint[]) {                                            \
        {                                                                   \
            .bEndpointAddress = USB_DIR_IN | 0x04,                          \
            .bmAttributes     = USB_ENDPOINT_XFER_INT,                      \
            .wMaxPacketSize   = PROSPERO_DUALSENSE_INPUT_LEN,               \
            .bInterval        = (interval),                                 \
        },                                                                  \
        {                                                                   \
            .bEndpointAddress = USB_DIR_OUT | 0x03,                         \
            .bmAttributes     = USB_ENDPOINT_XFER_INT,                      \
            .wMaxPacketSize   = PROSPERO_DUALSENSE_INPUT_LEN,               \
            .bInterval        = (interval),                                 \
        },                                                                  \
    },

static const USBDescIface desc_ifaces_full[] = {
    {
        .bInterfaceNumber   = 0,
        .bNumEndpoints      = 0,
        .bInterfaceClass    = USB_CLASS_AUDIO,
        .bInterfaceSubClass = 0x01,
        .ndesc              = ARRAY_SIZE(dualsense_ac_descs),
        .descs              = (USBDescOther *)dualsense_ac_descs,
    },
    DUALSENSE_AUDIO_STREAM(1, dualsense_speaker_descs,
                           USB_DIR_OUT | DUALSENSE_EP_SPEAKER, 0x09,
                           DUALSENSE_SPEAKER_PKT, 1),
    DUALSENSE_AUDIO_STREAM(2, dualsense_mic_descs,
                           USB_DIR_IN | DUALSENSE_EP_MIC, 0x05,
                           DUALSENSE_MIC_PKT, 1),
    { DUALSENSE_HID_BODY(3, 4) },       /* 4 ms */
};

static const USBDescIface desc_iface_hid_full = {
    DUALSENSE_HID_BODY(0, 4)
};

static const USBDescIface desc_ifaces_high[] = {
    {
        .bInterfaceNumber   = 0,
        .bNumEndpoints      = 0,
        .bInterfaceClass    = USB_CLASS_AUDIO,
        .bInterfaceSubClass = 0x01,
        .ndesc              = ARRAY_SIZE(dualsense_ac_descs),
        .descs              = (USBDescOther *)dualsense_ac_descs,
    },
    DUALSENSE_AUDIO_STREAM(1, dualsense_speaker_descs,
                           USB_DIR_OUT | DUALSENSE_EP_SPEAKER, 0x09,
                           DUALSENSE_SPEAKER_PKT, 4),
    DUALSENSE_AUDIO_STREAM(2, dualsense_mic_descs,
                           USB_DIR_IN | DUALSENSE_EP_MIC, 0x05,
                           DUALSENSE_MIC_PKT, 4),
    { DUALSENSE_HID_BODY(3, 6) },       /* 2^(6-1) * 125us = 4 ms */
};

static const USBDescIface desc_iface_hid_high = {
    DUALSENSE_HID_BODY(0, 6)
};

static const USBDescDevice desc_device_full = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 4,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER,
            .bMaxPower           = 250, /* 500 mA */
            .nif                 = ARRAY_SIZE(desc_ifaces_full),
            .ifs                 = desc_ifaces_full,
        },
    },
};

static const USBDescDevice desc_device_hid_full = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 250, /* 500 mA */
            .nif                 = 1,
            .ifs                 = &desc_iface_hid_full,
        },
    },
};

static const USBDescDevice desc_device_high = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 4,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER,
            .bMaxPower           = 250, /* 500 mA */
            .nif                 = ARRAY_SIZE(desc_ifaces_high),
            .ifs                 = desc_ifaces_high,
        },
    },
};

static const USBDescDevice desc_device_hid_high = {
    .bcdUSB             = 0x0200,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 250, /* 500 mA */
            .nif                 = 1,
            .ifs                 = &desc_iface_hid_high,
        },
    },
};

static const USBDesc desc_dualsense = {
    .id = {
        .idVendor      = PROSPERO_DUALSENSE_VID,
        .idProduct     = PROSPERO_DUALSENSE_PID,
        .bcdDevice     = 0x0100,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &desc_device_full,
    .high = &desc_device_high,
    .str  = desc_strings,
};

/* PROSPERO_PAD_AUDIO=0 */
static const USBDesc desc_dualsense_hid = {
    .id = {
        .idVendor      = PROSPERO_DUALSENSE_VID,
        .idProduct     = PROSPERO_DUALSENSE_PID,
        .bcdDevice     = 0x0100,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &desc_device_hid_full,
    .high = &desc_device_hid_high,
    .str  = desc_strings,
};

struct USBProsperoDualSense {
    USBDevice dev;
    USBEndpoint *intr_in;
    QemuInputHandlerState *kbd_handler;
    QEMUTimer *poll_timer;
    QEMUTimer *host_timer;

    ProsperoPadKbdState kbd;
    ProsperoPadState kbd_state;
    ProsperoPadState script_state;
    ProsperoPadState xinput_state;
    ProsperoPadState merged;
    bool xinput_enabled;

    ProsperoPadScriptStep script[PROSPERO_PAD_SCRIPT_MAX_STEPS];
    size_t script_len;
    int64_t start_rt_ms;
    uint32_t last_script_buttons;

    uint8_t host_mac[6];
    uint8_t test_cmd;
    uint8_t test_subcmd;
    uint8_t seq;
    uint32_t sensor_ts;
    uint8_t idle;
    uint8_t protocol;
    bool report_pending;
    uint32_t last_in_buttons;

    uint8_t mute[2];                    /* [0] speaker, [1] microphone */
    int16_t volume[2];
    unsigned audio_out_count;
    unsigned audio_in_count;

    unsigned in_count;
    unsigned out_count;
    unsigned ctrl_count;
};

/* Global external pad state (future Windows XInput / Xbox One S backend). */
static QemuMutex ext_pad_lock;
static bool ext_pad_init;
static ProsperoPadState ext_pad_state = {
    .lx = 0x80, .ly = 0x80, .rx = 0x80, .ry = 0x80,
};

void prospero_pad_set_external_state(const ProsperoPadState *st)
{
    if (!st) {
        return;
    }
    if (!ext_pad_init) {
        qemu_mutex_init(&ext_pad_lock);
        ext_pad_init = true;
    }
    qemu_mutex_lock(&ext_pad_lock);
    ext_pad_state = *st;
    qemu_mutex_unlock(&ext_pad_lock);
}

static void dualsense_read_external(ProsperoPadState *out)
{
    if (!ext_pad_init) {
        prospero_pad_state_init(out);
        return;
    }
    qemu_mutex_lock(&ext_pad_lock);
    *out = ext_pad_state;
    qemu_mutex_unlock(&ext_pad_lock);
}

static void dualsense_recompute_state(USBProsperoDualSense *s)
{
    ProsperoPadState ext, tmp1, tmp2;

    dualsense_read_external(&ext);
    prospero_pad_merge(&s->kbd_state, &s->script_state, &tmp1);
    prospero_pad_merge(&tmp1, &s->xinput_state, &tmp2);
    prospero_pad_merge(&tmp2, &ext, &s->merged);
}

static void dualsense_kick_in(USBProsperoDualSense *s)
{
    s->report_pending = true;
    if (s->intr_in && runstate_is_running()) {
        usb_wakeup(s->intr_in, 0);
    }
}

static void dualsense_kbd_event(DeviceState *dev, QemuConsole *src,
                                InputEvent *evt)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);
    InputKeyEvent *key;
    int qcode;

    if (evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }
    key = evt->u.key.data;
    qcode = qemu_input_key_value_to_qcode(key->key);
    if (qcode < 0 || qcode >= Q_KEY_CODE__MAX) {
        return;
    }
    if (prospero_pad_kbd_apply_key(&s->kbd, (QKeyCode)qcode, key->down,
                                   &s->kbd_state)) {
        dualsense_recompute_state(s);
        dualsense_kick_in(s);
    }
}

static const QemuInputHandler dualsense_kbd_handler = {
    .name  = "Prospero Virtual DualSense Keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = dualsense_kbd_event,
};

static void dualsense_poll_cb(void *opaque)
{
    USBProsperoDualSense *s = opaque;
    int64_t now_virt = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    int64_t now_rt = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t next_virt_ms = 250; /* ~2.5s wall under dilation=10 while idle */
    ProsperoPadState prev = s->merged;

    if (s->script_len > 0) {
        int64_t elapsed = now_rt - s->start_rt_ms;
        prospero_pad_script_eval(s->script, s->script_len, elapsed,
                                 &s->script_state);
        if (s->script_state.buttons != s->last_script_buttons) {
            s->last_script_buttons = s->script_state.buttons;
            qemu_log("prospero-dualsense: script t=%" PRId64 "ms buttons=0x%08x\n",
                     elapsed, s->script_state.buttons);
        }
        for (size_t i = 0; i < s->script_len; i++) {
            if (elapsed + 5000 >= s->script[i].start_ms &&
                elapsed <= s->script[i].end_ms + 1000) {
                next_virt_ms = 20;
                break;
            }
        }
    }

    dualsense_recompute_state(s);
    if (memcmp(&prev, &s->merged, sizeof(prev)) != 0 ||
        s->merged.buttons != 0) {
        next_virt_ms = 20;
    }
    dualsense_kick_in(s);

    timer_mod(s->poll_timer, now_virt + next_virt_ms);
}

static void dualsense_host_poll_cb(void *opaque)
{
    USBProsperoDualSense *s = opaque;
    int64_t now_rt = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    ProsperoPadState prev = s->merged;
    ProsperoPadState xst;

    /* perf-max: poll every 20 ms while running, back off to 100 ms paused */
    if (!runstate_is_running()) {
        timer_mod(s->host_timer, now_rt + 100);
        return;
    }
    timer_mod(s->host_timer, now_rt + 20);
    if (prospero_xinput_poll(&xst)) {
        s->xinput_state = xst;
    } else {
        prospero_pad_state_init(&s->xinput_state);
    }
    dualsense_recompute_state(s);
    if (memcmp(&prev, &s->merged, sizeof(prev)) != 0) {
        dualsense_kick_in(s);
    }
}

static void dualsense_handle_reset(USBDevice *dev)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);

    s->seq = 0;
    s->idle = 0;
    s->protocol = 1;
    s->report_pending = true;
    qemu_log("prospero-dualsense: USB reset\n");
}

/* Mute and volume of the two feature units; false if there is no such control. */
static bool dualsense_audio_control(USBProsperoDualSense *s, USBPacket *p,
                                    int request, int value, int index,
                                    int length, uint8_t *data)
{
    unsigned unit = (unsigned)index >> 8, i = unit == DUALSENSE_UNIT_MIC;
    bool in = (request >> 8) & USB_DIR_IN;
    int16_t v;

    if ((index & 0xff) != 0 || (value & 0xff) != 0 ||
        (unit != DUALSENSE_UNIT_SPEAKER && unit != DUALSENSE_UNIT_MIC)) {
        return false;
    }
    switch (value >> 8) {
    case 1:                             /* mute */
        if (length < 1) {
            return false;
        }
        if (request == (ClassInterfaceRequest | 0x81)) {
            data[0] = s->mute[i];
        } else if (request == (ClassInterfaceOutRequest | 0x01)) {
            s->mute[i] = data[0] & 1u;
        } else {
            return false;
        }
        p->actual_length = in ? 1 : 0;
        return true;
    case 2:                             /* volume, 1/256 dB */
        if (length < 2) {
            return false;
        }
        switch (request) {
        case ClassInterfaceRequest | 0x81:
            v = s->volume[i];
            break;
        case ClassInterfaceRequest | 0x82:
            v = i ? 0 : -100 * 256;
            break;
        case ClassInterfaceRequest | 0x83:
            v = i ? 48 * 256 : 0;
            break;
        case ClassInterfaceRequest | 0x84:
            v = 256;
            break;
        case ClassInterfaceOutRequest | 0x01:
            s->volume[i] = (int16_t)lduw_le_p(data);
            return true;
        default:
            return false;
        }
        stw_le_p(data, (uint16_t)v);
        p->actual_length = 2;
        return true;
    default:
        return false;
    }
}

static void dualsense_handle_control(USBDevice *dev, USBPacket *p,
                                     int request, int value, int index,
                                     int length, uint8_t *data)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);
    int ret;

    ret = usb_desc_handle_control(dev, p, request, value, index, length, data);
    if (ret >= 0) {
        return;
    }

    s->ctrl_count++;
    if (dev->usb_desc == &desc_dualsense &&
        dualsense_audio_control(s, p, request, value, index, length, data)) {
        return;
    }
    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if ((value >> 8) == USB_DT_REPORT) {
            size_t n = MIN((size_t)length, sizeof(prospero_dualsense_hid_rdesc));
            memcpy(data, prospero_dualsense_hid_rdesc, n);
            p->actual_length = (int)n;
            qemu_log("prospero-dualsense: GET_DESCRIPTOR Report len=%zu\n", n);
            return;
        }
        if ((value >> 8) == USB_DT_HID) {
            size_t n = MIN((size_t)length, sizeof(dualsense_hid_desc));
            memcpy(data, dualsense_hid_desc, n);
            p->actual_length = (int)n;
            qemu_log("prospero-dualsense: GET_DESCRIPTOR HID len=%zu\n", n);
            return;
        }
        goto fail;

    case HID_GET_REPORT: {
        uint8_t rtype = (uint8_t)((value >> 8) & 0xff);
        uint8_t rid = (uint8_t)(value & 0xff);

        if (rtype == 0x01 && rid == 0x01) {
            uint8_t rep[PROSPERO_DUALSENSE_INPUT_LEN];
            size_t n;
            dualsense_recompute_state(s);
            prospero_dualsense_build_input_report(&s->merged, s->seq++,
                                                  s->sensor_ts, rep);
            s->sensor_ts += 150000u;
            n = MIN((size_t)length, sizeof(rep));
            memcpy(data, rep, n);
            p->actual_length = (int)n;
            qemu_log("prospero-dualsense: GET_REPORT input id=0x01 len=%zu\n", n);
            return;
        }
        if (rtype == 0x03) {
            size_t n;
            if (rid == 0x81) {
                n = prospero_dualsense_build_test_reply(
                    s->test_cmd, s->test_subcmd, data, (size_t)length);
            } else {
                n = prospero_dualsense_build_feature_report(
                    rid, s->host_mac, data, (size_t)length);
            }
            if (n > 0) {
                p->actual_length = (int)n;
                qemu_log("prospero-dualsense: GET_REPORT feature id=0x%02x "
                         "len=%zu (req=%d)\n", rid, n, length);
                return;
            }
            qemu_log("prospero-dualsense: UNHANDLED GET_REPORT feature "
                     "id=0x%02x req_len=%d -> STALL\n", rid, length);
            goto fail;
        }
        qemu_log("prospero-dualsense: UNHANDLED GET_REPORT type=%u id=0x%02x "
                 "len=%d -> STALL\n", rtype, rid, length);
        goto fail;
    }

    case HID_SET_REPORT: {
        uint8_t rtype = (uint8_t)((value >> 8) & 0xff);
        uint8_t rid = (uint8_t)(value & 0xff);

        if (rtype == 0x03 && rid == 0x0a && length >= 7) {
            memcpy(s->host_mac, &data[1], 6);
            qemu_log("prospero-dualsense: SET_REPORT feature 0x0a "
                     "host_mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                     s->host_mac[5], s->host_mac[4], s->host_mac[3],
                     s->host_mac[2], s->host_mac[1], s->host_mac[0]);
            return;
        }
        if (rtype == 0x03 && rid == 0x80 && length >= 3) {
            s->test_cmd = data[1];
            s->test_subcmd = data[2];
            qemu_log("prospero-dualsense: SET_REPORT feature 0x80 "
                     "cmd=0x%02x subcmd=0x%02x len=%d\n",
                     s->test_cmd, s->test_subcmd, length);
            return;
        }
        if (rtype == 0x02) {
            if (s->ctrl_count <= 32) {
                qemu_log("prospero-dualsense: SET_REPORT output id=0x%02x "
                         "len=%d b0=%02x b1=%02x\n", rid, length,
                         length > 0 ? data[0] : 0, length > 1 ? data[1] : 0);
            }
            return;
        }
        qemu_log("prospero-dualsense: SET_REPORT type=%u id=0x%02x len=%d "
                 "b0=%02x b1=%02x b2=%02x b3=%02x\n",
                 rtype, rid, length,
                 length > 0 ? data[0] : 0, length > 1 ? data[1] : 0,
                 length > 2 ? data[2] : 0, length > 3 ? data[3] : 0);
        return;
    }

    case HID_GET_IDLE:
        data[0] = s->idle;
        p->actual_length = 1;
        return;

    case HID_SET_IDLE:
        s->idle = (uint8_t)((value >> 8) & 0xff);
        return;

    case HID_GET_PROTOCOL:
        data[0] = s->protocol;
        p->actual_length = 1;
        return;

    case HID_SET_PROTOCOL:
        s->protocol = (uint8_t)(value & 0xff);
        return;

    default:
    fail:
        qemu_log("prospero-dualsense: STALL ctrl req=0x%04x val=0x%04x "
                 "idx=0x%04x len=%d\n", request, value, index, length);
        p->status = USB_RET_STALL;
        break;
    }
}

static void dualsense_handle_data(USBDevice *dev, USBPacket *p)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);

    switch (p->pid) {
    case USB_TOKEN_IN:
        if (p->ep->nr == DUALSENSE_EP_MIC && dev->usb_desc == &desc_dualsense) {
            static const uint8_t silence[DUALSENSE_MIC_MS];

            usb_packet_copy(p, (void *)silence,
                            MIN(p->iov.size, sizeof(silence)));
            if (s->audio_in_count++ == 0) {
                qemu_log("prospero-dualsense: microphone stream started\n");
            }
            return;
        }
        if (p->ep->nr != 4) {
            p->status = USB_RET_STALL;
            return;
        }
        if (!s->report_pending) {
            p->status = USB_RET_NAK;
            return;
        }
        s->report_pending = false;
        dualsense_recompute_state(s);
        {
            uint8_t rep[PROSPERO_DUALSENSE_INPUT_LEN];
            size_t n;
            prospero_dualsense_build_input_report(&s->merged, s->seq++,
                                                  s->sensor_ts, rep);
            s->sensor_ts += 150000u; /* ~50 ms in 0.33 us ticks */
            n = MIN(p->iov.size, sizeof(rep));
            usb_packet_copy(p, rep, n);
            s->in_count++;
            if (s->in_count <= 5 || s->merged.buttons != s->last_in_buttons) {
                s->last_in_buttons = s->merged.buttons;
                qemu_log("prospero-dualsense: IN #%u seq=%u btns=0x%08x "
                         "hat=%u ps=%u\n",
                         s->in_count, (unsigned)rep[7], s->merged.buttons,
                         (unsigned)(rep[8] & 0x0f),
                         (unsigned)(rep[10] & 0x01));
            }
        }
        break;

    case USB_TOKEN_OUT:
        if (p->ep->nr == DUALSENSE_EP_SPEAKER &&
            dev->usb_desc == &desc_dualsense) {
            usb_packet_skip(p, p->iov.size);
            if (s->audio_out_count++ == 0) {
                qemu_log("prospero-dualsense: speaker stream started\n");
            }
            return;
        }
        if (p->ep->nr != 3) {
            p->status = USB_RET_STALL;
            return;
        }
        {
            uint8_t buf[PROSPERO_DUALSENSE_INPUT_LEN];
            size_t n = MIN(p->iov.size, sizeof(buf));
            usb_packet_copy(p, buf, n);
            s->out_count++;
            if (s->out_count <= 16 || (s->out_count % 100) == 0) {
                qemu_log("prospero-dualsense: OUT #%u len=%zu id=0x%02x "
                         "f0=0x%02x f1=0x%02x led=0x%02x rgb=%02x,%02x,%02x\n",
                         s->out_count, n,
                         n > 0 ? buf[0] : 0, n > 1 ? buf[1] : 0,
                         n > 2 ? buf[2] : 0, n > 44 ? buf[44] : 0,
                         n > 45 ? buf[45] : 0, n > 46 ? buf[46] : 0,
                         n > 47 ? buf[47] : 0);
            }
        }
        break;

    default:
        p->status = USB_RET_STALL;
        break;
    }
}

static void dualsense_realize(USBDevice *dev, Error **errp)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);
    const char *script_env;

    QEMU_BUILD_BUG_ON(sizeof(prospero_dualsense_hid_rdesc) !=
                      PROSPERO_DUALSENSE_RDESC_LEN);

    {
        const char *audio_env = getenv("PROSPERO_PAD_AUDIO");
        bool hid_only = audio_env && strcmp(audio_env, "0") == 0;

        dev->usb_desc = hid_only ? &desc_dualsense_hid : &desc_dualsense;
    }
    usb_desc_init(dev);
    s->intr_in = usb_ep_get(dev, USB_TOKEN_IN, 4);

    memset(&s->kbd, 0, sizeof(s->kbd));
    prospero_pad_state_init(&s->kbd_state);
    prospero_pad_state_init(&s->script_state);
    prospero_pad_state_init(&s->xinput_state);
    prospero_pad_state_init(&s->merged);
    s->protocol = 1;
    s->report_pending = true;
    s->start_rt_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    {
        const char *xi_env = getenv("PROSPERO_PAD_XINPUT");
        s->xinput_enabled = !(xi_env && strcmp(xi_env, "0") == 0);
    }

    script_env = getenv("PROSPERO_PAD_SCRIPT");
    if (script_env && *script_env) {
        int n = prospero_pad_script_parse(script_env, s->script,
                                          PROSPERO_PAD_SCRIPT_MAX_STEPS);
        if (n > 0) {
            s->script_len = (size_t)n;
            qemu_log("prospero-dualsense: loaded %d scripted button step(s) "
                     "from PROSPERO_PAD_SCRIPT='%s'\n", n, script_env);
        } else {
            qemu_log("prospero-dualsense: ignoring invalid "
                     "PROSPERO_PAD_SCRIPT='%s'\n", script_env);
        }
    }

    s->kbd_handler = qemu_input_handler_register(DEVICE(dev),
                                                 &dualsense_kbd_handler);
    if (s->kbd_handler) {
        qemu_input_handler_activate(s->kbd_handler);
    }

    s->poll_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, dualsense_poll_cb, s);
    timer_mod(s->poll_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 250);

    if (s->xinput_enabled) {
        s->host_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                     dualsense_host_poll_cb, s);
        timer_mod(s->host_timer, s->start_rt_ms + 20);
    }

    qemu_log("prospero-dualsense: realized 054c:0ce6 (keyboard + xinput=%s + "
             "%zu script steps; Home/P/F12=PS, Arrows=D-Pad, WASD=LStick, "
             "Z/Enter=Cross, X/Esc=Circle)\n",
             s->xinput_enabled ? "on" : "off", s->script_len);
}

static void dualsense_unrealize(USBDevice *dev)
{
    USBProsperoDualSense *s = USB_PROSPERO_DUALSENSE(dev);

    if (s->host_timer) {
        timer_free(s->host_timer);
        s->host_timer = NULL;
    }
    if (s->poll_timer) {
        timer_free(s->poll_timer);
        s->poll_timer = NULL;
    }
    if (s->kbd_handler) {
        qemu_input_handler_unregister(s->kbd_handler);
        s->kbd_handler = NULL;
    }
}

static void dualsense_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = dualsense_realize;
    uc->unrealize      = dualsense_unrealize;
    uc->handle_reset   = dualsense_handle_reset;
    uc->handle_control = dualsense_handle_control;
    uc->handle_data    = dualsense_handle_data;
    uc->handle_attach  = usb_desc_attach;
    uc->product_desc   = "Prospero Virtual DualSense Controller";
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo dualsense_type_info = {
    .name          = TYPE_USB_PROSPERO_DUALSENSE,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBProsperoDualSense),
    .class_init    = dualsense_class_init,
};

static void dualsense_register_types(void)
{
    type_register_static(&dualsense_type_info);
}

type_init(dualsense_register_types)
