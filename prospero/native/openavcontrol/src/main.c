/* SPDX-License-Identifier: MIT */
/* Independently authored from original 7.00 client/kernel interoperability
 * analysis. No Sony implementation or third-party implementation is included.
 * Transport objects and requests are handled by the native guest kernel.
 * Unsupported policy remains an explicit error; no display readiness is made up.
 */
#include "openminisyscore.h"
#include "display.h"

#define P(x) ((int64_t)(uintptr_t)(x))
#define MAX_SESSIONS 16
/* Two 0xf00-byte vectors plus native headers and alignment. */
#define RECEIVE_SIZE 0x3000
#define UNSUPPORTED ((int32_t)0x8002004e)
#define INVALID ((int32_t)0x80020016)
#define AV_UNAVAILABLE ((int32_t)0x802a0003)
#define UMD_MAGIC 0x554d4420U
#define UMD_SOCK_FD 61
typedef struct { uint64_t object, name, config; } create_args;
typedef struct {
    uint64_t size, max_input, max_output;
    uint32_t reserved, multiple, public_server, padding;
    uint64_t userdata, handler;
} server_config;
typedef struct { uint64_t offset; uint32_t kind, kid; uint64_t handler; } packet_info;
typedef struct { int32_t result; uint32_t count; uint64_t outputs; uint32_t flags, pad; } reply_args;
typedef struct { uint64_t size, handler; } session_config;
typedef struct { uint64_t object, config; } session_args;
typedef struct {
    int32_t kid;
    uint32_t active, client, event_mask;
    uint32_t audio_notice[2], video_notice[3];
} session;
typedef struct { const uint8_t *data; uint32_t length; } request_input;
typedef struct { uint64_t data, capacity, size; } reply_output;
static session sessions[MAX_SESSIONS];
static uint8_t rx[RECEIVE_SIZE];
static int evf = -1;
static int av_fd = -1, dce_fd = -1;
static int hdmi_connected;

static void text(const char *s) { omsc_sys6(SYS_WRITE, 1, P(s), omsc_slen(s), 0, 0, 0); }
static void number(uint64_t v) {
    const char digits[] = "0123456789abcdef";
    char b[19]; b[0]='0'; b[1]='x';
    for (int i=0;i<16;++i) b[2+i]=digits[(v >> ((15-i)*4)) & 15];
    b[18]='\n'; omsc_sys6(SYS_WRITE,1,P(b),sizeof b,0,0,0);
}
static void fail(const char *op, int64_t value) {
    text("[OpenAvControl] failed "); text(op); text(" result="); number(value);
    text("[OpenAvControl] errno="); number(omsc_errno());
    omsc_sys6(SYS_EXIT,1,0,0,0,0,0); for (;;) {}
}
static int32_t ipmi(unsigned op, int handle, void *args, size_t size) {
    int32_t result = -1;
    int64_t r=omsc_sys6(622,op,handle,P(&result),P(args),size,0xdeadbadecafebeafULL);
    if (r < 0) return (int32_t)(0x80020000U | (uint32_t)omsc_errno());
    return result;
}
static uint32_t word(const uint8_t *at)
{
    uint32_t value;
    omsc_mcpy(&value, at, sizeof value);
    return value;
}

static int read_inputs(request_input inputs[10], uint32_t count,
                       size_t *cursor, size_t limit)
{
    if (count > 10 || *cursor > limit) return 0;
    for (unsigned i = 0; i < count; ++i) {
        if (limit - *cursor < 4) return 0;
        uint32_t size = word(rx + *cursor);
        *cursor += 4;
        if (size > limit - *cursor) return 0;
        inputs[i] = (request_input){rx + *cursor, size};
        *cursor += size;
    }
    return 1;
}

