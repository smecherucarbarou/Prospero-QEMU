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
 * No SBL firmware executes here. The model answers a narrow transport and
 * configuration subset, keyless one-shot SHA and a wall-clock query, and
 * fails every other request.  It implements no authentication service: it
 * approves no executable, grants no identity or activation state, and
 * produces no keys, signatures or decrypted data.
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
 *     to spawned modules fail unless listed here. No firmware runs.
 *   channel A cmd 6 to issued service 80021001: bounded keyless one-shot
 *     SHA using QCryptoHash; streaming/HMAC/SHA-3 remain unsupported.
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
#include "crypto/hash.h"
#include "migration/vmstate.h"

#define SBL_DONE    1u
#define SBL_ERROR   2u
#define SBL_LOG_MAX 256

static unsigned sbl_logged;

/* Routing tokens are not process credentials. */
typedef struct SblService {
    uint64_t handle;
    bool sha;
    bool srtc;
    bool exited;
} SblService;

#define SBL_SCANOUT_REGIONS 5

typedef struct SblScanout {
    bool open;
    uint64_t base, size;
} SblScanout;

struct ProsperoSblMigration {
    SblService services[256];
    SblScanout scanout[SBL_SCANOUT_REGIONS];
    uint32_t spawned;
};

static ProsperoSblMigration sbl_state;

ProsperoSblMigration *prospero_sbl_migration(void)
{
    return &sbl_state;
}

static SblService *sbl_service_find(uint64_t handle)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(sbl_state.services); i++) {
        if (handle && sbl_state.services[i].handle == handle) {
            return &sbl_state.services[i];
        }
    }
    return NULL;
}

static bool sbl_ram_range(uint64_t pa, uint64_t length, bool write);

bool prospero_sbl_scanout_region(unsigned index, uint64_t *base,
                                 uint64_t *size)
{
    if (index >= SBL_SCANOUT_REGIONS || !sbl_state.scanout[index].open) {
        return false;
    }
    *base = sbl_state.scanout[index].base;
    *size = sbl_state.scanout[index].size;
    return true;
}

/*
 * Channel A SysMail requests this file answers; false otherwise.
 * Service 2 commands (payload u16 command at +0x18):
 *   0x01 / 0x02 map/unmap a protected memory window, accepted;
 *   0x0a / 0x0b open/close a display scanout region, recorded;
 *   0x11 / 0x12 sceSblMp1Enable/DisableErrorDetection (sendMp1Cmd
 *        80a89670/80a89720, qlen 8): the PSP asks MP1 to (stop) report
 *        hardware errors; no MP1 error reporting is modelled, accepted.
 */
