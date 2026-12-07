/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

static volatile int g_con_fd = 2;

void omsc_set_con_fd(int fd)
{
    g_con_fd = fd;
}

int omsc_get_con_fd(void)
{
    return g_con_fd;
}

void omsc_puts(const char *s)
{
    omsc_sys6(SYS_WRITE, g_con_fd, (int64_t)s, (int64_t)omsc_slen(s), 0, 0, 0);
}

void omsc_put_hex(uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char buf[18];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xf];
    }
    omsc_sys6(SYS_WRITE, g_con_fd, (int64_t)buf, 18, 0, 0, 0);
}

void omsc_put_dec(int64_t v)
{
    char buf[24];
    int i = 23;
    int neg = 0;
    uint64_t u;
    if (v < 0) {
        neg = 1;
        u = (uint64_t)(-v);
    } else {
        u = (uint64_t)v;
    }
    if (u == 0) {
        buf[i--] = '0';
    } else {
        while (u > 0) {
            buf[i--] = (char)('0' + (u % 10));
            u /= 10;
        }
    }
    if (neg) {
        buf[i--] = '-';
    }
    omsc_sys6(SYS_WRITE, g_con_fd, (int64_t)&buf[i + 1], 23 - i, 0, 0, 0);
}

void omsc_log_info(const char *msg)
{
    omsc_puts("[OpenMiniSysCore] ");
    omsc_puts(msg);
    omsc_puts("\n");
}

void omsc_log_warn(const char *msg)
{
    omsc_puts("[OpenMiniSysCore][WARN] ");
    omsc_puts(msg);
    omsc_puts("\n");
}

void omsc_log_err(const char *msg)
{
    omsc_puts("[OpenMiniSysCore][ERR] ");
    omsc_puts(msg);
    omsc_puts("\n");
}

void omsc_log_stage(const char *stage, const char *status, int64_t code)
{
    omsc_puts("[OpenMiniSysCore] stage=");
    omsc_puts(stage);
    omsc_puts(" status=");
    omsc_puts(status);
    omsc_puts(" code=");
    omsc_put_dec(code);
    omsc_puts("\n");
}

static __attribute__((noinline)) const char *status_str(uint8_t st)
{
    const char *p = "unknown";
    if (st == STAGE_STATUS_PENDING) { p = "pending"; __asm__ volatile("" : "+r"(p)); }
    else if (st == STAGE_STATUS_OK) { p = "ok"; __asm__ volatile("" : "+r"(p)); }
    else if (st == STAGE_STATUS_AUTH_BLOCKED) { p = "auth_blocked"; __asm__ volatile("" : "+r"(p)); }
    else if (st == STAGE_STATUS_DEGRADED) { p = "degraded"; __asm__ volatile("" : "+r"(p)); }
    else if (st == STAGE_STATUS_FAILED) { p = "failed"; __asm__ volatile("" : "+r"(p)); }
    return p;
}

void omsc_report_summary(const omsc_context_t *ctx)
{
    omsc_puts("[OpenMiniSysCore] summary: con=");
    omsc_puts(status_str(ctx->stage_status[STAGE_CONSOLE]));
    omsc_puts(" storage=");
    omsc_puts(status_str(ctx->stage_status[STAGE_STORAGE_PROBE]));
    omsc_puts(" a53io=");
    omsc_puts(status_str(ctx->stage_status[STAGE_A53IO_PROBE]));
    omsc_puts(" fs=");
    omsc_puts(status_str(ctx->stage_status[STAGE_FS_MOUNT]));
    omsc_puts(" regmgr=");
    omsc_puts(status_str(ctx->stage_status[STAGE_REGMGR_INIT]));
    omsc_puts(" evf=");
    omsc_puts(status_str(ctx->stage_status[STAGE_BOOT_EVF]));
    omsc_puts(" budget=");
    omsc_puts(status_str(ctx->stage_status[STAGE_BUDGET_PROBE]));
    omsc_puts(" syscore=");
    omsc_puts(status_str(ctx->stage_status[STAGE_SYSCORE_PROBE]));
    omsc_puts("\n");
}
