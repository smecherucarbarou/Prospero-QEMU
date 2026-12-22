/*
 * Prospero virtual DualSense (054c:0ce6) controller state, HID report
 * formatting, keyboard mapping, and scripted-input helpers.
 *
 * Designed as a clean input abstraction so multiple host backends (QEMU
 * keyboard, automated test scripts, and future Windows XInput / Xbox One S
 * controllers) all feed the same ProsperoPadState into the USB HID device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_I386_PROSPERO_PAD_H
#define HW_I386_PROSPERO_PAD_H

#include "qemu/osdep.h"
#include "qapi/qapi-types-ui.h"

typedef enum ProsperoPadButton {
    PROSPERO_PAD_BTN_SQUARE   = 1u << 0,
    PROSPERO_PAD_BTN_CROSS    = 1u << 1,
    PROSPERO_PAD_BTN_CIRCLE   = 1u << 2,
    PROSPERO_PAD_BTN_TRIANGLE = 1u << 3,
    PROSPERO_PAD_BTN_L1       = 1u << 4,
    PROSPERO_PAD_BTN_R1       = 1u << 5,
    PROSPERO_PAD_BTN_L2       = 1u << 6,
    PROSPERO_PAD_BTN_R2       = 1u << 7,
    PROSPERO_PAD_BTN_CREATE   = 1u << 8,
    PROSPERO_PAD_BTN_OPTIONS  = 1u << 9,
    PROSPERO_PAD_BTN_L3       = 1u << 10,
    PROSPERO_PAD_BTN_R3       = 1u << 11,
    PROSPERO_PAD_BTN_PS       = 1u << 12,
    PROSPERO_PAD_BTN_TOUCHPAD = 1u << 13,
    PROSPERO_PAD_BTN_MUTE     = 1u << 14,
    PROSPERO_PAD_DPAD_UP      = 1u << 16,
    PROSPERO_PAD_DPAD_DOWN    = 1u << 17,
    PROSPERO_PAD_DPAD_LEFT    = 1u << 18,
    PROSPERO_PAD_DPAD_RIGHT   = 1u << 19,
} ProsperoPadButton;

/* Unified controller snapshot (host backend -> USB DualSense). */
typedef struct ProsperoPadState {
    uint8_t lx;        /* 0..255, center 0x80 */
    uint8_t ly;        /* 0..255, center 0x80 */
    uint8_t rx;        /* 0..255, center 0x80 */
    uint8_t ry;        /* 0..255, center 0x80 */
    uint8_t l2;        /* 0..255, rest 0x00 */
    uint8_t r2;        /* 0..255, rest 0x00 */
    uint32_t buttons;  /* ProsperoPadButton bitmask */
} ProsperoPadState;

/* Tracks currently held host keys so aliased keys release cleanly. */
typedef struct ProsperoPadKbdState {
    uint32_t held_mask;
    uint32_t held_ps_keys;      /* bit0=Home, bit1=P, bit2=F12 */
    uint32_t held_cross_keys;   /* bit0=Z, bit1=Ret, bit2=KP_Enter */
    uint32_t held_circle_keys;  /* bit0=X, bit1=Backspace, bit2=Esc */
    uint32_t held_create_keys;  /* bit0=Tab, bit1=F1 */
    uint32_t held_options_keys; /* bit0=Space, bit1=F2 */
    uint8_t held_lstick;        /* bit0=W, bit1=S, bit2=A, bit3=D */
    uint8_t held_rstick;        /* bit0=I, bit1=K, bit2=J, bit3=L */
} ProsperoPadKbdState;

typedef struct ProsperoPadScriptStep {
    int64_t start_ms;   /* wall-clock offset from device realize */
    int64_t end_ms;     /* start_ms + duration_ms */
    uint32_t buttons;   /* ProsperoPadButton bitmask */
} ProsperoPadScriptStep;

/*
 * Platform-independent snapshot matching Windows XINPUT_GAMEPAD layout.
 * Bitmasks follow XINPUT_GAMEPAD_* constants, plus bit 10 (0x0400) for the
 * Xbox Guide button exposed by XInputGetStateEx (ordinal 100).
 */
typedef struct ProsperoXInputGamepad {
    uint16_t buttons;
    uint8_t left_trigger;
    uint8_t right_trigger;
    int16_t thumb_lx;
    int16_t thumb_ly;
    int16_t thumb_rx;
    int16_t thumb_ry;
} ProsperoXInputGamepad;

#define PROSPERO_DUALSENSE_VID            0x054cu
#define PROSPERO_DUALSENSE_PID            0x0ce6u
#define PROSPERO_DUALSENSE_INPUT_LEN      64u
#define PROSPERO_DUALSENSE_FEAT_CALIB_LEN 41u
#define PROSPERO_DUALSENSE_FEAT_MAC_LEN   20u
#define PROSPERO_DUALSENSE_FEAT_FW_LEN    64u
#define PROSPERO_DUALSENSE_RDESC_LEN      230u
#define PROSPERO_PAD_SCRIPT_MAX_STEPS     64u

extern const uint8_t prospero_dualsense_hid_rdesc[PROSPERO_DUALSENSE_RDESC_LEN];

void prospero_pad_state_init(ProsperoPadState *st);
uint8_t prospero_pad_dpad_hat(uint32_t buttons);
void prospero_pad_merge(const ProsperoPadState *a, const ProsperoPadState *b,
                        ProsperoPadState *out);

bool prospero_pad_kbd_apply_key(ProsperoPadKbdState *kbd, QKeyCode qcode,
                                bool down, ProsperoPadState *out_state);

size_t prospero_dualsense_build_input_report(const ProsperoPadState *st,
                                             uint8_t seq, uint32_t sensor_ts,
                                             uint8_t out[PROSPERO_DUALSENSE_INPUT_LEN]);

size_t prospero_dualsense_build_feature_report(uint8_t report_id,
                                               const uint8_t host_mac[6],
                                               uint8_t *out, size_t max_len);
size_t prospero_dualsense_build_test_reply(uint8_t cmd, uint8_t subcmd,
                                           uint8_t *out, size_t max_len);

int prospero_pad_script_parse(const char *spec, ProsperoPadScriptStep *steps,
                              size_t max_steps);
void prospero_pad_script_eval(const ProsperoPadScriptStep *steps, size_t nsteps,
                              int64_t elapsed_ms, ProsperoPadState *out);
void prospero_pad_from_xinput(const ProsperoXInputGamepad *xi,
                              ProsperoPadState *out);

/*
 * External controller hook (e.g. future Windows XInput / Xbox One S backend).
 * Thread-safe snapshot updated by an external poller and merged with keyboard
 * input inside the USB DualSense device.
 */
void prospero_pad_set_external_state(const ProsperoPadState *st);

#endif
