/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

int omsc_regmgr_init(omsc_context_t *ctx)
{
    uint32_t rm_err = 0;
    uint8_t rm_buf[16];
    omsc_mzero(rm_buf, sizeof(rm_buf));

    int64_t rm = omsc_sys6(SYS_REGMGR_CALL, 0x37, 0, (int64_t)&rm_err, (int64_t)rm_buf, 0, 0);
    ctx->regmgr_ret = rm;
    ctx->regmgr_err = rm_err;

    omsc_puts("[OpenMiniSysCore] sys_regmgr_call(0x37) ret=");
    omsc_put_dec(rm);
    omsc_puts(" err=");
    omsc_put_hex(rm_err);
    omsc_puts("\n");

    if (rm != 0 || rm_err != 0) {
        ctx->stage_status[STAGE_REGMGR_INIT] = STAGE_STATUS_FAILED;
        return -1;
    }

    ctx->stage_status[STAGE_REGMGR_INIT] = STAGE_STATUS_OK;
    return 0;
}