static int32_t sync_method(session *owner, uint32_t method,
                           const request_input inputs[10], uint32_t input_count,
                           reply_output outputs[10], uint32_t output_count,
                           uint8_t edid[OAV_RAW_EDID_SIZE])
{
    switch (method) {
    case 0: /* UpdateEventMask, original +b690. */
        if (input_count != 1 || inputs[0].length != 4 || output_count) return INVALID;
        owner->event_mask = word(inputs[0].data);
        return 0;
    case 2: /* Audio notice, recorded native 8-byte record. */
        if (input_count != 1 || inputs[0].length != sizeof(owner->audio_notice) || output_count)
            return INVALID;
        omsc_mcpy(owner->audio_notice, inputs[0].data, sizeof(owner->audio_notice));
        return 0;
    case 0xa: /* Video notice, recorded native 12-byte record. */
        if (input_count != 1 || inputs[0].length != sizeof(owner->video_notice) || output_count)
            return INVALID;
        omsc_mcpy(owner->video_notice, inputs[0].data, sizeof(owner->video_notice));
        return 0;
    case 0x15: /* sceAvSettingGetHdmiRawEdid +78f0 -> +c100. */
        if (input_count || output_count != 1 || outputs[0].capacity != OAV_RAW_EDID_SIZE)
            return INVALID;
        if (!hdmi_connected) return AV_UNAVAILABLE;
        openav_hdmi_edid(edid);
        outputs[0].data = (uintptr_t)edid;
        outputs[0].size = OAV_RAW_EDID_SIZE;
        return 0;
    case 0x36: /* ScanIn 4K2K capability; ShellCore +72a040/+72aa69. */
        if (input_count || output_count != 1 || outputs[0].capacity != 4) return INVALID;
        if (!hdmi_connected) return AV_UNAVAILABLE;
        /* Our sink offers 1920x1080 only. Fixed4KMode is a different query. */
        omsc_mzero(edid, 4);
        outputs[0].data = (uintptr_t)edid;
        outputs[0].size = 4;
        return 0;
    default:
        return UNSUPPORTED;
    }
}

