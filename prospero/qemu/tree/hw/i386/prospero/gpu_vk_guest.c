/*
 * Guest memory as the host GPU sees it.
 *
 * Guest RAM is imported in pieces (VK_EXT_external_memory_host), so a render
 * target or a stored image goes back to where the guest expects it without the
 * CPU: a compute pass tiles it and a copy puts it there, in order with all the
 * other work of the queue. Nobody waits but who reads the memory on the CPU.
 *
 * These submissions have command buffers of their own. They go to the queue at
 * once, ahead of the one that is being recorded: what they store is older.
 * PROSPERO_VK_GUEST=0 turns it off; stores then go through the CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/host-utils.h"
#include "gpu_cp.h"
#include "system/cpus.h"
#include "system/runstate.h"
#include "system/qtest.h"
#include "system/whpx.h"
#include "gpu_vk_internal.h"
#include "gpu_owed.h"
#include "shaders/guest_merge.spv.h"
#include "shaders/guest_pack.spv.h"
#include "shaders/guest_texels.spv.h"
#include "shaders/guest_tile.spv.h"

/* A piece is pinned while it is imported, so not all of the RAM can be. */
#define GUEST_PIECE     (2 * MiB)
#define GUEST_PIECES    1024u           /* 2 GiB */
#define GUEST_SLOTS     PVK_TIME_BESIDE /* 1024: RE3 stores 200 buffers a frame */
#define GUEST_PARTS     24u             /* pieces a buffer may lie in */
#define GUEST_BATCH_SETS 4096u          /* descriptor set ring for batched merges */
#define GUEST_BATCH_MAX  64u            /* max direct stores per batched CB */
#define GUEST_TABS      32u
#define GUEST_TAB_BYTES (256 * KiB)     /* of 64 KiB tiles of 1-byte elements */

typedef struct GuestPiece {
    uint8_t *host;                      /* hash key */
    uint64_t bytes;
    VkDeviceMemory mem;
    VkBuffer buf;
    int state;                          /* PIECE_*, set by who imports it */
    uint32_t place;                     /* in g_mirror, + 1; 0: none */
    bool loaded;                        /* the host GPU has read much of it */
    uint32_t *since;                    /* of each page, see g_mirror */
} GuestPiece;

enum { PIECE_COMING, PIECE_THERE, PIECE_REFUSED };

/* Imports at once while the guest stands still: about 0.3 ms each. */
#define GUEST_AT_ONCE   8u

typedef struct GuestPar {
    uint32_t width, height, bpe, tpr, tw_shift, th_shift, tb, words;
} GuestPar;

typedef struct GuestMergePar {
    uint32_t words, now_at, old_at, to, keep, mask;
} GuestMergePar;

typedef struct GuestPackPar {
    uint32_t words, rec_at, skip, records, bytes, ncomp, num, bits;
} GuestPackPar;

typedef struct GuestTexelPar {
    uint32_t texels, rec_at, lo, hi, to, dwords, load;
} GuestTexelPar;

/* Tables of where the texels of small volumes and arrays lie. */
#define GUEST_VOLUMES       8u
#define GUEST_VOLUME_TEXELS (1u << 18)

static struct {
    VkDevice dev;
    bool failed;
    PfnProsperoVkHostPointer pointer_props;
    GHashTable *pieces;
    uint32_t npieces;
    bool full;
    /*
     * Pinning a piece took 200 ms in a running game (run 475), and 16 are a 4K
     * target: the guest reset its GPU. So a thread does it, and the CPU goes on
     * loading and storing what is not there yet. PROSPERO_VK_GUEST=wait: now.
     */
    bool wait;
    bool running;
    QemuThread thread;
    GAsyncQueue *todo;
    GAsyncQueue *ready;                 /* for pvk_guest_share() */

    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipe, merge, pack, texels;
    VkDescriptorPool pool;
    VkDescriptorPool batch_pool;
    VkDescriptorSet batch_set[GUEST_BATCH_SETS];
    uint64_t batch_set_val[GUEST_BATCH_SETS];
    uint32_t batch_set_next;
    uint64_t batch_set_done;
    VkCommandPool cmds;
    struct {
        VkCommandBuffer cmd;
        VkDescriptorSet set[GUEST_PARTS];
        uint64_t value;                 /* the timeline has it when done */
    } slot[GUEST_SLOTS];
    uint32_t next;
    uint64_t last;                      /* newest value of them */

    /* Linear rows, then the tiled plane; one plane after the other uses it. */
    PvkBuffer scratch;
    /* What lies where in a tile, for each layout seen. */
    PvkBuffer tabs, tabs_up;
    struct {
        uint32_t *tab;                  /* a reference: identifies it */
        uint32_t bpe;
    } tab[GUEST_TABS];
    uint32_t ntabs;
    struct {
        ProsperoImage img;
        uint32_t layers;
        bool valid;
        uint64_t used, value;           /* clock; last submission with it */
        PvkBuffer tab, linear;
    } volume[GUEST_VOLUMES];
    uint64_t volume_clock;
} g_guest;

/*
 * Copies of guest memory in VRAM. RE3 loads 425 MiB a frame that the host GPU
 * itself has stored or loaded before, and at the 4 GB/s that the bus gives
 * (run 501) that is most of the time that the host GPU takes for a frame.
 *
 * What the host GPU writes to guest memory it writes here too, in the same
 * command buffer, so in the order of the queue both are the same. What anybody
 * else writes there has a later epoch than since[] of its page: the page is
 * loaded again (ProsperoDirtyOps.foreign()). since[] is 0 for a page of which
 * there is no copy.
 *
 * Only the ring's command buffer loads pages, and the others run before it. So
 * until it is submitted (`pending`) they may neither use what it has loaded
 * nor take a page for good that it may have written. The same holds while the
 * stores of g_guest_batch wait. PROSPERO_VK_GUEST_MIRROR=0 turns it off, or
 * sets the MiB there may be.
 */
#define MIRROR_PAGE     4096u
#define MIRROR_PAGES    (GUEST_PIECE / MIRROR_PAGE)
#define MIRROR_PLACES   64u             /* pieces in a chunk */
#define MIRROR_CHUNKS   8u
#define MIRROR_CHUNK    ((uint64_t)MIRROR_PLACES * GUEST_PIECE)
#define MIRROR_MIN      (64u * KiB)     /* not worth it for less */
#define MIRROR_SPARE    (256u * MiB)    /* VRAM left for others */
#define MIRROR_AGAIN_US (10 * G_USEC_PER_SEC)

static struct {
    PvkBuffer chunk[MIRROR_CHUNKS];
    uint32_t nchunks;
    struct {
        GuestPiece *piece;
        uint64_t used, serial;
    } place[MIRROR_CHUNKS * MIRROR_PLACES];
    uint64_t clock;
    uint64_t serial;                    /* of the ring's command buffer */
    int64_t next;                       /* no new chunk before that */
    uint64_t busy;                      /* serial of the last that used any */
    bool pending;
    bool growing;
    uint64_t loaded;                    /* bytes over the bus, for the mark */
} g_mirror;

static uint32_t mirror_chunks(void)
{
    static int max = -1;

    if (max < 0) {
        const char *e = getenv("PROSPERO_VK_GUEST_MIRROR");

        max = e && *e ? MIN(atoi(e) / (int)(MIRROR_CHUNK / MiB),
                            (int)MIRROR_CHUNKS) : (int)MIRROR_CHUNKS;
        max = MAX(max, 0);
    }
    return prospero_dirty_ops ? max : 0;
}

/*
 * What the host GPU writes to guest memory goes over the bus only when somebody
 * asks for it, if the mirror has all of the page (gpu_owed.h). Such a page has
 * its place there and since[], and no other contents than there.
 * PROSPERO_VK_OWED=0: everything goes to RAM at once.
 */
#define OWE_FRESH 256u

static struct {
    bool on;
    int thread;                         /* atomic: the recorder */
    /* Taken by the commands being recorded, which write all of them. */
    struct {
        GuestPiece *p;
        uint32_t first, last;
    } fresh[OWE_FRESH];
    uint32_t nfresh;
    uint64_t bytes;                     /* that stayed, for the mark */
} g_owe;

static bool owe_any(const GuestPiece *p)
{
    return p->place && prospero_owed_any(p->host, p->bytes);
}

/* The commands were submitted, or (value 0) will never run. */
static void owe_done(uint64_t value, bool batch)
{
    uint32_t i;

    if (!g_owe.on) {
        return;
    }
    for (i = 0; !batch && !value && i < g_owe.nfresh; i++) {
        GuestPiece *p = g_owe.fresh[i].p;
        uint32_t first = g_owe.fresh[i].first, last = g_owe.fresh[i].last;

        /* RAM still has it all, the mirror perhaps not. */
        prospero_owed_back(p->host, first, last);
        memset(p->since + first, 0,
               (last - first + 1u) * sizeof(p->since[0]));
    }
    if (!batch) {
        g_owe.nfresh = 0;
        if (g_owe.bytes) {
            gpu_frame_mark("owed-kept", g_owe.bytes, 0, 0, value);
            g_owe.bytes = 0;
        }
    }
    prospero_owed_sent(value ? value : g_pvk.submit_value, batch);
}

/* Not for a piece that owe_any(). */
static void mirror_leave(uint32_t place)
{
    GuestPiece *p = g_mirror.place[place].piece;

    if (p) {
        p->place = 0;
        memset(p->since, 0, MIRROR_PAGES * sizeof(p->since[0]));
        g_mirror.place[place].piece = NULL;
    }
}

/* Something was recorded that will not run. */
static void mirror_forget(void)
{
    uint32_t i, k;

    owe_done(0, false);
    for (i = 0; i < g_mirror.nchunks * MIRROR_PLACES; i++) {
        GuestPiece *p = g_mirror.place[i].piece;

        if (!p || !owe_any(p)) {
            mirror_leave(i);
            continue;
        }
        /* What is owed is not of those commands. */
        for (k = 0; k < MIRROR_PAGES; k++) {
            if (!prospero_owed_any(p->host + k * MIRROR_PAGE, MIRROR_PAGE)) {
                p->since[k] = 0;
            }
        }
    }
}

/* Have it in RAM, so that its place can go. False: not now. */
static bool mirror_settle(uint32_t place)
{
    GuestPiece *p = g_mirror.place[place].piece;

    if (p && owe_any(p)) {
        if (prospero_owed_is_open(p->host)) {
            return false;
        }
        prospero_owed_settle(p->host, p->bytes, false);
    }
    return true;
}

void pvk_mirror_submitted(void)
{
    g_mirror.pending = false;
    g_mirror.serial++;                  /* never that of `busy` at first */
}

static bool guest_batch_waits(void);

bool pvk_guest_trim(uint64_t bytes)
{
    bool any = false;
    uint32_t i;

    /* pvk_defer_buffer() knows of a batch, not of any other command buffer. */
    if (!pvk_batch_is_open() && g_mirror.busy == g_mirror.serial) {
        return false;
    }
    /* What waits in g_guest_batch may write there; so may who asks for more. */
    while (g_mirror.nchunks && bytes && !g_mirror.growing &&
           !guest_batch_waits()) {
        for (i = 0; i < MIRROR_PLACES; i++) {
            if (!mirror_settle((g_mirror.nchunks - 1u) * MIRROR_PLACES + i)) {
                return any;
            }
        }
        g_mirror.nchunks--;
        for (i = 0; i < MIRROR_PLACES; i++) {
            mirror_leave(g_mirror.nchunks * MIRROR_PLACES + i);
        }
        pvk_defer_buffer(&g_mirror.chunk[g_mirror.nchunks]);
        g_mirror.next = g_get_monotonic_time() + MIRROR_AGAIN_US;
        bytes -= MIN(bytes, MIRROR_CHUNK);
        any = true;
    }
    return any;
}

static VkBuffer mirror_buf(const GuestPiece *p)
{
    return g_mirror.chunk[(p->place - 1u) / MIRROR_PLACES].buf;
}

static VkDeviceSize mirror_at(const GuestPiece *p)
{
    return (uint64_t)((p->place - 1u) % MIRROR_PLACES) * GUEST_PIECE;
}

static void mirror_touch(const GuestPiece *p)
{
    g_mirror.place[p->place - 1u].used = ++g_mirror.clock;
    g_mirror.place[p->place - 1u].serial = g_mirror.serial;
    g_mirror.busy = g_mirror.serial;
}

/* A place for the piece: a free one, a new one, or that of the least used. */
static bool mirror_take(GuestPiece *p)
{
    uint32_t i, best = UINT32_MAX;

    if (p->place) {
        return true;
    }
    if (guest_batch_waits()) {
        return false;                   /* it may write to any of them */
    }
    for (i = 0; i < g_mirror.nchunks * MIRROR_PLACES; i++) {
        if (!g_mirror.place[i].piece) {
            break;
        }
        /* The ring's command buffer would find another piece's bytes there. */
        if (g_mirror.place[i].serial != g_mirror.serial &&
            (best == UINT32_MAX ||
             g_mirror.place[i].used < g_mirror.place[best].used)) {
            best = i;
        }
    }
    if (i == g_mirror.nchunks * MIRROR_PLACES) {
        int64_t now = g_get_monotonic_time();

        if (g_mirror.nchunks < mirror_chunks() && now >= g_mirror.next) {
            g_mirror.growing = true;
            if ((g_mirror.nchunks < 4u
                 ? pvk_device_room_or_trim(MIRROR_CHUNK + MIRROR_SPARE)
                 : pvk_device_room(MIRROR_CHUNK + MIRROR_SPARE)) &&
                pvk_device_buffer(&g_mirror.chunk[g_mirror.nchunks],
                                  MIRROR_CHUNK)) {
                g_mirror.nchunks++;
                best = i;
            } else {
                g_mirror.next = now + G_USEC_PER_SEC;
            }
            g_mirror.growing = false;
        }
        i = best;
    }
    if (i == UINT32_MAX || !mirror_settle(i)) {
        return false;
    }
    if (!p->since) {
        p->since = g_new0(uint32_t, MIRROR_PAGES);
    }
    mirror_leave(i);
    g_mirror.place[i].piece = p;
    p->place = i + 1u;
    return true;
}

static void ram_use(const GuestPiece *p, VkDeviceSize at, VkDeviceSize size);

/*
 * `size` bytes at `at` of the piece, from its copy: where that is, or 0 to
 * load them from guest memory at `pa`. `ring`: `cmd` is the ring's.
 */
