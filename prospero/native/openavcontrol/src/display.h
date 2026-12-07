/* SPDX-License-Identifier: MIT */
#ifndef OPENAVCONTROL_DISPLAY_H
#define OPENAVCONTROL_DISPLAY_H

#include <stdint.h>

enum {
    OAV_EDID_BLOCK_SIZE = 128,
    OAV_RAW_EDID_SIZE = 0x201,
    OAV_SNAPSHOT_SIZE = 0x1da0,
    /* libSceAvSetting +2590 -> +fad0: view+988+40c, less the
     * 18-byte local-view header. The Type-C field at +d88 stays zero. */
    OAV_HDMI_CONNECTED_OFFSET = 0xd7c,
};

void openav_hdmi_edid(uint8_t edid[OAV_RAW_EDID_SIZE]);
int openav_program_sdr_mode(int av_fd, int dce_fd);
void openav_display_probe(int fd);

#endif
