/* SPDX-License-Identifier: MIT */
#include "openminisyscore.h"

static __attribute__((noinline)) const char *syscore_candidate(int idx)
{
    const char *p = 0;
    if (idx == 0) { p = "/system/mini-syscore.elf"; __asm__ volatile("" : "+r"(p)); }
    else if (idx == 1) { p = "/system/sys/SceSysCore.elf"; __asm__ volatile("" : "+r"(p)); }
    else if (idx == 2) { p = "/system/system/sys/SceSysCore.elf"; __asm__ volatile("" : "+r"(p)); }
    return p;
}

int omsc_fs_mount_system(omsc_context_t *ctx)
{
    if (ctx->stage_status[STAGE_STORAGE_PROBE] != STAGE_STATUS_OK) {
        ctx->stage_status[STAGE_FS_MOUNT] = STAGE_STATUS_FAILED;
        omsc_log_stage("fs_mount", "missing_storage_prereq", -1);
        return -1;
    }

    omsc_sys6(SYS_MKDIR, (int64_t)"/system", 0755, 0, 0, 0, 0);

    char k_fstype[] = "fstype";
    char v_msdos[]  = "msdosfs";
    char v_exfat[]  = "exfatfs";
    char k_fspath[] = "fspath";
    char v_fspath[] = "/system";
    char k_from[]   = "from";
    char k_ro[]     = "ro";

    struct omsc_iovec iov[8];
    iov[0].iov_base = k_fstype;        iov[0].iov_len = sizeof(k_fstype);
    iov[1].iov_base = v_msdos;         iov[1].iov_len = sizeof(v_msdos);
    iov[2].iov_base = k_fspath;        iov[2].iov_len = sizeof(k_fspath);
    iov[3].iov_base = v_fspath;        iov[3].iov_len = sizeof(v_fspath);
    iov[4].iov_base = k_from;          iov[4].iov_len = sizeof(k_from);
    iov[5].iov_base = ctx->block_dev;  iov[5].iov_len = omsc_slen(ctx->block_dev) + 1;
    iov[6].iov_base = k_ro;            iov[6].iov_len = sizeof(k_ro);
    iov[7].iov_base = 0;               iov[7].iov_len = 0;

    int64_t nm = omsc_sys6(SYS_NMOUNT, (int64_t)iov, 8, MNT_RDONLY, 0, 0, 0);
    omsc_puts("[OpenMiniSysCore] nmount msdosfs:");
    omsc_puts(ctx->block_dev);
    omsc_puts(" -> /system ret=");
    omsc_put_dec(nm);
    omsc_puts("\n");

    if (nm != 0) {
        iov[1].iov_base = v_exfat;
        iov[1].iov_len = sizeof(v_exfat);
        nm = omsc_sys6(SYS_NMOUNT, (int64_t)iov, 8, MNT_RDONLY, 0, 0, 0);
        omsc_puts("[OpenMiniSysCore] nmount exfatfs:");
        omsc_puts(ctx->block_dev);
        omsc_puts(" -> /system ret=");
        omsc_put_dec(nm);
        omsc_puts("\n");
    }

    if (nm != 0) {
        ctx->stage_status[STAGE_FS_MOUNT] = STAGE_STATUS_FAILED;
        omsc_log_stage("fs_mount", "failed", nm);
        return -1;
    }

    ctx->system_mounted = 1;
    ctx->stage_status[STAGE_FS_MOUNT] = STAGE_STATUS_OK;

    int dfd = (int)omsc_sys6(SYS_OPEN, (int64_t)"/system", O_RDONLY, 0, 0, 0, 0);
    if (dfd >= 0) {
        uint8_t dbuf[1024];
        int64_t dn = omsc_sys6(SYS_GETDENTS, dfd, (int64_t)dbuf, sizeof(dbuf), 0, 0, 0);
        omsc_puts("[OpenMiniSysCore] /system entries:");
        int64_t off = 0;
        while (dn > 0 && off + 8 <= dn) {
            uint16_t reclen = (uint16_t)(dbuf[off + 4] | ((uint16_t)dbuf[off + 5] << 8));
            uint8_t namlen = dbuf[off + 7];
            if (reclen < 8 || off + reclen > dn) {
                break;
            }
            if (namlen > 0 && off + 8 + namlen <= dn) {
                omsc_puts(" ");
                omsc_sys6(SYS_WRITE, omsc_get_con_fd(), (int64_t)&dbuf[off + 8], namlen, 0, 0, 0);
            }
            off += reclen;
        }
        omsc_puts("\n");
        omsc_sys6(SYS_CLOSE, dfd, 0, 0, 0, 0, 0);
    }

    return 0;
}

