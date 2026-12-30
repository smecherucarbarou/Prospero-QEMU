/*
 * See gpu_film_rec.h. The file is a row of records: tag, bytes, payload.
 *   PKT0  queue, vmid, depth, n, time in us (u64), n dwords
 *   DSP0  Head (below), then nuse uses
 *   MEM0  va (u64), then whole pages
 *   PIC0  number of the picture that begins
 *   END0  the recording is complete; the MEM0 before it are what memory held
 * The GPU's thread only copies into memory: another one writes the file, since
 * the guest's watchdog ends the shell after a stall of a few seconds.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/thread.h"
#include "gpu_film_rec.h"

#define PAGE 4096u
#define LAST_BYTES (512 * 1024 * 1024ull)
#define QUEUE_BYTES (1024 * 1024 * 1024ull)     /* not yet in the file */
#define CHUNK_BYTES (4 * 1024 * 1024u)

int prospero_film_recording;
uint32_t prospero_film_queue;

/* The IDCT that a picture begins with; PROSPERO_FILM_FIRST=HASH: another. */
static uint64_t first_hash;

typedef struct RecFile {
    FILE *f;
    GAsyncQueue *todo;          /* GByteArray; an empty one: the end */
    uint64_t waiting;           /* bytes in there, atomic */
    bool failed;
} RecFile;

typedef struct RecRange {
    uint64_t base, span;
    bool written;
    ProsperoMemWatch watch;
} RecRange;

static struct {
    RecFile *f;
    GByteArray *chunk;
    GHashTable *pages;          /* va page -> hash of what was written down */
    GArray *ranges;             /* RecRange */
    uint32_t left, skip, picture, queue;
    uint8_t vmid;
    uint64_t bytes;
    int64_t from, longest;      /* us in one dispatch */
} r;

/* The newest dispatch packet before a recording: the first one begins it. */
static struct {
    uint32_t queue, vmid, depth, n, w[8];
} rec_last;

/*
 * "N SKIP ADDRESS ..." in DIR/go: only the dispatches of the programs at these
 * addresses, of any queue and without packets. The first one begins a picture.
 */
static uint64_t only[64];
static uint32_t nonly;

static bool rec_only(uint64_t pgm)
{
    uint32_t i;

    for (i = 0; i < nonly && only[i] != pgm; i++) {
    }
    return i < nonly;
}

static const char *rec_dir(void)
{
    static const char *dir;
    static bool read;

    if (!read) {
        read = true;
        dir = getenv("PROSPERO_FILM_RECORD");
        first_hash =
            g_ascii_strtoull(getenv("PROSPERO_FILM_FIRST") ? : "dcc3772b0d2503da",
                             NULL, 16);
    }
    return dir;
}

void prospero_film_rec_poll(void)
{
    static int64_t last;
    int64_t now;
    g_autofree char *go = NULL, *text = NULL;
    unsigned n = 0, skip = 0;
    int at = 0;

    if (!rec_dir() || prospero_film_recording) {
        return;
    }
    now = g_get_monotonic_time();
    if (now - last < G_USEC_PER_SEC / 4) {
        return;
    }
    last = now;
    go = g_build_filename(rec_dir(), "go", NULL);
    if (!g_file_get_contents(go, &text, NULL, NULL) ||
        sscanf(text, "%u %u%n", &n, &skip, &at) < 1 || !n) {
        return;
    }
    for (nonly = 0; at && nonly < ARRAY_SIZE(only); nonly++) {
        char *from = text + at, *rest;

        only[nonly] = g_ascii_strtoull(from, &rest, 16);
        if (rest == from) {
            break;
        }
        at = rest - text;
    }
    unlink(go);
    memset(&r, 0, sizeof(r));
    r.left = n;
    r.skip = skip;
    qemu_log("prospero-film: waiting for %u pictures after %u, %u programs\n",
             n, skip, nonly);
    qatomic_set(&prospero_film_recording, 1);
}

static uint64_t fnv(const void *p, size_t n)
{
    const uint32_t *w = p;
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i;

    for (i = 0; i < n / 4; i++) {
        h = (h ^ (uint32_t)ldl_le_p(&w[i])) * 0x100000001b3ull;
    }
    return h;
}