static bool sbl_sysmail(uint64_t pa)
{
    uint8_t m[0x38] = { 0 };
    uint32_t idx;
    uint64_t base, size;
    uint16_t qlen, op;
    Object *hv = prospero_hv_get();

    if (!sbl_ram_range(pa, 0x18, true) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           m, 0x18) != MEMTX_OK) {
        return false;
    }
    qlen = lduw_le_p(m + 4);
    uint16_t rlen = lduw_le_p(m + 6);
    /* Native sceSblServiceSysMailSend bounds each payload to 0x200.
     * Validate the complete transaction before publishing or reaping state. */
    if (qlen < 2 || qlen > 0x200 || rlen > 0x200 ||
        !sbl_ram_range(pa, 0x18 + MAX(qlen, rlen), true) ||
        address_space_read(&address_space_memory, pa + 0x18,
                           MEMTXATTRS_UNSPECIFIED, m + 0x18,
                           MIN(qlen, sizeof(m) - 0x18)) != MEMTX_OK) {
        return false;
    }
    op = lduw_le_p(m + 0x18);
    if (ldl_le_p(m) != 5) {
        return false;
    }
    if (ldq_le_p(m + 0x10) == 1 && ldq_le_p(m + 0x18) == 1 &&
        qlen == 0x10 && lduw_le_p(m + 6) == 0) {
        /* 07.00 sceSblServiceWaitForExit (807b6150): service 1, two
         * qwords {1, routing_handle}, no reply payload. The module unload
         * path (80581b90) sends 0xffff first and waits here only on success.
         * Reap only a service whose implemented backend actually exited;
         * an issued token alone never proves exit or firmware readiness. */
        SblService *service = sbl_service_find(ldq_le_p(m + 0x20));
        if (!service || !service->exited) {
            return false;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE reap exited service "
                      "handle=0x%" PRIx64 "\n", service->handle);
        memset(service, 0, sizeof(*service));
        return true;
    }
    if (ldq_le_p(m + 0x10) == 1 && op == 0 && qlen == 0x28 &&
        lduw_le_p(m + 6) == 8 && !ldq_le_p(m + 0x18) &&
        !ldq_le_p(m + 0x20) && !ldq_le_p(m + 0x28)) {
        /*
         * Service 1 command 0: sceSblServiceSpawn (807b5e80) of a secure
         * module resident in the PSP, named by an 8-character id at +0x30
         * (no image is passed: the image fields are 0).  The reply is a
         * u64 routing handle; this model does not execute the module. Every
         * request to such a service requires its own implementation. This
         * registration does not authenticate code or authorize a process.
         */
        char name[9] = { 0 };
        unsigned slot;
        for (slot = 0; slot < G_N_ELEMENTS(sbl_state.services); slot++) {
            if (!sbl_state.services[slot].handle) {
                break;
            }
        }
        if (slot == G_N_ELEMENTS(sbl_state.services)) {
            return false;
        }
        uint64_t handle = 0x1000ULL + sbl_state.spawned++;
        uint16_t reply_len = 8;

        sbl_state.services[slot].handle = handle;
        sbl_state.services[slot].sha = !memcmp(m + 0x30, "80021001", 8);
        sbl_state.services[slot].srtc = !memcmp(m + 0x30, "8002100D", 8);
        memcpy(name, m + 0x30, 8);
        for (int i = 0; i < 8; i++) {
            if (!g_ascii_isprint(name[i])) {
                name[i] = '.';
            }
        }
        address_space_write(&address_space_memory, pa + 6,
                            MEMTXATTRS_UNSPECIFIED, &reply_len, 2);
        stq_le_p(m, handle);
        address_space_write(&address_space_memory, pa + 0x18,
                            MEMTXATTRS_UNSPECIFIED, m, 8);
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE spawn secure module %s "
                      "-> handle 0x%" PRIx64 " (routing only, no firmware "
                      "authentication)\n", name, handle);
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
    case 0x01:
        /*
         * SecReg(map TMR), 13.20 tmrMap (0xca8faa): service 2, op 1, qlen 0x20
         * { u16 op=1, pad[6], u32 id, u32 0, u64 base, u64 size }, rlen 0.
         * Configures a PSP TMR protection window (no crypto/auth/keys), like
         * case 0x0a (DCN scanout region).
         */
        if (qlen != 0x20) {
            break;
        }
        idx = ldl_le_p(m + 0x20);
        base = ldq_le_p(m + 0x28);
        size = ldq_le_p(m + 0x30);
        if (idx >= PROSPERO_TMR_SLOTS || !size || ((base | size) & 0xfff)) {
            break;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE SecReg map TMR %u: 0x%"
                      PRIx64 " + 0x%" PRIx64 "\n", idx, base, size);
        return true;
    case 0x02:
        /*
         * SecReg(unmap TMR), 13.20 tmrUnmap (0xca9110): service 2, op 2,
         * qlen 0x0c { u16 op=2, pad[6], u32 id }, rlen 0.
         */
        if (qlen != 0x0c) {
            break;
        }
        idx = ldl_le_p(m + 0x20);
        if (idx >= PROSPERO_TMR_SLOTS) {
            break;
        }
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE SecReg unmap TMR %u\n",
                      idx);
        return true;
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
        sbl_state.scanout[idx].open = true;
        sbl_state.scanout[idx].base = base;
        sbl_state.scanout[idx].size = size;
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE DCN scanout region %u: 0x%"
                      PRIx64 " + 0x%" PRIx64 "\n", idx, base, size);
        return true;
    case 0x0b:
        /* sceSblDcnCloseScanOutRegion (kernel file 0xca9ca0): qlen 0x0c,
         * u16 op, u32 region index (0..5) at +8, no reply payload. */
        if (qlen != 0x0c) {
            break;
        }
        idx = ldl_le_p(m + 0x20);
        if (idx >= SBL_SCANOUT_REGIONS) {
            break;
        }
        sbl_state.scanout[idx] = (SblScanout) { 0 };
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE DCN scanout region %u "
                      "closed\n", idx);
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
    /* A refused message may not even be in RAM: never write to a device. */
    if (sbl_ram_range(pa, 0x14, true)) {
        address_space_write(&address_space_memory, pa + 0x10,
                            MEMTXATTRS_UNSPECIFIED, &status, 4);
    }
    return ok;
}