#if defined(OMSC_SYSTEM_EX) && OMSC_SYSTEM_EX
/*
 * Optional read-only /system_ex.  Original SceSysCore opens
 * /system_ex/mbus/app_info.dat and SceShellCore nullfs-mounts /system_ex
 * subtrees; on hardware this is a separate read-only system partition.
 * The medium is a second USB mass-storage disk (/dev/da2): the 07.00
 * kernel never registers SATA0's ada0 in devfs.  It is built by
 * the operator from their own lawfully obtained files.  The
 * disk may attach after PID 1 starts, so ENOENT is retried for a bounded
 * ~10 s.  Mount failure is logged with the native errno and does not stop
 * the boot; nothing is synthesized.
 */
int omsc_fs_mount_system_ex(omsc_context_t *ctx)
{
    (void)ctx;
    omsc_sys6(SYS_MKDIR, (int64_t)"/system_ex", 0755, 0, 0, 0, 0);

    char k_fstype[] = "fstype";
    char v_msdos[]  = "msdosfs";
    char k_fspath[] = "fspath";
    char v_fspath[] = "/system_ex";
    char k_from[]   = "from";
    char v_from[]   = "/dev/da2";
    char k_ro[]     = "ro";

    struct omsc_iovec iov[8];
    iov[0].iov_base = k_fstype; iov[0].iov_len = sizeof(k_fstype);
    iov[1].iov_base = v_msdos;  iov[1].iov_len = sizeof(v_msdos);
    iov[2].iov_base = k_fspath; iov[2].iov_len = sizeof(k_fspath);
    iov[3].iov_base = v_fspath; iov[3].iov_len = sizeof(v_fspath);
    iov[4].iov_base = k_from;   iov[4].iov_len = sizeof(k_from);
    iov[5].iov_base = v_from;   iov[5].iov_len = sizeof(v_from);
    iov[6].iov_base = k_ro;     iov[6].iov_len = sizeof(k_ro);
    iov[7].iov_base = 0;        iov[7].iov_len = 0;

    int64_t nm = -1;
    int nerr = 0;
    for (int attempt = 0; attempt < 20; attempt++) {
        nm = omsc_sys6(SYS_NMOUNT, (int64_t)iov, 8, MNT_RDONLY, 0, 0, 0);
        nerr = (nm < 0) ? omsc_errno() : 0;
        if (nm == 0 || nerr != 2) {
            break;
        }
        omsc_sleep_ms(500);
    }
    omsc_puts("[OpenMiniSysCore] nmount msdosfs:/dev/da2 -> /system_ex ret=");
    omsc_put_dec(nm);
    if (nm != 0) {
        omsc_puts(" errno=");
        omsc_put_dec(nerr);
    }
    omsc_puts("\n");
    if (nm != 0) {
        omsc_log_stage("system_ex_mount", "failed", nerr);
        return -1;
    }

    uint8_t stbuf[256];
    int64_t sr = omsc_sys6(SYS_STAT, (int64_t)"/system_ex/mbus/app_info.dat",
                           (int64_t)stbuf, 0, 0, 0, 0);
    omsc_puts("[OpenMiniSysCore] /system_ex/mbus/app_info.dat ");
    if (sr == 0) {
        omsc_puts("size=");
        omsc_put_dec(*(int64_t *)&stbuf[72]);
    } else {
        omsc_puts("stat_errno=");
        omsc_put_dec(omsc_errno());
    }
    omsc_puts("\n");
    omsc_log_stage("system_ex_mount", "ok", 0);
    return 0;
}
#endif

