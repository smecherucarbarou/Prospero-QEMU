/*
 * Prospero ACV wave interpreter: the common vector instructions, all 32 lanes
 * at a time.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The console mixes one 256-frame block of sound every 5.3 ms, about 27000
 * instructions. One lane at a time that takes 12 to 18 ms. The loops below are
 * plain C which the compiler turns into AVX2 code. The results must be those
 * of acv_vec.c, bit for bit except for the payload of a NaN: the unit test
 * test-prospero-acv compares the two.
 */
#include "qemu/osdep.h"
#include "acv_wave.h"
#include "rdna_ir.h"
#include "acv_fast.h"

void acv_dpp_init(const RdnaInsn *in, AcvDpp *dpp)
{
    memset(dpp, 0, sizeof(*dpp));
    for (unsigned l = 0; in->dpp && l < ACV_LANES; l++) {
        unsigned from = l;
        bool zero = false;

        if (rdna_dpp_lane(in, l, &from, &zero)) {
            dpp->from[l] = from & (ACV_LANES - 1);
            dpp->keep[l] = zero ? 0 : ~0u;
            dpp->enabled |= 1u << l;
        }
    }
    for (unsigned i = 0; in->dpp && i < 3; i++) {
        dpp->abs |= rdna_dpp_mods(in, i, true) << i;
        dpp->neg |= rdna_dpp_mods(in, i, false) << i;
    }
}

#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)

#include <immintrin.h>

#pragma GCC push_options
#pragma GCC target("avx2,fma,popcnt")
#pragma GCC optimize("O3,no-trapping-math,no-math-errno,fp-contract=off")

typedef struct Lanes {
    uint32_t x[ACV_LANES] QEMU_ALIGNED(32);
} Lanes;

#define EACH for (unsigned l = 0; l < ACV_LANES; l++)
#define INLINE static inline __attribute__((always_inline))

/* Every DPP mode reads within a row of 16 lanes, which is two registers. */
INLINE void permute(const uint32_t *v, const AcvDpp *dpp, uint32_t and,
                    uint32_t xor, uint32_t *t)
{
    __m256i ands = _mm256_set1_epi32(and), xors = _mm256_set1_epi32(xor);

    for (unsigned l = 0; l < ACV_LANES; l += 8) {
        __m256i from = _mm256_loadu_si256((const void *)&dpp->from[l]);
        __m256i keep = _mm256_loadu_si256((const void *)&dpp->keep[l]);
        __m256i lo = _mm256_loadu_si256((const void *)&v[l & 16]);
        __m256i hi = _mm256_loadu_si256((const void *)&v[(l & 16) + 8]);
        __m256i r = _mm256_castps_si256(_mm256_blendv_ps(
            _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(lo, from)),
            _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(hi, from)),
            _mm256_castsi256_ps(_mm256_slli_epi32(from, 28))));

        r = _mm256_and_si256(_mm256_and_si256(r, keep), ands);
        _mm256_storeu_si256((void *)&t[l], _mm256_xor_si256(r, xors));
    }
}

/* Source i of all lanes: the register itself, or a copy in *t. */
INLINE const uint32_t *source(const AcvCore *c, const AcvOp *o, unsigned i,
                              Lanes *t)
{
    if (o->plain & (1u << i)) {
        return c->v[o->reg[i]];
    }
    if (i == 0 && o->in.dpp) {
        permute(c->v[o->reg[0]], &o->dpp, o->and[0], o->xor[0], t->x);
    } else if (o->in.src[i] >= 256u) {
        const uint32_t *v = c->v[o->reg[i]];

        EACH { t->x[l] = (v[l] & o->and[i]) ^ o->xor[i]; }
    } else {
        uint32_t v = (acv_rd_scalar(c, o->in.src[i], o->in.lit) & o->and[i]) ^
                     o->xor[i];

        EACH { t->x[l] = v; }
    }
    return t->x;
}

INLINE uint32_t pack(const Lanes *m)
{
    uint32_t bits = 0;

    for (unsigned l = 0; l < ACV_LANES; l += 8) {
        __m256i v = _mm256_slli_epi32(
            _mm256_load_si256((const void *)&m->x[l]), 31);

        bits |= (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(v)) << l;
    }
    return bits;
}

INLINE void lane_mask(uint32_t bits, Lanes *m)
{
    EACH { m->x[l] = 0u - ((bits >> l) & 1u); }
}

