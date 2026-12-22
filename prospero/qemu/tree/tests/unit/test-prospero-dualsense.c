/*
 * Unit tests for the Prospero virtual DualSense HID protocol, keyboard
 * mapping, external-pad merge, and scripted button playback (prospero_pad.c).
 *
 * Built and run by scripts/run-unit-tests.py, not by meson.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "../../hw/i386/prospero/prospero_pad.h"

static void test_pad_state_defaults(void)
{
    ProsperoPadState st;

    memset(&st, 0x55, sizeof(st));
    prospero_pad_state_init(&st);
    g_assert_cmpuint(st.lx, ==, 0x80);
    g_assert_cmpuint(st.ly, ==, 0x80);
    g_assert_cmpuint(st.rx, ==, 0x80);
    g_assert_cmpuint(st.ry, ==, 0x80);
    g_assert_cmpuint(st.l2, ==, 0);
    g_assert_cmpuint(st.r2, ==, 0);
    g_assert_cmpuint(st.buttons, ==, 0);
    g_assert_cmpuint(prospero_pad_dpad_hat(st.buttons), ==, 8);
}

static void test_pad_dpad_hat(void)
{
    g_assert_cmpuint(prospero_pad_dpad_hat(0), ==, 8);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_UP), ==, 0);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_UP |
                                           PROSPERO_PAD_DPAD_RIGHT), ==, 1);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_RIGHT), ==, 2);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_DOWN |
                                           PROSPERO_PAD_DPAD_RIGHT), ==, 3);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_DOWN), ==, 4);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_DOWN |
                                           PROSPERO_PAD_DPAD_LEFT), ==, 5);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_LEFT), ==, 6);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_UP |
                                           PROSPERO_PAD_DPAD_LEFT), ==, 7);
    /* Opposite directions cancel cleanly. */
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_UP |
                                           PROSPERO_PAD_DPAD_DOWN), ==, 8);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_LEFT |
                                           PROSPERO_PAD_DPAD_RIGHT), ==, 8);
    g_assert_cmpuint(prospero_pad_dpad_hat(PROSPERO_PAD_DPAD_UP |
                                           PROSPERO_PAD_DPAD_DOWN |
                                           PROSPERO_PAD_DPAD_RIGHT), ==, 2);
}

static void test_dualsense_input_report_layout(void)
{
    ProsperoPadState st;
    uint8_t rep[PROSPERO_DUALSENSE_INPUT_LEN];
    size_t n;

    prospero_pad_state_init(&st);
    st.lx = 0x10;
    st.ly = 0x20;
    st.rx = 0x30;
    st.ry = 0x40;
    st.l2 = 0xaa;
    st.r2 = 0xbb;
    st.buttons = PROSPERO_PAD_DPAD_DOWN | PROSPERO_PAD_BTN_CROSS |
                 PROSPERO_PAD_BTN_R1 | PROSPERO_PAD_BTN_OPTIONS |
                 PROSPERO_PAD_BTN_PS | PROSPERO_PAD_BTN_MUTE;

    n = prospero_dualsense_build_input_report(&st, 0x37, 0x11223344u, rep);
    g_assert_cmpuint(n, ==, PROSPERO_DUALSENSE_INPUT_LEN);
    g_assert_cmpuint(rep[0], ==, 0x01);
    g_assert_cmpuint(rep[1], ==, 0x10);
    g_assert_cmpuint(rep[2], ==, 0x20);
    g_assert_cmpuint(rep[3], ==, 0x30);
    g_assert_cmpuint(rep[4], ==, 0x40);
    g_assert_cmpuint(rep[5], ==, 0xaa);
    g_assert_cmpuint(rep[6], ==, 0xbb);
    g_assert_cmpuint(rep[7], ==, 0x37);
    /* Byte 8: hat=4 (down) | Cross(0x20) = 0x24 */
    g_assert_cmpuint(rep[8], ==, 0x24);
    /* Byte 9: R1(0x02) | L2_btn(0x04) | R2_btn(0x08) | Options(0x20) = 0x2e */
    g_assert_cmpuint(rep[9], ==, 0x2e);
    /* Byte 10: PS(0x01) | Mute(0x04) = 0x05 */
    g_assert_cmpuint(rep[10], ==, 0x05);
    /* Timestamp little-endian at bytes 12..15 */
    g_assert_cmpuint(rep[12], ==, 0x44);
    g_assert_cmpuint(rep[13], ==, 0x33);
    g_assert_cmpuint(rep[14], ==, 0x22);
    g_assert_cmpuint(rep[15], ==, 0x11);
    /* Accel Y = +8192 (0x2000 LE) at bytes 24..25 */
    g_assert_cmpuint(rep[24], ==, 0x00);
    g_assert_cmpuint(rep[25], ==, 0x20);
    /* Touch points inactive (bit 7 set) */
    g_assert_cmpuint(rep[33] & 0x80, ==, 0x80);
    g_assert_cmpuint(rep[37] & 0x80, ==, 0x80);
    /* Battery charging status present */
    g_assert_cmpuint(rep[53] & 0x10, ==, 0x10);
}