static int32_t complete_sync(session *owner, const packet_info *info)
{
    reply_args reply = {UNSUPPORTED, 0, 0, (info->kind & 0x7fff) == 0x41, 0};
    request_input inputs[10];
    reply_output outputs[10];
    uint8_t edid[OAV_RAW_EDID_SIZE];
    if (reply.flags) {
        uint32_t method = word(rx + 12);
        uint32_t input_count = word(rx + 16);
        uint32_t output_count = word(rx + 20);
        size_t cursor = 24;
        /* ServerImpl +23e0 walks the vectors with the kernel-supplied
         * output offset. No output descriptor may read past this region. */
        size_t limit = info->offset ? info->offset : sizeof rx;
        text("[OpenAvControl] synchronous method="); number(method);
        if (limit > sizeof rx || !read_inputs(inputs, input_count, &cursor, limit) ||
            output_count > 10 || output_count > (limit - cursor) / 4) {
            reply.result = INVALID;
        } else {
            for (unsigned i = 0; i < output_count; ++i) {
                /* The client checks descriptor count even on error. Keep
                 * its expected count with zero bytes written on failure. */
                outputs[i] = (reply_output){(uintptr_t)edid, word(rx + cursor), 0};
                cursor += 4;
            }
            reply.count = output_count;
            reply.outputs = (uintptr_t)outputs;
            reply.result = sync_method(owner, method, inputs, input_count,
                                       outputs, output_count, edid);
        }
    }
    text("[OpenAvControl] synchronous method result="); number((uint32_t)reply.result);
    return ipmi(0x232, owner->kid, &reply, sizeof reply);
}
static void connect_client(packet_info *info) {
    unsigned slot;
    for (slot=0;slot<MAX_SESSIONS && sessions[slot].active;++slot) {}
    int32_t result=(int32_t)0x80020018; /* EMFILE: all actual slots allocated. */
    if (slot<MAX_SESSIONS) {
        session *s=&sessions[slot];
        session_config config={sizeof config,(uintptr_t)s};
        session_args args={(uintptr_t)s,(uintptr_t)&config};
        int32_t kid=ipmi(4,-1,&args,sizeof args);
        text("[OpenAvControl] session create="); number((uint32_t)kid);
        if (kid>=0) {
            s->kid=kid; s->active=1; s->client=info->kid;
            /* The reader permit belongs to this allocated connection slot.
             * 7.00 waits/clears it, copies the unavailable snapshot, sets it. */
            if (omsc_sys6(SYS_EVF_SET,evf,1ULL<<(32+slot),0,0,0,0)<0)
                fail("reader permit",-1);
            result=(int32_t)slot;
        } else result=kid;
    }
    int32_t r=ipmi(0x212,info->kid,&result,sizeof result);
    text("[OpenAvControl] connect response="); number((uint32_t)r);
    if (r<0 && slot<MAX_SESSIONS && sessions[slot].active) {
        ipmi(5,sessions[slot].kid,0,0);
        omsc_mzero(&sessions[slot], sizeof sessions[slot]);
    }
}
static void dispatch(packet_info *info) {
    text("[OpenAvControl] receive kind="); number(info->kind);
    text("[OpenAvControl] receive kid="); number(info->kid);
    if (info->kind==1) { connect_client(info); return; }
    uint64_t object;
    omsc_mcpy(&object,rx,sizeof object);
    session *owner=0;
    for (unsigned i=0;i<MAX_SESSIONS;++i)
        if (sessions[i].active && (uintptr_t)&sessions[i]==object &&
            (info->kind==3 ? sessions[i].client==info->kid : sessions[i].kid==(int32_t)info->kid))
            owner=&sessions[i];
    if (info->kind==3) {
        if (!owner) return;
        int32_t result=0;
        int32_t destroyed=ipmi(5,owner->kid,0,0);
        if (destroyed<0) result=destroyed;
        else omsc_mzero(owner, sizeof *owner);
        ipmi(0x222,info->kid,&result,sizeof result); return;
    }
    if(info->kind==0xb0) return; /* Native dispatcher treats wake-only packets this way. */
    if (!owner) {
        text("[OpenAvControl] stale or unowned packet for handle="); number(info->kid);
        return;
    }
    if (info->kind == 0x41 || info->kind == 0x51 ||
        info->kind == 0x8041 || info->kind == 0x8051) {
        int32_t sent = complete_sync(owner, info);
        if (sent < 0) {
            text("[OpenAvControl] synchronous transport result="); number((uint32_t)sent);
        }
        return;
    }
    if (info->kind == 0x43 || info->kind == 0x53) {
        uint32_t method = word(rx + 8);
        uint32_t ticket = word(rx + 12);
        uint32_t selector = 0;
        int32_t status = UNSUPPORTED;
        int32_t method_result = UNSUPPORTED;
        switch (method) {
        case 0x1a: case 0x1c: case 0x1e: case 0x24:
        case 0x28: case 0x2a: case 0x31: case 0x34:
            selector = method + 1; /* Paired issue/retrieval builders in 7.00. */
            break;
        case 0x21: {
            selector = 0x22;
            request_input inputs[10];
            size_t cursor = 20;
            if (info->kind != 0x43 || word(rx + 16) != 2 ||
                !read_inputs(inputs, 2, &cursor, sizeof rx) ||
                inputs[0].length != 8 || inputs[1].length != 0x20 ||
                word(inputs[1].data + 4) > 5) {
                status = INVALID;
            } else {
                /* Original +15a0 allocates a completion bit and validates
                 * the operation class. The operation payload is opaque.
                 * Return its result through the real ticket and event path. */
                method_result = 0;
                status = hdmi_connected ? UNSUPPORTED : AV_UNAVAILABLE;
            }
            break;
        }
        default:
            break;
        }
        if (selector) {
            struct { uint64_t data, size; } output = {(uintptr_t)&status, sizeof status};
            struct { uint32_t selector, ticket; int32_t result; uint32_t count;
                     uint64_t outputs; uint32_t flags, pad; } reply = {
                selector, ticket, method_result, 1, (uintptr_t)&output,
                info->kind == 0x43, 0,
            };
            int32_t sent = ipmi(0x242, owner->kid, &reply, sizeof reply);
            text("[OpenAvControl] async transport result="); number((uint32_t)sent);
        }
        int32_t closed = ipmi(0x444, owner->kid, &method, sizeof method);
        if (closed < 0) {
            text("[OpenAvControl] async dispatch close result="); number((uint32_t)closed);
        }
        return;
    }
    text("[OpenAvControl] unsupported transport kind="); number(info->kind);
}

