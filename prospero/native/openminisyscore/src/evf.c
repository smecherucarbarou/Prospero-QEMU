/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

int omsc_boot_evf_init(omsc_context_t *ctx)
{
    int64_t evf = omsc_sys6(SYS_EVF_CREATE,
                            (int64_t)"SceBootStatusFlags",
                            SCE_KERNEL_EVF_ATTR_PUBLIC | SCE_KERNEL_EVF_ATTR_TH_FIFO | SCE_KERNEL_EVF_ATTR_MULTI,
                            0, 0, 0, 0);
    if (evf < 0) {
        int create_err = omsc_errno();
        int64_t opened = omsc_sys6(SYS_EVF_OPEN, (int64_t)"SceBootStatusFlags", 0, 0, 0, 0, 0);
        if (opened >= 0) {
            ctx->evf_id = opened;
            ctx->stage_status[STAGE_BOOT_EVF] = STAGE_STATUS_OK;
            omsc_log_stage("boot_evf", "opened_existing", opened);
            return 0;
        }
        int open_err = omsc_errno();
        ctx->evf_id = evf;
        ctx->stage_status[STAGE_BOOT_EVF] = (create_err == EPERM)
                                                ? STAGE_STATUS_AUTH_BLOCKED
                                                : STAGE_STATUS_DEGRADED;
        omsc_puts("[OpenMiniSysCore] stage=boot_evf status=");
        omsc_puts((create_err == EPERM) ? "auth_blocked" : "unavailable");
        omsc_puts(" create_errno=");
        omsc_put_dec(create_err);
        omsc_puts(" open_errno=");
        omsc_put_dec(open_err);
        omsc_puts("\n");
        return -1;
    }

    ctx->evf_id = evf;
    ctx->stage_status[STAGE_BOOT_EVF] = STAGE_STATUS_OK;
    omsc_log_stage("boot_evf", "created", evf);
    return 0;
}

int omsc_boot_evf_signal(omsc_context_t *ctx, uint64_t bits)
{
    if (ctx->evf_id < 0 || bits == 0 || (bits & ~OMSC_CONFIRMED_BOOT_MASK)) {
        return -1;
    }
    int64_t r = omsc_sys6(SYS_EVF_SET, ctx->evf_id, (int64_t)bits, 0, 0, 0, 0);
    if (r < 0) {
        int err = omsc_errno();
        omsc_log_stage("boot_evf_set", "failed", err);
        return -1;
    }
    ctx->boot_flags_set |= bits;
    omsc_puts("[OpenMiniSysCore] stage=boot_evf_set bits=");
    omsc_put_hex(ctx->boot_flags_set);
    omsc_puts("\n");
    return 0;
}

int omsc_evf_cross_proc_selftest(void)
{
    int64_t evf = omsc_sys6(SYS_EVF_CREATE,
                            (int64_t)"OmscEvfTest",
                            SCE_KERNEL_EVF_ATTR_PUBLIC | SCE_KERNEL_EVF_ATTR_TH_FIFO | SCE_KERNEL_EVF_ATTR_MULTI,
                            0, 0, 0, 0);
    if (evf < 0) {
        omsc_log_stage("evf_selftest", "create_failed", omsc_errno());
        return -1;
    }

    uint64_t res = 0;
    int64_t tw = omsc_sys6(SYS_EVF_TRYWAIT, evf, 0x3,
                           SCE_KERNEL_EVF_WAITMODE_AND, (int64_t)&res, 0, 0);
    if (tw >= 0) {
        omsc_sys6(SYS_EVF_CLOSE, evf, 0, 0, 0, 0, 0);
        omsc_sys6(SYS_EVF_DELETE, (int64_t)"OmscEvfTest", 0, 0, 0, 0, 0);
        omsc_log_stage("evf_selftest", "unexpected_trywait_ok", tw);
        return -1;
    }

    int64_t cpid = omsc_sys6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    if (cpid < 0) {
        omsc_sys6(SYS_EVF_CLOSE, evf, 0, 0, 0, 0, 0);
        omsc_sys6(SYS_EVF_DELETE, (int64_t)"OmscEvfTest", 0, 0, 0, 0, 0);
        omsc_log_stage("evf_selftest", "fork_failed", omsc_errno());
        return -1;
    }

    if (cpid == 0) {
        int64_t cevf = omsc_sys6(SYS_EVF_OPEN, (int64_t)"OmscEvfTest", 0, 0, 0, 0, 0);
        if (cevf < 0) {
            omsc_sys6(SYS_EXIT, 2, 0, 0, 0, 0, 0);
        }
        if (omsc_sys6(SYS_EVF_SET, cevf, 0x1, 0, 0, 0, 0) < 0) {
            omsc_sys6(SYS_EVF_CLOSE, cevf, 0, 0, 0, 0, 0);
            omsc_sys6(SYS_EXIT, 3, 0, 0, 0, 0, 0);
        }
        uint64_t cres = 0;
        int64_t wr = -1;
        for (int i = 0; i < 50; i++) {
            wr = omsc_sys6(SYS_EVF_TRYWAIT, cevf, 0x2,
                           SCE_KERNEL_EVF_WAITMODE_AND | SCE_KERNEL_EVF_WAITMODE_CLEAR_PAT,
                           (int64_t)&cres, 0, 0);
            if (wr == 0 && (cres & 0x2)) {
                break;
            }
            omsc_sleep_ms(2);
        }
        omsc_sys6(SYS_EVF_CLOSE, cevf, 0, 0, 0, 0, 0);
        omsc_sys6(SYS_EXIT, (wr == 0 && (cres & 0x2)) ? 0 : 4, 0, 0, 0, 0, 0);
    }

    uint32_t ptout = 2000000U;
    int64_t pwr = omsc_sys6(SYS_EVF_WAIT, evf, 0x1,
                            SCE_KERNEL_EVF_WAITMODE_AND | SCE_KERNEL_EVF_WAITMODE_CLEAR_PAT,
                            (int64_t)&res, (int64_t)&ptout, 0);
    int64_t psr = omsc_sys6(SYS_EVF_SET, evf, 0x2, 0, 0, 0, 0);

    int status = -1;
    int64_t wp = omsc_sys6(SYS_WAIT4, cpid, (int64_t)&status, 0, 0, 0, 0);
    omsc_sys6(SYS_EVF_CLEAR, evf, ~0ULL, 0, 0, 0, 0);
    omsc_sys6(SYS_EVF_CLOSE, evf, 0, 0, 0, 0, 0);
    omsc_sys6(SYS_EVF_DELETE, (int64_t)"OmscEvfTest", 0, 0, 0, 0, 0);

    if (pwr == 0 && (res & 0x1) && psr == 0 && wp == cpid && status == 0) {
        omsc_log_stage("evf_selftest", "ok", 0);
        return 0;
    }
    omsc_log_stage("evf_selftest", "failed", status);
    return -1;
}
