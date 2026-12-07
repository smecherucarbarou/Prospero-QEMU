/*
 * prospero-mon: bounded, low-overhead boot monitor for TCG guests.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Observation only; it never changes guest state.
 *   - retired instruction count (inline per-TB counter)
 *   - first execution and hit count of named guest addresses (milestones)
 *   - counts of interrupts/exceptions, first N exception edges, last 32
 *   - progress line every interval seconds (bounded line count)
 *
 * Arguments:
 *   out=<path>          log file (required)
 *   milestones=<path>   lines "<hex-vaddr> <name> [log=N] [reg=NAME]":
 *                       log=N records the first N hits, reg= adds a
 *                       register values (comma-separated, e.g. rdi,rsi)
 *                       mem=read/write/rw records actual access values at
 *                       that instruction, bounded by log=N (observation only)
 *                       sig:<16..128 hex digits> matches translated bytes;
 *                       offset=HEX reports the relocated image base.
 *   interval=<seconds>  progress interval (default 5)
 *   first=<n>           exception edges logged individually (default 64)
 *   maxlines=<n>        hard cap on log lines (default 20000)
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

typedef struct Milestone {
    uint64_t vaddr;
    char *name;
    uint64_t hits;
    uint64_t first_icount;
    double first_seconds;
    uint64_t log_limit;
    char *reg_name;
    enum qemu_plugin_mem_rw mem_mode;
    uint64_t mem_reads, mem_writes;
    uint8_t signature[64];
    size_t signature_len;
    uint64_t image_offset;
} Milestone;

typedef struct ImageHit {
    Milestone *milestone;
    uint64_t vaddr;
} ImageHit;

typedef struct Edge {
    uint64_t from, to, icount;
    int type;
} Edge;

static FILE *out;
static GMutex lock;
static struct qemu_plugin_scoreboard *insns;
static qemu_plugin_u64 insn_count;
static GHashTable *milestones;          /* vaddr -> Milestone* */
static GPtrArray *milestone_list;
static GHashTable *signatures;          /* first 8 bytes -> GPtrArray* */
static uint64_t interrupts, exceptions, hostcalls;
static Edge recent[32];
static uint64_t recent_n;
static uint64_t first_edges = 64, max_lines = 20000, lines;
static double interval = 5.0;
static gint64 start_us;
static GThread *ticker;
static volatile gboolean stopping;
static GHashTable *reg_handles;          /* name -> handle (per vCPU 0 layout) */
static gboolean want_regs;

static uint64_t total_insns(void)
{
    return qemu_plugin_u64_sum(insn_count);
}

static double elapsed(void)
{
    return (g_get_monotonic_time() - start_us) / 1e6;
}