/* Writable volatile root.  Default: tmpfs on /data.  With OMSC_USER_TMPFS,
 * tmpfs on /user instead: original SysCore creates /user/data and mounts it
 * on /data with nullfs itself.  The real /user is the SSD's ssd0.user
 * partition; its layout is not available, so this is a volatile stand-in. */
#if defined(OMSC_USER_TMPFS) && OMSC_USER_TMPFS
#define OMSC_RW_ROOT "/user"
#else
#define OMSC_RW_ROOT "/data"
#endif

int omsc_fs_prepare_data_dir(omsc_context_t *ctx)
{
    uint8_t stbuf[256];
    int64_t sr = omsc_sys6(SYS_STAT, (int64_t)OMSC_RW_ROOT, (int64_t)stbuf, 0, 0, 0, 0);
    int serr = (sr < 0) ? omsc_errno() : 0;
    if (sr != 0) {
        int64_t mk = omsc_sys6(SYS_MKDIR, (int64_t)OMSC_RW_ROOT, 0755, 0, 0, 0, 0);
        int merr = (mk < 0) ? omsc_errno() : 0;
        omsc_puts("[OpenMiniSysCore] " OMSC_RW_ROOT " stat_errno=");
        omsc_put_dec(serr);
        omsc_puts(" mkdir_errno=");
        omsc_put_dec(merr);
        omsc_puts("\n");
        sr = omsc_sys6(SYS_STAT, (int64_t)OMSC_RW_ROOT, (int64_t)stbuf, 0, 0, 0, 0);
    }

    if (sr != 0) {
        ctx->data_dir_ready = 0;
        return -1;
    }

    /* Mount writable tmpfs on OMSC_RW_ROOT and verify genuine read/write. */
    char k_fstype[] = "fstype";
    char v_tmpfs[]  = "tmpfs";
    char k_fspath[] = "fspath";
    char v_fspath[] = OMSC_RW_ROOT;
    char k_from[]   = "from";
    char v_from[]   = "tmpfs";

    struct omsc_iovec iov[6];
    iov[0].iov_base = k_fstype; iov[0].iov_len = sizeof(k_fstype);
    iov[1].iov_base = v_tmpfs;  iov[1].iov_len = sizeof(v_tmpfs);
    iov[2].iov_base = k_fspath; iov[2].iov_len = sizeof(k_fspath);
    iov[3].iov_base = v_fspath; iov[3].iov_len = sizeof(v_fspath);
    iov[4].iov_base = k_from;   iov[4].iov_len = sizeof(k_from);
    iov[5].iov_base = v_from;   iov[5].iov_len = sizeof(v_from);

    int64_t nm = omsc_sys6(SYS_NMOUNT, (int64_t)iov, 6, 0, 0, 0, 0);
    int nerr = (nm < 0) ? omsc_errno() : 0;
    omsc_puts("[OpenMiniSysCore] nmount tmpfs -> " OMSC_RW_ROOT " ret=");
    omsc_put_dec(nm);
    if (nm != 0) {
        omsc_puts(" errno=");
        omsc_put_dec(nerr);
    }
    omsc_puts("\n");

    if (nm == 0) {
        /* O_CREAT|O_RDWR|O_TRUNC = 0x0602 */
        int pfd = (int)omsc_sys6(SYS_OPEN, (int64_t)OMSC_RW_ROOT "/.omsc_probe", 0x0602, 0644, 0, 0, 0);
        if (pfd >= 0) {
            const char msg[4] = { 'O', 'M', 'S', 'C' };
            int64_t wr = omsc_sys6(SYS_WRITE, pfd, (int64_t)msg, 4, 0, 0, 0);
            omsc_sys6(SYS_CLOSE, pfd, 0, 0, 0, 0, 0);
            int rfd = (int)omsc_sys6(SYS_OPEN, (int64_t)OMSC_RW_ROOT "/.omsc_probe", O_RDONLY, 0, 0, 0, 0);
            char rbuf[4] = { 0, 0, 0, 0 };
            int64_t rd = (rfd >= 0) ? omsc_sys6(SYS_READ, rfd, (int64_t)rbuf, 4, 0, 0, 0) : -1;
            if (rfd >= 0) {
                omsc_sys6(SYS_CLOSE, rfd, 0, 0, 0, 0, 0);
            }
            omsc_puts("[OpenMiniSysCore] " OMSC_RW_ROOT " rw_verify wr=");
            omsc_put_dec(wr);
            omsc_puts(" rd=");
            omsc_put_dec(rd);
            omsc_puts("\n");
        }
    }

    /* Mount writable tmpfs on /user and /system_data when mountpoints exist. */
    char p_user[] = "/user";
    char p_sysdata[] = "/system_data";
    char *extra_rw[2] = { p_user, p_sysdata };
    for (int i = 0; i < 2; i++) {
        if (omsc_sys6(SYS_STAT, (int64_t)extra_rw[i], (int64_t)stbuf, 0, 0, 0, 0) == 0) {
            struct omsc_iovec ei[6];
            ei[0].iov_base = k_fstype; ei[0].iov_len = sizeof(k_fstype);
            ei[1].iov_base = v_tmpfs;  ei[1].iov_len = sizeof(v_tmpfs);
            ei[2].iov_base = k_fspath; ei[2].iov_len = sizeof(k_fspath);
            ei[3].iov_base = (void *)extra_rw[i];
            ei[3].iov_len  = omsc_slen(extra_rw[i]) + 1;
            ei[4].iov_base = k_from;   ei[4].iov_len = sizeof(k_from);
            ei[5].iov_base = v_from;   ei[5].iov_len = sizeof(v_from);
            int64_t enm = omsc_sys6(SYS_NMOUNT, (int64_t)ei, 6, 0, 0, 0, 0);
            omsc_puts("[OpenMiniSysCore] nmount tmpfs -> ");
            omsc_puts(extra_rw[i]);
            omsc_puts(" ret=");
            omsc_put_dec(enm);
            omsc_puts("\n");
        }
    }

    ctx->data_dir_ready = 1;
    return 0;
}

