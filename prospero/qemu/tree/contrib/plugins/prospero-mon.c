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
 *                       peek=REG+OFF[,...] (with reg=) logs the qword at
 *                       REG+OFF; peek=*REG+OFF logs 16 bytes at that qword
 *                       (read on logged hits only; observation only)
 *                       sig:<16..128 hex digits> matches translated bytes;
 *                       offset=HEX reports the relocated image base.
 *                       if=EXPR=TEXT counts only hits where the bytes at
 *                       EXPR start with TEXT; key=EXPR keeps the last hit
 *                       per qword at EXPR (summary-last lines). EXPR is
 *                       REG[+OFF]{>OFF}, ">" following a pointer; peek=$EXPR
 *                       logs text. after=SECONDS ignores earlier hits.
 *                       ifv=EXPR=V[|V..][/MASK] (repeatable, ANDed) counts
 *                       only hits where (qword at EXPR) & MASK is one of V;
 *                       ifv=%REG=V compares the register value itself.
 *                       tag=EXPR tagpc=HEX: each hit records the qword at
 *                       EXPR for the vCPU; @usample samples taken at HEX
 *                       are then counted under that value (pc=tag|1).
 *                       A line "@usample SECONDS" histograms user-mode PCs
 *                       interrupted after SECONDS (summary-upc lines).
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
    char *peek;
    char *cond;                 /* if=EXPR=TEXT */
    char *vcond[4];             /* ifv=[%]EXPR=VALUE[/MASK], all must hold */
    char *last_key;             /* key=EXPR: keep the last hit per key */
    GHashTable *last;           /* key -> formatted hit */
    GHashTable *last_count;     /* key -> hits with that key */
    double after;               /* after=SECONDS: ignore earlier hits */
    char *tag;                  /* tag=EXPR: remember a caller per vCPU */
    uint64_t tag_pc;            /* tagpc=HEX: samples there use the tag */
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
/* Exceptions raised in kernel mode (from >= 2^63), kept apart from the
 * interrupt-dominated ecent ring: summary-kexc lines. */
typedef struct KExc {
    uint64_t from, to, icount;
    double t;
    unsigned vcpu;
} KExc;
static KExc kexc[256];
static uint64_t kexc_n;
static uint64_t recent_n;
static uint64_t first_edges = 64, max_lines = 20000, lines;
static double interval = 5.0;
static gint64 start_us;
static GThread *ticker;
static volatile gboolean stopping;
static GHashTable *reg_handles;          /* name -> handle (per vCPU 0 layout) */
/*
 * User-PC sampling: interrupts taken from user mode (canonical low half)
 * after usample_after seconds, bucketed by 4 KiB page. The first sample of a
 * page keeps 16 code bytes at its PC so the page can be matched to a module
 * offline. Observation only.
 */
typedef struct USample {
    uint64_t pc, count;
    uint8_t code[16];
    bool code_ok;
} USample;
static GHashTable *usample;              /* page -> USample* */
static double usample_after = -1;
static uint64_t usample_user, usample_kernel;
static bool usample_kernel_pcs;
/*
 * Attribution of samples taken at one PC (e.g. an interrupt-enable point,
 * where interrupts held off by a masked section are delivered) to the
 * caller recorded by a tag= milestone on that vCPU.
 */
#define TAG_VCPUS 256
static uint64_t vcpu_tag[TAG_VCPUS], vcpu_tag_pc[TAG_VCPUS];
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

static bool read_u64(uint64_t addr, uint64_t *v)
{
    g_autoptr(GByteArray) buf = g_byte_array_new();

    if (!qemu_plugin_read_memory_vaddr(addr, buf, 8)) {
        return false;
    }
    memcpy(v, buf->data, 8);
    return true;
}

/*
 * Address expression "REG[+OFF]{>OFF}": REG+OFF, then for each ">OFF" load
 * the qword there and add OFF (a pointer chain). OFF may be negative.
 */