static void output_mods(const AcvOp *o, Lanes *r)
{
    uint32_t omod = o->in.omod;
    float mul = omod == 1u ? 2.0f : omod == 2u ? 4.0f : omod == 3u ? 0.5f : 1.0f;
    float *fr = (float *)r->x;

    EACH { fr[l] *= mul; }
    if (o->in.clamp) {
        EACH { fr[l] = fr[l] > 0.0f ? (fr[l] < 1.0f ? fr[l] : 1.0f) : 0.0f; }
    }
}

INLINE void finish(AcvCore *c, const AcvOp *o, Lanes *r)
{
    uint32_t exec = c->s[ACV_SRC_EXEC_LO] & o->enabled, *d = c->v[o->in.dst];
    Lanes m;

    if (o->post) {
        output_mods(o, r);
    }
    if (exec == ~0u) {
        memcpy(d, r->x, sizeof(r->x));
        return;
    }
    lane_mask(exec, &m);
    EACH { d[l] = (r->x[l] & m.x[l]) | (d[l] & ~m.x[l]); }
}

INLINE uint32_t bits32(float f)
{
    union { float f; uint32_t u; } x = { .f = f };

    return x.u;
}

INLINE float float32_of(uint32_t u)
{
    union { uint32_t u; float f; } x = { .u = u };

    return x.f;
}

/* A NaN gives the other operand; -0 is less than +0. */
INLINE float minf(float a, float b)
{
    float r = (a < b || b != b) ? a : b;

    return a == b ? float32_of(bits32(a) | bits32(b)) : r;
}

INLINE float maxf(float a, float b)
{
    float r = (a > b || b != b) ? a : b;

    return a == b ? float32_of(bits32(a) & bits32(b)) : r;
}

INLINE uint32_t toint(float f)
{
    return f != f ? 0 : f >= 2147483648.0f ? INT32_MAX :
           f <= -2147483648.0f ? INT32_MIN : (int32_t)f;
}

INLINE uint32_t low24(uint32_t v)
{
    return (uint32_t)((int32_t)(v << 8) >> 8);
}

#define FRACT_MAX 0.999999940395355224609375f

/* X(operation, sources, result) with x, y, z the sources of one lane */
#define OPS_INT(X)                                                          \
    X(MOV, 1, x)                                                            \
    X(NOT, 1, ~x)                                                           \
    X(AND, 2, x & y)                                                        \
    X(OR, 2, x | y)                                                         \
    X(XOR, 2, x ^ y)                                                        \
    X(XNOR, 2, ~(x ^ y))                                                    \
    X(LSHL, 2, x << (y & 31u))                                              \
    X(LSHR, 2, x >> (y & 31u))                                              \
    X(ASHR, 2, (uint32_t)((int32_t)x >> (y & 31u)))                         \
    X(MIN_I, 2, (int32_t)x < (int32_t)y ? x : y)                            \
    X(MAX_I, 2, (int32_t)x > (int32_t)y ? x : y)                            \
    X(MIN_U, 2, x < y ? x : y)                                              \
    X(MAX_U, 2, x > y ? x : y)                                              \
    X(MUL_LO, 2, x * y)                                                     \
    X(MUL_HI_U, 2, ((uint64_t)x * y) >> 32)                                 \
    X(MUL_HI_I, 2, ((int64_t)(int32_t)x * (int32_t)y) >> 32)                \
    X(MUL_U24, 2, (x & 0xffffffu) * (y & 0xffffffu))                        \
    X(MAD_U24, 3, (x & 0xffffffu) * (y & 0xffffffu) + z)                    \
    X(MUL_I24, 2, low24(x) * low24(y))                                      \
    X(MAD_I24, 3, low24(x) * low24(y) + z)                                  \
    X(LSHL_ADD, 3, (x << (y & 31u)) + z)                                    \
    X(ADD_LSHL, 3, (x + y) << (z & 31u))                                    \
    X(XAD, 3, (x ^ y) + z)                                                  \
    X(ADD3, 3, x + y + z)                                                   \
    X(LSHL_OR, 3, (x << (y & 31u)) | z)                                     \
    X(AND_OR, 3, (x & y) | z)                                               \
    X(OR3, 3, x | y | z)                                                    \
    X(XOR3, 3, x ^ y ^ z)                                                   \
    X(BFI, 3, (x & y) | (~x & z))                                           \
    X(BFE_U, 3, (x >> (y & 31u)) & ((1u << (z & 31u)) - 1u))                \
    X(F32_I32, 1, bits32((float)(int32_t)x))                                \
    X(F32_U32, 1, bits32((float)x))

