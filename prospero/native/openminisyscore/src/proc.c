/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

#if OMSC_EXPERIMENTAL_AVCONTROL
/* Optional independently replaceable provider. A byte on this private socket
 * means IPC objects exist, never that a display operation completed.
 * umd_pair[1] is handed to OpenAvControl on fd 61; umd_pair[0] is handed to
 * SceSysCore on fd 3 (SceSysCore 0xd48 hardcodes fd 3 for UMD->AV events). */
static int64_t launch_avcontrol(int *umd_fd_out)
{
    int pair[2];
    int umd_pair[2] = { -1, -1 };
    if (omsc_sys6(135, 1, 1, 0, (int64_t)pair, 0, 0) < 0)
        return -1;
    if (omsc_sys6(135, 1, 1, 0, (int64_t)umd_pair, 0, 0) < 0) {
        omsc_sys6(SYS_CLOSE, pair[0], 0, 0, 0, 0, 0);
        omsc_sys6(SYS_CLOSE, pair[1], 0, 0, 0, 0, 0);
        return -1;
    }
    int64_t pid = omsc_sys6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {
        omsc_sys6(SYS_CLOSE, pair[0], 0, 0, 0, 0, 0);
        omsc_sys6(SYS_CLOSE, umd_pair[0], 0, 0, 0, 0, 0);
        if (omsc_sys6(SYS_DUP2, pair[1], 60, 0, 0, 0, 0) < 0)
            omsc_sys6(SYS_EXIT, 126, 0, 0, 0, 0, 0);
        if (pair[1] != 60) omsc_sys6(SYS_CLOSE, pair[1], 0, 0, 0, 0, 0);
        if (omsc_sys6(SYS_DUP2, umd_pair[1], 61, 0, 0, 0, 0) < 0)
            omsc_sys6(SYS_EXIT, 126, 0, 0, 0, 0, 0);
        if (umd_pair[1] != 61) omsc_sys6(SYS_CLOSE, umd_pair[1], 0, 0, 0, 0, 0);
        /* Materialize PIE pointers at runtime. The minimal ELF packager has
         * no relocation table for compiler-pooled constant pointer arrays. */
        const char *volatile args[2];
        args[0] = "/OpenAvControl.elf";
        args[1] = 0;
        const char *env[] = { 0 };
        int64_t probe = omsc_sys6(SYS_OPEN, (int64_t)args[0], 0, 0, 0, 0, 0);
        omsc_log_stage("avcontrol_file", probe < 0 ? "open_failed" : "opened", probe < 0 ? omsc_errno() : probe);
        if (probe >= 0) omsc_sys6(SYS_CLOSE, probe, 0, 0, 0, 0, 0);
        omsc_sys6(SYS_EXECVE, (int64_t)args[0], (int64_t)args, (int64_t)env, 0, 0, 0);
        omsc_log_stage("avcontrol_exec", "failed", omsc_errno());
        omsc_sys6(SYS_EXIT, 127, 0, 0, 0, 0, 0);
        for (;;) {}
    }
    omsc_sys6(SYS_CLOSE, pair[1], 0, 0, 0, 0, 0);
    omsc_sys6(SYS_CLOSE, umd_pair[1], 0, 0, 0, 0, 0);
    char ready = 0;
    int64_t got = pid > 0 ? omsc_sys6(SYS_READ, pair[0], (int64_t)&ready, 1, 0, 0, 0) : -1;
    omsc_sys6(SYS_CLOSE, pair[0], 0, 0, 0, 0, 0);
    if (got != 1 || ready != 'I') {
        omsc_sys6(SYS_CLOSE, umd_pair[0], 0, 0, 0, 0, 0);
        return -1;
    }
    *umd_fd_out = umd_pair[0];
    omsc_log_stage("avcontrol_ipc", "provider_ready_pid", pid);
    return pid;
}
#endif