static bool eval_addr(const char *expr, uint64_t *addr)
{
    g_auto(GStrv) parts = g_strsplit(expr, ">", 8);
    const char *plus = strchr(parts[0], '+');
    g_autofree char *reg = g_strndup(parts[0], plus ? (gsize)(plus - parts[0])
                                                    : strlen(parts[0]));

    *addr = read_reg(reg) + (plus ? g_ascii_strtoull(plus + 1, NULL, 0) : 0);
    for (unsigned i = 1; parts[i]; i++) {
        uint64_t p;

        if (!read_u64(*addr, &p)) {
            return false;
        }
        *addr = p + g_ascii_strtoull(parts[i], NULL, 0);
    }
    return true;
}

/* "if=EXPR=TEXT": the bytes at EXPR start with TEXT. */
static bool cond_holds(const char *cond)
{
    const char *eq = strrchr(cond, '=');
    g_autofree char *expr = NULL;
    g_autoptr(GByteArray) buf = g_byte_array_new();
    uint64_t addr;
    size_t len;

    if (!eq) {
        return false;
    }
    expr = g_strndup(cond, eq - cond);
    len = strlen(eq + 1);
    return len && eval_addr(expr, &addr) &&
           qemu_plugin_read_memory_vaddr(addr, buf, len) &&
           memcmp(buf->data, eq + 1, len) == 0;
}

/*
 * "ifv=EXPR=VALUE[/MASK]": (qword at EXPR) & MASK == VALUE; "%REG=VALUE"
 * compares the register itself. VALUE may list alternatives "A|B|C".
 */
static bool vcond_holds(const char *cond)
{
    const char *eq = strrchr(cond, '=');
    g_autofree char *expr = NULL;
    g_auto(GStrv) alts = NULL;
    uint64_t v = 0, mask = ~0ULL;
    const char *slash;

    if (!eq) {
        return false;
    }
    expr = g_strndup(cond, eq - cond);
    slash = strchr(eq + 1, '/');
    if (slash) {
        mask = g_ascii_strtoull(slash + 1, NULL, 0);
    }
    if (expr[0] == '%') {
        v = read_reg(expr + 1);
    } else {
        uint64_t addr;

        if (!eval_addr(expr, &addr) || !read_u64(addr, &v)) {
            return false;
        }
    }
    v &= mask;
    alts = g_strsplit(eq + 1, "|", 16);
    for (unsigned i = 0; alts[i]; i++) {
        if ((g_ascii_strtoull(alts[i], NULL, 0) & mask) == v) {
            return true;
        }
    }
    return false;
}

static bool vconds_hold(Milestone *m)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(m->vcond) && m->vcond[i]; i++) {
        if (!vcond_holds(m->vcond[i])) {
            return false;
        }
    }
    return true;
}

/* "EXPR" -> qword at EXPR; "*EXPR" -> 16 bytes at that qword. */
static void append_peeks(GString *values, const char *spec)
{
    g_auto(GStrv) items = g_strsplit(spec, ",", 16);

    for (unsigned i = 0; items[i]; i++) {
        const char *it = items[i];
        bool indirect = *it == '*';
        uint64_t addr, ptr = 0;
        g_autoptr(GByteArray) buf = g_byte_array_new();

        if (*it == '$') {
            /* "$EXPR": printable text at EXPR (up to 32 bytes). */
            g_string_append_printf(values, " [%s]=\"", items[i]);
            if (eval_addr(it + 1, &addr) &&
                qemu_plugin_read_memory_vaddr(addr, buf, 32)) {
                for (unsigned b = 0; b < 32 && buf->data[b]; b++) {
                    char c = buf->data[b];
                    g_string_append_c(values, g_ascii_isprint(c) && c != '"'
                                              ? c : '.');
                }
            }
            g_string_append_c(values, '"');
            continue;
        }
        it += indirect;
        if (!eval_addr(it, &addr) || !qemu_plugin_read_memory_vaddr(addr, buf, 8)) {
            g_string_append_printf(values, " [%s]=fault", items[i]);
            continue;
        }
        memcpy(&ptr, buf->data, 8);
        if (!indirect) {
            g_string_append_printf(values, " [%s]=0x%016" PRIx64, items[i], ptr);
            continue;
        }
        g_string_append_printf(values, " [%s]=0x%016" PRIx64 ":", items[i], ptr);
        g_byte_array_set_size(buf, 0);
        if (!qemu_plugin_read_memory_vaddr(ptr, buf, 16)) {
            g_string_append(values, "fault");
            continue;
        }
        for (unsigned b = 0; b < 16; b++) {
            g_string_append_printf(values, "%02x", buf->data[b]);
        }
    }
}

