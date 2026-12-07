/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

__attribute__((section(".text.start")))
void _start(void)
{
    omsc_context_t ctx;
    omsc_mzero(&ctx, sizeof(ctx));
    ctx.con_fd = -1;
    ctx.block_fd = -1;
    ctx.evf_id = -1;
    ctx.a53io_open_ret = -1;
    ctx.a53io_ioctl_ret = -1;
    ctx.budget_id = -1;

    /* Stage 1: Console descriptor setup (fds 0..2). */
    omsc_console_init(&ctx);

    /* Stage 2: Block storage discovery (/dev/da0, /dev/da1, /dev/ssd0). */
    if (omsc_storage_discover(&ctx) == 0) {
        /* Stage 3: Mount /system (msdosfs -> exfatfs fallback) and prepare /data. */
        if (omsc_fs_mount_system(&ctx) == 0) {
            omsc_fs_prepare_data_dir(&ctx);
#if defined(OMSC_SYSTEM_EX) && OMSC_SYSTEM_EX
            omsc_fs_mount_system_ex(&ctx);
#endif
            omsc_fs_probe_syscore(&ctx);
        }
    }

    /* Stage 4: Report the established authorization blocker without retrying. */
    omsc_a53io_probe(&ctx);

    /* Stage 5: Initialize kernel SceRegMgr (op 0x37) before SceSysCore launch. */
    omsc_regmgr_init(&ctx);

    /* Stage 6: Create/open SceBootStatusFlags event flag before SceSysCore launch. */
    if (omsc_boot_evf_init(&ctx) == 0) {
        omsc_log_info("SceBootStatusFlags bit contract unverified; no events signaled");
        omsc_evf_cross_proc_selftest();
    }

    /* Stage 7: Query the inherited budget. If none was inherited, establish and
     * enter a budget here (CreateBudget 568 + SetBudget 571, verified in
     * budget-probe-02) so the SceSysCore child inherits it and its
     * sceKernelGetBudget no longer fails 80020002. OMSC_EXPERIMENTAL_BUDGET only. */
    omsc_budget_init(&ctx);

    /* Report structured initialization summary. */
    omsc_report_summary(&ctx);

    /* Stage 7: Fork + execve SceSysCore.elf and supervise from PID 1. */
    omsc_launch_and_supervise(&ctx);

    omsc_log_warn("entering idle PID 1 supervision loop");
    for (;;) {
        omsc_sleep_ms(1000);
    }
}