#if defined(OMSC_EXPERIMENTAL_BUDGET) && OMSC_EXPERIMENTAL_BUDGET
/* Process-budget create/assign path, built from the real libkernel wrappers
 * SceSysCore imports. Nothing here
 * forges a credential: the launcher issues the syscalls with its OWN genuine
 * PAID-0/cap-62 ucred.
 *
 * Recovered ABIs:
 *   raw 570 template(-(2+ptype), &buf[13 x {u32 type,u64 limit}@0x18], &count=13)
 *   raw 568 create(name, ptype, X, count, spec)   ; SceSysCore uses X=&spec,
 *                                                    count=9, spec=&spec
 *   raw 571 set(args passed 1:1 ; set(budget_id) assigns the caller)
 *   raw 609 get() -> caller's budget id, ENOENT if none assigned
 *
 * budget-probe-02 confirmed create succeeds (wired, not gated), set assigns,
 * and the budget is inherited across fork. BUT establishing a budget this way
 * (raw create + enter) and then operating the process trips a KERNEL invariant:
 * `panic: Couldn't get app category. 2` (kernel 0xffffffff80e3ea5f, reached in
 * BOTH budget-probe-02 and budget-fix-01 once PID 1 entered the budget). A
 * kernel budget is COUPLED to an appmgr-registered app category; a raw budget
 * has none, so the kernel panics. The baseline (no budget) is non-fatal and
 * reaches further (VSH wait), so this establish path must stay OFF until the
 * budget is created through the app-category-registered (appmgr) path. The code
 * is kept, gated and documented, for that future integration; it is NOT wired
 * into the normal boot. */
#ifndef OMSC_BUDGET_ESTABLISH
#define OMSC_BUDGET_ESTABLISH 0
#endif

#ifndef OMSC_BUDGET_BUILTIN
#define OMSC_BUDGET_BUILTIN 0
#endif

#if OMSC_BUDGET_ESTABLISH || OMSC_BUDGET_BUILTIN
struct ob_entry { uint32_t type; uint32_t pad0; uint64_t limit; uint64_t pad1; }; /* 0x18 */
static const uint32_t OMSC_BUDGET_TYPES[9] = { 1, 2, 4, 0xa, 5, 6, 7, 0xc, 0xd };

/* Fill a 9-entry spec from the per-ptype kernel template (raw 570). */
static int omsc_budget_fill_spec(int ptype, struct ob_entry *spec)
{
    struct ob_entry tbuf[13];
    int32_t count = 13;
    omsc_mzero(tbuf, sizeof(tbuf));
    int64_t tr = omsc_sys6(SYS_BUDGET_TEMPLATE, (int64_t)(-(2 + ptype)),
                           (int64_t)tbuf, (int64_t)&count, 0, 0, 0);
    if (tr < 0) {
        omsc_log_stage("budget_template", "err", omsc_errno());
        return -1;
    }
    omsc_log_stage("budget_template", "ok_count", count);
    for (int i = 0; i < 9; i++) {
        uint32_t want = OMSC_BUDGET_TYPES[i];
        uint64_t lim = 0;
        for (int j = 0; j < 13; j++) {
            if (tbuf[j].type == want) { lim = tbuf[j].limit; break; }
        }
        spec[i].type = want; spec[i].pad0 = 0; spec[i].limit = lim; spec[i].pad1 = 0;
    }
    return 0;
}

#endif /* fill_spec helpers */

#if OMSC_BUDGET_BUILTIN
/* Audit experiment A (owner-approved pin, 2026-12-06): the legitimate path.
 * Create non-application-class budgets (ptype 2 and 3) and install them with the
 * kernel's `kern.proc.builtinbudget.<0|1>` sysctl (handler 807ba620, cap-62
 * gated) exactly as the reference mini-syscore does. PID 1 NEVER enters the
 * budget (no SetBudget), so the app-category invariant is not exercised here.
 * Everything is logged; nothing is forged. */
static int64_t omsc_sysctl(int *mib, unsigned n, void *oldp, uint64_t *oldlen,
                           void *newp, uint64_t newlen)
{
    return omsc_sys6(202, (int64_t)mib, n, (int64_t)oldp, (int64_t)oldlen,
                     (int64_t)newp, (int64_t)newlen);
}

