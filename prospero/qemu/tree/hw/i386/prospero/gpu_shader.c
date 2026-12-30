/*
 * Prospero software GPU backend: RDNA/GFX10 interpreter (wave32 and wave64),
 * compute dispatch with LDS and barriers, vertex / NGG primitive shader
 * execution, primitive assembly, rasteriser, depth test and blending.
 *
 * This is the reference execution path. Anything it cannot execute
 * faithfully is reported as an error rather than skipped, except where a
 * comment states the approximation.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "hw/i386/prospero.h"
#include <float.h>
#include <math.h>
#include "gpu_cp.h"
#include "gpu_backend.h"
#include "gpu_surface.h"
#include "gpu_tess.h"
#include "rdna_ir.h"

#define MAX_SHADER_DWORDS   PROSPERO_MAX_SHADER_DWORDS
#define MAX_SHADER_STEPS    (1u << 20)
#define MAX_CS_INVOCATIONS  (1u << 24)
#define MAX_CS_THREADS      1024u
#define MAX_DRAW_VERTS      (1u << 20)
#define MAX_RASTER_PIXELS   (1u << 25)
#define SHADER_CACHE_SIZE   32u
#define LDS_MAX_BYTES       65536u
#define WAVE_MAX            64u
#define N_SCALAR_REGS       128u

#define OPND_VCC_LO   106u
#define OPND_VCC_HI   107u
#define OPND_M0       124u
#define OPND_VGPR0    256u
#define OPND_NULL     125u
#define OPND_EXEC_LO  126u
#define OPND_EXEC_HI  127u

typedef struct ShaderProgram {
    bool valid;
    uint32_t gen;           /* g_program_gen when fetched */
    uint8_t vmid;
    uint64_t addr;
    uint32_t nwords;
    uint32_t ninsns;
    uint32_t nvgprs;
    RdnaInsn *insns;
    int32_t *index_of_pc;
    bool writes_memory;     /* any store/atomic outside LDS */
    bool uses_lds;
} ShaderProgram;

typedef struct Wave {
    uint32_t lanes;
    uint64_t all;
    uint64_t exec, vcc;
    uint32_t scc, m0;
    uint32_t sgpr[N_SCALAR_REGS];
    uint32_t next;          /* instruction index */
    bool done;
    uint32_t vgpr[256][WAVE_MAX];
} Wave;

typedef struct ShaderExports {
    uint32_t mrt[8][WAVE_MAX][4];
    uint64_t mrt_lanes[8];
    uint8_t mrt_en[8];
    bool mrt_compr[8];
    float pos[WAVE_MAX][4];
    uint64_t pos_lanes;
    uint32_t param[32][WAVE_MAX][4];
    uint32_t depth[WAVE_MAX];
    uint64_t depth_lanes;
    uint64_t done_lanes;
    bool done_seen;
} ShaderExports;

/* Private to one software draw. Never keep pointers into the shader cache. */
typedef struct PsSite {
    uint32_t pc, t[8], s[4];
    char *info;
    uint64_t issues, empty, active;
    bool is_export;
    uint64_t first, low, high, observations;
    uint64_t nonzero;
    uint32_t nz_mask;
} PsSite;

typedef struct PsProbe {
    PsSite sites[64];
    unsigned used;
    uint64_t dropped, waves, covered, killed, passed, writes;
    bool wave_error;
    char *prefix, *targets;
} PsProbe;

typedef struct ShaderCtx {
    ProsperoGpuCp *cp;
    uint8_t vmid;
    uint8_t *lds;
    uint32_t lds_size;
    /* Private memory of a dispatch's waves, allocated when one is used. */
    const Wave *waves;
    uint32_t nwaves;
    uint32_t **scratch;
    /* pixel shader interpolants: [attr][lane][chan] */
    const uint32_t (*interp)[WAVE_MAX][4];
    /* the three vertices of each pixel: [vertex * 32 + attr][lane][chan] */
    const uint32_t (*vert)[WAVE_MAX][4];
    uint32_t per_vertex;        /* attributes that pass the vertices through */
    ShaderExports *out;
    PsProbe *probe;             /* only set by flush_pixels */
    uint64_t jump;              /* LS: the HS program of the same wave */
    uint64_t *tf_base;          /* HS: gets the buffer its factors go to */
    char *err;
    size_t err_len;
} ShaderCtx;

/* One issue per visit, including empty EXEC for EXP. For image/FLAT only
 * report active issues. A changed image or sampler gets its own entry. */
static PsSite *ps_site(PsProbe *p, const RdnaInsn *in, uint64_t live,
                       const uint32_t *t, const uint32_t *s)
{
    PsSite *site;
    unsigned i;

    if (!live && in->kind != RDNA_K_EXP) {
        return NULL;
    }
    for (i = 0; i < p->used; i++) {
        site = &p->sites[i];
        if (site->pc == in->pc &&
            (!t || !memcmp(site->t, t, sizeof(site->t))) &&
            (!s || !memcmp(site->s, s, sizeof(site->s)))) {
            break;
        }
    }
    if (i == G_N_ELEMENTS(p->sites)) {
        p->dropped++;
        return NULL;
    }
    site = &p->sites[i];
    if (i == p->used) {
        p->used++;
        site->pc = in->pc;
        site->is_export = in->kind == RDNA_K_EXP;
        if (t) {
            memcpy(site->t, t, sizeof(site->t));
        }
        if (s) {
            memcpy(site->s, s, sizeof(site->s));
        }
    }
    site->issues++;
    site->empty += !live;
    site->active += ctpop64(live);
    return site;
}

/* Actual per-lane addresses or requested slices, before the access. */
static void ps_range(PsSite *site, uint64_t value)
{
    if (!site->observations++) {
        site->first = site->low = site->high = value;
    } else {
        site->low = MIN(site->low, value);
        site->high = MAX(site->high, value);
    }
}