static VkBuffer mirror_load(VkCommandBuffer cmd, GuestPiece *p, uint64_t pa,
                            VkDeviceSize at, VkDeviceSize size, bool ring,
                            VkDeviceSize *from)
{
    unsigned long stale[BITS_TO_LONGS(MIRROR_PAGES)] = { 0 };
    uint32_t first = at / MIRROR_PAGE, n, i, end, nc = 0, now;
    VkBufferCopy c[64];
    bool fill = ring && size >= MIRROR_MIN && !guest_batch_waits();

    if (!mirror_chunks() ||
        (!ring && (g_mirror.pending || size < MIRROR_MIN))) {
        return 0;
    }
    if (fill) {
        p->loaded = true;
    }
    if (!p->place && !(fill && mirror_take(p))) {
        return 0;
    }
    n = (at + size - 1u) / MIRROR_PAGE - first + 1u;
    if (!prospero_cp_foreign(pa, size, p->since + first, stale, &now)) {
        return 0;
    }
    for (i = find_first_bit(stale, n); i < n; i = find_next_bit(stale, n, end)) {
        end = find_next_zero_bit(stale, n, i);
        if (prospero_owed_any(p->host + (uint64_t)(first + i) * MIRROR_PAGE,
                              (uint64_t)(end - i) * MIRROR_PAGE)) {
            static bool told;

            if (!told) {
                told = true;
                qemu_log("prospero-vk: BUG: owed memory 0x%" PRIx64 " was "
                         "written by others\n", pa);
            }
            return 0;
        }
        if (!fill || nc == ARRAY_SIZE(c)) {
            return 0;
        }
        c[nc].srcOffset = (uint64_t)(first + i) * MIRROR_PAGE;
        c[nc].dstOffset = mirror_at(p) + c[nc].srcOffset;
        c[nc].size = MIN((uint64_t)(first + end) * MIRROR_PAGE, p->bytes) -
                     c[nc].srcOffset;
        nc++;
    }
    if (nc) {
        for (i = 0; i < nc; i++) {
            g_mirror.loaded += c[i].size;
            ram_use(p, c[i].srcOffset, c[i].size);
        }
        pvk_barrier_gpu_only(cmd);
        g_pvk.cmd_copy_buffer(cmd, p->buf, mirror_buf(p), nc, c);
        pvk_barrier(cmd, PVK_STAGE_TRANSFER,
                    PVK_STAGE_TRANSFER | PVK_STAGE_COMPUTE,
                    PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_SHADER_READ);
        g_mirror.pending = true;
        for (i = find_first_bit(stale, n); i < n;
             i = find_next_bit(stale, n, i + 1u)) {
            p->since[first + i] = now;
        }
    }
    mirror_touch(p);
    *from = mirror_at(p) + at;
    return mirror_buf(p);
}

/* May there be a copy of some of these bytes? Then what is written goes there. */
static bool mirror_has(const GuestPiece *p, VkDeviceSize at, VkDeviceSize size)
{
    uint64_t i;

    for (i = at / MIRROR_PAGE; p->place && size &&
         i <= (at + size - 1u) / MIRROR_PAGE; i++) {
        if (p->since[i]) {
            return true;
        }
    }
    return false;
}

/* These bytes are written, and not here. None of them is owed. */
static void mirror_drop(GuestPiece *p, VkDeviceSize at, VkDeviceSize size)
{
    if (p->place && size) {
        uint64_t first = at / MIRROR_PAGE;

        if (prospero_owed_any(p->host + at, size)) {
            qemu_log("prospero-vk: BUG: owed memory is written in RAM\n");
        }
        memset(p->since + first, 0,
               ((at + size - 1u) / MIRROR_PAGE - first + 1u) *
               sizeof(p->since[0]));
    }
}

/*
 * `cmd`, not the ring's, writes these bytes to guest memory: here as well.
 * Without `from`, `value` everywhere.
 */
static void mirror_put(VkCommandBuffer cmd, GuestPiece *p, VkDeviceSize at,
                       VkDeviceSize size, VkBuffer from, VkDeviceSize off,
                       uint32_t value)
{
    bool good = !g_mirror.pending && !guest_batch_waits();
    VkBufferCopy c = { off, 0, size };

    if (!mirror_chunks() ||
        !(mirror_has(p, at, size) ||
          (good && p->loaded && size >= MIRROR_MIN && mirror_take(p)))) {
        return;
    }
    c.dstOffset = mirror_at(p) + at;
    if (from) {
        g_pvk.cmd_copy_buffer(cmd, from, mirror_buf(p), 1, &c);
    } else {
        g_pvk.cmd_fill_buffer(cmd, mirror_buf(p), c.dstOffset, size, value);
    }
    mirror_touch(p);
    if (good) {
        uint32_t now = prospero_dirty_ops->now();
        uint64_t i = DIV_ROUND_UP(at, MIRROR_PAGE);

        /* A page of which it writes only a part is as good as before. */
        for (; (i + 1u) * MIRROR_PAGE <= at + size; i++) {
            p->since[i] = now;
        }
    }
}

static void mirror_store(VkCommandBuffer cmd, GuestPiece *p, VkDeviceSize at,
                         VkDeviceSize size, VkBuffer from, VkDeviceSize off)
{
    mirror_put(cmd, p, at, size, from, off, 0);
}

/*
 * As mirror_load(), but 0 is an answer for the first *size bytes alone: those
 * after them may be owed, and then RAM does not have them.
 */
static VkBuffer mirror_read(VkCommandBuffer cmd, GuestPiece *p, uint64_t pa,
                            VkDeviceSize at, VkDeviceSize *size, bool ring,
                            VkDeviceSize *from)
{
    VkBuffer buf = mirror_load(cmd, p, pa, at, *size, ring, from);
    bool owed;

    if (buf || !p->place || !prospero_owed_any(p->host + at, *size)) {
        return buf;
    }
    *size = prospero_owed_run(p->host + at, *size, &owed);
    if (!owed) {
        return 0;
    }
    mirror_touch(p);
    *from = mirror_at(p) + at;
    return mirror_buf(p);
}

/*
 * The commands being recorded write the first *size bytes at `at` of the piece,
 * at `pa` for the guest. True: only to the mirror. `whole`: all of these bytes,
 * whatever was there; else what the mirror has is changed in part. `batch`:
 * they are those of g_guest_batch.
 */
static bool guest_owe(GuestPiece *p, uint64_t pa, VkDeviceSize at,
                      VkDeviceSize *size, bool whole, bool batch)
{
    unsigned long stale[BITS_TO_LONGS(MIRROR_PAGES)] = { 0 };
    ProsperoOwedCopy c = { 0 };
    uint32_t first, last, i, now;
    bool owed;

    if (!g_owe.on) {
        return false;
    }
    qatomic_set(&g_owe.thread, qemu_get_thread_id());
    if (p->place && prospero_owed_any(p->host + at, *size)) {
        *size = prospero_owed_run(p->host + at, *size, &owed);
        if (owed) {
            owed = prospero_owed_touch(p->host + at, *size, batch);
            if (owed) {
                mirror_touch(p);
                g_owe.bytes += *size;
            }
            return owed;
        }
    }
    if (*size < MIRROR_MIN || p->bytes != GUEST_PIECE ||
        (uintptr_t)p->host % GUEST_PIECE || pa < at || g_mirror.pending ||
        (!batch && guest_batch_waits()) ||
        (whole ? g_owe.nfresh == OWE_FRESH : !p->place)) {
        return false;
    }
    if (whole) {
        first = DIV_ROUND_UP(at, MIRROR_PAGE);
        last = (at + *size) / MIRROR_PAGE - 1u;
    } else {
        first = at / MIRROR_PAGE;
        last = (at + *size - 1u) / MIRROR_PAGE;
        for (i = first; i <= last; i++) {
            if (!p->since[i]) {
                return false;
            }
        }
        /* A page at either end may be owed for what is beside it. */
        if (prospero_owed_any(p->host + (uint64_t)first * MIRROR_PAGE,
                              (uint64_t)(last - first + 1u) * MIRROR_PAGE)) {
            return false;
        }
    }
    if (!prospero_owed_ready(p->host) ||
        (!p->place && !(p->loaded && mirror_take(p)))) {
        return false;
    }
    if (whole && at % MIRROR_PAGE) {
        *size = (uint64_t)first * MIRROR_PAGE - at;
        return false;
    }
    c.from = (uint64_t)mirror_buf(p);
    c.from_at = mirror_at(p);
    c.to = (uint64_t)p->buf;
    if (!prospero_owed_take(p->host, pa - at, first, last, &c, batch)) {
        return false;
    }
    if (whole) {
        *size = (uint64_t)(last + 1u) * MIRROR_PAGE - at;
        now = prospero_dirty_ops->now();
        for (i = first; i <= last; i++) {
            p->since[i] = now;
        }
        g_owe.fresh[g_owe.nfresh].p = p;
        g_owe.fresh[g_owe.nfresh].first = first;
        g_owe.fresh[g_owe.nfresh++].last = last;
    } else if (!prospero_cp_foreign(pa - at + (uint64_t)first * MIRROR_PAGE,
                                    (uint64_t)(last - first + 1u) * MIRROR_PAGE,
                                    p->since + first, stale, &now) ||
               !bitmap_empty(stale, last - first + 1u)) {
        prospero_owed_back(p->host, first, last);
        return false;
    }
    mirror_touch(p);
    g_owe.bytes += *size;
    return true;
}

/* The CPU, or commands that know only RAM, are to use these bytes. */
static void guest_settle(const ProsperoPhysRun *run, int n, uint64_t bytes)
{
    int i;

    if (!g_owe.on || !qatomic_read(&prospero_ram_away)) {
        return;
    }
    qatomic_set(&g_owe.thread, qemu_get_thread_id());
    for (i = 0; i < n && bytes; i++) {
        uint64_t pa = run[i].lo, len = MIN(run[i].hi - pa, bytes);

        bytes -= len;
        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            uint64_t some = MIN(len, GUEST_PIECE - pa % GUEST_PIECE);

            if (host) {
                prospero_owed_settle(host, some, true);
            }
            pa += some;
            len -= some;
        }
    }
}

static void guest_piece_free(gpointer data)
{
    GuestPiece *p = data;

    g_free(p->since);
    g_free(p);
}

static uint64_t piece_hash_of(const uint8_t *host)
{
    return (uintptr_t)host / GUEST_PIECE;
}

static void *guest_import_thread(void *opaque);

/* One at a time: they are rare, and the bus is shared anyway. */
static struct {
    QemuMutex lock;
    bool there;                         /* the lock */
    VkDevice dev;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
} g_owe_copy;

static bool owe_copy_init(void)
{
    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = 2u /* RESET_COMMAND_BUFFER */,
        .queueFamilyIndex = g_pvk.copy_family,
    };
    VkCommandBufferAllocateInfo cbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

    if (!g_owe_copy.there) {
        qemu_mutex_init(&g_owe_copy.lock);
        g_owe_copy.there = true;
    }
    if (g_owe_copy.dev == g_pvk.dev) {
        return true;
    }
    if (g_pvk.create_command_pool(g_pvk.dev, &cpi, NULL,
                                  &g_owe_copy.pool) != VK_SUCCESS) {
        return false;
    }
    cbi.commandPool = g_owe_copy.pool;
    if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                       &g_owe_copy.cmd) != VK_SUCCESS ||
        g_pvk.create_fence(g_pvk.dev, &fi, NULL,
                           &g_owe_copy.fence) != VK_SUCCESS) {
        return false;
    }
    g_owe_copy.dev = g_pvk.dev;
    return true;
}

static bool owe_copy(const ProsperoOwedCopy *c, const unsigned long *pages)
{
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };
    VkBufferCopy r[MIRROR_PAGES / 2u];
    uint32_t n = 0, i, end;
    bool ok;

    for (i = find_first_bit(pages, MIRROR_PAGES); i < MIRROR_PAGES;
         i = find_next_bit(pages, MIRROR_PAGES, end)) {
        end = find_next_zero_bit(pages, MIRROR_PAGES, i);
        r[n].srcOffset = c->from_at + (uint64_t)i * MIRROR_PAGE;
        r[n].dstOffset = (uint64_t)i * MIRROR_PAGE;
        r[n++].size = (uint64_t)(end - i) * MIRROR_PAGE;
    }
    qemu_mutex_lock(&g_owe_copy.lock);
    ok = g_pvk.ready && g_owe_copy.dev == g_pvk.dev &&
         g_pvk.begin_command_buffer(g_owe_copy.cmd, &bi) == VK_SUCCESS;
    if (ok) {
        /* RAM may just have been written by a copy that is before this one. */
        pvk_barrier(g_owe_copy.cmd, PVK_STAGE_ALL, PVK_STAGE_TRANSFER,
                    0x10000u /* MEMORY_WRITE */,
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        g_pvk.cmd_copy_buffer(g_owe_copy.cmd, (VkBuffer)c->from,
                              (VkBuffer)c->to, n, r);
        pvk_barrier(g_owe_copy.cmd, PVK_STAGE_TRANSFER, PVK_STAGE_HOST,
                    PVK_ACCESS_TRANSFER_WRITE, PVK_ACCESS_HOST_READ);
        ok = g_pvk.end_command_buffer(g_owe_copy.cmd) == VK_SUCCESS &&
             pvk_copy_now(g_owe_copy.cmd, g_owe_copy.fence, c->value);
    }
    qemu_mutex_unlock(&g_owe_copy.lock);
    return ok;
}

static uint64_t guest_batch_submit(const ProsperoPhysRun *lbl_run, int lbl_n,
                                   const uint32_t *lbl_le, uint32_t lbl_bytes);

static bool owe_send(void)
{
    if (qatomic_read(&g_owe.thread) != qemu_get_thread_id()) {
        return false;
    }
    if (guest_batch_waits()) {
        guest_batch_submit(NULL, 0, NULL, 0);
    }
    return true;
}

static void owe_init(void)
{
    static const ProsperoOwedOps ops = { .copy = owe_copy, .send = owe_send };

    memset(&g_owe, 0, sizeof(g_owe));
    g_owe.on = g_strcmp0(getenv("PROSPERO_VK_OWED"), "0") != 0 &&
               mirror_chunks() && pvk_can_copy_now() &&
               (whpx_enabled() || qtest_enabled()) && owe_copy_init() &&
               prospero_owed_init(prospero_dirty_ram(), &ops);
    if (g_owe.on) {
        qemu_log("prospero-vk: results stay in VRAM until they are asked "
                 "for\n");
    }
}