void prospero_sbl_reset(void)
{
    memset(sbl_state.services, 0, sizeof(sbl_state.services));
    memset(sbl_state.scanout, 0, sizeof(sbl_state.scanout));
    /* Keep the token counter monotonic so pre-reset tokens stay invalid. */
}

static int sbl_post_load(void *opaque, int version_id)
{
    ProsperoSblMigration *s = opaque;

    for (unsigned i = 0; i < ARRAY_SIZE(s->services); i++) {
        SblService *service = &s->services[i];

        if ((service->sha && service->srtc) ||
            (!service->handle &&
             (service->sha || service->srtc || service->exited)) ||
            (service->handle && (service->handle < 0x1000 ||
                                 service->handle - 0x1000 >= s->spawned))) {
            return -EINVAL;
        }
        for (unsigned j = 0; service->handle && j < i; j++) {
            if (s->services[j].handle == service->handle) {
                return -EINVAL;
            }
        }
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->scanout); i++) {
        SblScanout *scanout = &s->scanout[i];

        if (scanout->open && (!scanout->size ||
                              ((scanout->base | scanout->size) & 0xfff))) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_sbl_service = {
    .name = "prospero-sbl/service",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(handle, SblService),
        VMSTATE_BOOL(sha, SblService),
        VMSTATE_BOOL(srtc, SblService),
        VMSTATE_BOOL(exited, SblService),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_sbl_scanout = {
    .name = "prospero-sbl/scanout",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(open, SblScanout),
        VMSTATE_UINT64(base, SblScanout),
        VMSTATE_UINT64(size, SblScanout),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_prospero_sbl = {
    .name = "prospero-sbl",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sbl_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(spawned, ProsperoSblMigration),
        VMSTATE_STRUCT_ARRAY(services, ProsperoSblMigration, 256, 1,
                             vmstate_sbl_service, SblService),
        VMSTATE_STRUCT_ARRAY(scanout, ProsperoSblMigration, SBL_SCANOUT_REGIONS,
                             1, vmstate_sbl_scanout, SblScanout),
        VMSTATE_END_OF_LIST()
    },
};

/* Service mailboxes must never read or write device MMIO as data. */
static bool sbl_ram_range(uint64_t pa, uint64_t length, bool write)
{
    MemoryRegionSection section;
    bool ok;

    if (!pa || !length || length > UINT64_MAX - pa) {
        return false;
    }
    section = memory_region_find(get_system_memory(), pa, length);
    ok = section.mr && memory_region_is_ram(section.mr) &&
         !memory_region_is_ram_device(section.mr) &&
         (!write || !memory_region_is_rom(section.mr)) &&
         int128_ge(section.size, int128_make64(length));
    if (section.mr) {
        memory_region_unref(section.mr);
    }
    return ok;
}

static uint32_t sbl_service_exit(uint64_t pa)
{
    uint8_t msg[0x98];
    uint32_t status = 0;
    SblService *service;
    uint64_t handle;

    if (!sbl_ram_range(pa, sizeof(msg), true) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           msg, sizeof(msg)) != MEMTX_OK ||
        ldl_le_p(msg) != 6 || lduw_le_p(msg + 4) != 0x80 ||
        lduw_le_p(msg + 6) != 0x80 || ldq_le_p(msg + 0x18) != 0xffff) {
        return 0;
    }
    handle = ldq_le_p(msg + 0x10);
    service = sbl_service_find(handle);
    if (!service || service->exited || !service->srtc) {
        return 0;
    }
    for (unsigned i = 0x20; i < sizeof(msg); i++) {
        if (msg[i]) {
            return 0;
        }
    }
    service->exited = true;
    address_space_write(&address_space_memory, pa + 0x10,
                        MEMTXATTRS_UNSPECIFIED, &status, 4);
    address_space_write(&address_space_memory, pa + 0x1c,
                        MEMTXATTRS_UNSPECIFIED, &status, 4);
    qemu_log_mask(LOG_UNIMP, "prospero-sbl: HLE SRTC routing exit "
                  "handle=0x%" PRIx64 "\n", handle);
    return SBL_DONE | PROSPERO_SBL_REPLY;
}

/*
 * Secure RTC service ("8002100D", kernel /dev/sbl_srtc ioctl 0x40105305 at
 * 0xffffffff80718820):
 *   cmd 1 (qlen=0x80, rlen=0x80): returns status=0 at payload+4 (pa+0x1c) and
 *   Unix epoch seconds (>= 0x4effa200, 2012-01-01 UTC) at payload+8 (pa+0x20).
 */
static uint32_t srtc_hle_handle(uint64_t pa)
{
    uint8_t msg[0x98];
    uint32_t status = 0;
    uint64_t handle, now;
    SblService *service;

    if (!sbl_ram_range(pa, sizeof(msg), true) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           msg, sizeof(msg)) != MEMTX_OK ||
        ldl_le_p(msg) != 6 || lduw_le_p(msg + 4) != 0x80 ||
        lduw_le_p(msg + 6) != 0x80 || ldq_le_p(msg + 0x18) != 1) {
        return 0;
    }
    handle = ldq_le_p(msg + 0x10);
    service = sbl_service_find(handle);
    if (!service || service->exited || !service->srtc) {
        return 0;
    }
    now = (uint64_t)time(NULL);
    if (now < 0x4effa200ULL) {
        now = 0x67000000ULL;
    }
    address_space_write(&address_space_memory, pa + 0x10,
                        MEMTXATTRS_UNSPECIFIED, &status, 4);
    address_space_write(&address_space_memory, pa + 0x1c,
                        MEMTXATTRS_UNSPECIFIED, &status, 4);
    stq_le_p(msg, now);
    address_space_write(&address_space_memory, pa + 0x20,
                        MEMTXATTRS_UNSPECIFIED, msg, 8);
    return SBL_DONE | PROSPERO_SBL_REPLY;
}