static void umd_event_loop(int fd) {
    uint32_t req[9];
    /* App announcements establish membership, not ownership of a head.
     * The kernel retains the DCE context and foreground authority. */
    uint32_t apps[32] = {0};
    for (;;) {
        size_t got = 0;
        uint8_t *p = (uint8_t *)req;
        while (got < sizeof(req)) {
            int64_t n = omsc_sys6(SYS_READ, fd, P(p + got), sizeof(req) - got, 0, 0, 0);
            if (n < 0) {
                if (omsc_errno() == EINTR) continue;
                omsc_sys6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
                for (;;) {}
            }
            if (n == 0) {
                omsc_sys6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
                for (;;) {}
            }
            got += (size_t)n;
        }
        text("[OpenAvControl] UMD event id="); number(req[2]);
        text("[OpenAvControl] UMD event argument="); number(req[4]);
        if (req[0] != UMD_MAGIC) {
            text("[OpenAvControl] UMD invalid magic="); number(req[0]);
            omsc_sys6(SYS_EXIT, 1, 0, 0, 0, 0, 0);
            for (;;) {}
        }
        int32_t status = UNSUPPORTED;
        unsigned slot = 0;
        switch (req[2]) {
        case 0x22: /* App present. Native SysCore supplies the app ID at +10. */
            if (!req[4]) {
                status = INVALID;
                break;
            }
            for (; slot < 32 && apps[slot] != req[4]; ++slot) {}
            if (slot == 32) {
                for (slot = 0; slot < 32 && apps[slot]; ++slot) {}
            }
            if (slot == 32) {
                status = (int32_t)0x80020018; /* Initial membership table is full. */
            } else {
                apps[slot] = req[4];
                status = 0;
            }
            break;
        case 0x23: /* App removed. Repeated removal remains harmless. */
            if (!req[4]) {
                status = INVALID;
                break;
            }
            for (; slot < 32 && apps[slot] != req[4]; ++slot) {}
            if (slot < 32) apps[slot] = 0;
            status = 0;
            break;
        default:
            /* 0x14 in vk-07 is a timeout notification before GPU reset.
             * No reset or mode transition is performed by this handler. */
            break;
        }
        uint32_t rep[4] = { UMD_MAGIC, req[2], req[3], (uint32_t)status };
        text("[OpenAvControl] UMD reply status="); number((uint32_t)status);
        size_t sent = 0;
        const uint8_t *rp = (const uint8_t *)rep;
        while (sent < sizeof(rep)) {
            int64_t n = omsc_sys6(SYS_WRITE, fd, P(rp + sent), sizeof(rep) - sent, 0, 0, 0);
            if (n < 0) {
                if (omsc_errno() == EINTR) continue;
                omsc_sys6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
                for (;;) {}
            }
            if (n == 0) break;
            sent += (size_t)n;
        }
    }
}