static bool guest_init(void)
{
    static int on = -1;
    VkShaderModuleCreateInfo mci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(pvk_guest_tile_spv),
        .pCode = pvk_guest_tile_spv,
    };
    VkDescriptorSetLayoutBinding bindings[3];
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = ARRAY_SIZE(bindings),
        .pBindings = bindings,
    };
    VkPushConstantRange range = {
        .stageFlags = 0x20 /* COMPUTE */,
        .size = sizeof(GuestPar),
    };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &g_guest.set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkDescriptorPoolSize size = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        3u * GUEST_PARTS * GUEST_SLOTS
    };
    VkDescriptorPoolCreateInfo dpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = GUEST_PARTS * GUEST_SLOTS,
        .poolSizeCount = 1,
        .pPoolSizes = &size,
    };
    VkDescriptorSetLayout layouts[GUEST_PARTS];
    VkDescriptorSetAllocateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = GUEST_PARTS,
        .pSetLayouts = layouts,
    };
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = 0x20 /* COMPUTE */,
            .pName = "main",
        },
    };
    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = 2u /* RESET_COMMAND_BUFFER */,
        .queueFamilyIndex = g_pvk.family,
    };
    uint32_t i;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_GUEST"), "0") != 0;
    }
    if (g_guest.dev == g_pvk.dev) {
        return on && !g_guest.failed;
    }
    /* After a device loss the old handles died with their device. */
    pvk_guest_stop();
    for (i = 0; i < g_guest.ntabs; i++) {
        ProsperoSurfWalkInfo wi = { .tab = g_guest.tab[i].tab };

        prospero_surf_walk_info_clear(&wi);
    }
    if (g_guest.pieces) {
        g_hash_table_destroy(g_guest.pieces);
    }
    memset(&g_guest, 0, sizeof(g_guest));
    memset(&g_mirror, 0, sizeof(g_mirror));     /* gone with the device */
    g_mirror.serial = 1;
    g_guest.dev = g_pvk.dev;
    qatomic_set(&prospero_gpu_guest_reads, 0);
    g_guest.failed = true;
    if (!on || !g_pvk.has_host_memory || !g_pvk.timeline) {
        return false;
    }
    g_guest.pieces = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                           guest_piece_free);
    g_guest.pointer_props = (PfnProsperoVkHostPointer)
        g_pvk.gdpa(g_pvk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    for (i = 0; i < ARRAY_SIZE(bindings); i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = 0x20 /* COMPUTE */,
        };
    }
    if (!g_guest.pointer_props ||
        g_pvk.create_set_layout(g_pvk.dev, &dli, NULL,
                                &g_guest.set_layout) != VK_SUCCESS ||
        g_pvk.create_pipeline_layout(g_pvk.dev, &pli, NULL,
                                     &g_guest.layout) != VK_SUCCESS ||
        g_pvk.create_shader_module(g_pvk.dev, &mci, NULL,
                                   &ci.stage.module) != VK_SUCCESS ||
        g_pvk.create_descriptor_pool(g_pvk.dev, &dpi, NULL,
                                     &g_guest.pool) != VK_SUCCESS ||
        g_pvk.create_command_pool(g_pvk.dev, &cpi, NULL,
                                  &g_guest.cmds) != VK_SUCCESS) {
        goto fail;
    }
    ci.layout = g_guest.layout;
    dsi.descriptorPool = g_guest.pool;
    QEMU_BUILD_BUG_ON(GUEST_PARTS < PVK_GUEST_PLANES);
    for (i = 0; i < GUEST_PARTS; i++) {
        layouts[i] = g_guest.set_layout;
    }
    if (g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_guest.pipe) != VK_SUCCESS) {
        goto fail;
    }
    mci.codeSize = sizeof(pvk_guest_merge_spv);
    mci.pCode = pvk_guest_merge_spv;
    if (g_pvk.create_shader_module(g_pvk.dev, &mci, NULL,
                                   &ci.stage.module) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_guest.merge) != VK_SUCCESS) {
        goto fail;
    }
    mci.codeSize = sizeof(pvk_guest_pack_spv);
    mci.pCode = pvk_guest_pack_spv;
    if (g_pvk.create_shader_module(g_pvk.dev, &mci, NULL,
                                   &ci.stage.module) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_guest.pack) != VK_SUCCESS) {
        goto fail;
    }
    mci.codeSize = sizeof(pvk_guest_texels_spv);
    mci.pCode = pvk_guest_texels_spv;
    if (g_pvk.create_shader_module(g_pvk.dev, &mci, NULL,
                                   &ci.stage.module) != VK_SUCCESS ||
        g_pvk.create_compute_pipelines(g_pvk.dev, g_pvk.pipeline_cache, 1, &ci,
                                       NULL, &g_guest.texels) != VK_SUCCESS) {
        goto fail;
    }
    for (i = 0; i < GUEST_SLOTS; i++) {
        VkCommandBufferAllocateInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_guest.cmds,
            .commandBufferCount = 1,
        };

        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           &g_guest.slot[i].cmd) !=
            VK_SUCCESS ||
            g_pvk.allocate_sets(g_pvk.dev, &dsi, g_guest.slot[i].set) !=
            VK_SUCCESS) {
            goto fail;
        }
    }
    {
        VkDescriptorPoolSize bsize = {
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3u * GUEST_BATCH_SETS
        };
        VkDescriptorPoolCreateInfo bdpi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = GUEST_BATCH_SETS,
            .poolSizeCount = 1,
            .pPoolSizes = &bsize,
        };
        g_autofree VkDescriptorSetLayout *blayouts =
            g_new(VkDescriptorSetLayout, GUEST_BATCH_SETS);
        VkDescriptorSetAllocateInfo bdsi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorSetCount = GUEST_BATCH_SETS,
            .pSetLayouts = blayouts,
        };

        for (i = 0; i < GUEST_BATCH_SETS; i++) {
            blayouts[i] = g_guest.set_layout;
        }
        if (g_pvk.create_descriptor_pool(g_pvk.dev, &bdpi, NULL,
                                         &g_guest.batch_pool) != VK_SUCCESS) {
            goto fail;
        }
        bdsi.descriptorPool = g_guest.batch_pool;
        if (g_pvk.allocate_sets(g_pvk.dev, &bdsi,
                                g_guest.batch_set) != VK_SUCCESS) {
            goto fail;
        }
    }
    if (!pvk_device_buffer(&g_guest.tabs, GUEST_TABS * GUEST_TAB_BYTES) ||
        !pvk_host_buffer(&g_guest.tabs_up, GUEST_TABS * GUEST_TAB_BYTES)) {
        goto fail;
    }
    g_guest.failed = false;
    owe_init();
    g_guest.wait = !g_strcmp0(getenv("PROSPERO_VK_GUEST"), "wait");
    if (!g_guest.wait) {
        g_guest.todo = g_async_queue_new();
        g_guest.ready = g_async_queue_new();
        g_guest.running = true;
        qemu_thread_create(&g_guest.thread, "prospero-import",
                           guest_import_thread, g_guest.todo,
                           QEMU_THREAD_JOINABLE);
    }
    return true;

fail:
    qemu_log_mask(LOG_UNIMP, "prospero-vk: guest memory is not shared with "
                  "the host GPU\n");
    return false;
}

/* Any thread: `p` has its place and size. */
/* What of an import needs no care: it takes most of the time. */
static void guest_import_begin(GuestPiece *p, int64_t *t)
{
    uint64_t at;

    t[0] = g_get_monotonic_time();
    /* Pages that are not resident come one by one while they are pinned. */
    for (at = 0; at < p->bytes; at += 4096u) {
        (void)*(volatile uint8_t *)(p->host + at);
    }
    t[1] = g_get_monotonic_time();
}

static bool guest_import(GuestPiece *p)
{
    uint32_t both[2] = { g_pvk.family, g_pvk.copy_family };
    ProsperoVkExternalBuffer ext = {
        .sType = 1000072000 /* EXTERNAL_MEMORY_BUFFER_CREATE_INFO */,
        .handleTypes = 0x80u /* HOST_ALLOCATION */,
    };
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &ext,
        .size = p->bytes,
        /* TRANSFER_SRC | TRANSFER_DST | STORAGE_BUFFER */
        .usage = 0x1u | 0x2u | 0x20u,
        .sharingMode = g_pvk.copy_queue != 0 /* CONCURRENT */,
        .queueFamilyIndexCount = g_pvk.copy_queue ? 2u : 0,
        .pQueueFamilyIndices = both,
    };
    ProsperoVkHostPointerProps props = {
        .sType = 1000178001 /* MEMORY_HOST_POINTER_PROPERTIES_EXT */,
    };
    ProsperoVkImportHost import = {
        .sType = 1000178000 /* IMPORT_MEMORY_HOST_POINTER_INFO_EXT */,
        .handleType = 0x80u /* HOST_ALLOCATION */,
        .pHostPointer = p->host,
    };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import,
        .allocationSize = p->bytes,
    };
    VkMemoryRequirements req;
    int64_t t[4];
    uint32_t bits;

    if (!p->bytes || ((uintptr_t)p->host & 4095u)) {
        return false;
    }
    guest_import_begin(p, t);
    if (g_guest.pointer_props(g_guest.dev, 0x80u, p->host, &props) !=
        VK_SUCCESS) {
        return false;
    }
    t[2] = g_get_monotonic_time();
    if (g_pvk.create_buffer(g_guest.dev, &bi, NULL, &p->buf) != VK_SUCCESS) {
        p->buf = 0;
        return false;
    }
    g_pvk.buffer_requirements(g_guest.dev, p->buf, &req);
    bits = req.memoryTypeBits & props.memoryTypeBits;
    ai.memoryTypeIndex = bits ? ctz32(bits) : 0;
    if (!bits || req.size > p->bytes ||
        g_pvk.allocate_memory(g_guest.dev, &ai, NULL, &p->mem) != VK_SUCCESS ||
        g_pvk.bind_buffer_memory(g_guest.dev, p->buf, p->mem, 0) !=
        VK_SUCCESS) {
        g_pvk.destroy_buffer(g_guest.dev, p->buf, NULL);
        if (p->mem) {
            g_pvk.free_memory(g_guest.dev, p->mem, NULL);
        }
        p->mem = 0;
        p->buf = 0;
        return false;
    }
    t[3] = g_get_monotonic_time();
    /* In microseconds: reading its pages, asking about them, the import. */
    gpu_frame_mark("guest-import", (uintptr_t)p->host, t[1] - t[0],
                   t[2] - t[1], t[3] - t[2]);
    return true;
}

static void *guest_import_thread(void *opaque)
{
    GAsyncQueue *todo = opaque;
    GuestPiece *p;

    /* The queue itself: no more. */
    while ((p = g_async_queue_pop(todo)) != opaque) {
        if (qatomic_read(&prospero_gpu_shares)) {
            int64_t t[2];

            if (p->bytes && !((uintptr_t)p->host & 4095u)) {
                guest_import_begin(p, t);
            }
            g_async_queue_push(g_guest.ready, p);
            continue;
        }
        qatomic_store_release(&p->state, guest_import(p) ? PIECE_THERE
                                                         : PIECE_REFUSED);
    }
    return NULL;
}

/*
 * Windows pins memory by reading the start of each of its pages and writing it
 * back. What somebody else writes there in between is lost: about one in ten
 * thousand such writes, measured, and nothing tells of it. So this is done
 * when nobody writes: on the GPU thread, between two rounds of the queues, with
 * the vCPUs stopped and under the BQL, which devices write under.
 * PROSPERO_VK_GUEST=wait does without, for tests.
 */
void pvk_guest_share(void)
{
    GuestPiece *p;
    uint32_t n = 0;
    bool stop;

    if (!g_guest.running || g_guest.dev != g_pvk.dev || !g_pvk.ready ||
        g_async_queue_length(g_guest.ready) <= 0) {
        return;
    }
    GPU_FRAME_SCOPE(span, "guest-share");
    stop = runstate_is_running();
    if (stop) {
        pause_all_vcpus();
    }
    while (n < GUEST_AT_ONCE && (p = g_async_queue_try_pop(g_guest.ready))) {
        qatomic_store_release(&p->state, guest_import(p) ? PIECE_THERE
                                                         : PIECE_REFUSED);
        n++;
    }
    if (stop) {
        resume_all_vcpus();
    }
    gpu_frame_end(&span);
}

/* Before the device goes, or the pieces. */
void pvk_guest_stop(void)
{
    if (g_guest.running) {
        while (g_async_queue_try_pop(g_guest.todo)) {
            /* never imported */
        }
        g_async_queue_push(g_guest.todo, g_guest.todo);
        qemu_thread_join(&g_guest.thread);
        g_async_queue_unref(g_guest.todo);
        g_async_queue_unref(g_guest.ready);
        g_guest.running = false;
        g_guest.failed = true;
    }
}

/* The piece with `host`, a pointer into guest RAM [ram, end), if it is there. */
static GuestPiece *guest_piece(uint8_t *host, uint8_t *ram, uint8_t *end)
{
    uint64_t key = piece_hash_of(host);
    uint8_t *from = (uint8_t *)(uintptr_t)(key * GUEST_PIECE);
    uint8_t *to = MIN(from + GUEST_PIECE, end);
    GuestPiece *p = g_hash_table_lookup(g_guest.pieces, &key);

    if (p) {
        return qatomic_load_acquire(&p->state) == PIECE_THERE ? p : NULL;
    }
    if (g_guest.npieces == GUEST_PIECES) {
        if (!g_guest.full) {
            g_guest.full = true;
            qemu_log("prospero-vk: the host GPU shares %u MiB of guest memory, "
                     "no more\n", (uint32_t)(GUEST_PIECES * GUEST_PIECE / MiB));
        }
        return NULL;
    }
    p = g_new0(GuestPiece, 1);
    from = MAX(from, ram);
    p->host = from;
    p->bytes = (to - from) & ~4095ull;
    g_hash_table_insert(g_guest.pieces, g_memdup2(&key, sizeof(key)), p);
    g_guest.npieces++;
    if (g_guest.running) {
        g_async_queue_push(g_guest.todo, p);
        return NULL;
    }
    p->state = guest_import(p) ? PIECE_THERE : PIECE_REFUSED;
    return p->state == PIECE_THERE ? p : NULL;
}

/*
 * A surface goes to guest memory in two steps: the drawing queue lays it out
 * in `room`, the copy queue takes it over the bus, 48 ms a frame of RE3 (run
 * 502) in which the other goes on. What the drawing queue does with the same
 * guest memory later waits for the copy, there; labels go through the copy
 * queue as well, so whoever sees one finds what was stored before it.
 * PROSPERO_VK_COPY_QUEUE=0: all on one queue; PROSPERO_VK_COPY_ROOM: MiB.
 */
#define COPY_SLOTS  256u
#define COPY_RANGES 2048u
#define COPY_MERGES 64u
#define COPY_READS  1024u
#define COPY_NEXT   UINT64_MAX          /* the one that is being recorded */

static struct {
    VkDevice dev;
    bool failed;
    VkCommandPool pool;
    struct {
        VkCommandBuffer cmd;
        uint64_t value;
    } slot[COPY_SLOTS];
    uint32_t next;

    PvkBuffer room;                     /* a ring */
    struct {
        VkDeviceSize lo, hi;
        uint64_t value;
    } part[COPY_SLOTS];
    uint32_t first, nparts;

    /* Guest memory that copies on their way write to, by host address. */
    struct {
        uintptr_t lo, hi;
        uint64_t value;
    } range[COPY_RANGES];
    uint32_t nranges;
    uint64_t last;                      /* the newest copy */

    /* Stores of buffers, where the queue runs shaders. */
    struct {
        VkCommandBuffer cmd;
        uint64_t value;
    } merge[COPY_MERGES];
    uint32_t merge_next;
    struct {
        VkBuffer buf;                   /* they read it until `value` */
        uint64_t value;
    } reads[COPY_READS];
    uint32_t reads_next;

    /* Coalesced non-interrupt guest labels on the async copy queue. */
    bool lbl_open;
    VkCommandBuffer lbl_cmd;
    uint64_t lbl_val;
    uint32_t lbl_count;
} g_copy;

static bool copy_init(void)
{
    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = 2u /* RESET_COMMAND_BUFFER */,
        .queueFamilyIndex = g_pvk.copy_family,
    };
    const char *e;
    uint64_t mib;
    uint32_t i;

    if (!g_pvk.copy_queue) {
        return false;
    }
    if (g_copy.dev == g_pvk.dev) {
        return !g_copy.failed;
    }
    e = getenv("PROSPERO_VK_COPY_ROOM");
    mib = e ? strtoull(e, NULL, 0) : 256u;
    memset(&g_copy, 0, sizeof(g_copy));
    g_copy.dev = g_pvk.dev;
    g_copy.failed = true;
    if (g_pvk.create_command_pool(g_pvk.dev, &cpi, NULL,
                                  &g_copy.pool) != VK_SUCCESS) {
        return false;
    }
    for (i = 0; i < COPY_SLOTS; i++) {
        VkCommandBufferAllocateInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_copy.pool,
            .commandBufferCount = 1,
        };

        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           &g_copy.slot[i].cmd) != VK_SUCCESS) {
            return false;
        }
    }
    for (i = 0; i < COPY_MERGES && g_pvk.copy_compute; i++) {
        VkCommandBufferAllocateInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_copy.pool,
            .commandBufferCount = 1,
        };

        if (g_pvk.allocate_command_buffers(g_pvk.dev, &cbi,
                                           &g_copy.merge[i].cmd) !=
            VK_SUCCESS) {
            return false;
        }
    }
    if (!mib || !pvk_shared_buffer(&g_copy.room, mib * MiB)) {
        return false;
    }
    g_copy.failed = false;
    return true;
}

/* Forget the copies that are done. */
static void copy_reap(void)
{
    uint64_t done;
    uint32_t i, n = 0;

    if (!g_copy.nranges && !g_copy.nparts) {
        return;
    }
    done = pvk_copied_now();
    for (i = 0; i < g_copy.nranges; i++) {
        if (g_copy.range[i].value > done) {
            g_copy.range[n++] = g_copy.range[i];
        }
    }
    g_copy.nranges = n;
    while (g_copy.nparts && g_copy.part[g_copy.first].value <= done) {
        g_copy.first = (g_copy.first + 1u) % COPY_SLOTS;
        g_copy.nparts--;
    }
}

