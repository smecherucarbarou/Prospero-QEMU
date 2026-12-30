/*
 * ACV wave interpreter: acv_fast.c must give the results of acv_vec.c.
 *
 *   test-prospero-acv           random instructions through both
 *   test-prospero-acv FILE      jobs recorded with PROSPERO_ACV_RECORD=FILE:
 *                               checks their output and prints the time
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "../../hw/i386/prospero/acv_fast.h"

#define REGS 12u
static uint64_t seed = 0x9e3779b97f4a7c15ull;

static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed >> 16;
}

static uint32_t value(void)
{
    static const uint32_t odd[] = {
        0, 1, 2, 31, 32, 0xffffffff, 0x80000000, 0x7fffffff, 0x3f800000,
        0xbf800000, 0x3f000000, 0xbf000000, 0x7f800000, 0xff800000, 0x7fc00000,
        0x4f000000, 0xcf000000, 0x4effffff, 0x00000001, 0x80000001, 0x00800000,
        0x3f7fffff, 0x4b000001, 0x33800000,
    };
    float f;
    uint32_t u;

    switch (rnd() % 4) {
    case 0: return odd[rnd() % ARRAY_SIZE(odd)];
    case 1: return rnd();
    case 2: return rnd() % 4096 * 4;
    default:
        f = ((int32_t)rnd() / 2147483648.0f) * (1 << rnd() % 12);
        memcpy(&u, &f, 4);
        return u;
    }
}

static bool nan32(uint32_t v)
{
    return (v & 0x7fffffff) > 0x7f800000;
}

static uint32_t vsrc(void)
{
    static const uint32_t scalar[] = { 106, 126, 128, 129, 193, 242, 255, 3, 4 };

    return rnd() % 4 ? 256 + rnd() % REGS : scalar[rnd() % ARRAY_SIZE(scalar)];
}

static void random_test(void)
{
    AcvCore *a = g_new0(AcvCore, 1), *b = g_new0(AcvCore, 1);
    uint8_t *la = g_malloc0(0x20000), *lb = g_malloc0(0x20000);
    unsigned fast = 0, fast_dpp = 0, total = 0, seen[4][256] = { 0 }, kinds = 0;

    a->lds_size = b->lds_size = 0x4000;
    for (unsigned n = 0; n < 1500000; n++) {
        uint32_t w[5] = { 0 }, vd = rnd() % REGS;
        AcvOp o = { 0 };
        char err[96];
        bool ok;

        switch (rnd() % 6) {
        case 0:                                             /* VOP2 */
            w[0] = (rnd() % 0x3e) << 25 | vd << 17 | (rnd() % REGS) << 9 | vsrc();
            if (rnd() % 2) {                                /* DPP16, DPP8 */
                static const uint8_t kind[] = { 250, 250, 250, 233, 234 };
                uint32_t k = kind[rnd() % 5];

                w[0] = (w[0] & ~0x1ffu) | k;
                w[1] = (rnd() & 0xffffff00u) | rnd() % REGS;
                if (k == 250) {
                    static const uint16_t ctl[] = {
                        0x101, 0x107, 0x10f, 0x111, 0x118, 0x11f, 0x121, 0x12f,
                        0x140, 0x141, 0x150, 0x15f, 0x160, 0x16f, 0xe4, 0x1b,
                    };
                    w[1] = (w[1] & ~0x1ff00u) |
                           (uint32_t)ctl[rnd() % ARRAY_SIZE(ctl)] << 8;
                    if (rnd() % 2) {
                        w[1] |= 0xff000000u;
                    }
                }
            }
            break;
        case 1:                                             /* VOP1 */
            w[0] = 0x3fu << 25 | vd << 17 | (rnd() % 0x60) << 9 | vsrc();
            break;
        case 2:                                             /* VOPC */
            w[0] = 0x3eu << 25 | (rnd() & 0xff) << 17 | (rnd() % REGS) << 9 |
                   vsrc();
            break;
        case 3:                                             /* DS */
            w[0] = 0x36u << 26 | (rnd() & 0xff) << 18 |
                   (rnd() % 3 ? rnd() % 64 : rnd() & 0xffff);
            w[1] = vd << 24 | (rnd() % REGS) << 16 | (rnd() % REGS) << 8 |
                   rnd() % REGS;
            break;
        default:                                            /* VOP3 */
            w[0] = 0x35u << 26 | (rnd() & 0x3ff) << 16 |
                   (rnd() % 3 ? 0 : (rnd() & 0x87) << 8) | vd;
            w[1] = (rnd() % 3 ? 0 : (rnd() & 0x1f) << 27) | vsrc() << 18 |
                   vsrc() << 9 | vsrc();
            break;
        }
        if ((w[0] >> 26) == 0x35) {
            w[2] = value();
        } else if (!w[1]) {
            w[1] = value();
        }
        if (!rdna_decode_insn(w, 5, 0, &o.in, err, sizeof(err))) {
            continue;
        }
        total++;
        acv_dpp_init(&o.in, &o.dpp);
        o.fn = acv_fast_function(&o);
        if (!o.fn) {
            continue;
        }
        for (unsigned r = 0; r < REGS + 5; r++) {
            for (unsigned l = 0; l < ACV_LANES; l++) {
                a->v[r][l] = b->v[r][l] = value();
            }
            if (rnd() % 4 == 0) {           /* neighbours, for LDS */
                for (unsigned l = 0; l < ACV_LANES; l++) {
                    a->v[r][l] = b->v[r][l] = a->v[r][0] % 0x4100 + l * 4;
                }
            }
        }
        for (unsigned i = 0; i < ACV_SGPRS; i++) {
            a->s[i] = b->s[i] = value();
        }
        a->s[ACV_SRC_EXEC_LO] = b->s[ACV_SRC_EXEC_LO] = rnd() % 2 ? ~0u : rnd();
        a->lds = la;
        b->lds = lb;
        if (o.in.kind == RDNA_K_DS) {
            for (unsigned i = 0; i < 0x4000; i += 4) {
                stl_le_p(la + i, rnd());
            }
            memcpy(lb, la, 0x4000);
        }
        o.fn(a, &o);
        fast++;
        fast_dpp += o.in.dpp;
        kinds += !seen[o.in.kind & 3][o.in.alu & 255]++;
        ok = acv_slow_vector(b, &o.in);
        for (unsigned r = 0; ok && r < REGS + 5; r++) {
            for (unsigned l = 0; ok && l < ACV_LANES; l++) {
                uint32_t x = a->v[r][l], y = b->v[r][l];

                ok = x == y || (nan32(x) && nan32(y) && o.in.kind == RDNA_K_VALU);
                if (!ok) {
                    printf("lane %u v%u: fast %08x, slow %08x\n", l, r, x, y);
                }
                a->v[r][l] = y;     /* a NaN's payload may differ */
            }
        }
        ok = ok && !memcmp(a->s, b->s, sizeof(a->s)) &&
             (o.in.kind != RDNA_K_DS || !memcmp(la, lb, 0x4000));
        if (!ok) {
            printf("kind %u alu %u: %08x %08x %08x abs %u neg %u omod %u "
                   "clamp %u\n", o.in.kind, o.in.alu, w[0], w[1], w[2], o.in.abs,
                   o.in.neg, o.in.omod, o.in.clamp);
            exit(1);
        }
    }
    printf("%u instructions, %u of them fast, %u with DPP, "
           "%u different operations\n", total, fast, fast_dpp, kinds);
    g_assert_cmpuint(kinds, >, 55);
}