static void ps_probe_finish(PsProbe *p)
{
    unsigned i;

    for (i = 0; i < p->used; i++) {
        PsSite *site = &p->sites[i];
        char detail[160];

        if (site->is_export) {
            snprintf(detail, sizeof(detail), "empty_exec=%" PRIu64
                     " nz_lanes=%" PRIu64 " nz_mask=0x%x",
                     site->empty, site->nonzero, site->nz_mask);
        } else {
            snprintf(detail, sizeof(detail), "observations=%" PRIu64
                     " first=0x%" PRIx64 " min=0x%" PRIx64 " max=0x%" PRIx64,
                     site->observations, site->first, site->low, site->high);
        }
        qemu_log("%s pc=+0x%x %s issues=%" PRIu64 " active=%" PRIu64
                 " %s\n", p->prefix, site->pc * 4u, site->info, site->issues,
                 site->active, detail);
        g_free(site->info);
    }
    if (p->waves) {
        qemu_log("%s %s waves=%" PRIu64 " covered=%" PRIu64 " killed=%" PRIu64
                 " passed=%" PRIu64 " color_writes=%" PRIu64
                 " dropped_issues=%" PRIu64 " wave_error=%u\n",
                 p->prefix, p->targets, p->waves, p->covered, p->killed,
                 p->passed, p->writes, p->dropped, p->wave_error);
    }
    g_free(p->targets);
    g_free(p->prefix);
    g_free(p);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(PsProbe, ps_probe_finish)

typedef enum WaveStop {
    WAVE_END,
    WAVE_BARRIER,
    WAVE_JUMP,                  /* to ShaderCtx.jump, another program */
    WAVE_ERROR,
} WaveStop;

static ShaderProgram g_programs[SHADER_CACHE_SIZE];
static uint32_t g_program_next;
/*
 * Invalidation generation. VM_INVALIDATE and CP_*_IC_OP_CNTL writes arrive
 * on vCPU threads while the CP thread runs waves of cached programs without
 * the BQL, so invalidation only bumps this counter; a stale entry is refetched
 * by the next lookup and its memory is reclaimed by the round-robin slot reuse
 * on the CP thread.
 */
static uint32_t g_program_gen;

static float as_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static uint32_t as_u32(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* ----------------------------------------------------------------- loading */

int prospero_gpu_load_shader(ProsperoGpuCp *cp, uint8_t vmid, uint64_t addr,
                             uint32_t *code, uint32_t max_dwords)
{
    uint32_t have = 0;

    if (!addr) {
        return -1;
    }
    while (have < max_dwords) {
        /* perf-max: chunks grow with the fetched size, so the extent scan
         * below (over the whole prefix) runs O(log n) times, not n/64. */
        uint32_t n = MIN(MAX(64u, have), max_dwords - have), i, got = 0;
        uint32_t end;
        bool complete = false;

        if (prospero_cp_mem_rw(cp, vmid, addr + (uint64_t)have * 4u,
                               &code[have], n * 4u, false)) {
            for (i = 0; i < n; i++) {
                code[have + i] = le32_to_cpu(code[have + i]);
            }
            got = n;
        } else {                        /* chunk crosses an unmapped page */
            while (got < n &&
                   prospero_cp_read_u32(cp, vmid,
                                        addr + (uint64_t)(have + got) * 4u,
                                        &code[have + got])) {
                got++;
            }
        }
        have += got;
        end = rdna_program_extent(code, have, &complete);
        if (complete) {
            return (int)end;
        }
        if (got < n) {
            break;
        }
    }
    return -1;
}

static void program_free(ShaderProgram *p)
{
    g_free(p->insns);
    g_free(p->index_of_pc);
    memset(p, 0, sizeof(*p));
}

void prospero_gpu_shader_invalidate(void)
{
    qatomic_inc(&g_program_gen);
}

static void note_vgpr(uint32_t *max, uint32_t reg, uint32_t count)
{
    *max = MAX(*max, MIN(256u, reg + count));
}

static uint32_t program_vgprs(const RdnaInsn *insns, uint32_t n)
{
    uint32_t i, k, max = 16;

    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        for (k = 0; k < 3u; k++) {
            if (in->src[k] >= 256u) {
                note_vgpr(&max, in->src[k] - 256u, 4);    /* v_mqsad: a quad */
            }
        }
        switch (in->kind) {
        case RDNA_K_VALU:
        case RDNA_K_VALUX:
        case RDNA_K_VOP3P:
        case RDNA_K_LANE:
            if (in->alu >= RDNA_LANE_MOVRELD) {
                return 256;             /* M0 may select any of them */
            }
            /* fall through */
        case RDNA_K_INTERP:
            note_vgpr(&max, in->dst, 4);
            break;
        case RDNA_K_VSWAP:
            if (in->alu) {
                return 256;             /* s_swaprel: M0 selects any */
            }
            note_vgpr(&max, in->dst, 1);
            break;
        case RDNA_K_BUFFER:
        case RDNA_K_FLAT:
        case RDNA_K_DS:
            note_vgpr(&max, in->vaddr, 2);
            note_vgpr(&max, in->vdata, 8);
            note_vgpr(&max, in->vdst, 4);
            note_vgpr(&max, in->data1, 2);
            break;
        case RDNA_K_IMAGE:
        case RDNA_K_BVH:
            note_vgpr(&max, in->vdata, 5);
            for (k = 0; k < in->naddr; k++) {
                note_vgpr(&max, in->addr_reg[k], 1);
            }
            break;
        case RDNA_K_EXP:
            for (k = 0; k < 4u; k++) {
                note_vgpr(&max, in->vsrc[k], 1);
            }
            break;
        default:
            break;
        }
    }
    return max;
}

/* True when the program can change memory other than its own LDS. */
static bool program_writes_memory(const RdnaInsn *insns, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];

        switch (in->kind) {
        case RDNA_K_BUFFER:
        case RDNA_K_IMAGE:
        case RDNA_K_FLAT:
            if (in->mem_op == RDNA_M_STORE || in->mem_op == RDNA_M_ATOMIC) {
                return true;
            }
            break;
        case RDNA_K_DS:
            if (in->gds) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

/* Optional: PROSPERO_SHADER_DUMP_DIR receives each fetched program once. */
static void dump_program(uint8_t vmid, uint64_t addr, const uint32_t *code,
                         int nwords)
{
    const char *dir = g_getenv("PROSPERO_SHADER_DUMP_DIR");
    g_autofree char *path = NULL;

    if (!dir || !*dir) {
        return;
    }
    path = g_strdup_printf("%s/vm%u-%012" PRIx64 ".bin", dir, vmid, addr);
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
        g_file_set_contents(path, (const char *)code, (gssize)nwords * 4, NULL);
    }
}

static const ShaderProgram *get_program(ProsperoGpuCp *cp, uint8_t vmid,
                                        uint64_t addr, char *err,
                                        size_t err_len)
{
    g_autofree uint32_t *code = NULL;
    ShaderProgram *p;
    int nwords, n;
    uint32_t i, gen = qatomic_read(&g_program_gen);

    for (i = 0; i < SHADER_CACHE_SIZE; i++) {
        if (g_programs[i].valid && g_programs[i].gen == gen &&
            g_programs[i].vmid == vmid &&
            g_programs[i].addr == addr) {
            return &g_programs[i];
        }
    }
    code = g_new0(uint32_t, MAX_SHADER_DWORDS);
    nwords = prospero_gpu_load_shader(cp, vmid, addr, code, MAX_SHADER_DWORDS);
    if (nwords <= 0) {
        snprintf(err, err_len, "shader fetch/decode fault @0x%" PRIx64, addr);
        return NULL;
    }
    dump_program(vmid, addr, code, nwords);
    p = &g_programs[g_program_next++ % SHADER_CACHE_SIZE];
    program_free(p);
    p->insns = g_new0(RdnaInsn, nwords);
    n = rdna_decode_program(code, (uint32_t)nwords, p->insns, (uint32_t)nwords,
                            err, err_len);
    if (n <= 0) {
        program_free(p);
        return NULL;
    }
    p->index_of_pc = g_new(int32_t, nwords);
    memset(p->index_of_pc, 0xff, sizeof(int32_t) * nwords);
    {
        unsigned bad = 0;

        for (i = 0; i < (uint32_t)n; i++) {
            const RdnaInsn *in = &p->insns[i];
            if (in->kind == RDNA_K_INVALID ||
                (in->dpp && in->kind != RDNA_K_VALU &&
                 in->kind != RDNA_K_VALUX && in->kind != RDNA_K_VCMP &&
                 in->kind != RDNA_K_VCMPX) ||
                (in->dpp && (in->src_wide & 1u))) {
                /* Report every rejected instruction of the program. */
                qemu_log_mask(LOG_UNIMP, "prospero-gpu: unsupported RDNA "
                              "insn 0x%08x 0x%08x (%s op 0x%x) @0x%" PRIx64
                              "+0x%x\n", in->w[0], in->w[1],
                              rdna_enc_name(in->enc), in->op, addr,
                              in->pc * 4u);
                if (!bad++) {
                    snprintf(err, err_len, "unsupported RDNA insn 0x%08x "
                             "(%s op 0x%x) @0x%" PRIx64 "+0x%x", in->w[0],
                             rdna_enc_name(in->enc), in->op, addr,
                             in->pc * 4u);
                }
                continue;
            }
            p->index_of_pc[in->pc] = (int32_t)i;
        }
        if (bad) {
            program_free(p);
            return NULL;
        }
    }
    p->nwords = (uint32_t)nwords;
    p->ninsns = (uint32_t)n;
    p->nvgprs = program_vgprs(p->insns, (uint32_t)n);
    p->writes_memory = program_writes_memory(p->insns, (uint32_t)n);
    p->uses_lds = false;
    for (i = 0; i < (uint32_t)n; i++) {
        p->uses_lds |= p->insns[i].kind == RDNA_K_DS;
    }
    p->vmid = vmid;
    p->addr = addr;
    p->valid = true;
    p->gen = gen;
    return p;
}

/* ----------------------------------------------------------------- operands */

static uint32_t rd_scalar(const Wave *w, uint32_t code, uint32_t lit)
{
    uint32_t v = 0;

    if (code < OPND_VCC_LO || (code > OPND_VCC_HI && code < OPND_M0)) {
        return w->sgpr[code];
    }
    switch (code) {
    case OPND_VCC_LO: return (uint32_t)w->vcc;
    case OPND_VCC_HI: return (uint32_t)(w->vcc >> 32);
    case OPND_M0: return w->m0;
    case OPND_EXEC_LO: return (uint32_t)w->exec;
    case OPND_EXEC_HI: return (uint32_t)(w->exec >> 32);
    case 251: return !(w->vcc & w->all);
    case 252: return !(w->exec & w->all);
    case 253: return w->scc;
    default:
        rdna_const_operand(code, lit, &v);
        return v;
    }
}

static uint64_t rd_scalar64(const Wave *w, uint32_t code, uint32_t lit)
{
    uint32_t v;

    if (code == OPND_VCC_LO) {
        return w->vcc;
    }
    if (code == OPND_EXEC_LO) {
        return w->exec;
    }
    if (code < OPND_M0) {
        return (uint64_t)w->sgpr[code] | ((uint64_t)w->sgpr[code + 1] << 32);
    }
    v = rd_scalar(w, code, lit);
    if (code >= 193u && code <= 208u) {         /* negative inline integer */
        return (uint64_t)(int64_t)(int32_t)v;
    }
    return v;
}

static void wr_scalar(Wave *w, uint32_t code, uint32_t val)
{
    if (code < OPND_VCC_LO || (code > OPND_VCC_HI && code < OPND_M0)) {
        w->sgpr[code] = val;
        return;
    }
    switch (code) {
    case OPND_VCC_LO: w->vcc = (w->vcc & ~0xffffffffULL) | val; break;
    case OPND_VCC_HI: w->vcc = (uint32_t)w->vcc | ((uint64_t)val << 32); break;
    case OPND_M0: w->m0 = val; break;
    case OPND_EXEC_LO: w->exec = (w->exec & ~0xffffffffULL) | val; break;
    case OPND_EXEC_HI:
        w->exec = (uint32_t)w->exec | ((uint64_t)val << 32);
        break;
    default: break;             /* NULL and read-only sources */
    }
}

static void wr_scalar64(Wave *w, uint32_t code, uint64_t val)
{
    if (code == OPND_NULL) {
        return;
    }
    wr_scalar(w, code, (uint32_t)val);
    wr_scalar(w, code + 1u, (uint32_t)(val >> 32));
}

/* Lane masks are one register in wave32 and a pair in wave64. */
static uint64_t rd_mask(const Wave *w, uint32_t code, uint32_t lit)
{
    return w->lanes == 64u ? rd_scalar64(w, code, lit)
                           : rd_scalar(w, code, lit);
}

static void wr_mask(Wave *w, uint32_t code, uint64_t val)
{
    if (w->lanes == 64u) {
        wr_scalar64(w, code, val);
    } else {
        wr_scalar(w, code, (uint32_t)val);
    }
}

static uint32_t rd_lane(const Wave *w, uint32_t code, uint32_t lit,
                        uint32_t lane)
{
    if (code >= 256u) {
        return w->vgpr[code - 256u][lane];
    }
    return rd_scalar(w, code, lit);
}

static uint64_t rd_lane64(const Wave *w, uint32_t code, uint32_t lit,
                          uint32_t lane)
{
    if (code >= 256u) {
        uint32_t r = code - 256u;
        return (uint64_t)w->vgpr[r][lane] |
               ((uint64_t)w->vgpr[(r + 1u) & 255u][lane] << 32);
    }
    return rd_scalar64(w, code, lit);
}

static uint32_t sdwa_select(uint32_t v, uint32_t sel, bool sext)
{
    if (sel <= 3u) {
        v = (v >> (sel * 8u)) & 0xffu;
        return sext ? (uint32_t)(int32_t)(int8_t)v : v;
    }
    if (sel <= 5u) {
        v = (v >> ((sel - 4u) * 16u)) & 0xffffu;
        return sext ? (uint32_t)(int32_t)(int16_t)v : v;
    }
    return v;
}

static uint32_t sdwa_merge(uint32_t old, uint32_t v, uint32_t sel,
                           uint32_t unused)
{
    unsigned width = (sel <= 3u) ? 8u : 16u;
    unsigned shift = (sel <= 3u) ? sel * 8u : (sel - 4u) * 16u;
    uint32_t field, mask;

    if (sel >= 6u) {
        return v;
    }
    mask = ((1u << width) - 1u) << shift;
    field = (v << shift) & mask;
    if (unused == 2u) {                         /* preserve */
        return (old & ~mask) | field;
    }
    if (unused == 1u && ((v >> (width - 1u)) & 1u) && shift + width < 32u) {
        field |= ~0u << (shift + width);        /* sign extend upwards */
    }
    return field;
}

/* ------------------------------------------------------------------- ALU */

static bool exec_salu(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    bool wide = in->dst_wide || (in->src_wide & 1u);
    uint64_t src[3] = { 0, 0, 0 }, val = 0;
    int flag = -1;
    uint32_t i;

    if (in->saveexec) {
        uint64_t old = in->dst_wide ? w->exec : (uint32_t)w->exec;
        uint64_t s = in->dst_wide ? rd_scalar64(w, in->src[0], in->lit)
                                  : rd_scalar(w, in->src[0], in->lit);
        if (!rdna_eval_alu(in->alu, in->dst_wide, s, old, 0, 0, &val, &flag)) {
            goto unsupported;
        }
        if (in->dst_wide) {
            wr_scalar64(w, in->dst, old);
            w->exec = val;
        } else {
            wr_scalar(w, in->dst, (uint32_t)old);
            w->exec = (w->exec & ~0xffffffffULL) | (uint32_t)val;
        }
        w->scc = (val & w->all) != 0;
        return true;
    }
    for (i = 0; i < in->nsrc && i < 3u; i++) {
        src[i] = (in->src_wide & (1u << i))
                 ? rd_scalar64(w, in->src[i], in->lit)
                 : rd_scalar(w, in->src[i], in->lit);
    }
    if (in->src2_is_dst) {
        src[2] = in->dst_wide ? rd_scalar64(w, in->dst, 0)
                              : rd_scalar(w, in->dst, 0);
    }
    if (!rdna_eval_alu(in->alu, wide, src[0], src[1], src[2], w->scc,
                       &val, &flag)) {
        goto unsupported;
    }
    if (in->dst_wide) {
        wr_scalar64(w, in->dst, val);
    } else {
        wr_scalar(w, in->dst, (uint32_t)val);
    }
    if (in->writes_scc) {
        w->scc = (flag >= 0) ? (uint32_t)flag : (val != 0);
    }
    return true;

unsupported:
    snprintf(c->err, c->err_len, "unimplemented scalar op %u @+0x%x",
             in->alu, in->pc * 4u);
    return false;
}

/*
 * s_movrel*: M0 indexes the scalar register file.  An index past the SGPRs
 * reads s0 and discards the write.
 */
static void exec_smovrel(Wave *w, const RdnaInsn *in)
{
    uint32_t src = in->src[0], dst = in->dst;
    uint32_t n = in->dst_wide ? 2u : 1u, i, val[2];

    if (in->alu == RDNA_SREL_SOURCE) {
        src += w->m0;
    } else if (in->alu == RDNA_SREL_DEST) {
        dst += w->m0;
    } else {
        src += w->m0 & 0x3ffu;
        dst += (w->m0 >> 16) & 0x3ffu;
    }
    for (i = 0; i < n; i++) {
        val[i] = w->sgpr[src + i < OPND_VCC_LO ? src + i : 0];
    }
    for (i = 0; i < n; i++) {
        if (dst + i < OPND_VCC_LO) {
            w->sgpr[dst + i] = val[i];
        }
    }
}

/* v_swap_b32 and v_swaprel_b32 exchange two VGPRs in the active lanes. */
static void exec_vswap(Wave *w, const RdnaInsn *in)
{
    uint32_t dst = in->dst, src = in->src[0] - OPND_VGPR0, lane;

    if (in->alu) {
        dst += (w->m0 >> 16) & 0x3ffu;
        src += w->m0 & 0x3ffu;
    }
    dst &= 255u;
    src &= 255u;
    for (lane = 0; lane < w->lanes; lane++) {
        if ((w->exec >> lane) & 1u) {
            uint32_t t = w->vgpr[dst][lane];

            w->vgpr[dst][lane] = w->vgpr[src][lane];
            w->vgpr[src][lane] = t;
        }
    }
}

/*
 * s_subvector_loop_begin and _end run a wave64 block once per half of EXEC;
 * sdst keeps the half that waits.  True when the branch is taken.
 */
static bool exec_subvector(Wave *w, const RdnaInsn *in)
{
    uint64_t lo = (uint32_t)w->exec, hi = w->exec >> 32;
    uint32_t saved;

    if (in->alu == 0) {                         /* begin */
        if (!w->exec) {
            return true;
        }
        wr_scalar(w, in->dst, lo ? (uint32_t)hi : 0);
        if (lo) {
            w->exec = lo;
        }
        return false;
    }
    saved = rd_scalar(w, in->dst, 0);
    if (hi) {                                   /* the second half is done */
        w->exec = (hi << 32) | saved;
        return false;
    }
    if (!saved) {
        return false;
    }
    wr_scalar(w, in->dst, (uint32_t)lo);
    w->exec = (uint64_t)saved << 32;
    return true;
}

/* A 64-bit float operand: inline constants are f64, a literal the high half. */
static uint64_t rd_f64(const Wave *w, uint32_t code, uint32_t lit,
                       uint32_t lane)
{
    static const uint64_t fconst[9] = {
        0x3fe0000000000000ULL, 0xbfe0000000000000ULL,
        0x3ff0000000000000ULL, 0xbff0000000000000ULL,
        0x4000000000000000ULL, 0xc000000000000000ULL,
        0x4010000000000000ULL, 0xc010000000000000ULL,
        0x3fc45f306dc9c882ULL,
    };

    if (code >= 240u && code <= 248u) {
        return fconst[code - 240u];
    }
    if (code == 255u) {
        return (uint64_t)lit << 32;
    }
    return rd_lane64(w, code, lit, lane);
}

/* v_permlane16 / v_permlanex16: gather inside a row of 16 lanes. */
static void exec_permlane(Wave *w, const RdnaInsn *in, bool other_row)
{
    uint32_t sel[2] = { rd_scalar(w, in->src[1], in->lit),
                        rd_scalar(w, in->src[2], in->lit) };
    uint32_t before[WAVE_MAX], lane;

    for (lane = 0; lane < w->lanes; lane++) {
        before[lane] = rd_lane(w, in->src[0], in->lit, lane);
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t from = (sel[(lane >> 3) & 1u] >> ((lane & 7u) * 4u)) & 15u;
        uint32_t val = 0;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        from |= (lane & ~15u) ^ (other_row ? 16u : 0u);
        /* OP_SEL: bit 0 fetches inactive lanes, bit 1 reads them as zero */
        if (from < w->lanes &&
            ((in->op_sel & 1u) || ((w->exec >> from) & 1u))) {
            val = before[from];
        } else if (!(in->op_sel & 2u)) {
            continue;
        }
        w->vgpr[in->dst][lane] = val;
    }
}

/* 16-bit, packed int16 and 64-bit float vector operations. */
static void exec_valux(Wave *w, const RdnaInsn *in, uint32_t xop)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    unsigned dst_half = (in->op_sel >> 3) & 1u;
    bool sad64 = xop == RDNA_X_QSAD_PK_U16_U8 ||
                 xop == RDNA_X_MQSAD_PK_U16_U8;
    uint32_t dpp_src[WAVE_MAX], lane, i;

    if (xop == RDNA_X_PERMLANE16 || xop == RDNA_X_PERMLANEX16) {
        exec_permlane(w, in, xop == RDNA_X_PERMLANEX16);
        return;
    }
    if (in->dpp) {
        for (lane = 0; lane < w->lanes; lane++) {
            dpp_src[lane] = rd_lane(w, in->src[0], in->lit, lane);
        }
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint64_t src[3] = { 0, 0, 0 }, val;
        unsigned sl = lane;
        bool zero = false;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        if (in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
            continue;
        }
        if (xop == RDNA_X_MQSAD_U32_U8) {
            uint64_t ref = rd_lane64(w, in->src[0], in->lit, lane);
            uint32_t b = rd_lane(w, in->src[1], in->lit, lane), c[4], r[4];

            for (i = 0; i < 4u; i++) {      /* the sources may be overwritten */
                c[i] = in->src[2] >= 256u
                       ? w->vgpr[(in->src[2] - 256u + i) & 255u][lane]
                       : rd_scalar(w, in->src[2] + (in->src[2] < OPND_M0 ? i : 0),
                                   in->lit);
                r[i] = (uint32_t)rdna_eval_x(xop, ref >> (i * 8u), b, c[i], 0,
                                             in->clamp);
            }
            for (i = 0; i < 4u; i++) {
                w->vgpr[(in->dst + i) & 255u][lane] = r[i];
            }
            continue;
        }
        if (in->enc == RDNA_ENC_VOP3P) {
            uint32_t raw[3];

            for (i = 0; i < 3u; i++) {
                raw[i] = rd_lane(w, in->src[i], in->lit, lane);
            }
            w->vgpr[in->dst][lane] = rdna_eval_packed(in, xop, raw);
            continue;
        }
        for (i = 0; i < info->nsrc; i++) {
            unsigned bits = info->src_bits[i];
            uint64_t sign = 1ULL << (bits - 1u);

            if (in->src2_is_dst && i == 2u) {
                src[i] = w->vgpr[in->dst][lane];
                if (bits == 16u) {
                    src[i] = (src[i] >> (16u * dst_half)) & 0xffffu;
                }
            } else if (bits == 64u) {
                src[i] = sad64 ? rd_lane64(w, in->src[i], in->lit, lane)
                               : rd_f64(w, in->src[i], in->lit, lane);
            } else {
                uint32_t raw = (i == 0 && in->dpp)
                               ? (zero ? 0 : dpp_src[sl])
                               : rd_lane(w, in->src[i], in->lit, lane);

                if (in->sdwa && i < 2u) {
                    raw = sdwa_select(raw, in->src_sel[i], in->sext[i]);
                }
                src[i] = bits == 16u
                         ? rdna_src16(in->src[i], raw, (in->op_sel >> i) & 1u)
                         : raw;
            }
            if ((info->fmods >> i) & 1u) {
                if (((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true)) {
                    src[i] &= ~sign;
                }
                if (((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false)) {
                    src[i] ^= sign;
                }
            }
        }
        val = rdna_eval_x(xop, src[0], src[1], src[2], in->omod, in->clamp);
        if (info->dst_bits == 64u) {
            w->vgpr[in->dst][lane] = (uint32_t)val;
            w->vgpr[(in->dst + 1u) & 255u][lane] = (uint32_t)(val >> 32);
        } else if (in->sdwa) {
            w->vgpr[in->dst][lane] =
                sdwa_merge(w->vgpr[in->dst][lane], (uint32_t)val,
                           in->dst_sel, in->dst_unused);
        } else if (info->dst_bits == 16u) {
            /* the other half of the register keeps its value */
            uint32_t *r = &w->vgpr[in->dst][lane];

            *r = (*r & ~(0xffffu << (16u * dst_half))) |
                 ((uint32_t)(val & 0xffffu) << (16u * dst_half));
        } else {
            w->vgpr[in->dst][lane] = (uint32_t)val;
        }
    }
    if (in->writes_carry) {
        wr_mask(w, in->sdst, 0);            /* v_div_scale: nothing rescaled */
    }
}

static bool exec_valu(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    bool fin = rdna_alu_float_in(in->alu);
    bool fout = rdna_alu_float_out(in->alu);
    bool wide = in->dst_wide || (in->src_wide & 1u);
    uint64_t cin_mask = in->reads_cin ? rd_mask(w, in->src[2], in->lit) : 0;
    uint64_t carry = 0;
    uint32_t lane, i;
    uint32_t dpp_src[WAVE_MAX];
    uint32_t xop = rdna_valu_xop(in);

    if (xop) {
        exec_valux(w, in, xop);     /* f16 conversions */
        return true;
    }
    if (in->dpp) {
        /* Every lane reads the source as it was: it may be the destination. */
        for (lane = 0; lane < w->lanes; lane++) {
            dpp_src[lane] = rd_lane(w, in->src[0], in->lit, lane);
        }
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint64_t src[3] = { 0, 0, 0 }, val = 0;
        int flag = -1;

        unsigned sl = lane;
        bool zero = false;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        if (in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
            continue;
        }
        /* DPP16 MOV reads inactive lanes only with FI. Otherwise
         * BOUND_CTRL chooses zero or no destination write. */
        if (in->dpp && in->alu == RDNA_A_MOV && !zero &&
            (in->w[0] & 511u) == 250u && !(in->w[1] & (1u << 18)) &&
            !(w->exec & (1ULL << sl))) {
            if (!(in->w[1] & (1u << 19))) {
                continue;
            }
            zero = true;
        }
        for (i = 0; i < in->nsrc && i < 3u; i++) {
            if (in->src_wide & (1u << i)) {
                src[i] = rd_lane64(w, in->src[i], in->lit, lane);
                continue;
            }
            src[i] = (i == 0 && in->dpp)
                     ? (zero ? 0 : dpp_src[sl])
                     : rd_lane(w, in->src[i], in->lit, lane);
            if (in->sdwa && i < 2u) {
                src[i] = sdwa_select((uint32_t)src[i], in->src_sel[i],
                                     in->sext[i]);
            }
            if (fin || in->alu == RDNA_A_CNDMASK || in->alu == RDNA_A_MOV) {
                src[i] = rdna_apply_fmod((uint32_t)src[i],
                                         ((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true),
                                         ((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false));
            }
        }
        if (in->src2_is_dst) {
            src[2] = w->vgpr[in->dst][lane];
        }
        if (!rdna_eval_alu(in->alu, wide, src[0], src[1], src[2],
                           (uint32_t)(cin_mask >> lane) & 1u, &val, &flag)) {
            snprintf(c->err, c->err_len, "unimplemented vector op %u @+0x%x",
                     in->alu, in->pc * 4u);
            return false;
        }
        if (fout) {
            val = rdna_apply_omod((uint32_t)val, in->omod, in->clamp);
        }
        if (in->sdwa) {
            val = sdwa_merge(w->vgpr[in->dst][lane], (uint32_t)val,
                             in->dst_sel, in->dst_unused);
        }
        w->vgpr[in->dst][lane] = (uint32_t)val;
        if (in->dst_wide) {
            w->vgpr[(in->dst + 1u) & 255u][lane] = (uint32_t)(val >> 32);
        }
        if (flag > 0) {
            carry |= 1ULL << lane;
        }
    }
    if (in->writes_carry) {
        wr_mask(w, in->sdst, carry);
    }
    return true;
}

/*
 * VOP3P floats.  Mix ops (0x20..0x22) take each source as f32, or as one half
 * of the register when its OP_SEL_HI bit is set; NEG_HI means abs there.
 * Packed ops (0x0e..0x12) work on two f16 lanes.
 */
static void exec_vop3p(Wave *w, const RdnaInsn *in)
{
    uint32_t lane, i;

    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t raw[3], r;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        for (i = 0; i < 3u; i++) {
            raw[i] = rd_lane(w, in->src[i], in->lit, lane);
        }
        if (in->alu < 0x20u) {
            w->vgpr[in->dst][lane] =
                rdna_eval_packed(in, rdna_vop3p_xop(in->alu), raw);
            continue;
        }
        for (i = 0; i < 3u; i++) {
            if ((in->op_sel_hi >> i) & 1u) {
                uint32_t h = rdna_src16(in->src[i], raw[i],
                                        (in->op_sel >> i) & 1u);
                raw[i] = as_u32(rdna_f16_to_f32((uint16_t)h));
            }
            raw[i] = rdna_apply_fmod(raw[i], (in->neg_hi >> i) & 1u,
                                     (in->neg >> i) & 1u);
        }
        r = rdna_eval_mix(raw, in->clamp);
        if (in->alu == 0x20u) {
            w->vgpr[in->dst][lane] = r;
        } else {
            uint32_t shift = in->alu == 0x22u ? 16u : 0u;
            uint32_t old = w->vgpr[in->dst][lane];

            w->vgpr[in->dst][lane] = (old & ~(0xffffu << shift)) |
                ((uint32_t)rdna_f32_to_f16(as_f32(r), false) << shift);
        }
    }
}

/* One operand of a 16 or 64-bit compare. */
static uint64_t vcmpx_src(const Wave *w, const RdnaInsn *in, unsigned i,
                          uint32_t lane, uint32_t src_lane, bool zero)
{
    bool f16 = in->cmp_type == RDNA_T_F16;
    bool is16 = f16 || in->cmp_type == RDNA_T_I16 ||
                in->cmp_type == RDNA_T_U16;
    bool mask = in->alu == RDNA_C_CLASS && i == 1u;
    bool wide = (in->src_wide >> i) & 1u;
    uint64_t v, sign;

    if (wide) {
        v = in->cmp_type == RDNA_T_F64
            ? rd_f64(w, in->src[i], in->lit, lane)
            : rd_lane64(w, in->src[i], in->lit, lane);
    } else {
        v = zero ? 0 : rd_lane(w, in->src[i], in->lit, src_lane);
        if (in->sdwa) {
            v = sdwa_select((uint32_t)v, in->src_sel[i], in->sext[i]);
        }
        if (is16 && !mask) {
            v = rdna_src16(in->src[i], (uint32_t)v, (in->op_sel >> i) & 1u);
        }
    }
    if (mask || (!f16 && in->cmp_type != RDNA_T_F64)) {
        return v;
    }
    sign = f16 ? 0x8000u : 1ULL << 63;
    if (((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true)) {
        v &= ~sign;
    }
    if (((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false)) {
        v ^= sign;
    }
    return v;
}

static void exec_vcmpx(Wave *w, const RdnaInsn *in)
{
    uint64_t result = 0;
    uint32_t lane;

    for (lane = 0; lane < w->lanes; lane++) {
        unsigned sl = lane;
        bool zero = false;
        uint64_t a, b;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        if (in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
            zero = true;
        }
        a = vcmpx_src(w, in, 0, lane, in->dpp ? sl : lane, zero && in->dpp);
        b = vcmpx_src(w, in, 1, lane, lane, false);
        if (rdna_eval_cmp(in->alu, in->cmp_type, a, b)) {
            result |= 1ULL << lane;
        }
    }
    if (in->cmpx) {
        w->exec = result;
    } else {
        wr_mask(w, in->sdst, result);
    }
}

static void exec_vcmp(Wave *w, const RdnaInsn *in)
{
    uint64_t result = 0;
    uint32_t lane, i;

    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t src[2];

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        for (i = 0; i < 2u; i++) {
            unsigned sl = lane;
            bool zero = false;

            if (i == 0 && in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
                zero = true;
            }
            src[i] = (i == 0 && in->dpp)
                     ? (zero ? 0 : rd_lane(w, in->src[0], in->lit, sl))
                     : rd_lane(w, in->src[i], in->lit, lane);
            if (in->sdwa) {
                src[i] = sdwa_select(src[i], in->src_sel[i], in->sext[i]);
            }
            if (in->cmp_type == RDNA_T_F32 &&
                !(in->alu == RDNA_C_CLASS && i == 1u)) {
                src[i] = rdna_apply_fmod(src[i],
                                         ((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true),
                                         ((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false));
            }
        }
        if (rdna_eval_cmp(in->alu, in->cmp_type, src[0], src[1])) {
            result |= 1ULL << lane;
        }
    }
    if (in->cmpx) {
        w->exec = result;
    } else {
        wr_mask(w, in->sdst, result);
    }
}

/* v_movrel*_b32: VGPR[dst + M0] = VGPR[src + M0], M0 on either side or both */
static void exec_movrel(Wave *w, const RdnaInsn *in)
{
    uint32_t dst = in->dst, src = in->src[0], lane;

    if (in->alu == RDNA_LANE_MOVRELSD_2) {
        dst += (w->m0 >> 16) & 0x3ffu;
        src += w->m0 & 0x3ffu;
    } else {
        dst += in->alu != RDNA_LANE_MOVRELS ? w->m0 : 0;
        src += in->alu != RDNA_LANE_MOVRELD ? w->m0 : 0;
    }
    if (in->alu != RDNA_LANE_MOVRELD) {
        src = OPND_VGPR0 + (src & 255u);
    }
    for (lane = 0; lane < w->lanes; lane++) {
        if ((w->exec >> lane) & 1u) {
            w->vgpr[dst & 255u][lane] = rd_lane(w, src, in->lit, lane);
        }
    }
}

static void exec_lane(Wave *w, const RdnaInsn *in)
{
    uint32_t lane;

    if (in->alu >= RDNA_LANE_MOVRELD) {
        exec_movrel(w, in);
        return;
    }

    switch (in->alu) {
    case RDNA_LANE_READFIRST:
        lane = (w->exec & w->all) ? (uint32_t)ctz64(w->exec & w->all) : 0;
        wr_scalar(w, in->dst, rd_lane(w, in->src[0], in->lit, lane));
        return;
    case RDNA_LANE_READ:
        lane = rd_scalar(w, in->src[1], in->lit) & (w->lanes - 1u);
        wr_scalar(w, in->dst, rd_lane(w, in->src[0], in->lit, lane));
        return;
    case RDNA_LANE_WRITE:
        lane = rd_scalar(w, in->src[1], in->lit) & (w->lanes - 1u);
        w->vgpr[in->dst][lane] = rd_scalar(w, in->src[0], in->lit);
        return;
    default:
        break;
    }
    for (lane = 0; lane < w->lanes; lane++) {   /* mbcnt_lo / mbcnt_hi */
        uint32_t m, below;
        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        m = rd_lane(w, in->src[0], in->lit, lane);
        if (in->alu == RDNA_LANE_MBCNT_LO) {
            below = lane >= 32u ? 32u : lane;
        } else {
            below = lane > 32u ? lane - 32u : 0u;
        }
        if (below < 32u) {
            m &= (1u << below) - 1u;
        }
        w->vgpr[in->dst][lane] = ctpop32(m) +
                                 rd_lane(w, in->src[1], in->lit, lane);
    }
}

/* ----------------------------------------------------------------- memory */

static bool mem_fault(ShaderCtx *c, const RdnaInsn *in, uint64_t addr)
{
    snprintf(c->err, c->err_len, "shader memory fault @0x%" PRIx64 " (+0x%x)",
             addr, in->pc * 4u);
    return false;
}

/*
 * PROSPERO_SW_TABLES=DIR: which texture descriptors each software draw takes
 * from tables at offsets of its own making, in DIR/draws.txt, and the tables.
 */
static struct {
    QemuMutex lock;
    GHashTable *used;                   /* guest address of each T# */
    uint64_t base;
    uint32_t size, stride, tables;
    char *dir;
} sw_tables;

static void sw_tables_add(uint64_t base, uint32_t stride, uint32_t size,
                          uint64_t addr)
{
    qemu_mutex_lock(&sw_tables.lock);
    if (sw_tables.base != base) {
        sw_tables.tables++;
    }
    sw_tables.base = base;
    sw_tables.stride = stride;
    sw_tables.size = size;
    g_hash_table_add(sw_tables.used, (gpointer)(uintptr_t)addr);
    qemu_mutex_unlock(&sw_tables.lock);
}

static bool sw_tables_on(void)
{
    static gsize once;

    if (g_once_init_enter(&once)) {
        sw_tables.dir = g_strdup(g_getenv("PROSPERO_SW_TABLES"));
        qemu_mutex_init(&sw_tables.lock);
        sw_tables.used = g_hash_table_new(NULL, NULL);
        g_once_init_leave(&once, 1);
    }
    return sw_tables.dir != NULL;
}

void prospero_sw_tables_done(ProsperoGpuCp *cp, uint8_t vmid, uint64_t ps,
                             int64_t ns)
{
    static GHashTable *dumped;
    GHashTableIter it;
    gpointer key;
    char *path;
    FILE *f;

    if (!sw_tables_on() || !g_hash_table_size(sw_tables.used)) {
        return;
    }
    path = g_strdup_printf("%s/draws.txt", sw_tables.dir);
    f = fopen(path, "a");
    g_free(path);
    if (f) {
        fprintf(f, "ps=0x%" PRIx64 " vmid=%u ms=%.1f tables=%u base=0x%" PRIx64
                " stride=%u size=%u used=%u:", ps, vmid, ns / 1e6,
                sw_tables.tables, sw_tables.base, sw_tables.stride,
                sw_tables.size, g_hash_table_size(sw_tables.used));
        g_hash_table_iter_init(&it, sw_tables.used);
        while (g_hash_table_iter_next(&it, &key, NULL)) {
            fprintf(f, " %" PRIx64,
                    (uint64_t)(uintptr_t)key - sw_tables.base);
        }
        fputc('\n', f);
        fclose(f);
    }
    dumped = dumped ? dumped : g_hash_table_new(NULL, NULL);
    key = (gpointer)(uintptr_t)(sw_tables.base ^ sw_tables.size);
    if (sw_tables.size && sw_tables.size <= 16u << 20 &&
        g_hash_table_size(dumped) < 64 && g_hash_table_add(dumped, key)) {
        g_autofree uint8_t *raw = g_malloc0(sw_tables.size);

        path = g_strdup_printf("%s/table-%" PRIx64 "-%u.bin", sw_tables.dir,
                               sw_tables.base, sw_tables.size);
        for (uint32_t i = 0; i < sw_tables.size; i += 4096u) {
            prospero_cp_mem_rw(cp, vmid, sw_tables.base + i, raw + i,
                               MIN(4096u, sw_tables.size - i), false);
        }
        g_file_set_contents(path, (char *)raw, sw_tables.size, NULL);
        g_free(path);
    }
    g_hash_table_remove_all(sw_tables.used);
    sw_tables.base = 0;
    sw_tables.tables = 0;
}

static bool exec_smem(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    uint64_t base, addr;
    uint32_t size = 0, i;
    int64_t off;

    if (in->mem_op == RDNA_M_TIME) {
        uint64_t ts = (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10u;
        wr_scalar64(w, in->dst, ts);
        return true;
    }
    off = (int64_t)in->offset + rd_scalar(w, in->soffset, 0);
    base = rd_scalar64(w, in->sbase, 0) & 0xffffffffffffULL;
    if (in->buffer_rsrc) {
        uint32_t stride = (w->sgpr[(in->sbase + 1u) & 127u] >> 16) & 0x3fffu;
        uint32_t records = w->sgpr[(in->sbase + 2u) & 127u];
        size = stride ? stride * records : records;
    }
    addr = (base + off) & ~3ULL;
    if (in->count == 8 && in->soffset < 107u && sw_tables_on()) {
        sw_tables_add(base, in->buffer_rsrc ?
                      (w->sgpr[(in->sbase + 1u) & 127u] >> 16) & 0x3fffu : 0,
                      size, addr);
    }
    for (i = 0; i < in->count; i++) {
        uint32_t v = 0;
        bool in_range = !in->buffer_rsrc ||
                        (off >= 0 && (uint64_t)off + i * 4u + 4u <= size);
        if (in_range &&
            !prospero_cp_read_u32(c->cp, c->vmid, addr + i * 4u, &v)) {
            return mem_fault(c, in, addr + i * 4u);
        }
        wr_scalar(w, in->dst + i, v);
    }
    return true;
}

typedef struct BufferDesc {
    uint64_t base;
    uint32_t stride, records, format;
    uint8_t dst_sel[4];
    bool add_tid, swizzled;
} BufferDesc;

static void parse_buffer(const Wave *w, uint32_t srsrc, BufferDesc *d)
{
    uint32_t v[4], i;

    for (i = 0; i < 4u; i++) {
        v[i] = w->sgpr[(srsrc + i) & 127u];
    }
    d->base = (uint64_t)v[0] | ((uint64_t)(v[1] & 0xffffu) << 32);
    d->stride = (v[1] >> 16) & 0x3fffu;
    d->swizzled = (v[1] >> 31) & 1u;
    d->records = v[2];
    for (i = 0; i < 4u; i++) {
        d->dst_sel[i] = (v[3] >> (i * 3u)) & 7u;
    }
    d->format = (v[3] >> 12) & 0x7fu;
    d->add_tid = (v[3] >> 23) & 1u;
}

/* Read-modify-write of one 32 or 64 bit memory location. */
static bool mem_atomic(ShaderCtx *c, uint64_t addr, uint32_t alu, bool wide,
                       uint64_t src, uint64_t cmp, uint64_t *old)
{
    uint64_t cur = 0, next = 0;
    uint8_t raw[8] = { 0 };
    unsigned len = wide ? 8u : 4u;
    int flag;

    if (!prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, len, false)) {
        return false;
    }
    cur = wide ? ldq_le_p(raw) : ldl_le_p(raw);
    if (!rdna_eval_alu(alu, wide, cur, src, cmp, 0, &next, &flag)) {
        return false;
    }
    stq_le_p(raw, next);
    *old = cur;
    return prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, len, true);
}

/*
 * A load through a pointer that leads nowhere returns zero, as on the GPU, and
 * the program goes on. The first frame of a menu of RE3 has no ray hits yet and
 * takes the signature at the start of its BVH ("PSR_BVHLR") for a pointer.
 */
static bool lost_load(ShaderCtx *c, const RdnaInsn *in, uint64_t addr)
{
    static unsigned logged;

    if (in->enc != RDNA_ENC_FLAT) {
        return mem_fault(c, in, addr);
    }
    if (logged < 32u) {
        logged++;
        qemu_log("prospero-shader: vmid=%u load at +0x%x from 0x%" PRIx64
                 ", where nothing is: 0\n", c->vmid, in->pc * 4u, addr);
    }
    return true;
}

/* Untyped load/store/atomic of one lane at `addr` (MUBUF and FLAT). */
static bool lane_access(ShaderCtx *c, Wave *w, const RdnaInsn *in,
                        uint32_t lane, uint64_t addr, uint32_t vdst)
{
    uint8_t raw[16];
    uint32_t i, len = in->count * in->elem_bytes;

    if (in->mem_op == RDNA_M_ATOMIC) {
        bool wide = in->count == 2u;
        uint64_t src = rd_lane(w, 256u + in->vdata, 0, lane);
        uint64_t cmp = 0, old = 0;
        if (wide) {
            src = rd_lane64(w, 256u + in->vdata, 0, lane);
        }
        if (in->alu == RDNA_A_CMPSWAP ||        /* data = {new, compare} */
            in->alu == RDNA_A_FCMPSWAP) {
            uint32_t r = (in->vdata + in->count) & 255u;
            cmp = wide ? rd_lane64(w, 256u + r, 0, lane) : w->vgpr[r][lane];
        }
        if (!mem_atomic(c, addr, in->alu, wide, src, cmp, &old)) {
            return mem_fault(c, in, addr);
        }
        if (in->glc) {
            w->vgpr[vdst][lane] = (uint32_t)old;
            if (wide) {
                w->vgpr[(vdst + 1u) & 255u][lane] = (uint32_t)(old >> 32);
            }
        }
        return true;
    }
    if (in->mem_op == RDNA_M_STORE) {
        for (i = 0; i < in->count; i++) {
            stl_le_p(raw + i * in->elem_bytes,
                     w->vgpr[(in->vdata + i) & 255u][lane] >>
                     (in->d16_hi ? 16 : 0));
        }
        return prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, len, true) ||
               mem_fault(c, in, addr);
    }
    memset(raw, 0, sizeof(raw));
    if (!prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, len, false)) {
        if (!lost_load(c, in, addr)) {
            return false;
        }
        memset(raw, 0, sizeof(raw));
    }
    if (in->d16) {                              /* one half of the register */
        unsigned shift = in->d16_hi ? 16u : 0u;
        uint32_t v = in->elem_bytes == 2u ? lduw_le_p(raw)
                     : in->sign_ext ? (uint16_t)(int8_t)raw[0] : raw[0];
        uint32_t *r = &w->vgpr[vdst][lane];

        *r = (*r & ~(0xffffu << shift)) | (v << shift);
    } else if (in->elem_bytes == 4u) {
        for (i = 0; i < in->count; i++) {
            w->vgpr[(vdst + i) & 255u][lane] = ldl_le_p(raw + i * 4u);
        }
    } else if (in->elem_bytes == 2u) {
        w->vgpr[vdst][lane] = in->sign_ext
            ? (uint32_t)(int32_t)(int16_t)lduw_le_p(raw) : lduw_le_p(raw);
    } else {
        w->vgpr[vdst][lane] = in->sign_ext
            ? (uint32_t)(int32_t)(int8_t)raw[0] : raw[0];
    }
    return true;
}

static bool format_is_int(const RdnaFormat *fmt)
{
    return fmt->num == RDNA_NUM_UINT || fmt->num == RDNA_NUM_SINT;
}

/*
 * D16 data is packed two components to a VGPR, low half first.  A load writes
 * only the halves of the components it has.  Float, normalised and scaled
 * formats convert to and from f16; integer formats keep their low 16 bits.
 */
static void d16_load(Wave *w, uint32_t reg, uint32_t lane, uint32_t comp,
                     const RdnaFormat *fmt, uint32_t val)
{
    uint32_t half = format_is_int(fmt)
                    ? val & 0xffffu : rdna_f32_to_f16(as_f32(val), false);
    uint32_t *r = &w->vgpr[(reg + comp / 2u) & 255u][lane];

    *r = (comp & 1u) ? (*r & 0xffffu) | (half << 16)
                     : (*r & 0xffff0000u) | half;
}

static uint32_t d16_store(const Wave *w, uint32_t reg, uint32_t lane,
                          uint32_t comp, const RdnaFormat *fmt)
{
    uint32_t half = w->vgpr[(reg + comp / 2u) & 255u][lane] >>
                    (comp & 1u ? 16 : 0) & 0xffffu;

    if (fmt->num == RDNA_NUM_SINT) {
        return (uint32_t)(int32_t)(int16_t)half;
    }
    return format_is_int(fmt) ? half : as_u32(rdna_f16_to_f32((uint16_t)half));
}

#define HS_TF_SGPR 4u           /* offset of the wave's tessellation factors */

static bool exec_buffer(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    BufferDesc d;
    RdnaFormat fmt = { 0 };
    uint32_t soffset = rd_scalar(w, in->soffset, 0);
    uint32_t lane, i, bytes;

    parse_buffer(w, in->srsrc, &d);
    if (d.swizzled) {
        snprintf(c->err, c->err_len, "swizzled buffer unsupported @+0x%x",
                 in->pc * 4u);
        return false;
    }
    if (in->formatted) {
        uint32_t number = (in->enc == RDNA_ENC_MTBUF) ? in->format : d.format;
        if (number && !rdna_format_from_unified(number, &fmt)) {
            snprintf(c->err, c->err_len, "buffer format %u unsupported", number);
            return false;
        }
        for (i = 0; in->enc == RDNA_ENC_MTBUF && i < 4u; i++) {
            /* With the format the instruction takes over the order, too. */
            d.dst_sel[i] = (uint8_t)(4u + i);
        }
        bytes = fmt.bytes;
    } else {
        bytes = (uint32_t)in->count * in->elem_bytes;
    }
    if (c->tf_base && in->mem_op == RDNA_M_STORE && in->soffset == HS_TF_SGPR &&
        (w->exec & w->all)) {
        *c->tf_base = d.base + soffset;
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t index, offset;
        uint64_t rel, addr;
        bool oob;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        index = (in->idxen ? w->vgpr[in->vaddr][lane] : 0) +
                (d.add_tid ? lane : 0);
        offset = (uint32_t)in->offset +
                 (in->offen ? w->vgpr[(in->vaddr + in->idxen) & 255u][lane] : 0);
        rel = (uint64_t)index * d.stride + offset;
        addr = d.base + soffset + rel;
        oob = !d.records || !d.base || (in->formatted && !bytes) ||
              (d.stride ? index >= d.records : rel + bytes > d.records);
        if (oob) {
            /* Out-of-range reads return zero and writes are discarded. */
            if (in->mem_op == RDNA_M_LOAD ||
                (in->mem_op == RDNA_M_ATOMIC && in->glc)) {
                for (i = 0; i < in->count; i++) {
                    if (in->d16 && !in->formatted) {
                        w->vgpr[in->vdata][lane] &=
                            in->d16_hi ? 0xffffu : 0xffff0000u;
                    } else if (in->d16) {
                        d16_load(w, in->vdata, lane, i, &fmt, 0);
                    } else {
                        w->vgpr[(in->vdata + i) & 255u][lane] = 0;
                    }
                }
            }
            continue;
        }
        if (!in->formatted) {
            if (!lane_access(c, w, in, lane, addr, in->vdata)) {
                return false;
            }
        } else if (in->mem_op == RDNA_M_LOAD) {
            uint8_t raw[16];
            uint32_t val[4], one;
            if (!prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, bytes, false)) {
                return mem_fault(c, in, addr);
            }
            rdna_format_unpack(&fmt, raw, val);
            one = format_is_int(&fmt) ? 1u : 0x3f800000u;
            for (i = 0; i < in->count; i++) {
                uint32_t sel = d.dst_sel[i];
                uint32_t x = sel >= 4u ? val[sel - 4u] : (sel == 1u ? one : 0);
                if (in->d16) {
                    d16_load(w, in->vdata, lane, i, &fmt, x);
                } else {
                    w->vgpr[(in->vdata + i) & 255u][lane] = x;
                }
            }
        } else {
            uint8_t raw[16];
            uint32_t val[4] = { 0 };
            for (i = 0; i < in->count; i++) {
                if (d.dst_sel[i] >= 4u) {
                    val[d.dst_sel[i] - 4u] =
                        in->d16 ? d16_store(w, in->vdata, lane, i, &fmt)
                                : w->vgpr[(in->vdata + i) & 255u][lane];
                }
            }
            rdna_format_pack(&fmt, val, raw);
            if (!prospero_cp_mem_rw(c->cp, c->vmid, addr, raw, bytes, true)) {
                return mem_fault(c, in, addr);
            }
        }
    }
    return true;
}

static uint32_t lds_load(const ShaderCtx *c, uint64_t addr, unsigned len,
                         bool sext)
{
    uint8_t raw[4] = { 0 };

    if (addr + len <= c->lds_size) {
        memcpy(raw, c->lds + addr, len);
    }
    if (len == 4u) {
        return ldl_le_p(raw);
    }
    if (len == 2u) {
        return sext ? (uint32_t)(int32_t)(int16_t)lduw_le_p(raw)
                    : lduw_le_p(raw);
    }
    return sext ? (uint32_t)(int32_t)(int8_t)raw[0] : raw[0];
}

static void lds_store(ShaderCtx *c, uint64_t addr, unsigned len, uint32_t val)
{
    uint8_t raw[4];

    stl_le_p(raw, val);
    if (addr + len <= c->lds_size) {
        memcpy(c->lds + addr, raw, len);
    }
}

static bool exec_ds(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    uint32_t lane, i, k;

    if (in->gds || !c->lds) {
        snprintf(c->err, c->err_len, "%s access unsupported @+0x%x",
                 in->gds ? "GDS" : "LDS", in->pc * 4u);
        return false;
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t base, off[2], nacc;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        base = in->add_tid ? (rd_scalar(w, 124u, 0) & 0xffffu) + lane * 4u
                           : w->vgpr[in->vaddr][lane];
        if (in->ds_two) {
            uint32_t scale = (in->ds_st64 ? 64u : 1u) * 4u;
            off[0] = (uint32_t)in->offset * scale;
            off[1] = in->offset1 * scale;
            nacc = 2;
        } else {
            off[0] = (uint32_t)in->offset | (in->offset1 << 8);
            off[1] = 0;
            nacc = 1;
        }
        if (in->mem_op == RDNA_M_ATOMIC) {
            uint64_t addr = (uint64_t)base + off[0], next = 0;
            uint32_t old = lds_load(c, addr, 4, false);
            uint32_t src = w->vgpr[in->vdata][lane], cmp = 0;
            int flag;
            if (in->alu == RDNA_A_CMPSWAP) {    /* data0 = compare */
                cmp = src;
                src = w->vgpr[in->data1][lane];
            }
            if (!rdna_eval_alu(in->alu, false, old, src, cmp, 0, &next,
                               &flag)) {
                return false;
            }
            lds_store(c, addr, 4, (uint32_t)next);
            if (in->glc) {
                w->vgpr[in->vdst][lane] = old;
            }
            continue;
        }
        for (k = 0; k < nacc; k++) {
            for (i = 0; i < in->count; i++) {
                uint64_t addr = (uint64_t)base + off[k] + i * 4u;
                uint32_t reg_off = in->ds_two ? k * in->count + i : i;
                if (in->mem_op == RDNA_M_LOAD) {
                    w->vgpr[(in->vdst + reg_off) & 255u][lane] =
                        lds_load(c, addr, in->elem_bytes, in->sign_ext);
                } else {
                    uint32_t r = (k ? in->data1 : in->vdata) + i;
                    lds_store(c, addr, in->elem_bytes, w->vgpr[r & 255u][lane]);
                }
            }
        }
    }
    return true;
}

/*
 * High address dwords of the windows a FLAT access has into the group's LDS
 * and the lane's private memory.  The bases come from SH_MEM_BASES, which is
 * not modelled; programs have these two as literals (RE3's ray traversal
 * keeps the top of its stack in LDS and the rest in private memory).
 */
#define FLAT_LDS_HI      0x80000000u
#define FLAT_SCRATCH_HI  0x70000000u
#define SCRATCH_DWORDS   1024u          /* of one lane */

static bool flat_window(ShaderCtx *c, Wave *w, const RdnaInsn *in,
                        uint32_t lane, uint64_t addr, uint32_t vdst)
{
    bool lds = addr >> 32 == FLAT_LDS_HI;
    uint32_t at = (uint32_t)addr, i, *mem = NULL;

    if (in->mem_op == RDNA_M_ATOMIC || in->elem_bytes != 4u || (at & 3u) ||
        (!lds && (!c->scratch || at / 4u + in->count > SCRATCH_DWORDS))) {
        snprintf(c->err, c->err_len, "unsupported %s access 0x%x through FLAT "
                 "@+0x%x", lds ? "LDS" : "scratch", at, in->pc * 4u);
        return false;
    }
    if (!lds) {
        if (!*c->scratch) {
            *c->scratch = g_new0(uint32_t, (size_t)c->nwaves * WAVE_MAX *
                                           SCRATCH_DWORDS);
        }
        mem = *c->scratch + ((size_t)(w - c->waves) * WAVE_MAX + lane) *
                            SCRATCH_DWORDS + at / 4u;
    }
    for (i = 0; i < in->count; i++) {
        uint32_t *reg = &w->vgpr[(vdst + i) & 255u][lane];

        if (in->mem_op == RDNA_M_STORE) {
            if (lds) {
                lds_store(c, (uint64_t)at + i * 4u, 4, *reg);
            } else {
                mem[i] = *reg;
            }
        } else {
            *reg = lds ? lds_load(c, (uint64_t)at + i * 4u, 4, false) : mem[i];
        }
    }
    return true;
}

static bool exec_flat(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    bool has_saddr = in->seg == 2u && in->saddr != 0x7fu &&
                     in->saddr != OPND_NULL;
    uint32_t vdst = (in->mem_op == RDNA_M_STORE) ? in->vdata : in->vdst;
    uint32_t lane;
    PsSite *site = NULL;

    if (in->seg == 1u && (in->add_tid || (in->saddr != 0x7fu &&
                                          in->saddr != OPND_NULL))) {
        snprintf(c->err, c->err_len, "scratch memory unsupported @+0x%x",
                 in->pc * 4u);
        return false;
    }
    if (unlikely(c->probe)) {
        site = ps_site(c->probe, in, w->exec & w->all, NULL, NULL);
        if (site && !site->info) {
            site->info = g_strdup_printf(
                "FLAT seg=%u op=0x%x %s bytes=%u saddr=%u vaddr=%u "
                "offset=%d add_tid=%u range=addr",
                in->seg, in->op, in->mem_op == RDNA_M_LOAD ? "load" :
                in->mem_op == RDNA_M_STORE ? "store" : "atomic",
                in->count * in->elem_bytes, in->saddr, in->vaddr,
                in->offset, in->add_tid);
        }
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint64_t addr;
        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        if (in->add_tid) {                      /* no address VGPR */
            addr = (has_saddr ? rd_scalar64(w, in->saddr, 0) : 0) + lane * 4u;
        } else if (has_saddr) {
            addr = rd_scalar64(w, in->saddr, 0) + w->vgpr[in->vaddr][lane];
        } else {
            addr = rd_lane64(w, 256u + in->vaddr, 0, lane);
        }
        addr += (int64_t)in->offset;
        if (in->seg == 1u) {            /* an offset into private memory */
            addr = (uint64_t)FLAT_SCRATCH_HI << 32 | (uint32_t)addr;
        }
        if (unlikely(site)) {
            ps_range(site, addr);
        }
        if (in->seg == 1u ||
            (!in->seg && (addr >> 32 == FLAT_LDS_HI ||
                          addr >> 32 == FLAT_SCRATCH_HI))) {
            if (!flat_window(c, w, in, lane, addr, vdst)) {
                return false;
            }
            continue;
        }
        if (!lane_access(c, w, in, lane, addr, vdst)) {
            return false;
        }
    }
    return true;
}

static bool depth_compare(uint32_t func, float ref, float stored)
{
    switch (func & 7u) {
    case 0: return false;
    case 1: return ref < stored;
    case 2: return ref == stored;
    case 3: return ref <= stored;
    case 4: return ref > stored;
    case 5: return ref != stored;
    case 6: return ref >= stored;
    default: return true;
    }
}

/*
 * image_sample, gather4, get_lod, get_resinfo, load, store and atomics.
 *
 * Filtering works as the host Vulkan path does (rdna_spirv.c lowers to the
 * same steps): the LOD is the computed or given one plus the sampler's and the
 * shader's bias, clamped by MIN_LOD/MAX_LOD; it picks the filter and the mip
 * levels; a depth compare applies to each texel before filtering.  Not
 * modelled: anisotropy, Z_FILTER (z follows the XY filter) and filtering
 * across cube faces.
 */
typedef struct TexSampler {
    uint32_t clamp[3];
    uint32_t func, border, mip;         /* mip: 0 none, 1 point, 2 linear */
    bool unnorm, linear_mag, linear_min;
    float bias, min_lod, max_lod;
} TexSampler;

typedef struct TexRequest {
    uint32_t axes;                      /* texel coordinates: 1, 2 or 3 */
    float co[3];                        /* normalised, or texels if unnorm */
    int32_t off[3];                     /* in texels of the sampled level */
    uint32_t slice;                     /* array layer or cube face */
    bool compare, unnorm;
    float zref;
} TexRequest;

static void tex_sampler(const uint32_t s[4], TexSampler *out)
{
    uint32_t i;

    for (i = 0; i < 3u; i++) {
        out->clamp[i] = (s[0] >> (i * 3u)) & 7u;
    }
    out->func = (s[0] >> 12) & 7u;
    out->unnorm = (s[0] >> 15) & 1u;
    out->min_lod = (s[1] & 0xfffu) / 256.0f;
    out->max_lod = ((s[1] >> 12) & 0xfffu) / 256.0f;
    out->bias = ((int32_t)(s[2] << 18) >> 18) / 256.0f;
    out->linear_mag = (s[2] >> 20) & 1u;
    out->linear_min = (s[2] >> 22) & 1u;
    out->mip = (s[2] >> 26) & 3u;
    out->border = s[3] >> 30;
}

/* The mip levels of the view a T# describes, as the host backend creates it. */
static void tex_view(const ProsperoImage *img, uint32_t *first,
                     uint32_t *levels)
{
    uint32_t top = img->levels ? img->levels - 1u : 0;
    uint32_t last = MIN(img->last_level, top), n;

    *first = MIN(img->base_level, top);
    n = last >= *first ? last - *first + 1u : 1u;
    *levels = MIN(n, 32u - clz32(MAX(MAX(1u, img->width >> *first),
                                     MAX(1u, img->height >> *first))));
}

/* Array slices (cube faces) a T# makes visible from BASE_ARRAY on. */
static uint32_t tex_layers(const ProsperoImage *img)
{
    if (img->type < 11u || img->type == 14u) {
        return 1;                       /* 1D, 2D, 3D, 2D MSAA */
    }
    return img->depth > img->base_array ? img->depth - img->base_array : 1u;
}

/* Returns the texel index, or -1 for a border texel. */
static int32_t tex_wrap(int32_t c, int32_t size, uint32_t mode)
{
    int32_t m;

    switch (mode) {
    case 0:                                     /* repeat */
        m = c % size;
        return m < 0 ? m + size : m;
    case 1:                                     /* mirrored repeat */
        m = c % (2 * size);
        m = m < 0 ? m + 2 * size : m;
        return m < size ? m : 2 * size - 1 - m;
    case 3: case 5: case 7:                     /* mirror once */
        c = c < 0 ? -1 - c : c;
        if (mode == 7u && c >= size) {
            return -1;
        }
        return MIN(c, size - 1);
    case 6:                                     /* clamp to border */
        return (c < 0 || c >= size) ? -1 : c;
    default:                                    /* clamp to edge */
        return MAX(0, MIN(c, size - 1));
    }
}

/* One texel of a level, or the border colour; compared if the request says. */
static bool tex_fetch(ShaderCtx *c, const ProsperoImage *img,
                      const TexSampler *s, const TexRequest *r, uint32_t mip,
                      const int32_t at[3], uint32_t out[4])
{
    uint32_t i;

    if (at[0] < 0 || at[1] < 0 || at[2] < 0) {
        out[0] = out[1] = out[2] = (s->border == 2u) ? 0x3f800000u : 0;
        out[3] = (s->border == 1u || s->border == 2u) ? 0x3f800000u : 0;
    } else if (!prospero_surf_image_load(c->cp, c->vmid, img, (uint32_t)at[0],
                                         (uint32_t)at[1],
                                         r->axes == 3u ? (uint32_t)at[2]
                                                       : r->slice,
                                         mip, out)) {
        return false;
    }
    if (r->compare) {
        uint32_t pass = depth_compare(s->func, r->zref, as_f32(out[0]))
                        ? 0x3f800000u : 0;
        for (i = 0; i < 4u; i++) {
            out[i] = pass;
        }
    }
    return true;
}

/* a * (1 - t) + b * t; t = 0 keeps a's bits (integer and infinite texels). */
static void tex_lerp(uint32_t a[4], const uint32_t b[4], float t)
{
    uint32_t i;

    for (i = 0; t != 0.0f && i < 4u; i++) {
        a[i] = as_u32(as_f32(a[i]) * (1.0f - t) + as_f32(b[i]) * t);
    }
}

/*
 * One mip level.  With gather, out[0..3] are channel `chan` of the bilinear
 * footprint's texels (0,1) (1,1) (1,0) (0,0); otherwise the filtered colour.
 */
static bool tex_level(ShaderCtx *c, const ProsperoImage *img,
                      const TexSampler *s, const TexRequest *r, uint32_t mip,
                      bool linear, int chan, uint32_t out[4])
{
    int32_t size[3] = {
        (int32_t)MAX(1u, img->width >> mip),
        (int32_t)MAX(1u, img->height >> mip),
        r->axes == 3u ? (int32_t)MAX(1u, img->depth >> mip) : 1,
    };
    int32_t idx[3][2] = { { 0 } };
    float t[3] = { 0 };
    uint32_t tap[8][4], a, i, n;

    for (a = 0; a < r->axes; a++) {
        float p = r->unnorm ? r->co[a] : r->co[a] * (float)size[a];
        float low;
        int32_t first;

        if (!(fabsf(p) < 1e9f)) {
            p = 0.0f;
        }
        if (linear) {
            p -= 0.5f;
        }
        low = floorf(p);
        first = (int32_t)low + r->off[a];
        t[a] = linear ? p - low : 0.0f;
        idx[a][0] = tex_wrap(first, size[a], s->clamp[a]);
        idx[a][1] = linear ? tex_wrap(first + 1, size[a], s->clamp[a])
                           : idx[a][0];
    }
    if (chan >= 0) {
        static const uint8_t gx[4] = { 0, 1, 1, 0 };
        static const uint8_t gy[4] = { 1, 1, 0, 0 };

        for (i = 0; i < 4u; i++) {
            int32_t at[3] = { idx[0][gx[i]], idx[1][gy[i]], idx[2][0] };
            if (!tex_fetch(c, img, s, r, mip, at, tap[0])) {
                return false;
            }
            out[i] = tap[0][chan];
        }
        return true;
    }
    n = linear ? 1u << r->axes : 1u;
    for (i = 0; i < n; i++) {
        int32_t at[3] = { idx[0][i & 1u], idx[1][(i >> 1) & 1u],
                          idx[2][(i >> 2) & 1u] };
        if (!tex_fetch(c, img, s, r, mip, at, tap[i])) {
            return false;
        }
    }
    for (a = 0; linear && a < r->axes; a++) {
        n >>= 1;
        for (i = 0; i < n; i++) {
            tex_lerp(tap[i * 2u], tap[i * 2u + 1u], t[a]);
            memcpy(tap[i], tap[i * 2u], sizeof(tap[i]));
        }
    }
    memcpy(out, tap[0], sizeof(tap[0]));
    return true;
}

/*
 * The LOD after the sampler's clamps.  `lambda` includes both biases;
 * `min_lod` is the _cl argument.  A NaN (from a helper lane's stale
 * registers) takes the minimum.
 */
static float tex_clamp_lod(const TexSampler *s, float lambda, float min_lod)
{
    float low = s->mip ? s->min_lod : 0.0f;
    float high = s->mip ? MAX(s->max_lod, s->min_lod) : 0.25f;

    return fminf(fmaxf(lambda, fmaxf(low, min_lod)), high);
}

/* The level a point mip filter picks for a clamped LOD. */
static uint32_t tex_nearest(float lambda, uint32_t levels, float *d)
{
    *d = fminf(fmaxf(lambda, 0.0f), (float)(levels - 1u));
    return MIN((uint32_t)ceilf(*d + 0.5f) - 1u, levels - 1u);
}

/* Sample (chan < 0) or gather at the unclamped LOD `lambda`. */
static bool tex_sample(ShaderCtx *c, const ProsperoImage *img,
                       const TexSampler *s, const TexRequest *r, float lambda,
                       float min_lod, int chan, uint32_t out[4])
{
    bool integer = img->fmt.num == RDNA_NUM_UINT ||
                   img->fmt.num == RDNA_NUM_SINT;
    uint32_t first, levels, l0, l1, second[4];
    float d, f = 0.0f;
    bool linear;

    memset(out, 0, 4 * sizeof(out[0]));
    if (!img->base) {
        return true;
    }
    tex_view(img, &first, &levels);
    lambda = tex_clamp_lod(s, lambda, min_lod);
    linear = (lambda <= 0.0f ? s->linear_mag : s->linear_min) && !integer;
    l0 = l1 = tex_nearest(lambda, levels, &d);
    if (chan >= 0) {
        /* The 2x2 footprint, whatever the filter. */
        return tex_level(c, img, s, r, first + l0, true, chan, out);
    }
    if (s->mip == 2u && !integer) {
        l0 = (uint32_t)floorf(d);
        l1 = MIN(l0 + 1u, levels - 1u);
        f = d - (float)l0;
    }
    if (!tex_level(c, img, s, r, first + l0, linear, -1, out)) {
        return false;
    }
    if (l1 != l0 && f != 0.0f) {
        if (!tex_level(c, img, s, r, first + l1, linear, -1, second)) {
            return false;
        }
        tex_lerp(out, second, f);
    }
    return true;
}

/* log2 of the longer of the two screen-space footprint axes, in texels. */
static float tex_derivative_lod(const ProsperoImage *img, uint32_t axes,
                                bool unnorm, const float dh[3],
                                const float dv[3])
{
    uint32_t first, levels, a;
    float h = 0.0f, v = 0.0f, rho;

    tex_view(img, &first, &levels);
    for (a = 0; a < axes; a++) {
        uint32_t texels = a == 0 ? img->width : a == 1u ? img->height
                                                        : img->depth;
        float size = unnorm ? 1.0f : (float)MAX(1u, texels >> first);

        h += (dh[a] * size) * (dh[a] * size);
        v += (dv[a] * size) * (dv[a] * size);
    }
    rho = fmaxf(h, v);
    return rho > 0.0f ? 0.5f * log2f(rho) : -INFINITY;
}

static uint32_t img_uint(const uint32_t *a, RdnaImagePart p)
{
    if (p.slot == RDNA_IMG_ABSENT) {
        return 0;
    }
    return p.half ? (a[p.slot] >> (16u * (p.half - 1u))) & 0xffffu : a[p.slot];
}

static float img_float(const uint32_t *a, RdnaImagePart p)
{
    uint32_t v = img_uint(a, p);

    return p.half && p.slot != RDNA_IMG_ABSENT ? rdna_f16_to_f32((uint16_t)v)
                                              : as_f32(v);
}

/* The array slice or cube face a filtered coordinate selects. */
static uint32_t tex_slice(float s)
{
    return (s > 0.0f) ? (uint32_t)MIN(rintf(s), 65535.0f) : 0;
}

/* The result of one 32-bit atomic on `old`. */
static uint32_t image_atomic(const RdnaInsn *in, uint32_t old, uint32_t src,
                             uint32_t cmp)
{
    uint64_t next = old;
    int flag;

    switch (in->op) {
    case 0x1d:
        return as_f32(old) == as_f32(cmp) ? src : old;
    case 0x1e:
        return as_f32(src) < as_f32(old) ? src : old;
    case 0x1f:
        return as_f32(src) > as_f32(old) ? src : old;
    default:
        rdna_eval_alu(in->alu, false, old, src, cmp, 0, &next, &flag);
        return (uint32_t)next;
    }
}

static bool exec_image(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    /* by DIM: texel axes; with a slice or face; cube filters in 2D */
    static const uint8_t axes_of[8] = { 1, 2, 3, 2, 1, 2, 2, 2 };
    bool sliced = in->dim >= 2u && in->dim != 6u;
    bool msaa = in->dim == 6u || in->dim == 7u;
    bool filtered = in->img_sample || in->img_gather;
    bool lod_query = in->mem_op == RDNA_M_LOD;
    bool implicit = filtered && !in->img_deriv &&
                    (in->lod_mode == RDNA_LOD_NONE ||
                     in->lod_mode == RDNA_LOD_BIAS);
    uint32_t axes = axes_of[in->dim];
    uint32_t tsharp[8], ssharp[4], lane, i;
    float quad[WAVE_MAX][3];
    ProsperoImage img, raw;
    TexSampler sampler;
    RdnaImageAddr at;
    PsSite *site = NULL;

    for (i = 0; i < 8u; i++) {
        tsharp[i] = w->sgpr[(in->srsrc + i) & 127u];
    }
    for (i = 0; i < 4u; i++) {
        ssharp[i] = w->sgpr[(in->ssamp + i) & 127u];
    }
    if (!prospero_surf_parse_image(tsharp, &img)) {
        snprintf(c->err, c->err_len, "image format %u type %u unsupported",
                 img.format, img.type);
        return false;
    }
    if (msaa && (filtered || in->mem_op == RDNA_M_STORE ||
                 in->mem_op == RDNA_M_ATOMIC)) {
        snprintf(c->err, c->err_len, "MSAA image sample/store unsupported");
        return false;
    }
    if (in->d16 && (in->mem_op == RDNA_M_RESINFO || lod_query ||
                    in->mem_op == RDNA_M_ATOMIC)) {
        snprintf(c->err, c->err_len, "image D16 unsupported: op 0x%x @+0x%x",
                 in->op, in->pc * 4u);
        return false;
    }
    if (in->mem_op == RDNA_M_ATOMIC) {
        /* DMASK counts the data dwords: more than these means 64-bit. */
        if (in->dmask != (in->alu == RDNA_A_CMPSWAP ? 3u : 1u)) {
            snprintf(c->err, c->err_len, "64-bit image atomic unsupported");
            return false;
        }
        if (img.base && (img.bc || img.fmt.bytes != 4u ||
                         img.fmt.ncomp != 1u)) {
            snprintf(c->err, c->err_len, "image atomic on format %u",
                     img.format);
            return false;
        }
    }
    raw = img;                          /* atomics act on the memory dword */
    for (i = 0; i < 4u; i++) {
        raw.dst_sel[i] = (uint8_t)(4u + i);
    }
    prospero_surf_sampler_min_lod(&img, ssharp);
    tex_sampler(ssharp, &sampler);
    rdna_image_address(in, &at);
    if (unlikely(c->probe)) {
        site = ps_site(c->probe, in, w->exec & w->all, tsharp,
                       filtered || lod_query ? ssharp : NULL);
        if (site && !site->info) {
            const uint32_t *t = site->t, *s = site->s;

            site->info = g_strdup_printf(
                "IMAGE op=0x%x dim=%u dmask=0x%x a16=%u type=%u fmt=%u "
                "base=0x%" PRIx64 " null=%u size=%ux%ux%u mip=%u..%u "
                "levels=%u base_array=%u compare=%u func=%u "
                "T#s%u=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
                "sampler=%u S#s%u=%08x,%08x,%08x,%08x range=slice",
                in->op, in->dim, in->dmask, in->a16, img.type, img.format,
                img.base, !img.base, img.width, img.height, img.depth,
                img.base_level, img.last_level, img.levels, img.base_array,
                in->img_compare, in->img_compare ? sampler.func : 0,
                in->srsrc, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
                filtered || lod_query, in->ssamp, s[0], s[1], s[2], s[3]);
        }
    }

    /*
     * Implicit derivatives come from the quad's coordinates, so read them all
     * before a lane writes its result over them.  Only a pixel shader has
     * quads; elsewhere the computed LOD is 0.
     */
    if ((implicit || lod_query) && c->interp) {
        for (lane = 0; lane < w->lanes; lane++) {
            for (i = 0; i < axes; i++) {
                RdnaImagePart p = at.coord[i];
                uint32_t v = p.slot == RDNA_IMG_ABSENT ? 0
                             : w->vgpr[in->addr_reg[p.slot]][lane];

                quad[lane][i] = p.half ? rdna_f16_to_f32(
                                    (uint16_t)(v >> (16u * (p.half - 1u))))
                                       : as_f32(v);
            }
        }
    }

    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t a[13] = { 0 }, val[4] = { 0 }, nout = 0;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        for (i = 0; i < in->naddr; i++) {
            a[i] = w->vgpr[in->addr_reg[i]][lane];
        }
        if (in->mem_op == RDNA_M_RESINFO) {
            uint32_t mip = MIN(img.base_level + img_uint(a, at.last), 15u);

            if (img.base) {
                val[0] = MAX(1u, img.width >> mip);
                val[1] = in->dim == 4u ? tex_layers(&img)
                         : MAX(1u, img.height >> mip);
                val[2] = in->dim == 2u ? MAX(1u, img.depth >> mip)
                         : in->dim == 3u || in->dim == 5u || in->dim == 7u
                         ? tex_layers(&img) : img.depth;
                val[3] = img.last_level - img.base_level + 1u;
            }
        } else if (filtered || lod_query) {
            TexRequest r = { .axes = axes };
            float lambda = 0.0f, min_lod = 0.0f;
            uint32_t layer = 0, layers = tex_layers(&img);

            r.unnorm = sampler.unnorm || in->img_unrm;
            for (i = 0; i < axes; i++) {
                r.co[i] = img_float(a, at.coord[i]);
            }
            if (in->dim == 3u) {
                /*
                 * Cube coordinates arrive as sc/|ma| + 1.5 (see v_cubema),
                 * with face + 8 * layer third.
                 */
                uint32_t id = tex_slice(img_float(a, at.coord[2]));

                r.co[0] -= 1.0f;
                r.co[1] -= 1.0f;
                sampler.clamp[0] = sampler.clamp[1] = 2;    /* face edge */
                layer = id / 8u * 6u + (id & 7u);
                layers = MAX(layers, 6u);
            } else if (in->dim == 4u || in->dim == 5u) {
                layer = tex_slice(img_float(a, at.coord[axes]));
            }
            r.slice = img.base_array + MIN(layer, layers - 1u);
            if (in->img_offset) {
                uint32_t offs = img_uint(a, at.offset);

                for (i = 0; i < 3u; i++) {
                    r.off[i] = (int32_t)(offs << (26u - 8u * i)) >> 26;
                }
            }
            if (in->img_compare) {
                r.compare = true;
                r.zref = img_float(a, at.zcompare);
                if (img.format == 7u) {         /* D16 */
                    r.zref = fminf(fmaxf(r.zref, 0.0f), 1.0f);
                }
            }
            if (in->img_deriv) {
                float dh[3], dv[3];

                for (i = 0; i < at.ngrad; i++) {
                    dh[i] = img_float(a, at.dh[i]);
                    dv[i] = img_float(a, at.dv[i]);
                }
                lambda = tex_derivative_lod(&img, at.ngrad, r.unnorm, dh, dv);
            } else if (in->lod_mode == RDNA_LOD_EXPLICIT) {
                lambda = img_float(a, at.last);
            } else if ((implicit || lod_query) && c->interp) {
                uint32_t q = lane & ~3u;
                float dh[3], dv[3];

                for (i = 0; i < axes; i++) {
                    dh[i] = quad[q + 1u][i] - quad[q][i];
                    dv[i] = quad[q + 2u][i] - quad[q][i];
                }
                lambda = tex_derivative_lod(&img, axes, r.unnorm, dh, dv);
            }
            lambda += fminf(fmaxf(sampler.bias, -15.0f), 15.0f);
            if (in->lod_mode == RDNA_LOD_BIAS) {
                lambda += img_float(a, at.bias);
            }
            if (in->img_clamp) {
                min_lod = img_float(a, at.last);
            }
            if (lod_query) {
                /* x: the level(s) accessed, y: the unclamped LOD */
                if (img.base && c->interp) {
                    uint32_t first, levels, level;
                    float d;

                    tex_view(&img, &first, &levels);
                    level = tex_nearest(tex_clamp_lod(&sampler, lambda, 0.0f),
                                        levels, &d);
                    val[0] = as_u32(sampler.mip == 2u ? d : (float)level);
                    val[1] = as_u32(lambda);
                }
            } else {
                int chan = in->img_gather ? (int)ctz32(in->dmask) : -1;

                if (unlikely(site)) {
                    ps_range(site, r.slice);
                }
                if (img.bc >= 6u) {
                    /* The host GPU decodes these. Skip the draw, not more. */
                    snprintf(c->err, c->err_len, "unsupported RDNA insn: BC%u "
                             "texture in software (+0x%x)", img.bc,
                             in->pc * 4u);
                    return false;
                }
                if (!tex_sample(c, &img, &sampler, &r, lambda, min_lod, chan,
                                val)) {
                    return mem_fault(c, in, img.base);
                }
            }
        } else {
            uint32_t mip = img.base_level, x, y = 0, slice = 0;

            x = img_uint(a, at.coord[0]);
            if (axes >= 2u) {
                y = img_uint(a, at.coord[1]);
            }
            if (sliced) {
                slice = img_uint(a, at.coord[at.ncoord - 1u]);
            }
            if (in->op == 1u || in->op == 9u) { /* load_mip / store_mip */
                mip += img_uint(a, at.last);
            }
            slice += img.base_array;
            if (unlikely(site)) {
                ps_range(site, slice);
            }
            if (in->mem_op == RDNA_M_STORE) {
                uint32_t data[4] = { 0 }, r = 0;

                for (i = 0; i < 4u; i++) {
                    if (in->dmask & (1u << i)) {
                        data[i] = in->d16
                            ? d16_store(w, in->vdata, lane, r, &img.fmt)
                            : w->vgpr[(in->vdata + r) & 255u][lane];
                        r++;
                    }
                }
                if (!prospero_surf_image_store(c->cp, c->vmid, &img, x, y,
                                               slice, mip, data)) {
                    return mem_fault(c, in, img.base);
                }
                continue;
            }
            if (in->mem_op == RDNA_M_ATOMIC) {
                uint32_t texel[4];
                uint32_t src = w->vgpr[in->vdata][lane];
                uint32_t cmp = w->vgpr[(in->vdata + 1u) & 255u][lane];
                uint32_t old;

                if (!prospero_surf_image_load(c->cp, c->vmid, &raw, x, y,
                                              slice, mip, texel)) {
                    return mem_fault(c, in, img.base);
                }
                old = texel[0];
                texel[0] = image_atomic(in, old, src, cmp);
                if (!prospero_surf_image_store(c->cp, c->vmid, &raw, x, y,
                                               slice, mip, texel)) {
                    return mem_fault(c, in, img.base);
                }
                if (in->glc) {
                    w->vgpr[in->vdata][lane] = old;
                }
                continue;
            }
            if (msaa) {
                uint32_t sample = img_uint(a, at.last);

                /* Sample planes are only laid out for single-slice images. */
                if (slice) {
                    snprintf(c->err, c->err_len,
                             "multisampled array slice unsupported");
                    return false;
                }
                if (sample >= (1u << img.samples_log2)) {
                    sample = 0;
                }
                if (!prospero_surf_image_load_sample(c->cp, c->vmid, &img, x, y,
                                                     sample, val)) {
                    return mem_fault(c, in, img.base);
                }
            } else if (!prospero_surf_image_load(c->cp, c->vmid, &img, x, y,
                                                 slice, mip, val)) {
                return mem_fault(c, in, img.base);
            }
        }
        for (i = 0; i < 4u; i++) {
            /* gather4 returns four texels; DMASK chose their channel */
            if (!in->img_gather && !(in->dmask & (1u << i))) {
                continue;
            }
            if (in->d16) {
                d16_load(w, in->vdata, lane, nout++, &img.fmt, val[i]);
            } else {
                w->vgpr[(in->vdata + nout++) & 255u][lane] = val[i];
            }
        }
    }
    return true;
}

/* --------------------------------------------------------- export/interp */

/* ------------------------------------------------------------ ray tracing */

#define BVH_NONE 0xffffffffu

typedef struct BvhRay {
    float extent, org[3], dir[3], inv[3];
} BvhRay;

typedef struct BvhDesc {
    uint64_t base, last;        /* bytes; index of the last 64-byte node */
    uint32_t grow;              /* of a box's far side, in ULPs */
    bool sort, barycentrics;
} BvhDesc;

/* The children a ray enters: nearest first, or in place without sorting. */
static void bvh_boxes(const uint8_t *node, bool half, const BvhDesc *d,
                      const BvhRay *ray, uint32_t out[4])
{
    float dist[4], scale = 1.0f + (float)d->grow * 0x1p-23f;
    uint32_t i, j, k, n = 0;

    for (i = 0; i < 4u; i++) {
        uint32_t child = ldl_le_p(node + i * 4u);
        float lo = 0.0f, hi = INFINITY;
        bool empty = child == BVH_NONE;

        out[i] = BVH_NONE;
        for (k = 0; k < 3u && !empty; k++) {
            float side[2], a, b;
            float inv = MAX(-FLT_MAX, MIN(FLT_MAX, ray->inv[k]));

            for (j = 0; j < 2u; j++) {
                const uint8_t *at = node + 16u +
                                    (i * 6u + j * 3u + k) * (half ? 2u : 4u);

                side[j] = half ? rdna_f16_to_f32(lduw_le_p(at))
                               : as_f32(ldl_le_p(at));
            }
            empty = isnan(side[0]);     /* an inactive box */
            a = (side[0] - ray->org[k]) * inv;
            b = (side[1] - ray->org[k]) * inv;
            lo = fmaxf(lo, fminf(a, b));
            hi = fminf(hi, fmaxf(a, b));
        }
        if (empty || !(lo <= hi * scale) || !(lo <= ray->extent)) {
            continue;
        }
        if (!d->sort) {
            out[i] = child;
            continue;
        }
        for (j = n++; j && dist[j - 1u] > lo; j--) {
            dist[j] = dist[j - 1u];
            out[j] = out[j - 1u];
        }
        dist[j] = lo;
        out[j] = child;
    }
}

/*
 * Woop's watertight test, in the ray's sheared space.  A miss has an infinite
 * t.  The hardware returns t and the barycentrics as numerators over a signed
 * determinant; here that is +-1.
 */
static void bvh_triangle(const uint8_t *node, uint32_t which, const BvhDesc *d,
                         const BvhRay *ray, uint32_t out[4])
{
    /* A node has up to four triangles over five vertices. */
    static const uint8_t vertex[4][3] = {
        { 0, 1, 2 }, { 1, 3, 2 }, { 2, 3, 4 }, { 2, 4, 0 }
    };
    uint32_t id = ldl_le_p(node + 60u) >> (which * 8u), i, k, kx, ky, kz = 0;
    double p[3][3], q[3][2], e[3], det, t, inv;

    out[0] = as_u32(INFINITY);
    out[1] = as_u32(1.0f);
    out[2] = d->barycentrics ? 0u : id & 0xffu;
    out[3] = 0;
    for (k = 1; k < 3u; k++) {
        if (fabsf(ray->dir[k]) > fabsf(ray->dir[kz])) {
            kz = k;
        }
    }
    kx = (kz + 1u) % 3u;
    ky = (kz + 2u) % 3u;
    if (ray->dir[kz] < 0.0f) {          /* keeps the winding */
        uint32_t swap = kx;

        kx = ky;
        ky = swap;
    }
    inv = 1.0 / ray->dir[kz];
    for (i = 0; i < 3u; i++) {
        for (k = 0; k < 3u; k++) {
            p[i][k] = (double)as_f32(ldl_le_p(node + (vertex[which][i] * 3u +
                                                      k) * 4u)) - ray->org[k];
        }
        q[i][0] = p[i][kx] - ray->dir[kx] * inv * p[i][kz];
        q[i][1] = p[i][ky] - ray->dir[ky] * inv * p[i][kz];
    }
    for (i = 0; i < 3u; i++) {          /* the weight of vertex i */
        const double *a = q[(i + 1u) % 3u], *b = q[(i + 2u) % 3u];

        e[i] = b[0] * a[1] - b[1] * a[0];
    }
    det = e[0] + e[1] + e[2];
    if (!(det != 0.0) || !isfinite(det) ||
        ((e[0] < 0.0 || e[1] < 0.0 || e[2] < 0.0) &&
         (e[0] > 0.0 || e[1] > 0.0 || e[2] > 0.0))) {
        return;
    }
    t = (e[0] * p[0][kz] + e[1] * p[1][kz] + e[2] * p[2][kz]) * inv / det;
    if (!(t >= 0.0)) {
        return;
    }
    /* What the program divides by, so that a back face keeps its sign. */
    out[1] = as_u32(det < 0.0 ? -1.0f : 1.0f);
    out[0] = as_u32((float)(det < 0.0 ? -t : t));
    if (d->barycentrics) {
        for (i = 0; i < 2u; i++) {      /* two vertices chosen by the node */
            uint32_t v = (id >> (i * 2u)) & 3u;

            out[2 + i] = v < 3u ? as_u32((float)(e[v] / fabs(det))) : 0u;
        }
    } else {
        out[3] = 1;
    }
}

/* image_bvh_intersect_ray: one node of a bounding volume hierarchy. */
static bool exec_bvh(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    uint32_t t[4], lane, i, len = 0;
    uint64_t at = 0;
    uint8_t node[128];
    BvhDesc d;

    for (i = 0; i < 4u; i++) {
        t[i] = w->sgpr[(in->srsrc + i) & 127u];
    }
    d.base = ((uint64_t)(t[1] & 0xffu) << 32 | t[0]) << 8;
    d.grow = (t[1] >> 23) & 0xffu;
    d.sort = t[1] >> 31;
    d.last = (uint64_t)(t[3] & 0x3ffu) << 32 | t[2];
    d.barycentrics = (t[3] >> 24) & 1u;
    if (t[3] >> 28 != 8u && (w->exec & w->all)) {
        snprintf(c->err, c->err_len, "not a BVH descriptor @+0x%x: "
                 "%08x %08x %08x %08x", in->pc * 4u, t[0], t[1], t[2], t[3]);
        return false;
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t a[13], out[4], k, type;
        uint64_t ptr, index;
        BvhRay ray;

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        for (i = 0; i < in->naddr; i++) {
            a[i] = w->vgpr[in->addr_reg[i]][lane];
        }
        k = in->alu;                            /* a 64-bit node pointer */
        ptr = a[0] | (k ? (uint64_t)a[1] << 32 : 0);
        ray.extent = as_f32(a[1 + k]);
        for (i = 0; i < 3u; i++) {
            ray.org[i] = as_f32(a[2 + k + i]);
            ray.dir[i] = as_f32(a[5 + k + i]);
            ray.inv[i] = in->a16 ? 0.0f : as_f32(a[8 + k + i]);
        }
        for (i = 0; i < 6u && in->a16; i++) {
            float v = rdna_f16_to_f32((uint16_t)(a[5 + k + i / 2u] >>
                                                 (16u * (i & 1u))));

            *(i < 3u ? &ray.dir[i] : &ray.inv[i - 3u]) = v;
        }
        type = ptr & 7u;
        index = ptr >> 3;
        for (i = 0; i < 4u; i++) {
            out[i] = BVH_NONE;
        }
        /* The program handles instances and its own nodes (6, 7) itself. */
        if (type < 6u && index <= d.last && (k || a[0] != BVH_NONE)) {
            uint64_t addr = d.base + index * 64u;
            uint32_t need = type == 5u ? 128u : 64u;

            if (addr != at || need > len) {     /* often the same node */
                if (!prospero_cp_mem_rw(c->cp, c->vmid, addr, node, need,
                                        false)) {
                    return mem_fault(c, in, addr);
                }
                at = addr;
                len = need;
            }
            if (type < 4u) {
                bvh_triangle(node, type, &d, &ray, out);
            } else {
                bvh_boxes(node, type == 4u, &d, &ray, out);
            }
        }
        for (i = 0; i < 4u; i++) {
            w->vgpr[(in->vdata + i) & 255u][lane] = out[i];
        }
    }
    return true;
}

static void exec_export(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    ShaderExports *o = c->out;
    uint64_t live = w->exec & w->all;
    uint32_t lane, i;
    PsSite *site = NULL;

    if (!o) {
        return;
    }
    if (unlikely(c->probe)) {
        site = ps_site(c->probe, in, live, NULL, NULL);
        if (site && !site->info) {
            site->info = g_strdup_printf(
                "EXP target=%u en=0x%x compr=%u done=%u vm=%u",
                in->target, in->en, in->compr, in->done, in->vm);
        }
    }
    if (in->done) {
        o->done_seen = true;
        o->done_lanes |= live;
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t v[4];
        if (!((live >> lane) & 1u)) {
            continue;
        }
        for (i = 0; i < 4u; i++) {
            v[i] = w->vgpr[in->vsrc[i]][lane];
        }
        if (unlikely(site)) {
            /* Enabled payload bits, before format expansion or blending. */
            uint32_t nz = 0;

            for (i = 0; i < 4u; i++) {
                uint32_t bits = in->compr
                    ? (v[i / 2u] >> (16u * (i & 1u))) & 0xffffu : v[i];

                if (bits) {
                    nz |= in->en & (1u << i);
                }
            }
            site->nonzero += nz != 0;
            site->nz_mask |= nz;
        }
        if (in->target < 8u) {
            memcpy(o->mrt[in->target][lane], v, sizeof(v));
        } else if (in->target == 8u) {
            if (in->en & 1u) {
                o->depth[lane] = v[0];
                o->depth_lanes |= 1ULL << lane;
            }
        } else if (in->target == 12u) {
            for (i = 0; i < 4u; i++) {
                o->pos[lane][i] = as_f32(v[i]);
            }
        } else if (in->target >= 32u) {
            for (i = 0; i < 4u; i++) {
                o->param[in->target - 32u][lane][i] =
                    (in->en & (1u << i)) ? v[i] : 0;
            }
        }
    }
    if (in->target < 8u) {
        o->mrt_lanes[in->target] |= live;
        o->mrt_en[in->target] = in->en;
        o->mrt_compr[in->target] = in->compr;
    } else if (in->target == 12u) {
        o->pos_lanes |= live;
    }
}

/*
 * The hardware parameters of an attribute: P0 is the first vertex, P10 and P20
 * the differences of the other two to it.  `half` reads a packed f16.
 */
static float interp_param(const ShaderCtx *c, const RdnaInsn *in,
                          uint32_t lane, unsigned vertex, int half)
{
    float v[2];
    unsigned i;

    for (i = 0; i < 2u; i++) {
        uint32_t raw = c->vert[(i ? vertex : 0u) * 32u + in->attr][lane]
                              [in->chan];

        v[i] = half < 0 ? as_f32(raw)
               : rdna_f16_to_f32((uint16_t)(raw >> (16 * half)));
    }
    return vertex ? v[1] - v[0] : v[0];
}

static bool exec_interp(ShaderCtx *c, Wave *w, const RdnaInsn *in)
{
    uint32_t lane, dst = in->dst;
    int half = in->op_sel & 1u;

    if (!c->interp || in->attr >= 32u) {
        snprintf(c->err, c->err_len, "interpolation outside a pixel shader");
        return false;
    }
    for (lane = 0; lane < w->lanes; lane++) {
        uint32_t *r = &w->vgpr[dst][lane];

        if (!((w->exec >> lane) & 1u)) {
            continue;
        }
        switch (in->alu) {
        case 2: {                               /* v_interp_mov_f32 */
            /* the selector: 0 = P10, 1 = P20, 2 = P0 */
            unsigned sel = in->vsrc[0] & 3u;
            unsigned vertex = sel == 0u ? 1u : sel == 1u ? 2u : 0u;

            *r = (c->per_vertex >> in->attr) & 1u
                 ? c->vert[vertex * 32u + in->attr][lane][in->chan]
                 : vertex ? as_u32(interp_param(c, in, lane, vertex, -1))
                        : c->vert[in->attr][lane][in->chan];
            break;
        }
        case 3:                                 /* v_interp_p1ll_f16 */
            *r = as_u32(interp_param(c, in, lane, 0, half) +
                        interp_param(c, in, lane, 1, half) *
                        as_f32(w->vgpr[in->vsrc[0]][lane]));
            break;
        case 4: {                               /* v_interp_p2_f16 */
            float f = as_f32(w->vgpr[in->vsrc[1]][lane]) +
                      interp_param(c, in, lane, 2, half) *
                      as_f32(w->vgpr[in->vsrc[0]][lane]);
            unsigned shift = (in->op_sel & 8u) ? 16u : 0u;

            f = as_f32(rdna_apply_omod(as_u32(f), in->omod, in->clamp));
            *r = (*r & ~(0xffffu << shift)) |
                 ((uint32_t)rdna_f32_to_f16(f, false) << shift);
            break;
        }
        default:
            *r = c->interp[in->attr][lane][in->chan];
            break;
        }
    }
    return true;
}

/* -------------------------------------------------------------- execution */

static WaveStop run_wave(ShaderCtx *c, const ShaderProgram *p, Wave *w)
{
    uint32_t steps;

    for (steps = 0; steps < MAX_SHADER_STEPS; steps++) {
        const RdnaInsn *in;
        bool taken = false;
        bool ok = true;

        if (w->next >= p->ninsns) {
            snprintf(c->err, c->err_len, "shader @0x%" PRIx64 " ran past its "
                     "end (%u/%u insns)", p->addr, w->next, p->ninsns);
            return WAVE_ERROR;
        }
        in = &p->insns[w->next++];
        switch (in->kind) {
        case RDNA_K_NOP:
            break;
        case RDNA_K_ENDPGM:
            w->done = true;
            return WAVE_END;
        case RDNA_K_BARRIER:
            return WAVE_BARRIER;
        case RDNA_K_BRANCH:
            switch (in->alu) {
            case RDNA_BR_ALWAYS: taken = true; break;
            case RDNA_BR_SCC0: taken = !w->scc; break;
            case RDNA_BR_SCC1: taken = w->scc; break;
            case RDNA_BR_VCCZ: taken = !(w->vcc & w->all); break;
            case RDNA_BR_VCCNZ: taken = (w->vcc & w->all) != 0; break;
            case RDNA_BR_EXECZ: taken = !(w->exec & w->all); break;
            default: taken = (w->exec & w->all) != 0; break;
            }
            if (taken) {
                int64_t pc = (int64_t)in->pc + 1 + in->simm;
                if (pc < 0 || pc >= p->nwords || p->index_of_pc[pc] < 0) {
                    snprintf(c->err, c->err_len, "bad branch target %" PRId64,
                             pc);
                    return WAVE_ERROR;
                }
                w->next = (uint32_t)p->index_of_pc[pc];
            }
            break;
        case RDNA_K_GETPC:
            wr_scalar64(w, in->dst, p->addr + (uint64_t)(in->pc + in->len) * 4u);
            break;
        case RDNA_K_SWAPPC: {
            /* Read first because the link pair can overlap the target.
             * Only branch to decoded instruction starts in this program. */
            uint64_t target = rd_scalar64(w, in->src[0], in->lit);
            uint64_t delta = target - p->addr;

            if (target < p->addr || (delta & 3) || delta / 4 >= p->nwords ||
                p->index_of_pc[delta / 4] < 0) {
                snprintf(c->err, c->err_len, "bad S_SWAPPC_B64 target 0x%"
                         PRIx64 " @0x%" PRIx64 "+0x%x", target, p->addr,
                         in->pc * 4u);
                return WAVE_ERROR;
            }
            wr_scalar64(w, in->dst, p->addr + (uint64_t)(in->pc + in->len) * 4u);
            w->next = p->index_of_pc[delta / 4];
            break;
        }
        case RDNA_K_CALL:
        case RDNA_K_SUBVLOOP: {
            int64_t pc = (int64_t)in->pc + 1 + in->simm;

            if (in->kind == RDNA_K_SUBVLOOP && !exec_subvector(w, in)) {
                break;
            }
            if (pc < 0 || pc >= p->nwords || p->index_of_pc[pc] < 0) {
                snprintf(c->err, c->err_len, "bad branch target %" PRId64, pc);
                return WAVE_ERROR;
            }
            if (in->kind == RDNA_K_CALL) {
                wr_scalar64(w, in->dst,
                            p->addr + (uint64_t)(in->pc + in->len) * 4u);
            }
            w->next = (uint32_t)p->index_of_pc[pc];
            break;
        }
        case RDNA_K_SETPC: {
            uint64_t target = rd_scalar64(w, in->src[0], in->lit);
            uint64_t delta = target - p->addr;

            if (c->jump && target == c->jump) {
                return WAVE_JUMP;
            }
            if (target < p->addr || (delta & 3) || delta / 4 >= p->nwords ||
                p->index_of_pc[delta / 4] < 0) {
                snprintf(c->err, c->err_len, "bad S_SETPC_B64 target 0x%"
                         PRIx64 " @0x%" PRIx64 "+0x%x", target, p->addr,
                         in->pc * 4u);
                return WAVE_ERROR;
            }
            w->next = p->index_of_pc[delta / 4];
            break;
        }
        case RDNA_K_TRAP:
            /* no trap handler or debugger runs: the wave cannot go on */
            snprintf(c->err, c->err_len, "shader halted by %s op 0x%x (0x%08x) "
                     "@0x%" PRIx64 "+0x%x", rdna_enc_name(in->enc), in->op,
                     in->w[0], p->addr, in->pc * 4u);
            return WAVE_ERROR;
        case RDNA_K_SMOVREL:
            exec_smovrel(w, in);
            break;
        case RDNA_K_WREXEC: {
            uint64_t val = 0, s = in->dst_wide
                                  ? rd_scalar64(w, in->src[0], in->lit)
                                  : rd_scalar(w, in->src[0], in->lit);
            uint64_t old = in->dst_wide ? w->exec : (uint32_t)w->exec;
            int flag;

            rdna_eval_alu(in->alu, in->dst_wide, s, old, 0, 0, &val, &flag);
            if (in->dst_wide) {
                w->exec = val;
                wr_scalar64(w, in->dst, val);
            } else {
                w->exec = (w->exec & ~0xffffffffULL) | (uint32_t)val;
                wr_scalar(w, in->dst, (uint32_t)val);
            }
            w->scc = val != 0;
            break;
        }
        case RDNA_K_VSWAP:
            exec_vswap(w, in);
            break;
        case RDNA_K_SALU:
            ok = exec_salu(c, w, in);
            break;
        case RDNA_K_SCMP: {
            uint64_t a = (in->src_wide & 1u)
                         ? rd_scalar64(w, in->src[0], in->lit)
                         : rd_scalar(w, in->src[0], in->lit);
            uint64_t b = (in->src_wide & 2u)
                         ? rd_scalar64(w, in->src[1], in->lit)
                         : rd_scalar(w, in->src[1], in->lit);
            w->scc = rdna_eval_cmp(in->alu, in->cmp_type, a, b);
            break;
        }
        case RDNA_K_VALU:
            ok = exec_valu(c, w, in);
            break;
        case RDNA_K_VALUX:
            exec_valux(w, in, in->alu);
            break;
        case RDNA_K_VCMP:
            exec_vcmp(w, in);
            break;
        case RDNA_K_VCMPX:
            exec_vcmpx(w, in);
            break;
        case RDNA_K_LANE:
            exec_lane(w, in);
            break;
        case RDNA_K_VOP3P:
            exec_vop3p(w, in);
            break;
        case RDNA_K_SMEM:
            ok = exec_smem(c, w, in);
            break;
        case RDNA_K_BUFFER:
            ok = exec_buffer(c, w, in);
            break;
        case RDNA_K_IMAGE:
            ok = exec_image(c, w, in);
            break;
        case RDNA_K_BVH:
            ok = exec_bvh(c, w, in);
            break;
        case RDNA_K_FLAT:
            ok = exec_flat(c, w, in);
            break;
        case RDNA_K_DS:
            ok = exec_ds(c, w, in);
            break;
        case RDNA_K_EXP:
            exec_export(c, w, in);
            break;
        case RDNA_K_INTERP:
            ok = exec_interp(c, w, in);
            break;
        default:
            snprintf(c->err, c->err_len,
                     "unsupported instruction (%s op 0x%x) @+0x%x",
                     rdna_enc_name(in->enc), in->op, in->pc * 4u);
            ok = false;
            break;
        }
        if (!ok) {
            return WAVE_ERROR;
        }
    }
    snprintf(c->err, c->err_len, "shader exceeded %u step budget",
             MAX_SHADER_STEPS);
    return WAVE_ERROR;
}

static void wave_init(Wave *w, const ShaderProgram *p, uint32_t lanes,
                      uint32_t active)
{
    w->lanes = lanes;
    w->all = lanes >= 64u ? ~0ULL : (1ULL << lanes) - 1u;
    w->exec = active >= 64u ? ~0ULL : (1ULL << active) - 1u;
    w->vcc = 0;
    w->scc = 0;
    w->m0 = 0;
    w->next = 0;
    w->done = false;
    memset(w->sgpr, 0, sizeof(w->sgpr));
    memset(w->vgpr, 0, p->nvgprs * sizeof(w->vgpr[0]));
}

static uint32_t user_sgpr_count(uint32_t rsrc2, uint32_t max)
{
    uint32_t n = (rsrc2 >> 1) & 0x1fu;

    n |= ((rsrc2 >> 27) & 1u) << 5;             /* USER_SGPR_MSB */
    return MIN(n, max);
}

/* ---------------------------------------------------------------- compute */

/* A dispatch, shared by the threads that run its groups. */
typedef struct CsJob {
    ProsperoGpuCp *cp;
    uint8_t vmid;
    const CpPipelineState *st;
    const ShaderProgram *cs;
    uint32_t dim[3], t[3];
    uint32_t threads, wave_size, nwaves, user, lds_size;
    uint64_t groups, grain;
    uint64_t next;              /* the first group nobody has taken */
    bool failed;
    QemuMutex lock;             /* of err */
    char *err;
    size_t err_len;
} CsJob;

static void cs_group_init(const CsJob *j, ShaderCtx *c, Wave *waves,
                          uint64_t group)
{
    const CpPipelineState *st = j->st;
    uint32_t gid[3] = {
        (uint32_t)(group % j->dim[0]) + st->cs_start[0],
        (uint32_t)(group / j->dim[0] % j->dim[1]) + st->cs_start[1],
        (uint32_t)(group / j->dim[0] / j->dim[1]) + st->cs_start[2],
    };
    uint32_t n, i;

    memset(c->lds, 0, c->lds_size);
    for (n = 0; n < j->nwaves; n++) {
        Wave *w = &waves[n];
        uint32_t first = n * j->wave_size;
        uint32_t active = MIN(j->wave_size, j->threads - first);
        uint32_t s = j->user, lane;

        wave_init(w, j->cs, j->wave_size, active);
        memcpy(w->sgpr, st->cs_user_data, j->user * 4u);
        for (i = 0; i < 3u; i++) {
            if (st->cs_rsrc2 & BIT(7 + i)) {    /* TGID_*_EN */
                w->sgpr[s++] = gid[i];
            }
        }
        if (st->cs_rsrc2 & BIT(10)) {           /* TG_SIZE_EN */
            w->sgpr[s++] = j->nwaves | (n << 6) | (n == 0 ? BIT(26) : 0);
        }
        for (lane = 0; lane < active; lane++) {
            uint32_t tid = first + lane;

            w->vgpr[0][lane] = tid % j->t[0];
            w->vgpr[1][lane] = (tid / j->t[0]) % j->t[1];
            w->vgpr[2][lane] = tid / (j->t[0] * j->t[1]);
        }
    }
}

/* Run groups until none is left or one has failed. */
static void cs_run_groups(CsJob *j)
{
    g_autofree Wave *waves = g_new0(Wave, j->nwaves);
    g_autofree uint8_t *lds = g_malloc0(LDS_MAX_BYTES);
    g_autofree uint32_t *scratch = NULL;
    char err[256] = "";
    ShaderCtx ctx = {
        .cp = j->cp, .vmid = j->vmid, .lds = lds,
        .lds_size = j->lds_size ? j->lds_size : LDS_MAX_BYTES,
        .waves = waves, .nwaves = j->nwaves, .scratch = &scratch,
        .err = err, .err_len = sizeof(err),
    };

    while (!qatomic_read(&j->failed)) {
        uint64_t group = qatomic_fetch_add(&j->next, j->grain);
        uint64_t end = MIN(j->groups, group + j->grain);

        if (group >= j->groups) {
            return;
        }
        for (; group < end; group++) {
            uint32_t n, running;

            cs_group_init(j, &ctx, waves, group);
            /* Run every wave to the next barrier before any passes it. */
            do {
                running = 0;
                for (n = 0; n < j->nwaves; n++) {
                    WaveStop stop;

                    if (waves[n].done) {
                        continue;
                    }
                    stop = run_wave(&ctx, j->cs, &waves[n]);
                    if (stop == WAVE_ERROR) {
                        qemu_mutex_lock(&j->lock);
                        if (!j->failed) {
                            snprintf(j->err, j->err_len, "%s", err);
                            qatomic_set(&j->failed, true);
                        }
                        qemu_mutex_unlock(&j->lock);
                        return;
                    }
                    running += stop == WAVE_BARRIER;
                }
            } while (running);
        }
    }
}

static void *cs_helper(void *opaque)
{
    rcu_register_thread();
    cs_run_groups(opaque);
    rcu_unregister_thread();
    return NULL;
}

/*
 * How many threads run a dispatch: more than one if it traces rays, which
 * takes far longer than anything else, or is large.  Groups run in any order on
 * the hardware, too, but atomics here are a read and a write.  The caller has
 * put everything pending into guest memory.
 */
#define CS_THREADS_MIN 65536u           /* invocations */

static unsigned cs_thread_count(const ShaderProgram *cs, uint8_t vmid,
                                uint64_t groups, uint32_t threads)
{
    static int max = -1;
    bool rays = false;
    uint32_t i;

    if (max < 0) {
        const char *e = getenv("PROSPERO_SW_CS_THREADS");

        max = e ? MAX(1, MIN(64, atoi(e))) : MIN(12, g_get_num_processors());
    }
    for (i = 0; i < cs->ninsns; i++) {
        const RdnaInsn *in = &cs->insns[i];

        rays |= in->kind == RDNA_K_BVH;
        if ((in->mem_op == RDNA_M_ATOMIC &&
             (in->kind == RDNA_K_BUFFER || in->kind == RDNA_K_FLAT ||
              in->kind == RDNA_K_IMAGE)) ||
            (in->kind == RDNA_K_DS && in->gds)) {
            return 1;
        }
    }
    return vmid && (rays || groups * threads >= CS_THREADS_MIN)
           ? (unsigned)MIN(groups, (uint64_t)max) : 1u;
}

bool prospero_gpu_exec_cs(ProsperoGpuCp *cp, uint8_t vmid,
                          const CpPipelineState *st,
                          uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                          char *err, size_t err_len)
{
    CsJob j = {
        .cp = cp, .vmid = vmid, .st = st, .dim = { dim_x, dim_y, dim_z },
        .groups = (uint64_t)dim_x * dim_y * dim_z, .grain = 1,
        .err = err, .err_len = err_len,
    };
    QemuThread helper[64];
    unsigned nthreads, i;

    if (!j.groups) {
        return true;
    }
    if (!st->cs_pgm_addr) {
        snprintf(err, err_len, "DISPATCH with null COMPUTE_PGM_ADDR");
        return false;
    }
    for (i = 0; i < 3u; i++) {
        j.t[i] = MAX(1u, st->cs_num_threads[i] & 0xffffu);
    }
    if ((uint64_t)j.t[0] * j.t[1] * j.t[2] > MAX_CS_THREADS) {
        snprintf(err, err_len, "DISPATCH threads/group exceeds %u",
                 MAX_CS_THREADS);
        return false;
    }
    j.threads = j.t[0] * j.t[1] * j.t[2];
    if (j.groups > MAX_CS_INVOCATIONS / j.threads) {
        snprintf(err, err_len, "DISPATCH %" PRIu64 " groups exceeds the "
                 "interpreter invocation cap", j.groups);
        return false;
    }
    j.cs = get_program(cp, vmid, st->cs_pgm_addr, err, err_len);
    if (!j.cs) {
        return false;
    }
    j.wave_size = (st->cs_dispatch_initiator & BIT(15)) ? 32u : 64u;
    j.nwaves = DIV_ROUND_UP(j.threads, j.wave_size);
    j.lds_size = MIN(LDS_MAX_BYTES, ((st->cs_rsrc2 >> 15) & 0x1ffu) * 512u);
    j.user = user_sgpr_count(st->cs_rsrc2, CP_CS_USER_DATA);
    nthreads = cs_thread_count(j.cs, vmid, j.groups, j.threads);
    /* Only this thread may fetch what the host GPU still holds. */
    if (nthreads > 1 && !prospero_gpu_cp_fetch_all(cp)) {
        snprintf(err, err_len, "render target write-back failed");
        return false;
    }
    qemu_mutex_init(&j.lock);
    for (i = 1; i < nthreads; i++) {
        qemu_thread_create(&helper[i], "prospero-cs", cs_helper, &j,
                           QEMU_THREAD_JOINABLE);
    }
    cs_run_groups(&j);
    for (i = 1; i < nthreads; i++) {
        qemu_thread_join(&helper[i]);
    }
    qemu_mutex_destroy(&j.lock);
    return !j.failed;
}

/* --------------------------------------------------------------- vertices */

typedef struct VertexOut {
    float pos[4];
    bool valid;
} VertexOut;

typedef struct DrawCtx {
    ProsperoGpuCp *cp;
    uint8_t vmid;
    const CpPipelineState *st;
    const ShaderProgram *ps;
    PsProbe *probe;
    uint32_t nparams;
    uint32_t rt_w, rt_h;
    uint32_t sx0, sy0, sx1, sy1;
    uint32_t color_mask;        /* bit n: MRT n is written */
    bool z_test, z_write, z_clear;
    bool s_test, s_clear;
    /* multisampling: sample n of a surface lives n planes behind sample 0 */
    uint32_t samples;
    uint64_t z_plane_bytes, s_plane_bytes;
    uint32_t cb_samples[8];
    CpColorTarget rt_sample[8][8];
    uint64_t pixels;
    bool estimate;              /* only count the pixels */
    uint32_t part, parts;       /* draw only the tiles of thread `part` */
    uint64_t zpass;             /* samples to be counted after the draw */
    /* pixel wave scratch */
    Wave *wave;
    ShaderExports *exports;
    uint32_t (*interp)[WAVE_MAX][4];
    uint32_t (*flat)[WAVE_MAX][4];
    uint32_t (*vert)[WAVE_MAX][4];      /* [vertex * 32 + attr] */
    uint32_t wave_size;
    uint32_t n;                 /* pixels queued */
    uint16_t px[WAVE_MAX], py[WAVE_MAX];
    uint8_t cover[WAVE_MAX];    /* covered samples */
    float pz[WAVE_MAX], sz[WAVE_MAX][8];
    float bary[WAVE_MAX][2], lbary[WAVE_MAX][2], inv_w[WAVE_MAX];
    bool front;
    char *err;
    size_t err_len;
} DrawCtx;

static PsProbe *ps_probe_start(const DrawCtx *d)
{
    static uint64_t serial; /* CP thread, like the program cache */
    const CpPipelineState *st = d->st;
    PsProbe *p;

    if (g_strcmp0(g_getenv("PROSPERO_PS_PROBE"), "1")) {
        return NULL;
    }
    p = g_new0(PsProbe, 1);
    p->prefix = g_strdup_printf(
        "prospero-ps: draw=%" PRIu64 " vmid=%u ps=0x%" PRIx64,
        ++serial, d->vmid, st->ps_pgm_addr);
    p->targets = g_strdup_printf(
        "rt=%ux%u cb0=0x%" PRIx64 " mrt=0x%x target=0x%x shader=0x%x "
        "col_fmt=0x%x", d->rt_w, d->rt_h,
        st->cb[0].base, d->color_mask, st->cb_target_mask, st->cb_shader_mask,
        st->spi_shader_col_format);
    return p;
}

static bool read_index(DrawCtx *d, uint64_t addr, uint32_t i, uint32_t *out)
{
    uint32_t size = prospero_cp_index_size(d->st);
    uint8_t raw[4] = { 0 };

    if (!prospero_cp_mem_rw(d->cp, d->vmid, addr + (uint64_t)i * size, raw,
                            size, false)) {
        return false;
    }
    *out = ldl_le_p(raw);
    return true;
}

/* Domain point handed to a tessellation evaluation (domain) shader. */
typedef struct TessVertex {
    float u, v;
    uint32_t rel_patch, patch;
} TessVertex;

/* The vertices of one instance and where they go. */
typedef struct VertexJob {
    const ShaderProgram *vs;
    const CpVertexStage *stage;
    const uint32_t *ids;
    uint32_t instance, lanes;
    const TessVertex *tess;
    VertexOut *out;
    uint32_t *params;
    /* culling programs: vertices to be run one by one, by index */
    const uint32_t *todo;
    uint32_t ntodo, next;
    bool failed;
} VertexJob;

/* One wave: vertices first..first + n - 1. `lds` is there if the program culls. */
static bool vertex_batch(DrawCtx *d, const VertexJob *j, ShaderCtx *ctx,
                         uint8_t *lds, uint32_t first, uint32_t n)
{
    const ShaderProgram *vs = j->vs;
    const CpVertexStage *stage = j->stage;
    const uint32_t *ids = j->ids;
    const TessVertex *tess = j->tess;
    VertexOut *out = j->out;
    uint32_t *params = j->params;
    uint32_t instance = j->instance, lanes = j->lanes;
    uint32_t base = stage->ngg ? 8u : 0u;
    uint32_t lane, p;
    Wave *w = d->wave;

    wave_init(w, vs, lanes, n);
    memcpy(&w->sgpr[base], stage->user_data,
           user_sgpr_count(stage->rsrc2, CP_GFX_USER_DATA) * 4u);
    if (stage->ngg) {
        uint32_t prims = n / 3u;
        w->sgpr[3] = n | (prims << 8);          /* merged wave info */
        for (lane = 0; lane < n; lane++) {
            if (lane < prims) {                 /* GS vertex offsets */
                w->vgpr[0][lane] = (lane * 3u) |
                                   ((lane * 3u + 1u) << 16);
                w->vgpr[1][lane] = lane * 3u + 2u;
                w->vgpr[2][lane] = (first / 3u) + lane;
            }
            if (tess) {
                w->vgpr[5][lane] = as_u32(tess[first + lane].u);
                w->vgpr[6][lane] = as_u32(tess[first + lane].v);
                w->vgpr[7][lane] = tess[first + lane].rel_patch;
                w->vgpr[8][lane] = tess[first + lane].patch;
            } else {
                w->vgpr[5][lane] = ids[first + lane];
                w->vgpr[8][lane] = instance;
            }
        }
    } else {
        for (lane = 0; lane < n; lane++) {
            w->vgpr[0][lane] = ids[first + lane];
            w->vgpr[3][lane] = instance;
        }
    }
    memset(d->exports, 0, sizeof(*d->exports));
    if (lds) {
        memset(lds, 0, LDS_MAX_BYTES);
        ctx->lds = lds;
        ctx->lds_size = LDS_MAX_BYTES;
    }
    if (run_wave(ctx, vs, w) == WAVE_ERROR) {
        return false;
    }
    for (lane = 0; lane < n; lane++) {
        VertexOut *v = &out[first + lane];
        v->valid = (d->exports->pos_lanes >> lane) & 1u;
        memcpy(v->pos, d->exports->pos[lane], sizeof(v->pos));
        for (p = 0; p < d->nparams; p++) {
            memcpy(&params[((size_t)(first + lane) * d->nparams + p) * 4u],
                   d->exports->param[p][lane], 16);
        }
    }
    return true;
}

static void vertex_ctx(DrawCtx *d, ShaderCtx *ctx)
{
    ctx->cp = d->cp;
    ctx->vmid = d->vmid;
    ctx->out = d->exports;
    ctx->err = d->err;
    ctx->err_len = d->err_len;
}

/* Take vertices from j->todo until none is left. */
static void vertex_singles(DrawCtx *d, VertexJob *j)
{
    g_autofree uint8_t *lds = g_malloc(LDS_MAX_BYTES);
    ShaderCtx ctx = { 0 };
    uint32_t i;

    vertex_ctx(d, &ctx);
    while (!qatomic_read(&j->failed) &&
           (i = qatomic_fetch_inc(&j->next)) < j->ntodo) {
        if (!vertex_batch(d, j, &ctx, lds, j->todo[i], 1)) {
            qatomic_set(&j->failed, true);
        }
    }
}

typedef struct VertexPart {
    DrawCtx d;
    VertexJob *job;
    QemuThread thread;
    char err[256];
} VertexPart;

static void *vertex_helper(void *opaque)
{
    VertexPart *p = opaque;
    g_autofree Wave *wave = g_new0(Wave, 1);
    g_autofree ShaderExports *exports = g_new0(ShaderExports, 1);

    p->d.wave = wave;
    p->d.exports = exports;
    p->d.err = p->err;
    p->d.err_len = sizeof(p->err);
    rcu_register_thread();
    vertex_singles(&p->d, p->job);
    rcu_unregister_thread();
    return NULL;
}

static unsigned draw_max_threads(bool *any_size);

/*
 * The vertices of a program that culls, each in a group of its own. A vertex
 * several primitives share is run once, as on the hardware, unless the program
 * stores; and many are shared by threads.
 */
static bool run_single_vertices(DrawCtx *d, VertexJob *j, uint32_t count)
{
    g_autofree uint32_t *todo = g_new(uint32_t, count);
    g_autofree uint32_t *same = NULL;
    g_autofree VertexPart *part = NULL;
    bool any_size;
    unsigned n = draw_max_threads(&any_size), i;
    uint32_t v;

    j->todo = todo;
    if (j->vs->writes_memory) {
        for (v = 0; v < count; v++) {
            todo[j->ntodo++] = v;
        }
        n = 1;
    } else {
        g_autoptr(GHashTable) seen = g_hash_table_new(NULL, NULL);

        same = g_new(uint32_t, count);
        for (v = 0; v < count; v++) {
            gpointer at, id = GUINT_TO_POINTER(j->ids[v]);

            if (g_hash_table_lookup_extended(seen, id, NULL, &at)) {
                same[v] = GPOINTER_TO_UINT(at);
            } else {
                g_hash_table_insert(seen, id, GUINT_TO_POINTER(v));
                same[v] = v;
                todo[j->ntodo++] = v;
            }
        }
        if (!any_size && j->ntodo <
            (prospero_gpu_pending_hit(0, UINT64_MAX) ? 1024u : 128u)) {
            n = 1;
        }
    }
    if (n > 1u) {
        /* Only this thread may fetch what the host GPU still holds. */
        if (!prospero_gpu_cp_fetch_all(d->cp)) {
            snprintf(d->err, d->err_len, "render target write-back failed");
            return false;
        }
        part = g_new0(VertexPart, n);
        for (i = 1; i < n; i++) {
            part[i].d = *d;
            part[i].job = j;
            qemu_thread_create(&part[i].thread, "prospero-vs", vertex_helper,
                               &part[i], QEMU_THREAD_JOINABLE);
        }
    }
    vertex_singles(d, j);
    for (i = 1; i < n; i++) {
        qemu_thread_join(&part[i].thread);
        if (part[i].err[0] && !d->err[0]) {
            snprintf(d->err, d->err_len, "%s", part[i].err);
        }
    }
    if (j->failed) {
        return false;
    }
    for (v = 0; same && v < count; v++) {
        if (same[v] != v) {
            size_t size = d->nparams * 4u;

            j->out[v] = j->out[same[v]];
            memcpy(&j->params[v * size], &j->params[same[v] * size], size * 4u);
        }
    }
    return true;
}

/*
 * Run the legacy VS or the NGG primitive shader over `count` vertices of one
 * instance. With `tess` the shader is an NGG domain shader and `ids` is unused. For NGG the primitive export is ignored and primitives are
 * assembled from the draw's own index order, which is correct for
 * pass-through primitive shaders (no amplification). A program with LDS culls
 * and compacts its group: groups of one vertex and no primitive leave it
 * nothing to cull, and the vertex comes out where the index order expects it.
 */
static bool run_vertices(DrawCtx *d, const ShaderProgram *vs,
                         const CpVertexStage *stage, uint32_t count,
                         const uint32_t *ids, uint32_t instance,
                         const TessVertex *tess, VertexOut *out,
                         uint32_t *params)
{
    bool w32 = d->st->vgt_shader_stages_en & BIT(stage->ngg ? 22 : 23);
    uint32_t lanes = w32 ? 32u : 64u;
    bool cull = stage->ngg && !tess && vs->uses_lds;
    uint32_t batch = lanes - lanes % 3u, first;
    ShaderCtx ctx = { 0 };
    VertexJob j = {
        .vs = vs, .stage = stage, .ids = ids, .instance = instance,
        .lanes = lanes, .tess = tess, .out = out, .params = params,
    };

    if (cull) {
        return run_single_vertices(d, &j, count);
    }
    vertex_ctx(d, &ctx);
    for (first = 0; first < count; first += batch) {
        if (!vertex_batch(d, &j, &ctx, NULL, first, MIN(batch, count - first))) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------ pixel output */

static float blend_factor(uint32_t f, const float s[4], const float d[4],
                          const float k[4], unsigned c)
{
    switch (f) {
    case 0: return 0.0f;
    case 1: return 1.0f;
    case 2: return s[c];
    case 3: return 1.0f - s[c];
    case 4: return s[3];
    case 5: return 1.0f - s[3];
    case 6: return d[3];
    case 7: return 1.0f - d[3];
    case 8: return d[c];
    case 9: return 1.0f - d[c];
    case 10: return c == 3u ? 1.0f : MIN(s[3], 1.0f - d[3]);
    case 13: return k[c];
    case 14: return 1.0f - k[c];
    case 19: return k[3];
    case 20: return 1.0f - k[3];
    default: return 0.0f;           /* dual-source factors unsupported */
    }
}

static float blend_combine(uint32_t fn, float s, float sf, float d, float df)
{
    switch (fn) {
    case 1: return s * sf - d * df;
    case 2: return fminf(s, d);
    case 3: return fmaxf(s, d);
    case 4: return d * df - s * sf;
    default: return s * sf + d * df;
    }
}

static bool write_color(DrawCtx *d, uint32_t mrt, uint32_t sample,
                        uint32_t x, uint32_t y, const uint32_t in[4])
{
    const CpColorTarget *rt = &d->rt_sample[mrt][sample];
    uint32_t rgba[4] = { in[0], in[1], in[2], in[3] };
    uint32_t bc = d->st->cb_blend_control[mrt];
    uint32_t mask = (d->st->cb_target_mask >> (mrt * 4u)) & 0xfu;
    uint32_t number = (rt->info >> 8) & 7u;

    if ((bc & BIT(30)) && number != 4u && number != 5u) {
        uint32_t dst_bits[4];
        float s[4], dst[4], k[4], res[4];
        uint32_t i;

        if (!prospero_surf_read_pixel(d->cp, d->vmid, rt, x, y, dst_bits)) {
            return false;
        }
        for (i = 0; i < 4u; i++) {
            s[i] = as_f32(rgba[i]);
            if (number != 7u) {             /* normalised targets clamp */
                s[i] = (s[i] > 0.0f) ? MIN(s[i], 1.0f) : 0.0f;
            }
            dst[i] = as_f32(dst_bits[i]);
            k[i] = as_f32(d->st->cb_blend_color[i]);
        }
        for (i = 0; i < 4u; i++) {
            /* separate alpha controls only apply with bit 29 */
            bool alpha = i == 3u && (bc & BIT(29));
            uint32_t sf = (bc >> (alpha ? 16 : 0)) & 0x1fu;
            uint32_t fn = (bc >> (alpha ? 21 : 5)) & 7u;
            uint32_t df = (bc >> (alpha ? 24 : 8)) & 0x1fu;
            res[i] = blend_combine(fn, s[i], blend_factor(sf, s, dst, k, i),
                                   dst[i], blend_factor(df, s, dst, k, i));
            rgba[i] = as_u32(res[i]);
        }
    }
    return prospero_surf_write_pixel(d->cp, d->vmid, rt, x, y, rgba, mask);
}

/* Expand one MRT export to four register values per SPI_SHADER_COL_FORMAT. */
static void decode_color_export(const DrawCtx *d, uint32_t mrt, uint32_t lane,
                                uint32_t rgba[4])
{
    const ShaderExports *o = d->exports;
    uint32_t fmt = (d->st->spi_shader_col_format >> (mrt * 4u)) & 0xfu;
    const uint32_t *v = o->mrt[mrt][lane];
    uint32_t i;

    rgba[0] = rgba[1] = rgba[2] = 0;
    rgba[3] = 0x3f800000u;
    if (!o->mrt_compr[mrt]) {
        if (fmt == 3u) {                /* 32_AR: GFX10 sends A second */
            if (o->mrt_en[mrt] & 1u) {
                rgba[0] = v[0];
            }
            if (o->mrt_en[mrt] & 2u) {
                rgba[3] = v[1];
            } else if (o->mrt_en[mrt] & 8u) {
                rgba[3] = v[3];
            }
            return;
        }
        for (i = 0; i < 4u; i++) {
            if (o->mrt_en[mrt] & (1u << i)) {
                rgba[i] = v[i];
            }
        }
        return;
    }
    for (i = 0; i < 4u; i++) {
        uint32_t half = (v[i / 2u] >> ((i & 1u) * 16u)) & 0xffffu;
        if (!(o->mrt_en[mrt] & (1u << i))) {
            continue;
        }
        switch (fmt) {
        case 5: rgba[i] = as_u32((float)half / 65535.0f); break;
        case 6:
            rgba[i] = as_u32(fmaxf((float)(int16_t)half / 32767.0f, -1.0f));
            break;
        case 7: rgba[i] = half; break;
        case 8: rgba[i] = (uint32_t)(int32_t)(int16_t)half; break;
        default: rgba[i] = as_u32(rdna_f16_to_f32((uint16_t)half)); break;
        }
    }
}

/* --------------------------------------------------------- depth, stencil */

static uint32_t depth_pitch(const DrawCtx *d)
{
    return d->st->db_depth_size_xy
           ? (d->st->db_depth_size_xy & 0x3fffu) + 1u : d->rt_w;
}

/* Bytes of one sample plane of a depth or stencil surface. */
static uint64_t depth_plane_bytes(const DrawCtx *d, uint32_t bytes,
                                  uint32_t sw)
{
    uint32_t height = d->st->db_depth_size_xy
        ? ((d->st->db_depth_size_xy >> 16) & 0x3fffu) + 1u : d->rt_h;
    ProsperoSurfPlane p;

    return prospero_surf_linear_plane(256, depth_pitch(d), height,
                                      depth_pitch(d), bytes, sw, &p)
           ? p.size : 0;
}

/* `plane`: bytes from one sample to the next if they do not adjoin. */
static uint64_t depth_offset(const DrawCtx *d, uint32_t sample, uint32_t x,
                             uint32_t y, uint32_t bytes, uint32_t sw,
                             uint64_t plane)
{
    uint32_t log2 = ctz32(d->samples);

    if (prospero_surf_samples_adjoin(bytes, sw, log2)) {
        return sample * bytes + prospero_surf_pixel_offset(x, y, depth_pitch(d),
                                                           bytes << log2, sw);
    }
    return sample * plane + prospero_surf_pixel_offset(x, y, depth_pitch(d),
                                                       bytes, sw);
}

static uint64_t depth_address(const DrawCtx *d, uint64_t base, uint32_t sample,
                              uint32_t x, uint32_t y, uint32_t *bytes)
{
    uint32_t fmt = d->st->db_z_info & 3u;
    uint32_t sw = (d->st->db_z_info >> 4) & 0x1fu;

    *bytes = (fmt == 1u) ? 2u : 4u;
    return base + depth_offset(d, sample, x, y, *bytes, sw, d->z_plane_bytes);
}

static bool depth_test(DrawCtx *d, uint32_t sample, uint32_t x, uint32_t y,
                       float z)
{
    uint32_t bytes, func = (d->st->db_depth_control >> 4) & 7u;
    uint64_t addr;
    uint8_t raw[4] = { 0 };
    float stored;

    if (!d->z_test || d->z_clear || !d->st->db_z_read_base) {
        return true;
    }
    addr = depth_address(d, d->st->db_z_read_base, sample, x, y, &bytes);
    if (!prospero_cp_mem_rw(d->cp, d->vmid, addr, raw, bytes, false)) {
        return true;
    }
    stored = bytes == 2u ? (float)lduw_le_p(raw) / 65535.0f
                         : as_f32(ldl_le_p(raw));
    return depth_compare(func, z, stored);
}

static bool depth_store(DrawCtx *d, uint32_t sample, uint32_t x, uint32_t y,
                        float z)
{
    uint32_t bytes;
    uint64_t addr;
    uint8_t raw[4];

    if (!d->z_write || !d->st->db_z_write_base) {
        return true;
    }
    addr = depth_address(d, d->st->db_z_write_base, sample, x, y, &bytes);
    z = (z > 0.0f) ? MIN(z, 1.0f) : 0.0f;
    if (bytes == 2u) {
        stw_le_p(raw, (uint16_t)(z * 65535.0f + 0.5f));
    } else {
        stl_le_p(raw, as_u32(z));
    }
    return prospero_cp_mem_rw(d->cp, d->vmid, addr, raw, bytes, true);
}

/* DB_STENCIL_CONTROL operation applied to a stored value. */
static uint8_t stencil_op(uint32_t op, uint8_t old, uint32_t refmask)
{
    uint32_t test = refmask & 0xffu, value = refmask >> 24;

    switch (op) {
    case 1: return 0;
    case 2: return 0xff;
    case 3: return (uint8_t)test;
    case 4: return (uint8_t)value;
    case 5: return (uint8_t)MIN(old + value, 255u);
    case 6: return (uint8_t)(old > value ? old - value : 0);
    case 7: return (uint8_t)~old;
    case 8: return (uint8_t)(old + value);
    case 9: return (uint8_t)(old - value);
    case 10: return (uint8_t)(old & value);
    case 11: return (uint8_t)(old | value);
    case 12: return (uint8_t)(old ^ value);
    case 13: return (uint8_t)~(old & value);
    case 14: return (uint8_t)~(old | value);
    case 15: return (uint8_t)~(old ^ value);
    default: return old;
    }
}

/*
 * Stencil test, depth test and both updates for one sample, in hardware order.
 * `retest_z` is false when the depth test already ran before shading.
 * *passed says whether the sample survives; returns false on a fault.
 */
static bool depth_stencil_sample(DrawCtx *d, uint32_t sample, uint32_t x,
                                 uint32_t y, float z, bool retest_z,
                                 bool *passed)
{
    const CpPipelineState *st = d->st;
    uint32_t dc = st->db_depth_control;
    bool back = !d->front && (dc & BIT(7));
    uint32_t refmask = back ? st->db_stencil_refmask_bf
                            : st->db_stencil_refmask;
    uint32_t ops = back ? st->db_stencil_control >> 12
                        : st->db_stencil_control;
    uint32_t func = (dc >> (back ? 20 : 8)) & 7u;
    uint32_t sw = (st->db_stencil_info >> 4) & 0x1fu;
    uint32_t op = 0, mask = (refmask >> 8) & 0xffu;
    uint32_t wrmask = (refmask >> 16) & 0xffu;
    uint64_t off;
    uint8_t old = 0, value;
    bool s_pass;

    *passed = true;
    if (!d->s_test && !d->s_clear) {
        *passed = !retest_z || depth_test(d, sample, x, y, z);
        return !*passed || depth_store(d, sample, x, y, z);
    }
    off = depth_offset(d, sample, x, y, 1, sw, d->s_plane_bytes);
    if (d->s_clear) {
        value = (uint8_t)st->db_stencil_clear;
        return prospero_cp_mem_rw(d->cp, d->vmid,
                                  st->db_stencil_write_base + off, &value, 1,
                                  true) &&
               depth_store(d, sample, x, y, z);
    }
    if (!prospero_cp_mem_rw(d->cp, d->vmid, st->db_stencil_read_base + off,
                            &old, 1, false)) {
        return false;
    }
    s_pass = depth_compare(func, (float)(refmask & mask), (float)(old & mask));
    if (!s_pass) {
        op = ops & 0xfu;                            /* STENCILFAIL */
        *passed = false;
    } else if (!depth_test(d, sample, x, y, z)) {
        op = (ops >> 8) & 0xfu;                     /* STENCILZFAIL */
        *passed = false;
    } else {
        op = (ops >> 4) & 0xfu;                     /* STENCILZPASS */
    }
    value = (uint8_t)((old & ~wrmask) | (stencil_op(op, old, refmask) &
                                         wrmask));
    if (value != old && st->db_stencil_write_base &&
        !prospero_cp_mem_rw(d->cp, d->vmid, st->db_stencil_write_base + off,
                            &value, 1, true)) {
        return false;
    }
    return !*passed || depth_store(d, sample, x, y, z);
}

/* ------------------------------------------------------------- pixel waves */

static void load_pixel_inputs(DrawCtx *d, Wave *w, uint32_t lane)
{
    uint32_t addr = d->st->spi_ps_input_addr ? d->st->spi_ps_input_addr
                                             : d->st->spi_ps_input_ena;
    uint32_t bit, reg = 0;

    for (bit = 0; bit < 16u; bit++) {
        float v[3] = { 0.0f, 0.0f, 0.0f };
        uint32_t n = 1, i, raw = 0;
        bool is_raw = false;

        if (!(addr & (1u << bit))) {
            continue;
        }
        switch (bit) {
        case 0: case 1: case 2:             /* perspective I/J */
            v[0] = d->bary[lane][0];
            v[1] = d->bary[lane][1];
            n = 2;
            break;
        case 3:                             /* pull model: I/W, J/W, 1/W */
            v[0] = d->bary[lane][0] * d->inv_w[lane];
            v[1] = d->bary[lane][1] * d->inv_w[lane];
            v[2] = d->inv_w[lane];
            n = 3;
            break;
        case 4: case 5: case 6:             /* linear I/J */
            v[0] = d->lbary[lane][0];
            v[1] = d->lbary[lane][1];
            n = 2;
            break;
        case 8: v[0] = (float)d->px[lane] + 0.5f; break;
        case 9: v[0] = (float)d->py[lane] + 0.5f; break;
        case 10: v[0] = d->pz[lane]; break;
        case 11: v[0] = 1.0f / d->inv_w[lane]; break;
        case 12: v[0] = d->front ? 1.0f : -1.0f; break;
        case 14:                            /* sample coverage */
            raw = d->cover[lane];
            is_raw = true;
            break;
        case 15:
            raw = ((uint32_t)d->py[lane] << 16) | d->px[lane];
            is_raw = true;
            break;
        default:
            break;
        }
        for (i = 0; i < n; i++) {
            w->vgpr[(reg + i) & 255u][lane] = is_raw ? raw : as_u32(v[i]);
        }
        reg += n;
    }
}

/*
 * Depth and stencil tests of one pixel and their updates; `exported` says
 * whether its shader wrote the depth. *survivors: the samples that pass.
 */
static bool test_pixel(DrawCtx *d, uint32_t lane, bool exported, bool late,
                       uint32_t *survivors)
{
    uint32_t x = d->px[lane], y = d->py[lane], sample;

    *survivors = 0;
    for (sample = 0; sample < d->samples; sample++) {
        float z = exported && !d->z_clear ? as_f32(d->exports->depth[lane])
                                          : d->sz[lane][sample];
        bool ok = false;

        if (!((d->cover[lane] >> sample) & 1u)) {
            continue;
        }
        if (!depth_stencil_sample(d, sample, x, y, z, late, &ok)) {
            snprintf(d->err, d->err_len, "depth/stencil fault (%u,%u)", x, y);
            return false;
        }
        *survivors |= (uint32_t)ok << sample;
    }
    return true;
}

/*
 * Must a pixel that fails the stencil test not be shaded? DB_SHADER_CONTROL:
 * no Z, stencil or mask export and no kill, and Z_ORDER is not LATE_Z unless
 * DEPTH_BEFORE_SHADER is set. Only a shader that stores can tell.
 */
static bool stencil_is_early(const DrawCtx *d)
{
    uint32_t control = d->st->db_shader_control;

    return d->s_test && !(control & 0x147u) &&
           (control & (3u << 4 | 1u << 12));
}

static bool flush_pixels(DrawCtx *d)
{
    const CpPipelineState *st = d->st;
    uint32_t lane, mrt, count = d->n, early[WAVE_MAX];
    uint64_t live;
    ShaderExports *o = d->exports;
    /* Its own part of LDS, where compilers put VGPRs they have no room for */
    g_autofree uint8_t *lds = d->ps && d->ps->uses_lds ? g_malloc(LDS_MAX_BYTES)
                                                      : NULL;
    ShaderCtx ctx = { 0 };
    bool tested = d->ps && stencil_is_early(d);

    if (!count) {
        return true;
    }
    d->n = 0;
    live = count >= 64u ? ~0ULL : (1ULL << count) - 1u;
    memset(o->mrt_lanes, 0, sizeof(o->mrt_lanes));
    o->depth_lanes = 0;
    o->done_lanes = 0;
    o->done_seen = false;

    if (d->ps) {
        Wave *w = d->wave;
        wave_init(w, d->ps, d->wave_size, count);
        w->exec = 0;
        for (lane = 0; lane < count; lane++) {
            if (tested && !test_pixel(d, lane, false, true, &early[lane])) {
                return false;
            }
            if (tested ? early[lane] : d->cover[lane]) {
                w->exec |= 1ULL << lane;    /* helper lanes wait for S_WQM */
            }
        }
        memcpy(w->sgpr, st->ps_user_data,
               user_sgpr_count(st->ps_rsrc2, CP_GFX_USER_DATA) * 4u);
        for (lane = 0; lane < count; lane++) {
            load_pixel_inputs(d, w, lane);
        }
        ctx.cp = d->cp;
        ctx.vmid = d->vmid;
        ctx.interp = (const uint32_t (*)[WAVE_MAX][4])d->interp;
        ctx.vert = (const uint32_t (*)[WAVE_MAX][4])d->vert;
        for (lane = 0; lane < 32u; lane++) {
            uint32_t cntl = st->spi_ps_input_cntl[lane];

            if (rdna_param_per_vertex(cntl) && (cntl & 0x1fu) < d->nparams) {
                ctx.per_vertex |= 1u << lane;
            }
        }
        ctx.out = o;
        ctx.err = d->err;
        ctx.err_len = d->err_len;
        ctx.probe = d->probe;
        if (unlikely(ctx.probe)) {
            ctx.probe->waves++;
            ctx.probe->covered += ctpop64(w->exec);
        }
        if (lds) {
            memset(lds, 0, LDS_MAX_BYTES);
            ctx.lds = lds;
            ctx.lds_size = LDS_MAX_BYTES;
        }
        if (run_wave(&ctx, d->ps, w) == WAVE_ERROR) {
            if (ctx.probe) {
                ctx.probe->wave_error = true;
            }
            return false;
        }
        if (o->done_seen) {
            live &= o->done_lanes;          /* killed pixels drop out */
        }
    }
    for (lane = 0; lane < count; lane++) {
        uint32_t x = d->px[lane], y = d->py[lane];
        bool exported = (o->depth_lanes >> lane) & 1u;
        bool late = exported || (st->db_shader_control & 1u) || d->s_test;
        uint32_t sample, survivors;

        if (!((live >> lane) & 1u)) {
            if (unlikely(d->probe) && d->cover[lane]) {
                d->probe->killed++;
            }
            continue;
        }
        if (tested) {
            survivors = early[lane];
        } else if (!test_pixel(d, lane, exported, late, &survivors)) {
            return false;
        }
        if (!survivors) {
            continue;
        }
        if (unlikely(d->probe)) {
            d->probe->passed++;
        }
        if (!(st->db_count_control & 1u)) {     /* ZPASS_INCREMENT_DISABLE */
            d->zpass += ctpop32(survivors);
        }
        for (mrt = 0; mrt < 8u; mrt++) {
            uint32_t rgba[4];
            if (!(d->color_mask & (1u << mrt)) ||
                !((o->mrt_lanes[mrt] >> lane) & 1u)) {
                continue;
            }
            decode_color_export(d, mrt, lane, rgba);
            for (sample = 0; sample < d->cb_samples[mrt]; sample++) {
                /* A single-sample target takes any surviving sample. */
                if (d->cb_samples[mrt] > 1u &&
                    !((survivors >> sample) & 1u)) {
                    continue;
                }
                if (!write_color(d, mrt, sample, x, y, rgba)) {
                    snprintf(d->err, d->err_len, "CB%u write fault (%u,%u)",
                             mrt, x, y);
                    return false;
                }
                if (unlikely(d->probe)) {
                    d->probe->writes++;
                }
            }
        }
    }
    return true;
}

/* -------------------------------------------------------------- rasteriser */

typedef struct ScreenVertex {
    float x, y, z, inv_w;
    const uint32_t *param;      /* nparams * 4 */
} ScreenVertex;

static bool to_screen(const DrawCtx *d, const VertexOut *v,
                      const uint32_t *param, ScreenVertex *s)
{
    const CpPipelineState *st = d->st;
    uint32_t vte = st->pa_cl_vte_cntl;
    float scale[3], off[3], ndc[3];
    bool have_vport = st->vport[0] || st->vport[2];
    unsigned i;

    if (!v->valid || !(v->pos[3] > 0.0f)) {
        return false;           /* no near-plane clipping */
    }
    s->inv_w = 1.0f / v->pos[3];
    s->param = param;
    ndc[0] = (vte & BIT(8)) ? v->pos[0] : v->pos[0] * s->inv_w;
    ndc[1] = (vte & BIT(8)) ? v->pos[1] : v->pos[1] * s->inv_w;
    ndc[2] = (vte & BIT(9)) ? v->pos[2] : v->pos[2] * s->inv_w;
    for (i = 0; i < 3u; i++) {
        scale[i] = as_f32(st->vport[i * 2u]);
        off[i] = as_f32(st->vport[i * 2u + 1u]);
        if (vte & 0x3fu) {
            if (!(vte & BIT(i * 2u))) {
                scale[i] = 1.0f;
            }
            if (!(vte & BIT(i * 2u + 1u))) {
                off[i] = 0.0f;
            }
        } else if (vte) {                   /* screen-space positions */
            scale[i] = 1.0f;
            off[i] = 0.0f;
        } else if (!have_vport) {           /* transform never programmed */
            scale[i] = i == 0u ? d->rt_w * 0.5f
                       : i == 1u ? d->rt_h * -0.5f : 1.0f;
            off[i] = i == 0u ? d->rt_w * 0.5f
                     : i == 1u ? d->rt_h * 0.5f : 0.0f;
        }
    }
    s->x = ndc[0] * scale[0] + off[0];
    s->y = ndc[1] * scale[1] + off[1];
    s->z = ndc[2] * scale[2] + off[2];
    return isfinite(s->x) && isfinite(s->y);
}

static float edge(const ScreenVertex *a, const ScreenVertex *b,
                  float px, float py)
{
    return (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
}

/* Top-left fill rule for positive-area (clockwise, y-down) triangles. */
static bool owns_edge(const ScreenVertex *a, const ScreenVertex *b)
{
    return (a->y == b->y && b->x > a->x) || b->y < a->y;
}

static void queue_attributes(DrawCtx *d, const ScreenVertex *const v[3],
                             const uint32_t *provoking, const float w[3],
                             uint32_t lane, bool swapped)
{
    uint32_t a, c, i;

    for (a = 0; a < 32u; a++) {
        uint32_t cntl = d->st->spi_ps_input_cntl[a];
        uint32_t src = cntl & 0x1fu;
        bool use_default = (cntl & BIT(5)) || src >= d->nparams;
        bool flat = cntl & BIT(10);
        bool raw = rdna_param_per_vertex(cntl) && src < d->nparams;

        for (c = 0; c < 4u; c++) {
            if (use_default) {
                uint32_t def = (cntl >> 8) & 3u;
                bool one = (c < 3u) ? (def & 2u) : (def & 1u);
                d->interp[a][lane][c] = d->flat[a][lane][c] =
                    one ? 0x3f800000u : 0;
            } else {
                d->flat[a][lane][c] = provoking[src * 4u + c];
            }
            /* P10 and P20 follow the order the primitive was assembled in. */
            for (i = 0; i < 3u; i++) {
                uint32_t at = swapped && i ? 3u - i : i;

                d->vert[i * 32u + a][lane][c] = !raw && (use_default || flat)
                    ? d->flat[a][lane][c] : v[at]->param[src * 4u + c];
            }
            if (use_default) {
                continue;
            }
            if (flat) {
                d->interp[a][lane][c] = d->flat[a][lane][c];
            } else {
                float sum = 0.0f;
                for (i = 0; i < 3u; i++) {
                    sum += w[i] * as_f32(v[i]->param[src * 4u + c]);
                }
                d->interp[a][lane][c] = as_u32(sum);
            }
        }
    }
}

/* Standard sample positions; programmable locations are not modelled. */
static const float sample_pos[4][8][2] = {
    { { 0.5f, 0.5f } },
    { { 0.75f, 0.75f }, { 0.25f, 0.25f } },
    { { 0.375f, 0.125f }, { 0.875f, 0.375f },
      { 0.125f, 0.625f }, { 0.625f, 0.875f } },
    { { 0.5625f, 0.3125f }, { 0.4375f, 0.6875f },
      { 0.8125f, 0.5625f }, { 0.3125f, 0.1875f },
      { 0.1875f, 0.8125f }, { 0.0625f, 0.4375f },
      { 0.6875f, 0.9375f }, { 0.9375f, 0.0625f } },
};

/*
 * Threads share a draw by tiles of 16x16 pixels: that is the largest area of
 * the 256 bytes one DCC key covers, so that no two write to the same block.
 */
#define PART_LOG2 4u

static bool raster_primitive(DrawCtx *d, ScreenVertex v0, ScreenVertex v1,
                             ScreenVertex v2, const uint32_t *provoking,
                             bool rect)
{
    ScreenVertex tmp;
    const ScreenVertex *v[3] = { &v0, &v1, &v2 };
    uint32_t su = d->st->pa_su_sc_mode_cntl;
    uint32_t pattern = ctz32(d->samples);
    float area = edge(&v0, &v1, v2.x, v2.y);
    bool swapped = false;
    float minx, miny, maxx, maxy, clear_z = as_f32(d->st->db_depth_clear);
    uint32_t x0, y0, x1, y1, x, y;

    if (area == 0.0f || !isfinite(area)) {
        return true;
    }
    /* FACE (bit 2): 0 = counter-clockwise is front facing. */
    d->front = (su & BIT(2)) ? area > 0.0f : area < 0.0f;
    if (!rect && (((su & BIT(0)) && d->front) ||
                  ((su & BIT(1)) && !d->front))) {
        return true;
    }
    if (area < 0.0f) {
        tmp = v1;
        v1 = v2;
        v2 = tmp;
        area = -area;
        swapped = true;
    }
    minx = fminf(v0.x, fminf(v1.x, v2.x));
    maxx = fmaxf(v0.x, fmaxf(v1.x, v2.x));
    miny = fminf(v0.y, fminf(v1.y, v2.y));
    maxy = fmaxf(v0.y, fmaxf(v1.y, v2.y));
    x0 = (uint32_t)fmaxf((float)d->sx0, floorf(minx));
    y0 = (uint32_t)fmaxf((float)d->sy0, floorf(miny));
    x1 = (uint32_t)fmaxf(0.0f, fminf((float)d->sx1, ceilf(maxx)));
    y1 = (uint32_t)fmaxf(0.0f, fminf((float)d->sy1, ceilf(maxy)));
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    d->pixels += (uint64_t)(x1 - x0) * (y1 - y0);
    if (d->estimate) {
        return true;
    }
    if (d->pixels > MAX_RASTER_PIXELS) {
        snprintf(d->err, d->err_len, "draw exceeds the raster pixel cap");
        return false;
    }
    /*
     * Pixel waves are built from aligned 2x2 quads, as on hardware: DPP
     * quad_perm and implicit derivatives read the other lanes of a quad.
     * Uncovered pixels of a partly covered quad become helper lanes
     * (cover 0): they get extrapolated inputs, start outside EXEC (S_WQM
     * re-enables them) and never write.
     */
    for (y = y0 & ~1u; y < y1; y += 2) {
        for (x = x0 & ~1u; x < x1; x += 2) {
            bool early = !(d->st->db_shader_control & 1u) && !d->s_test;
            uint32_t q, qcover[4] = { 0, 0, 0, 0 }, any = 0, ref = 4;
            float ql[4][3], qinv[4], qsz[4][8];

            if (d->parts > 1u && ((x >> PART_LOG2) + (y >> PART_LOG2) * 5u) %
                                 d->parts != d->part) {
                x |= (1u << PART_LOG2) - 2u;    /* the next tile */
                continue;
            }
            for (q = 0; q < 4u; q++) {
                uint32_t px = x + (q & 1u), py = y + (q >> 1);
                float cx = (float)px + 0.5f, cy = (float)py + 0.5f;
                uint32_t sample, cover = 0;

                memset(qsz[q], 0, sizeof(qsz[q]));
                ql[q][0] = edge(&v1, &v2, cx, cy) / area;
                ql[q][1] = edge(&v2, &v0, cx, cy) / area;
                ql[q][2] = edge(&v0, &v1, cx, cy) / area;
                qinv[q] = ql[q][0] * v0.inv_w + ql[q][1] * v1.inv_w +
                          ql[q][2] * v2.inv_w;
                if (px < x0 || px >= x1 || py < y0 || py >= y1) {
                    continue;
                }
                for (sample = 0; sample < d->samples; sample++) {
                    float sx = (float)px + sample_pos[pattern][sample][0];
                    float sy = (float)py + sample_pos[pattern][sample][1];
                    float e0 = edge(&v1, &v2, sx, sy);
                    float e1 = edge(&v2, &v0, sx, sy);
                    float e2 = edge(&v0, &v1, sx, sy);

                    if (rect) {
                        if (sx < minx || sx >= maxx || sy < miny || sy >= maxy) {
                            continue;
                        }
                    } else if (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f ||
                               (e0 == 0.0f && !owns_edge(&v1, &v2)) ||
                               (e1 == 0.0f && !owns_edge(&v2, &v0)) ||
                               (e2 == 0.0f && !owns_edge(&v0, &v1))) {
                        continue;
                    }
                    qsz[q][sample] = d->z_clear ? clear_z
                        : (e0 * v0.z + e1 * v1.z + e2 * v2.z) / area;
                    if (early && !depth_test(d, sample, px, py, qsz[q][sample])) {
                        continue;
                    }
                    cover |= 1u << sample;
                }
                if (qinv[q] == 0.0f || !isfinite(qinv[q])) {
                    cover = 0;
                }
                qcover[q] = cover;
                any |= cover;
                if (cover && ref == 4u) {
                    ref = q;
                }
            }
            if (!any) {
                continue;
            }
            if (d->n + 4u > d->wave_size && !flush_pixels(d)) {
                return false;
            }
            for (q = 0; q < 4u; q++) {
                float w[3], *l = ql[q], inv_w = qinv[q];
                uint32_t lane = d->n++;

                if (inv_w == 0.0f || !isfinite(inv_w)) {
                    l = ql[ref];            /* degenerate helper: reuse a live lane */
                    inv_w = qinv[ref];
                }
                w[0] = l[0] * v0.inv_w / inv_w;
                w[1] = l[1] * v1.inv_w / inv_w;
                w[2] = l[2] * v2.inv_w / inv_w;
                d->px[lane] = (uint16_t)(x + (q & 1u));
                d->py[lane] = (uint16_t)(y + (q >> 1));
                d->cover[lane] = (uint8_t)qcover[q];
                d->pz[lane] = d->z_clear ? clear_z
                              : l[0] * v0.z + l[1] * v1.z + l[2] * v2.z;
                memcpy(d->sz[lane], qsz[q], sizeof(qsz[q][0]) * d->samples);
                /* I and J weigh the second and third assembled vertex */
                d->bary[lane][0] = w[swapped ? 2 : 1];
                d->bary[lane][1] = w[swapped ? 1 : 2];
                d->lbary[lane][0] = l[swapped ? 2 : 1];
                d->lbary[lane][1] = l[swapped ? 1 : 2];
                d->inv_w[lane] = inv_w;
                if (d->ps) {
                    queue_attributes(d, v, provoking, w, lane, swapped);
                }
            }
            if (d->n == d->wave_size && !flush_pixels(d)) {
                return false;
            }
        }
    }
    /* Flush per primitive so overlapping primitives blend in order. */
    return flush_pixels(d);
}

/* `prov` is the vertex whose values flat attributes take. */
static bool assemble(DrawCtx *d, const VertexOut *out, const uint32_t *params,
                     uint32_t count, uint32_t a, uint32_t b, uint32_t c,
                     uint32_t prov, bool rect)
{
    ScreenVertex s[3];
    uint32_t idx[3] = { a, b, c }, i;

    for (i = 0; i < 3u; i++) {
        if (idx[i] >= count ||
            !to_screen(d, &out[idx[i]],
                       params + (size_t)idx[i] * d->nparams * 4u, &s[i])) {
            return true;        /* culled / unexported vertex */
        }
    }
    if (prov >= count) {
        return true;
    }
    return raster_primitive(d, s[0], s[1], s[2],
                            params + (size_t)prov * d->nparams * 4u, rect);
}

/* ------------------------------------------------------------ tessellation */

#define TESS_PATCH_VERTS 32768u

/*
 * Merged LS-HS, fixed-function tessellation, then the domain shader as an NGG
 * stage, one threadgroup at a time. Patches per group are limited to what one
 * wave holds, so both ring offsets are always zero. The SGPR/VGPR inputs follow
 * the open-source GFX10 driver ABI and agree with a quad patch program of RE3:
 * its LS part ends with a jump to s[6:7], the HS part finds its tables through
 * s[0:1] and stores the factors at offset s4 of a buffer from there. RE3's
 * VGT_TF_MEMORY_BASE has never been seen written, so that buffer stands in.
 */
static bool draw_tessellated(DrawCtx *d, uint64_t stage_addr,
                             const CpVertexStage *domain,
                             const uint32_t *ids, uint32_t index_count,
                             uint32_t instances)
{
    const CpPipelineState *st = d->st;
    uint32_t num_patches = st->vgt_ls_hs_config & 0xffu;
    uint32_t in_cp = (st->vgt_ls_hs_config >> 8) & 0x3fu;
    uint32_t out_cp = (st->vgt_ls_hs_config >> 14) & 0x3fu;
    uint32_t type = st->vgt_tf_param & 3u;
    uint32_t partitioning = (st->vgt_tf_param >> 2) & 7u;
    uint32_t topology = (st->vgt_tf_param >> 5) & 7u;
    uint32_t lanes = (st->vgt_shader_stages_en & BIT(21)) ? 32u : 64u;
    uint32_t stride = type == PROSPERO_TESS_TRIANGLE ? 4u : 6u;
    g_autofree uint8_t *lds = NULL;
    g_autofree float (*uv)[2] = NULL;
    uint64_t total = 0;
    uint32_t per_wave, patches, inst, first;

    if (!st->ls_pgm_addr || !domain->ngg ||
        !in_cp || !out_cp || in_cp > 32u || out_cp > 32u ||
        (type != PROSPERO_TESS_TRIANGLE && type != PROSPERO_TESS_QUAD) ||
        partitioning > PROSPERO_TESS_POW2 || topology < 2u || topology > 3u) {
        snprintf(d->err, d->err_len, "unsupported tessellation setup "
                 "(LS_HS=0x%x TF_PARAM=0x%x stages=0x%x)",
                 st->vgt_ls_hs_config, st->vgt_tf_param,
                 st->vgt_shader_stages_en);
        return false;
    }
    per_wave = MAX(1u, MIN(MAX(1u, num_patches), lanes / MAX(in_cp, out_cp)));
    patches = index_count / in_cp;
    lds = g_malloc0(LDS_MAX_BYTES);
    uv = g_malloc(sizeof(*uv) * TESS_PATCH_VERTS);

    for (inst = 0; inst < instances; inst++) {
        for (first = 0; first < patches; first += per_wave) {
            uint32_t n = MIN(per_wave, patches - first);
            uint32_t ls_count = n * in_cp, hs_count = n * out_cp;
            g_autoptr(GArray) verts = g_array_new(false, false,
                                                  sizeof(TessVertex));
            g_autofree VertexOut *out = NULL;
            g_autofree uint32_t *params = NULL;
            const ShaderProgram *hs, *part, *ds;
            uint64_t tf_base = 0;
            ShaderCtx ctx = { 0 };
            Wave *w = d->wave;
            WaveStop stop;
            uint32_t lane, p, i;

            hs = get_program(d->cp, d->vmid, stage_addr, d->err, d->err_len);
            if (!hs) {
                return false;
            }
            part = NULL;
            if (st->hs_pgm_addr && st->hs_pgm_addr != stage_addr) {
                part = get_program(d->cp, d->vmid, st->hs_pgm_addr, d->err,
                                   d->err_len);
                if (!part) {
                    return false;
                }
            }
            wave_init(w, part && part->nvgprs > hs->nvgprs ? part : hs, lanes,
                      MAX(ls_count, hs_count));
            w->sgpr[0] = (uint32_t)st->hs_table_addr;
            w->sgpr[1] = (uint32_t)(st->hs_table_addr >> 32);
            w->sgpr[6] = (uint32_t)st->hs_pgm_addr;
            w->sgpr[7] = (uint32_t)(st->hs_pgm_addr >> 32);
            memcpy(&w->sgpr[8], st->hs_user_data,
                   user_sgpr_count(st->hs_rsrc2, CP_GFX_USER_DATA) * 4u);
            w->sgpr[3] = ls_count | (hs_count << 8);    /* merged wave info */
            for (lane = 0; lane < hs_count; lane++) {
                w->vgpr[0][lane] = first + lane / out_cp;   /* patch ID */
                w->vgpr[1][lane] = (lane / out_cp) |
                                   ((lane % out_cp) << 8);
            }
            for (lane = 0; lane < ls_count; lane++) {
                w->vgpr[2][lane] = ids[first * in_cp + lane];
                w->vgpr[3][lane] = lane;
                w->vgpr[5][lane] = inst;
            }
            memset(lds, 0, LDS_MAX_BYTES);
            memset(d->exports, 0, sizeof(*d->exports));
            ctx.cp = d->cp;
            ctx.vmid = d->vmid;
            ctx.lds = lds;
            ctx.lds_size = LDS_MAX_BYTES;
            ctx.out = d->exports;
            ctx.err = d->err;
            ctx.err_len = d->err_len;
            ctx.jump = part ? st->hs_pgm_addr : 0;
            ctx.tf_base = st->vgt_tf_memory_base ? NULL : &tf_base;
            do {
                stop = run_wave(&ctx, hs, w);
                if (stop == WAVE_ERROR) {
                    return false;
                }
                if (stop == WAVE_JUMP) {
                    hs = part;
                    w->next = 0;
                    ctx.jump = 0;
                }
            } while (stop != WAVE_END);
            for (i = 0; !st->vgt_tf_memory_base && i < hs->ninsns; i++) {
                if (rdna_writes_sgpr(&hs->insns[i], HS_TF_SGPR)) {
                    tf_base = 0;            /* s4 is no longer the offset */
                }
            }
            tf_base = st->vgt_tf_memory_base ? st->vgt_tf_memory_base : tf_base;
            if (!tf_base) {
                snprintf(d->err, d->err_len, "no tessellation factor memory "
                         "(HS 0x%" PRIx64 ")", hs->addr);
                return false;
            }

            for (p = 0; p < n; p++) {
                float factor[6] = { 0 };
                int count, k;

                if (!prospero_cp_mem_rw(d->cp, d->vmid,
                                        tf_base + (uint64_t)p * stride * 4u,
                                        factor, stride * 4u, false)) {
                    snprintf(d->err, d->err_len, "tess factor read fault");
                    return false;
                }
                count = prospero_tessellate(
                    type, partitioning, factor,
                    factor + (type == PROSPERO_TESS_TRIANGLE ? 3 : 4),
                    topology == 2u, uv, TESS_PATCH_VERTS);
                if (count < 0) {
                    snprintf(d->err, d->err_len, "tessellator overflow");
                    return false;
                }
                for (k = 0; k < count; k++) {
                    TessVertex t = { uv[k][0], uv[k][1], p, first + p };
                    g_array_append_val(verts, t);
                }
            }
            total += verts->len;
            if (total > MAX_DRAW_VERTS) {
                snprintf(d->err, d->err_len,
                         "tessellated draw exceeds vertex cap");
                return false;
            }
            if (!verts->len) {
                continue;
            }
            ds = get_program(d->cp, d->vmid, domain->pgm_addr, d->err,
                             d->err_len);
            if (!ds) {
                return false;
            }
            out = g_new0(VertexOut, verts->len);
            params = g_new0(uint32_t, (size_t)verts->len * d->nparams * 4u);
            if (!run_vertices(d, ds, domain, verts->len, NULL, inst,
                              (const TessVertex *)verts->data, out, params)) {
                return false;
            }
            /* The PS program may have been recycled by the fetches above. */
            if (prospero_cp_ps_addr(st)) {
                d->ps = get_program(d->cp, d->vmid, st->ps_pgm_addr, d->err,
                                    d->err_len);
                if (!d->ps) {
                    return false;
                }
            }
            for (i = 0; i + 2u < verts->len; i += 3u) {
                if (!assemble(d, out, params, verts->len, i, i + 1u, i + 2u,
                              i, false)) {
                    return false;
                }
            }
        }
    }
    return true;
}

/* --------------------------------------------------------------- fast clear */

static bool resolve_fast_clears(ProsperoGpuCp *cp, uint8_t vmid,
                                const CpPipelineState *st, char *err,
                                size_t err_len)
{
    uint32_t mrt;

    for (mrt = 0; mrt < 8u; mrt++) {
        const CpColorTarget *rt = &st->cb[mrt];
        uint32_t w, h, x0, y0, x1, y1, x, y, s;

        if (!rt->base || !((st->cb_target_mask >> (mrt * 4u)) & 0xfu)) {
            continue;
        }
        prospero_cp_cb_extent(st, mrt, &w, &h);
        if (!prospero_cp_scissor(st, w, h, &x0, &y0, &x1, &y1)) {
            continue;
        }
        for (s = 0; s < prospero_surf_cb_samples(rt); s++) {
            CpColorTarget plane;

            if (!prospero_surf_cb_sample(rt, (rt->attrib2 & 0x3fffu) + 1u, s,
                                         &plane)) {
                break;
            }
            for (y = y0; y < y1; y++) {
                for (x = x0; x < x1; x++) {
                    if (!prospero_surf_resolve_clear(cp, vmid, &plane, x, y)) {
                        snprintf(err, err_len,
                                 "CB%u fast-clear resolve fault", mrt);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

/* CB_COLOR_CONTROL.MODE = RESOLVE: average CB0's samples into CB1. */
static bool resolve_msaa(ProsperoGpuCp *cp, uint8_t vmid,
                         const CpPipelineState *st, char *err, size_t err_len)
{
    const CpColorTarget *src = &st->cb[0], *dst = &st->cb[1];
    uint32_t number = (src->info >> 8) & 7u;
    uint32_t samples = prospero_surf_cb_samples(src);
    uint32_t w, h, x0, y0, x1, y1, x, y, s, i;
    CpColorTarget planes[8];

    if (!src->base || !dst->base || !prospero_surf_cb_supported(src) ||
        !prospero_surf_cb_supported(dst)) {
        snprintf(err, err_len, "MSAA resolve with an unsupported target");
        return false;
    }
    if (number == 4u || number == 5u) {
        samples = 1;                            /* integers take sample 0 */
    }
    for (s = 0; s < samples; s++) {
        if (!prospero_surf_cb_sample(src, (src->attrib2 & 0x3fffu) + 1u, s,
                                     &planes[s])) {
            snprintf(err, err_len, "MSAA resolve source layout");
            return false;
        }
    }
    prospero_cp_cb_extent(st, 1, &w, &h);
    if (!prospero_cp_scissor(st, w, h, &x0, &y0, &x1, &y1)) {
        return true;
    }
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            uint32_t rgba[4] = { 0 }, texel[4];
            float sum[4] = { 0 };

            for (s = 0; s < samples; s++) {
                if (!prospero_surf_read_pixel(cp, vmid, &planes[s], x, y,
                                              texel)) {
                    snprintf(err, err_len, "MSAA resolve read fault");
                    return false;
                }
                for (i = 0; i < 4u; i++) {
                    rgba[i] = texel[i];
                    sum[i] += as_f32(texel[i]);
                }
            }
            if (samples > 1u) {
                for (i = 0; i < 4u; i++) {
                    rgba[i] = as_u32(sum[i] / (float)samples);
                }
            }
            if (!prospero_surf_write_pixel(cp, vmid, dst, x, y, rgba, 0xfu)) {
                snprintf(err, err_len, "MSAA resolve write fault");
                return false;
            }
        }
    }
    return true;
}

static void warn_skipped_draw(const char *why)
{
    static unsigned warned;

    if (warned < 16u) {
        warned++;
        qemu_log_mask(LOG_UNIMP, "prospero-gpu: DRAW skipped: %s\n", why);
    }
}

/* The primitives of vertices [from, to), which no restart index divides. */
static bool assemble_run(DrawCtx *d, VertexOut *out, uint32_t *params,
                         uint32_t count, uint32_t prim, bool last,
                         uint32_t from, uint32_t to)
{
    bool ok = true;
    uint32_t i;

    switch (prim) {
    case 4:                                     /* triangle list */
    case 17:                                    /* rect list */
        for (i = from; ok && i + 2u < to; i += 3u) {
            ok = assemble(d, out, params, count, i, i + 1u, i + 2u,
                          last ? i + 2u : i, prim == 17u);
        }
        break;
    case 5:                                     /* triangle fan */
        for (i = from + 1u; ok && i + 1u < to; i++) {
            ok = assemble(d, out, params, count, i, i + 1u, from,
                          last ? i + 1u : i, false);
        }
        break;
    case 6:                                     /* triangle strip */
        for (i = from; ok && i + 2u < to; i++) {
            uint32_t odd = (i - from) & 1u;

            ok = assemble(d, out, params, count, i, i + 1u + odd,
                          i + 2u - odd, last ? i + 2u : i, false);
        }
        break;
    default:                                    /* quad list */
        for (i = from; ok && i + 3u < to; i += 4u) {
            uint32_t prov = last ? i + 3u : i;

            ok = assemble(d, out, params, count, i, i + 1u, i + 2u, prov,
                          false) &&
                 assemble(d, out, params, count, i, i + 2u, i + 3u, prov,
                          false);
        }
        break;
    }
    return ok;
}

/* The primitives of one instance, whose vertices are done. */
typedef struct DrawJob {
    VertexOut *out;
    uint32_t *params;
    const bool *cut;
    uint32_t count, prim;
    bool last;
    bool *failed;               /* some thread's */
} DrawJob;

static bool assemble_all(DrawCtx *d, const DrawJob *j)
{
    uint32_t from, to;
    bool ok = true;

    for (from = 0; ok && from < j->count; from = to + 1u) {
        for (to = from; to < j->count && !j->cut[to]; to++) {
        }
        ok = !(j->failed && qatomic_read(j->failed)) &&
             assemble_run(d, j->out, j->params, j->count, j->prim, j->last,
                          from, to);
    }
    return ok;
}

typedef struct DrawPart {
    DrawCtx d;
    const DrawJob *job;
    QemuThread thread;
    bool ok;
    char err[256];
} DrawPart;

static void draw_part(DrawPart *p)
{
    DrawCtx *d = &p->d;
    g_autofree Wave *wave = g_new0(Wave, 1);
    g_autofree ShaderExports *exports = g_new0(ShaderExports, 1);
    g_autofree uint32_t (*interp)[WAVE_MAX][4] = g_malloc0(sizeof(*interp) * 32u);
    g_autofree uint32_t (*flat)[WAVE_MAX][4] = g_malloc0(sizeof(*flat) * 32u);
    g_autofree uint32_t (*vert)[WAVE_MAX][4] = g_malloc0(sizeof(*vert) * 96u);

    d->wave = wave;
    d->exports = exports;
    d->interp = interp;
    d->flat = flat;
    d->vert = vert;
    d->err = p->err;
    d->err_len = sizeof(p->err);
    p->ok = assemble_all(d, p->job);
    if (!p->ok) {
        qatomic_set(p->job->failed, true);
    }
}

static void *draw_helper(void *opaque)
{
    rcu_register_thread();
    draw_part(opaque);
    rcu_unregister_thread();
    return NULL;
}

static unsigned draw_max_threads(bool *any_size)
{
    static int max = -1;
    static bool given;

    if (max < 0) {
        const char *e = getenv("PROSPERO_SW_PS_THREADS");

        given = e != NULL;
        max = e ? MAX(1, MIN(64, atoi(e))) : MIN(12, g_get_num_processors());
    }
    *any_size = given;
    return max;
}

/*
 * How many threads draw. Each takes its own tiles of every primitive in turn,
 * so a pixel still sees them in order. Shaders that store stay on one thread.
 * PROSPERO_SW_PS_THREADS sets the number, for draws of any size.
 */
static unsigned draw_thread_count(DrawCtx *d, const DrawJob *j)
{
    bool any_size;
    unsigned max = draw_max_threads(&any_size);
    uint64_t pixels;

    if (max == 1 || d->probe || !d->ps || d->ps->writes_memory) {
        return 1;
    }
    if (any_size) {
        return max;
    }
    d->estimate = true;
    assemble_all(d, j);
    d->estimate = false;
    pixels = d->pixels;
    d->pixels = 0;
    /* All that the host GPU still holds has to be stored first. */
    return pixels >= (prospero_gpu_pending_hit(0, UINT64_MAX) ? 131072u : 4096u)
           ? max : 1;
}

static bool draw_instance(DrawCtx *d, DrawJob *j)
{
    unsigned n = draw_thread_count(d, j), i;
    g_autofree DrawPart *part = NULL;
    uint64_t before = d->pixels;
    bool failed = false, ok = true;

    if (n == 1u) {
        return assemble_all(d, j);
    }
    /* Only this thread may fetch what the host GPU still holds. */
    if (!prospero_gpu_cp_fetch_all(d->cp)) {
        snprintf(d->err, d->err_len, "render target write-back failed");
        return false;
    }
    part = g_new0(DrawPart, n);
    j->failed = &failed;
    for (i = 0; i < n; i++) {
        part[i].d = *d;
        part[i].d.part = i;
        part[i].d.parts = n;
        part[i].d.zpass = 0;
        part[i].job = j;
        if (i) {
            qemu_thread_create(&part[i].thread, "prospero-ps", draw_helper,
                               &part[i], QEMU_THREAD_JOINABLE);
        }
    }
    draw_part(&part[0]);
    for (i = 0; i < n; i++) {
        if (i) {
            qemu_thread_join(&part[i].thread);
        }
        d->zpass += part[i].d.zpass;
        if (!part[i].ok && part[i].err[0] && ok) {
            snprintf(d->err, d->err_len, "%s", part[i].err);
            ok = false;
        }
    }
    d->pixels = MAX(before, part[0].d.pixels);
    j->failed = NULL;
    return ok && !failed;
}

bool prospero_gpu_exec_draw(ProsperoGpuCp *cp, uint8_t vmid,
                            const CpPipelineState *st,
                            uint32_t index_count, bool has_index_buf,
                            uint64_t index_addr, const char **skip,
                            char *err, size_t err_len)
{
    uint32_t cb_mode = (st->cb_color_control >> 4) & 7u;
    uint32_t prim = st->vgt_prim_type & 0x3fu;
    uint32_t instances = st->num_instances ? st->num_instances : 1u;
    bool last = st->pa_su_sc_mode_cntl & BIT(19);   /* PROVOKING_VTX_LAST */
    bool tess;
    const ShaderProgram *vs, *ps = NULL;
    g_autofree uint32_t *ids = NULL;
    g_autofree bool *cut = NULL;            /* the index is a restart */
    g_autofree VertexOut *out = NULL;
    g_autofree uint32_t *params = NULL;
    g_autofree Wave *wave = NULL;
    g_autofree ShaderExports *exports = NULL;
    g_autofree uint32_t (*interp)[WAVE_MAX][4] = NULL;
    g_autofree uint32_t (*flat)[WAVE_MAX][4] = NULL;
    g_autofree uint32_t (*vert)[WAVE_MAX][4] = NULL;
    g_autofree DrawCtx *d = NULL;
    g_autoptr(PsProbe) probe = NULL;
    CpVertexStage stage;
    uint32_t i, inst, mrt, restart;
    bool restarts;
    DrawJob job;

    if (cb_mode == 2u || cb_mode >= 4u) {   /* eliminate/decompress passes */
        return resolve_fast_clears(cp, vmid, st, err, err_len);
    }
    if (cb_mode == 3u) {
        return resolve_msaa(cp, vmid, st, err, err_len);
    }
    if (index_count > MAX_DRAW_VERTS) {
        snprintf(err, err_len, "DRAW index_count %u exceeds cap %u",
                 index_count, MAX_DRAW_VERTS);
        return false;
    }
    if ((st->vgt_shader_stages_en & BIT(5)) &&              /* legacy GS */
        !(st->vgt_shader_stages_en & BIT(13))) {
        snprintf(err, err_len, "legacy GS not implemented "
                 "(VGT_SHADER_STAGES_EN=0x%x)", st->vgt_shader_stages_en);
        return false;
    }
    tess = st->vgt_shader_stages_en & BIT(2);               /* HS_EN */
    if (tess ? prim != 9u /* patch list */
        : (prim != 4u && prim != 5u && prim != 6u && prim != 17u &&
           prim != 19u)) {
        warn_skipped_draw("point/line/adjacency primitives not implemented");
        *skip = "unsupported-primitive";
        return true;
    }
    prospero_cp_vertex_stage(st, &stage);
    if (!stage.pgm_addr) {
        warn_skipped_draw("no vertex or primitive shader bound");
        *skip = "missing-vertex-shader";
        return true;
    }
    if (index_count < 3u && !tess) {
        *skip = "short-draw";
        return true;
    }
    if (!index_count) {
        *skip = "zero-count";
        return true;
    }

    d = g_new0(DrawCtx, 1);
    d->cp = cp;
    d->vmid = vmid;
    d->st = st;
    d->err = err;
    d->err_len = err_len;
    d->z_test = (st->db_depth_control & BIT(1)) && (st->db_z_info & 3u);
    d->z_clear = (st->db_render_control & BIT(0)) && (st->db_z_info & 3u);
    d->z_write = (d->z_test && (st->db_depth_control & BIT(2))) || d->z_clear;
    d->s_clear = (st->db_render_control & BIT(1)) &&
                 (st->db_stencil_info & 1u) && st->db_stencil_write_base;
    d->s_test = !d->s_clear && (st->db_depth_control & BIT(0)) &&
                (st->db_stencil_info & 1u) && st->db_stencil_read_base;
    for (mrt = 0; mrt < 8u; mrt++) {
        if (cb_mode != 0u && st->cb[mrt].base &&
            ((st->cb_target_mask >> (mrt * 4u)) & 0xfu) &&
            ((st->cb_shader_mask >> (mrt * 4u)) & 0xfu)) {
            if (!prospero_surf_cb_supported(&st->cb[mrt])) {
                snprintf(err, err_len, "CB%u format info=0x%x unsupported",
                         mrt, st->cb[mrt].info);
                return false;
            }
            d->color_mask |= 1u << mrt;
        }
    }
    if (!d->color_mask && !d->z_write && !d->s_test && !d->s_clear) {
        /* Nothing observable except possible shader memory writes. */
        if (!prospero_cp_ps_addr(st)) {
            *skip = "no-output";
            return true;
        }
    }
    if (d->color_mask) {
        prospero_cp_cb_extent(st, ctz32(d->color_mask), &d->rt_w, &d->rt_h);
    } else {
        d->rt_w = (st->db_depth_size_xy & 0x3fffu) + 1u;
        d->rt_h = ((st->db_depth_size_xy >> 16) & 0x3fffu) + 1u;
    }
    if (!prospero_cp_scissor(st, d->rt_w, d->rt_h, &d->sx0, &d->sy0,
                             &d->sx1, &d->sy1)) {
        *skip = "empty-scissor";
        return true;
    }

    vs = get_program(cp, vmid, stage.pgm_addr, err, err_len);
    if (!vs) {
        return false;
    }
    if (prospero_cp_ps_addr(st)) {
        ps = get_program(cp, vmid, st->ps_pgm_addr, err, err_len);
        if (!ps) {
            return false;
        }
        /* Fetching the PS may have recycled the VS cache slot. */
        vs = get_program(cp, vmid, stage.pgm_addr, err, err_len);
        if (!vs) {
            return false;
        }
    }
    if (!d->color_mask && !d->z_write && !d->s_test && !d->s_clear &&
        (st->db_count_control & 1u) &&
        !vs->writes_memory && !(ps && ps->writes_memory)) {
        /*
         * No target, no depth/stencil effect, occlusion counting disabled
         * and no shader memory write: running the pixels could not change
         * anything the guest can see. (The compositor issues such
         * full-screen draws purely as GPU load.)
         */
        *skip = "no-effects";
        return true;
    }
    if (!d->color_mask && !d->z_write && !d->s_test && !d->s_clear) {
        static unsigned logged;

        if (logged < 16u) {
            logged++;
            qemu_log_mask(LOG_UNIMP, "prospero-gpu: draw without targets kept:"
                          " vs 0x%" PRIx64 "%s ps 0x%" PRIx64 "%s count 0x%x "
                          "depth 0x%x z 0x%x cb mode %u target 0x%x shader 0x%x"
                          " cb0 0x%" PRIx64 " idx %u\n", stage.pgm_addr,
                          vs->writes_memory ? " stores" : "", st->ps_pgm_addr,
                          ps && ps->writes_memory ? " stores" : "",
                          st->db_count_control, st->db_depth_control,
                          st->db_z_info, cb_mode, st->cb_target_mask,
                          st->cb_shader_mask, st->cb[0].base, index_count);
        }
    }
    /* Sample count of the depth surface, else of the first colour target. */
    d->samples = (d->z_test || d->z_write || d->s_test || d->s_clear)
                 ? 1u << ((st->db_z_info >> 2) & 3u)
                 : d->color_mask
                   ? prospero_surf_cb_samples(&st->cb[ctz32(d->color_mask)])
                   : 1u;
    for (mrt = 0; mrt < 8u; mrt++) {
        const CpColorTarget *rt = &st->cb[mrt];

        if (!(d->color_mask & (1u << mrt))) {
            continue;
        }
        d->cb_samples[mrt] = MIN(prospero_surf_cb_samples(rt), d->samples);
        for (i = 0; i < d->cb_samples[mrt]; i++) {
            if ((i && (rt->view & 0x1fffu)) ||
                !prospero_surf_cb_sample(rt, (rt->attrib2 & 0x3fffu) + 1u, i,
                                         &d->rt_sample[mrt][i])) {
                snprintf(err, err_len, "CB%u multisample layout", mrt);
                return false;
            }
        }
    }
    if (d->samples > 1u) {
        d->z_plane_bytes = depth_plane_bytes(d,
            (st->db_z_info & 3u) == 1u ? 2u : 4u,
            (st->db_z_info >> 4) & 0x1fu);
        d->s_plane_bytes = depth_plane_bytes(d, 1,
            (st->db_stencil_info >> 4) & 0x1fu);
    }
    d->ps = ps;
    if (ps) {
        probe = ps_probe_start(d);
        d->probe = probe;
    }
    d->wave_size = (st->spi_ps_in_control & BIT(15)) ? 32u : 64u;
    d->nparams = MIN(32u, ((st->spi_vs_out_config >> 1) & 0x1fu) + 1u);

    wave = g_new0(Wave, 1);
    exports = g_new0(ShaderExports, 1);
    interp = g_malloc0(sizeof(*interp) * 32u);
    flat = g_malloc0(sizeof(*flat) * 32u);
    vert = g_malloc0(sizeof(*vert) * 3u * 32u);
    d->wave = wave;
    d->exports = exports;
    d->interp = interp;
    d->flat = flat;
    d->vert = vert;

    ids = g_new(uint32_t, index_count);
    cut = g_new0(bool, index_count);
    restarts = has_index_buf && !tess &&
               prospero_cp_restart_index(st, &restart);
    out = g_new0(VertexOut, index_count);
    params = g_new0(uint32_t, (size_t)index_count * d->nparams * 4u);
    for (i = 0; i < index_count; i++) {
        if (!has_index_buf) {
            ids[i] = i;
            continue;
        }
        if (!read_index(d, index_addr, i, &ids[i])) {
            snprintf(err, err_len, "index buffer read fault");
            return false;
        }
        if (restarts && ids[i] == restart) {
            cut[i] = true;
            ids[i] = i ? ids[i - 1u] : 0u;  /* shaded, but never assembled */
        }
    }
    if ((uint64_t)instances * index_count > MAX_DRAW_VERTS) {
        snprintf(err, err_len, "instanced draw exceeds vertex cap");
        return false;
    }

    if (tess) {
        bool ok = draw_tessellated(d, st->ls_pgm_addr, &stage, ids,
                                   index_count, instances);

        prospero_cp_zpass_add(cp, d->zpass);
        return ok;
    }
    job = (DrawJob) { .out = out, .params = params, .cut = cut,
                      .count = index_count, .prim = prim, .last = last };
    for (inst = 0; inst < instances; inst++) {
        bool ok = true;
        if (!run_vertices(d, vs, &stage, index_count, ids, inst, NULL, out,
                          params)) {
            return false;
        }
        ok = draw_instance(d, &job);
        prospero_cp_zpass_add(cp, d->zpass);
        d->zpass = 0;
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool sw_backend_probe(void)
{
    return true;
}

static bool sw_backend_flush(ProsperoGpuCp *cp)
{
    return true; /* synchronous stores report errors during exec_draw */
}

const ProsperoGpuBackend prospero_gpu_sw_backend = {
    .name = "sw-rdna-wave32",
    .probe = sw_backend_probe,
    .exec_cs = prospero_gpu_exec_cs,
    .exec_draw = prospero_gpu_exec_draw,
    .scanout_read = NULL,
    .invalidate = prospero_gpu_shader_invalidate,
    .flush = sw_backend_flush,
};