static void test_dualsense_feature_reports(void)
{
    uint8_t buf[64];
    const uint8_t host_mac[6] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    size_t n;

    /* Feature 0x05: IMU calibration (41 bytes, non-zero ranges) */
    n = prospero_dualsense_build_feature_report(0x05, host_mac, buf, sizeof(buf));
    g_assert_cmpuint(n, ==, PROSPERO_DUALSENSE_FEAT_CALIB_LEN);
    g_assert_cmpuint(buf[0], ==, 0x05);
    /* gyro_speed_plus (offset 19..20) and gyro_speed_minus (21..22) non-zero */
    g_assert_cmpuint((uint16_t)(buf[19] | (buf[20] << 8)), >, 0);
    g_assert_cmpuint((uint16_t)(buf[21] | (buf[22] << 8)), >, 0);

    /* Feature 0x09: Device + Host BT MAC (20 bytes) */
    n = prospero_dualsense_build_feature_report(0x09, host_mac, buf, sizeof(buf));
    g_assert_cmpuint(n, ==, PROSPERO_DUALSENSE_FEAT_MAC_LEN);
    g_assert_cmpuint(buf[0], ==, 0x09);
    g_assert_cmpmem(&buf[10], 6, host_mac, 6);

    /* Feature 0x20: Firmware/Hardware version (64 bytes) */
    n = prospero_dualsense_build_feature_report(0x20, host_mac, buf, sizeof(buf));
    g_assert_cmpuint(n, ==, PROSPERO_DUALSENSE_FEAT_FW_LEN);
    g_assert_cmpuint(buf[0], ==, 0x20);
    /* main_fw_version at offset 28..31 non-zero */
    g_assert_cmpuint((uint32_t)buf[28] | ((uint32_t)buf[29] << 8) |
                     ((uint32_t)buf[30] << 16) | ((uint32_t)buf[31] << 24),
                     >, 0);

    /* Unknown Feature ID fails closed (returns 0) */
    n = prospero_dualsense_build_feature_report(0xf1, host_mac, buf, sizeof(buf));
    g_assert_cmpuint(n, ==, 0);

    /* Feature 0x80/0x81 hardware serial query (cmd=0x01, subcmd=0x13) */
    n = prospero_dualsense_build_test_reply(0x01, 0x13, buf, sizeof(buf));
    g_assert_cmpuint(n, ==, 64);
    g_assert_cmpuint(buf[0], ==, 0x81);
    g_assert_cmpuint(buf[1], ==, 0x01);
    g_assert_cmpuint(buf[2], ==, 0x13);
    g_assert_cmpuint(buf[3], ==, 0x02);
    g_assert_cmpuint(buf[4], ==, 'F');
    /* Unknown test cmd fails closed (returns 0) */
    g_assert_cmpuint(prospero_dualsense_build_test_reply(0x99, 0x01, buf, sizeof(buf)), ==, 0);
}

static void test_dualsense_rdesc(void)
{
    const uint8_t *r = prospero_dualsense_hid_rdesc;

    /* Generic Desktop (0x05 0x01), Game Pad (0x09 0x05), Collection App */
    g_assert_cmpuint(r[0], ==, 0x05);
    g_assert_cmpuint(r[1], ==, 0x01);
    g_assert_cmpuint(r[2], ==, 0x09);
    g_assert_cmpuint(r[3], ==, 0x05);
    g_assert_cmpuint(r[4], ==, 0xa1);
    g_assert_cmpuint(r[5], ==, 0x01);
    /* Ends with End Collection */
    g_assert_cmpuint(r[PROSPERO_DUALSENSE_RDESC_LEN - 1], ==, 0xc0);
}