static GString *hit_values(Milestone *m)
{
    g_auto(GStrv) names = g_strsplit(m->reg_name, ",", 8);
    GString *values = g_string_new(NULL);

    for (unsigned i = 0; names[i]; i++) {
        g_string_append_printf(values, "%s%s=0x%016" PRIx64,
                               i ? " " : "", names[i], read_reg(names[i]));
    }
    if (m->peek) {
        append_peeks(values, m->peek);
    }
    return values;
}

static void record_hit(unsigned int vcpu, Milestone *m, uint64_t pc)
{
    g_mutex_lock(&lock);
    if ((m->after > 0 && elapsed() < m->after) ||
        (m->vcond[0] && !vconds_hold(m)) ||
        (m->cond && !cond_holds(m->cond))) {
        g_mutex_unlock(&lock);
        return;
    }
    if (m->last_key && m->reg_name) {
        uint64_t addr, key = 0;
        GString *values;

        if (eval_addr(m->last_key, &addr) && read_u64(addr, &key)) {
            g_autofree char *pfx = g_strdup_printf("t=%.3f vcpu=%u ",
                                                   elapsed(), vcpu);

            values = hit_values(m);
            g_string_prepend(values, pfx);
            uint64_t *count = g_hash_table_lookup(m->last_count, &key);

            if (!count) {
                count = g_new0(uint64_t, 1);
                g_hash_table_insert(m->last_count,
                                    g_memdup2(&key, sizeof(key)), count);
            }
            ++*count;
            g_hash_table_insert(m->last, g_memdup2(&key, sizeof(key)),
                                g_string_free(values, FALSE));
        }
    }
    if (m->signature_len && m->hits < MAX(m->log_limit, 1)) {
        emit("image-hit name=%s addr=0x%016" PRIx64 " base=0x%016"
             PRIx64 " offset=0x%" PRIx64 "\n", m->name, pc,
             pc - m->image_offset, m->image_offset);
    }
    if (m->hits < m->log_limit) {
        if (m->reg_name) {
            g_autoptr(GString) values = hit_values(m);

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

    if (m->tag) {
        uint64_t addr, v = 0;

        if (vcpu < TAG_VCPUS && eval_addr(m->tag, &addr) && read_u64(addr, &v)) {
            vcpu_tag[vcpu] = v;
            vcpu_tag_pc[vcpu] = m->tag_pc;
        }
        return;
    }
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
                (m->reg_name || m->tag || m->cond || m->vcond[0] || m->last_key)
                    ? QEMU_PLUGIN_CB_R_REGS : QEMU_PLUGIN_CB_NO_REGS, m);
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
                            (s->reg_name || s->cond || s->vcond[0]) ? QEMU_PLUGIN_CB_R_REGS :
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
        if (usample && elapsed() >= usample_after) {
            if ((from >> 47) && !usample_kernel_pcs) {
                usample_kernel++;
            } else {
                bool k = from >> 47;
                uint64_t page = from & (k ? ~0xffULL : ~0xfffULL);

                if (k && vcpu < TAG_VCPUS && vcpu_tag_pc[vcpu] == from) {
                    /* Odd key: attributed to the tagged caller. */
                    page = vcpu_tag[vcpu] | 1;
                    from = vcpu_tag[vcpu];
                }
                USample *s = g_hash_table_lookup(usample, &page);

                if (k) {
                    usample_kernel++;
                } else {
                    usample_user++;
                }
                if (!s) {
                    g_autoptr(GByteArray) buf = g_byte_array_new();
                    uint64_t *key = g_new(uint64_t, 1);

                    s = g_new0(USample, 1);
                    s->pc = from;
                    s->code_ok = qemu_plugin_read_memory_vaddr(from, buf, 16);
                    if (s->code_ok) {
                        memcpy(s->code, buf->data, 16);
                    }
                    *key = page;
                    g_hash_table_insert(usample, key, s);
                }
                s->count++;
            }
        }
        break;
    case QEMU_PLUGIN_DISCON_EXCEPTION:
        exceptions++;
        if (from >> 63) {
            kexc[kexc_n++ % G_N_ELEMENTS(kexc)] = (KExc) {
                .from = from, .to = to, .icount = total_insns(),
                .t = elapsed(), .vcpu = vcpu };
        }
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

static gint usample_cmp(gconstpointer a, gconstpointer b)
{
    const USample *x = a, *y = b;

    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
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
        if (m->last) {
            GHashTableIter it;
            gpointer k, v;

            g_hash_table_iter_init(&it, m->last);
            while (g_hash_table_iter_next(&it, &k, &v)) {
                uint64_t *c = g_hash_table_lookup(m->last_count, k);

                emit("summary-last name=%s key=0x%016" PRIx64 " count=%"
                     PRIu64 " %s\n", m->name, *(uint64_t *)k, c ? *c : 0,
                     (char *)v);
            }
        }
        if (m->mem_mode) {
            emit("summary-memory name=%s reads=%" PRIu64 " writes=%" PRIu64
                 "\n", m->name, m->mem_reads, m->mem_writes);
        }
    }
    if (usample) {
        GList *vals = g_list_sort(g_hash_table_get_values(usample),
                                  usample_cmp);
        unsigned n = 0;

        emit("summary-usample after=%.1f user=%" PRIu64 " kernel=%" PRIu64
             " pages=%u\n", usample_after, usample_user, usample_kernel,
             g_hash_table_size(usample));
        for (GList *l = vals; l && n < 150; l = l->next, n++) {
            USample *s = l->data;
            char hex[33] = "fault";

            if (s->code_ok) {
                for (unsigned b = 0; b < 16; b++) {
                    snprintf(hex + 2 * b, 3, "%02x", s->code[b]);
                }
            }
            emit("summary-upc count=%" PRIu64 " pc=0x%" PRIx64 " code=%s\n",
                 s->count, s->pc, hex);
        }
        g_list_free(vals);
    }
    for (uint64_t i = kexc_n > 256 ? kexc_n - 256 : 0; i < kexc_n; i++) {
        KExc *k = &kexc[i % 256];
        emit("summary-kexc t=%.3f icount=%" PRIu64 " vcpu=%u from=0x%016"
             PRIx64 " to=0x%016" PRIx64 "\n", k->t, k->icount, k->vcpu,
             k->from, k->to);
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
        if (g_str_has_prefix(line, "@usample ")) {
            /*
             * "@usample SECONDS [kernel]": histogram of interrupted user
             * PCs (4 KiB buckets); with "kernel", kernel PCs too (256-byte
             * buckets).
             */
            char *rest;

            usample_after = g_ascii_strtod(line + 9, &rest);
            usample_kernel_pcs = strstr(rest, "kernel") != NULL;
            usample = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                            g_free, g_free);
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
            } else if (g_str_has_prefix(words[w], "tag=")) {
                m->tag = g_strdup(words[w] + 4);
                want_regs = TRUE;
            } else if (g_str_has_prefix(words[w], "tagpc=")) {
                m->tag_pc = g_ascii_strtoull(words[w] + 6, NULL, 16);
            } else if (g_str_has_prefix(words[w], "after=")) {
                m->after = g_ascii_strtod(words[w] + 6, NULL);
            } else if (g_str_has_prefix(words[w], "if=")) {
                m->cond = g_strdup(words[w] + 3);
                want_regs = TRUE;
            } else if (g_str_has_prefix(words[w], "ifv=")) {
                unsigned k = 0;

                while (k < G_N_ELEMENTS(m->vcond) && m->vcond[k]) {
                    k++;
                }
                if (k == G_N_ELEMENTS(m->vcond)) {
                    return false;
                }
                m->vcond[k] = g_strdup(words[w] + 4);
                want_regs = TRUE;
            } else if (g_str_has_prefix(words[w], "key=")) {
                m->last_key = g_strdup(words[w] + 4);
                m->last = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                                g_free, g_free);
                m->last_count = g_hash_table_new_full(g_int64_hash,
                                                      g_int64_equal,
                                                      g_free, g_free);
                want_regs = TRUE;
            } else if (g_str_has_prefix(words[w], "peek=")) {
                /* Needs reg= too: peeks are logged with the register line. */
                m->peek = g_strdup(words[w] + 5);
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