static uint8_t *rec, *rec_end;
static unsigned events, checked, wrong;
static bool check_output;

typedef struct Event {
    uint32_t type, lo, hi, b, len;
    uint8_t data[];
} Event;

static Event *next_event(void)
{
    Event *e = (Event *)rec;

    if (rec + sizeof(*e) > rec_end || rec + sizeof(*e) + e->len > rec_end) {
        printf("the recording ends early\n");
        exit(1);
    }
    rec += sizeof(*e) + e->len;
    events++;
    return e;
}

static bool replay_mem(void *opaque, uint64_t va, void *buf, uint32_t len, bool wr)
{
    Event *e = next_event();

    if (e->type != (wr ? 3 : 2) || e->len != len) {
        printf("event %u: DMA of 0x%x bytes, recorded type %u with 0x%x\n",
               events, len, e->type, e->len);
        exit(1);
    }
    if (!wr) {
        memcpy(buf, e->data, len);
    } else if (check_output) {
        checked += len;
        for (unsigned i = 0; i + 4 <= len; i += 4) {
            wrong += memcmp((uint8_t *)buf + i, e->data + i, 4) != 0;
        }
    }
    return true;
}

static uint64_t replay_time(void *opaque)
{
    Event *e = next_event();

    g_assert_cmpuint(e->type, ==, 4);
    return e->lo | (uint64_t)e->hi << 32;
}