static void test_kbd_mapping(void)
{
    ProsperoPadKbdState kbd;
    ProsperoPadState st;

    memset(&kbd, 0, sizeof(kbd));
    prospero_pad_state_init(&st);

    /* Aliased PS keys: Home + P both pressed, releasing Home keeps PS active */
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_HOME, true, &st));
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_PS, !=, 0);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_P, true, &st));
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_HOME, false, &st));
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_PS, !=, 0);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_P, false, &st));
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_PS, ==, 0);

    /* WASD left stick + opposite cancellation */
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_W, true, &st));
    g_assert_cmpuint(st.ly, ==, 0x00);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_D, true, &st));
    g_assert_cmpuint(st.lx, ==, 0xff);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_A, true, &st));
    g_assert_cmpuint(st.lx, ==, 0x80);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_W, false, &st));
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_A, false, &st));
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_D, false, &st));
    g_assert_cmpuint(st.lx, ==, 0x80);
    g_assert_cmpuint(st.ly, ==, 0x80);

    /* Cross (Enter/Z), Circle (Esc/X), Triggers (1/3) */
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_RET, true, &st));
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_CROSS, !=, 0);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_1, true, &st));
    g_assert_cmpuint(st.l2, ==, 0xff);
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_L2, !=, 0);
    g_assert_true(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_1, false, &st));
    g_assert_cmpuint(st.l2, ==, 0x00);
    g_assert_cmpuint(st.buttons & PROSPERO_PAD_BTN_L2, ==, 0);

    /* Unmapped key returns false */
    g_assert_false(prospero_pad_kbd_apply_key(&kbd, Q_KEY_CODE_F9, true, &st));
}

static void test_pad_merge_external(void)
{
    ProsperoPadState kbd, xbox, merged;

    prospero_pad_state_init(&kbd);
    prospero_pad_state_init(&xbox);
    kbd.buttons = PROSPERO_PAD_BTN_CROSS;
    xbox.buttons = PROSPERO_PAD_BTN_PS;
    xbox.lx = 0x20;
    xbox.r2 = 0xc0;

    prospero_pad_merge(&kbd, &xbox, &merged);
    g_assert_cmpuint(merged.buttons, ==,
                     PROSPERO_PAD_BTN_CROSS | PROSPERO_PAD_BTN_PS);
    g_assert_cmpuint(merged.lx, ==, 0x20);
    g_assert_cmpuint(merged.ly, ==, 0x80);
    g_assert_cmpuint(merged.r2, ==, 0xc0);
}

static void test_pad_script_parser(void)
{
    ProsperoPadScriptStep steps[8];
    ProsperoPadState st;
    int n;

    n = prospero_pad_script_parse("975:ps:500,1010:cross:400,1020:down:300",
                                  steps, G_N_ELEMENTS(steps));
    g_assert_cmpint(n, ==, 3);
    g_assert_cmpint(steps[0].start_ms, ==, 975000);
    g_assert_cmpint(steps[0].end_ms, ==, 975500);
    g_assert_cmpuint(steps[0].buttons, ==, PROSPERO_PAD_BTN_PS);
    g_assert_cmpuint(steps[1].buttons, ==, PROSPERO_PAD_BTN_CROSS);
    g_assert_cmpuint(steps[2].buttons, ==, PROSPERO_PAD_DPAD_DOWN);

    prospero_pad_script_eval(steps, (size_t)n, 974999, &st);
    g_assert_cmpuint(st.buttons, ==, 0);
    prospero_pad_script_eval(steps, (size_t)n, 975200, &st);
    g_assert_cmpuint(st.buttons, ==, PROSPERO_PAD_BTN_PS);
    prospero_pad_script_eval(steps, (size_t)n, 975500, &st);
    g_assert_cmpuint(st.buttons, ==, 0);

    /* Invalid spec returns -1 */
    g_assert_cmpint(prospero_pad_script_parse("bad:spec", steps, 8), ==, -1);
}

