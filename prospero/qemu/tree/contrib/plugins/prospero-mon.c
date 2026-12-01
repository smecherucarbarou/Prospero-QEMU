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
 *                       register value (e.g. an indirect call target)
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
} Milestone;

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
    struct qemu_plugin_register *h = g_hash_table_lookup(reg_handles, name);
    g_autoptr(GByteArray) buf = g_byte_array_new();
    uint64_t v = 0;

    if (h && qemu_plugin_read_register(h, buf) > 0) {
        memcpy(&v, buf->data, MIN(buf->len, sizeof(v)));
    }
    return v;
}

static void milestone_hit(unsigned int vcpu, void *udata)
{
    Milestone *m = udata;
    uint64_t reg = m->reg_name ? read_reg(m->reg_name) : 0;

    g_mutex_lock(&lock);
    if (m->hits < m->log_limit) {
        if (m->reg_name) {
            emit("hit name=%s n=%" PRIu64 " t=%.3f icount=%" PRIu64 " %s=0x%016"
                 PRIx64 "\n", m->name, m->hits + 1, elapsed(), total_insns(),
                 m->reg_name, reg);
        } else {
            emit("hit name=%s n=%" PRIu64 " t=%.3f icount=%" PRIu64 "\n",
                 m->name, m->hits + 1, elapsed(), total_insns());
        }
    }
    if (!m->hits++) {
        m->first_icount = total_insns();
        m->first_seconds = elapsed();
        emit("milestone t=%.3f icount=%" PRIu64 " vcpu=%u addr=0x%016" PRIx64
             " name=%s\n", m->first_seconds, m->first_icount, vcpu, m->vaddr,
             m->name);
    }
    g_mutex_unlock(&lock);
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
        m->vaddr = g_ascii_strtoull(line, &end, 16);
        words = g_strsplit_set(g_strstrip(end), " \t", -1);
        m->name = g_strdup(words[0] ? words[0] : "unnamed");
        for (int w = 1; words[0] && words[w]; w++) {
            if (g_str_has_prefix(words[w], "log=")) {
                m->log_limit = g_ascii_strtoull(words[w] + 4, NULL, 10);
            } else if (g_str_has_prefix(words[w], "reg=")) {
                m->reg_name = g_strdup(words[w] + 4);
                want_regs = TRUE;
            }
        }
        g_hash_table_insert(milestones, &m->vaddr, m);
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