static uint32_t sha_hle_handle(uint64_t pa)
{
    static const QCryptoHashAlgo algorithms[] = {
        QCRYPTO_HASH_ALGO_SHA1, QCRYPTO_HASH_ALGO_SHA224,
        QCRYPTO_HASH_ALGO_SHA256, QCRYPTO_HASH_ALGO_SHA384,
        QCRYPTO_HASH_ALGO_SHA512,
    };
    uint8_t msg[0x98], chunk[4096], digest[64], reversed[64];
    uint64_t handle, state, input;
    uint32_t length;
    unsigned algorithm;
    bool service = false;
    g_autoptr(QCryptoHash) hash = NULL;
    size_t digest_len;
    uint8_t *digest_ptr = digest;

    if (!sbl_ram_range(pa, sizeof(msg), true) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           msg, sizeof(msg)) != MEMTX_OK) {
        return 0;
    }
    handle = ldq_le_p(msg + 0x10);
    for (unsigned i = 0; i < G_N_ELEMENTS(sbl_state.services); i++) {
        if (handle && sbl_state.services[i].handle == handle && sbl_state.services[i].sha) {
            service = true;
            break;
        }
    }
    if (!service || ldl_le_p(msg) != 6 || lduw_le_p(msg + 4) != 0x80 ||
        lduw_le_p(msg + 6) != 0x80 || ldq_le_p(msg + 0x18) != 3 ||
        msg[0x20] != 3 || msg[0x22] || msg[0x23] ||
        ldl_le_p(msg + 0x24) || ldq_le_p(msg + 0x48)) {
        return 0;
    }
    algorithm = msg[0x21];
    length = ldl_le_p(msg + 0x28);
    state = ldq_le_p(msg + 0x38);
    input = ldq_le_p(msg + 0x40);
    if (algorithm >= G_N_ELEMENTS(algorithms) || length > 16 * 1024 * 1024 ||
        ldq_le_p(msg + 0x30) != (uint64_t)length * 8 ||
        !qcrypto_hash_supports(algorithms[algorithm])) {
        return 0;
    }
    digest_len = qcrypto_hash_digest_len(algorithms[algorithm]);
    if (!sbl_ram_range(state, digest_len, true) ||
        (length && !sbl_ram_range(input, length, false))) {
        return 0;
    }
    hash = qcrypto_hash_new(algorithms[algorithm], NULL);
    if (!hash) {
        return 0;
    }
    for (uint32_t offset = 0; offset < length; ) {
        size_t n = MIN(sizeof(chunk), length - offset);
        if (address_space_read(&address_space_memory, input + offset,
                               MEMTXATTRS_UNSPECIFIED, chunk, n) != MEMTX_OK ||
            qcrypto_hash_update(hash, chunk, n, NULL) < 0) {
            return 0;
        }
        offset += n;
    }
    if (qcrypto_hash_finalize_bytes(hash, &digest_ptr, &digest_len, NULL) < 0) {
        return 0;
    }
    /* Native 809eb762 reverses the returned byte sequence into canonical
     * digest order. Do not confuse this scratch representation with a SELF
     * signature, authentication result, or process authorization record. */
    for (size_t i = 0; i < digest_len; i++) {
        reversed[i] = digest[digest_len - 1 - i];
    }
    if (address_space_write(&address_space_memory, state, MEMTXATTRS_UNSPECIFIED,
                            reversed, digest_len) != MEMTX_OK) {
        return 0;
    }
    memset(msg + 0x10, 0, 4);
    memset(msg + 0x1c, 0, 4);
    address_space_write(&address_space_memory, pa + 0x10, MEMTXATTRS_UNSPECIFIED, msg + 0x10, 4);
    address_space_write(&address_space_memory, pa + 0x1c, MEMTXATTRS_UNSPECIFIED, msg + 0x1c, 4);
    static unsigned logged;
    if (logged++ < 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-sbl: SHA one-shot algo=%u bytes=%u "
                      "input=0x%" PRIx64 " output=0x%" PRIx64 " digest-bytes=%zu\n",
                      algorithm, length, input, state, digest_len);
    }
    return SBL_DONE | PROSPERO_SBL_REPLY;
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
    if (channel == 0 && cmd == 6) {
        uint32_t r = sbl_service_exit(pa);
        if (!r) {
            r = srtc_hle_handle(pa);
        }
        if (!r) {
            r = sha_hle_handle(pa);
        }
        if (r) {
            return r;
        }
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