static uint64_t copy_submit(void);

bool pvk_guest_copy_lbl_pending(uint64_t value)
{
    return g_copy.dev == g_pvk.dev && g_copy.lbl_open &&
           value >= g_copy.lbl_val;
}

void pvk_guest_copy_lbl_flush(void)
{
    uint64_t expected, value;

    if (g_copy.dev != g_pvk.dev || !g_copy.lbl_open) {
        return;
    }
    expected = g_copy.lbl_val;
    g_copy.lbl_open = false;
    g_copy.lbl_cmd = 0;
    g_copy.lbl_val = 0;
    g_copy.lbl_count = 0;
    value = copy_submit();
    if (value && value != expected) {
        qemu_log("prospero-vk: BUG: copy label timeline drift %" PRIu64
                 " != %" PRIu64 "\n", value, expected);
    }
}

bool pvk_guest_copying(void)
{
    return g_pvk.copy_queue && g_copy.dev == g_pvk.dev &&
           (g_copy.lbl_open || (g_copy.last && g_copy.last > pvk_copied_now()));
}

/* The drawing queue is to read or write these bytes of guest memory. */
static void ram_use(const GuestPiece *p, VkDeviceSize at, VkDeviceSize size)
{
    uintptr_t lo = (uintptr_t)p->host + at, hi = lo + size;
    uint64_t value = 0;
    uint32_t i;

    if (g_copy.dev != g_pvk.dev) {
        return;
    }
    if (g_copy.lbl_open) {
        pvk_guest_copy_lbl_flush();
    }
    for (i = 0; i < g_copy.nranges; i++) {
        if (g_copy.range[i].value != COPY_NEXT &&
            g_copy.range[i].lo < hi && lo < g_copy.range[i].hi) {
            value = MAX(value, g_copy.range[i].value);
        }
    }
    if (value && value > pvk_copied_now()) {
        gpu_frame_mark("copy-before", lo, size, value, g_copy.last);
        pvk_copy_before(value);
    }
}

static void copy_note_host(uintptr_t lo, uintptr_t hi)
{
    const uint64_t value = COPY_NEXT;
    uint32_t i = g_copy.nranges;

    if (i && g_copy.range[i - 1u].value == value &&
        g_copy.range[i - 1u].hi == lo) {
        g_copy.range[i - 1u].hi = hi;
        return;
    }
    if (i == COPY_RANGES) {
        /* All in one: that holds too much, never too little. */
        for (i = 0; i < COPY_RANGES; i++) {
            lo = MIN(lo, g_copy.range[i].lo);
            hi = MAX(hi, g_copy.range[i].hi);
        }
        i = 0;
    }
    g_copy.range[i].lo = lo;
    g_copy.range[i].hi = hi;
    g_copy.range[i].value = value;
    g_copy.nranges = i + 1u;
}

/* The next submission to the copy queue writes there. */
static void copy_note(const GuestPiece *p, VkDeviceSize at, VkDeviceSize size)
{
    uintptr_t lo = (uintptr_t)p->host + at;

    copy_note_host(lo, lo + size);
}

void pvk_guest_buf_written(VkBuffer buf)
{
    uint64_t value = 0;
    uint32_t i;

    if (!g_pvk.copy_compute || g_copy.dev != g_pvk.dev ||
        g_copy.last <= pvk_copied_now()) {
        return;
    }
    for (i = 0; i < COPY_READS; i++) {
        if (g_copy.reads[i].buf == buf) {
            value = MAX(value, g_copy.reads[i].value);
        }
    }
    if (value > pvk_copied_now()) {
        gpu_frame_mark("store-before", (uintptr_t)buf, value, g_copy.last, 0);
        pvk_copy_before(value);
    }
}

/* Where `bytes` can go, or UINT64_MAX: it is full of what is on its way. */
static VkDeviceSize copy_room(VkDeviceSize bytes)
{
    VkDeviceSize lo, head, cap = g_copy.room.cap;

    copy_reap();
    if (!g_copy.nparts) {
        return bytes <= cap ? 0 : UINT64_MAX;
    }
    if (g_copy.nparts == COPY_SLOTS) {
        return UINT64_MAX;
    }
    lo = g_copy.part[g_copy.first].lo;
    head = g_copy.part[(g_copy.first + g_copy.nparts - 1u) % COPY_SLOTS].hi;
    if (head > lo) {
        return bytes <= cap - head ? head : bytes < lo ? 0 : UINT64_MAX;
    }
    return bytes < lo - head ? head : UINT64_MAX;
}

/* A command buffer of the copy queue, begun. 0: none is free. */
static VkCommandBuffer copy_begin(void)
{
    typeof(g_copy.slot[0]) *slot;
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };

    if (g_copy.lbl_open) {
        pvk_guest_copy_lbl_flush();
    }
    slot = &g_copy.slot[g_copy.next];
    if ((slot->value && slot->value > pvk_copied_now()) ||
        g_pvk.begin_command_buffer(slot->cmd, &bi) != VK_SUCCESS) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    return slot->cmd;
}

/* Nothing of it has happened. */
static void copy_abort(VkCommandBuffer cmd)
{
    uint32_t i, n = 0;

    g_pvk.end_command_buffer(cmd);
    for (i = 0; i < g_copy.nranges; i++) {
        if (g_copy.range[i].value != COPY_NEXT) {
            g_copy.range[n++] = g_copy.range[i];
        }
    }
    g_copy.nranges = n;
}

/* A command buffer of the copy queue for the stores of a batch, or 0. */
static VkCommandBuffer merge_begin(void)
{
    typeof(g_copy.merge[0]) *slot = &g_copy.merge[g_copy.merge_next];
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };

    if (!g_pvk.copy_compute || pvk_side_is_open() || !copy_init()) {
        return 0;
    }
    if (g_copy.lbl_open) {
        pvk_guest_copy_lbl_flush();
    }
    copy_reap();
    if ((slot->value && slot->value > pvk_copied_now()) ||
        g_pvk.begin_command_buffer(slot->cmd, &bi) != VK_SUCCESS) {
        return 0;
    }
    g_copy.merge_next = (g_copy.merge_next + 1u) % COPY_MERGES;
    pvk_barrier_gpu_only(slot->cmd);
    return slot->cmd;
}

static uint64_t copy_send(VkCommandBuffer cmd);

static uint64_t merge_submit(VkCommandBuffer cmd)
{
    uint64_t value = copy_send(cmd);
    uint32_t i;

    for (i = 0; value && i < COPY_MERGES; i++) {
        if (g_copy.merge[i].cmd == cmd) {
            g_copy.merge[i].value = value;
        }
    }
    return value;
}

static uint64_t copy_submit(void)
{
    typeof(g_copy.slot[0]) *slot = &g_copy.slot[g_copy.next];
    uint64_t value = copy_send(slot->cmd);

    if (value) {
        slot->value = value;
        g_copy.next = (g_copy.next + 1u) % COPY_SLOTS;
    }
    return value;
}

/* Submit it; what was noted is written by it. */
static uint64_t copy_send(VkCommandBuffer cmd)
{
    uint64_t value = pvk_submit_copy(cmd);
    uint32_t i;

    for (i = 0; i < g_copy.nranges; i++) {
        if (g_copy.range[i].value == COPY_NEXT) {
            g_copy.range[i].value = value;
        }
    }
    if (value) {
        g_copy.last = g_guest.last = value;
    }
    return value;
}

/*
 * Copies between `other` and bytes [from, from + bytes) of the memory the runs
 * describe. Without a command buffer: is all of that imported? What is not is
 * asked for, all of it.
 */
static bool guest_copy_by(VkCommandBuffer cmd, VkCommandBuffer copy,
                          VkBuffer other, VkDeviceSize off,
                          const ProsperoPhysRun *run, int n, uint64_t from,
                          uint64_t bytes, bool to_guest)
{
    bool there = true;
    int i;

    for (i = 0; i < n && bytes; i++) {
        uint64_t len = run[i].hi - run[i].lo, pa;

        if (from >= len) {
            from -= len;
            continue;
        }
        pa = run[i].lo + from;
        len = MIN(len - from, bytes);
        from = 0;
        bytes -= len;
        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            VkBufferCopy c;

            if (host && !p && !cmd) {
                uint64_t left = GUEST_PIECE - (uintptr_t)host % GUEST_PIECE;

                left = MIN(MIN(left, (uint64_t)(end - host)), len);
                there = false;
                pa += left;
                len -= left;
                continue;
            }
            if (!p || host < p->host || host >= p->host + p->bytes) {
                return false;
            }
            c.size = MIN(len, (uint64_t)(p->host + p->bytes - host));
            c.srcOffset = to_guest ? off : host - p->host;
            c.dstOffset = to_guest ? host - p->host : off;
            if (cmd && to_guest) {
                if (guest_owe(p, pa, c.dstOffset, &c.size, true, false)) {
                    /* RAM does without */
                } else {
                    if (copy) {
                        copy_note(p, c.dstOffset, c.size);
                    } else {
                        ram_use(p, c.dstOffset, c.size);
                    }
                    g_pvk.cmd_copy_buffer(copy ? copy : cmd, other, p->buf, 1,
                                          &c);
                }
                mirror_store(cmd, p, c.dstOffset, c.size, other, off);
            } else if (cmd) {
                VkBuffer from_buf = mirror_read(cmd, p, pa, c.srcOffset,
                                                &c.size,
                                                cmd == g_pvk.cmd &&
                                                !pvk_side_is_open(),
                                                &c.srcOffset);

                g_mirror.loaded += from_buf ? 0 : c.size;
                if (!from_buf) {
                    ram_use(p, c.srcOffset, c.size);
                }
                g_pvk.cmd_copy_buffer(cmd, from_buf ? from_buf : p->buf, other,
                                      1, &c);
            }
            pa += c.size;
            off += c.size;
            len -= c.size;
        }
    }
    return !bytes && there;
}

static bool guest_copy(VkCommandBuffer cmd, VkBuffer other, VkDeviceSize off,
                       const ProsperoPhysRun *run, int n, uint64_t from,
                       uint64_t bytes, bool to_guest)
{
    return guest_copy_by(cmd, 0, other, off, run, n, from, bytes, to_guest);
}

/* The next command buffer, begun. NULL: none. */
static typeof(g_guest.slot[0]) *guest_begin(void)
{
    typeof(g_guest.slot[0]) *slot = &g_guest.slot[g_guest.next];
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 1u /* ONE_TIME_SUBMIT */,
    };

    if ((slot->value && !pvk_timeline_wait(slot->value)) ||
        g_pvk.begin_command_buffer(slot->cmd, &bi) != VK_SUCCESS) {
        return NULL;
    }
    pvk_beside_begun(slot->cmd, g_guest.next);
    g_guest.next = (g_guest.next + 1u) % GUEST_SLOTS;
    return slot;
}

static uint64_t guest_submit_by(typeof(g_guest.slot[0]) *slot, bool batch)
{
    uint64_t value = pvk_submit_beside_nth(slot->cmd, slot - g_guest.slot);

    owe_done(value, batch);
    return value;
}

static uint64_t guest_submit(typeof(g_guest.slot[0]) *slot)
{
    return guest_submit_by(slot, false);
}

/* Nothing of what it was to do has happened. */
static void guest_abort(typeof(g_guest.slot[0]) *slot)
{
    g_pvk.end_command_buffer(slot->cmd);
    owe_done(0, false);
}

/* For everyone who watches the memory it has changed now: they wait for the
 * host GPU before they read it. */
static void guest_wrote(const ProsperoPhysRun *run, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        prospero_cp_host_wrote(run[i].lo, run[i].hi - run[i].lo);
    }
}

/* Where the layout's table is, or -1. A new one is uploaded by `cmd`. */
static int guest_tab(VkCommandBuffer cmd, const ProsperoSurfWalkInfo *wi,
                     uint32_t bpe)
{
    uint32_t i, x, y, *up;
    VkBufferCopy c;

    for (i = 0; i < g_guest.ntabs; i++) {
        if (g_guest.tab[i].tab == wi->tab && g_guest.tab[i].bpe == bpe) {
            return i;
        }
    }
    if (i == GUEST_TABS || !cmd) {
        return i == GUEST_TABS ? -1 : (int)i;
    }
    up = (uint32_t *)(g_guest.tabs_up.map + i * GUEST_TAB_BYTES);
    for (y = 0; y < wi->th; y++) {
        for (x = 0; x < wi->tw; x++) {
            up[wi->tab[y * wi->tw + x] / bpe] = y << 16 | x;
        }
    }
    c = (VkBufferCopy){ i * GUEST_TAB_BYTES, i * GUEST_TAB_BYTES,
                        wi->tb / bpe * 4u };
    g_pvk.cmd_copy_buffer(cmd, g_guest.tabs_up.buf, g_guest.tabs.buf, 1, &c);
    g_guest.tab[i].tab = g_atomic_rc_box_acquire(wi->tab);
    g_guest.tab[i].bpe = bpe;
    g_guest.ntabs++;
    return i;
}

static bool guest_plane_ok(ProsperoSurfPlane *p, ProsperoSurfWalkInfo *wi)
{
    return !p->skip && p->bpe <= 16u && is_power_of_2(p->bpe) && p->size && p->size <= 256 * MiB &&
           prospero_surf_plane_walk_info(p, wi) && is_power_of_2(wi->tb) &&
           /* Whole tiles, each byte of which belongs to one element. */
           wi->tb >= 256u && !(p->size % wi->tb) &&
           (uint64_t)wi->tw * wi->th * p->bpe == wi->tb &&
           wi->tb / p->bpe * 4u <= GUEST_TAB_BYTES &&
           DIV_ROUND_UP(p->width, wi->tw) <= wi->tpr &&
           (uint64_t)DIV_ROUND_UP(p->height, wi->th) * wi->tpr * wi->tb <=
           p->size;
}

static void guest_edges(VkCommandBuffer cmd, VkBuffer tiles, VkDeviceSize to,
                        const ProsperoSurfPlane *p, const GArray *edge);

/* Will nothing of these planes go to RAM? Then the copy queue is not needed. */
static bool guest_owed_all(const PvkGuestPlane *planes,
                           ProsperoPhysRun run[][PVK_GUEST_RUNS],
                           const int *nruns, ProsperoPhysRun key_run[][4],
                           const int *nkey_runs, uint32_t n)
{
    uint32_t i;
    int j;

    for (i = 0; i < n; i++) {
        for (j = 0; j < nruns[i] + nkey_runs[i]; j++) {
            const ProsperoPhysRun *r = j < nruns[i] ? &run[i][j]
                                       : &key_run[i][j - nruns[i]];
            uint8_t *ram, *end, *host = prospero_cp_host_ram(r->lo, &ram, &end);
            bool owed;

            if (!host || !qatomic_read(&prospero_ram_away) ||
                prospero_owed_run(host, r->hi - r->lo, &owed) <
                r->hi - r->lo || !owed) {
                return false;
            }
        }
    }
    return true;
}

