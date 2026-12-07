/* SPDX-License-Identifier: MIT */
/* Host-side behavior checks of freestanding OMSC control flow only.
 * This does not emulate OS services or establish native syscall behavior. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#ifdef SYS_OPEN
#undef SYS_OPEN
#endif
#include "openminisyscore.h"

static int err, scenario, waits, calls, sets, mutations, exit_status;
static int64_t budget = -1;
static jmp_buf exited;
static char output[8192];

int omsc_errno(void) { return err; }
void omsc_puts(const char *s) { strncat(output, s, sizeof(output) - strlen(output) - 1); }
void omsc_put_dec(int64_t v) { char s[32]; snprintf(s, sizeof(s), "%lld", (long long)v); omsc_puts(s); }
void omsc_put_hex(uint64_t v) { (void)v; }
void omsc_log_stage(const char *a, const char *b, int64_t c) { omsc_puts(a); omsc_puts(b); omsc_put_dec(c); }
void omsc_log_info(const char *s) { omsc_puts(s); }
void omsc_sleep_ms(int64_t n) { (void)n; assert(!"unexpected sleep"); }
void omsc_scpy(char *d, const char *s, size_t n) { snprintf(d, n, "%s", s); }

int64_t omsc_sys6(int64_t num, int64_t a, int64_t b, int64_t c,
                  int64_t d, int64_t e, int64_t f)
{
    (void)a; (void)b; (void)d; (void)e; (void)f;
    calls++;
    if (num == SYS_BUDGET_CREATE || num == SYS_BUDGET_SET ||
        num == SYS_BUDGET_DELETE || num == SYS_IOCTL) { mutations++; return -1; }
    if (num == SYS_EVF_SET) { sets++; return 0; }
    if (num == SYS_BUDGET_GET) { return budget; }
    if (num == SYS_FORK) {
        if (scenario == 1) { err = 12; return -1; }
        return scenario == 2 ? 0 : 42;
    }
    if (num == SYS_EXECVE) { err = ENOENT; return -1; }
    if (num == SYS_EXIT) { exit_status = a; longjmp(exited, 1); }
    if (num == SYS_WAIT4) {
        waits++;
        if (waits == 1) { err = EINTR; return -1; }
        if (waits == 2) { *(int *)b = 0; return 41; }
        if (waits == 3) { *(int *)b = 7 << 8; return 42; }
        err = ECHILD; return -1;
    }
    assert(!"unexpected syscall");
    return -1;
}

static omsc_context_t ready(void)
{
    omsc_context_t ctx = {0};
    ctx.evf_id = 18;
    ctx.stage_status[STAGE_SYSCORE_PROBE] = STAGE_STATUS_OK;
    ctx.stage_status[STAGE_REGMGR_INIT] = STAGE_STATUS_OK;
    strcpy(ctx.syscore_path, "/system/sys/SceSysCore.elf");
    return ctx;
}

int main(void)
{
    omsc_context_t ctx = ready();
    err = ENOENT;
    assert(omsc_budget_init(&ctx) == -1);
    assert(ctx.budget_errno == ENOENT && ctx.budget_id == -1);
    assert(mutations == 0 && calls == 1);
    budget = 73;
    assert(omsc_budget_init(&ctx) == 0 && ctx.budget_id == 73);
    assert(ctx.stage_status[STAGE_BUDGET_PROBE] == STAGE_STATUS_OK);
    int before = calls;
    assert(omsc_a53io_probe(&ctx) == -1 && calls == before);
    assert(ctx.stage_status[STAGE_A53IO_PROBE] == STAGE_STATUS_AUTH_BLOCKED);
    assert(omsc_boot_evf_signal(&ctx, 0x2f) == -1);
    assert(omsc_boot_evf_signal(&ctx, 0) == -1);
    assert(sets == 0 && ctx.boot_flags_set == 0);

    ctx = ready(); ctx.stage_status[STAGE_REGMGR_INIT] = STAGE_STATUS_FAILED;
    before = calls;
    assert(omsc_launch_and_supervise(&ctx) == -1 && calls == before);
    ctx = ready(); scenario = 1;
    assert(omsc_launch_and_supervise(&ctx) == -1);
    assert(ctx.stage_status[STAGE_SYSCORE_LAUNCH] == STAGE_STATUS_FAILED);
    assert(strstr(output, "fork_failed12"));

    ctx = ready(); scenario = 2; output[0] = 0;
    if (!setjmp(exited)) { omsc_launch_and_supervise(&ctx); assert(0); }
    assert(exit_status == 127 && strstr(output, "errno=2"));
    assert(sets == 0);

    ctx = ready(); scenario = 3; waits = 0; output[0] = 0;
    assert(omsc_launch_and_supervise(&ctx) == -1);
    assert(waits == 4 && ctx.child_pid == 42);
    assert(ctx.stage_status[STAGE_SYSCORE_LAUNCH] == STAGE_STATUS_FAILED);
    assert(strstr(output, "child_exited1792") && strstr(output, "wait_failed10"));
    assert(sets == 0 && mutations == 0);
    puts("OMSC behavior: query-only budget; no invented events; fork/exec/wait failures passed");
    return 0;
}
