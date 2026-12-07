/* SPDX-License-Identifier: MIT */
/* Optional native-kernel interface exercise. Independently authored; not Sony
 * AvControl policy, a modeset completion, a sink observation, or a VSH frame.
 * Original 7.00 av_control handlers: 804cc870, 804cc3c0, 808537d0.
 */
#include "openminisyscore.h"

typedef struct { uint32_t word[0x98 / 4]; } native_timing;
typedef struct {
    uint32_t port, pad;
    uint64_t timing;
    uint32_t format, flags, selector, packing;
} timing_request;
_Static_assert(sizeof(native_timing) == 0x98, "7.00 nested copyin size");
_Static_assert(sizeof(timing_request) == 32, "7.00 outer ioctl envelope");

static void text(const char *s)
{
    omsc_sys6(SYS_WRITE, 1, (int64_t)(uintptr_t)s, omsc_slen(s), 0, 0, 0);
}

static void decimal(unsigned value)
{
    char buffer[12], reverse[12];
    unsigned n = 0;
    do { reverse[n++] = '0' + value % 10; value /= 10; } while (value);
    for (unsigned i = 0; i < n; ++i) buffer[i] = reverse[n-i-1];
    omsc_sys6(SYS_WRITE, 1, (int64_t)(uintptr_t)buffer, n, 0, 0, 0);
}

static int invoke(int fd, uint32_t command, void *arg, const char *name)
{
    int64_t result = omsc_sys6(SYS_IOCTL, fd, command, (int64_t)(uintptr_t)arg, 0, 0, 0);
    int error = result < 0 ? omsc_errno() : 0;
    text("[OpenAvControl display probe] ");
    text(name); text(" errno="); decimal(error); text("\n");
    return error;
}

void openav_display_probe(int fd)
{
    /* Explicit virtual test profile: CEA 1080p60 geometry, sync-origin
     * coordinates and count-minus-one totals used by the native register
     * writer. This is not a captured Sony policy or an attached sink claim.
     * The remaining recovered optional flag/MSA fields are zero.
     */
    native_timing timing = {{0}};
    timing.word[1] = 2199;
    timing.word[2] = 2112; timing.word[3] = 192;
    timing.word[5] = 44;
    timing.word[6] = 1124;
    timing.word[7] = 1121; timing.word[8] = 41;
    timing.word[10] = 5;
    timing.word[0x54 / 4] = 148500;   /* native mvid validator: kHz */
    timing.word[0x58 / 4] = 1485000;  /* native pixel clock: 100 Hz units */
    timing_request request = {0, 0, (uintptr_t)&timing, 0, 0, 0, 0};
    uint32_t control[2] = {2, 0};
    if (invoke(fd, 0xc0089a05, control, "invalid-port") != 22) return;
    control[0] = 0; control[1] = 1;
    if (invoke(fd, 0xc0089a05, control, "lock") != 0) return;
    timing.word[1] = 0;
    int invalid = invoke(fd, 0xc0209a07, &request, "invalid-timing");
    timing.word[1] = 2199;
    int programmed = invalid == 22 ? invoke(fd, 0xc0209a07, &request, "timing-152") : invalid;
    control[1] = 0;
    int unlocked = invoke(fd, 0xc0089a05, control, "unlock");
    if (programmed || unlocked) return;
    /* Report the real firmware-operation result. On failure, stop here; no
     * OTG activation, FINISH, shared snapshot or readiness publication follows.
     */
    uint32_t clock[2] = {0, 1485000};
    if (invoke(fd, 0xc0089a0d, clock, "pixel-clock")) return;
    control[1] = 1;
    invoke(fd, 0xc0089a01, control, "otg-enable");
    text("[OpenAvControl display probe] complete; no surface submitted\n");
}