static uint64_t page_hash(const uint8_t *p)
{
    uint64_t h[4] = { 1, 2, 3, 4 };
    uint32_t i, j;

    for (i = 0; i < PAGE; i += 32) {
        for (j = 0; j < 4; j++) {
            h[j] = (h[j] ^ ldq_le_p(p + i + j * 8)) * 0x9e3779b97f4a7c15ull;
            h[j] ^= h[j] >> 29;
        }
    }
    return ((h[0] * 3 + h[1]) * 5 + h[2]) * 7 + h[3];
}

static void *rec_writer(void *arg)
{
    RecFile *f = arg;

    for (;;) {
        GByteArray *b = g_async_queue_pop(f->todo);
        uint32_t n = b->len;

        if (n && fwrite(b->data, n, 1, f->f) != 1) {
            f->failed = true;
        }
        g_byte_array_unref(b);
        qatomic_sub(&f->waiting, (uint64_t)n);
        if (!n) {
            break;
        }
    }
    f->failed |= fclose(f->f) != 0;
    qemu_log("prospero-film: the file is %s\n",
             f->failed ? "INCOMPLETE, writing it failed" : "written");
    g_async_queue_unref(f->todo);
    g_free(f);
    return NULL;
}

static void rec_send(void)
{
    if (r.chunk->len) {
        qatomic_add(&r.f->waiting, (uint64_t)r.chunk->len);
        g_async_queue_push(r.f->todo, r.chunk);
        r.chunk = g_byte_array_sized_new(CHUNK_BYTES + CHUNK_BYTES / 2);
    }
}

uint64_t prospero_film_code_hash(ProsperoGpuCp *cp, uint8_t vmid, uint64_t pgm)
{
    uint32_t code[256];

    return prospero_cp_mem_rw(cp, vmid, pgm, code, sizeof(code), false) ?
           fnv(code, sizeof(code)) : 0;
}

static void put(const char *tag, const void *a, uint32_t na, const void *b,
                uint32_t nb)
{
    uint32_t len = na + nb;

    g_byte_array_append(r.chunk, (const uint8_t *)tag, 4);
    g_byte_array_append(r.chunk, (const uint8_t *)&len, 4);
    g_byte_array_append(r.chunk, a, na);
    if (nb) {
        g_byte_array_append(r.chunk, b, nb);
    }
    r.bytes += len + 8;
    if (r.chunk->len >= CHUNK_BYTES) {
        rec_send();
    }
}

/* The pages of [va, va + len) that are not in the file as they are now. */
static void put_mem(ProsperoGpuCp *cp, uint8_t vmid, uint64_t va, uint64_t len)
{
    enum { CHUNK = 256 };               /* pages */
    static uint8_t buf[CHUNK * PAGE];
    uint64_t at = va & ~(uint64_t)(PAGE - 1), end = ROUND_UP(va + len, PAGE);

    while (at < end) {
        uint32_t n = MIN(CHUNK, (end - at) / PAGE), i, run = 0;
        bool ok = prospero_cp_mem_rw(cp, vmid, at, buf, n * PAGE, false);

        if (!ok) {
            n = 1;
            ok = prospero_cp_mem_rw(cp, vmid, at, buf, PAGE, false);
        }
        for (i = 0; i <= n; i++) {
            bool fresh = false;

            if (ok && i < n) {
                uint64_t key = at + i * PAGE;
                gint64 h = page_hash(buf + i * PAGE) | 1;
                gpointer was = g_hash_table_lookup(r.pages,
                                                   (gpointer)(uintptr_t)key);

                fresh = (gint64)(uintptr_t)was != h;
                if (fresh) {
                    g_hash_table_insert(r.pages, (gpointer)(uintptr_t)key,
                                        (gpointer)(uintptr_t)h);
                }
            }
            if (!fresh && i > run) {
                uint64_t from = at + run * PAGE;

                put("MEM0", &from, 8, buf + run * PAGE, (i - run) * PAGE);
            }
            if (!fresh) {
                run = i + 1;
            }
        }
        at += n * (uint64_t)PAGE;
    }
}