static void replay_interrupt(void *opaque, uint32_t payload)
{
}

static int replay(const char *path)
{
    g_autofree char *file = NULL;
    gsize size;
    double best = 1e9;
    unsigned jobs = 0;
    uint64_t insns = 0;

    if (!g_file_get_contents(path, &file, &size, NULL)) {
        printf("cannot read %s\n", path);
        return 1;
    }
    for (unsigned pass = 0; pass < 5; pass++) {
        uint32_t *head = (uint32_t *)file;
        AcvCore *c = g_malloc(sizeof(*c));
        int64_t t0;
        uint64_t first;

        g_assert_cmpuint(head[3], ==, sizeof(*c));
        memcpy(c, file + 16, sizeof(*c));
        c->imem = g_memdup2(file + 16 + sizeof(*c), head[1]);
        c->lds = g_memdup2(file + 16 + sizeof(*c) + head[1], head[2]);
        c->host_interrupt = replay_interrupt;
        c->mem_rw = replay_mem;
        c->realtime = replay_time;
        rec = (uint8_t *)file + 16 + sizeof(*c) + head[1] + head[2];
        rec_end = (uint8_t *)file + size;
        check_output = pass == 0;
        first = c->retired;
        jobs = 0;
        t0 = g_get_monotonic_time();
        for (;;) {
            Event *e = next_event();
            uint64_t at = e->lo | (uint64_t)e->hi << 32;

            if (e->type > 1) {
                printf("event %u: type %u outside a job\n", events, e->type);
                return 1;
            }
            if (e->type == 0) {
                break;
            }
            g_assert_cmpuint(at, ==, c->retired);
            memcpy(c->s, e->data, e->b == 8 ? 8 : 4);
            acv_core_wake(c);
            jobs++;
            /* a doorbell during a job came between two instructions */
            for (;;) {
                Event *n = (Event *)rec;
                uint64_t stop = n->type <= 1 ?
                                n->lo | (uint64_t)n->hi << 32 : UINT64_MAX;

                if (c->state != ACV_WAVE_RUNNING || c->retired == stop) {
                    break;
                }
                acv_core_run(c, 1);
            }
        }
        best = MIN(best, (g_get_monotonic_time() - t0) / 1000.0);
        insns = c->retired - first;
        if (c->state == ACV_WAVE_STOPPED) {
            printf("stopped: %s\n", c->reason);
            return 1;
        }
        g_free(c->imem);
        g_free(c->lds);
        g_free(c);
    }
    printf("%u jobs, %" PRIu64 " instructions, %.2f ms per job, %.0f ns per "
           "instruction; %u bytes of output, %u dwords differ\n", jobs, insns,
           best / jobs, best * 1e6 / insns, checked, wrong);
    return wrong != 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) {
        return replay(argv[1]);
    }
    random_test();
    return 0;
}