__attribute__((section(".text.start"))) void _start(void) {
    text("[OpenAvControl] independently authored 7.00 provider starting pid=");
    number(omsc_sys6(SYS_GETPID,0,0,0,0,0,0));
    /* Mount writable tmpfs on /mnt and /system_tmp so SceLncService
     * initializeMountRoot can create /mnt/sandbox/<titleId>_<rand> and
     * nullfs-mount /system_tmp (root md0 is read-only).  /preinst holds the
     * preinst/vsh_asset nullfs source; its mount point comes from
     * prospero/native/md0_mounts.py. */
    {
        char k_fstype[] = "fstype", v_tmpfs[] = "tmpfs";
        char k_fspath[] = "fspath", k_from[] = "from", v_from[] = "tmpfs";
        char v_mnt[] = "/mnt", v_systmp[] = "/system_tmp";
        char v_preinst[] = "/preinst";
        char *mp[3] = { v_mnt, v_systmp, v_preinst };
        for (int i = 0; i < 3; ++i) {
            struct omsc_iovec mi[6];
            mi[0].iov_base = k_fstype; mi[0].iov_len = sizeof(k_fstype);
            mi[1].iov_base = v_tmpfs;  mi[1].iov_len = sizeof(v_tmpfs);
            mi[2].iov_base = k_fspath; mi[2].iov_len = sizeof(k_fspath);
            mi[3].iov_base = mp[i];    mi[3].iov_len = omsc_slen(mp[i]) + 1;
            mi[4].iov_base = k_from;   mi[4].iov_len = sizeof(k_from);
            mi[5].iov_base = v_from;   mi[5].iov_len = sizeof(v_from);
            int64_t mret = omsc_sys6(SYS_NMOUNT, P(mi), 6, 0, 0, 0, 0);
            text("[OpenAvControl] nmount tmpfs -> "); text(mp[i]);
            text(" ret="); number((uint64_t)mret);
        }
    }
    /* Populate standard PS5 /system_data and /user directories on the fresh
     * tmpfs mounts so SceShellCore AppDb (/system_data/priv/mms/appinfo.db,
     * app.db, bgft.db, av_content.db) and LncService can initialize cleanly. */
    static const char std_dirs[] =
        "/system_data\0"
        "/system_data/priv\0"
        "/system_data/priv/mms\0"
        "/system_data/priv/mms/nobackup\0"
        "/system_data/priv/home\0"
        "/system_data/priv/cache\0"
        "/system_data/savedata\0"
        "/system_data/settings\0"
        "/system_data/nobackup\0"
        "/system_data/nobackup/temp\0"
        "/system_data/nobackup/temp/sqlite\0"
        "/system_data/nobackup/temp/sqlite/system\0"
        "/system_data/nobackup/temp/sqlite/other\0"
        "/system_data/nobackup/temp/becore\0"
        "/system_tmp\0"
        "/user\0"
        "/user/home\0"
        "/user/data\0"
        "/user/app\0"
        "/user/appmeta\0"
        "/user/addcont\0"
        "/user/license\0"
        "/user/temp\0"
        "/user/temp/common_temp\0"
        "/user/download\0"
        "/user/bgft\0"
        "/user/devbin\0"
        "/user/devlog\0"
        "/user/devlog/system\0"
        "/user/devlog/app\0"
        "/user/av_contents\0"
        "/user/av_contents/photo\0"
        "/user/av_contents/video\0"
        "/user/av_contents/thumbnails\0"
        "/user/av_contents/sdr\0"
        "/user/av_contents/content_tmp\0"
        "/user/catalog_downloader\0"
        "/user/catalog_downloader/conceptmeta\0"
        "/user/catalog_downloader/appmeta\0"
        "/mnt\0"
        "/mnt/sandbox\0"
        /* Further initializeMountRoot nullfs sources. */
        "/mnt/rnps\0"
        "/mnt/rnps2\0"
        "/mnt/ntb\0"
        "/mnt/ntb/coredump\0"
        "/preinst/vsh_asset\0"
        "/system_data/eap\0"
        "/system_data/nobackup/datatransfer\0"
        "/user/system\0"
        "/user/system/share\0"
        "/user/data/sce_idu\0";
    for (const char *dp = std_dirs; *dp; ) {
        omsc_sys6(SYS_MKDIR, P(dp), 0777, 0, 0, 0, 0);
        omsc_sys6(15 /* SYS_CHMOD */, P(dp), 0777, 0, 0, 0, 0);
        while (*dp) dp++;
        dp++;
    }
    /* Seed /system_data/priv/mms/appinfo.db from /appinfo.db on md0 so
     * SceShellCore AppInfoDaemon::Init() (which opens with READWRITE only)
     * initializes its SQLite connection cleanly on the fresh tmpfs mount. */
    int sdb = (int)omsc_sys6(SYS_OPEN, P("/appinfo.db"), O_RDONLY, 0, 0, 0, 0);
    if (sdb >= 0) {
        int ddb = (int)omsc_sys6(SYS_OPEN, P("/system_data/priv/mms/appinfo.db"),
                                 O_WRONLY | 0x200 | 0x400, 0666, 0, 0, 0); /* O_CREAT|O_TRUNC */
        if (ddb >= 0) {
            uint8_t cbuf[1024];
            int64_t nr, tot = 0;
            while ((nr = omsc_sys6(SYS_READ, sdb, P(cbuf), sizeof cbuf, 0, 0, 0)) > 0) {
                omsc_sys6(SYS_WRITE, ddb, P(cbuf), (size_t)nr, 0, 0, 0);
                tot += nr;
            }
            omsc_sys6(SYS_CLOSE, ddb, 0, 0, 0, 0, 0);
            omsc_sys6(15 /* SYS_CHMOD */, P("/system_data/priv/mms/appinfo.db"), 0666, 0, 0, 0, 0);
            text("[OpenAvControl] seeded /system_data/priv/mms/appinfo.db bytes=");
            number((uint64_t)tot);
        } else {
            text("[OpenAvControl] appinfo.db dst open failed errno=");
            number(omsc_errno());
        }
        omsc_sys6(SYS_CLOSE, sdb, 0, 0, 0, 0, 0);
    } else {
        text("[OpenAvControl] /appinfo.db open failed errno=");
        number(omsc_errno());
    }
    int fd=(int)omsc_sys6(482,P("/SceAvControl"),0xa02,0644,0,0,0); /* O_RDWR|CREAT|EXCL */
    if(fd<0) fail("shm_open",fd);
    if(omsc_sys6(480,fd,0x4000,0,0,0,0)<0) fail("ftruncate",-1);
    int64_t address=omsc_sys6(477,0,0x4000,3,1,fd,0); /* MAP_SHARED */
    if(address<0) fail("mmap",address);
    omsc_sys6(SYS_CLOSE,fd,0,0,0,0,0);
    /* No timing, sink, link, or completed operation is advertised. Native
     * 7.00 uses a non-connected state to return AV unavailable (0x802a0003).
     * Publisher updates require acquiring every live reader permit first. */
    omsc_mzero((void *)(uintptr_t)address,OAV_SNAPSHOT_SIZE);
    evf=(int)omsc_sys6(SYS_EVF_CREATE,P("SceAvControlEvf"),0x121,0,0,0,0);
    if(evf<0) fail("create event flag",evf);
    av_fd=(int)omsc_sys6(SYS_OPEN,P("/dev/av_control"),O_RDWR,0,0,0,0);
    text("[OpenAvControl] native av_control fd="); number((uint64_t)(int64_t)av_fd);
    if(av_fd<0) { text("[OpenAvControl] av_control errno=");number(omsc_errno()); }
    dce_fd=(int)omsc_sys6(SYS_OPEN,P("/dev/dce"),O_RDWR,0,0,0,0);
    text("[OpenAvControl] native dce fd="); number((uint64_t)(int64_t)dce_fd);
    if(dce_fd<0) { text("[OpenAvControl] dce errno=");number(omsc_errno()); }
#ifdef OAV_NATIVE_SDR_MODE
    if (av_fd >= 0 && dce_fd >= 0) {
        int error = openav_program_sdr_mode(av_fd, dce_fd);
        text("[OpenAvControl] native SDR modeset errno="); number(error);
        if (!error) {
            /* Publish before creating the IPC server: no reader has a slot.
             * Only the independently recovered HDMI field is populated. */
            uint32_t connected = 1;
            omsc_mcpy((uint8_t *)(uintptr_t)address + OAV_HDMI_CONNECTED_OFFSET,
                      &connected, sizeof connected);
            hdmi_connected = 1;
        }
    }
#endif
#ifdef OAV_NATIVE_DISPLAY_PROBE
    if (av_fd >= 0) openav_display_probe(av_fd);
#endif
#ifdef OAV_NATIVE_BUFFER_PROBE
    extern void openav_buffer_probe(void);
#ifdef OAV_NATIVE_SDR_MODE
    if (hdmi_connected) openav_buffer_probe();
#else
    openav_buffer_probe();
#endif
#endif
    static uint64_t server_object;
    server_config config={sizeof config,0xf00,0xf00,0,1,1,0,0,0};
    create_args args={(uintptr_t)&server_object,(uintptr_t)"SceSysAvControlIpc",(uintptr_t)&config};
    int32_t server=ipmi(0,0,&args,sizeof args);
    if(server<0) fail("create server",(uint32_t)server);
    text("[OpenAvControl] native IPC server handle="); number(server);
    /* Seed kernel Yarrow /dev/random so read_random_uio / getrandom unblocks.
     * Kernel randomdev_write (0xffffffff8080ed30) hashes each write() into two
     * 8-byte chunks credited with 1 bit each (alternating fast/slow pool), and
     * Yarrow initial seeding requires >= 128 bits (slowthresh=0x80) in the slow
     * pool from k=2 sources. Feed 144 RDRAND/RDTSC-mixed writes (>= 144 slow
     * bits for source 0). */
    int rfd = (int)omsc_sys6(SYS_OPEN, P("/dev/random"), O_WRONLY, 0, 0, 0, 0);
    if (rfd >= 0) {
        uint64_t seed[4];
        uint64_t st = 0x9e3779b97f4a7c15ULL;
        for (int round = 0; round < 144; round++) {
            for (int j = 0; j < 4; j++) {
                uint64_t r = 0;
                uint8_t ok = 0;
                __asm__ volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok));
                if (!ok) {
                    uint32_t lo, hi;
                    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
                    r = ((uint64_t)hi << 32) | lo;
                }
                st ^= r;
                st *= 0xbf58476d1ce4e5b9ULL;
                st ^= st >> 31;
                seed[j] = st;
            }
            omsc_sys6(SYS_WRITE, rfd, P(seed), sizeof(seed), 0, 0, 0);
        }
        omsc_sys6(SYS_CLOSE, rfd, 0, 0, 0, 0, 0);
        text("[OpenAvControl] seeded /dev/random (144 writes)\n");
    }
    int64_t umd_pid = omsc_sys6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    if (umd_pid == 0) {
        omsc_sys6(SYS_CLOSE,60,0,0,0,0,0);
        if (av_fd >= 0) omsc_sys6(SYS_CLOSE, av_fd, 0, 0, 0, 0, 0);
        if (dce_fd >= 0) omsc_sys6(SYS_CLOSE, dce_fd, 0, 0, 0, 0, 0);
        umd_event_loop(UMD_SOCK_FD);
    }
    if (umd_pid < 0) fail("fork UMD handler", umd_pid);
    omsc_sys6(SYS_CLOSE, UMD_SOCK_FD, 0, 0, 0, 0, 0);
    char ready='I';
    if (omsc_sys6(SYS_WRITE,60,P(&ready),1,0,0,0)!=1) fail("startup socket",-1);
    omsc_sys6(SYS_CLOSE,60,0,0,0,0,0);
    for(;;) {
        packet_info info={0};
        omsc_mzero(rx,sizeof rx);
        uint64_t args[4]={(uintptr_t)rx,sizeof rx,(uintptr_t)&info,0};
        int32_t r=ipmi(0x201,server,args,sizeof args);
        if((uint32_t)r==0x80020004) continue;
        if(r<0) fail("receive",(uint32_t)r);
        dispatch(&info);
    }
}
