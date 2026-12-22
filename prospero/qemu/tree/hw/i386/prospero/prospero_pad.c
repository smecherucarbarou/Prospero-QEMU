/*
 * Prospero virtual DualSense (054c:0ce6) controller state, HID report
 * formatting, keyboard mapping, and scripted-input helpers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "prospero_pad.h"

/*
 * Standard DualSense (054c:0ce6) USB HID Report Descriptor:
 *   - Input Report 0x01: 64 bytes (sticks, triggers, seq, hat, 15 buttons,
 *     vendor pad, sensors/touch/battery)
 *   - Output Report 0x02: 48 bytes (rumble, triggers, lightbar, player LEDs)
 *   - Feature Reports: 0x05 (IMU calib), 0x09 (MAC), 0x0a (pair), 0x20 (FW)
 *     plus standard DualSense feature IDs.
 */
const uint8_t prospero_dualsense_hid_rdesc[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x05,       /* Usage (Game Pad) */
    0xa1, 0x01,       /* Collection (Application) */

    /* Input Report 0x01 (63 payload bytes = 64 bytes total) */
    0x85, 0x01,       /*   Report ID (1) */
    0x09, 0x30,       /*   Usage (X) - LX */
    0x09, 0x31,       /*   Usage (Y) - LY */
    0x09, 0x32,       /*   Usage (Z) - RX */
    0x09, 0x35,       /*   Usage (Rz) - RY */
    0x09, 0x33,       /*   Usage (Rx) - L2 analog */
    0x09, 0x34,       /*   Usage (Ry) - R2 analog */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xff, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x06,       /*   Report Count (6) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */

    0x06, 0x00, 0xff, /*   Usage Page (Vendor Defined 0xFF00) */
    0x09, 0x20,       /*   Usage (0x20) - sequence counter */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */

    0x05, 0x01,       /*   Usage Page (Generic Desktop) */
    0x09, 0x39,       /*   Usage (Hat switch) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x07,       /*   Logical Maximum (7) */
    0x35, 0x00,       /*   Physical Minimum (0) */
    0x46, 0x3b, 0x01, /*   Physical Maximum (315) */
    0x65, 0x14,       /*   Unit (Eng Rot: Angular Pos) */
    0x75, 0x04,       /*   Report Size (4) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x42,       /*   Input (Data, Var, Abs, Null State) */

    0x65, 0x00,       /*   Unit (None) */
    0x05, 0x09,       /*   Usage Page (Button) */
    0x19, 0x01,       /*   Usage Minimum (1) */
    0x29, 0x0f,       /*   Usage Maximum (15) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x0f,       /*   Report Count (15) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */

    0x06, 0x00, 0xff, /*   Usage Page (Vendor Defined 0xFF00) */
    0x09, 0x21,       /*   Usage (0x21) - 13 reserved button bits */
    0x95, 0x0d,       /*   Report Count (13) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */

    0x09, 0x22,       /*   Usage (0x22) - 52 bytes sensors/touch/battery */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x26, 0xff, 0x00, /*   Logical Maximum (255) */
    0x75, 0x08,       /*   Report Size (8) */
    0x95, 0x34,       /*   Report Count (52) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */

    /* Output Report 0x02 (47 payload bytes = 48 bytes total) */
    0x85, 0x02, 0x09, 0x23, 0x95, 0x2f, 0x91, 0x02,

    /* Feature Reports */
    0x85, 0x05, 0x09, 0x33, 0x95, 0x28, 0xb1, 0x02, /* 0x05: IMU calib (41B) */
    0x85, 0x08, 0x09, 0x34, 0x95, 0x2f, 0xb1, 0x02, /* 0x08: config (48B) */
    0x85, 0x09, 0x09, 0x24, 0x95, 0x13, 0xb1, 0x02, /* 0x09: BT MAC (20B) */
    0x85, 0x0a, 0x09, 0x25, 0x95, 0x1a, 0xb1, 0x02, /* 0x0a: BT pair (27B) */
    0x85, 0x20, 0x09, 0x26, 0x95, 0x3f, 0xb1, 0x02, /* 0x20: FW info (64B) */
    0x85, 0x22, 0x09, 0x27, 0x95, 0x3f, 0xb1, 0x02, /* 0x22: serial (64B) */
    0x85, 0x80, 0x09, 0x28, 0x95, 0x3f, 0xb1, 0x02,
    0x85, 0x81, 0x09, 0x29, 0x95, 0x3f, 0xb1, 0x02,
    0x85, 0x82, 0x09, 0x2a, 0x95, 0x09, 0xb1, 0x02,
    0x85, 0x83, 0x09, 0x2b, 0x95, 0x10, 0xb1, 0x02,
    0x85, 0xf0, 0x09, 0x47, 0x95, 0x3f, 0xb1, 0x02,
    0x85, 0xf1, 0x09, 0x48, 0x95, 0x3f, 0xb1, 0x02,
    0x85, 0xf2, 0x09, 0x49, 0x95, 0x0f, 0xb1, 0x02,
    0x85, 0xf4, 0x09, 0x4a, 0x95, 0x3f, 0xb1, 0x02,
    0x85, 0xf5, 0x09, 0x4b, 0x95, 0x03, 0xb1, 0x02,

    0xc0              /* End Collection */
};
QEMU_BUILD_BUG_ON(sizeof(prospero_dualsense_hid_rdesc) !=
                  PROSPERO_DUALSENSE_RDESC_LEN);

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