uint64_t pvk_guest_store(ProsperoGpuCp *cp, uint8_t vmid,
                         const PvkGuestPlane *planes, uint32_t n)
{
    static ProsperoPhysRun run[PVK_GUEST_PLANES][PVK_GUEST_RUNS];
    ProsperoSurfWalkInfo wi[PVK_GUEST_PLANES] = { { 0 } };
    int nruns[PVK_GUEST_PLANES];
    /* Of one with cleared blocks: the keys that it gets */
    uint8_t *keys[PVK_GUEST_PLANES] = { NULL };
    GArray *edge[PVK_GUEST_PLANES] = { NULL };
    ProsperoPhysRun key_run[PVK_GUEST_PLANES][4];
    int nkey_runs[PVK_GUEST_PLANES] = { 0 };
    VkDeviceSize lin = 0, tiled = 0, all = 0, room = UINT64_MAX, at_room;
    typeof(g_guest.slot[0]) *slot;
    VkCommandBuffer cmd, copy = 0;
    uint64_t value = 0;
    uint32_t i;

    if (!n || n > PVK_GUEST_PLANES || !g_pvk.ready || !guest_init()) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        ProsperoSurfPlane *p = planes[i].plane;

        if (!guest_plane_ok(p, &wi[i])) {
            goto out;
        }
        if (p->keys && !prospero_surf_plane_keys_final(p)) {
            /* RE3 has one such a frame, 33 ms for the CPU (run 486). */
            if (planes[i].key_run && planes[i].nkey_runs > 0 &&
                planes[i].nkey_runs <= (int)ARRAY_SIZE(key_run[i])) {
                nkey_runs[i] = planes[i].nkey_runs;
                memcpy(key_run[i], planes[i].key_run,
                       nkey_runs[i] * sizeof(key_run[i][0]));
            } else {
                nkey_runs[i] = prospero_cp_phys_runs(cp, vmid, p->dcc_base,
                                                     p->nkeys, key_run[i],
                                                     ARRAY_SIZE(key_run[i]));
            }
            edge[i] = g_array_new(false, false, sizeof(uint64_t));
            if (!planes[i].img || !p->nkeys || ((p->nkeys | p->dcc_base) & 3u) ||
                p->nkeys > (uint64_t)p->width * p->height * p->bpe ||
                nkey_runs[i] <= 0 ||
                !guest_copy(NULL, 0, 0, key_run[i], nkey_runs[i], 0, p->nkeys,
                            true) ||
                !prospero_surf_plane_keys_stored(p, &keys[i], edge[i]) ||
                edge[i]->len > 4096u ||
                (edge[i]->len && !p->tiled && !p->cleared)) {
                goto out;
            }
        }
        if (planes[i].run && planes[i].nruns > 0 &&
            planes[i].nruns <= PVK_GUEST_RUNS) {
            nruns[i] = planes[i].nruns;
            memcpy(run[i], planes[i].run, nruns[i] * sizeof(run[i][0]));
        } else {
            nruns[i] = prospero_cp_phys_runs(cp, vmid, p->base, p->size,
                                             run[i], PVK_GUEST_RUNS);
        }
        if (nruns[i] <= 0 ||
            !guest_copy(NULL, 0, 0, run[i], nruns[i], 0, p->size, true) ||
            g_guest.ntabs + n > GUEST_TABS) {
            goto out;
        }
        if (planes[i].img || planes[i].ms_depth) {
            lin = MAX(lin, ROUND_UP((VkDeviceSize)p->width * p->height *
                                    p->bpe, 256u));
        }
        tiled = MAX(tiled, p->size);
        all += ROUND_UP(p->size, 256u) +
               (keys[i] ? ROUND_UP((VkDeviceSize)p->nkeys, 256u) : 0);
    }
    /* Growing it waits for all that use it. */
    if (g_guest.scratch.cap < lin + tiled) {
        pvk_guest_wait();
        if (!pvk_device_buffer(&g_guest.scratch, lin + tiled)) {
            goto out;
        }
    }
    slot = guest_begin();
    if (!slot) {
        goto out;
    }
    cmd = slot->cmd;
    if (copy_init() && !pvk_side_is_open() &&
        !guest_owed_all(planes, run, nruns, key_run, nkey_runs, n) &&
        (room = copy_room(all)) != UINT64_MAX) {
        copy = copy_begin();
    }
    at_room = room;
    for (i = 0; i < n; i++) {
        const ProsperoSurfPlane *p = planes[i].plane;
        const ProsperoSurfWalkInfo *w = &wi[i];
        VkBuffer tiles = copy ? g_copy.room.buf : g_guest.scratch.buf;
        VkDeviceSize tiles_at = copy ? at_room : lin;
        VkDescriptorBufferInfo info[3];
        VkWriteDescriptorSet set[3];
        uint32_t words = p->size / 4u, j;
        uint32_t groups = MIN(DIV_ROUND_UP(words, 64u), 32768u);
        uint32_t cols = p->width / w->tw, rows = p->height / w->th, row;
        int tab;
        GuestPar par = {
            .width = p->width, .height = p->height, .bpe = p->bpe,
            .tpr = w->tpr, .tw_shift = w->tw_shift, .th_shift = w->th_shift,
            .tb = w->tb, .words = words,
        };

        pvk_barrier(cmd, PVK_STAGE_COLOR_OUT | PVK_STAGE_LATE_Z |
                    PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                    PVK_ACCESS_COLOR_WRITE | PVK_ACCESS_DEPTH_WRITE |
                    PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE |
                    PVK_ACCESS_TRANSFER_READ | PVK_ACCESS_TRANSFER_WRITE);
        tab = guest_tab(cmd, w, p->bpe);
        if (planes[i].ms_depth) {
            if (!pvk_ms_depth_store_buf(cmd, planes[i].ms_depth,
                                        planes[i].ms_z16, g_guest.scratch.buf,
                                        0)) {
                g_pvk.end_command_buffer(cmd);
                if (copy) {
                    copy_abort(copy);
                }
                mirror_forget();        /* of the planes before */
                goto out;
            }
        } else if (planes[i].img) {
            VkBufferImageCopy region = {
                .imageSubresource = { planes[i].aspect, 0, 0, 1 },
                .imageExtent = { p->width, p->height, 1 },
            };

            g_pvk.cmd_image_to_buffer(cmd, planes[i].img,
                                      VK_IMAGE_LAYOUT_GENERAL,
                                      g_guest.scratch.buf, 1, &region);
        }
        /* The bytes no pixel reaches stay, or are what filled the plane. */
        if (p->pad_fill) {
            g_pvk.cmd_fill_buffer(cmd, tiles, tiles_at, p->size,
                                  p->pad_value);
        } else {
            for (row = 0; row * (uint64_t)w->tpr * w->tb < p->size; row++) {
                uint64_t whole = row < rows ? (uint64_t)cols * w->tb : 0;
                uint64_t from = row * (uint64_t)w->tpr * w->tb;
                uint64_t end = MIN(from + (uint64_t)w->tpr * w->tb, p->size);

                if (from + whole < end) {
                    guest_copy(cmd, tiles, tiles_at + from + whole,
                               run[i], nruns[i], from + whole,
                               end - from - whole, false);
                }
            }
        }
        if (keys[i] && !p->pad_fill) {
            guest_edges(cmd, tiles, tiles_at, p, edge[i]);
        }
        pvk_barrier(cmd, PVK_STAGE_TRANSFER |
                    (planes[i].ms_depth ? PVK_STAGE_COMPUTE : 0u),
                    PVK_STAGE_COMPUTE,
                    PVK_ACCESS_TRANSFER_WRITE |
                    (planes[i].ms_depth ? PVK_ACCESS_SHADER_WRITE : 0u),
                    PVK_ACCESS_SHADER_READ | PVK_ACCESS_SHADER_WRITE);
        info[0] = (VkDescriptorBufferInfo){
            (planes[i].img || planes[i].ms_depth) ? g_guest.scratch.buf
                                                  : planes[i].linear, 0,
            ROUND_UP((VkDeviceSize)p->width * p->height * p->bpe, 4u) };
        info[1] = (VkDescriptorBufferInfo){
            g_guest.tabs.buf, tab * GUEST_TAB_BYTES, GUEST_TAB_BYTES };
        info[2] = (VkDescriptorBufferInfo){ tiles, tiles_at, p->size };
        for (j = 0; j < 3u; j++) {
            set[j] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = slot->set[i],
                .dstBinding = j,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &info[j],
            };
        }
        g_pvk.update_sets(g_pvk.dev, 3, set, 0, NULL);
        g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, g_guest.pipe);
        g_pvk.cmd_bind_sets(cmd, 1, g_guest.layout, 0, 1, &slot->set[i], 0,
                            NULL);
        g_pvk.cmd_push_constants(cmd, g_guest.layout, 0x20 /* COMPUTE */, 0,
                                 sizeof(par), &par);
        pvk_checkpoint(cmd, PVK_AT_GUEST_TILE);
        g_pvk.cmd_dispatch(cmd, groups, DIV_ROUND_UP(words, groups * 64u), 1);
        pvk_barrier_compute_to_transfer(cmd);
        guest_copy_by(cmd, copy, tiles, tiles_at, run[i], nruns[i], 0, p->size,
                      true);
        at_room += copy ? ROUND_UP(p->size, 256u) : 0;
        if (keys[i]) {
            VkDeviceSize keys_at = copy ? at_room : 0;
            uint64_t at, len;

            /* In place of the pixels, which have been read. */
            for (at = 0; at < p->nkeys; at += len) {
                len = MIN(p->nkeys - at, 65536u);
                g_pvk.cmd_update_buffer(cmd, tiles, keys_at + at, len,
                                        keys[i] + at);
            }
            pvk_barrier_transfer_to_transfer(cmd);
            guest_copy_by(cmd, copy, tiles, keys_at, key_run[i], nkey_runs[i],
                          0, p->nkeys, true);
            at_room += copy ? ROUND_UP((VkDeviceSize)p->nkeys, 256u) : 0;
            gpu_frame_mark("guest-keys", p->base, p->dcc_base, p->nkeys, 0);
        }
        if (planes[i].keep) {
            VkBufferCopy c = { 0, 0, ROUND_UP((VkDeviceSize)p->width *
                                              p->height * p->bpe, 4u) };

            g_pvk.cmd_copy_buffer(cmd, planes[i].linear, planes[i].keep, 1, &c);
        }
    }
    value = guest_submit(slot);
    if (value) {
        slot->value = g_guest.last = value;
        if (copy) {
            uint32_t k = (g_copy.first + g_copy.nparts) % COPY_SLOTS;

            value = copy_submit();
            if (!value) {
                goto out;               /* the device is lost */
            }
            g_copy.part[k].lo = room;
            g_copy.part[k].hi = room + all;
            g_copy.part[k].value = value;
            g_copy.nparts++;
            gpu_frame_mark("copy", planes[0].plane->base, all, room, value);
        }
        for (i = 0; i < n; i++) {
            guest_wrote(run[i], nruns[i]);
            if (keys[i]) {
                guest_wrote(key_run[i], nkey_runs[i]);
                prospero_surf_plane_keys_take(planes[i].plane, keys[i]);
            }
        }
        for (i = 0; i < n; i++) {
            prospero_surf_plane_stored(cp, vmid, planes[i].plane);
        }
        gpu_frame_mark("guest-store", planes[0].plane->base,
                       planes[0].plane->size, n, value);
    }
out:
    for (i = 0; i < PVK_GUEST_PLANES; i++) {
        prospero_surf_walk_info_clear(&wi[i]);
        g_free(keys[i]);
        if (edge[i]) {
            g_array_unref(edge[i]);
        }
    }
    return value;
}

/* Reads in command buffers that may not have run. value 0: not submitted. */
#define GUEST_READS 512u

static struct {
    uint64_t lo, hi, value;
} g_reads[GUEST_READS];
static QemuMutex g_reads_lock;

/* Under g_reads_lock. */
static void guest_reads_retire(uint64_t done)
{
    uint32_t i, n = 0;

    for (i = 0; i < prospero_gpu_guest_reads; i++) {
        if (!g_reads[i].value || g_reads[i].value > done) {
            g_reads[n++] = g_reads[i];
        }
    }
    qatomic_set(&prospero_gpu_guest_reads, n);
}

static void guest_read_wait(uint64_t pa, uint64_t len)
{
    uint64_t end = len > UINT64_MAX - pa ? UINT64_MAX : pa + len, value = 0;
    uint32_t i;

    qemu_mutex_lock(&g_reads_lock);
    for (i = 0; i < prospero_gpu_guest_reads; i++) {
        /* What is written while a draw is being recorded is older than it. */
        if (g_reads[i].lo < end && pa < g_reads[i].hi) {
            value = MAX(value, g_reads[i].value);
        }
    }
    qemu_mutex_unlock(&g_reads_lock);
    if (value) {
        pvk_timeline_wait(value);
        qemu_mutex_lock(&g_reads_lock);
        guest_reads_retire(value);
        qemu_mutex_unlock(&g_reads_lock);
    }
}

/* May a command buffer that has not run yet still read there? */
bool pvk_guest_reading(const ProsperoPhysRun *run, int n)
{
    uint64_t done = 0;
    bool any = false;
    uint32_t i;
    int j;

    if (!prospero_gpu_guest_reads) {
        return false;
    }
    qemu_mutex_lock(&g_reads_lock);
    for (i = 0; i < prospero_gpu_guest_reads && !any; i++) {
        for (j = 0; j < n && !any; j++) {
            if (g_reads[i].lo < run[j].hi && run[j].lo < g_reads[i].hi) {
                done = done ? done : pvk_timeline_now();
                any = !g_reads[i].value || g_reads[i].value > done;
            }
        }
    }
    qemu_mutex_unlock(&g_reads_lock);
    return any;
}

bool pvk_guest_unsubmitted(void)
{
    uint32_t n = prospero_gpu_guest_reads;

    return n && !g_reads[n - 1u].value;
}

bool pvk_guest_submitted(uint64_t value)
{
    uint32_t i;

    if (!pvk_guest_unsubmitted()) {
        return false;
    }
    qemu_mutex_lock(&g_reads_lock);
    for (i = prospero_gpu_guest_reads; i && !g_reads[i - 1u].value; i--) {
        g_reads[i - 1u].value = value;
    }
    qemu_mutex_unlock(&g_reads_lock);
    return true;
}

void pvk_guest_abort(void)
{
    if (g_mirror.pending) {
        mirror_forget();
        g_mirror.pending = false;
    }
    g_mirror.serial++;
    if (!pvk_guest_unsubmitted()) {
        return;
    }
    qemu_mutex_lock(&g_reads_lock);
    while (prospero_gpu_guest_reads &&
           !g_reads[prospero_gpu_guest_reads - 1u].value) {
        prospero_gpu_guest_reads--;
    }
    qemu_mutex_unlock(&g_reads_lock);
}

static bool guest_reads_room(void)
{
    static bool made;

    if (!made) {
        made = true;
        qemu_mutex_init(&g_reads_lock);
        prospero_gpu_guest_read_wait_fn = guest_read_wait;
    }
    if (prospero_gpu_guest_reads + 2u * PVK_GUEST_RUNS > GUEST_READS / 2u) {
        uint64_t done = pvk_timeline_now();

        qemu_mutex_lock(&g_reads_lock);
        guest_reads_retire(done);
        qemu_mutex_unlock(&g_reads_lock);
    }
    return prospero_gpu_guest_reads + 2u * PVK_GUEST_RUNS <= GUEST_READS;
}

static void guest_reads_add(const ProsperoPhysRun *run, int n)
{
    int i;

    qemu_mutex_lock(&g_reads_lock);
    for (i = 0; i < n && prospero_gpu_guest_reads < GUEST_READS; i++) {
        uint32_t at = prospero_gpu_guest_reads;

        g_reads[at].lo = run[i].lo;
        g_reads[at].hi = run[i].hi;
        g_reads[at].value = 0;
        qatomic_set(&prospero_gpu_guest_reads, at + 1u);
    }
    qemu_mutex_unlock(&g_reads_lock);
}