static void rec_begin(uint8_t vmid, uint32_t queue)
{
    g_autofree char *name = g_strdup_printf("%s/%" PRId64 ".film", rec_dir(),
                                            g_get_real_time() / G_USEC_PER_SEC);
    FILE *f = fopen(name, "wb");
    QemuThread writer;

    if (!f) {
        qemu_log("prospero-film: cannot write %s\n", name);
        qatomic_set(&prospero_film_recording, 0);
        return;
    }
    r.f = g_new0(RecFile, 1);
    r.f->f = f;
    r.f->todo = g_async_queue_new();
    r.chunk = g_byte_array_sized_new(CHUNK_BYTES + CHUNK_BYTES / 2);
    qemu_thread_create(&writer, "film-writer", rec_writer, r.f,
                       QEMU_THREAD_DETACHED);
    r.pages = g_hash_table_new(g_direct_hash, g_direct_equal);
    r.ranges = g_array_new(false, false, sizeof(RecRange));
    r.vmid = vmid;
    r.queue = queue;
    r.from = g_get_monotonic_time();
    qatomic_set(&prospero_film_recording, 2);
}

static void rec_all(ProsperoGpuCp *cp)
{
    for (uint32_t i = 0; i < r.ranges->len; i++) {
        RecRange *g = &g_array_index(r.ranges, RecRange, i);

        put_mem(cp, r.vmid, g->base, g->span);
    }
}

static void rec_end(const char *why)
{
    qemu_log("prospero-film: %s, %u pictures, %" PRIu64 " bytes, %" PRId64
             " ms, at most %" PRId64 " ms at a time\n", why, r.picture, r.bytes,
             (g_get_monotonic_time() - r.from) / 1000, r.longest / 1000);
    rec_send();
    g_async_queue_push(r.f->todo, r.chunk);     /* empty */
    g_hash_table_destroy(r.pages);
    g_array_free(r.ranges, true);
    memset(&r, 0, sizeof(r));
    qatomic_set(&prospero_film_recording, 0);
}

void prospero_film_rec_packet(uint32_t queue, uint8_t vmid, uint32_t depth,
                              const uint32_t *w, uint32_t n)
{
    struct {
        uint32_t queue, vmid, depth, n;
        int64_t us;
    } head = { queue, vmid, depth, n, g_get_monotonic_time() - r.from };

    prospero_film_queue = queue;
    if (prospero_film_recording == 1) {
        uint32_t op = n ? (w[0] >> 8) & 0xffu : 0;

        rec_last.n = 0;
        if ((op == 0x15u || op == 0x16u) && n <= ARRAY_SIZE(rec_last.w)) {
            rec_last.queue = queue;
            rec_last.vmid = vmid;
            rec_last.depth = depth;
            rec_last.n = n;
            memcpy(rec_last.w, w, n * 4u);
        }
    }
    if (prospero_film_recording == 2 && queue == r.queue && !nonly) {
        put("PKT0", &head, sizeof(head), w, n * 4u);
    }
}

static void rec_use(ProsperoGpuCp *cp, const ProsperoFilmUse *u)
{
    uint32_t i;
    RecRange n = { .base = u->base, .span = u->span, .written = u->written };

    if (!u->base || !u->span || u->span > LAST_BYTES) {
        return;
    }
    for (i = 0; i < r.ranges->len; i++) {
        RecRange *g = &g_array_index(r.ranges, RecRange, i);

        if (g->base != u->base || g->span != u->span) {
            continue;
        }
        g->written |= u->written;
        if (!g->written) {
            uint64_t npages = (u->base + u->span - 1) / PAGE -
                              u->base / PAGE + 1, p;
            g_autofree unsigned long *bits = bitmap_new(npages);
            ProsperoMemWatch now;
            int rc;

            if (!prospero_cp_mem_watch(cp, r.vmid, u->base, u->span, &now,
                                       NULL)) {
                now.epoch = 0;
            }
            rc = prospero_cp_mem_written(cp, r.vmid, u->base, u->span,
                                         &g->watch, bits);
            g->watch = now;
            if (rc < 0) {
                put_mem(cp, r.vmid, u->base, u->span);
            } else if (rc) {
                for (p = find_first_bit(bits, npages); p < npages;
                     p = find_next_bit(bits, npages, p + 1)) {
                    put_mem(cp, r.vmid, (u->base / PAGE + p) * PAGE, PAGE);
                }
            }
        }
        return;
    }
    if (!prospero_cp_mem_watch(cp, r.vmid, u->base, u->span, &n.watch, NULL)) {
        n.watch.epoch = 0;
    }
    put_mem(cp, r.vmid, u->base, u->span);
    g_array_append_val(r.ranges, n);
}