void prospero_pad_state_init(ProsperoPadState *st)
{
    st->lx = 0x80;
    st->ly = 0x80;
    st->rx = 0x80;
    st->ry = 0x80;
    st->l2 = 0x00;
    st->r2 = 0x00;
    st->buttons = 0;
}

uint8_t prospero_pad_dpad_hat(uint32_t buttons)
{
    bool up = (buttons & PROSPERO_PAD_DPAD_UP) != 0;
    bool dn = (buttons & PROSPERO_PAD_DPAD_DOWN) != 0;
    bool lt = (buttons & PROSPERO_PAD_DPAD_LEFT) != 0;
    bool rt = (buttons & PROSPERO_PAD_DPAD_RIGHT) != 0;

    if (up && dn) {
        up = dn = false;
    }
    if (lt && rt) {
        lt = rt = false;
    }
    if (up && rt) {
        return 1;
    }
    if (dn && rt) {
        return 3;
    }
    if (dn && lt) {
        return 5;
    }
    if (up && lt) {
        return 7;
    }
    if (up) {
        return 0;
    }
    if (rt) {
        return 2;
    }
    if (dn) {
        return 4;
    }
    if (lt) {
        return 6;
    }
    return 8;
}

static uint8_t merge_axis(uint8_t a, uint8_t b)
{
    int da = abs((int)a - 0x80);
    int db = abs((int)b - 0x80);
    return (db > da) ? b : a;
}

void prospero_pad_merge(const ProsperoPadState *a, const ProsperoPadState *b,
                        ProsperoPadState *out)
{
    out->lx = merge_axis(a->lx, b->lx);
    out->ly = merge_axis(a->ly, b->ly);
    out->rx = merge_axis(a->rx, b->rx);
    out->ry = merge_axis(a->ry, b->ry);
    out->l2 = (b->l2 > a->l2) ? b->l2 : a->l2;
    out->r2 = (b->r2 > a->r2) ? b->r2 : a->r2;
    out->buttons = a->buttons | b->buttons;
}

static uint8_t stick_from_bits(uint8_t neg, uint8_t pos)
{
    if (neg && !pos) {
        return 0x00;
    }
    if (pos && !neg) {
        return 0xff;
    }
    return 0x80;
}