int omsc_fs_probe_syscore(omsc_context_t *ctx)
{
    if (!ctx->system_mounted) {
        ctx->stage_status[STAGE_SYSCORE_PROBE] = STAGE_STATUS_FAILED;
        return -1;
    }

    for (int i = 0; ; i++) {
        const char *cand = syscore_candidate(i);
        if (!cand) {
            break;
        }
        uint8_t stbuf[256];
        int64_t sr = omsc_sys6(SYS_STAT, (int64_t)cand, (int64_t)stbuf, 0, 0, 0, 0);
        int sfd = (int)omsc_sys6(SYS_OPEN, (int64_t)cand, O_RDONLY, 0, 0, 0, 0);
        if (sr == 0 && sfd >= 0) {
            int64_t st_size = *(int64_t *)&stbuf[72];
            uint8_t hdr[64];
            int64_t hr = omsc_sys6(SYS_READ, sfd, (int64_t)hdr, sizeof(hdr), 0, 0, 0);
            omsc_sys6(SYS_CLOSE, sfd, 0, 0, 0, 0, 0);
            if (hr >= 8) {
                uint64_t magic = *(uint64_t *)&hdr[0];
                omsc_puts("[OpenMiniSysCore] found ");
                omsc_puts(cand);
                omsc_puts(" size=");
                omsc_put_dec(st_size);
                omsc_puts(" hdr0=");
                omsc_put_hex(magic);
                omsc_puts("\n");
                if ((magic & 0xffffffffULL) == 0x464c457fULL) {
                    omsc_scpy(ctx->syscore_path, cand, sizeof(ctx->syscore_path));
                    ctx->syscore_size = st_size;
                    ctx->stage_status[STAGE_SYSCORE_PROBE] = STAGE_STATUS_OK;
                    return 0;
                }
            }
        } else if (sfd >= 0) {
            omsc_sys6(SYS_CLOSE, sfd, 0, 0, 0, 0, 0);
        }
    }

    ctx->stage_status[STAGE_SYSCORE_PROBE] = STAGE_STATUS_FAILED;
    omsc_log_stage("syscore_probe", "not_found", -1);
    return -1;
}