#define OPS_FLOAT(X)                                                        \
    X(FADD, 2, x + y)                                                       \
    X(FSUB, 2, x - y)                                                       \
    X(FMUL, 2, x * y)                                                       \
    X(FMUL_LEGACY, 2, (x == 0.0f || y == 0.0f) ? 0.0f : x * y)              \
    X(FMIN, 2, minf(x, y))                                                  \
    X(FMAX, 2, maxf(x, y))                                                  \
    X(FMA, 3, __builtin_fmaf(x, y, z))                                      \
    X(FMIN3, 3, minf(x, minf(y, z)))                                        \
    X(FMAX3, 3, maxf(x, maxf(y, z)))                                        \
    X(FMED3, 3, maxf(minf(x, y), minf(maxf(x, y), z)))                      \
    X(TRUNC, 1, __builtin_truncf(x))                                        \
    X(CEIL, 1, __builtin_ceilf(x))                                          \
    X(RNDNE, 1, __builtin_rintf(x))                                         \
    X(FLOOR, 1, __builtin_floorf(x))                                        \
    X(FRACT, 1, minf(x - __builtin_floorf(x), FRACT_MAX))                   \
    X(RCP, 1, 1.0f / x)                                                     \
    X(SQRT, 1, __builtin_sqrtf(x))                                          \
    X(RSQ, 1, 1.0f / __builtin_sqrtf(x))                                    \
    X(I32_F32, 1, float32_of(toint(x)))                                     \
    X(FLR_I32, 1, float32_of(toint(__builtin_floorf(x))))                   \
    X(RPI_I32, 1, float32_of(toint(__builtin_floorf(x + 0.5f))))

/* with a carry for each lane */
#define OPS_CARRY(X)                                                        \
    X(ADD, x + y, x + y < x)                                                \
    X(SUB, x - y, x < y)                                                    \
    X(RSUB, y - x, y < x)

#define SOURCES(n)                                                          \
    Lanes t[3], r;                                                          \
    const uint32_t *a = source(c, o, 0, &t[0]);                             \
    const uint32_t *b = (n) > 1 ? source(c, o, 1, &t[1]) : a;               \
    const uint32_t *d = (n) > 2 ? source(c, o, 2, &t[2]) : a

#define DEFINE_INT(op, n, expr)                                             \
static void v_##op(AcvCore *c, const AcvOp *o)                              \
{                                                                           \
    SOURCES(n);                                                             \
    EACH {                                                                  \
        uint32_t x = a[l], y = b[l], z = d[l];                              \
        (void)y; (void)z;                                                   \
        r.x[l] = (expr);                                                    \
    }                                                                       \
    finish(c, o, &r);                                                       \
}

#define DEFINE_FLOAT(op, n, expr)                                           \
static void v_##op(AcvCore *c, const AcvOp *o)                              \
{                                                                           \
    SOURCES(n);                                                             \
    const float *fa = (const float *)a, *fb = (const float *)b;             \
    const float *fd = (const float *)d;                                     \
    EACH {                                                                  \
        float x = fa[l], y = fb[l], z = fd[l];                              \
        (void)y; (void)z;                                                   \
        r.x[l] = bits32(expr);                                              \
    }                                                                       \
    finish(c, o, &r);                                                       \
}

#define DEFINE_CARRY(op, expr, flag)                                        \
static void v_##op(AcvCore *c, const AcvOp *o)                              \
{                                                                           \
    SOURCES(2);                                                             \
    Lanes k;                                                                \
    uint32_t carry;                                                         \
    (void)d;                                                                \
    EACH {                                                                  \
        uint32_t x = a[l], y = b[l];                                        \
        r.x[l] = (expr);                                                    \
        k.x[l] = (flag);                                                    \
    }                                                                       \
    carry = pack(&k) & c->s[ACV_SRC_EXEC_LO] & o->enabled;                  \
    finish(c, o, &r);                                                       \
    if (o->in.writes_carry) {                                               \
        acv_wr_scalar(c, o->in.sdst, carry);                                \
    }                                                                       \
}

OPS_INT(DEFINE_INT)
OPS_FLOAT(DEFINE_FLOAT)
OPS_CARRY(DEFINE_CARRY)

static void v_CNDMASK(AcvCore *c, const AcvOp *o)
{
    SOURCES(2);
    Lanes m;

    (void)d;
    lane_mask(acv_rd_scalar(c, o->in.src[2], o->in.lit), &m);
    EACH { r.x[l] = (b[l] & m.x[l]) | (a[l] & ~m.x[l]); }
    finish(c, o, &r);
}