/* What cleared blocks at the edge of an image have outside of it. */
static void guest_edges(VkCommandBuffer cmd, VkBuffer tiles, VkDeviceSize to,
                        const ProsperoSurfPlane *p, const GArray *edge)
{
    uint32_t i, n;

    if (edge->len) {
        pvk_barrier_transfer_to_transfer(cmd); /* after the padding from memory */
    }
    for (i = 0; i < edge->len; i += n) {
        uint64_t off = g_array_index(edge, uint64_t, i), len;

        for (n = 1; i + n < edge->len && n < 256u &&
             g_array_index(edge, uint64_t, i + n) == off + n * 256u; n++) {
        }
        len = MIN(n * 256u, p->size - off);
        if (p->tiled) {
            g_pvk.cmd_update_buffer(cmd, tiles, to + off, len,
                                    p->tiled + off);
        } else {
            g_pvk.cmd_fill_buffer(cmd, tiles, to + off, len,
                                  p->clear_value);
        }
    }
}

bool pvk_guest_fetch(ProsperoGpuCp *cp, uint8_t vmid, ProsperoSurfPlane *p,
                     const CpColorTarget *rt)
{
    g_auto(ProsperoSurfWalkInfo) wi = { 0 };
    ProsperoPhysRun run[PVK_GUEST_RUNS];
    PvkDetileJob job;
    int n;

    if (!g_pvk.ready || !guest_init()) {
        return false;
    }
    if (!guest_plane_ok(p, &wi) || !guest_reads_room()) {
        gpu_frame_mark("guest-refused", p->base, p->size, p->bpe,
                       prospero_gpu_guest_reads);
        return false;
    }
    /* Only the host GPU can detile it from there. */
    pvk_plane_detile_job(p, false, &wi, &job);
    job.guest = p;
    n = prospero_cp_phys_runs(cp, vmid, p->base, p->size, run, PVK_GUEST_RUNS);
    if (!pvk_detile_possible(&job) || n <= 0 ||
        !guest_copy(NULL, 0, 0, run, n, 0, p->size, false)) {
        gpu_frame_mark("guest-refused", p->base, p->size, p->bpe, n);
        return false;
    }
    /* This also has everything newer stored, or told to be (GPU order only). */
    {
        bool outer = prospero_gpu_order_only;
        bool ok;

        prospero_gpu_order_only = true;
        ok = prospero_surf_plane_fetch_later(cp, vmid, p, rt);
        prospero_gpu_order_only = outer;
        if (!ok ||
            (p->keys && !p->cleared && !prospero_surf_plane_keys_final(p))) {
            gpu_frame_mark("guest-refused", p->base, p->size, p->bpe,
                           UINT32_MAX);
            return false;
        }
    }
    return true;
}

bool pvk_guest_load(ProsperoGpuCp *cp, uint8_t vmid, VkCommandBuffer cmd,
                    const ProsperoSurfPlane *p, VkBuffer to, VkDeviceSize off)
{
    ProsperoPhysRun run[PVK_GUEST_RUNS];
    int n;

    if (p->cleared) {
        /* RE3 clears two such targets a frame; the CPU took 26 ms. */
        g_pvk.cmd_fill_buffer(cmd, to, off, p->size, p->clear_value);
        gpu_frame_mark("guest-clear", p->base, p->size, p->bpe,
                       p->clear_value);
        return true;
    }
    n = prospero_cp_phys_runs(cp, vmid, p->base, p->size, run, PVK_GUEST_RUNS);
    if (n <= 0 || !guest_copy(cmd, to, off, run, n, 0, p->size, false)) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-vk: 0x%" PRIx64 " was unmapped "
                      "while it was loaded\n", p->base);
        return false;
    }
    guest_reads_add(run, n);
    gpu_frame_mark("guest-load", p->base, p->size, p->bpe,
                   g_mirror.loaded);
    g_mirror.loaded = 0;
    return true;
}

bool pvk_guest_buffer_ok(const ProsperoPhysRun *run, int n, uint64_t bytes)
{
    uint64_t left = bytes, parts = 0;
    int i;

    if (!g_pvk.ready || !guest_init() || n <= 0 || n > PVK_GUEST_RUNS ||
        (bytes & 3u) || !guest_reads_room()) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if ((run[i].lo | run[i].hi) & 3u) {
            return false;
        }
        left -= MIN(left, run[i].hi - run[i].lo);
        parts += (run[i].hi - run[i].lo) / GUEST_PIECE + 2u;
    }
    /* One set is left for what comes before the merge. */
    return !left && parts < GUEST_PARTS &&
           guest_copy(NULL, 0, 0, run, n, 0, bytes, false);
}

bool pvk_guest_buffer_load(VkCommandBuffer cmd, const ProsperoPhysRun *run,
                           int n, uint64_t bytes, VkBuffer to, VkDeviceSize off)
{
    if (!guest_copy(cmd, to, off, run, n, 0, bytes, false)) {
        return false;
    }
    guest_reads_add(run, n);
    gpu_frame_mark("guest-buf-load", run[0].lo, bytes, n, g_mirror.loaded);
    g_mirror.loaded = 0;
    return true;
}

/* Runs `pipe` with descriptor set `dset` over buffers a, b and c. */
static void guest_run_set(VkCommandBuffer cmd, VkDescriptorSet dset,
                          VkPipeline pipe, VkBuffer a, VkBuffer b, VkBuffer c,
                          const void *par, uint32_t bytes, uint32_t words)
{
    VkDescriptorBufferInfo info[3] = {
        { a, 0, VK_WHOLE_SIZE }, { b, 0, VK_WHOLE_SIZE }, { c, 0, VK_WHOLE_SIZE },
    };
    uint32_t groups = MIN(DIV_ROUND_UP(words, 64u), 32768u), j;
    VkWriteDescriptorSet set[3];

    for (j = 0; j < 3u; j++) {
        set[j] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = dset,
            .dstBinding = j,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &info[j],
        };
    }
    g_pvk.update_sets(g_pvk.dev, 3, set, 0, NULL);
    g_pvk.cmd_bind_pipeline(cmd, 1 /* COMPUTE */, pipe);
    g_pvk.cmd_bind_sets(cmd, 1, g_guest.layout, 0, 1, &dset, 0, NULL);
    g_pvk.cmd_push_constants(cmd, g_guest.layout, 0x20 /* COMPUTE */, 0,
                             bytes, par);
    pvk_checkpoint(cmd, pipe == g_guest.texels ? PVK_AT_GUEST_TEXELS
                        : pipe == g_guest.pack ? PVK_AT_GUEST_PACK
                                               : PVK_AT_GUEST_MERGE);
    g_pvk.cmd_dispatch(cmd, groups, DIV_ROUND_UP(words, groups * 64u), 1);
}

/* Runs `pipe` with set `n` of the slot over buffers a, b and c. */
static void guest_run(typeof(g_guest.slot[0]) *slot, uint32_t n,
                      VkPipeline pipe, VkBuffer a, VkBuffer b, VkBuffer c,
                      const void *par, uint32_t bytes, uint32_t words)
{
    guest_run_set(slot->cmd, slot->set[n], pipe, a, b, c, par, bytes, words);
}

typedef struct GuestBatchItem {
    ProsperoGpuCp *cp;
    uint8_t vmid;
    int nruns;
    ProsperoPhysRun run[PVK_GUEST_RUNS];
    VkBuffer buf;
    VkDeviceSize now, old;
    uint64_t bytes;
    bool keep;
    PvkResBuf *res;
} GuestBatchItem;

static struct {
    bool open;
    typeof(g_guest.slot[0]) *slot;      /* of the drawing queue */
    VkCommandBuffer merge;              /* of the other, for guest memory */
    struct {
        uintptr_t lo, hi;
    } host[GUEST_BATCH_SETS];           /* what `merge` writes */
    uint32_t nhost;
    GuestBatchItem item[GUEST_BATCH_MAX];
    uint32_t nitems;
    uint32_t set_first;
    uint32_t nsets;
} g_guest_batch;

static bool guest_batch_waits(void)
{
    return g_guest_batch.slot || g_guest_batch.merge;
}

static VkDescriptorSet guest_batch_alloc_set_val(uint64_t batch_val)
{
    uint32_t idx = g_guest.batch_set_next;
    uint64_t val = g_guest.batch_set_val[idx];

    if (val > g_guest.batch_set_done) {
        g_guest.batch_set_done = pvk_timeline_now();
        if (val > g_guest.batch_set_done) {
            if (!pvk_timeline_wait(val)) {
                return 0;
            }
            g_guest.batch_set_done = val;
        }
    }
    g_guest.batch_set_next = (idx + 1u) % GUEST_BATCH_SETS;
    if (batch_val) {
        g_guest.batch_set_val[idx] = batch_val;
    }
    return g_guest.batch_set[idx];
}

static VkDescriptorSet guest_batch_alloc_set(void)
{
    VkDescriptorSet set = guest_batch_alloc_set_val(0);

    if (set) {
        g_guest_batch.nsets++;
    }
    return set;
}

/* The batch's command buffer of the drawing queue. */
static bool guest_batch_slot(void)
{
    if (!g_guest_batch.slot) {
        g_guest_batch.slot = guest_begin();
        if (g_guest_batch.slot) {
            pvk_barrier_gpu_only(g_guest_batch.slot->cmd);
        }
    }
    return g_guest_batch.slot != NULL;
}

/* It has nothing to store. */
static void guest_batch_abort(void)
{
    uint32_t i;

    for (i = 0; i < g_guest_batch.nitems; i++) {
        if (g_guest_batch.item[i].res) {
            pvk_res_buf_batch_done(g_guest_batch.item[i].cp,
                                   g_guest_batch.item[i].res, false, 0);
        }
    }
    if (g_guest_batch.slot) {
        g_pvk.end_command_buffer(g_guest_batch.slot->cmd);
    }
    if (g_guest_batch.merge) {
        g_pvk.end_command_buffer(g_guest_batch.merge);
    }
    owe_done(0, true);
    g_guest_batch.slot = NULL;
    g_guest_batch.merge = 0;
    g_guest_batch.nitems = 0;
    g_guest_batch.nsets = 0;
}

void pvk_guest_batch_begin(void)
{
    g_guest_batch.open = true;
}

bool pvk_guest_batch_pending(void)
{
    return g_guest_batch.nitems > 0;
}

static bool guest_record_label_cmds(VkCommandBuffer cmd,
                                    const ProsperoPhysRun *run, int n,
                                    const uint32_t *le, uint32_t bytes,
                                    bool copy)
{
    uint32_t at = 0;
    int i;

    for (i = 0; i < n && at < bytes; i++) {
        uint8_t *ram, *end, *host = prospero_cp_host_ram(run[i].lo, &ram, &end);
        GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
        uint32_t len = MIN(run[i].hi - run[i].lo, bytes - at);

        /* It may cross a page, never a piece. */
        if (!p || len > p->bytes - (host - p->host)) {
            return false;
        }
        if (copy) {
            copy_note(p, host - p->host, len);
        } else {
            ram_use(p, host - p->host, len);
        }
        g_pvk.cmd_update_buffer(cmd, p->buf, host - p->host, len,
                                (const uint8_t *)le + at);
        mirror_drop(p, host - p->host, len);
        at += len;
    }
    return true;
}

static uint64_t guest_batch_submit(const ProsperoPhysRun *lbl_run, int lbl_n,
                                   const uint32_t *lbl_le, uint32_t lbl_bytes)
{
    typeof(g_guest.slot[0]) *slot = g_guest_batch.slot;
    VkCommandBuffer merge = g_guest_batch.merge;
    VkCommandBuffer cmd = merge ? merge : slot ? slot->cmd : 0;
    uint32_t nitems = g_guest_batch.nitems;
    uint32_t set_first = g_guest_batch.set_first;
    uint32_t nsets = g_guest_batch.nsets;
    uint64_t value;
    uint32_t i;

    g_guest_batch.slot = NULL;
    g_guest_batch.merge = 0;
    g_guest_batch.nitems = 0;
    g_guest_batch.nsets = 0;
    if (!cmd || !nitems) {
        return 0;
    }
    if (merge && slot) {
        /* The copies in VRAM, while `old` still is what it was. */
        slot->value = guest_submit_by(slot, true);
        if (!slot->value) {
            g_pvk.end_command_buffer(merge);
            for (i = 0; i < nitems; i++) {
                if (g_guest_batch.item[i].res) {
                    pvk_res_buf_batch_done(g_guest_batch.item[i].cp,
                                           g_guest_batch.item[i].res, false, 0);
                }
            }
            return 0;
        }
    }
    /* ONE barrier after all guest_merge.comp dispatches, before now->old copies. */
    pvk_barrier_compute_to_transfer(cmd);
    pvk_checkpoint(cmd, PVK_AT_GUEST_KEEP);
    for (i = 0; i < nitems; i++) {
        const GuestBatchItem *it = &g_guest_batch.item[i];
        VkBufferCopy same = { it->now, it->old, it->bytes };

        g_pvk.cmd_copy_buffer(cmd, it->buf, it->buf, 1, &same);
    }
    /* ONE barrier: COMPUTE|TRANSFER_WRITE -> TRANSFER_WRITE|HOST_READ. */
    pvk_barrier(cmd,
                PVK_STAGE_COMPUTE | PVK_STAGE_TRANSFER,
                PVK_STAGE_TRANSFER | PVK_STAGE_HOST,
                PVK_ACCESS_SHADER_WRITE | PVK_ACCESS_TRANSFER_WRITE,
                PVK_ACCESS_TRANSFER_WRITE | PVK_ACCESS_HOST_READ);
    for (i = 0; merge && i < g_guest_batch.nhost; i++) {
        copy_note_host(g_guest_batch.host[i].lo, g_guest_batch.host[i].hi);
    }
    if (lbl_le && lbl_bytes &&
        !guest_record_label_cmds(cmd, lbl_run, lbl_n, lbl_le,
                                 lbl_bytes, merge != 0)) {
        lbl_le = NULL;
    }
    value = merge ? merge_submit(merge) : guest_submit_by(slot, true);
    if (!value) {
        for (i = 0; i < nitems; i++) {
            if (g_guest_batch.item[i].res) {
                pvk_res_buf_batch_done(g_guest_batch.item[i].cp,
                                       g_guest_batch.item[i].res, false, 0);
            }
        }
        return 0;
    }
    if (!merge) {
        slot->value = value;
    }
    g_guest.last = value;
    if (merge) {
        gpu_frame_mark("store-beside", nitems, slot != NULL, value, 0);
    }
    for (i = 0; merge && i < nitems; i++) {
        uint32_t k = g_copy.reads_next++ % COPY_READS;

        if (g_copy.reads[k].value > pvk_copied_now()) {
            /* No room to remember it: nothing is drawn before it is done. */
            pvk_copy_before(g_copy.reads[k].value);
        }
        g_copy.reads[k].buf = g_guest_batch.item[i].buf;
        g_copy.reads[k].value = value;
    }
    for (i = 0; i < nsets; i++) {
        g_guest.batch_set_val[(set_first + i) % GUEST_BATCH_SETS] = value;
    }
    /*
     * Mark all batched stores written first, then refresh resident buffer
     * watches BEFORE pvk_guest_stored() publishes pending jobs, so buffers
     * sharing a 4 KiB page do not self-invalidate each other while any
     * external vCPU/host write or trailing label write still invalidates.
     */
    for (i = 0; i < nitems; i++) {
        const GuestBatchItem *it = &g_guest_batch.item[i];

        guest_wrote(it->run, it->nruns);
    }
    {
        uint32_t expected_epoch = prospero_dirty_ops ? prospero_dirty_ops->now()
                                                     : 0;

        for (i = 0; i < nitems; i++) {
            const GuestBatchItem *it = &g_guest_batch.item[i];

            if (it->res) {
                pvk_res_buf_batch_done(it->cp, it->res, true, expected_epoch);
            }
        }
    }
    for (i = 0; i < nitems; i++) {
        const GuestBatchItem *it = &g_guest_batch.item[i];

        pvk_guest_stored(it->cp, it->vmid, value, it->run, it->nruns, true);
        gpu_frame_mark("guest-buf-store", it->run[0].lo, it->bytes, it->keep,
                       value);
    }
    if (lbl_le && lbl_bytes) {
        guest_wrote(lbl_run, lbl_n);
        gpu_frame_mark("guest-label", lbl_run[0].lo, lbl_bytes, lbl_le[0],
                       value);
    }
    return value;
}

