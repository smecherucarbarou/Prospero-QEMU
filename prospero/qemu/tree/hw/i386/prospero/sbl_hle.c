/*
 * Prospero SBL service front end: EXPERIMENTAL high-level emulation.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The 07.00 kernel's "sbl" driver talks to the PSP's SBL firmware through
 * two doorbells in PSP BAR2 (evidence: 8066fc50, sceSblDriverSendMsgPol
 * 806704a0):
 *
 *   channel A  +0x568/+0x56c buffer PA, +0x564 = cmd << 8
 *   channel B  +0x550/+0x554 message PA, +0x54c = cmd << 8   (polled)
 *
 * The host spins on bit 0 (done) of the doorbell; bit 1 means the
 * firmware failed the request (the driver returns -EIO).  A channel-B
 * message is a 0x18-byte header (u32 function, u16 qlen, u16 rlen, u64,
 * i32 status at +0x10) followed by qlen bytes of query; the firmware
 * writes status (negative = error), rlen and the reply over it.
 *
 * No SBL firmware is available.  This file answers only requests whose
 * effect is fully known and that carry no cryptographic or authentication
 * meaning, and FAILS every other request (done + error), so that the
 * kernel takes its own error paths.  It never produces keys, signatures,
 * decrypted data or authentication results.
 *
 * Answered (experimental, not verified against hardware):
 *   channel A cmd 2 "connect SBL" (80671480): the host passes its shared
 *     region; the driver then requires header status +0x8010 == 0, which
 *     the host itself cleared.  Completed without touching the region, so
 *     the boot magic stays empty and the kernel prints its own "SBL boot
 *     magic mismatch" notice.
 *   channel A cmd 5 "SysMail send" (sceSblServiceSysMailSend 807b6090:
 *     header u32 5, u16 qlen, u16 rlen, u64 0, u64 service; payload after
 *     0x18), service 2, payload command 0xa = dcnOpenScanOutRegion
 *     (80e5d270: u16 0xa, u32 index <= 4, u32 0, u64 base, u64 size, both
 *     page aligned).  On hardware the SBL firmware makes the region
 *     readable to the display controller; this is a memory-access
 *     configuration with no cryptographic or authentication content.  The
 *     region is recorded (prospero_sbl_scanout_region) and the request
 *     completed without error; commands 0x11/0x12 (MP1 error detection
 *     on/off) and 0x16 (MP4 syshub TLB load) are accepted (see
 *     sbl_sysmail).
 *   channel A cmd 5, service 1 command 0 "spawn" of a PSP-resident secure
 *     module: answered with a service handle (lifecycle only).  Requests
 *     to spawned modules (e.g. the authentication manager) are failed:
 *     no secure module is emulated, no authentication is reported.
 * Channel A requests are answered asynchronously on hardware: the reply
 * is written over the request in its 0x800-byte slot of the shared region
 * (u32 status at +0x10, tag at +8 kept, rlen at +6) and its address is
 * posted at PSP +0x55c/+0x560 with an interrupt (ISR 80671240, task
 * 80671960, SysMail handler 80993cf0 matching the tag).
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qemu/bswap.h"
#include "hw/i386/prospero.h"

#define SBL_DONE    1u
#define SBL_ERROR   2u
#define SBL_LOG_MAX 256

static unsigned sbl_logged;
static unsigned sbl_spawned;

#define SBL_SCANOUT_REGIONS 5
static struct {
    bool open;
    uint64_t base, size;
} sbl_scanout[SBL_SCANOUT_REGIONS];

bool prospero_sbl_scanout_region(unsigned index, uint64_t *base,
                                 uint64_t *size)
{
    if (index >= SBL_SCANOUT_REGIONS || !sbl_scanout[index].open) {
        return false;
    }
    *base = sbl_scanout[index].base;
    *size = sbl_scanout[index].size;
    return true;
}

/*
 * Channel A SysMail requests this file answers; false otherwise.
 * Service 2 commands (payload u16 command at +0x18):
 *   0x0a dcnOpenScanOutRegion (qlen 0x20), recorded;
 *   0x11 / 0x12 sceSblMp1Enable/DisableErrorDetection (sendMp1Cmd
 *        80a89670/80a89720, qlen 8): the PSP asks MP1 to (stop) report
 *        hardware errors; no MP1 error reporting is modelled, accepted.
 */
