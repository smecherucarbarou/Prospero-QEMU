/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

static __attribute__((noinline)) const char *block_dev_candidate(int idx)
{
    const char *p = 0;
    if (idx == 0) { p = "/dev/da0"; __asm__ volatile("" : "+r"(p)); }
    else if (idx == 1) { p = "/dev/da1"; __asm__ volatile("" : "+r"(p)); }
    else if (idx == 2) { p = "/dev/ssd0"; __asm__ volatile("" : "+r"(p)); }
    return p;
}

int omsc_storage_discover(omsc_context_t *ctx)
{
    int fd = -1;
    const char *chosen = 0;

    omsc_log_info("Polling block devices (/dev/da0, /dev/da1, /dev/ssd0)...");
    for (int attempt = 0; attempt < 60; attempt++) {
        for (int d = 0; d < 3; d++) {
            const char *dn = block_dev_candidate(d);
            fd = (int)omsc_sys6(SYS_OPEN, (int64_t)dn, O_RDONLY, 0, 0, 0, 0);
            if (fd >= 0) {
                chosen = dn;
                break;
            }
        }
        if (fd >= 0) {
            break;
        }
        if ((attempt % 10) == 0) {
            omsc_puts("[OpenMiniSysCore] storage wait attempt=");
            omsc_put_dec(attempt);
            omsc_puts("\n");
        }
        omsc_sleep_ms(200);
    }

    if (fd < 0 || !chosen) {
        ctx->stage_status[STAGE_STORAGE_PROBE] = STAGE_STATUS_FAILED;
        omsc_log_stage("storage_probe", "failed", -1);
        return -1;
    }

    omsc_scpy(ctx->block_dev, chosen, sizeof(ctx->block_dev));
    ctx->block_fd = fd;

    uint8_t sec[512];
    int64_t nr = omsc_sys6(SYS_READ, fd, (int64_t)sec, sizeof(sec), 0, 0, 0);
    omsc_sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    ctx->block_fd = -1;

    if (nr < 512) {
        ctx->stage_status[STAGE_STORAGE_PROBE] = STAGE_STATUS_FAILED;
        omsc_log_stage("storage_probe", "read_failed", nr);
        return -1;
    }

    uint64_t sig = ((uint64_t)sec[510] << 8) | sec[511];
    char oem[9];
    for (int i = 0; i < 8; i++) {
        oem[i] = (char)sec[3 + i];
    }
    oem[8] = '\0';

    omsc_puts("[OpenMiniSysCore] block=");
    omsc_puts(ctx->block_dev);
    omsc_puts(" sector0=");
    omsc_put_dec(nr);
    omsc_puts(" sig=");
    omsc_put_hex(sig);
    omsc_puts(" oem=");
    omsc_puts(oem);
    omsc_puts("\n");

    if (sig != 0x55aa) {
        ctx->stage_status[STAGE_STORAGE_PROBE] = STAGE_STATUS_DEGRADED;
        omsc_log_stage("storage_probe", "bad_sig", (int64_t)sig);
        return -1;
    }

    ctx->stage_status[STAGE_STORAGE_PROBE] = STAGE_STATUS_OK;
    omsc_log_stage("storage_probe", "ok", 0);
    return 0;
}

#if OMSC_EXPERIMENTAL_NSID1
/* Sony 7.00 set_upper.self prepare_nsid1, 2b5b6..2b8b8, and the
 * matching libSceFsInternalForVsh implementation at 5c5c6..5c8c8:
 * probe the disk, create through its native control device on ENOENT,
 * reopen and query the kernel's actual media size. No layout is supplied
 * by this launcher. Original mini-syscore's protected body is unavailable;
 * putting this operation after A53IO enable and before SysCore is our
 * explicit startup-order experiment. No partition/bank switch is performed. */
static int omsc_nsid1_prepare(void)
{
    int fd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/dev/ssd0", O_RDONLY, 0, 0, 0, 0);
    if (fd < 0 && omsc_errno() == ENOENT) {
        fd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/dev/nsid1.ctl", O_RDONLY, 0, 0, 0, 0);
        omsc_log_stage("experimental_nsid1_open", fd < 0 ? "failed" : "ok",
                       fd < 0 ? omsc_errno() : fd);
        if (fd < 0) return -1;
        int64_t result = omsc_sys6(SYS_IOCTL, fd, 0x20003102UL, 0, 0, 0, 0);
        int error = result < 0 ? omsc_errno() : 0;
        omsc_sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
        omsc_log_stage("experimental_nsid1_create", result < 0 ? "failed" : "ok", error);
        if (result != 0) return -1;
        fd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/dev/ssd0", O_RDONLY, 0, 0, 0, 0);
    }
    if (fd < 0) {
        omsc_log_stage("experimental_ssd_open", "failed", omsc_errno());
        return -1;
    }
    uint64_t bytes = 0;
    int64_t result = omsc_sys6(SYS_IOCTL, fd, 0x40086481UL, (int64_t)&bytes, 0, 0, 0);
    int error = result < 0 ? omsc_errno() : 0;
    omsc_sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
    omsc_log_stage("experimental_ssd_media_size", result < 0 ? "failed" : "ok", error);
    if (result == 0) {
        omsc_puts("[OpenMiniSysCore] native SSD media bytes=");
        omsc_put_hex(bytes);
        omsc_puts("\n");
    }
    return result == 0 && bytes != 0 ? 0 : -1;
}
#endif

int omsc_a53io_probe(omsc_context_t *ctx)
{
#if OMSC_EXPERIMENTAL_NAND
    uint32_t flags = 0;
    int fd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/dev/a53io", O_RDWR, 0, 0, 0, 0);
    ctx->a53io_open_ret = fd;
    omsc_log_stage("experimental_a53io_open", fd < 0 ? "failed" : "ok",
                   fd < 0 ? omsc_errno() : fd);
    if (fd < 0) return -1;
    int64_t result = omsc_sys6(SYS_IOCTL, fd, A53IO_IOCTL_OPEN_NAND_ACCESS,
                               (int64_t)&flags, 0, 0, 0);
    ctx->a53io_ioctl_ret = result;
    omsc_log_stage("experimental_nand_open", result < 0 ? "failed" : "ok",
                   result < 0 ? omsc_errno() : result);
    if (result == 0) {
        flags = 0;
        result = omsc_sys6(SYS_IOCTL, fd, A53IO_IOCTL_ENABLE_CTRLR,
                           (int64_t)&flags, 0, 0, 0);
        omsc_log_stage("experimental_a53io_enable", result < 0 ? "failed" : "ok",
                       result < 0 ? omsc_errno() : result);
    }
    omsc_sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
#if OMSC_EXPERIMENTAL_NSID1
    if (result == 0) result = omsc_nsid1_prepare();
#endif
    ctx->stage_status[STAGE_A53IO_PROBE] = result == 0 ? STAGE_STATUS_OK : STAGE_STATUS_FAILED;
    return result == 0 ? 0 : -1;
#else
    /* Confirmed at baseline 2e41947: paid=0 is rejected by a53io_ioctl.
     * Record prior evidence explicitly; do not claim a fresh ioctl result. */
    ctx->a53io_open_ret = -1;
    ctx->a53io_ioctl_ret = -1;
    ctx->stage_status[STAGE_A53IO_PROBE] = STAGE_STATUS_AUTH_BLOCKED;
    omsc_log_stage("a53io_enable", "known_auth_blocked_not_retried", EPERM);
    return -1;
#endif
}