static void emit(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void emit(const char *fmt, ...)
{
    va_list ap;

    if (!out || lines >= max_lines) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    if (++lines == max_lines) {
        fprintf(out, "log-limit-reached lines=%" PRIu64 "\n", lines);
    }
    fflush(out);
}

static uint64_t read_reg(const char *name)
{
    struct qemu_plugin_register *h;
    bool found = g_hash_table_lookup_extended(reg_handles, name, NULL, (gpointer *)&h);
    g_autoptr(GByteArray) buf = g_byte_array_new();
    uint64_t v = 0;

    /* QEMU encodes GDB register zero as a NULL-valued valid handle (RAX).
     * Presence in the descriptor table, not handle nonzeroness, is validity. */
    if (found && qemu_plugin_read_register(h, buf)) {
        memcpy(&v, buf->data, MIN(buf->len, sizeof(v)));
    }
    return v;
}

static void record_hit(unsigned int vcpu, Milestone *m, uint64_t pc)
{
    g_mutex_lock(&lock);
    if (m->signature_len && m->hits < MAX(m->log_limit, 1)) {
        emit("image-hit name=%s addr=0x%016" PRIx64 " base=0x%016"
             PRIx64 " offset=0x%" PRIx64 "\n", m->name, pc,
             pc - m->image_offset, m->image_offset);
    }
    if (m->hits < m->log_limit) {
        if (m->reg_name) {
            g_auto(GStrv) names = g_strsplit(m->reg_name, ",", 8);
            g_autoptr(GString) values = g_string_new(NULL);
            for (unsigned i = 0; names[i]; i++) {
                g_string_append_printf(values, "%s%s=0x%016" PRIx64,
                                       i ? " " : "", names[i], read_reg(names[i]));
            }
            emit("hit name=%s n=%" PRIu64 " t=%.3f icount=%" PRIu64
                 " %s vcpu=%u\n", m->name, m->hits + 1, elapsed(),
                 total_insns(), values->str, vcpu);
        } else {
            emit("hit name=%s n=%" PRIu64 " t=%.3f icount=%" PRIu64 "\n",
                 m->name, m->hits + 1, elapsed(), total_insns());
        }
    }
    if (!m->hits++) {
        m->vaddr = pc;
        m->first_icount = total_insns();
        m->first_seconds = elapsed();
        emit("milestone t=%.3f icount=%" PRIu64 " vcpu=%u addr=0x%016" PRIx64
             " name=%s\n", m->first_seconds, m->first_icount, vcpu, pc,
             m->name);
    }
    g_mutex_unlock(&lock);
}

static void milestone_hit(unsigned int vcpu, void *udata)
{
    Milestone *m = udata;
    record_hit(vcpu, m, m->vaddr);
}

static void image_hit(unsigned int vcpu, void *udata)
{
    ImageHit *hit = udata;
    record_hit(vcpu, hit->milestone, hit->vaddr);
}

static void memory_hit(unsigned int vcpu, qemu_plugin_meminfo_t info,
                       uint64_t vaddr, void *udata)
{
    ImageHit *hit = udata;
    Milestone *m = hit->milestone;
    qemu_plugin_mem_value value = qemu_plugin_mem_get_value(info);
    bool store = qemu_plugin_mem_is_store(info);
    uint64_t low = 0, high = 0;

    switch (value.type) {
    case QEMU_PLUGIN_MEM_VALUE_U8: low = value.data.u8; break;
    case QEMU_PLUGIN_MEM_VALUE_U16: low = value.data.u16; break;
    case QEMU_PLUGIN_MEM_VALUE_U32: low = value.data.u32; break;
    case QEMU_PLUGIN_MEM_VALUE_U64: low = value.data.u64; break;
    case QEMU_PLUGIN_MEM_VALUE_U128:
        low = value.data.u128.low;
        high = value.data.u128.high;
        break;
    }
    /* Access values come from the completed transaction, not lazy guest
     * register snapshots. Never read or modify guest memory through here. */
    g_mutex_lock(&lock);
    if (m->mem_reads + m->mem_writes < m->log_limit) {
        emit("memory name=%s vcpu=%u pc=0x%016" PRIx64 " kind=%s"
             " vaddr=0x%016" PRIx64 " size=%u low=0x%016" PRIx64
             " high=0x%016" PRIx64 "\n", m->name, vcpu, hit->vaddr,
             store ? "write" : "read", vaddr,
             1u << qemu_plugin_mem_size_shift(info), low, high);
    }
    if (store) {
        m->mem_writes++;
    } else {
        m->mem_reads++;
    }
    g_mutex_unlock(&lock);
}

static void observe_memory(struct qemu_plugin_insn *insn, Milestone *m,
                           uint64_t pc)
{
    if (m->mem_mode) {
        ImageHit *hit = g_new(ImageHit, 1);
        *hit = (ImageHit) { .milestone = m, .vaddr = pc };
        qemu_plugin_register_vcpu_mem_cb(insn, memory_hit,
            QEMU_PLUGIN_CB_NO_REGS, m->mem_mode, hit);
    }
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);

    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(
        tb, QEMU_PLUGIN_INLINE_ADD_U64, insn_count, n);
    if (!milestones) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t va = qemu_plugin_insn_vaddr(insn);
        Milestone *m = g_hash_table_lookup(milestones, &va);
        if (m) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, milestone_hit,
                m->reg_name ? QEMU_PLUGIN_CB_R_REGS : QEMU_PLUGIN_CB_NO_REGS, m);
            observe_memory(insn, m, va);
        }
        if (signatures) {
            uint8_t bytes[64];
            size_t len = 0;
            /* Inspect only contiguous translated instructions in this TB.
             * Never dereference a guest pointer or read beyond an insn. */
            size_t j = i;
            for (; j < n && len < 8; j++) {
                struct qemu_plugin_insn *next = qemu_plugin_tb_get_insn(tb, j);
                if (qemu_plugin_insn_vaddr(next) != va + len) {
                    break;
                }
                len += qemu_plugin_insn_data(next, bytes + len,
                                            sizeof(bytes) - len);
            }
            if (len >= 8) {
                uint64_t key;
                memcpy(&key, bytes, 8);
                GPtrArray *candidates = g_hash_table_lookup(signatures, &key);
                for (; candidates && j < n && len < sizeof(bytes); j++) {
                    struct qemu_plugin_insn *next = qemu_plugin_tb_get_insn(tb, j);
                    if (qemu_plugin_insn_vaddr(next) != va + len) {
                        break;
                    }
                    len += qemu_plugin_insn_data(next, bytes + len,
                                                sizeof(bytes) - len);
                }
                for (guint k = 0; candidates && k < candidates->len; k++) {
                    Milestone *s = g_ptr_array_index(candidates, k);
                    if (len >= s->signature_len &&
                        !memcmp(bytes, s->signature, s->signature_len)) {
                        /* The register API can expose a lazy PC from an
                         * earlier instruction. Use this translation's VA. */
                        ImageHit *hit = g_new(ImageHit, 1);
                        *hit = (ImageHit) { .milestone = s, .vaddr = va };
                        qemu_plugin_register_vcpu_insn_exec_cb(insn, image_hit,
                            s->reg_name ? QEMU_PLUGIN_CB_R_REGS :
                                          QEMU_PLUGIN_CB_NO_REGS, hit);
                        observe_memory(insn, s, va);
                    }
                }
            }
        }
    }
}