static bool sbl_sysmail(uint64_t pa)
{
    uint8_t m[0x38];
    uint32_t idx;
    uint64_t base, size;
    uint16_t qlen, op;
    Object *hv = prospero_hv_get();

    if (address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           m, sizeof(m)) != MEMTX_OK) {
        return false;
    }
    qlen = lduw_le_p(m + 4);
    op = lduw_le_p(m + 0x18);
    if (ldl_le_p(m) != 5) {
        return false;
    }
    if (ldq_le_p(m + 0x10) == 1 && op == 0 && qlen == 0x28 &&
        lduw_le_p(m + 6) == 8 && !ldq_le_p(m + 0x18) &&
        !ldq_le_p(m + 0x20) && !ldq_le_p(m + 0x28)) {
        /*
         * Service 1 command 0: sceSblServiceSpawn (807b5e80) of a secure
         * module resident in the PSP, named by an 8-character id at +0x30
         * (no image is passed: the image fields are 0).  The reply is a
         * u64 service handle.  This only starts the module's service; every
         * request later sent to such a service fails here (no secure module
         * exists), so nothing is ever authenticated or decrypted.
         */
        char name[9] = { 0 };
        uint64_t handle = 0x1000 + sbl_spawned++;
        uint16_t rlen = 8;

        memcpy(name, m + 0x30, 8);
        for (int i = 0; i < 8; i++) {
            if (!g_ascii_isprint(name[i])) {
                name[i] = '.';
            }
        }
        address_space_write(&address_space_memory, pa + 6,
                            MEMTXATTRS_UNSPECIFIED, &rlen, 2);
        stq_le_p(m, handle);
        address_space_write(&address_space_memory, pa + 0x18,
                            MEMTXATTRS_UNSPECIFIED, m, 8);
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE spawn secure module %s "
                      "-> handle 0x%" PRIx64 " (its requests are not "
                      "emulated)\n", name, handle);
        return true;
    }
    if (ldq_le_p(m + 0x10) != 2) {
        if (hv) {
            prospero_hv_note_blocker(hv, "SBL SysMail to service 0x%" PRIx64
                                     " command 0x%x not emulated",
                                     ldq_le_p(m + 0x10), op);
        }
        return false;
    }
    switch (op) {
    case 0x0a:
        if (qlen != 0x20) {
            break;
        }
        idx = ldl_le_p(m + 0x20);
        base = ldq_le_p(m + 0x28);
        size = ldq_le_p(m + 0x30);
        if (idx >= SBL_SCANOUT_REGIONS || !size || ((base | size) & 0xfff)) {
            break;
        }
        sbl_scanout[idx].open = true;
        sbl_scanout[idx].base = base;
        sbl_scanout[idx].size = size;
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE DCN scanout region %u: 0x%"
                      PRIx64 " + 0x%" PRIx64 "\n", idx, base, size);
        return true;
    case 0x16:
        /*
         * sceSblMp4SyshubSetTlbs (80dddb00): payload u16 0x16, u32 count
         * at +8 (<= 15), count 32-byte syshub TLB entries from +0xc;
         * qlen = 0xc + 32 * count, reply rlen must be 0.  On hardware the
         * PSP loads these into the MP4 system-hub address translation
         * (which system memory the MP4 may reach): a memory-access
         * configuration like dcnOpenScanOutRegion, with no cryptographic
         * or authentication content.  The MP4 model has no syshub MMU, so
         * the entries are logged and accepted.
         */
        {
            uint32_t n = ldl_le_p(m + 0x20);
            uint8_t e[32];

            if (n == 0 || n > 15 || qlen != 0xc + 32 * n) {
                break;
            }
            for (uint32_t i = 0; i < n; i++) {
                if (address_space_read(&address_space_memory,
                                       pa + 0x24 + 32 * i,
                                       MEMTXATTRS_UNSPECIFIED, e,
                                       sizeof(e)) != MEMTX_OK) {
                    return false;
                }
                qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE MP4 syshub TLB "
                              "%u: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                              i, ldl_le_p(e), ldl_le_p(e + 4), ldl_le_p(e + 8),
                              ldl_le_p(e + 12), ldl_le_p(e + 16),
                              ldl_le_p(e + 20), ldl_le_p(e + 24),
                              ldl_le_p(e + 28));
            }
            stw_le_p(m, 0);         /* reply rlen 0 */
            address_space_write(&address_space_memory, pa + 6,
                                MEMTXATTRS_UNSPECIFIED, m, 2);
            return true;
        }
    case 0x11:
    case 0x12:
        if (qlen != 8) {
            break;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE MP1 error detection %s\n",
                      op == 0x11 ? "enable" : "disable");
        return true;
    }
    if (hv) {
        prospero_hv_note_blocker(hv, "SBL SysMail service 2 command 0x%x "
                                 "(qlen %u) not emulated", op, qlen);
    }
    return false;
}

