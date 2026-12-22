/*
 * Host XInput (Xbox One S / Xbox 360 / Series) gamepad poller feeding the
 * Prospero virtual DualSense controller.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_I386_PROSPERO_XINPUT_H
#define HW_I386_PROSPERO_XINPUT_H

#include "prospero_pad.h"

/*
 * Poll the first connected host XInput controller (slots 0..3) and populate
 * *out with the mapped DualSense state.  Returns true while a controller is
 * connected, or false (with neutral *out) when no controller is available.
 */
bool prospero_xinput_poll(ProsperoPadState *out);

#endif