static void discon(qemu_plugin_id_t id, unsigned int vcpu,
                   enum qemu_plugin_discon_type type, uint64_t from,
                   uint64_t to)
{
    uint64_t ic;

    g_mutex_lock(&lock);
    switch (type) {
    case QEMU_PLUGIN_DISCON_INTERRUPT:
        interrupts++;
        break;
    case QEMU_PLUGIN_DISCON_EXCEPTION:
        exceptions++;
        break;
    default:
        hostcalls++;
        break;
    }
    ic = total_insns();
    recent[recent_n++ % G_N_ELEMENTS(recent)] =
        (Edge) { .from = from, .to = to, .icount = ic, .type = type };
    if (type != QEMU_PLUGIN_DISCON_INTERRUPT && exceptions <= first_edges) {
        emit("exception t=%.3f icount=%" PRIu64 " vcpu=%u from=0x%016" PRIx64
             " to=0x%016" PRIx64 "\n", elapsed(), ic, vcpu, from, to);
    } else if (type == QEMU_PLUGIN_DISCON_INTERRUPT && interrupts <= first_edges) {
        emit("interrupt t=%.3f icount=%" PRIu64 " vcpu=%u from=0x%016" PRIx64
             " to=0x%016" PRIx64 "\n", elapsed(), ic, vcpu, from, to);
    }
    g_mutex_unlock(&lock);
}

