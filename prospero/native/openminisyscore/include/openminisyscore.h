/* SPDX-License-Identifier: MIT */
#ifndef OPENMINISYSCORE_H
#define OPENMINISYSCORE_H

#include <stdint.h>
#include <stddef.h>

/* FreeBSD / Orbis x86_64 syscall numbers */
#define SYS_EXIT            1
#define SYS_FORK            2
#define SYS_READ            3
#define SYS_WRITE           4
#define SYS_OPEN            5
#define SYS_CLOSE           6
#define SYS_WAIT4           7
#define SYS_GETPID          20
#define SYS_EXECVE          59
#define SYS_DUP2            90
#define SYS_MKDIR           136
#define SYS_STAT            188
#define SYS_NANOSLEEP       240
#define SYS_GETDENTS        272
#define SYS_NMOUNT          378
#define SYS_IOCTL           54
#define SYS_REGMGR_CALL     532
#define SYS_EVF_CREATE      538
#define SYS_EVF_DELETE      539
#define SYS_EVF_OPEN        540
#define SYS_EVF_CLOSE       541
#define SYS_EVF_WAIT        542
#define SYS_EVF_TRYWAIT     543
#define SYS_EVF_SET         544
#define SYS_EVF_CLEAR       545
#define SYS_EVF_CANCEL      546
/* Budget syscalls, confirmed from the libkernel export wrappers that
 * SceSysCore imports (NID -> wrapper -> `mov rax,imm; syscall` stub):
 *   CreateBudget  BVafm-M0GNw  0x441a0 -> 0x27b0 mov rax,0x238  = 568
 *   DeleteBudget  vs+KPSoE7AM                                   = 569
 *   template      S2-4Sh3qnm8  0x442f0 -> 0x27f0 mov rax,0x23a  = 570
 *   SetBudget     nzuKTmqQFXY                                   = 571
 *   GetBudget     OX9wtyjVAJY  0x44410 -> 0x2b70 mov rax,0x261  = 609
 * The earlier 607/608/610 defines were a project guess and were WRONG. */
#define SYS_BUDGET_CREATE   568
#define SYS_BUDGET_DELETE   569
#define SYS_BUDGET_TEMPLATE 570
#define SYS_BUDGET_SET      571
#define SYS_BUDGET_GET      609

/* Open flags */
#define O_RDONLY            0
#define O_WRONLY            1
#define O_RDWR              2

/* Mount flags */
#define MNT_RDONLY          1

/* Common errno values */
#define EPERM               1
#define ENOENT              2
#define ESRCH               3
#define EINTR               4
#define ECHILD              10
#define EBUSY               16
#define ENOSYS              78

/* Event flag attributes (verified against libkernel.sprx / SceSysCore.elf) */
/* Kernel sys_evf_create (0xffffffff80d55c40) & evf_wait (0xffffffff80d55089):
 * 0x01=TH_FIFO, 0x02=TH_PRIO, 0x10=SINGLE, 0x20=MULTI, 0x100=PUBLIC.
 * SceSysCore.elf (0x3c05f) passes 0x121 (PUBLIC | MULTI | TH_FIFO). */
#define SCE_KERNEL_EVF_ATTR_TH_FIFO  0x01
#define SCE_KERNEL_EVF_ATTR_TH_PRIO  0x02
#define SCE_KERNEL_EVF_ATTR_SINGLE   0x10
#define SCE_KERNEL_EVF_ATTR_MULTI    0x20
#define SCE_KERNEL_EVF_ATTR_PUBLIC   0x100

/* Event flag wait modes */
#define SCE_KERNEL_EVF_WAITMODE_AND       0x01
#define SCE_KERNEL_EVF_WAITMODE_OR        0x02
#define SCE_KERNEL_EVF_WAITMODE_CLEAR_ALL 0x10
#define SCE_KERNEL_EVF_WAITMODE_CLEAR_PAT 0x20

/* No SceBootStatusFlags event-bit meanings have been independently
 * established. The former OMSC_BOOT_FLAG_* assignments were local
 * inventions, not a recovered native ABI. Keep the public object at zero
 * until a consumer's actual event contract is demonstrated. */