void prospero_film_rec_dispatch(ProsperoGpuCp *cp, uint8_t vmid,
                                const CpPipelineState *st,
                                const uint32_t dim[3], uint32_t queue,
                                const ProsperoFilmUse *use, uint32_t nuse,
                                const uint64_t *read, uint32_t nread)
{
    struct {
        uint64_t pgm, hash;
        uint32_t vmid, dim[3], local[3], start[3], rsrc1, rsrc2, init, nuse;
        uint32_t user[CP_CS_USER_DATA];
        int64_t us;
    } head;
    int64_t t = g_get_monotonic_time();
    uint32_t i;
    uint64_t hash;

    if (!prospero_film_recording ||
        (prospero_film_recording == 2 &&
         ((queue != r.queue && !nonly) || vmid != r.vmid)) ||
        (nonly && !rec_only(st->cs_pgm_addr))) {
        return;
    }
    hash = prospero_film_code_hash(cp, vmid, st->cs_pgm_addr);
    if (nonly ? st->cs_pgm_addr == only[0] : hash == first_hash) {
        if (prospero_film_recording == 1) {
            if (r.skip) {
                r.skip--;
                return;
            }
            rec_begin(vmid, queue);
            if (!r.f) {
                return;
            }
            if (!nonly && rec_last.n && rec_last.queue == queue &&
                rec_last.vmid == vmid) {
                struct {
                    uint32_t queue, vmid, depth, n;
                    int64_t us;
                } pkt = { queue, vmid, rec_last.depth, rec_last.n, 0 };

                put("PKT0", &pkt, sizeof(pkt), rec_last.w, rec_last.n * 4u);
            }
        } else {
            if (!nonly) {
                rec_all(cp);
            }
            r.picture++;
            r.longest = MAX(r.longest, g_get_monotonic_time() - t);
            if (!--r.left) {
                put("END0", &r.picture, 4, NULL, 0);
                rec_end("done");
                return;
            }
        }
        put("PIC0", &r.picture, 4, NULL, 0);
    } else if (prospero_film_recording == 1) {
        return;
    }
    memset(&head, 0, sizeof(head));
    head.pgm = st->cs_pgm_addr;
    head.hash = hash;
    head.vmid = vmid;
    memcpy(head.dim, dim, sizeof(head.dim));
    memcpy(head.local, st->cs_num_threads, sizeof(head.local));
    memcpy(head.start, st->cs_start, sizeof(head.start));
    head.rsrc1 = st->cs_rsrc1;
    head.rsrc2 = st->cs_rsrc2;
    head.init = st->cs_dispatch_initiator;
    head.nuse = nuse;
    memcpy(head.user, st->cs_user_data, sizeof(head.user));
    head.us = g_get_monotonic_time() - r.from;
    put_mem(cp, vmid, st->cs_pgm_addr, 0x4000);
    for (i = 0; i < nread; i++) {
        if (read[i]) {
            put_mem(cp, vmid, read[i], 16);
        }
    }
    for (i = 0; i < nuse; i++) {
        rec_use(cp, &use[i]);
    }
    put("DSP0", &head, sizeof(head), use, nuse * sizeof(*use));
    r.longest = MAX(r.longest, g_get_monotonic_time() - t);
    if (r.bytes > 8 * LAST_BYTES || qatomic_read(&r.f->waiting) > QUEUE_BYTES) {
        rec_end("too much");
    }
}