static gpointer tick(gpointer data)
{
    uint64_t last = 0;
    double last_t = 0;

    while (!stopping) {
        g_usleep((gulong)(interval * 1e6));
        if (stopping) {
            break;
        }
        g_mutex_lock(&lock);
        uint64_t now = total_insns();
        double t = elapsed();
        emit("progress t=%.1f icount=%" PRIu64 " mips=%.2f interrupts=%" PRIu64
             " exceptions=%" PRIu64 "\n", t, now,
             (now - last) / ((t - last_t) * 1e6), interrupts, exceptions);
        last = now;
        last_t = t;
        g_mutex_unlock(&lock);
    }
    return NULL;
}

static void plugin_exit(qemu_plugin_id_t id, void *p)
{
    stopping = TRUE;
    g_mutex_lock(&lock);
    lines = 0;                       /* the summary is always written */
    max_lines = G_MAXUINT64;
    emit("summary t=%.3f icount=%" PRIu64 " interrupts=%" PRIu64
         " exceptions=%" PRIu64 " hostcalls=%" PRIu64 "\n", elapsed(),
         total_insns(), interrupts, exceptions, hostcalls);
    for (guint i = 0; milestone_list && i < milestone_list->len; i++) {
        Milestone *m = g_ptr_array_index(milestone_list, i);
        emit("summary-milestone name=%s addr=0x%016" PRIx64 " hits=%" PRIu64
             " first_icount=%" PRIu64 " first_t=%.3f\n", m->name, m->vaddr,
             m->hits, m->first_icount, m->first_seconds);
        if (m->mem_mode) {
            emit("summary-memory name=%s reads=%" PRIu64 " writes=%" PRIu64
                 "\n", m->name, m->mem_reads, m->mem_writes);
        }
    }
    for (uint64_t i = recent_n > 32 ? recent_n - 32 : 0; i < recent_n; i++) {
        Edge *e = &recent[i % 32];
        emit("summary-edge type=%d icount=%" PRIu64 " from=0x%016" PRIx64
             " to=0x%016" PRIx64 "\n", e->type, e->icount, e->from, e->to);
    }
    g_mutex_unlock(&lock);
    if (out) {
        fclose(out);
        out = NULL;
    }
}

static void vcpu_init(qemu_plugin_id_t id, unsigned int vcpu)
{
    g_autoptr(GArray) regs = NULL;

    if (!want_regs || reg_handles) {
        return;
    }
    reg_handles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    regs = qemu_plugin_get_registers();
    for (guint i = 0; i < regs->len; i++) {
        qemu_plugin_reg_descriptor *d =
            &g_array_index(regs, qemu_plugin_reg_descriptor, i);
        g_hash_table_insert(reg_handles, g_strdup(d->name), d->handle);
    }
}