static void v_MBCNT(AcvCore *c, const AcvOp *o)
{
    SOURCES(2);
    bool low = o->in.alu == RDNA_LANE_MBCNT_LO;     /* wave32: HI counts none */

    (void)d;
    EACH {
        r.x[l] = b[l] + (low ? _mm_popcnt_u32(a[l] & ((1u << l) - 1u)) : 0);
    }
    finish(c, o, &r);
}

#define CMP_FLOAT(X)                                                        \
    X(LT, x < y) X(EQ, x == y) X(LE, x <= y) X(GT, x > y) X(GE, x >= y)     \
    X(LG, x < y || x > y) X(NGE, !(x >= y)) X(NGT, !(x > y))                \
    X(NLE, !(x <= y)) X(NEQ, !(x == y)) X(NLT, !(x < y))
#define CMP_INT(X)                                                          \
    X(LT, x < y) X(EQ, x == y) X(LE, x <= y) X(GT, x > y) X(LG, x != y)     \
    X(GE, x >= y)

INLINE void compared(AcvCore *c, const AcvOp *o, const Lanes *k)
{
    uint32_t result = pack(k) & c->s[ACV_SRC_EXEC_LO];

    if (o->in.cmpx) {
        c->s[ACV_SRC_EXEC_LO] = result;
    } else {
        acv_wr_scalar(c, o->in.sdst, result);
    }
}

#define DEFINE_CMP(name, type, sign, expr)                                  \
static void name(AcvCore *c, const AcvOp *o)                                \
{                                                                           \
    SOURCES(2);                                                             \
    (void)d;                                                                \
    EACH {                                                                  \
        uint32_t ux = a[l] ^ (sign), uy = b[l] ^ (sign);                    \
        type x, y;                                                          \
        memcpy(&x, &ux, 4);                                                 \
        memcpy(&y, &uy, 4);                                                 \
        r.x[l] = (expr);                                                    \
    }                                                                       \
    compared(c, o, &r);                                                     \
}
#define DEFINE_CMP_F(op, expr) DEFINE_CMP(cf_##op, float, 0, expr)
#define DEFINE_CMP_U(op, expr) DEFINE_CMP(cu_##op, uint32_t, 0, expr)
#define DEFINE_CMP_I(op, expr) DEFINE_CMP(ci_##op, uint32_t, 0x80000000u, expr)

CMP_FLOAT(DEFINE_CMP_F)
CMP_INT(DEFINE_CMP_U)
CMP_INT(DEFINE_CMP_I)

/* 32-bit loads and stores. An access outside the LDS reads 0, writes nothing. */
static void ds_access(AcvCore *c, const AcvOp *o)
{
    const RdnaInsn *in = &o->in;
    uint32_t exec = c->s[ACV_SRC_EXEC_LO], n = in->count;
    uint32_t scale = in->ds_st64 ? 256u : 4u, naccess = in->ds_two ? 2 : 1;
    bool load = in->mem_op == RDNA_M_LOAD;
    uint64_t off[2];
    uint32_t base[ACV_LANES], gaps = 0;

    if (in->ds_two) {
        off[0] = (uint32_t)in->offset * scale;
        off[1] = in->offset1 * scale;
    } else {
        off[0] = (uint32_t)in->offset | (in->offset1 << 8);
        off[1] = 0;
    }
    memcpy(base, c->v[in->vaddr], sizeof(base));
    EACH { gaps |= base[l] ^ (base[0] + l * 4u); }
    if (!gaps && exec == ~0u && base[0] < c->lds_size &&
        (load || n * naccess == 1)) {
        /* the lanes are neighbours in memory */
        bool inside = true;

        for (unsigned k = 0; k < naccess; k++) {
            inside &= base[0] + off[k] + (n + ACV_LANES) * 4u <= c->lds_size;
        }
        for (unsigned k = 0; inside && k < naccess; k++) {
            for (unsigned i = 0; i < n; i++) {
                uint8_t *at = c->lds + base[0] + off[k] + i * 4u;

                if (load) {
                    memcpy(c->v[(in->vdst + k * n + i) % ACV_VGPRS], at, 128);
                } else {
                    memcpy(at, c->v[in->vdata], 128);
                }
            }
        }
        if (inside) {
            return;
        }
    }
    for (uint32_t bits = exec; bits; bits &= bits - 1) {
        unsigned l = __builtin_ctz(bits);

        for (unsigned k = 0; k < naccess; k++) {
            for (unsigned i = 0; i < n; i++) {
                uint64_t addr = base[l] + off[k] + i * 4u;
                bool ok = addr + 4 <= c->lds_size;

                if (load) {
                    c->v[(in->vdst + k * n + i) % ACV_VGPRS][l] =
                        ok ? ldl_le_p(c->lds + addr) : 0;
                } else if (ok) {
                    stl_le_p(c->lds + addr,
                             c->v[((k ? in->data1 : in->vdata) + i) %
                                  ACV_VGPRS][l]);
                }
            }
        }
    }
}