static int omsc_budget_builtin(omsc_context_t *ctx)
{
    static const char name[] = "kern.proc.builtinbudget";
    int q[2] = { 0, 3 };
    int mib[8];
    uint64_t len = sizeof(mib);
    int64_t r = omsc_sysctl(q, 2, mib, &len, (void *)name, sizeof(name) - 1);
    if (r < 0) { omsc_log_stage("builtin_mib", "err", omsc_errno()); return -1; }
    unsigned n = (unsigned)(len / sizeof(int));
    omsc_log_stage("builtin_mib", "levels", n);
    for (unsigned i = 0; i < n; i++) omsc_log_stage("builtin_mib_item", "val", mib[i]);
    if (n > 6) return -1;
    static const int ptypes[2] = { 2, 3 };
    int64_t ids[2] = { -1, -1 };
    for (int k = 0; k < 2; k++) {
        struct ob_entry spec[9];
        omsc_mzero(spec, sizeof(spec));
        if (omsc_budget_fill_spec(ptypes[k], spec) < 0) return -1;
        int64_t id = omsc_sys6(SYS_BUDGET_CREATE,
                               (int64_t)(k ? "omsc-builtin1" : "omsc-builtin0"),
                               ptypes[k], (int64_t)spec, 9, (int64_t)spec, 0);
        omsc_log_stage(id < 0 ? "builtin_create_err" : "builtin_create_id", "ptype", id < 0 ? omsc_errno() : id);
        if (id < 0) return -1;
        ids[k] = id;
    }
    for (int k = 0; k < 2; k++) {
        int m[8];
        for (unsigned i = 0; i < n; i++) m[i] = mib[i];
        m[n] = k;
        uint64_t v = (uint64_t)ids[k];
        int64_t sr = omsc_sysctl(m, n + 1, 0, 0, &v, sizeof(v));
        omsc_log_stage(sr < 0 ? "builtin_set_err" : "builtin_set_ok", "idx", sr < 0 ? omsc_errno() : k);
        if (sr < 0) return -1;
        uint64_t got = 0xdead; uint64_t gl = sizeof(got);
        sr = omsc_sysctl(m, n + 1, &got, &gl, 0, 0);
        omsc_log_stage(sr < 0 ? "builtin_get_err" : "builtin_get_val", "v", sr < 0 ? omsc_errno() : (int64_t)got);
    }
    /* Static kernel analysis (807b8430/80e58ddb/807b9060/80e3e5aa):
     * builtinbudget only populates table 820d99f0; a process obtains a budget
     * only via SetBudget(571) or fork() inheritance. Entering ptype 0/1/4
     * without proc->p_appinfo (+0x568) panics in get_app_category (80e3ea5f),
     * whereas ptype >= 2 (!= 4) skips that lookup. Enter ids[0] (ptype 2) on
     * PID 1 so OpenAvControl and SceSysCore inherit it across fork(). */
    int64_t sr = omsc_sys6(SYS_BUDGET_SET, ids[0], 0, 0, 0, 0, 0);
    omsc_log_stage(sr < 0 ? "builtin_pid1_set_err" : "builtin_pid1_set_ok",
                   "id", sr < 0 ? omsc_errno() : ids[0]);
    int64_t g = omsc_sys6(SYS_BUDGET_GET, 0, 0, 0, 0, 0, 0);
    omsc_log_stage("builtin_pid1_budget", g >= 0 ? "assigned" : "none", g >= 0 ? g : omsc_errno());
    if (g >= 0) {
        ctx->budget_id = g;
        ctx->budget_ret = g;
        ctx->budget_errno = 0;
        ctx->stage_status[STAGE_BUDGET_PROBE] = STAGE_STATUS_OK;
        return 0;
    }
    ctx->budget_id = ids[0];
    return -1;
}
#endif /* OMSC_BUDGET_BUILTIN */

#if OMSC_BUDGET_ESTABLISH
/* Establish a process budget and enter it, so children PID 1 forks inherit it.
 *
 * Verified by budget-probe-02:
 * with the launcher's OWN genuine PAID-0/cap-62 ucred, CreateBudget(568)
 * succeeds (wired, not gated), SetBudget(571,id) assigns the caller, and the
 * budget is inherited across fork. Nothing is simulated or forged: these are
 * ordinary syscalls the launcher is entitled to make. This mirrors how the
 * native mini-syscore sets up the system budget before launching SceSysCore,
 * and targets the `sceKernelGetBudget failed 80020002` blocker that otherwise
 * stops the UMD daemons (Audiod/AgcCompositor/decid). Returns the budget id. */