static void kbd_rebuild_state(const ProsperoPadKbdState *kbd,
                              ProsperoPadState *out)
{
    uint32_t btns = kbd->held_mask;

    if (kbd->held_ps_keys) {
        btns |= PROSPERO_PAD_BTN_PS;
    }
    if (kbd->held_cross_keys) {
        btns |= PROSPERO_PAD_BTN_CROSS;
    }
    if (kbd->held_circle_keys) {
        btns |= PROSPERO_PAD_BTN_CIRCLE;
    }
    if (kbd->held_create_keys) {
        btns |= PROSPERO_PAD_BTN_CREATE;
    }
    if (kbd->held_options_keys) {
        btns |= PROSPERO_PAD_BTN_OPTIONS;
    }

    prospero_pad_state_init(out);
    out->buttons = btns;
    out->lx = stick_from_bits((kbd->held_lstick >> 2) & 1u,
                              (kbd->held_lstick >> 3) & 1u);
    out->ly = stick_from_bits((kbd->held_lstick >> 0) & 1u,
                              (kbd->held_lstick >> 1) & 1u);
    out->rx = stick_from_bits((kbd->held_rstick >> 2) & 1u,
                              (kbd->held_rstick >> 3) & 1u);
    out->ry = stick_from_bits((kbd->held_rstick >> 0) & 1u,
                              (kbd->held_rstick >> 1) & 1u);
    out->l2 = (btns & PROSPERO_PAD_BTN_L2) ? 0xff : 0x00;
    out->r2 = (btns & PROSPERO_PAD_BTN_R2) ? 0xff : 0x00;
}

static void set_bit_u32(uint32_t *mask, uint32_t bit, bool down)
{
    if (down) {
        *mask |= bit;
    } else {
        *mask &= ~bit;
    }
}

static void set_bit_u8(uint8_t *mask, uint8_t bit, bool down)
{
    if (down) {
        *mask |= bit;
    } else {
        *mask &= (uint8_t)~bit;
    }
}

bool prospero_pad_kbd_apply_key(ProsperoPadKbdState *kbd, QKeyCode qcode,
                                bool down, ProsperoPadState *out_state)
{
    switch (qcode) {
    /* PS button aliases: Home, P, F12 */
    case Q_KEY_CODE_HOME:
        set_bit_u32(&kbd->held_ps_keys, 1u << 0, down);
        break;
    case Q_KEY_CODE_P:
        set_bit_u32(&kbd->held_ps_keys, 1u << 1, down);
        break;
    case Q_KEY_CODE_F12:
        set_bit_u32(&kbd->held_ps_keys, 1u << 2, down);
        break;

    /* Cross (Confirm): Z, Enter, Numpad Enter */
    case Q_KEY_CODE_Z:
        set_bit_u32(&kbd->held_cross_keys, 1u << 0, down);
        break;
    case Q_KEY_CODE_RET:
        set_bit_u32(&kbd->held_cross_keys, 1u << 1, down);
        break;
    case Q_KEY_CODE_KP_ENTER:
        set_bit_u32(&kbd->held_cross_keys, 1u << 2, down);
        break;

    /* Circle (Back): X, Backspace, Escape */
    case Q_KEY_CODE_X:
        set_bit_u32(&kbd->held_circle_keys, 1u << 0, down);
        break;
    case Q_KEY_CODE_BACKSPACE:
        set_bit_u32(&kbd->held_circle_keys, 1u << 1, down);
        break;
    case Q_KEY_CODE_ESC:
        set_bit_u32(&kbd->held_circle_keys, 1u << 2, down);
        break;

    /* Square / Triangle */
    case Q_KEY_CODE_C:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_SQUARE, down);
        break;
    case Q_KEY_CODE_V:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_TRIANGLE, down);
        break;

    /* D-Pad: Arrow keys */
    case Q_KEY_CODE_UP:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_DPAD_UP, down);
        break;
    case Q_KEY_CODE_DOWN:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_DPAD_DOWN, down);
        break;
    case Q_KEY_CODE_LEFT:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_DPAD_LEFT, down);
        break;
    case Q_KEY_CODE_RIGHT:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_DPAD_RIGHT, down);
        break;

    /* Left Stick: WASD */
    case Q_KEY_CODE_W:
        set_bit_u8(&kbd->held_lstick, 1u << 0, down);
        break;
    case Q_KEY_CODE_S:
        set_bit_u8(&kbd->held_lstick, 1u << 1, down);
        break;
    case Q_KEY_CODE_A:
        set_bit_u8(&kbd->held_lstick, 1u << 2, down);
        break;
    case Q_KEY_CODE_D:
        set_bit_u8(&kbd->held_lstick, 1u << 3, down);
        break;

    /* Right Stick: IJKL */
    case Q_KEY_CODE_I:
        set_bit_u8(&kbd->held_rstick, 1u << 0, down);
        break;
    case Q_KEY_CODE_K:
        set_bit_u8(&kbd->held_rstick, 1u << 1, down);
        break;
    case Q_KEY_CODE_J:
        set_bit_u8(&kbd->held_rstick, 1u << 2, down);
        break;
    case Q_KEY_CODE_L:
        set_bit_u8(&kbd->held_rstick, 1u << 3, down);
        break;

    /* Shoulders, Triggers, Stick Clicks */
    case Q_KEY_CODE_Q:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_L1, down);
        break;
    case Q_KEY_CODE_E:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_R1, down);
        break;
    case Q_KEY_CODE_1:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_L2, down);
        break;
    case Q_KEY_CODE_3:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_R2, down);
        break;
    case Q_KEY_CODE_F:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_L3, down);
        break;
    case Q_KEY_CODE_G:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_R3, down);
        break;

    /* Create / Options / Touchpad / Mute */
    case Q_KEY_CODE_TAB:
        set_bit_u32(&kbd->held_create_keys, 1u << 0, down);
        break;
    case Q_KEY_CODE_F1:
        set_bit_u32(&kbd->held_create_keys, 1u << 1, down);
        break;
    case Q_KEY_CODE_SPC:
        set_bit_u32(&kbd->held_options_keys, 1u << 0, down);
        break;
    case Q_KEY_CODE_F2:
        set_bit_u32(&kbd->held_options_keys, 1u << 1, down);
        break;
    case Q_KEY_CODE_T:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_TOUCHPAD, down);
        break;
    case Q_KEY_CODE_M:
        set_bit_u32(&kbd->held_mask, PROSPERO_PAD_BTN_MUTE, down);
        break;

    default:
        return false;
    }

    kbd_rebuild_state(kbd, out_state);
    return true;
}