uint64_t pvk_guest_batch_flush(void)
{
    uint64_t value = 0;

    g_guest_batch.open = false;
    if (g_guest_batch.nitems) {
        value = guest_batch_submit(NULL, 0, NULL, 0);
    }
    return value;
}

bool pvk_guest_batch_add_store(ProsperoGpuCp *cp, uint8_t vmid,
                               const ProsperoPhysRun *run, int n,
                               uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                               VkDeviceSize old, bool keep, PvkResBuf *res)
{
    uint64_t at = 0;
    uint32_t i;
    int r;

    if (!g_guest_batch.open || !pvk_guest_buffer_ok(run, n, bytes) ||
        n > PVK_GUEST_RUNS) {
        return false;
    }
    /* Flush first if full, low on batch descriptor sets, or overlapping a prior store. */
    if (g_guest_batch.nitems >= GUEST_BATCH_MAX ||
        g_guest_batch.nsets + 2u * GUEST_PARTS >= GUEST_BATCH_SETS / 2u) {
        guest_batch_submit(NULL, 0, NULL, 0);
    } else {
        for (i = 0; i < g_guest_batch.nitems; i++) {
            if (pvk_runs_overlap(g_guest_batch.item[i].run,
                                 g_guest_batch.item[i].nruns, run, n)) {
                guest_batch_submit(NULL, 0, NULL, 0);
                break;
            }
        }
    }
    if (!guest_batch_waits()) {
        if (!pvk_batch_flush()) {
            return false;
        }
        g_guest_batch.merge = merge_begin();
        if (!g_guest_batch.merge && !guest_batch_slot()) {
            return false;
        }
        g_guest_batch.set_first = g_guest.batch_set_next;
        g_guest_batch.nsets = 0;
        g_guest_batch.nhost = 0;
    }
    for (r = 0; r < n && at < bytes; r++) {
        uint64_t pa = run[r].lo, len = MIN(run[r].hi - pa, bytes - at);

        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint64_t size = p ? MIN(len, (uint64_t)(p->host + p->bytes - host))
                            : 0;
            bool owed = size && guest_owe(p, pa, host - p->host, &size, false,
                                          true);
            GuestMergePar par = {
                .words = size / 4u, .now_at = (now + at) / 4u,
                .old_at = (old + at) / 4u, .keep = keep, .mask = false,
                .to = p ? (host - p->host) / 4u : 0,
            };
            VkDescriptorSet dset;

            if (!size || !(dset = guest_batch_alloc_set()) ||
                (owed && !guest_batch_slot())) {
                if (g_guest_batch.nitems) {
                    guest_batch_submit(NULL, 0, NULL, 0);
                } else {
                    guest_batch_abort();
                }
                return false;
            }
            if (owed) {
                par.to += mirror_at(p) / 4u;
                guest_run_set(g_guest_batch.slot->cmd, dset, g_guest.merge,
                              buf, buf, mirror_buf(p), &par, sizeof(par),
                              par.words);
                pa += size;
                at += size;
                len -= size;
                continue;
            }
            if (g_guest_batch.merge) {
                g_guest_batch.host[g_guest_batch.nhost].lo = (uintptr_t)host;
                g_guest_batch.host[g_guest_batch.nhost++].hi =
                    (uintptr_t)host + size;
            } else {
                ram_use(p, host - p->host, size);
            }
            guest_run_set(g_guest_batch.merge ? g_guest_batch.merge
                                              : g_guest_batch.slot->cmd,
                          dset, g_guest.merge,
                          buf, buf, p->buf, &par, sizeof(par), par.words);
            if (mirror_has(p, host - p->host, size)) {
                /* The same dwords change there: it has the same contents. */
                par.to += mirror_at(p) / 4u;
                dset = guest_batch_slot() ? guest_batch_alloc_set() : 0;
                if (dset) {
                    guest_run_set(g_guest_batch.slot->cmd, dset, g_guest.merge,
                                  buf, buf, mirror_buf(p), &par, sizeof(par),
                                  par.words);
                    mirror_touch(p);
                } else {
                    mirror_drop(p, host - p->host, size);
                }
            }
            pvk_note_write(g_pvk.submit_value + 1u, buf, p->buf,
                           host - p->host, size);
            pa += size;
            at += size;
            len -= size;
        }
    }
    {
        GuestBatchItem *it = &g_guest_batch.item[g_guest_batch.nitems++];

        it->cp = cp;
        it->vmid = vmid;
        it->nruns = n;
        memcpy(it->run, run, n * sizeof(run[0]));
        it->buf = buf;
        it->now = now;
        it->old = old;
        it->bytes = bytes;
        it->keep = keep;
        it->res = res;
    }
    return true;
}

bool pvk_guest_buf_store_inline_ok(const ProsperoPhysRun *run, int n,
                                   uint64_t bytes)
{
    uint64_t at = 0;
    int r;

    if (!bytes || bytes >= MIRROR_MIN || n <= 0 || n > PVK_GUEST_RUNS ||
        g_guest_batch.open || !pvk_guest_buffer_ok(run, n, bytes)) {
        return false;
    }
    for (r = 0; r < n && at < bytes; r++) {
        uint64_t pa = run[r].lo, len = MIN(run[r].hi - pa, bytes - at);

        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint64_t size = p ? MIN(len, (uint64_t)(p->host + p->bytes - host))
                            : 0;

            if (!size ||
                (g_owe.on && prospero_owed_any(host, size)) ||
                mirror_has(p, host - p->host, size)) {
                return false;
            }
            pa += size;
            at += size;
            len -= size;
        }
    }
    return at == bytes;
}

bool pvk_guest_buf_store_record(VkCommandBuffer cmd, uint64_t batch_value,
                                const ProsperoPhysRun *run, int n,
                                uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                                VkDeviceSize old, bool keep)
{
    uint64_t at = 0;
    int r;

    for (r = 0; r < n && at < bytes; r++) {
        uint64_t pa = run[r].lo, len = MIN(run[r].hi - pa, bytes - at);

        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint64_t size = p ? MIN(len, (uint64_t)(p->host + p->bytes - host))
                            : 0;
            GuestMergePar par = {
                .words = size / 4u, .now_at = (now + at) / 4u,
                .old_at = (old + at) / 4u, .keep = keep, .mask = false,
                .to = p ? (host - p->host) / 4u : 0,
            };
            VkDescriptorSet dset;

            if (!size || !(dset = guest_batch_alloc_set_val(batch_value))) {
                return false;
            }
            ram_use(p, host - p->host, size);
            guest_run_set(cmd, dset, g_guest.merge, buf, buf, p->buf,
                          &par, sizeof(par), par.words);
            pvk_note_write(batch_value, buf, p->buf, host - p->host, size);
            pa += size;
            at += size;
            len -= size;
        }
    }
    g_mirror.pending = true;
    return true;
}

void pvk_guest_mark_wrote(const ProsperoPhysRun *run, int n)
{
    guest_wrote(run, n);
}

bool pvk_guest_label_can_record(const ProsperoPhysRun *run, int n,
                                uint32_t bytes)
{
    uint32_t at = 0;
    int i;

    if (!pvk_guest_buffer_ok(run, n, bytes)) {
        return false;
    }
    for (i = 0; i < n && at < bytes; i++) {
        uint8_t *ram, *end, *host = prospero_cp_host_ram(run[i].lo, &ram, &end);
        GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
        uint32_t len = MIN(run[i].hi - run[i].lo, bytes - at);

        if (!p || len > p->bytes - (host - p->host)) {
            return false;
        }
        at += len;
    }
    return true;
}

bool pvk_guest_label_record(VkCommandBuffer cmd, const ProsperoPhysRun *run,
                            int n, const uint32_t *le, uint32_t bytes)
{
    if (!pvk_guest_label_can_record(run, n, bytes)) {
        return false;
    }
    guest_settle(run, n, bytes);
    pvk_batch_end_pass();
    pvk_barrier_gpu_only(cmd);
    guest_record_label_cmds(cmd, run, n, le, bytes, false);
    g_mirror.pending = true;
    pvk_batch_mark_host_writes();
    guest_wrote(run, n);
    gpu_frame_mark("guest-label", run[0].lo, bytes, le[0], pvk_batch_value());
    return true;
}

/*
 * guest_merge.comp for all of the memory, with the sets from *part on; with
 * `mirror` for the copies of it.
 */
static bool guest_merge_to(typeof(g_guest.slot[0]) *slot, uint32_t *part,
                           const ProsperoPhysRun *run, int n, uint64_t bytes,
                           VkBuffer buf, VkDeviceSize now, VkDeviceSize old,
                           bool keep, bool mask, bool mirror)
{
    uint64_t at = 0;
    int i;

    for (i = 0; i < n && at < bytes; i++) {
        uint64_t pa = run[i].lo, len = MIN(run[i].hi - pa, bytes - at);

        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint64_t size = p ? MIN(len, (uint64_t)(p->host + p->bytes - host))
                            : 0;
            /* Nobody but this thread takes a page, and none that these
             * commands write is given back before they are submitted. */
            bool owed = size && !mirror &&
                        guest_owe(p, pa, host - p->host, &size, false, false);
            GuestMergePar par = {
                .words = size / 4u, .now_at = (now + at) / 4u,
                .old_at = (old + at) / 4u, .keep = keep, .mask = mask,
                .to = p ? (host - p->host) / 4u : 0,
            };

            if (!size || (!mirror && *part == GUEST_PARTS)) {
                return false;
            }
            if (mirror && prospero_owed_any(p->host + (host - p->host), size)) {
                bool done;

                size = prospero_owed_run(host, size, &done);
                par.words = size / 4u;
                if (done) {
                    pa += size;
                    at += size;
                    len -= size;
                    continue;
                }
            }
            if (owed) {
                par.to += mirror_at(p) / 4u;
                guest_run(slot, (*part)++, g_guest.merge, buf, buf,
                          mirror_buf(p), &par, sizeof(par), par.words);
            } else if (!mirror) {
                ram_use(p, host - p->host, size);
                guest_run(slot, (*part)++, g_guest.merge, buf, buf, p->buf,
                          &par, sizeof(par), par.words);
                pvk_note_write(g_pvk.submit_value + 1u, buf, p->buf,
                               host - p->host, size);
            } else if (*part == GUEST_PARTS) {
                mirror_drop(p, host - p->host, size);
            } else if (mirror_has(p, host - p->host, size)) {
                par.to += mirror_at(p) / 4u;
                guest_run(slot, (*part)++, g_guest.merge, buf, buf,
                          mirror_buf(p), &par, sizeof(par), par.words);
                mirror_touch(p);
            }
            pa += size;
            at += size;
            len -= size;
        }
    }
    return true;
}

static bool guest_merge(typeof(g_guest.slot[0]) *slot, uint32_t part,
                        const ProsperoPhysRun *run, int n, uint64_t bytes,
                        VkBuffer buf, VkDeviceSize now, VkDeviceSize old,
                        bool keep, bool mask)
{
    return guest_merge_to(slot, &part, run, n, bytes, buf, now, old, keep, mask,
                          false) &&
           guest_merge_to(slot, &part, run, n, bytes, buf, now, old, keep, mask,
                          true);
}

static uint64_t guest_merge_submit(typeof(g_guest.slot[0]) *slot,
                                   const ProsperoPhysRun *run, int n)
{
    uint64_t value = guest_submit(slot);

    if (value) {
        slot->value = g_guest.last = value;
        guest_wrote(run, n);
    }
    return value;
}

uint64_t pvk_guest_buffer_store(const ProsperoPhysRun *run, int n,
                                uint64_t bytes, VkBuffer buf, VkDeviceSize now,
                                VkDeviceSize old, bool keep)
{
    typeof(g_guest.slot[0]) *slot;
    VkBufferCopy same = { now, old, bytes };
    uint64_t value;

    if (!pvk_guest_buffer_ok(run, n, bytes) || !(slot = guest_begin())) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    if (!guest_merge(slot, 0, run, n, bytes, buf, now, old, keep, false)) {
        guest_abort(slot);
        return 0;
    }
    pvk_barrier_compute_to_transfer(slot->cmd);
    pvk_checkpoint(slot->cmd, PVK_AT_GUEST_KEEP);
    g_pvk.cmd_copy_buffer(slot->cmd, buf, buf, 1, &same);
    value = guest_merge_submit(slot, run, n);
    gpu_frame_mark("guest-buf-store", run[0].lo, bytes, keep, value);
    return value;
}

/*
 * Store a whole fully-overwritten buffer directly from VRAM to guest RAM or
 * the VRAM mirror without guest_merge.comp or an `old` shadow copy.
 */
uint64_t pvk_guest_buffer_store_raw(const ProsperoPhysRun *run, int n,
                                    uint64_t bytes, VkBuffer buf,
                                    VkDeviceSize off)
{
    typeof(g_guest.slot[0]) *slot;
    VkCommandBuffer copy = 0;
    VkDeviceSize room = UINT64_MAX;
    uint64_t value;

    if (!pvk_guest_buffer_ok(run, n, bytes)) {
        return 0;
    }
    guest_settle(run, n, bytes);
    if (!(slot = guest_begin())) {
        return 0;
    }
    if (g_pvk.copy_queue && !pvk_side_is_open() && copy_init() &&
        (room = copy_room(bytes)) != UINT64_MAX) {
        copy = copy_begin();
    }
    pvk_barrier_gpu_only(slot->cmd);
    if (copy) {
        VkBufferCopy stage = { off, room, bytes };

        g_pvk.cmd_copy_buffer(slot->cmd, buf, g_copy.room.buf, 1, &stage);
        pvk_barrier_transfer_to_transfer(slot->cmd);
        if (!guest_copy_by(slot->cmd, copy, g_copy.room.buf, room, run, n, 0,
                           bytes, true)) {
            copy_abort(copy);
            guest_abort(slot);
            mirror_forget();
            return 0;
        }
        value = guest_submit(slot);
        if (!value) {
            copy_abort(copy);
            return 0;
        }
        slot->value = g_guest.last = value;
        value = copy_submit();
        if (value) {
            uint32_t k = (g_copy.first + g_copy.nparts) % COPY_SLOTS;

            g_copy.part[k].lo = room;
            g_copy.part[k].hi = room + bytes;
            g_copy.part[k].value = value;
            g_copy.nparts++;
            guest_wrote(run, n);
            gpu_frame_mark("guest-buf-store", run[0].lo, bytes, 0, value);
        }
        return value;
    }
    if (!guest_copy_by(slot->cmd, 0, buf, off, run, n, 0, bytes, true)) {
        guest_abort(slot);
        mirror_forget();
        return 0;
    }
    value = guest_merge_submit(slot, run, n);
    gpu_frame_mark("guest-buf-store", run[0].lo, bytes, 0, value);
    return value;
}