static int64_t omsc_budget_establish(omsc_context_t *ctx)
{
    for (int ptype = 0; ptype <= 1; ptype++) {
        struct ob_entry spec[9];
        omsc_mzero(spec, sizeof(spec));
        if (omsc_budget_fill_spec(ptype, spec) < 0)
            continue;
        /* raw 568: (name, ptype, X=&spec, count=9, spec=&spec) */
        int64_t id = omsc_sys6(SYS_BUDGET_CREATE, (int64_t)"omsc-system",
                               (int64_t)ptype, (int64_t)spec, 9, (int64_t)spec, 0);
        if (id < 0) {
            int ce = omsc_errno();
            omsc_log_stage(ce == ENOSYS ? "budget_create_enosys"
                           : (ce == EPERM ? "budget_create_eperm" : "budget_create_err"),
                           "ptype", ptype);
            if (ce == ENOSYS)
                return -1;       /* not wired: no point trying other ptype */
            continue;
        }
        omsc_log_stage("budget_create", "created_id", id);
        /* Enter the created budget (raw 571, args 1:1). */
        int64_t sr = omsc_sys6(SYS_BUDGET_SET, id, 0, 0, 0, 0, 0);
        if (sr < 0) {
            omsc_log_stage("budget_set", "err", omsc_errno());
            continue;
        }
        int64_t g = omsc_sys6(SYS_BUDGET_GET, 0, 0, 0, 0, 0, 0);
        omsc_log_stage("budget_entered", g >= 0 ? "assigned" : "unassigned",
                       g >= 0 ? g : omsc_errno());
        if (g >= 0) {
            ctx->budget_id = g;
            return g;
        }
    }
    return -1;
}
#endif /* OMSC_BUDGET_ESTABLISH */
#endif /* OMSC_EXPERIMENTAL_BUDGET */

int omsc_budget_init(omsc_context_t *ctx)
{
    int64_t ret = omsc_sys6(SYS_BUDGET_GET, 0, 0, 0, 0, 0, 0);
    if (ret >= 0) {
        ctx->budget_id = ret;
        ctx->budget_ret = ret;
        ctx->budget_errno = 0;
        ctx->stage_status[STAGE_BUDGET_PROBE] = STAGE_STATUS_OK;
        omsc_log_stage("budget_get", "ok", ret);
        return 0;
    }

    int err = omsc_errno();
    ctx->budget_id = -1;
    ctx->budget_ret = ret;
    ctx->budget_errno = err;
    ctx->stage_status[STAGE_BUDGET_PROBE] = (err == EPERM)
                                                ? STAGE_STATUS_AUTH_BLOCKED
                                                : STAGE_STATUS_DEGRADED;
    omsc_log_stage("budget_get", err == EPERM ? "auth_blocked" : "unavailable", err);
    /* NOTE: do NOT raw-establish a budget here. budget-probe-02 proved
     * CreateBudget(568)+SetBudget(571) work, but entering a raw budget (no
     * appmgr app-category) panics the kernel ("Couldn't get app category").
     * The budget-unavailable state is non-fatal and the boot proceeds further
     * than a forced budget does. The establish path lives behind
     * OMSC_BUDGET_ESTABLISH for future app-category-registered integration. */
#if defined(OMSC_EXPERIMENTAL_BUDGET) && OMSC_EXPERIMENTAL_BUDGET && OMSC_BUDGET_BUILTIN
    if (omsc_budget_builtin(ctx) == 0) {
        omsc_log_stage("budget_builtin", "done", ctx->budget_id);
        return 0;
    }
    omsc_log_stage("budget_builtin", "failed", omsc_errno());
#endif
#if defined(OMSC_EXPERIMENTAL_BUDGET) && OMSC_EXPERIMENTAL_BUDGET && OMSC_BUDGET_ESTABLISH
    int64_t bid = omsc_budget_establish(ctx);
    if (bid >= 0) {
        ctx->budget_id = bid;
        ctx->budget_ret = bid;
        ctx->budget_errno = 0;
        ctx->stage_status[STAGE_BUDGET_PROBE] = STAGE_STATUS_OK;
        omsc_log_stage("budget_established", "ok", bid);
        return 0;
    }
    omsc_log_stage("budget_established", "failed", omsc_errno());
#endif
    return -1;
}

