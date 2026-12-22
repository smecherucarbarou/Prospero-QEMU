/*
 * Windows XInput host controller poller for the Prospero virtual DualSense.
 * Dynamically loads xinput1_4.dll / xinput1_3.dll / xinput9_1_0.dll at
 * runtime so no extra link library is required.  Uses ordinal 100
 * (XInputGetStateEx) when available so the Xbox Guide button maps directly
 * to the PS button.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "prospero_xinput.h"

#ifdef _WIN32
#include <windows.h>

typedef struct ProsperoWinXInputGamepad {
    uint16_t wButtons;
    uint8_t bLeftTrigger;
    uint8_t bRightTrigger;
    int16_t sThumbLX;
    int16_t sThumbLY;
    int16_t sThumbRX;
    int16_t sThumbRY;
} ProsperoWinXInputGamepad;

typedef struct ProsperoWinXInputState {
    uint32_t dwPacketNumber;
    ProsperoWinXInputGamepad Gamepad;
} ProsperoWinXInputState;

typedef uint32_t (WINAPI *ProsperoXInputGetStateFn)(
    uint32_t dwUserIndex, ProsperoWinXInputState *pState);

static bool xinput_loaded;
static ProsperoXInputGetStateFn xinput_get_state;
static bool xinput_has_guide;
static int xinput_active_slot = -1;
static int64_t xinput_last_scan_ms;

static void xinput_init_once(void)
{
    static const char *const dlls[] = {
        "xinput1_4.dll",
        "xinput1_3.dll",
        "xinput9_1_0.dll",
    };

    if (xinput_loaded) {
        return;
    }
    xinput_loaded = true;

    for (size_t i = 0; i < G_N_ELEMENTS(dlls); i++) {
        HMODULE mod = LoadLibraryA(dlls[i]);
        FARPROC fn;

        if (!mod) {
            continue;
        }
        /* Ordinal 100 = XInputGetStateEx (same ABI, includes Guide 0x0400). */
        fn = GetProcAddress(mod, (LPCSTR)(uintptr_t)100);
        if (fn) {
            xinput_get_state = (ProsperoXInputGetStateFn)(void *)fn;
            xinput_has_guide = true;
            qemu_log("prospero-xinput: loaded %s (XInputGetStateEx; Xbox Guide "
                     "button enabled)\n", dlls[i]);
            return;
        }
        fn = GetProcAddress(mod, "XInputGetState");
        if (fn) {
            xinput_get_state = (ProsperoXInputGetStateFn)(void *)fn;
            xinput_has_guide = false;
            qemu_log("prospero-xinput: loaded %s (XInputGetState; use "
                     "View+Menu for PS button)\n", dlls[i]);
            return;
        }
        FreeLibrary(mod);
    }
    qemu_log("prospero-xinput: no XInput DLL available\n");
}

static void xinput_convert(const ProsperoWinXInputGamepad *raw,
                           ProsperoPadState *out)
{
    ProsperoXInputGamepad xi = {
        .buttons       = raw->wButtons,
        .left_trigger  = raw->bLeftTrigger,
        .right_trigger = raw->bRightTrigger,
        .thumb_lx      = raw->sThumbLX,
        .thumb_ly      = raw->sThumbLY,
        .thumb_rx      = raw->sThumbRX,
        .thumb_ry      = raw->sThumbRY,
    };
    prospero_pad_from_xinput(&xi, out);
}

bool prospero_xinput_poll(ProsperoPadState *out)
{
    ProsperoWinXInputState st;
    int64_t now_ms;

    prospero_pad_state_init(out);
    xinput_init_once();
    if (!xinput_get_state) {
        return false;
    }

    if (xinput_active_slot >= 0) {
        memset(&st, 0, sizeof(st));
        if (xinput_get_state((uint32_t)xinput_active_slot, &st) == 0u) {
            xinput_convert(&st.Gamepad, out);
            return true;
        }
        qemu_log("prospero-xinput: controller disconnected from slot %d\n",
                 xinput_active_slot);
        xinput_active_slot = -1;
        xinput_last_scan_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        return false;
    }

    /* Probe empty slots slowly (~1.5 s) to avoid driver stall on absent pads. */
    now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (xinput_last_scan_ms != 0 && (now_ms - xinput_last_scan_ms) < 1500) {
        return false;
    }
    xinput_last_scan_ms = now_ms;

    for (uint32_t slot = 0; slot < 4u; slot++) {
        memset(&st, 0, sizeof(st));
        if (xinput_get_state(slot, &st) == 0u) {
            xinput_active_slot = (int)slot;
            qemu_log("prospero-xinput: Xbox controller connected on slot %u "
                     "(guide=%s, View+Menu=PS)\n",
                     slot, xinput_has_guide ? "yes" : "no");
            xinput_convert(&st.Gamepad, out);
            return true;
        }
    }
    return false;
}

#else

bool prospero_xinput_poll(ProsperoPadState *out)
{
    prospero_pad_state_init(out);
    return false;
}

#endif