#define OMSC_CONFIRMED_BOOT_MASK 0ULL

/* A53IO ioctl entry: 07.00 0xffffffff807c9a90. Both operations have
 * native PAID checks. Constants document the ABI; OMSC does not retry them. */
#define A53IO_IOCTL_OPEN_NAND_ACCESS 0x80046101UL
#define A53IO_IOCTL_ENABLE_CTRLR     0x80046103UL

struct omsc_iovec {
    void *iov_base;
    size_t iov_len;
};

struct omsc_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

typedef enum {
    STAGE_CONSOLE = 0,
    STAGE_STORAGE_PROBE,
    STAGE_A53IO_PROBE,
    STAGE_FS_MOUNT,
    STAGE_REGMGR_INIT,
    STAGE_BOOT_EVF,
    STAGE_BUDGET_PROBE,
    STAGE_SYSCORE_PROBE,
    STAGE_SYSCORE_LAUNCH,
    STAGE_COUNT
} omsc_stage_id_t;

typedef enum {
    STAGE_STATUS_PENDING = 0,
    STAGE_STATUS_OK,
    STAGE_STATUS_AUTH_BLOCKED,
    STAGE_STATUS_DEGRADED,
    STAGE_STATUS_FAILED
} omsc_stage_status_t;

typedef struct {
    int64_t pid;
    int con_fd;
    int block_fd;
    char block_dev[32];
    int64_t system_mounted;
    int data_dir_ready;
    int64_t regmgr_ret;
    uint32_t regmgr_err;
    int64_t evf_id;
    int64_t a53io_open_ret;
    int64_t a53io_ioctl_ret;
    int64_t budget_id;
    int64_t budget_ret;
    int budget_errno;
    uint64_t boot_flags_set;
    char syscore_path[64];
    int64_t syscore_size;
    int64_t child_pid;
    uint8_t stage_status[STAGE_COUNT];
} omsc_context_t;

/* sys.c */
int64_t omsc_sys6(int64_t num, int64_t a1, int64_t a2, int64_t a3,
                  int64_t a4, int64_t a5, int64_t a6);
int omsc_errno(void);
size_t omsc_slen(const char *s);
void omsc_mzero(void *dst, size_t n);
void omsc_mcpy(void *dst, const void *src, size_t n);
void omsc_scpy(char *dst, const char *src, size_t cap);
void omsc_sleep_ms(int64_t ms);

/* log.c */
void omsc_set_con_fd(int fd);
int omsc_get_con_fd(void);
void omsc_puts(const char *s);
void omsc_put_hex(uint64_t v);
void omsc_put_dec(int64_t v);
void omsc_log_info(const char *msg);
void omsc_log_warn(const char *msg);
void omsc_log_err(const char *msg);
void omsc_log_stage(const char *stage, const char *status, int64_t code);
void omsc_report_summary(const omsc_context_t *ctx);

/* console.c */
int omsc_console_init(omsc_context_t *ctx);

/* storage.c */
int omsc_storage_discover(omsc_context_t *ctx);
int omsc_a53io_probe(omsc_context_t *ctx);

/* fs.c */
int omsc_fs_mount_system(omsc_context_t *ctx);
int omsc_fs_prepare_data_dir(omsc_context_t *ctx);
int omsc_fs_probe_syscore(omsc_context_t *ctx);
#if defined(OMSC_SYSTEM_EX) && OMSC_SYSTEM_EX
int omsc_fs_mount_system_ex(omsc_context_t *ctx);
#endif

/* regmgr.c */
int omsc_regmgr_init(omsc_context_t *ctx);

/* evf.c */
int omsc_boot_evf_init(omsc_context_t *ctx);
int omsc_boot_evf_signal(omsc_context_t *ctx, uint64_t bits);
int omsc_evf_cross_proc_selftest(void);

/* proc.c */
int omsc_budget_init(omsc_context_t *ctx);
int omsc_launch_and_supervise(omsc_context_t *ctx);

#endif /* OPENMINISYSCORE_H */