static void sbl_log_message(unsigned channel, uint32_t cmd, uint64_t pa)
{
    uint8_t h[0x58];
    GString *g;

    if (sbl_logged >= SBL_LOG_MAX) {
        return;
    }
    sbl_logged++;
    g = g_string_new(NULL);
    if (address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           h, sizeof(h)) == MEMTX_OK) {
        for (int i = 0; i < sizeof(h); i++) {
            g_string_append_printf(g, "%02x%s", h[i], (i % 8 == 7) ? " " : "");
        }
    }
    qemu_log_mask(LOG_UNIMP, "prospero-sbl: channel %c cmd 0x%02x msg 0x%"
                  PRIx64 ": %s\n", channel ? 'B' : 'A', cmd, pa, g->str);
    g_string_free(g, true);
}

/*
 * C2P mailbox command 0x79, sceSblDriverSendMsgAnytime (806701d0): the
 * same SysMail message (u32 5, u16 qlen, u16 rlen, u64, u64 service,
 * payload at +0x18) is copied to shared region +0x10000 and handed to the
 * PSP synchronously; on completion the kernel reads an i32 status at
 * +0x10 (negative = error, returned to the caller) and rlen at +6.
 * Requests sbl_sysmail answers get status 0; all others are completed
 * with status -5 (EIO), an explicit "not emulated" failure, instead of
 * being left in the mailbox (which made every later 0x79 "Mbox Is Busy").
 */
bool prospero_sbl_sysmail_sync(uint64_t pa)
{
    int32_t status;
    bool ok;

    sbl_log_message(0, 0x79, pa);
    ok = sbl_sysmail(pa);
    status = ok ? 0 : -5;
    address_space_write(&address_space_memory, pa + 0x10,
                        MEMTXATTRS_UNSPECIFIED, &status, 4);
    return ok;
}

uint32_t prospero_sbl_doorbell(unsigned channel, uint32_t cmd, uint64_t pa)
{
    Object *hv = prospero_hv_get();

    sbl_log_message(channel, cmd, pa);
    if (channel == 0 && cmd == 2) {
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE connect (shared region "
                      "0x%" PRIx64 ")\n", pa);
        return SBL_DONE;
    }
    if (channel == 0 && cmd == 5 && sbl_sysmail(pa)) {
        uint32_t status = 0;

        address_space_write(&address_space_memory, pa + 0x10,
                            MEMTXATTRS_UNSPECIFIED, &status, 4);
        return SBL_DONE | PROSPERO_SBL_REPLY;
    }
    if (channel == 1) {
        uint8_t hdr[0x18];

        if (address_space_read(&address_space_memory, pa,
                               MEMTXATTRS_UNSPECIFIED, hdr,
                               sizeof(hdr)) == MEMTX_OK) {
            uint32_t fn = ldl_le_p(hdr);

            qemu_log_mask(LOG_UNIMP, "prospero-sbl: function 0x%x qlen %u "
                          "rlen %u: not emulated, failed\n", fn,
                          lduw_le_p(hdr + 4), lduw_le_p(hdr + 6));
            if (hv) {
                prospero_hv_note_blocker(hv, "SBL function 0x%x failed (no SBL "
                                         "firmware)", fn);
            }
        }
        return SBL_DONE | SBL_ERROR;
    }
    if (hv) {
        prospero_hv_note_blocker(hv, "SBL channel A command 0x%02x failed (no "
                                 "SBL firmware)", cmd);
    }
    return SBL_DONE | SBL_ERROR;
}