#pragma GCC pop_options

static AcvFn *valu_function(uint32_t alu)
{
#define CASE(op, ...) case RDNA_A_##op: return v_##op;
    switch (alu) {
    OPS_INT(CASE)
    OPS_FLOAT(CASE)
    OPS_CARRY(CASE)
    CASE(CNDMASK)
    default: return NULL;
    }
#undef CASE
}

static AcvFn *vcmp_function(uint32_t type, uint32_t cmp)
{
#define CASE_F(op, expr) case RDNA_C_##op: return cf_##op;
#define CASE_U(op, expr) \
    case RDNA_C_##op: return type == RDNA_T_I32 ? ci_##op : cu_##op;
    if (type == RDNA_T_F32) {
        switch (cmp) {
        CMP_FLOAT(CASE_F)
        default: return NULL;
        }
    }
    if (type == RDNA_T_I32 || type == RDNA_T_U32) {
        switch (cmp) {
        CMP_INT(CASE_U)
        default: return NULL;
        }
    }
    return NULL;
}

AcvFn *acv_fast_function(AcvOp *o)
{
    static int usable = -1;
    const RdnaInsn *in = &o->in;
    AcvFn *fn = NULL;
    bool mods;

    if (usable < 0) {
        const char *e = getenv("PROSPERO_ACV_FAST");

        usable = __builtin_cpu_supports("avx2") &&
                 __builtin_cpu_supports("fma") && !(e && e[0] == '0');
    }
    if (!usable || in->sdwa) {
        return NULL;
    }
    mods = in->kind == RDNA_K_VCMP ? in->cmp_type == RDNA_T_F32 :
           in->kind == RDNA_K_VALU &&
           (rdna_alu_float_in(in->alu) || in->alu == RDNA_A_CNDMASK ||
            in->alu == RDNA_A_MOV);
    o->enabled = in->dpp ? o->dpp.enabled : ~0u;
    o->post = in->kind == RDNA_K_VALU && (in->omod || in->clamp) &&
              rdna_alu_float_out(in->alu);
    o->plain = 0;
    for (unsigned i = 0; i < 3; i++) {
        uint32_t code = in->src[i];
        bool abs = (((in->abs | o->dpp.abs) >> i) & 1u) && mods;
        bool neg = (((in->neg | o->dpp.neg) >> i) & 1u) && mods;

        o->and[i] = abs ? 0x7fffffffu : ~0u;
        o->xor[i] = neg ? 0x80000000u : 0;
        o->reg[i] = code >= 256u ? code - 256u : 0;
        if (i == 2 && in->src2_is_dst) {
            o->reg[i] = in->dst;
            o->plain |= 1u << i;
        } else if (code >= 256u && !abs && !neg && !(i == 0 && in->dpp)) {
            o->plain |= 1u << i;
        }
    }
    switch (in->kind) {
    case RDNA_K_VALU:
        if (in->dst_wide || in->src_wide || in->dst >= ACV_VGPRS ||
            (in->dpp && in->src[0] < 256u)) {
            return NULL;
        }
        fn = valu_function(in->alu);
        if (in->writes_carry && fn != v_ADD && fn != v_SUB && fn != v_RSUB) {
            return NULL;
        }
        return fn;
    case RDNA_K_VCMP:
        return in->dpp || in->src_wide ? NULL :
               vcmp_function(in->cmp_type, in->alu);
    case RDNA_K_LANE:
        return !in->dpp && in->dst < ACV_VGPRS &&
               (in->alu == RDNA_LANE_MBCNT_LO ||
                in->alu == RDNA_LANE_MBCNT_HI) ? v_MBCNT : NULL;
    case RDNA_K_DS:
        return in->gds || in->add_tid || in->elem_bytes != 4 || !in->count ||
               (in->mem_op != RDNA_M_LOAD && in->mem_op != RDNA_M_STORE) ?
               NULL : ds_access;
    default:
        return NULL;
    }
}

#else

AcvFn *acv_fast_function(AcvOp *o)
{
    return NULL;
}

#endif