static void test_xinput_mapping(void)
{
    ProsperoXInputGamepad xi = { 0 };
    ProsperoPadState st;

    /* Neutral + deadzone sticks -> centered 0x80, zero buttons */
    xi.thumb_lx = 3000;
    xi.thumb_ly = -3000;
    xi.thumb_rx = -4095;
    xi.thumb_ry = 4095;
    prospero_pad_from_xinput(&xi, &st);
    g_assert_cmpuint(st.buttons, ==, 0);
    g_assert_cmpuint(st.lx, ==, 0x80);
    g_assert_cmpuint(st.ly, ==, 0x80);
    g_assert_cmpuint(st.rx, ==, 0x80);
    g_assert_cmpuint(st.ry, ==, 0x80);
    g_assert_cmpuint(st.l2, ==, 0);
    g_assert_cmpuint(st.r2, ==, 0);

    /* Face buttons A/B/X/Y, bumpers LB/RB, triggers, D-Pad, L3/R3 */
    memset(&xi, 0, sizeof(xi));
    xi.buttons = 0x1000u | 0x2000u | 0x4000u | 0x8000u |
                 0x0100u | 0x0200u | 0x0040u | 0x0080u |
                 0x0001u | 0x0008u; /* A B X Y LB RB L3 R3 Up Right */
    xi.left_trigger = 200;
    xi.right_trigger = 10; /* below digital threshold 30 */
    xi.thumb_lx = -32768;  /* full left -> 0x00 */
    xi.thumb_ly = 32767;   /* full up (XInput +Y) -> 0x00 (DualSense up) */
    xi.thumb_rx = 32767;   /* full right -> 0xff */
    xi.thumb_ry = -32768;  /* full down (XInput -Y) -> 0xff (DualSense down) */
    prospero_pad_from_xinput(&xi, &st);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_CROSS) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_CIRCLE) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_SQUARE) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_TRIANGLE) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_L1) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_R1) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_L2) != 0);
    g_assert_false((st.buttons & PROSPERO_PAD_BTN_R2) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_L3) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_BTN_R3) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_DPAD_UP) != 0);
    g_assert_true((st.buttons & PROSPERO_PAD_DPAD_RIGHT) != 0);
    g_assert_cmpuint(st.l2, ==, 200);
    g_assert_cmpuint(st.r2, ==, 10);
    g_assert_cmpuint(st.lx, ==, 0x00);
    g_assert_cmpuint(st.ly, ==, 0x00);
    g_assert_cmpuint(st.rx, ==, 0xff);
    g_assert_cmpuint(st.ry, ==, 0xff);

    /* Back alone -> Create; Start alone -> Options */
    memset(&xi, 0, sizeof(xi));
    xi.buttons = 0x0020u;
    prospero_pad_from_xinput(&xi, &st);
    g_assert_cmpuint(st.buttons, ==, PROSPERO_PAD_BTN_CREATE);

    xi.buttons = 0x0010u;
    prospero_pad_from_xinput(&xi, &st);
    g_assert_cmpuint(st.buttons, ==, PROSPERO_PAD_BTN_OPTIONS);

    /* Back + Start combo -> PS button (without Create/Options) */
    xi.buttons = 0x0010u | 0x0020u;
    prospero_pad_from_xinput(&xi, &st);
    g_assert_cmpuint(st.buttons, ==, PROSPERO_PAD_BTN_PS);

    /* Xbox Guide button (0x0400 via XInputGetStateEx) -> PS button */
    xi.buttons = 0x0400u;
    prospero_pad_from_xinput(&xi, &st);
    g_assert_cmpuint(st.buttons, ==, PROSPERO_PAD_BTN_PS);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/dualsense/defaults", test_pad_state_defaults);
    g_test_add_func("/prospero/dualsense/dpad_hat", test_pad_dpad_hat);
    g_test_add_func("/prospero/dualsense/input_report",
                    test_dualsense_input_report_layout);
    g_test_add_func("/prospero/dualsense/feature_reports",
                    test_dualsense_feature_reports);
    g_test_add_func("/prospero/dualsense/rdesc", test_dualsense_rdesc);
    g_test_add_func("/prospero/dualsense/kbd_mapping", test_kbd_mapping);
    g_test_add_func("/prospero/dualsense/merge_external",
                    test_pad_merge_external);
    g_test_add_func("/prospero/dualsense/script_parser",
                    test_pad_script_parser);
    g_test_add_func("/prospero/dualsense/xinput_mapping",
                    test_xinput_mapping);
    return g_test_run();
}