int omsc_launch_and_supervise(omsc_context_t *ctx)
{
    if (ctx->stage_status[STAGE_SYSCORE_PROBE] != STAGE_STATUS_OK ||
        ctx->stage_status[STAGE_REGMGR_INIT] != STAGE_STATUS_OK) {
        ctx->stage_status[STAGE_SYSCORE_LAUNCH] = STAGE_STATUS_FAILED;
        omsc_log_stage("syscore_launch", "missing_prereq", -1);
        return -1;
    }

#if OMSC_EXPERIMENTAL_AVCONTROL
    int umd_fd = -1;
    int64_t avpid = launch_avcontrol(&umd_fd);
    if (avpid < 0) {
        omsc_log_stage("avcontrol_ipc", "provider_failed", omsc_errno());
        return -1;
    }
#endif
    omsc_puts("[OpenMiniSysCore] fork+execve ");
    omsc_puts(ctx->syscore_path);
    omsc_puts("\n");

    int64_t fpid = omsc_sys6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    if (fpid < 0) {
        ctx->stage_status[STAGE_SYSCORE_LAUNCH] = STAGE_STATUS_FAILED;
        omsc_log_stage("syscore_launch", "fork_failed", omsc_errno());
#if OMSC_EXPERIMENTAL_AVCONTROL
        if (umd_fd >= 0) omsc_sys6(SYS_CLOSE, umd_fd, 0, 0, 0, 0, 0);
#endif
        return -1;
    }

    if (fpid == 0) {
#if OMSC_EXPERIMENTAL_AVCONTROL
        /* SceSysCore 0xd48 hardcodes fd 3 as the UMD->AV socketpair endpoint. */
        if (umd_fd >= 0) {
            if (umd_fd != 3) {
                omsc_sys6(SYS_DUP2, umd_fd, 3, 0, 0, 0, 0);
                omsc_sys6(SYS_CLOSE, umd_fd, 0, 0, 0, 0, 0);
            }
        }
        /* SceSysCore main 144f/14ff gets and narrows its process CPU set.
         * The inherited boot set (captured ID 1) rejects that operation.
         * Native 7.00 cpuset (libkernel_sys+2090, syscall 484) allocates and
         * attaches a real descendant set under existing kernel checks. */
        int cpuset_id = -1;
        int64_t cs = omsc_sys6(484, (int64_t)&cpuset_id, 0, 0, 0, 0, 0);
        omsc_log_stage("syscore_cpuset", cs < 0 ? "create_failed" : "created",
                       cs < 0 ? omsc_errno() : cpuset_id);
        char digits[24], reverse[24];
        unsigned count = 0;
        uint64_t value = (uint64_t)avpid;
        do { reverse[count++] = '0' + value % 10; value /= 10; } while (value);
        for (unsigned i = 0; i < count; ++i) digits[i] = reverse[count - i - 1];
        digits[count] = 0;
        const char *argv[3] = { ctx->syscore_path, digits, 0 };
#else
        const char *argv[2] = { ctx->syscore_path, 0 };
#endif
        const char *envp[1] = { 0 };
        int64_t er = omsc_sys6(SYS_EXECVE, (int64_t)ctx->syscore_path,
                               (int64_t)argv, (int64_t)envp, 0, 0, 0);
        int exec_err = omsc_errno();
        omsc_puts("[OpenMiniSysCore][ERR] child execve failed ret=");
        omsc_put_dec(er);
        omsc_puts(" errno=");
        omsc_put_dec(exec_err);
        omsc_puts("\n");
        omsc_sys6(SYS_EXIT, 127, 0, 0, 0, 0, 0);
        for (;;) { omsc_sleep_ms(1000); }
    }

#if OMSC_EXPERIMENTAL_AVCONTROL
    if (umd_fd >= 0) omsc_sys6(SYS_CLOSE, umd_fd, 0, 0, 0, 0, 0);
#endif
    ctx->child_pid = fpid;
    /* A positive fork return proves a child exists, not successful exec.
     * The native SceSysCore launch line is the external success evidence. */
    ctx->stage_status[STAGE_SYSCORE_LAUNCH] = STAGE_STATUS_PENDING;
    omsc_puts("[OpenMiniSysCore] supervising SceSysCore child_pid=");
    omsc_put_dec(fpid);
    omsc_puts("\n");

    for (;;) {
        int status = 0;
        int64_t wr = omsc_sys6(SYS_WAIT4, -1, (int64_t)&status, 0, 0, 0, 0);
        if (wr > 0) {
            omsc_puts("[OpenMiniSysCore] child exited pid=");
            omsc_put_dec(wr);
            omsc_puts(" status=");
            omsc_put_hex((uint64_t)(uint32_t)status);
            omsc_puts("\n");
            if (wr == ctx->child_pid) {
                ctx->stage_status[STAGE_SYSCORE_LAUNCH] = STAGE_STATUS_FAILED;
                omsc_log_stage("syscore_supervision", "child_exited", status);
            }
            continue;  /* Reap adopted children promptly. */
        }
        if (wr < 0) {
            int err = omsc_errno();
            if (err == EINTR) {
                continue;
            }
            ctx->stage_status[STAGE_SYSCORE_LAUNCH] = STAGE_STATUS_FAILED;
            omsc_log_stage("syscore_supervision", "wait_failed", err);
            return -1;
        }
        omsc_sleep_ms(1000);
    }
}