/* The host GPU writes a few dwords after all that was submitted before. */
uint64_t pvk_guest_label(const ProsperoPhysRun *run, int n,
                         const uint32_t *le, uint32_t bytes, bool flush_now)
{
    typeof(g_guest.slot[0]) *slot;
    uint32_t at = 0;
    uint64_t value;
    int i;

    if (!pvk_guest_buffer_ok(run, n, bytes)) {
        return 0;
    }
    guest_settle(run, n, bytes);
    /*
     * When g_guest_batch already targets the async copy queue (`merge != 0`),
     * fold the trailing label straight into it instead of flushing and opening
     * a second copy submission.
     */
    if (g_guest_batch.open && g_guest_batch.nitems && g_guest_batch.merge) {
        bool ok = true;

        for (i = 0; i < n && at < bytes; i++) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(run[i].lo, &ram,
                                                             &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint32_t len = MIN(run[i].hi - run[i].lo, bytes - at);

            if (!p || len > p->bytes - (host - p->host)) {
                ok = false;
                break;
            }
            at += len;
        }
        g_guest_batch.open = false;
        if (ok) {
            return guest_batch_submit(run, n, le, bytes);
        }
        guest_batch_submit(NULL, 0, NULL, 0);
        return 0;
    }
    if (pvk_guest_copying() && !pvk_side_is_open() && copy_init()) {
        VkCommandBuffer cmd;

        /* Behind those copies, and behind what it stands for. */
        if (g_guest_batch.open && g_guest_batch.nitems) {
            pvk_guest_batch_flush();
        }
        if (g_copy.lbl_open) {
            pvk_barrier_transfer_to_transfer(g_copy.lbl_cmd);
            if (!guest_record_label_cmds(g_copy.lbl_cmd, run, n, le, bytes,
                                         true)) {
                pvk_guest_copy_lbl_flush();
                return 0;
            }
            value = g_copy.lbl_val;
            g_copy.lbl_count++;
            guest_wrote(run, n);
            gpu_frame_mark("guest-label", run[0].lo, bytes, le[0], value);
            if (flush_now || g_copy.lbl_count >= 64u) {
                pvk_guest_copy_lbl_flush();
            }
            return value;
        }
        copy_reap();
        cmd = copy_begin();
        if (cmd) {
            if (!guest_record_label_cmds(cmd, run, n, le, bytes, true)) {
                copy_abort(cmd);
                return 0;
            }
            if (!flush_now && !pvk_batch_is_open()) {
                g_copy.lbl_open = true;
                g_copy.lbl_cmd = cmd;
                g_copy.lbl_val = g_pvk.submit_value + 1u;
                g_copy.lbl_count = 1u;
                guest_wrote(run, n);
                gpu_frame_mark("guest-label", run[0].lo, bytes, le[0],
                               g_copy.lbl_val);
                return g_copy.lbl_val;
            }
            value = copy_submit();
            if (value) {
                guest_wrote(run, n);
                gpu_frame_mark("guest-label", run[0].lo, bytes, le[0], value);
            }
            return value;
        }
        /* The drawing queue does it, once they are done. */
        pvk_copy_before(g_copy.last);
    }
    if (g_guest_batch.open && g_guest_batch.nitems) {
        bool ok = true;

        for (i = 0; i < n && at < bytes; i++) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(run[i].lo, &ram,
                                                             &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint32_t len = MIN(run[i].hi - run[i].lo, bytes - at);

            if (!p || len > p->bytes - (host - p->host)) {
                ok = false;
                break;
            }
            at += len;
        }
        g_guest_batch.open = false;
        if (ok) {
            return guest_batch_submit(run, n, le, bytes);
        }
        guest_batch_submit(NULL, 0, NULL, 0);
        return 0;
    }
    if (!(slot = guest_begin())) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    if (!guest_record_label_cmds(slot->cmd, run, n, le, bytes, false)) {
        guest_abort(slot);
        return 0;
    }
    value = guest_merge_submit(slot, run, n);
    gpu_frame_mark("guest-label", run[0].lo, bytes, le[0], value);
    return value;
}

uint64_t pvk_guest_copy(const ProsperoPhysRun *from, int nfrom,
                        const ProsperoPhysRun *to, int nto, uint64_t bytes)
{
    typeof(g_guest.slot[0]) *slot;
    uint64_t done = 0, from_at = 0, to_at = 0, value;
    int i = 0, j = 0;

    pvk_batch_flush();
    if (!g_pvk.ready || !guest_init() || nfrom <= 0 || nto <= 0 ||
        nfrom > PVK_GUEST_RUNS || nto > PVK_GUEST_RUNS ||
        pvk_guest_unsubmitted() || !guest_reads_room() ||
        /* Both, so that all of it is asked for. */
        !(guest_copy(NULL, 0, 0, from, nfrom, 0, bytes, false) &
          guest_copy(NULL, 0, 0, to, nto, 0, bytes, true)) ||
        !(slot = guest_begin())) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    while (done < bytes) {
        uint8_t *ram, *end, *a, *b;
        GuestPiece *p, *q;
        VkDeviceSize to_off;
        VkBuffer src;
        VkBufferCopy c;

        if (from_at == from[i].hi - from[i].lo) {
            from_at = 0;
            i++;
        }
        if (to_at == to[j].hi - to[j].lo) {
            to_at = 0;
            j++;
        }
        a = prospero_cp_host_ram(from[i].lo + from_at, &ram, &end);
        p = a ? guest_piece(a, ram, end) : NULL;
        b = prospero_cp_host_ram(to[j].lo + to_at, &ram, &end);
        q = b ? guest_piece(b, ram, end) : NULL;
        if (!p || !q) {
            guest_abort(slot);
            mirror_forget();
            return 0;
        }
        c.srcOffset = a - p->host;
        c.dstOffset = b - q->host;
        c.size = MIN(MIN(bytes - done, MIN(p->bytes - c.srcOffset,
                                           q->bytes - c.dstOffset)),
                     MIN(from[i].hi - from[i].lo - from_at,
                         to[j].hi - to[j].lo - to_at));
        to_off = c.dstOffset;
        src = mirror_read(slot->cmd, p, from[i].lo + from_at, c.srcOffset,
                          &c.size, false, &c.srcOffset);
        if (!src) {
            ram_use(p, c.srcOffset, c.size);
        }
        src = src ? src : p->buf;
        if (!guest_owe(q, to[j].lo + to_at, to_off, &c.size, true, false)) {
            ram_use(q, to_off, c.size);
            g_pvk.cmd_copy_buffer(slot->cmd, src, q->buf, 1, &c);
        }
        mirror_store(slot->cmd, q, to_off, c.size, src, c.srcOffset);
        done += c.size;
        from_at += c.size;
        to_at += c.size;
    }
    guest_reads_add(from, nfrom);
    value = guest_merge_submit(slot, to, nto);
    pvk_guest_submitted(value ? value : g_pvk.submit_value);
    gpu_frame_mark("guest-copy", from[0].lo, to[0].lo, bytes, value);
    return value;
}

/* Every dword of these runs becomes `value`. */
uint64_t pvk_guest_fill(const ProsperoPhysRun *run, int n, uint32_t value)
{
    typeof(g_guest.slot[0]) *slot;
    uint64_t bytes = 0, at, done;
    int i;

    pvk_batch_flush();
    for (i = 0; i < n; i++) {
        if ((run[i].lo | run[i].hi) & 3u) {
            return 0;
        }
        bytes += run[i].hi - run[i].lo;
    }
    if (!g_pvk.ready || !guest_init() || n <= 0 || n > PVK_GUEST_RUNS ||
        pvk_guest_unsubmitted() ||
        !guest_copy(NULL, 0, 0, run, n, 0, bytes, true) ||
        !(slot = guest_begin())) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    for (i = 0; i < n; i++) {
        for (at = run[i].lo; at < run[i].hi; ) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(at, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            VkDeviceSize off, size;

            if (!p) {
                guest_abort(slot);
                mirror_forget();
                return 0;
            }
            off = host - p->host;
            size = MIN(run[i].hi - at, p->bytes - off);
            if (!guest_owe(p, at, off, &size, true, false)) {
                ram_use(p, off, size);
                g_pvk.cmd_fill_buffer(slot->cmd, p->buf, off, size, value);
            }
            mirror_put(slot->cmd, p, off, size, NULL, 0, value);
            at += size;
        }
    }
    done = guest_merge_submit(slot, run, n);
    pvk_guest_submitted(done ? done : g_pvk.submit_value);
    gpu_frame_mark("guest-fill", run[0].lo, bytes, value, done);
    return done;
}

/* As guest_pack.comp numbers them; -1: a format it does not know. */
static int guest_typed_num(const RdnaFormat *f)
{
    uint32_t i, bits = 0;
    int num = f->num == RDNA_NUM_UINT ? 0 : f->num == RDNA_NUM_SINT ? 1
              : f->num == RDNA_NUM_FLOAT ? 2 : f->num == RDNA_NUM_UNORM ? 3
              : -1;

    for (i = 0; i < f->ncomp; i++) {
        uint32_t n = f->bits[i];

        /* No component lies in two dwords. */
        if (!n || (bits & 31u) + n > 32u ||
            (num == 2 && n != 16u && n != 32u) || (num == 3 && n > 16u)) {
            return -1;
        }
        bits += n;
    }
    return bits == f->bytes * 8u && is_power_of_2(f->bytes) ? num : -1;
}

uint64_t pvk_guest_typed_store(const ProsperoPhysRun *run, int n,
                               uint64_t bytes, const RdnaFormat *f,
                               uint32_t offset, uint32_t records,
                               VkBuffer from, VkDeviceSize at)
{
    typeof(g_guest.slot[0]) *slot;
    int num = guest_typed_num(f);
    GuestPackPar par = {
        .words = bytes / 4u, .rec_at = at / 4u, .skip = offset / 4u,
        .records = records, .bytes = f->bytes, .ncomp = f->ncomp, .num = num,
    };
    uint64_t value;
    uint32_t i;

    if (num < 0 || (offset & 3u) || bytes > 64 * MiB ||
        !pvk_guest_buffer_ok(run, n, bytes)) {
        return 0;
    }
    for (i = 0; i < f->ncomp; i++) {
        par.bits |= (uint32_t)f->bits[i] << (i * 8u);
    }
    if (g_guest.scratch.cap < 2u * bytes) {
        pvk_guest_wait();
        if (!pvk_device_buffer(&g_guest.scratch, 2u * bytes)) {
            return 0;
        }
    }
    slot = guest_begin();
    if (!slot) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    guest_run(slot, 0, g_guest.pack, from, g_guest.tabs.buf,
              g_guest.scratch.buf, &par, sizeof(par), par.words);
    pvk_barrier_compute_to_compute(slot->cmd);
    if (!guest_merge(slot, 1, run, n, bytes, g_guest.scratch.buf, 0, bytes,
                     false, true)) {
        guest_abort(slot);
        return 0;
    }
    value = guest_merge_submit(slot, run, n);
    gpu_frame_mark("guest-typed-store", run[0].lo, bytes, f->bytes, value);
    return value;
}

static typeof(g_guest.volume[0]) *guest_volume(const ProsperoImage *img,
                                               uint32_t layers, uint64_t base,
                                               uint64_t bytes, uint32_t texels)
{
    typeof(g_guest.volume[0]) *v = NULL;
    uint32_t i;

    for (i = 0; i < GUEST_VOLUMES; i++) {
        typeof(g_guest.volume[0]) *o = &g_guest.volume[i];

        if (o->valid && o->layers == layers &&
            !memcmp(&o->img, img, sizeof(*img))) {
            o->used = ++g_guest.volume_clock;
            return o;
        }
        if (!v || o->used < v->used) {
            v = o;
        }
    }
    if (v->value && !pvk_timeline_wait(v->value)) {
        return NULL;
    }
    v->valid = false;
    if (!pvk_host_buffer(&v->tab, texels * 4u) ||
        !prospero_surf_layers_table(img, layers, base, bytes,
                                    (uint32_t *)v->tab.map)) {
        return NULL;
    }
    v->img = *img;
    v->layers = layers;
    v->used = ++g_guest.volume_clock;
    v->valid = true;
    return v;
}

uint64_t pvk_guest_texels(const ProsperoPhysRun *run, int n, uint64_t bytes,
                          const ProsperoImage *img, uint32_t layers,
                          uint64_t base, VkBuffer from, VkDeviceSize at,
                          VkBuffer *linear)
{
    static int on = -1;
    uint64_t texels = (uint64_t)layers *
                      MAX(1u, img->width >> img->base_level) *
                      MAX(1u, img->height >> img->base_level);
    uint64_t done = 0, value;
    typeof(g_guest.slot[0]) *slot;
    typeof(g_guest.volume[0]) *v;
    uint32_t part = 0, c;
    int i;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_VOLUMES"), "0") != 0;
    }
    if (!on || !texels || texels > GUEST_VOLUME_TEXELS || !img->sw_mode ||
        (img->fmt.bytes & 3u) || !pvk_guest_buffer_ok(run, n, bytes)) {
        return 0;
    }
    if (from) {
        /* Records have a component a dword, as the shader sees them. */
        if (img->fmt.num != RDNA_NUM_UINT || !img->fmt.ncomp) {
            return 0;
        }
        for (c = 0; c < 4u; c++) {
            if (c < img->fmt.ncomp ? img->fmt.bits[c] != 32u ||
                                     img->dst_sel[c] != 4u + c
                : img->dst_sel[c] >= 4u && img->dst_sel[c] < 4u +
                                           img->fmt.ncomp) {
                return 0;
            }
        }
    }
    v = guest_volume(img, layers, base, bytes, texels);
    if (!v) {
        return 0;
    }
    if (!from && v->linear.cap < texels * img->fmt.bytes &&
        ((v->value && !pvk_timeline_wait(v->value)) ||
         !pvk_device_buffer(&v->linear, texels * img->fmt.bytes))) {
        return 0;
    }
    guest_settle(run, n, bytes);
    slot = guest_begin();
    if (!slot) {
        return 0;
    }
    pvk_barrier_gpu_only(slot->cmd);
    for (i = 0; i < n && done < bytes; i++) {
        uint64_t pa = run[i].lo, len = MIN(run[i].hi - pa, bytes - done);

        while (len) {
            uint8_t *ram, *end, *host = prospero_cp_host_ram(pa, &ram, &end);
            GuestPiece *p = host ? guest_piece(host, ram, end) : NULL;
            uint64_t size = p ? MIN(len, (uint64_t)(p->host + p->bytes - host))
                            : 0;
            GuestTexelPar par = {
                .texels = texels, .rec_at = at / 4u, .lo = done / 4u,
                .hi = (done + size) / 4u, .to = p ? (host - p->host) / 4u : 0,
                .dwords = img->fmt.bytes / 4u, .load = !from,
            };

            if (!size || part == GUEST_PARTS) {
                guest_abort(slot);
                return 0;               /* nothing has happened */
            }
            ram_use(p, host - p->host, size);
            guest_run(slot, part++, g_guest.texels,
                      from ? from : v->linear.buf, v->tab.buf, p->buf, &par,
                      sizeof(par), texels);
            if (from) {
                mirror_drop(p, host - p->host, size);
            }
            pa += size;
            done += size;
            len -= size;
        }
    }
    if (from) {
        value = guest_merge_submit(slot, run, n);
    } else {
        value = guest_submit(slot);
        if (value) {
            slot->value = g_guest.last = value;
            guest_reads_add(run, n);
            *linear = v->linear.buf;
        }
    }
    v->value = value;
    gpu_frame_mark(from ? "guest-texels" : "guest-volume", base, bytes, texels,
                   value);
    return value;
}

bool pvk_guest_on(void)
{
    return g_pvk.ready && guest_init();
}

bool pvk_guest_wait(void)
{
    pvk_guest_copy_lbl_flush();
    return g_guest.dev != g_pvk.dev || !g_guest.last || !g_pvk.ready ||
           pvk_timeline_wait(g_guest.last);
}