size_t prospero_dualsense_build_input_report(
    const ProsperoPadState *st, uint8_t seq, uint32_t sensor_ts,
    uint8_t out[PROSPERO_DUALSENSE_INPUT_LEN])
{
    uint32_t b = st->buttons;
    uint8_t b0 = prospero_pad_dpad_hat(b) & 0x0fu;
    uint8_t b1 = 0;
    uint8_t b2 = 0;

    memset(out, 0, PROSPERO_DUALSENSE_INPUT_LEN);

    if (b & PROSPERO_PAD_BTN_SQUARE) {
        b0 |= 0x10u;
    }
    if (b & PROSPERO_PAD_BTN_CROSS) {
        b0 |= 0x20u;
    }
    if (b & PROSPERO_PAD_BTN_CIRCLE) {
        b0 |= 0x40u;
    }
    if (b & PROSPERO_PAD_BTN_TRIANGLE) {
        b0 |= 0x80u;
    }

    if (b & PROSPERO_PAD_BTN_L1) {
        b1 |= 0x01u;
    }
    if (b & PROSPERO_PAD_BTN_R1) {
        b1 |= 0x02u;
    }
    if ((b & PROSPERO_PAD_BTN_L2) || st->l2 >= 0x80) {
        b1 |= 0x04u;
    }
    if ((b & PROSPERO_PAD_BTN_R2) || st->r2 >= 0x80) {
        b1 |= 0x08u;
    }
    if (b & PROSPERO_PAD_BTN_CREATE) {
        b1 |= 0x10u;
    }
    if (b & PROSPERO_PAD_BTN_OPTIONS) {
        b1 |= 0x20u;
    }
    if (b & PROSPERO_PAD_BTN_L3) {
        b1 |= 0x40u;
    }
    if (b & PROSPERO_PAD_BTN_R3) {
        b1 |= 0x80u;
    }

    if (b & PROSPERO_PAD_BTN_PS) {
        b2 |= 0x01u;
    }
    if (b & PROSPERO_PAD_BTN_TOUCHPAD) {
        b2 |= 0x02u;
    }
    if (b & PROSPERO_PAD_BTN_MUTE) {
        b2 |= 0x04u;
    }

    out[0] = 0x01;       /* Report ID */
    out[1] = st->lx;
    out[2] = st->ly;
    out[3] = st->rx;
    out[4] = st->ry;
    out[5] = st->l2;
    out[6] = st->r2;
    out[7] = seq;
    out[8] = b0;
    out[9] = b1;
    out[10] = b2;
    out[11] = 0x00;

    /* Sensor timestamp (0.33 us ticks) */
    put_le32(&out[12], sensor_ts);
    /* Gyro X/Y/Z = 0, Accel X=0, Y=+8192 (1G resting upright), Z=0 */
    put_le16(&out[24], 8192u);
    put_le32(&out[28], sensor_ts);
    out[32] = 0x18;      /* neutral sensor temperature */

    /* Touchpad points 0 and 1: bit 7 = inactive */
    out[33] = 0x80;
    out[37] = 0x80;

    /* Battery status: level 8/10 + USB charging (0x10) */
    out[53] = 0x18;
    out[54] = 0x08;

    return PROSPERO_DUALSENSE_INPUT_LEN;
}

