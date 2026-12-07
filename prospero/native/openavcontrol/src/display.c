/* SPDX-License-Identifier: MIT */
/* One virtual SDR sink and independently authored native 7.00 ioctl caller. */
#include "openminisyscore.h"
#include "display.h"

enum {
    MODE_WIDTH = 1920, MODE_HEIGHT = 1080,
    MODE_HTOTAL = 2200, MODE_VTOTAL = 1125,
    MODE_PIXEL_CLOCK_KHZ = 148500,
};

typedef struct {
    uint32_t port, pad;
    uint64_t timing;
    uint32_t format, flags, selector, packing;
} timing_request;

typedef struct {
    uint32_t method, selector, reserved, size;
    uint64_t payload, flags;
} admin_request;

_Static_assert(sizeof(timing_request) == 0x20, "native timing envelope");
_Static_assert(sizeof(admin_request) == 0x20, "native DCE admin envelope");

void openav_hdmi_edid(uint8_t reply[OAV_RAW_EDID_SIZE])
{
    /* The API copies one count byte and up to four EDID blocks. The
     * virtual sink offers a single base block with one preferred DTD. */
    omsc_mzero(reply, OAV_RAW_EDID_SIZE);
    reply[0] = 1;
    uint8_t *edid = reply + 1;
    for (unsigned i = 1; i < 7; ++i) edid[i] = 0xff;
    const unsigned manufacturer = (15 << 10) | (1 << 5) | 22; /* OAV */
    edid[8] = manufacturer >> 8;
    edid[9] = manufacturer & 0xff;
    edid[10] = 1;
    edid[16] = 1;
    edid[17] = 36;
    edid[18] = 1;
    edid[19] = 4;
    edid[20] = 0xa2; /* digital, 8 bpc, HDMI-a */
    edid[21] = 53;
    edid[22] = 30;
    edid[23] = 120; /* gamma 2.2 */
    edid[24] = 0x06; /* sRGB and preferred timing */
    static const uint8_t srgb[10] = {0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
    omsc_mcpy(edid + 25, srgb, sizeof srgb);
    for (unsigned i = 38; i < 54; ++i) edid[i] = 1;

    uint8_t *dtd = edid + 54;
    unsigned clock = MODE_PIXEL_CLOCK_KHZ / 10;
    unsigned hblank = MODE_HTOTAL - MODE_WIDTH;
    unsigned vblank = MODE_VTOTAL - MODE_HEIGHT;
    dtd[0] = clock & 0xff;
    dtd[1] = clock >> 8;
    dtd[2] = MODE_WIDTH & 0xff;
    dtd[3] = hblank & 0xff;
    dtd[4] = ((MODE_WIDTH >> 8) << 4) | (hblank >> 8);
    dtd[5] = MODE_HEIGHT & 0xff;
    dtd[6] = vblank;
    dtd[7] = (MODE_HEIGHT >> 8) << 4;
    dtd[8] = 88;
    dtd[9] = 44;
    dtd[10] = (4 << 4) | 5;
    dtd[12] = 530 & 0xff;
    dtd[13] = 300 & 0xff;
    dtd[14] = ((530 >> 8) << 4) | (300 >> 8);
    dtd[17] = 0x1e; /* progressive, positive separate H/V sync */

    static const char name[] = "Prospero SDR\n";
    edid[75] = 0xfc;
    omsc_mcpy(edid + 77, name, sizeof(name) - 1);
    edid[93] = edid[111] = 0x10; /* unused descriptors */
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; ++i) sum += edid[i];
    edid[127] = (uint8_t)-sum;
}

