/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

int omsc_console_init(omsc_context_t *ctx)
{
    int cfd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/dev/console", O_RDWR, 0, 0, 0, 0);
    if (cfd < 0) {
        ctx->stage_status[STAGE_CONSOLE] = STAGE_STATUS_FAILED;
        return -1;
    }

    omsc_sys6(SYS_DUP2, cfd, 0, 0, 0, 0, 0);
    omsc_sys6(SYS_DUP2, cfd, 1, 0, 0, 0, 0);
    omsc_sys6(SYS_DUP2, cfd, 2, 0, 0, 0, 0);
    if (cfd > 2) {
        omsc_sys6(SYS_CLOSE, cfd, 0, 0, 0, 0, 0);
    }

    omsc_set_con_fd(2);
    ctx->con_fd = 2;
    ctx->pid = omsc_sys6(SYS_GETPID, 0, 0, 0, 0, 0, 0);
    ctx->stage_status[STAGE_CONSOLE] = STAGE_STATUS_OK;

    omsc_puts("\n[OpenMiniSysCore] Native PS5 Ring-3 PID=");
    omsc_put_dec(ctx->pid);
    omsc_puts(" stage=console status=ok\n");
    return 0;
}