size_t prospero_dualsense_build_feature_report(uint8_t report_id,
                                               const uint8_t host_mac[6],
                                               uint8_t *out, size_t max_len)
{
    static const uint8_t dev_mac[6] = { 0x55, 0x44, 0x33, 0x22, 0x11, 0x00 };
    uint8_t tmp[64];
    size_t len = 0;

    memset(tmp, 0, sizeof(tmp));
    tmp[0] = report_id;

    switch (report_id) {
    case 0x05:
        /*
         * IMU calibration report (41 bytes): identity scale factors with
         * non-zero +/- ranges so guest calibration math never divides by zero.
         */
        len = PROSPERO_DUALSENSE_FEAT_CALIB_LEN;
        /* gyro pitch/yaw/roll bias (bytes 1..6) = 0 */
        put_le16(&tmp[7],  9000u);            /* gyro_pitch_plus */
        put_le16(&tmp[9],  (uint16_t)-9000);  /* gyro_pitch_minus */
        put_le16(&tmp[11], 9000u);            /* gyro_yaw_plus */
        put_le16(&tmp[13], (uint16_t)-9000);  /* gyro_yaw_minus */
        put_le16(&tmp[15], 9000u);            /* gyro_roll_plus */
        put_le16(&tmp[17], (uint16_t)-9000);  /* gyro_roll_minus */
        put_le16(&tmp[19], 540u);             /* gyro_speed_plus */
        put_le16(&tmp[21], 540u);             /* gyro_speed_minus */
        put_le16(&tmp[23], 8192u);            /* accel_x_plus */
        put_le16(&tmp[25], (uint16_t)-8192);  /* accel_x_minus */
        put_le16(&tmp[27], 8192u);            /* accel_y_plus */
        put_le16(&tmp[29], (uint16_t)-8192);  /* accel_y_minus */
        put_le16(&tmp[31], 8192u);            /* accel_z_plus */
        put_le16(&tmp[33], (uint16_t)-8192);  /* accel_z_minus */
        break;

    case 0x09:
        /* Device Bluetooth MAC + Host MAC (20 bytes). */
        len = PROSPERO_DUALSENSE_FEAT_MAC_LEN;
        memcpy(&tmp[1], dev_mac, 6);
        tmp[7] = 0x08;
        tmp[8] = 0x25;
        tmp[9] = 0x00;
        if (host_mac) {
            memcpy(&tmp[10], host_mac, 6);
        }
        break;

    case 0x20:
        /* DualSense firmware / hardware version info (64 bytes). */
        len = PROSPERO_DUALSENSE_FEAT_FW_LEN;
        memcpy(&tmp[1],  "Sep  6 2024", 11);
        memcpy(&tmp[12], "12:00:00", 8);
        put_le16(&tmp[20], 0x0000u);     /* fw_type */
        put_le16(&tmp[22], 0x0000u);     /* sw_series */
        put_le32(&tmp[24], 0x00000400u); /* hw_info (BDM-020/030) */
        put_le32(&tmp[28], 0x00000520u); /* main_fw_version (0520) */
        put_le16(&tmp[44], 0x0520u);     /* update_version */
        put_le32(&tmp[48], 0x01000000u); /* sbl_fw_version */
        put_le32(&tmp[52], 0x00010000u); /* venom_fw_version */
        put_le32(&tmp[56], 0x00010000u); /* spider_fw_version */
        break;

    default:
        return 0;
    }

    if (len > max_len) {
        len = max_len;
    }
    memcpy(out, tmp, len);
    return len;
}