static int invoke(int fd, uint32_t ioctl, void *record)
{
    int error = omsc_sys6(SYS_IOCTL, fd, ioctl,
                          (int64_t)(uintptr_t)record, 0, 0, 0) < 0 ? omsc_errno() : 0;
    char trace[] = "[OpenAvControl] SDR ioctl=00000000 errno=00000000\n";
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8; ++i) {
        unsigned shift = 28 - 4 * i;
        trace[26 + i] = digits[(ioctl >> shift) & 15];
        trace[41 + i] = digits[((uint32_t)error >> shift) & 15];
    }
    omsc_sys6(SYS_WRITE, 1, (int64_t)(uintptr_t)trace, sizeof trace - 1, 0, 0, 0);
    return error;
}

static int output_control(int fd, uint32_t ioctl, uint32_t value)
{
    uint32_t request[2] = {0, value}; /* HDMI main output */
    return invoke(fd, ioctl, request);
}

int openav_program_sdr_mode(int av_fd, int dce_fd)
{
    /* 84-byte START copyin: native 80a38a60 -> 804cf4d0.
     * Main HDMI, standard 1080p60 timing, RGB at 8 bits per channel.
     * The selected link configuration still needs a native replay. */
    static const uint32_t start_defaults[21] = {
        [3] = 8, [4] = MODE_PIXEL_CLOCK_KHZ / 10,
        [5] = MODE_HTOTAL - 1, [6] = MODE_VTOTAL - 1,
        [7] = MODE_WIDTH, [8] = MODE_HEIGHT, [11] = 1,
        [14] = 0x42700000, /* 60.0 as binary32 */
        [16] = 24, [17] = (3000u << 16) | (MODE_VTOTAL - MODE_HEIGHT - 4),
        [18] = 0x200,
    };
    static const uint32_t timing_defaults[0x98 / 4] = {
        [1] = MODE_HTOTAL - 1, [2] = 2112, [3] = 192, [5] = 44,
        [6] = MODE_VTOTAL - 1, [7] = 1121, [8] = 41, [10] = 5,
        [0x54 / 4] = MODE_PIXEL_CLOCK_KHZ, [0x58 / 4] = MODE_PIXEL_CLOCK_KHZ * 10,
    };
    /* Put copyin payloads on the stack. The freestanding packager drops
     * ELF relocations, so a pointer in a pooled request initializer can
     * otherwise become an unrelocated image-relative virtual address. */
    uint32_t start[21], timing[0x98 / 4];
    omsc_mcpy(start, start_defaults, sizeof start);
    omsc_mcpy(timing, timing_defaults, sizeof timing);
    admin_request request = {0x10, 0, 0, sizeof start, (uintptr_t)start, 0};
    timing_request program = {0, 0, (uintptr_t)timing, 0, 0, 0, 0};

    /* Reject a missing clock path before starting a DCE transaction. */
    int error = output_control(av_fd, 0xc0089a0d, MODE_PIXEL_CLOCK_KHZ * 10);
    if (error) return error;
    error = invoke(dce_fd, 0x80208218, &request);
    if (error) return error;

    error = output_control(av_fd, 0xc0089a02, 1); /* blank */
    if (!error) error = output_control(av_fd, 0xc0089a04, 1); /* double buffer */
    if (!error) error = output_control(av_fd, 0xc0089a05, 1); /* lock */
    int locked = !error;
    if (!error) error = invoke(av_fd, 0xc0209a07, &program);
    if (!error) error = output_control(av_fd, 0xc0089a01, 1); /* enable OTG */
    if (locked) {
        int unlocked = output_control(av_fd, 0xc0089a05, 0);
        if (!error) error = unlocked;
    }
    if (!error) error = output_control(av_fd, 0xc0089a02, 0);
    if (!error) {
        request = (admin_request){ .method = 0x11 };
        error = invoke(dce_fd, 0x80208218, &request);
    }
    if (error) {
        /* There is no recovered native abort request. Leave the failed
         * first mode blank and release the update lock. No FINISH is forged. */
        output_control(av_fd, 0xc0089a02, 1);
        output_control(av_fd, 0xc0089a01, 0);
    }
    return error;
}