static bool load_milestones(const char *path)
{
    g_autofree char *text = NULL;
    g_auto(GStrv) rows = NULL;

    if (!g_file_get_contents(path, &text, NULL, NULL)) {
        return false;
    }
    milestones = g_hash_table_new(g_int64_hash, g_int64_equal);
    milestone_list = g_ptr_array_new();
    rows = g_strsplit(text, "\n", -1);
    for (int i = 0; rows[i]; i++) {
        char *line = g_strstrip(rows[i]), *end;
        if (!*line || *line == '#') {
            continue;
        }
        Milestone *m = g_new0(Milestone, 1);
        g_auto(GStrv) words = NULL;
        if (g_str_has_prefix(line, "sig:")) {
            end = line + 4;
            char *hex = end;
            while (g_ascii_isxdigit(*end)) {
                end++;
            }
            size_t digits = end - hex;
            if (digits < 16 || digits > 128 || (digits & 1) ||
                !g_ascii_isspace(*end)) {
                g_free(m);
                return false;
            }
            m->signature_len = digits / 2;
            for (size_t b = 0; b < m->signature_len; b++) {
                m->signature[b] = (g_ascii_xdigit_value(hex[b * 2]) << 4) |
                                  g_ascii_xdigit_value(hex[b * 2 + 1]);
            }
        } else {
            m->vaddr = g_ascii_strtoull(line, &end, 16);
        }
        words = g_strsplit_set(g_strstrip(end), " \t", -1);
        m->name = g_strdup(words[0] ? words[0] : "unnamed");
        for (int w = 1; words[0] && words[w]; w++) {
            if (g_str_has_prefix(words[w], "log=")) {
                m->log_limit = g_ascii_strtoull(words[w] + 4, NULL, 10);
            } else if (g_str_has_prefix(words[w], "reg=")) {
                m->reg_name = g_strdup(words[w] + 4);
                want_regs = TRUE;
            } else if (g_str_has_prefix(words[w], "offset=")) {
                m->image_offset = g_ascii_strtoull(words[w] + 7, NULL, 16);
            } else if (g_str_has_prefix(words[w], "mem=")) {
                const char *mode = words[w] + 4;
                if (!strcmp(mode, "read")) {
                    m->mem_mode = QEMU_PLUGIN_MEM_R;
                } else if (!strcmp(mode, "write")) {
                    m->mem_mode = QEMU_PLUGIN_MEM_W;
                } else if (!strcmp(mode, "rw")) {
                    m->mem_mode = QEMU_PLUGIN_MEM_RW;
                } else {
                    return false;
                }
            }
        }
        if (m->signature_len) {
            if (!signatures) {
                signatures = g_hash_table_new(g_int64_hash, g_int64_equal);
            }
            uint64_t key;
            memcpy(&key, m->signature, 8);
            GPtrArray *bucket = g_hash_table_lookup(signatures, &key);
            if (!bucket) {
                bucket = g_ptr_array_new();
                uint64_t *stored = g_new(uint64_t, 1);
                *stored = key;
                g_hash_table_insert(signatures, stored, bucket);
            }
            g_ptr_array_add(bucket, m);
        } else {
            g_hash_table_insert(milestones, &m->vaddr, m);
        }
        g_ptr_array_add(milestone_list, m);
    }
    return true;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,
                                           const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *path = NULL;

    for (int i = 0; i < argc; i++) {
        g_auto(GStrv) kv = g_strsplit(argv[i], "=", 2);
        if (!kv[1]) {
            fprintf(stderr, "prospero-mon: bad argument %s\n", argv[i]);
            return -1;
        }
        if (!strcmp(kv[0], "out")) {
            path = argv[i] + 4;
        } else if (!strcmp(kv[0], "milestones")) {
            if (!load_milestones(kv[1])) {
                fprintf(stderr, "prospero-mon: cannot read %s\n", kv[1]);
                return -1;
            }
        } else if (!strcmp(kv[0], "interval")) {
            interval = g_ascii_strtod(kv[1], NULL);
        } else if (!strcmp(kv[0], "first")) {
            first_edges = g_ascii_strtoull(kv[1], NULL, 10);
        } else if (!strcmp(kv[0], "maxlines")) {
            max_lines = g_ascii_strtoull(kv[1], NULL, 10);
        } else {
            fprintf(stderr, "prospero-mon: unknown argument %s\n", kv[0]);
            return -1;
        }
    }
    if (!path || interval < 0.1) {
        fprintf(stderr, "prospero-mon: out=<path> required\n");
        return -1;
    }
    out = fopen(path, "a");
    if (!out) {
        return -1;
    }
    start_us = g_get_monotonic_time();
    insns = qemu_plugin_scoreboard_new(sizeof(uint64_t));
    insn_count = qemu_plugin_scoreboard_u64(insns);
    emit("start milestones=%u\n", milestone_list ? milestone_list->len : 0);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_vcpu_discon_cb(id, QEMU_PLUGIN_DISCON_ALL, discon);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    ticker = g_thread_new("prospero-mon", tick, NULL);
    return 0;
}