size_t prospero_dualsense_build_test_reply(uint8_t cmd, uint8_t subcmd,
                                           uint8_t *out, size_t max_len)
{
    uint8_t tmp[64];
    size_t len = 0;

    memset(tmp, 0, sizeof(tmp));
    if (cmd == 0x01 && subcmd == 0x13) {
        /* Public DualSense hardware serial query (SET 0x80 -> GET 0x81). */
        tmp[0] = 0x81;
        tmp[1] = cmd;
        tmp[2] = subcmd;
        tmp[3] = 0x02; /* status: complete */
        memcpy(&tmp[4], "F1234567890123456", 17);
        len = sizeof(tmp);
    } else {
        return 0;
    }

    if (len > max_len) {
        len = max_len;
    }
    memcpy(out, tmp, len);
    return len;
}

static uint32_t parse_button_name(const char *s, size_t len)
{
    static const struct {
        const char *name;
        uint32_t bit;
    } map[] = {
        { "ps",       PROSPERO_PAD_BTN_PS },
        { "cross",    PROSPERO_PAD_BTN_CROSS },
        { "x",        PROSPERO_PAD_BTN_CROSS },
        { "circle",   PROSPERO_PAD_BTN_CIRCLE },
        { "o",        PROSPERO_PAD_BTN_CIRCLE },
        { "square",   PROSPERO_PAD_BTN_SQUARE },
        { "triangle", PROSPERO_PAD_BTN_TRIANGLE },
        { "l1",       PROSPERO_PAD_BTN_L1 },
        { "r1",       PROSPERO_PAD_BTN_R1 },
        { "l2",       PROSPERO_PAD_BTN_L2 },
        { "r2",       PROSPERO_PAD_BTN_R2 },
        { "create",   PROSPERO_PAD_BTN_CREATE },
        { "share",    PROSPERO_PAD_BTN_CREATE },
        { "options",  PROSPERO_PAD_BTN_OPTIONS },
        { "start",    PROSPERO_PAD_BTN_OPTIONS },
        { "l3",       PROSPERO_PAD_BTN_L3 },
        { "r3",       PROSPERO_PAD_BTN_R3 },
        { "touchpad", PROSPERO_PAD_BTN_TOUCHPAD },
        { "mute",     PROSPERO_PAD_BTN_MUTE },
        { "up",       PROSPERO_PAD_DPAD_UP },
        { "down",     PROSPERO_PAD_DPAD_DOWN },
        { "left",     PROSPERO_PAD_DPAD_LEFT },
        { "right",    PROSPERO_PAD_DPAD_RIGHT },
    };

    for (size_t i = 0; i < G_N_ELEMENTS(map); i++) {
        if (strlen(map[i].name) == len &&
            g_ascii_strncasecmp(s, map[i].name, len) == 0) {
            return map[i].bit;
        }
    }
    return 0;
}

int prospero_pad_script_parse(const char *spec, ProsperoPadScriptStep *steps,
                              size_t max_steps)
{
    const char *p = spec;
    size_t count = 0;

    if (!spec || !*spec) {
        return 0;
    }

    while (*p) {
        char *end1 = NULL, *end2 = NULL;
        const char *c1, *c2;
        long long sec, dur_ms;
        uint32_t btn;

        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (count >= max_steps) {
            return -1;
        }
        sec = strtoll(p, &end1, 10);
        if (end1 == p || *end1 != ':' || sec < 0) {
            return -1;
        }
        c1 = end1 + 1;
        c2 = strchr(c1, ':');
        if (!c2 || c2 == c1) {
            return -1;
        }
        btn = parse_button_name(c1, (size_t)(c2 - c1));
        if (!btn) {
            return -1;
        }
        dur_ms = strtoll(c2 + 1, &end2, 10);
        if (end2 == c2 + 1 || dur_ms <= 0 ||
            (*end2 != '\0' && *end2 != ',' && *end2 != ' ')) {
            return -1;
        }
        steps[count].start_ms = sec * 1000LL;
        steps[count].end_ms = sec * 1000LL + dur_ms;
        steps[count].buttons = btn;
        count++;
        p = end2;
    }

    return (int)count;
}

void prospero_pad_script_eval(const ProsperoPadScriptStep *steps, size_t nsteps,
                              int64_t elapsed_ms, ProsperoPadState *out)
{
    prospero_pad_state_init(out);
    for (size_t i = 0; i < nsteps; i++) {
        if (elapsed_ms >= steps[i].start_ms && elapsed_ms < steps[i].end_ms) {
            out->buttons |= steps[i].buttons;
        }
    }
    if (out->buttons & PROSPERO_PAD_BTN_L2) {
        out->l2 = 0xff;
    }
    if (out->buttons & PROSPERO_PAD_BTN_R2) {
        out->r2 = 0xff;
    }
}

static uint8_t xinput_axis_to_u8(int16_t v, bool invert)
{
    int32_t s = v;
    int32_t u;

    /* Centered deadzone (~12.5% of range) prevents idle stick drift. */
    if (s > -4096 && s < 4096) {
        return 0x80;
    }
    if (invert) {
        s = -s;
        if (s > 32767) {
            s = 32767;
        }
    }
    u = (s + 32768) >> 8;
    if (u < 0) {
        u = 0;
    } else if (u > 255) {
        u = 255;
    }
    return (uint8_t)u;
}

void prospero_pad_from_xinput(const ProsperoXInputGamepad *xi,
                              ProsperoPadState *out)
{
    uint16_t b;
    uint32_t btns = 0;

    prospero_pad_state_init(out);
    if (!xi) {
        return;
    }
    b = xi->buttons;

    if (b & 0x0001u) { btns |= PROSPERO_PAD_DPAD_UP; }
    if (b & 0x0002u) { btns |= PROSPERO_PAD_DPAD_DOWN; }
    if (b & 0x0004u) { btns |= PROSPERO_PAD_DPAD_LEFT; }
    if (b & 0x0008u) { btns |= PROSPERO_PAD_DPAD_RIGHT; }

    /*
     * View (Back, 0x0020) + Menu (Start, 0x0010) held together act as a
     * reliable PS button fallback when Windows Game Bar intercepts Guide.
     */
    if ((b & 0x0030u) == 0x0030u) {
        btns |= PROSPERO_PAD_BTN_PS;
    } else {
        if (b & 0x0010u) { btns |= PROSPERO_PAD_BTN_OPTIONS; }
        if (b & 0x0020u) { btns |= PROSPERO_PAD_BTN_CREATE; }
    }

    if (b & 0x0040u) { btns |= PROSPERO_PAD_BTN_L3; }
    if (b & 0x0080u) { btns |= PROSPERO_PAD_BTN_R3; }
    if (b & 0x0100u) { btns |= PROSPERO_PAD_BTN_L1; }
    if (b & 0x0200u) { btns |= PROSPERO_PAD_BTN_R1; }
    if (b & 0x0400u) { btns |= PROSPERO_PAD_BTN_PS; } /* Xbox Guide (Ex) */
    if (b & 0x1000u) { btns |= PROSPERO_PAD_BTN_CROSS; }    /* A -> Cross */
    if (b & 0x2000u) { btns |= PROSPERO_PAD_BTN_CIRCLE; }   /* B -> Circle */
    if (b & 0x4000u) { btns |= PROSPERO_PAD_BTN_SQUARE; }   /* X -> Square */
    if (b & 0x8000u) { btns |= PROSPERO_PAD_BTN_TRIANGLE; } /* Y -> Triangle */

    if (xi->left_trigger >= 30u) {
        btns |= PROSPERO_PAD_BTN_L2;
    }
    if (xi->right_trigger >= 30u) {
        btns |= PROSPERO_PAD_BTN_R2;
    }

    out->buttons = btns;
    out->l2 = xi->left_trigger;
    out->r2 = xi->right_trigger;
    out->lx = xinput_axis_to_u8(xi->thumb_lx, false);
    out->ly = xinput_axis_to_u8(xi->thumb_ly, true);
    out->rx = xinput_axis_to_u8(xi->thumb_rx, false);
    out->ry = xinput_axis_to_u8(xi->thumb_ry, true);
}
