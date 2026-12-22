/*
 * RDNA/GFX10 to SPIR-V 1.3 translator, built on the shared decoder (rdna_ir).
 * See rdna_spirv.h for the execution model and the accepted subset.
 *
 * Control flow: the program is split into basic blocks and a function-local
 * "pc" selects which one runs. Only forward branches are accepted, so each
 * block becomes one structured selection construct, in program order.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "rdna_spirv.h"

#define SPV_MAGIC          0x07230203u
#define SPV_VERSION_1_3    0x00010300u
#define MAX_INSNS          PROSPERO_MAX_SHADER_DWORDS
#define SPV_LOOP_BUDGET    65536u
#define ORIGIN_NONE        (-1)
#define ORIGIN_USER        (-2)

enum {
    OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22,
    OpTypeVector = 23, OpTypeArray = 28, OpTypeRuntimeArray = 29,
    OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33,
    OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43,
    OpConstantNull = 46, OpFunction = 54, OpFunctionEnd = 56,
    OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpDecorate = 71, OpMemberDecorate = 72, OpCompositeConstruct = 80,
    OpCompositeExtract = 81, OpConvertFToU = 109, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpBitcast = 124,
    OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132,
    OpFMul = 133, OpFDiv = 136, OpUMulExtended = 151, OpSMulExtended = 152,
    OpIsNan = 156, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168,
    OpSelect = 169, OpIEqual = 170, OpINotEqual = 171,
    OpUGreaterThan = 172, OpSGreaterThan = 173, OpUGreaterThanEqual = 174,
    OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177,
    OpULessThanEqual = 178, OpSLessThanEqual = 179, OpFOrdEqual = 180,
    OpFUnordEqual = 181, OpFOrdNotEqual = 182, OpFUnordNotEqual = 183,
    OpFOrdLessThan = 184, OpFUnordLessThan = 185, OpFOrdGreaterThan = 186,
    OpFUnordGreaterThan = 187, OpFOrdLessThanEqual = 188,
    OpFUnordLessThanEqual = 189, OpFOrdGreaterThanEqual = 190,
    OpFUnordGreaterThanEqual = 191, OpShiftRightLogical = 194,
    OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196,
    OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpNot = 200,
    OpBitFieldSExtract = 202, OpBitReverse = 204, OpBitCount = 205,
    OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249,
    OpBranchConditional = 250, OpKill = 252, OpReturn = 253,
    OpTypeImage = 25, OpTypeSampledImage = 27, OpImageSampleImplicitLod = 87,
    OpImageSampleExplicitLod = 88, OpImageFetch = 95, OpImage = 100,
    OpImageQuerySizeLod = 103, OpImageQueryLod = 105,
    OpEmitVertex = 218, OpEndPrimitive = 219,
    OpLoopMerge = 246,
    OpGroupNonUniformQuadBroadcast = 365, OpGroupNonUniformQuadSwap = 366,
};

/* GLSL.std.450 */
enum {
    GlslRoundEven = 2, GlslTrunc = 3, GlslSAbs = 5, GlslFloor = 8,
    GlslCeil = 9, GlslSin = 13, GlslCos = 14, GlslExp2 = 29, GlslLog2 = 30,
    GlslSqrt = 31, GlslUMin = 38, GlslSMin = 39, GlslUMax = 41,
    GlslSMax = 42, GlslFma = 50, GlslLdexp = 53, GlslPackHalf2x16 = 58,
    GlslUnpackHalf2x16 = 62, GlslFindILsb = 73, GlslFindUMsb = 75,
    GlslNMin = 79, GlslNMax = 80, GlslUnpackSnorm2x16 = 60,
    GlslUnpackUnorm2x16 = 61,
};

enum {
    ScUniformConstant = 0, ScInput = 1, ScUniform = 2, ScOutput = 3,
    ScFunction = 7, ScStorageBuffer = 12,
};

enum {
    DecBlock = 2, DecArrayStride = 6, DecBuiltIn = 11, DecNoPerspective = 13,
    DecFlat = 14, DecCoherent = 23, DecNonWritable = 24, DecLocation = 30,
    DecBinding = 33,
    DecSet = 34, DecOffset = 35,
};

typedef struct SpvBuf {
    uint32_t *w;
    uint32_t cnt;
    uint32_t cap;
} SpvBuf;

/*
 * The registers a block has read or written, by slot: s0-s127, v0-v255, SCC,
 * EXEC. Values stay SSA ids within a block; memory is brought up to date where
 * control flow splits or joins and before a register is indexed. Without this
 * the host compiler took 8 s for a program of 6000 instructions.
 */
enum { REG_VGPR = 128, REG_SCC = 384, REG_EXEC = 385, REG_SLOTS = 386 };

typedef struct SpvRegs {
    uint32_t val[REG_SLOTS];            /* id of the value, or 0: in memory */
    bool touched[REG_SLOTS];            /* written since the last begin_if() */
    uint32_t exec_nz;                   /* EXEC != 0, or 0 */
} SpvRegs;

typedef struct SpvCtx {
    SpvBuf hdr, dec, types, body;
    SpvBuf ptrs;                        /* register pointers, in the entry block */
    uint32_t ptrs_at;                   /* where in body they go */
    uint32_t reg_ids;                   /* REG_SLOTS ids; 0: no registers */
    bool reg_made[REG_SLOTS], reg_dirty[REG_SLOTS];
    SpvRegs reg, reg_saved[4];
    uint32_t reg_depth;
    bool *blk_exec;                     /* EXEC is 1 on entry to the block */
    GHashTable *k_u32, *k_f32;          /* constant -> id */
    uint32_t next_id;
    uint32_t glsl;
    uint32_t t_void, t_bool, t_u32, t_f32, t_vec2, t_vec4;
    uint32_t t_uvec2, t_uvec3, t_uvec4;
    uint32_t t_pair;                    /* struct { u32, u32 } */
    uint32_t t_ssbo;
    uint32_t t_image, t_sampled, t_ptr_image;
    uint32_t t_ptr_fn_u32, t_ptr_ubo_u32, t_ptr_ssbo_u32, t_ptr_ssbo;
    uint32_t t_ptr_in_vec4, t_ptr_out_vec4;
    uint32_t c_true, c_false;
    uint32_t v_ubo, v_status;
    uint32_t v_buffer[RDNA_SPIRV_MAX_BUFFERS];
    uint32_t v_image[RDNA_SPIRV_MAX_IMAGES];
    uint32_t v_wgid, v_lid, v_vid, v_iid, v_pos;
    uint32_t v_fragcoord, v_frontface, v_fragdepth;
    uint32_t v_param[32], v_mrt[8];
    uint32_t v_sgpr, v_vgpr, v_scc, v_exec, v_pc, v_alive, v_iter;
    uint32_t io[80], nio;               /* entry point interface */
    const RdnaSpirvOptions *opt;
    RdnaSpirvModule *mod;
    ProsperoShaderStage stage;
    uint32_t user_base, user_sgprs;
    int16_t origin[128];                /* node, or ORIGIN_* */
    bool bary_live[256];                /* VGPR still holds a barycentric */
    bool bary_linear[256];
    uint32_t smooth_mask, linear_mask, persp_mask;
    bool image_query;
    bool subgroup_quad;
    bool straight;                      /* one basic block */
    bool has_done_export;
    uint32_t cur_pc;
    int16_t last_add_node;
    uint32_t last_add_cv;
    int16_t scc_node;                   /* CMP node in SCC, or ORIGIN_NONE */
    const char *why;                    /* first rejection reason */
} SpvCtx;

static int origin_of(SpvCtx *c, uint32_t sgpr);
static void track_salu(SpvCtx *c, const RdnaInsn *in, bool wide, int out[2]);
static int node_add(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                    uint32_t value);

/* ----------------------------------------------------------------- emission */

static void push(SpvBuf *b, uint32_t v)
{
    if (b->cnt >= b->cap) {
        b->cap = b->cap ? b->cap * 2u : 256u;
        b->w = g_renew(uint32_t, b->w, b->cap);
    }
    b->w[b->cnt++] = v;
}

static void emitn(SpvBuf *b, uint32_t op, const uint32_t *args, uint32_t n)
{
    uint32_t i;

    push(b, ((n + 1u) << 16) | op);
    for (i = 0; i < n; i++) {
        push(b, args[i]);
    }
}

#define EMIT(buf, op, ...)                                              \
    do {                                                                \
        const uint32_t args_[] = { __VA_ARGS__ };                       \
        emitn((buf), (op), args_, ARRAY_SIZE(args_));                   \
    } while (0)

static void push_string(SpvBuf *b, const char *s)
{
    size_t len = strlen(s) + 1u, i;
    uint32_t word = 0;

    for (i = 0; i < len; i++) {
        word |= (uint32_t)(uint8_t)s[i] << ((i & 3u) * 8u);
        if ((i & 3u) == 3u || i + 1u == len) {
            push(b, word);
            word = 0;
        }
    }
}

static uint32_t new_id(SpvCtx *c)
{
    return c->next_id++;
}

static uint32_t const_of(SpvCtx *c, GHashTable **known, uint32_t type,
                         uint32_t bits)
{
    uint32_t id;

    if (!*known) {
        *known = g_hash_table_new(NULL, NULL);
    }
    id = GPOINTER_TO_UINT(g_hash_table_lookup(*known, GUINT_TO_POINTER(bits)));
    if (!id) {
        id = new_id(c);
        EMIT(&c->types, OpConstant, type, id, bits);
        g_hash_table_insert(*known, GUINT_TO_POINTER(bits),
                            GUINT_TO_POINTER(id));
    }
    return id;
}

static uint32_t const_u32(SpvCtx *c, uint32_t val)
{
    return const_of(c, &c->k_u32, c->t_u32, val);
}

static uint32_t const_f32(SpvCtx *c, uint32_t bits)
{
    return const_of(c, &c->k_f32, c->t_f32, bits);
}

static uint32_t op1(SpvCtx *c, uint32_t op, uint32_t type, uint32_t a)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, op, type, id, a);
    return id;
}

static uint32_t op2(SpvCtx *c, uint32_t op, uint32_t type, uint32_t a,
                    uint32_t b)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, op, type, id, a, b);
    return id;
}

static uint32_t op3(SpvCtx *c, uint32_t op, uint32_t type, uint32_t a,
                    uint32_t b, uint32_t d)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, op, type, id, a, b, d);
    return id;
}

static uint32_t ext1(SpvCtx *c, uint32_t inst, uint32_t type, uint32_t a)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, OpExtInst, type, id, c->glsl, inst, a);
    return id;
}

static uint32_t ext2(SpvCtx *c, uint32_t inst, uint32_t type, uint32_t a,
                     uint32_t b)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, OpExtInst, type, id, c->glsl, inst, a, b);
    return id;
}

static bool is_reg(const SpvCtx *c, uint32_t ptr)
{
    return c->reg_ids && ptr - c->reg_ids < REG_SLOTS;
}

static uint32_t load(SpvCtx *c, uint32_t type, uint32_t ptr)
{
    uint32_t *val;

    if (!is_reg(c, ptr)) {
        return op1(c, OpLoad, type, ptr);
    }
    val = &c->reg.val[ptr - c->reg_ids];
    if (!*val) {
        *val = op1(c, OpLoad, type, ptr);
    }
    return *val;
}

static void store(SpvCtx *c, uint32_t ptr, uint32_t val)
{
    uint32_t slot = ptr - c->reg_ids;

    if (!is_reg(c, ptr)) {
        EMIT(&c->body, OpStore, ptr, val);
        return;
    }
    c->reg.val[slot] = val;
    c->reg.touched[slot] = true;
    c->reg_dirty[slot] = true;
    if (slot == REG_EXEC) {
        c->reg.exec_nz = 0;
    }
}

/* Bring the registers in memory up to date. */
static void regs_flush(SpvCtx *c)
{
    uint32_t i;

    for (i = 0; c->reg_ids && i < REG_SLOTS; i++) {
        if (c->reg_dirty[i]) {
            EMIT(&c->body, OpStore, c->reg_ids + i, c->reg.val[i]);
            c->reg_dirty[i] = false;
        }
    }
}

/* Slots [first, end) changed in memory, or their values do not reach here. */
static void regs_forget(SpvCtx *c, uint32_t first, uint32_t end)
{
    uint32_t i;

    for (i = first; i < end; i++) {
        g_assert(!c->reg_dirty[i]);
        c->reg.val[i] = 0;
        c->reg.touched[i] = true;
    }
    if (end > REG_EXEC) {
        c->reg.exec_nz = 0;
    }
}

static uint32_t extract(SpvCtx *c, uint32_t type, uint32_t composite,
                        uint32_t index)
{
    return op2(c, OpCompositeExtract, type, composite, index);
}

#define U2(op, a, b) op2(c, (op), c->t_u32, (a), (b))
#define B2(op, a, b) op2(c, (op), c->t_bool, (a), (b))
#define F2(op, a, b) op2(c, (op), c->t_f32, (a), (b))
#define K(v)         const_u32(c, (v))

static uint32_t sel(SpvCtx *c, uint32_t cond, uint32_t a, uint32_t b)
{
    return op3(c, OpSelect, c->t_u32, cond, a, b);
}

static uint32_t nz(SpvCtx *c, uint32_t v)
{
    return B2(OpINotEqual, v, K(0));
}

static uint32_t from_bool(SpvCtx *c, uint32_t b)
{
    return sel(c, b, K(1), K(0));
}

static uint32_t as_f(SpvCtx *c, uint32_t u)
{
    return op1(c, OpBitcast, c->t_f32, u);
}

static uint32_t as_u(SpvCtx *c, uint32_t f)
{
    return op1(c, OpBitcast, c->t_u32, f);
}

/* Open `if (cond) {`; returns the label to pass to end_if(). */
static uint32_t begin_if(SpvCtx *c, uint32_t cond)
{
    uint32_t then_lbl = new_id(c), merge = new_id(c);

    regs_flush(c);
    g_assert(c->reg_depth < ARRAY_SIZE(c->reg_saved));
    c->reg_saved[c->reg_depth++] = c->reg;
    memset(c->reg.touched, 0, sizeof(c->reg.touched));
    EMIT(&c->body, OpSelectionMerge, merge, 0);
    EMIT(&c->body, OpBranchConditional, cond, then_lbl, merge);
    EMIT(&c->body, OpLabel, then_lbl);
    return merge;
}

static void end_if(SpvCtx *c, uint32_t merge)
{
    const SpvRegs *old = &c->reg_saved[--c->reg_depth];
    uint32_t i;

    regs_flush(c);
    EMIT(&c->body, OpBranch, merge);
    EMIT(&c->body, OpLabel, merge);
    /* What was known before still holds, except what the branch wrote. */
    c->reg.exec_nz = c->reg.touched[REG_EXEC] ? 0 : old->exec_nz;
    for (i = 0; i < REG_SLOTS; i++) {
        c->reg.val[i] = c->reg.touched[i] ? 0 : old->val[i];
        c->reg.touched[i] |= old->touched[i];
    }
}

static bool reject(SpvCtx *c, const char *why)
{
    if (!c->why) {
        c->why = why;
    }
    return false;
}

static void declare_var(SpvBuf *b, uint32_t ptr_type, uint32_t id,
                        uint32_t storage)
{
    EMIT(b, OpVariable, ptr_type, id, storage);
}

static uint32_t pointer_type(SpvCtx *c, uint32_t storage, uint32_t type)
{
    uint32_t id = new_id(c);
    EMIT(&c->types, OpTypePointer, id, storage, type);
    return id;
}

static void decorate(SpvCtx *c, uint32_t id, uint32_t dec, uint32_t val)
{
    EMIT(&c->dec, OpDecorate, id, dec, val);
}

/* ---------------------------------------------------------------- registers */

static uint32_t reg_ptr(SpvCtx *c, uint32_t slot, uint32_t array, uint32_t n)
{
    if (!c->reg_made[slot]) {
        c->reg_made[slot] = true;
        EMIT(&c->ptrs, OpAccessChain, c->t_ptr_fn_u32, c->reg_ids + slot,
             array, K(n));
    }
    return c->reg_ids + slot;
}

static uint32_t sgpr_ptr(SpvCtx *c, uint32_t n)
{
    g_assert(n < REG_VGPR);
    return reg_ptr(c, n, c->v_sgpr, n);
}

static uint32_t vgpr_ptr(SpvCtx *c, uint32_t n)
{
    return reg_ptr(c, REG_VGPR + (n & 255u), c->v_vgpr, n & 255u);
}

/* EXEC is known to be 1 here. */
static bool exec_full(SpvCtx *c)
{
    return c->reg.val[REG_EXEC] == K(1);
}

static uint32_t exec_bool(SpvCtx *c)
{
    if (exec_full(c)) {
        return c->c_true;
    }
    if (!c->reg.exec_nz) {
        c->reg.exec_nz = nz(c, load(c, c->t_u32, c->v_exec));
    }
    return c->reg.exec_nz;
}

static bool is_sgpr_code(uint32_t code)
{
    return code <= 124u;
}

static bool is_mask_code(uint32_t code)
{
    return code == 126u;
}

static uint32_t rd(SpvCtx *c, uint32_t code, uint32_t lit)
{
    uint32_t v;

    if (code >= 256u) {
        if (c->bary_live[(code - 256u) & 255u]) {
            reject(c, "barycentric register used outside v_interp");
        }
        return load(c, c->t_u32, vgpr_ptr(c, code - 256u));
    }
    if (is_sgpr_code(code)) {
        return load(c, c->t_u32, sgpr_ptr(c, code));
    }
    switch (code) {
    case 125: case 127: return K(0);
    case 126: return load(c, c->t_u32, c->v_exec);
    case 251:
        return from_bool(c, B2(OpIEqual,
                               U2(OpBitwiseAnd,
                                  load(c, c->t_u32, sgpr_ptr(c, 106u)), K(1)),
                               K(0)));
    case 252:
        return from_bool(c, B2(OpIEqual, load(c, c->t_u32, c->v_exec), K(0)));
    case 253: return load(c, c->t_u32, c->v_scc);
    default:
        if (!rdna_const_operand(code, lit, &v)) {
            reject(c, "unsupported source operand");
            v = 0;
        }
        return K(v);
    }
}

/* High half of a 64-bit source operand. */
static uint32_t rd_hi(SpvCtx *c, uint32_t code)
{
    if (code >= 256u) {
        return load(c, c->t_u32, vgpr_ptr(c, code - 256u + 1u));
    }
    if (is_sgpr_code(code)) {
        return load(c, c->t_u32, sgpr_ptr(c, code + 1u));
    }
    return K((code >= 193u && code <= 208u) ? 0xffffffffu : 0u);
}

static void wr_s(SpvCtx *c, uint32_t code, uint32_t val)
{
    if (is_sgpr_code(code)) {
        c->origin[code] = ORIGIN_NONE;
        store(c, sgpr_ptr(c, code), val);
    } else if (code == 126u) {
        store(c, c->v_exec, val == K(1) || val == K(~0u)
                            ? K(1) : U2(OpBitwiseAnd, val, K(1)));
    }
}

/* VGPR write, masked by EXEC. */
static void wr_v(SpvCtx *c, uint32_t reg, uint32_t val)
{
    uint32_t ptr = vgpr_ptr(c, reg);

    c->bary_live[reg & 255u] = false;
    if (!exec_full(c)) {
        val = sel(c, exec_bool(c), val, load(c, c->t_u32, ptr));
    }
    store(c, ptr, val);
}

static uint32_t ubo_load(SpvCtx *c, uint32_t dword)
{
    uint32_t ptr = new_id(c);

    EMIT(&c->body, OpAccessChain, c->t_ptr_ubo_u32, ptr, c->v_ubo,
         K(0), K(dword / 4u), K(dword % 4u));
    return load(c, c->t_u32, ptr);
}

/* ---------------------------------------------------------------------- ALU */

static uint32_t bfe_common(SpvCtx *c, uint32_t a, uint32_t off, uint32_t width,
                           bool sign)
{
    /* width in 1..32, off + width <= 32 */
    uint32_t up = U2(OpISub, U2(OpISub, K(32), off), width);
    uint32_t sh = U2(OpShiftLeftLogical, a, up);

    return U2(sign ? OpShiftRightArithmetic : OpShiftRightLogical, sh,
              U2(OpISub, K(32), width));
}

static uint32_t mul_hi(SpvCtx *c, uint32_t a, uint32_t b, bool sign)
{
    uint32_t pair = op2(c, sign ? OpSMulExtended : OpUMulExtended,
                        c->t_pair, a, b);

    return extract(c, c->t_u32, pair, 1);
}

static uint32_t sat_to_int(SpvCtx *c, uint32_t f, bool sign)
{
    /* NMax/NMin return the non-NaN operand, so NaN converts to 0. */
    uint32_t isnan_ = op1(c, OpIsNan, c->t_bool, f);
    uint32_t lo = const_f32(c, sign ? 0xcf000000u : 0u);
    uint32_t hi = const_f32(c, sign ? 0x4effffffu : 0x4f7fffffu);
    uint32_t big = B2(OpFOrdGreaterThan, f, hi);
    uint32_t clamped = ext2(c, GlslNMin, c->t_f32,
                            ext2(c, GlslNMax, c->t_f32, f, lo), hi);
    uint32_t conv = op1(c, sign ? OpConvertFToS : OpConvertFToU, c->t_u32,
                        clamped);
    uint32_t r = sel(c, big, K(sign ? 0x7fffffffu : 0xffffffffu), conv);

    return sel(c, isnan_, K(0), r);
}

static uint32_t pack_half(SpvCtx *c, uint32_t fa, uint32_t fb)
{
    uint32_t vec = op2(c, OpCompositeConstruct, c->t_vec2, fa, fb);

    return ext1(c, GlslPackHalf2x16, c->t_u32, vec);
}

static uint32_t legacy_mul(SpvCtx *c, uint32_t fa, uint32_t fb)
{
    uint32_t zero = const_f32(c, 0);
    uint32_t any = op2(c, OpLogicalOr, c->t_bool,
                       B2(OpFOrdEqual, fa, zero), B2(OpFOrdEqual, fb, zero));

    return op3(c, OpSelect, c->t_f32, any, zero, F2(OpFMul, fa, fb));
}

/*
 * Lower one 32-bit operation. *flag is set to a 0/1 value when SCC/carry is
 * not simply "result != 0". Returns 0 if the operation is not translated.
 */
static uint32_t lower_alu(SpvCtx *c, uint32_t alu, uint32_t a, uint32_t b,
                          uint32_t d, uint32_t cin, uint32_t *flag)
{
    uint32_t r, t;

    *flag = 0;
    switch (alu) {
    case RDNA_A_MOV:
    case RDNA_A_WQM:            /* quad of one lane: bit 0 is unchanged */
        return a;
    case RDNA_A_NOT: return op1(c, OpNot, c->t_u32, a);
    case RDNA_A_BREV: return op1(c, OpBitReverse, c->t_u32, a);
    case RDNA_A_BCNT1: return op1(c, OpBitCount, c->t_u32, a);
    case RDNA_A_BCNT0:
        return U2(OpISub, K(32), op1(c, OpBitCount, c->t_u32, a));
    case RDNA_A_FF1: return ext1(c, GlslFindILsb, c->t_u32, a);
    case RDNA_A_FF0:
        return ext1(c, GlslFindILsb, c->t_u32, op1(c, OpNot, c->t_u32, a));
    case RDNA_A_FFBH_U:
        t = U2(OpISub, K(31), ext1(c, GlslFindUMsb, c->t_u32, a));
        return sel(c, nz(c, a), t, K(0xffffffffu));
    case RDNA_A_SEXT8: return op3(c, OpBitFieldSExtract, c->t_u32, a, K(0), K(8));
    case RDNA_A_SEXT16:
        return op3(c, OpBitFieldSExtract, c->t_u32, a, K(0), K(16));
    case RDNA_A_ABS_I: return ext1(c, GlslSAbs, c->t_u32, a);
    case RDNA_A_BITSET0:
    case RDNA_A_BITSET1:
        t = U2(OpShiftLeftLogical, K(1), U2(OpBitwiseAnd, a, K(31)));
        return alu == RDNA_A_BITSET1
               ? U2(OpBitwiseOr, d, t)
               : U2(OpBitwiseAnd, d, op1(c, OpNot, c->t_u32, t));

    case RDNA_A_ADD:
        r = U2(OpIAdd, a, b);
        *flag = from_bool(c, B2(OpULessThan, r, a));
        return r;
    case RDNA_A_SUB:
        r = U2(OpISub, a, b);
        *flag = from_bool(c, B2(OpULessThan, a, b));
        return r;
    case RDNA_A_RSUB:
        r = U2(OpISub, b, a);
        *flag = from_bool(c, B2(OpULessThan, b, a));
        return r;
    case RDNA_A_ADD_I:
        r = U2(OpIAdd, a, b);
        t = U2(OpBitwiseAnd, op1(c, OpNot, c->t_u32, U2(OpBitwiseXor, a, b)),
               U2(OpBitwiseXor, a, r));
        *flag = U2(OpShiftRightLogical, t, K(31));
        return r;
    case RDNA_A_SUB_I:
        r = U2(OpISub, a, b);
        t = U2(OpBitwiseAnd, U2(OpBitwiseXor, a, b), U2(OpBitwiseXor, a, r));
        *flag = U2(OpShiftRightLogical, t, K(31));
        return r;
    case RDNA_A_ADDC:
        t = U2(OpIAdd, a, b);
        r = U2(OpIAdd, t, cin);
        *flag = U2(OpBitwiseOr, from_bool(c, B2(OpULessThan, t, a)),
                   from_bool(c, B2(OpULessThan, r, t)));
        return r;
    case RDNA_A_SUBB:
        t = U2(OpISub, a, b);
        r = U2(OpISub, t, cin);
        *flag = U2(OpBitwiseOr, from_bool(c, B2(OpULessThan, a, b)),
                   from_bool(c, B2(OpULessThan, t, cin)));
        return r;
    case RDNA_A_MIN_I:
    case RDNA_A_MIN_U:
    case RDNA_A_MAX_I:
    case RDNA_A_MAX_U:
        t = B2(alu == RDNA_A_MIN_I ? OpSLessThan :
               alu == RDNA_A_MIN_U ? OpULessThan :
               alu == RDNA_A_MAX_I ? OpSGreaterThan : OpUGreaterThan, a, b);
        *flag = from_bool(c, t);
        return sel(c, t, a, b);
    case RDNA_A_CSELECT: return sel(c, nz(c, cin), a, b);
    case RDNA_A_CMOV: return sel(c, nz(c, cin), a, d);
    case RDNA_A_CNDMASK: return sel(c, nz(c, cin), b, a);
    case RDNA_A_AND: return U2(OpBitwiseAnd, a, b);
    case RDNA_A_OR: return U2(OpBitwiseOr, a, b);
    case RDNA_A_XOR: return U2(OpBitwiseXor, a, b);
    case RDNA_A_ANDN2:
        return U2(OpBitwiseAnd, a, op1(c, OpNot, c->t_u32, b));
    case RDNA_A_ORN2: return U2(OpBitwiseOr, a, op1(c, OpNot, c->t_u32, b));
    case RDNA_A_ANDN1:
        return U2(OpBitwiseAnd, op1(c, OpNot, c->t_u32, a), b);
    case RDNA_A_ORN1: return U2(OpBitwiseOr, op1(c, OpNot, c->t_u32, a), b);
    case RDNA_A_NAND: return op1(c, OpNot, c->t_u32, U2(OpBitwiseAnd, a, b));
    case RDNA_A_NOR: return op1(c, OpNot, c->t_u32, U2(OpBitwiseOr, a, b));
    case RDNA_A_XNOR: return op1(c, OpNot, c->t_u32, U2(OpBitwiseXor, a, b));
    case RDNA_A_LSHL:
        return U2(OpShiftLeftLogical, a, U2(OpBitwiseAnd, b, K(31)));
    case RDNA_A_LSHR:
        return U2(OpShiftRightLogical, a, U2(OpBitwiseAnd, b, K(31)));
    case RDNA_A_ASHR:
        return U2(OpShiftRightArithmetic, a, U2(OpBitwiseAnd, b, K(31)));
    case RDNA_A_BFM:
        t = U2(OpISub, U2(OpShiftLeftLogical, K(1),
                          U2(OpBitwiseAnd, a, K(31))), K(1));
        return U2(OpShiftLeftLogical, t, U2(OpBitwiseAnd, b, K(31)));
    case RDNA_A_MUL_LO: return U2(OpIMul, a, b);
    case RDNA_A_MUL_HI_U: return mul_hi(c, a, b, false);
    case RDNA_A_MUL_HI_I: return mul_hi(c, a, b, true);
    case RDNA_A_ABSDIFF:
        return sel(c, B2(OpSGreaterThan, a, b), U2(OpISub, a, b),
                   U2(OpISub, b, a));
    case RDNA_A_PACK_LL:
    case RDNA_A_PACK_B32_F16:
        return U2(OpBitwiseOr, U2(OpBitwiseAnd, a, K(0xffff)),
                  U2(OpShiftLeftLogical, b, K(16)));
    case RDNA_A_PACK_LH:
        return U2(OpBitwiseOr, U2(OpBitwiseAnd, a, K(0xffff)),
                  U2(OpBitwiseAnd, b, K(0xffff0000u)));
    case RDNA_A_PACK_HH:
        return U2(OpBitwiseOr, U2(OpShiftRightLogical, a, K(16)),
                  U2(OpBitwiseAnd, b, K(0xffff0000u)));
    case RDNA_A_SBFE_U:
    case RDNA_A_SBFE_I: {
        uint32_t off = U2(OpBitwiseAnd, b, K(31));
        uint32_t width = U2(OpBitwiseAnd, U2(OpShiftRightLogical, b, K(16)),
                            K(0x7f));
        uint32_t w = ext2(c, GlslUMin, c->t_u32, width,
                          U2(OpISub, K(32), off));
        return sel(c, nz(c, width),
                   bfe_common(c, a, off, w, alu == RDNA_A_SBFE_I), K(0));
    }
    case RDNA_A_BCNT_ADD:
        return U2(OpIAdd, op1(c, OpBitCount, c->t_u32, a), b);

    case RDNA_A_LSHL_ADD: {
        uint32_t sh = U2(OpBitwiseAnd, b, K(31));
        uint32_t lo = U2(OpShiftLeftLogical, a, sh);
        uint32_t lost = sel(c, nz(c, sh),
                            U2(OpShiftRightLogical, a, U2(OpISub, K(32), sh)),
                            K(0));
        r = U2(OpIAdd, lo, d);
        *flag = U2(OpBitwiseOr, from_bool(c, nz(c, lost)),
                   from_bool(c, B2(OpULessThan, r, lo)));
        return r;
    }
    case RDNA_A_ADD_LSHL:
        return U2(OpShiftLeftLogical, U2(OpIAdd, a, b),
                  U2(OpBitwiseAnd, d, K(31)));
    case RDNA_A_XAD: return U2(OpIAdd, U2(OpBitwiseXor, a, b), d);
    case RDNA_A_ADD3: return U2(OpIAdd, U2(OpIAdd, a, b), d);
    case RDNA_A_LSHL_OR:
        return U2(OpBitwiseOr,
                  U2(OpShiftLeftLogical, a, U2(OpBitwiseAnd, b, K(31))), d);
    case RDNA_A_AND_OR: return U2(OpBitwiseOr, U2(OpBitwiseAnd, a, b), d);
    case RDNA_A_OR3: return U2(OpBitwiseOr, U2(OpBitwiseOr, a, b), d);
    case RDNA_A_XOR3: return U2(OpBitwiseXor, U2(OpBitwiseXor, a, b), d);
    case RDNA_A_BFE_U:
    case RDNA_A_BFE_I: {
        bool sign = alu == RDNA_A_BFE_I;
        uint32_t off = U2(OpBitwiseAnd, b, K(31));
        uint32_t width = U2(OpBitwiseAnd, d, K(31));
        uint32_t narrow = bfe_common(c, a, off, width, sign);
        uint32_t open = U2(sign ? OpShiftRightArithmetic : OpShiftRightLogical,
                           a, off);
        uint32_t fits = B2(OpULessThan, U2(OpIAdd, off, width), K(32));
        return sel(c, nz(c, width), sel(c, fits, narrow, open), K(0));
    }
    case RDNA_A_BFI:
        return U2(OpBitwiseOr, U2(OpBitwiseAnd, a, b),
                  U2(OpBitwiseAnd, op1(c, OpNot, c->t_u32, a), d));
    case RDNA_A_ALIGNBIT:
    case RDNA_A_ALIGNBYTE: {
        uint32_t sh = alu == RDNA_A_ALIGNBIT
            ? U2(OpBitwiseAnd, d, K(31))
            : U2(OpIMul, U2(OpBitwiseAnd, d, K(3)), K(8));
        t = U2(OpBitwiseOr, U2(OpShiftRightLogical, b, sh),
               U2(OpShiftLeftLogical, a, U2(OpISub, K(32), sh)));
        return sel(c, nz(c, sh), t, b);
    }
    case RDNA_A_SAD_U32:
        t = sel(c, B2(OpUGreaterThan, a, b), U2(OpISub, a, b),
                U2(OpISub, b, a));
        return U2(OpIAdd, t, d);
    case RDNA_A_MUL_U24:
    case RDNA_A_MAD_U24:
        r = U2(OpIMul, U2(OpBitwiseAnd, a, K(0xffffff)),
               U2(OpBitwiseAnd, b, K(0xffffff)));
        return alu == RDNA_A_MAD_U24 ? U2(OpIAdd, r, d) : r;
    case RDNA_A_MUL_I24:
    case RDNA_A_MAD_I24:
        r = U2(OpIMul,
               op3(c, OpBitFieldSExtract, c->t_u32, a, K(0), K(24)),
               op3(c, OpBitFieldSExtract, c->t_u32, b, K(0), K(24)));
        return alu == RDNA_A_MAD_I24 ? U2(OpIAdd, r, d) : r;
    case RDNA_A_MULHI_U24:
        return mul_hi(c, U2(OpBitwiseAnd, a, K(0xffffff)),
                      U2(OpBitwiseAnd, b, K(0xffffff)), false);
    case RDNA_A_MULHI_I24:
        return mul_hi(c,
                      op3(c, OpBitFieldSExtract, c->t_u32, a, K(0), K(24)),
                      op3(c, OpBitFieldSExtract, c->t_u32, b, K(0), K(24)),
                      true);
    case RDNA_A_MIN3_I:
        return ext2(c, GlslSMin, c->t_u32, a, ext2(c, GlslSMin, c->t_u32, b, d));
    case RDNA_A_MIN3_U:
        return ext2(c, GlslUMin, c->t_u32, a, ext2(c, GlslUMin, c->t_u32, b, d));
    case RDNA_A_MAX3_I:
        return ext2(c, GlslSMax, c->t_u32, a, ext2(c, GlslSMax, c->t_u32, b, d));
    case RDNA_A_MAX3_U:
        return ext2(c, GlslUMax, c->t_u32, a, ext2(c, GlslUMax, c->t_u32, b, d));
    case RDNA_A_MED3_I:
    case RDNA_A_MED3_U: {
        uint32_t mn = alu == RDNA_A_MED3_I ? GlslSMin : GlslUMin;
        uint32_t mx = alu == RDNA_A_MED3_I ? GlslSMax : GlslUMax;
        return ext2(c, mx, c->t_u32, ext2(c, mn, c->t_u32, a, b),
                    ext2(c, mn, c->t_u32, ext2(c, mx, c->t_u32, a, b), d));
    }
    default:
        break;
    }

    switch (alu) {
    case RDNA_A_FADD: return as_u(c, F2(OpFAdd, as_f(c, a), as_f(c, b)));
    case RDNA_A_FSUB: return as_u(c, F2(OpFSub, as_f(c, a), as_f(c, b)));
    case RDNA_A_FMUL: return as_u(c, F2(OpFMul, as_f(c, a), as_f(c, b)));
    case RDNA_A_FMUL_LEGACY:
        return as_u(c, legacy_mul(c, as_f(c, a), as_f(c, b)));
    case RDNA_A_FMIN:
        return as_u(c, ext2(c, GlslNMin, c->t_f32, as_f(c, a), as_f(c, b)));
    case RDNA_A_FMAX:
        return as_u(c, ext2(c, GlslNMax, c->t_f32, as_f(c, a), as_f(c, b)));
    case RDNA_A_FMA: {
        uint32_t id = new_id(c), fa = as_f(c, a), fb = as_f(c, b);
        uint32_t fd = as_f(c, d);
        EMIT(&c->body, OpExtInst, c->t_f32, id, c->glsl, GlslFma, fa, fb, fd);
        return as_u(c, id);
    }
    case RDNA_A_FMA_LEGACY:
        return as_u(c, F2(OpFAdd, legacy_mul(c, as_f(c, a), as_f(c, b)),
                          as_f(c, d)));
    case RDNA_A_FMIN3:
    case RDNA_A_FMAX3: {
        uint32_t inst = alu == RDNA_A_FMIN3 ? GlslNMin : GlslNMax;
        return as_u(c, ext2(c, inst, c->t_f32, as_f(c, a),
                            ext2(c, inst, c->t_f32, as_f(c, b), as_f(c, d))));
    }
    case RDNA_A_FMED3: {
        uint32_t fa = as_f(c, a), fb = as_f(c, b), fd = as_f(c, d);
        uint32_t lo = ext2(c, GlslNMin, c->t_f32, fa, fb);
        uint32_t hi = ext2(c, GlslNMax, c->t_f32, fa, fb);
        return as_u(c, ext2(c, GlslNMax, c->t_f32, lo,
                            ext2(c, GlslNMin, c->t_f32, hi, fd)));
    }
    case RDNA_A_FRACT: {
        uint32_t fa = as_f(c, a);
        t = F2(OpFSub, fa, ext1(c, GlslFloor, c->t_f32, fa));
        return as_u(c, ext2(c, GlslNMin, c->t_f32, t,
                            const_f32(c, 0x3f7fffffu)));
    }
    case RDNA_A_TRUNC: return as_u(c, ext1(c, GlslTrunc, c->t_f32, as_f(c, a)));
    case RDNA_A_CEIL: return as_u(c, ext1(c, GlslCeil, c->t_f32, as_f(c, a)));
    case RDNA_A_RNDNE:
        return as_u(c, ext1(c, GlslRoundEven, c->t_f32, as_f(c, a)));
    case RDNA_A_FLOOR: return as_u(c, ext1(c, GlslFloor, c->t_f32, as_f(c, a)));
    case RDNA_A_EXP2: return as_u(c, ext1(c, GlslExp2, c->t_f32, as_f(c, a)));
    case RDNA_A_LOG2: return as_u(c, ext1(c, GlslLog2, c->t_f32, as_f(c, a)));
    case RDNA_A_RCP:
        return as_u(c, F2(OpFDiv, const_f32(c, 0x3f800000u), as_f(c, a)));
    case RDNA_A_RSQ:
        return as_u(c, F2(OpFDiv, const_f32(c, 0x3f800000u),
                          ext1(c, GlslSqrt, c->t_f32, as_f(c, a))));
    case RDNA_A_SQRT: return as_u(c, ext1(c, GlslSqrt, c->t_f32, as_f(c, a)));
    case RDNA_A_SIN:
    case RDNA_A_COS:
        t = F2(OpFMul, as_f(c, a), const_f32(c, 0x40c90fdbu));
        return as_u(c, ext1(c, alu == RDNA_A_SIN ? GlslSin : GlslCos,
                            c->t_f32, t));
    case RDNA_A_LDEXP:
        return as_u(c, ext2(c, GlslLdexp, c->t_f32, as_f(c, a), b));
    case RDNA_A_U32_F32: return sat_to_int(c, as_f(c, a), false);
    case RDNA_A_I32_F32: return sat_to_int(c, as_f(c, a), true);
    case RDNA_A_RPI_I32:
        t = F2(OpFAdd, as_f(c, a), const_f32(c, 0x3f000000u));
        return sat_to_int(c, ext1(c, GlslFloor, c->t_f32, t), true);
    case RDNA_A_FLR_I32:
        return sat_to_int(c, ext1(c, GlslFloor, c->t_f32, as_f(c, a)), true);
    case RDNA_A_PKRTZ_F16:
        /*
         * PackHalf2x16 rounding is implementation defined, so only accept it
         * for colour export where the difference is at most one FP16 ulp.
         */
        if (c->stage != PROSPERO_STAGE_PS) {
            return 0;
        }
        return pack_half(c, as_f(c, a), as_f(c, b));
    case RDNA_A_F32_I32:
        return as_u(c, op1(c, OpConvertSToF, c->t_f32, a));
    case RDNA_A_F32_U32:
        return as_u(c, op1(c, OpConvertUToF, c->t_f32, a));
    case RDNA_A_F32_F16: {
        uint32_t vec = ext1(c, GlslUnpackHalf2x16, c->t_vec2, a);
        return as_u(c, extract(c, c->t_f32, vec, 0));
    }
    case RDNA_A_F32_UB0:
    case RDNA_A_F32_UB1:
    case RDNA_A_F32_UB2:
    case RDNA_A_F32_UB3:
        t = U2(OpBitwiseAnd,
               U2(OpShiftRightLogical, a, K((alu - RDNA_A_F32_UB0) * 8u)),
               K(0xff));
        return as_u(c, op1(c, OpConvertUToF, c->t_f32, t));
    default:
        return 0;
    }
}

static uint32_t apply_fmod(SpvCtx *c, uint32_t v, const RdnaInsn *in,
                           uint32_t i)
{
    if ((in->abs & (1u << i)) || rdna_dpp_mods(in, i, true)) {
        v = U2(OpBitwiseAnd, v, K(0x7fffffffu));
    }
    if ((in->neg & (1u << i)) || rdna_dpp_mods(in, i, false)) {
        v = U2(OpBitwiseXor, v, K(0x80000000u));
    }
    return v;
}

static uint32_t compare(SpvCtx *c, uint32_t cmp, uint32_t type, uint32_t a,
                        uint32_t b)
{
    static const uint32_t fops[16] = {
        0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual,
        OpFOrdGreaterThan, OpFOrdNotEqual, OpFOrdGreaterThanEqual, 0, 0,
        OpFUnordLessThan, OpFUnordEqual, OpFUnordLessThanEqual,
        OpFUnordGreaterThan, OpFUnordNotEqual, OpFUnordGreaterThanEqual, 0,
    };
    uint32_t op;

    if (cmp == RDNA_C_BITCMP0 || cmp == RDNA_C_BITCMP1) {
        uint32_t bit = U2(OpBitwiseAnd,
                          U2(OpShiftRightLogical, a,
                             U2(OpBitwiseAnd, b, K(31))), K(1));
        return B2(OpIEqual, bit, K(cmp == RDNA_C_BITCMP1));
    }
    if (cmp == RDNA_C_F) {
        return c->c_false;
    }
    if (cmp == RDNA_C_TRU) {
        return c->c_true;
    }
    if (type == RDNA_T_F32) {
        uint32_t fa = as_f(c, a), fb = as_f(c, b);
        if (cmp == RDNA_C_O || cmp == RDNA_C_U) {
            uint32_t un = op2(c, OpLogicalOr, c->t_bool,
                              op1(c, OpIsNan, c->t_bool, fa),
                              op1(c, OpIsNan, c->t_bool, fb));
            return cmp == RDNA_C_U ? un : op1(c, OpLogicalNot, c->t_bool, un);
        }
        return (cmp < 16u && fops[cmp]) ? B2(fops[cmp], fa, fb) : 0;
    }
    switch (cmp) {
    case RDNA_C_LT:
        op = type == RDNA_T_I32 ? OpSLessThan : OpULessThan;
        break;
    case RDNA_C_LE:
        op = type == RDNA_T_I32 ? OpSLessThanEqual : OpULessThanEqual;
        break;
    case RDNA_C_GT:
        op = type == RDNA_T_I32 ? OpSGreaterThan : OpUGreaterThan;
        break;
    case RDNA_C_GE:
        op = type == RDNA_T_I32 ? OpSGreaterThanEqual : OpUGreaterThanEqual;
        break;
    case RDNA_C_EQ: op = OpIEqual; break;
    case RDNA_C_LG: op = OpINotEqual; break;
    default: return 0;
    }
    return B2(op, a, b);
}

static bool is_bitwise(uint32_t alu)
{
    return alu == RDNA_A_MOV || alu == RDNA_A_NOT || alu == RDNA_A_WQM ||
           alu == RDNA_A_CSELECT ||
           (alu >= RDNA_A_AND && alu <= RDNA_A_XNOR);
}

/*
 * S_BFE_U64 / S_BFE_I64: offset = ctl[5:0], width = ctl[22:16] clamped to the
 * bits that are left, as rdna_eval_alu does.
 */
static void bfe64(SpvCtx *c, uint32_t lo, uint32_t hi, uint32_t ctl, bool sign,
                  uint32_t *out_lo, uint32_t *out_hi)
{
    uint32_t off = U2(OpBitwiseAnd, ctl, K(63));
    uint32_t w = ext2(c, GlslUMin, c->t_u32,
                      U2(OpBitwiseAnd, U2(OpShiftRightLogical, ctl, K(16)),
                         K(0x7f)),
                      U2(OpISub, K(64), off));
    uint32_t n = U2(OpBitwiseAnd, off, K(31));
    uint32_t big = B2(OpUGreaterThanEqual, off, K(32));
    uint32_t hi_n = U2(OpShiftRightLogical, hi, n);
    /* hi << (32 - n), without the undefined shift by 32 when n is 0 */
    uint32_t carry = U2(OpShiftLeftLogical, U2(OpShiftLeftLogical, hi, K(1)),
                        U2(OpISub, K(31), n));
    uint32_t v_lo = sel(c, big, hi_n,
                        U2(OpBitwiseOr, U2(OpShiftRightLogical, lo, n), carry));
    uint32_t v_hi = sel(c, big, K(0), hi_n);
    uint32_t part = U2(OpISub, U2(OpShiftLeftLogical, K(1),
                                  U2(OpBitwiseAnd, w, K(31))), K(1));
    uint32_t w_ge32 = B2(OpUGreaterThanEqual, w, K(32));
    uint32_t m_lo = sel(c, w_ge32, K(~0u), part);
    uint32_t m_hi = sel(c, w_ge32,
                        sel(c, B2(OpIEqual, w, K(64)), K(~0u), part), K(0));

    v_lo = U2(OpBitwiseAnd, v_lo, m_lo);
    v_hi = U2(OpBitwiseAnd, v_hi, m_hi);
    if (sign) {
        uint32_t top = U2(OpISub, w, K(1));     /* unused when w is 0 */
        uint32_t word = sel(c, B2(OpUGreaterThan, w, K(32)), v_hi, v_lo);
        uint32_t bit = U2(OpBitwiseAnd,
                          U2(OpShiftRightLogical, word,
                             U2(OpBitwiseAnd, top, K(31))), K(1));
        uint32_t fill = sel(c, nz(c, w), U2(OpISub, K(0), bit), K(0));

        v_lo = U2(OpBitwiseOr, v_lo,
                  U2(OpBitwiseAnd, fill, U2(OpBitwiseXor, m_lo, K(~0u))));
        v_hi = U2(OpBitwiseOr, v_hi,
                  U2(OpBitwiseAnd, fill, U2(OpBitwiseXor, m_hi, K(~0u))));
    }
    *out_lo = v_lo;
    *out_hi = v_hi;
}

static bool lower_salu(SpvCtx *c, const RdnaInsn *in)
{
    bool wide = in->dst_wide || (in->src_wide & 1u);
    bool mask = is_mask_code(in->dst);
    uint32_t src[3], hi[3], res, res_hi = 0, flag = 0, flag_hi = 0, scc, i;
    int from[2] = { ORIGIN_NONE, ORIGIN_NONE };

    for (i = 0; i < 3u; i++) {
        src[i] = hi[i] = K(0);
        if (i < in->nsrc) {
            src[i] = rd(c, in->src[i], in->lit);
            mask |= is_mask_code(in->src[i]);
            if (wide) {
                hi[i] = rd_hi(c, in->src[i]);
            }
        }
    }
    if (wide && !is_bitwise(in->alu) &&
        in->alu != RDNA_A_LSHL && in->alu != RDNA_A_LSHR &&
        in->alu != RDNA_A_SBFE_U && in->alu != RDNA_A_SBFE_I) {
        static char msg[96];
        snprintf(msg, sizeof(msg), "64-bit scalar arithmetic (alu=%u enc=%u)",
                 in->alu, in->enc);
        return reject(c, msg);
    }
    if (wide && (in->alu == RDNA_A_SBFE_U || in->alu == RDNA_A_SBFE_I)) {
        bfe64(c, src[0], hi[0], src[1], in->alu == RDNA_A_SBFE_I, &res, &res_hi);
        track_salu(c, in, true, from);
        wr_s(c, in->dst, res);
        if (in->dst_wide) {
            wr_s(c, in->dst + 1u, res_hi);
        }
        if (from[0] >= 0) {
            c->origin[in->dst] = (int16_t)from[0];
        }
        if (from[1] >= 0 && in->dst_wide && is_sgpr_code(in->dst + 1u)) {
            c->origin[in->dst + 1u] = (int16_t)from[1];
        }
        if (in->writes_scc) {
            store(c, c->v_scc,
                  from_bool(c, nz(c, U2(OpBitwiseOr, res, res_hi))));
        }
        return true;
    }
    if (wide && (in->alu == RDNA_A_LSHL || in->alu == RDNA_A_LSHR)) {
        uint32_t sh = U2(OpBitwiseAnd, src[1], K(63));
        uint32_t is_zero = B2(OpIEqual, sh, K(0));
        uint32_t ge32 = B2(OpUGreaterThanEqual, sh, K(32));
        uint32_t sh_lo = U2(OpBitwiseAnd, sh, K(31));
        uint32_t inv = U2(OpISub, K(32), sh_lo);
        uint32_t lo_s, hi_s;
        if (in->alu == RDNA_A_LSHR) {
            uint32_t small_lo = U2(OpBitwiseOr,
                                   U2(OpShiftRightLogical, src[0], sh_lo),
                                   U2(OpShiftLeftLogical, hi[0], inv));
            uint32_t small_hi = U2(OpShiftRightLogical, hi[0], sh_lo);
            uint32_t big_lo = U2(OpShiftRightLogical, hi[0], sh_lo);
            lo_s = sel(c, is_zero, src[0], sel(c, ge32, big_lo, small_lo));
            hi_s = sel(c, is_zero, hi[0], sel(c, ge32, K(0), small_hi));
        } else {
            uint32_t small_lo = U2(OpShiftLeftLogical, src[0], sh_lo);
            uint32_t small_hi = U2(OpBitwiseOr,
                                   U2(OpShiftLeftLogical, hi[0], sh_lo),
                                   U2(OpShiftRightLogical, src[0], inv));
            uint32_t big_hi = U2(OpShiftLeftLogical, src[0], sh_lo);
            lo_s = sel(c, is_zero, src[0], sel(c, ge32, K(0), small_lo));
            hi_s = sel(c, is_zero, hi[0], sel(c, ge32, big_hi, small_hi));
        }
        wr_s(c, in->dst, lo_s);
        if (in->dst_wide) {
            wr_s(c, in->dst + 1u, hi_s);
        }
        if (in->writes_scc) {
            uint32_t nz = B2(OpINotEqual, U2(OpBitwiseOr, lo_s, hi_s), K(0));
            store(c, c->v_scc, sel(c, nz, K(1), K(0)));
        }
        return true;
    }
    if (in->saveexec) {
        uint32_t old = load(c, c->t_u32, c->v_exec);
        res = lower_alu(c, in->alu, src[0], old, K(0), K(0), &flag);
        if (!res) {
            return reject(c, "saveexec operation");
        }
        res = U2(OpBitwiseAnd, res, K(1));
        wr_s(c, in->dst, old);
        if (in->dst_wide && is_sgpr_code(in->dst)) {
            wr_s(c, in->dst + 1u, K(0));
        }
        store(c, c->v_exec, res);
        store(c, c->v_scc, res);
        return true;
    }
    if (in->src2_is_dst) {
        src[2] = rd(c, in->dst, 0);
    }
    scc = load(c, c->t_u32, c->v_scc);
    res = lower_alu(c, in->alu, src[0], src[1], src[2], scc, &flag);
    if (!res) {
        return reject(c, "scalar ALU operation");
    }
    if (wide) {
        res_hi = lower_alu(c, in->alu, hi[0], hi[1], K(0), scc, &flag_hi);
    }
    /* Track constant/PC-relative SGPR values and last 32-bit add for ADDC. */
    if (in->alu == RDNA_A_MOV && in->nsrc && is_sgpr_code(in->dst)) {
        uint32_t cv;
        if (in->src[0] < 128u && is_sgpr_code(in->src[0])) {
            from[0] = origin_of(c, in->src[0]);
            if (in->dst_wide) {
                from[1] = origin_of(c, in->src[0] + 1u);
            }
        } else if (rdna_const_operand(in->src[0], in->lit, &cv)) {
            from[0] = node_add(c, RDNA_NODE_CONST, 0, 0, cv);
            if (in->dst_wide) {
                uint32_t cv_hi = (in->src[0] >= 193u && in->src[0] <= 208u)
                                 ? 0xffffffffu : 0u;
                from[1] = node_add(c, RDNA_NODE_CONST, 0, 0, cv_hi);
            }
        }
    } else if (in->alu == RDNA_A_ADD && in->nsrc >= 2u && !wide &&
               is_sgpr_code(in->dst)) {
        uint32_t cv;
        int o0 = in->src[0] < 128u ? origin_of(c, in->src[0]) : ORIGIN_NONE;
        int o1 = in->src[1] < 128u ? origin_of(c, in->src[1]) : ORIGIN_NONE;
        if (o0 >= 0 && rdna_const_operand(in->src[1], in->lit, &cv)) {
            from[0] = node_add(c, RDNA_NODE_ADD, (uint16_t)o0, 0, cv);
            c->last_add_node = (int16_t)o0;
            c->last_add_cv = cv;
        } else if (o1 >= 0 && rdna_const_operand(in->src[0], in->lit, &cv)) {
            from[0] = node_add(c, RDNA_NODE_ADD, (uint16_t)o1, 0, cv);
            c->last_add_node = (int16_t)o1;
            c->last_add_cv = cv;
        } else {
            c->last_add_node = ORIGIN_NONE;
        }
    } else if (in->alu == RDNA_A_ADDC && in->nsrc >= 2u && !wide &&
               is_sgpr_code(in->dst) && c->last_add_node >= 0) {
        uint32_t cv;
        int o0 = in->src[0] < 128u ? origin_of(c, in->src[0]) : ORIGIN_NONE;
        int o1 = in->src[1] < 128u ? origin_of(c, in->src[1]) : ORIGIN_NONE;
        if (o0 >= 0 && rdna_const_operand(in->src[1], in->lit, &cv) && cv == 0) {
            from[0] = node_add(c, RDNA_NODE_ADDC, (uint16_t)c->last_add_node,
                               (uint16_t)o0, c->last_add_cv);
        } else if (o1 >= 0 && rdna_const_operand(in->src[0], in->lit, &cv) && cv == 0) {
            from[0] = node_add(c, RDNA_NODE_ADDC, (uint16_t)c->last_add_node,
                               (uint16_t)o1, c->last_add_cv);
        }
        c->last_add_node = ORIGIN_NONE;
    } else if (in->writes_scc) {
        c->last_add_node = ORIGIN_NONE;
    }
    if (from[0] < 0 && !wide && !in->reads_cin && !in->src2_is_dst &&
        in->nsrc > 0 && is_sgpr_code(in->dst)) {
        uint32_t cv[3] = { 0, 0, 0 };
        bool all_const = true;
        for (i = 0; i < in->nsrc; i++) {
            if (rdna_const_operand(in->src[i], in->lit, &cv[i])) {
                continue;
            }
            if (in->src[i] < 128u && is_sgpr_code(in->src[i])) {
                int o = origin_of(c, in->src[i]);
                if (o >= 0 && c->mod->nodes[o].kind == RDNA_NODE_CONST) {
                    cv[i] = c->mod->nodes[o].value;
                    continue;
                }
            }
            all_const = false;
            break;
        }
        if (all_const) {
            uint64_t val = 0;
            int eflag = 0;
            if (rdna_eval_alu(in->alu, false, cv[0], cv[1], cv[2], 0,
                              &val, &eflag)) {
                from[0] = node_add(c, RDNA_NODE_CONST, 0, 0, (uint32_t)val);
            }
        }
    }
    if (from[0] < 0 && !wide) {
        track_salu(c, in, false, from);
    }
    wr_s(c, in->dst, res);
    if (in->dst_wide) {
        wr_s(c, in->dst + 1u, res_hi);
    }
    if (from[0] >= 0 && is_sgpr_code(in->dst)) {
        c->origin[in->dst] = (int16_t)from[0];
    }
    if (from[1] >= 0 && is_sgpr_code(in->dst + 1u)) {
        c->origin[in->dst + 1u] = (int16_t)from[1];
    }
    if (in->writes_scc) {
        if (!flag) {
            uint32_t v = res;
            if (mask) {
                v = U2(OpBitwiseAnd, res, K(1));
            } else if (wide) {
                v = U2(OpBitwiseOr, res, res_hi);
            }
            flag = from_bool(c, nz(c, v));
        }
        store(c, c->v_scc, flag);
    }
    return true;
}

static uint32_t spv_sdwa_select(SpvCtx *c, uint32_t v, uint8_t sel, bool sext)
{
    if (sel <= 3u) {
        uint32_t shift = sel * 8u;
        if (sext) {
            return op3(c, OpBitFieldSExtract, c->t_u32, v, K(shift), K(8));
        }
        if (shift) {
            v = U2(OpShiftRightLogical, v, K(shift));
        }
        return U2(OpBitwiseAnd, v, K(0xffu));
    }
    if (sel <= 5u) {
        uint32_t shift = (sel - 4u) * 16u;
        if (sext) {
            return op3(c, OpBitFieldSExtract, c->t_u32, v, K(shift), K(16));
        }
        if (shift) {
            v = U2(OpShiftRightLogical, v, K(shift));
        }
        return U2(OpBitwiseAnd, v, K(0xffffu));
    }
    return v;
}

static uint32_t spv_sdwa_merge(SpvCtx *c, uint32_t old, uint32_t v,
                               uint8_t sel, uint8_t unused)
{
    unsigned width = (sel <= 3u) ? 8u : 16u;
    unsigned shift = (sel <= 3u) ? sel * 8u : (sel - 4u) * 16u;
    uint32_t mask, field;

    if (sel >= 6u) {
        return v;
    }
    mask = ((1u << width) - 1u) << shift;
    field = shift ? U2(OpShiftLeftLogical, v, K(shift)) : v;
    field = U2(OpBitwiseAnd, field, K(mask));
    if (unused == 2u) {                         /* preserve */
        return U2(OpBitwiseOr, U2(OpBitwiseAnd, old, K(~mask)), field);
    }
    if (unused == 1u && shift + width < 32u) {  /* sign extend upwards */
        uint32_t sign = op3(c, OpBitFieldSExtract, c->t_u32, v,
                            K(width - 1u), K(1));
        uint32_t ext = U2(OpBitwiseAnd, sign, K(~0u << (shift + width)));
        return U2(OpBitwiseOr, field, ext);
    }
    return field;
}

static uint32_t spv_dpp_src0(SpvCtx *c, const RdnaInsn *in, uint32_t v)
{
    uint32_t enc = in->w[0] & 0x1ffu, x = in->w[1];
    uint32_t ctrl = (x >> 8) & 0x1ffu;
    uint32_t rm = (x >> 28) & 0xfu, bm = (x >> 24) & 0xfu;
    uint32_t s0, s1, s2, s3;

    /*
     * A compute quad is four consecutive lanes. All of them must be at the
     * same instruction, so only programs without branches qualify.
     */
    if ((c->stage != PROSPERO_STAGE_PS &&
         !(c->stage == PROSPERO_STAGE_CS && c->straight)) || enc != 250u ||
        rm != 0xfu || bm != 0xfu || ctrl >= 0x100u) {
        reject(c, "DPP");
        return 0;
    }
    s0 = ctrl & 3u;
    s1 = (ctrl >> 2) & 3u;
    s2 = (ctrl >> 4) & 3u;
    s3 = (ctrl >> 6) & 3u;
    if (s0 == 0u && s1 == 1u && s2 == 2u && s3 == 3u) {
        return v;
    }
    c->subgroup_quad = true;
    if (s0 == s1 && s1 == s2 && s2 == s3) {
        uint32_t id = new_id(c);
        EMIT(&c->body, OpGroupNonUniformQuadBroadcast, c->t_u32, id,
             K(3), v, K(s0));
        return id;
    }
    if (ctrl == 0xb1u || ctrl == 0x4eu || ctrl == 0x1bu) {
        uint32_t dir = ctrl == 0xb1u ? 0u : (ctrl == 0x4eu ? 1u : 2u);
        uint32_t id = new_id(c);
        EMIT(&c->body, OpGroupNonUniformQuadSwap, c->t_u32, id,
             K(3), v, K(dir));
        return id;
    }
    reject(c, "DPP");
    return 0;
}

static bool lower_valu(SpvCtx *c, const RdnaInsn *in)
{
    bool fin = rdna_alu_float_in(in->alu);
    uint32_t src[3], res, flag = 0, cin, i;

    if (in->alu == RDNA_A_MAD_U64 && !in->dpp && !in->sdwa && !in->clamp) {
        uint32_t a = rd(c, in->src[0], in->lit);
        uint32_t b = rd(c, in->src[1], in->lit);
        uint32_t c_lo = rd(c, in->src[2], in->lit);
        uint32_t c_hi = rd_hi(c, in->src[2]);
        uint32_t pair = op2(c, OpUMulExtended, c->t_pair, a, b);
        uint32_t p_lo = extract(c, c->t_u32, pair, 0);
        uint32_t p_hi = extract(c, c->t_u32, pair, 1);
        uint32_t s_lo = U2(OpIAdd, p_lo, c_lo);
        uint32_t c0 = from_bool(c, B2(OpULessThan, s_lo, p_lo));
        uint32_t s_hi1 = U2(OpIAdd, p_hi, c_hi);
        uint32_t c1 = from_bool(c, B2(OpULessThan, s_hi1, p_hi));
        uint32_t s_hi = U2(OpIAdd, s_hi1, c0);
        uint32_t c2 = from_bool(c, B2(OpULessThan, s_hi, s_hi1));
        uint32_t carry = U2(OpBitwiseOr, c1, c2);

        wr_v(c, in->dst, s_lo);
        wr_v(c, in->dst + 1u, s_hi);
        if (in->writes_carry) {
            wr_s(c, in->sdst,
                 U2(OpBitwiseAnd, carry, load(c, c->t_u32, c->v_exec)));
        }
        return true;
    }
    if (in->dst_wide || in->src_wide) {
        return reject(c, "64-bit vector ALU");
    }
    cin = in->reads_cin
          ? U2(OpBitwiseAnd, rd(c, in->src[2], in->lit), K(1)) : K(0);
    for (i = 0; i < 3u; i++) {
        src[i] = K(0);
        if (i < in->nsrc) {
            src[i] = rd(c, in->src[i], in->lit);
            if (in->dpp && i == 0u) {
                src[0] = spv_dpp_src0(c, in, src[0]);
                if (!src[0]) {
                    return false;
                }
            }
            if (in->sdwa && i < 2u) {
                src[i] = spv_sdwa_select(c, src[i], in->src_sel[i],
                                         in->sext[i]);
            }
            if (fin || in->alu == RDNA_A_CNDMASK || in->alu == RDNA_A_MOV) {
                src[i] = apply_fmod(c, src[i], in, i);
            }
        }
    }
    if (in->src2_is_dst) {
        src[2] = load(c, c->t_u32, vgpr_ptr(c, in->dst));
    }
    res = lower_alu(c, in->alu, src[0], src[1], src[2], cin, &flag);
    if (!res) {
        return reject(c, "vector ALU operation");
    }
    if (rdna_alu_float_out(in->alu) && (in->omod || in->clamp)) {
        uint32_t f = as_f(c, res);
        if (in->omod) {
            uint32_t k = in->omod == 1 ? 0x40000000u
                         : in->omod == 2 ? 0x40800000u : 0x3f000000u;
            f = F2(OpFMul, f, const_f32(c, k));
        }
        if (in->clamp) {
            f = ext2(c, GlslNMin, c->t_f32,
                     ext2(c, GlslNMax, c->t_f32, f, const_f32(c, 0)),
                     const_f32(c, 0x3f800000u));
        }
        res = as_u(c, f);
    } else if (in->clamp && !rdna_alu_float_out(in->alu)) {
        return reject(c, "integer clamp");
    }
    if (in->sdwa) {
        uint32_t old = load(c, c->t_u32, vgpr_ptr(c, in->dst));
        res = spv_sdwa_merge(c, old, res, in->dst_sel, in->dst_unused);
    }
    wr_v(c, in->dst, res);
    if (in->writes_carry) {
        if (!flag) {
            return reject(c, "carry-out operation");
        }
        wr_s(c, in->sdst,
             U2(OpBitwiseAnd, flag, load(c, c->t_u32, c->v_exec)));
    }
    return true;
}

static bool lower_vcmp(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t src[2], res, bit, i;

    if (in->cmp_type == RDNA_T_U64) {
        return reject(c, "64-bit vector compare");
    }
    for (i = 0; i < 2u; i++) {
        src[i] = rd(c, in->src[i], in->lit);
        if (in->dpp && i == 0u) {
            src[0] = spv_dpp_src0(c, in, src[0]);
            if (!src[0]) {
                return false;
            }
        }
        if (in->sdwa) {
            src[i] = spv_sdwa_select(c, src[i], in->src_sel[i], in->sext[i]);
        }
        if (in->cmp_type == RDNA_T_F32 &&
            !(in->alu == RDNA_C_CLASS && i == 1u)) {
            src[i] = apply_fmod(c, src[i], in, i);
        }
    }
    res = compare(c, in->alu, in->cmp_type, src[0], src[1]);
    if (!res) {
        return reject(c, "vector compare predicate");
    }
    bit = U2(OpBitwiseAnd, from_bool(c, res),
             load(c, c->t_u32, c->v_exec));
    if (in->cmpx) {
        store(c, c->v_exec, bit);
    } else {
        wr_s(c, in->sdst, bit);
    }
    return true;
}

/* ------------------------------------------------------------- descriptors */

static int node_add_x(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                      uint16_t x, uint32_t value, bool fail_on_full)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t i;

    for (i = 0; i < m->nnodes; i++) {
        const RdnaSpirvNode *n = &m->nodes[i];
        if (n->kind == kind && n->lo == lo && n->hi == hi && n->x == x &&
            n->value == value) {
            return (int)i;
        }
    }
    if (m->nnodes == RDNA_SPIRV_MAX_NODES) {
        if (fail_on_full) {
            reject(c, "too many descriptor dwords");
        }
        return -1;
    }
    m->nodes[m->nnodes] = (RdnaSpirvNode){
        .kind = kind, .lo = lo, .hi = hi, .x = x, .value = value,
    };
    return (int)m->nnodes++;
}

static int node_add_opt(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                        uint32_t value, bool fail_on_full)
{
    return node_add_x(c, kind, lo, hi, RDNA_SPIRV_NO_NODE, value,
                      fail_on_full);
}

static int node_add(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                    uint32_t value)
{
    return node_add_opt(c, kind, lo, hi, value, true);
}

/* Node holding an SGPR's current value, or -1 if it is not known statically. */
static int origin_of(SpvCtx *c, uint32_t sgpr)
{
    if (sgpr >= 128u) {
        return -1;
    }
    if (c->origin[sgpr] == ORIGIN_USER) {
        int n = node_add(c, RDNA_NODE_USER, 0, 0, sgpr - c->user_base);
        c->origin[sgpr] = n < 0 ? ORIGIN_NONE : (int16_t)n;
    }
    return c->origin[sgpr];
}

/*
 * perf-max: nodes for values computed with scalar code. Most of them turn out
 * not to be needed, so they leave room for the nodes a shader cannot do
 * without.
 */
#define NODE_SPARE 64u

static int computed_node(SpvCtx *c, uint8_t kind, int lo, int hi, int x,
                         uint32_t value)
{
    if (c->mod->nnodes + NODE_SPARE > RDNA_SPIRV_MAX_NODES) {
        return ORIGIN_NONE;
    }
    return node_add_x(c, kind, (uint16_t)lo, (uint16_t)hi, (uint16_t)x, value,
                      false);
}

/* Node of a 32-bit scalar operand, or ORIGIN_NONE. */
static int operand_node(SpvCtx *c, uint32_t code, uint32_t lit)
{
    uint32_t cv;

    if (c->mod->nnodes + NODE_SPARE > RDNA_SPIRV_MAX_NODES) {
        return ORIGIN_NONE;
    }
    if (rdna_const_operand(code, lit, &cv)) {
        return node_add_opt(c, RDNA_NODE_CONST, 0, 0, cv, false);
    }
    return is_sgpr_code(code) ? origin_of(c, code) : ORIGIN_NONE;
}

/* Call before the destination is written: it may be a source as well. */
static void track_salu(SpvCtx *c, const RdnaInsn *in, bool wide, int out[2])
{
    int src[3] = { RDNA_SPIRV_NO_NODE, RDNA_SPIRV_NO_NODE, RDNA_SPIRV_NO_NODE };
    uint32_t i;

    if (!in->nsrc || in->nsrc > 3u || in->src2_is_dst || in->saveexec ||
        !is_sgpr_code(in->dst)) {
        return;
    }
    if (in->alu == RDNA_A_CSELECT) {
        if (wide || c->scc_node < 0) {
            return;
        }
    } else if (in->reads_cin) {
        return;
    }
    for (i = 0; i < in->nsrc; i++) {
        src[i] = operand_node(c, in->src[i], in->lit);
        if (src[i] < 0) {
            return;
        }
    }
    if (in->alu == RDNA_A_CSELECT) {
        out[0] = computed_node(c, RDNA_NODE_SELECT, src[0], src[1],
                               c->scc_node, 0);
        return;
    }
    if (wide) {
        /* Only the bit field extracts, whose second operand is 32 bits. */
        if ((in->alu != RDNA_A_SBFE_U && in->alu != RDNA_A_SBFE_I) ||
            !is_sgpr_code(in->src[0]) || !is_sgpr_code(in->src[0] + 1u)) {
            return;
        }
        src[2] = origin_of(c, in->src[0] + 1u);
        if (src[2] >= 0) {
            out[0] = computed_node(c, RDNA_NODE_ALU64, src[0], src[1], src[2],
                                   in->alu);
            out[1] = computed_node(c, RDNA_NODE_ALU64_HI, src[0], src[1],
                                   src[2], in->alu);
        }
        return;
    }
    {
        uint64_t val;
        int flag;

        if (rdna_eval_alu(in->alu, false, 0, 0, 0, 0, &val, &flag)) {
            out[0] = computed_node(c, RDNA_NODE_ALU, src[0], src[1], src[2],
                                   in->alu);
        }
    }
}

/* Does a descriptor or a bind-time load depend on a buffer the shader writes? */
static bool bufload_from_written(const RdnaSpirvModule *m)
{
    bool live[RDNA_SPIRV_MAX_NODES] = { false };
    uint32_t i, k;

#define LIVE(n) do {                                                    \
        uint32_t n_ = (n);                                              \
        if (n_ < m->nnodes) {                                           \
            live[n_] = true;                                            \
        }                                                               \
    } while (0)
    for (i = 0; i < m->nbuffers; i++) {
        for (k = 0; k < (m->buffers[i].raw_ptr ? 2u : 4u); k++) {
            LIVE(m->buffers[i].node[k]);
        }
        LIVE(m->buffers[i].soffset);
    }
    for (i = 0; i < m->nimages; i++) {
        for (k = 0; k < 8u; k++) {
            LIVE(m->images[i].tnode[k]);
        }
        for (k = 0; m->images[i].has_sampler && k < 4u; k++) {
            LIVE(m->images[i].snode[k]);
        }
    }
    /* A node only refers to nodes before it. */
    for (i = m->nnodes; i-- > 0;) {
        const RdnaSpirvNode *n = &m->nodes[i];

        switch (n->kind) {
        case RDNA_NODE_USER:
        case RDNA_NODE_CONST:
            break;
        case RDNA_NODE_BUFLOAD:
            if (live[i] && m->buffers[n->lo].written) {
                return true;
            }
            break;
        case RDNA_NODE_ADD:
            LIVE(n->lo);
            break;
        case RDNA_NODE_LOAD:
        case RDNA_NODE_ADDC:
            LIVE(n->lo);
            LIVE(n->hi);
            break;
        case RDNA_NODE_LOADX:           /* the shader uses its value */
            live[i] = true;
            /* fall through */
        default:
            if (live[i]) {
                LIVE(n->lo);
                LIVE(n->hi);
                LIVE(n->x);
            }
            break;
        }
    }
#undef LIVE
    return false;
}

static bool descriptor_nodes(SpvCtx *c, uint32_t sgpr, uint32_t n,
                             uint16_t *out)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        int node = origin_of(c, sgpr + i);
        if (node < 0) {
            static char msg[128];
            snprintf(msg, sizeof(msg),
                     "descriptor is not resolvable before the draw "
                     "(stg=%u pc=%u s%u u=%u+%u rsrc2=0x%x)",
                     (unsigned)c->stage, c->cur_pc, sgpr + i,
                     c->user_base, c->user_sgprs, c->opt->rsrc2);
            return reject(c, msg);
        }
        out[i] = (uint16_t)node;
    }
    return true;
}

static int claim_buffer_kind(SpvCtx *c, uint32_t sgpr, bool typed,
                             bool typed_store, uint32_t offset,
                             uint16_t soffset, uint32_t format, bool write)
{
    RdnaSpirvModule *m = c->mod;
    RdnaSpirvBuffer *b;
    uint16_t node[4];
    uint32_t i;

    if (!descriptor_nodes(c, sgpr, 4, node)) {
        return -1;
    }
    for (i = 0; i < m->nbuffers; i++) {
        b = &m->buffers[i];
        if (!b->raw_ptr && !b->image && b->typed == typed &&
            b->typed_store == typed_store &&
            b->offset == offset && b->soffset == soffset &&
            b->format == format && !memcmp(b->node, node, sizeof(node))) {
            b->written |= write;
            return (int)i;
        }
    }
    if (m->nbuffers == RDNA_SPIRV_MAX_BUFFERS) {
        reject(c, "too many buffer resources");
        return -1;
    }
    b = &m->buffers[m->nbuffers];
    memcpy(b->node, node, sizeof(node));
    b->raw_ptr = false;
    b->typed = typed;
    b->typed_store = typed_store;
    b->offset = offset;
    b->soffset = soffset;
    b->format = format;
    b->written = write;
    b->image = false;
    b->loaded = false;
    c->v_buffer[m->nbuffers] = new_id(c);
    decorate(c, c->v_buffer[m->nbuffers], DecSet, c->opt->set);
    decorate(c, c->v_buffer[m->nbuffers], DecBinding,
             RDNA_SPIRV_BIND_BUFFER + m->nbuffers);
    EMIT(&c->dec, OpDecorate, c->v_buffer[m->nbuffers], DecCoherent);
    declare_var(&c->types, c->t_ptr_ssbo, c->v_buffer[m->nbuffers],
                ScStorageBuffer);
    return (int)m->nbuffers++;
}

static int claim_buffer(SpvCtx *c, uint32_t sgpr, bool typed, uint32_t offset,
                        uint32_t format, bool write)
{
    return claim_buffer_kind(c, sgpr, typed, false, offset, RDNA_SPIRV_NO_NODE,
                             format, write);
}

static int claim_ptr_buffer(SpvCtx *c, uint16_t lo, uint16_t hi)
{
    RdnaSpirvModule *m = c->mod;
    RdnaSpirvBuffer *b;
    uint32_t i;

    for (i = 0; i < m->nbuffers; i++) {
        b = &m->buffers[i];
        if (b->raw_ptr && b->node[0] == lo && b->node[1] == hi) {
            return (int)i;
        }
    }
    if (m->nbuffers == RDNA_SPIRV_MAX_BUFFERS) {
        reject(c, "too many buffer resources");
        return -1;
    }
    b = &m->buffers[m->nbuffers];
    memset(b, 0, sizeof(*b));
    b->node[0] = lo;
    b->node[1] = hi;
    b->raw_ptr = true;
    b->soffset = RDNA_SPIRV_NO_NODE;
    c->v_buffer[m->nbuffers] = new_id(c);
    decorate(c, c->v_buffer[m->nbuffers], DecSet, c->opt->set);
    decorate(c, c->v_buffer[m->nbuffers], DecBinding,
             RDNA_SPIRV_BIND_BUFFER + m->nbuffers);
    EMIT(&c->dec, OpDecorate, c->v_buffer[m->nbuffers], DecCoherent);
    declare_var(&c->types, c->t_ptr_ssbo, c->v_buffer[m->nbuffers],
                ScStorageBuffer);
    return (int)m->nbuffers++;
}

static int claim_image(SpvCtx *c, const RdnaInsn *in)
{
    RdnaSpirvModule *m = c->mod;
    RdnaSpirvImage img = { .has_sampler = in->img_sample };
    uint32_t i;

    if (!descriptor_nodes(c, in->srsrc, 8, img.tnode) ||
        (in->img_sample && !descriptor_nodes(c, in->ssamp, 4, img.snode))) {
        return -1;
    }
    for (i = 0; i < m->nimages; i++) {
        const RdnaSpirvImage *o = &m->images[i];
        if (o->has_sampler == img.has_sampler &&
            !memcmp(o->tnode, img.tnode, sizeof(img.tnode)) &&
            !memcmp(o->snode, img.snode, sizeof(img.snode))) {
            return (int)i;
        }
    }
    if (m->nimages == RDNA_SPIRV_MAX_IMAGES) {
        reject(c, "too many image resources");
        return -1;
    }
    if (!c->t_image) {
        c->t_image = new_id(c);
        c->t_sampled = new_id(c);
        /* float, 2D, not depth, not arrayed, single sample, sampled */
        EMIT(&c->types, OpTypeImage, c->t_image, c->t_f32, 1, 0, 0, 0, 1, 0);
        EMIT(&c->types, OpTypeSampledImage, c->t_sampled, c->t_image);
        c->t_ptr_image = pointer_type(c, ScUniformConstant, c->t_sampled);
    }
    m->images[m->nimages] = img;
    c->v_image[m->nimages] = new_id(c);
    decorate(c, c->v_image[m->nimages], DecSet, c->opt->set);
    decorate(c, c->v_image[m->nimages], DecBinding,
             RDNA_SPIRV_BIND_IMAGE + m->nimages);
    declare_var(&c->types, c->t_ptr_image, c->v_image[m->nimages],
                ScUniformConstant);
    return (int)m->nimages++;
}

/* ------------------------------------------------------------------- memory */

static uint32_t buffer_word(SpvCtx *c, int slot, uint32_t index)
{
    uint32_t ptr = new_id(c);

    EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, ptr, c->v_buffer[slot],
         K(0), index);
    return ptr;
}

/*
 * Returns a pointer to the dword at byte offset `byte` of a raw buffer and
 * stores the in-range predicate in *ok. The pointer is always in range.
 */
static uint32_t buffer_ptr(SpvCtx *c, int slot, uint32_t byte, uint32_t *ok)
{
    uint32_t size = ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot);

    *ok = op2(c, OpLogicalAnd, c->t_bool,
              B2(OpULessThan, byte, size),
              B2(OpULessThanEqual, U2(OpIAdd, byte, K(4)), size));
    return buffer_word(c, slot,
                       sel(c, *ok, U2(OpShiftRightLogical, byte, K(2)), K(0)));
}

static bool lower_smem(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t off, i;

    if (in->mem_op == RDNA_M_TIME) {
        c->mod->uses_time = true;
        wr_s(c, in->dst, ubo_load(c, RDNA_SPIRV_UBO_TIME));
        wr_s(c, in->dst + 1u, ubo_load(c, RDNA_SPIRV_UBO_TIME + 1u));
        return true;
    }
    if (!in->buffer_rsrc) {
        uint32_t soff = 0;
        int lo = origin_of(c, in->sbase), hi = origin_of(c, in->sbase + 1u);

        if (lo < 0 || hi < 0) {
            static char pmsg[96];
            snprintf(pmsg, sizeof(pmsg),
                     "pointer is not resolvable before the draw "
                     "(stg=%u pc=%u s%u lo=%d hi=%d)",
                     c->opt->stage, c->cur_pc, in->sbase, lo, hi);
            return reject(c, pmsg);
        }
        if (in->soffset != 125u &&
            !rdna_const_operand(in->soffset, 0, &soff)) {
            int x = operand_node(c, in->soffset, 0);
            int slot;

            /* perf-max: a descriptor picked from a table by the user data */
            if (x >= 0 && in->dst + in->count <= 125u &&
                c->mod->nnodes + NODE_SPARE + in->count <=
                RDNA_SPIRV_MAX_NODES) {
                int nodes[16];

                assert(in->count <= ARRAY_SIZE(nodes));
                for (i = 0; i < in->count; i++) {
                    nodes[i] = computed_node(c, RDNA_NODE_LOADX, lo, hi, x,
                                             (uint32_t)in->offset + i * 4u);
                }
                for (i = 0; i < in->count; i++) {
                    wr_s(c, in->dst + i,
                         ubo_load(c, RDNA_SPIRV_UBO_NODES + (uint32_t)nodes[i]));
                    c->origin[in->dst + i] = (int16_t)nodes[i];
                }
                return true;
            }
            slot = claim_ptr_buffer(c, (uint16_t)lo, (uint16_t)hi);
            if (slot < 0) {
                return false;
            }
            off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, in->soffset, 0));
            off = U2(OpBitwiseAnd, off, K(~3u));
            for (i = 0; i < in->count; i++) {
                uint32_t ok, ptr;
                ptr = buffer_ptr(c, slot, U2(OpIAdd, off, K(i * 4u)), &ok);
                wr_s(c, in->dst + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
            }
            return true;
        }
        for (i = 0; i < in->count; i++) {
            int n = node_add(c, RDNA_NODE_LOAD, (uint16_t)lo, (uint16_t)hi,
                             (uint32_t)in->offset + soff + i * 4u);
            if (n < 0 || in->dst + i >= 128u) {
                return reject(c, "pointer load destination");
            }
            wr_s(c, in->dst + i,
                 ubo_load(c, RDNA_SPIRV_UBO_NODES + (uint32_t)n));
            c->origin[in->dst + i] = (int16_t)n;
        }
        return true;
    }
    {
        int slot = claim_buffer(c, in->sbase, false, 0, 0, false);
        uint32_t soff = 0;
        bool const_off = (in->soffset == 125u ||
                          rdna_const_operand(in->soffset, 0, &soff));

        if (slot < 0) {
            return false;
        }
        off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, in->soffset, 0));
        off = U2(OpBitwiseAnd, off, K(~3u));
        for (i = 0; i < in->count; i++) {
            uint32_t ok, ptr;
            ptr = buffer_ptr(c, slot, U2(OpIAdd, off, K(i * 4u)), &ok);
            wr_s(c, in->dst + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
            if (const_off && !c->mod->buffers[slot].written &&
                is_sgpr_code(in->dst + i)) {
                int n = node_add_opt(c, RDNA_NODE_BUFLOAD, (uint16_t)slot, 0,
                                     (uint32_t)in->offset + soff + i * 4u,
                                     false);
                if (n >= 0) {
                    c->origin[in->dst + i] = (int16_t)n;
                }
            }
        }
    }
    return true;
}

/*
 * Compute shaders see typed buffers through one read/write slot per V#, so
 * an in-place buffer_load_format/buffer_store_format pair (the compositor's
 * CS 0x28ff0600) stays coherent within the dispatch. Each record holds the
 * element's unpacked components in format order (dwords 0..3), a written
 * marker (dword 4) and the format's "one" (dword 5). DST_SEL is applied here
 * from the live V# exactly as the interpreter applies it: a load returns
 * component DST_SEL[i] - 4, one or zero; a store zeroes the element and
 * writes vdata[i] to component DST_SEL[i] - 4. The host packs marked records.
 */
static uint32_t typed_rw_record(SpvCtx *c, const RdnaInsn *in, int *slot,
                                uint32_t *ok)
{
    uint32_t index;

    *slot = claim_buffer_kind(c, in->srsrc, true, true, (uint32_t)in->offset,
                              RDNA_SPIRV_NO_NODE,
                              in->enc == RDNA_ENC_MTBUF ? in->format : 0,
                              in->mem_op == RDNA_M_STORE);
    if (*slot < 0) {
        return 0;
    }
    if (in->mem_op != RDNA_M_STORE) {
        c->mod->buffers[*slot].loaded = true;
    }
    index = in->idxen ? rd(c, 256u + in->vaddr, 0) : K(0);
    *ok = B2(OpULessThan, index,
             ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)*slot));
    return U2(OpIMul, sel(c, *ok, index, K(0)),
              K(RDNA_SPIRV_STORE_RECORD_DWORDS));
}

static bool lower_typed_rw(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t base, ok = 0, word3, i;
    int slot;

    if (!in->count || in->count > 4u) {
        return reject(c, "formatted access component count");
    }
    base = typed_rw_record(c, in, &slot, &ok);
    if (slot < 0) {
        return false;
    }
    word3 = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 3u));
    if (in->mem_op == RDNA_M_LOAD) {
        for (i = 0; i < in->count; i++) {
            uint32_t s = U2(OpBitwiseAnd,
                            U2(OpShiftRightLogical, word3, K(i * 3u)), K(7));
            uint32_t comp = B2(OpUGreaterThanEqual, s, K(4));
            uint32_t one = B2(OpIEqual, s, K(1));
            uint32_t at = sel(c, comp, U2(OpISub, s, K(4)), K(5));
            uint32_t v = load(c, c->t_u32,
                              buffer_word(c, slot, U2(OpIAdd, base, at)));
            uint32_t have = op2(c, OpLogicalAnd, c->t_bool, ok,
                                op2(c, OpLogicalOr, c->t_bool, comp, one));
            wr_v(c, in->vdata + i, sel(c, have, v, K(0)));
        }
        return true;
    } else {
        uint32_t merge = begin_if(c, op2(c, OpLogicalAnd, c->t_bool, ok,
                                         exec_bool(c)));
        uint32_t data[4];

        /* read every source before the record changes */
        for (i = 0; i < in->count; i++) {
            data[i] = rd(c, 256u + ((in->vdata + i) & 255u), 0);
        }
        for (i = 0; i < 4u; i++) {
            store(c, buffer_word(c, slot, U2(OpIAdd, base, K(i))), K(0));
        }
        for (i = 0; i < in->count; i++) {
            uint32_t s = U2(OpBitwiseAnd,
                            U2(OpShiftRightLogical, word3, K(i * 3u)), K(7));
            uint32_t inner = begin_if(c, B2(OpUGreaterThanEqual, s, K(4)));
            store(c, buffer_word(c, slot,
                                 U2(OpIAdd, base, U2(OpISub, s, K(4)))),
                  data[i]);
            end_if(c, inner);
        }
        store(c, buffer_word(c, slot, U2(OpIAdd, base, K(4))), K(1));
        end_if(c, merge);
        return true;
    }
}

static bool lower_typed(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t index, ok, base, i;
    uint16_t soffset = RDNA_SPIRV_NO_NODE;
    int slot;

    if (in->offen ||
        (in->soffset != 125u && in->soffset != 128u &&
         (in->soffset >= 128u || c->stage == PROSPERO_STAGE_CS)) ||
        (in->mem_op != RDNA_M_LOAD &&
         (in->mem_op != RDNA_M_STORE || c->stage != PROSPERO_STAGE_CS))) {
        static char msg[112];
        snprintf(msg, sizeof(msg),
                 "formatted buffer (op=%u offen=%u idxen=%u soff=%u fmt=%u cnt=%u)",
                 in->mem_op, in->offen, in->idxen, in->soffset, in->format, in->count);
        return reject(c, msg);
    }
    if (c->stage == PROSPERO_STAGE_CS) {
        return lower_typed_rw(c, in);
    }
    if (in->soffset < 125u &&
        !descriptor_nodes(c, in->soffset, 1, &soffset)) {
        return false;
    }
    slot = claim_buffer_kind(c, in->srsrc, true, false, (uint32_t)in->offset,
                             soffset,
                             in->enc == RDNA_ENC_MTBUF ? in->format : 0, false);
    if (slot < 0) {
        return false;
    }
    index = in->idxen ? rd(c, 256u + in->vaddr, 0) : K(0);
    ok = B2(OpULessThan, index,
            ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot));
    base = sel(c, ok, U2(OpShiftLeftLogical, index, K(2)), K(0));
    for (i = 0; i < in->count && i < 4u; i++) {
        uint32_t ptr = buffer_word(c, slot, U2(OpIAdd, base, K(i)));
        wr_v(c, in->vdata + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
    }
    return true;
}

static bool lower_buffer(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t off, i;
    int slot;

    if (in->formatted) {
        return lower_typed(c, in);
    }
    if (in->elem_bytes != 4u ||
        (in->mem_op != RDNA_M_LOAD && in->mem_op != RDNA_M_STORE)) {
        return reject(c, "sub-dword or atomic buffer access");
    }
    if (in->mem_op == RDNA_M_STORE &&
        c->stage != PROSPERO_STAGE_CS && c->stage != PROSPERO_STAGE_VS) {
        return reject(c, "memory write from a graphics shader");
    }
    slot = claim_buffer(c, in->srsrc, false, 0, 0,
                        in->mem_op == RDNA_M_STORE);
    if (slot < 0) {
        return false;
    }
    off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, in->soffset, 0));
    if (in->idxen) {
        uint32_t stride = U2(OpBitwiseAnd,
                             U2(OpShiftRightLogical,
                                load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 1u)),
                                K(16)), K(0x3fff));
        off = U2(OpIAdd, off, U2(OpIMul, rd(c, 256u + in->vaddr, 0), stride));
    }
    if (in->offen) {
        off = U2(OpIAdd, off, rd(c, 256u + in->vaddr + in->idxen, 0));
    }
    for (i = 0; i < in->count; i++) {
        uint32_t ok, ptr;
        ptr = buffer_ptr(c, slot, U2(OpIAdd, off, K(i * 4u)), &ok);
        if (in->mem_op == RDNA_M_LOAD) {
            wr_v(c, in->vdata + i,
                 sel(c, ok, load(c, c->t_u32, ptr), K(0)));
        } else {
            uint32_t data = rd(c, 256u + ((in->vdata + i) & 255u), 0);
            uint32_t merge = begin_if(c, op2(c, OpLogicalAnd, c->t_bool, ok,
                                             exec_bool(c)));
            store(c, ptr, data);
            end_if(c, merge);
        }
    }
    return true;
}

/* ------------------------------------------------------------------- images */

/*
 * image_get_resinfo: the answer is all in the live T#, decoded as
 * prospero_surf_parse_image() does; no image is bound for it.
 */
static bool lower_resinfo(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t t[5], val[4], have, type, msaa, linear, base, last, mip, i, n = 0;

#define FIELD(w, sh, mask) \
    U2(OpBitwiseAnd, U2(OpShiftRightLogical, t[w], K(sh)), K(mask))
    for (i = 0; i < 5u; i++) {
        t[i] = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + i));
    }
    have = nz(c, U2(OpBitwiseOr, t[0], FIELD(1, 0, 0xffu)));
    type = FIELD(3, 28, 0xfu);
    msaa = B2(OpUGreaterThanEqual, type, K(14));
    base = sel(c, msaa, K(0), FIELD(3, 12, 0xfu));
    last = sel(c, msaa, K(0), FIELD(3, 16, 0xfu));
    mip = ext2(c, GlslUMin, c->t_u32,
               U2(OpIAdd, base, rd(c, 256u + in->addr_reg[0], 0)), K(15));
    val[0] = U2(OpIAdd, U2(OpBitwiseOr,
                           U2(OpShiftLeftLogical, FIELD(2, 0, 0xfffu), K(2)),
                           FIELD(1, 30, 3u)), K(1));
    val[1] = U2(OpIAdd, FIELD(2, 14, 0x3fffu), K(1));
    val[2] = U2(OpIAdd, FIELD(4, 0, 0x1fffu), K(1));
    val[3] = U2(OpIAdd, U2(OpISub, last, base), K(1));
    /* A linear 2D image may carry its pitch in DEPTH. */
    linear = op2(c, OpLogicalAnd, c->t_bool,
                 B2(OpIEqual, FIELD(3, 20, 0x1fu), K(0)),
                 op2(c, OpLogicalAnd, c->t_bool, B2(OpIEqual, type, K(9)),
                     B2(OpUGreaterThan, val[2], val[0])));
    val[2] = sel(c, linear, K(1), val[2]);
    for (i = 0; i < 2u; i++) {
        val[i] = ext2(c, GlslUMax, c->t_u32,
                      U2(OpShiftRightLogical, val[i], mip), K(1));
    }
    for (i = 0; i < 4u; i++) {
        if (in->dmask & (1u << i)) {
            wr_v(c, in->vdata + n++, sel(c, have, val[i], K(0)));
        }
    }
#undef FIELD
    return true;
}

/*
 * image_store to a 2D image from a vertex shader. Its texels are records like
 * those of a typed buffer; the host stores the marked ones after the draw
 * exactly as the interpreter's image_store does.
 */
static bool lower_image_store(SpvCtx *c, const RdnaInsn *in)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t x, y, width, height, index, base, ok, merge, data[4], i, n = 0;
    uint16_t node[8];
    int slot = -1;

    if (!descriptor_nodes(c, in->srsrc, 8, node)) {
        return false;
    }
    for (i = 0; i < m->nbuffers; i++) {
        if (m->buffers[i].image && !memcmp(m->buffers[i].node, node, 8) &&
            !memcmp(m->buffers[i].image_node, node + 4, 8)) {
            slot = (int)i;
        }
    }
    if (slot < 0) {
        /* The format is told by the T#; ~0 keeps the slot from being shared. */
        slot = claim_buffer_kind(c, in->srsrc, true, true, 0,
                                 RDNA_SPIRV_NO_NODE, ~0u, true);
        if (slot < 0) {
            return false;
        }
        m->buffers[slot].image = true;
        memcpy(m->buffers[slot].image_node, node + 4, 8);
    }
    x = rd(c, 256u + in->addr_reg[0], 0);
    y = rd(c, 256u + in->addr_reg[1], 0);
    for (i = 0; i < 4u; i++) {
        data[i] = in->dmask & (1u << i)
                  ? rd(c, 256u + ((in->vdata + n++) & 255u), 0) : K(0);
    }
    width = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 1u));
    height = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 2u));
    width = U2(OpIAdd, K(1), U2(OpBitwiseOr,
               U2(OpShiftLeftLogical, U2(OpBitwiseAnd, height, K(0xfff)), K(2)),
               U2(OpShiftRightLogical, width, K(30))));
    height = U2(OpIAdd, K(1), U2(OpBitwiseAnd,
                U2(OpShiftRightLogical, height, K(14)), K(0x3fff)));
    index = U2(OpIAdd, U2(OpIMul, y, width), x);
    ok = op2(c, OpLogicalAnd, c->t_bool,
             op2(c, OpLogicalAnd, c->t_bool, B2(OpULessThan, x, width),
                 B2(OpULessThan, y, height)),
             B2(OpULessThan, index,
                ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot)));
    merge = begin_if(c, op2(c, OpLogicalAnd, c->t_bool, ok, exec_bool(c)));
    base = U2(OpIMul, index, K(RDNA_SPIRV_STORE_RECORD_DWORDS));
    for (i = 0; i < 4u; i++) {
        store(c, buffer_word(c, slot, U2(OpIAdd, base, K(i))), data[i]);
    }
    store(c, buffer_word(c, slot, U2(OpIAdd, base, K(4))), K(1));
    end_if(c, merge);
    return true;
}

static bool lower_image(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t coord[2], extra = 0, sampled, res, vec, ok = 0, i, k = 0, n = 0;
    int slot;

    if (in->mem_op == RDNA_M_RESINFO) {
        return lower_resinfo(c, in);
    }
    if (in->mem_op == RDNA_M_STORE && in->op == 8u && in->dim == 1u &&
        c->stage == PROSPERO_STAGE_VS) {
        return lower_image_store(c, in);
    }

    if (in->mem_op == RDNA_M_LOD) {
        if (in->dim != 1u || c->stage != PROSPERO_STAGE_PS) {
            return reject(c, "image_get_lod outside 2D pixel shader");
        }
        coord[0] = rd(c, 256u + in->addr_reg[0], 0);
        coord[1] = rd(c, 256u + in->addr_reg[1], 0);
        slot = claim_image(c, in);
        if (slot < 0) {
            return false;
        }
        sampled = load(c, c->t_sampled, c->v_image[slot]);
        vec = op2(c, OpCompositeConstruct, c->t_vec2, as_f(c, coord[0]),
                  as_f(c, coord[1]));
        c->image_query = true;
        res = new_id(c);
        EMIT(&c->body, OpImageQueryLod, c->t_vec2, res, sampled, vec);
        for (i = 0; i < 4u; i++) {
            if (!(in->dmask & (1u << i))) {
                continue;
            }
            wr_v(c, in->vdata + n++,
                 i < 2u ? as_u(c, extract(c, c->t_f32, res, i)) : K(0));
        }
        return true;
    }
    if (in->dim != 1u || in->img_gather || in->img_compare || in->img_offset ||
        in->img_deriv || in->mem_op != RDNA_M_LOAD ||
        (!in->img_sample && in->op != 0u)) {
        static char why[96];

        snprintf(why, sizeof(why), "image operation (op 0x%x mem %u dim %u%s%s"
                 "%s%s%s)", in->op, in->mem_op, in->dim,
                 in->img_sample ? " sample" : "", in->img_gather ? " gather" : "",
                 in->img_compare ? " compare" : "",
                 in->img_offset ? " offset" : "", in->img_deriv ? " deriv" : "");
        return reject(c, why);
    }
    if (in->img_sample && in->lod_mode == RDNA_LOD_BIAS) {
        extra = rd(c, 256u + in->addr_reg[k++], 0);
    }
    coord[0] = rd(c, 256u + in->addr_reg[k++], 0);
    coord[1] = rd(c, 256u + in->addr_reg[k++], 0);
    if (in->img_sample && in->lod_mode == RDNA_LOD_EXPLICIT) {
        extra = rd(c, 256u + in->addr_reg[k++], 0);
    }
    slot = claim_image(c, in);
    if (slot < 0) {
        return false;
    }
    sampled = load(c, c->t_sampled, c->v_image[slot]);
    res = new_id(c);
    if (in->img_sample) {
        vec = op2(c, OpCompositeConstruct, c->t_vec2, as_f(c, coord[0]),
                  as_f(c, coord[1]));
        if (in->lod_mode == RDNA_LOD_EXPLICIT ||
            in->lod_mode == RDNA_LOD_ZERO ||
            c->stage != PROSPERO_STAGE_PS) {
            uint32_t lod = in->lod_mode == RDNA_LOD_EXPLICIT
                           ? as_f(c, extra) : const_f32(c, 0);
            EMIT(&c->body, OpImageSampleExplicitLod, c->t_vec4, res, sampled,
                 vec, 0x2 /* Lod */, lod);
        } else if (in->lod_mode == RDNA_LOD_BIAS) {
            uint32_t bias = as_f(c, extra);
            EMIT(&c->body, OpImageSampleImplicitLod, c->t_vec4, res, sampled,
                 vec, 0x1 /* Bias */, bias);
        } else {
            EMIT(&c->body, OpImageSampleImplicitLod, c->t_vec4, res, sampled,
                 vec);
        }
    } else {
        /* image_load: out-of-range texels read as zero. */
        uint32_t image = op1(c, OpImage, c->t_image, sampled);
        uint32_t size = new_id(c), lod = K(0), x, y;

        c->image_query = true;
        EMIT(&c->body, OpImageQuerySizeLod, c->t_uvec2, size, image, lod);
        ok = op2(c, OpLogicalAnd, c->t_bool,
                 B2(OpULessThan, coord[0], extract(c, c->t_u32, size, 0)),
                 B2(OpULessThan, coord[1], extract(c, c->t_u32, size, 1)));
        x = sel(c, ok, coord[0], K(0));
        y = sel(c, ok, coord[1], K(0));
        vec = op2(c, OpCompositeConstruct, c->t_uvec2, x, y);
        EMIT(&c->body, OpImageFetch, c->t_vec4, res, image, vec,
             0x2 /* Lod */, lod);
    }
    for (i = 0; i < 4u; i++) {
        uint32_t v;
        if (!(in->dmask & (1u << i))) {
            continue;
        }
        v = as_u(c, extract(c, c->t_f32, res, i));
        if (ok) {
            v = sel(c, ok, v, K(0));
        }
        wr_v(c, in->vdata + n++, v);
    }
    return true;
}

/* ------------------------------------------------------------ export/interp */

static uint32_t vec4_of(SpvCtx *c, const uint32_t comp[4])
{
    uint32_t vec = new_id(c);

    EMIT(&c->body, OpCompositeConstruct, c->t_vec4, vec,
         comp[0], comp[1], comp[2], comp[3]);
    return vec;
}

static void store_if_exec(SpvCtx *c, uint32_t var, uint32_t value)
{
    uint32_t merge = begin_if(c, exec_bool(c));

    store(c, var, value);
    end_if(c, merge);
}

/* Colour export, expanded per SPI_SHADER_COL_FORMAT like the interpreter. */
static bool export_color(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t mrt = in->target;
    uint32_t fmt = (c->opt->col_format >> (mrt * 4u)) & 0xfu;
    uint32_t comp[4], i;

    if (!(c->opt->mrt_mask & (1u << mrt))) {
        return true;
    }
    if (fmt == 7u || fmt == 8u) {
        return reject(c, "integer colour export");
    }
    for (i = 0; i < 4u; i++) {
        comp[i] = const_f32(c, i == 3u ? 0x3f800000u : 0u);
    }
    if (in->compr) {
        uint32_t unpack = fmt == 5u ? GlslUnpackUnorm2x16
                          : fmt == 6u ? GlslUnpackSnorm2x16
                          : GlslUnpackHalf2x16;
        for (i = 0; i < 4u; i++) {
            uint32_t pair;
            if (!(in->en & (1u << i))) {
                continue;
            }
            pair = ext1(c, unpack, c->t_vec2,
                        rd(c, 256u + in->vsrc[i / 2u], 0));
            comp[i] = extract(c, c->t_f32, pair, i & 1u);
        }
    } else if (fmt == 3u) {             /* 32_AR: GFX10 puts A in VSRC1 */
        if (in->en & 1u) {
            comp[0] = as_f(c, rd(c, 256u + in->vsrc[0], 0));
        }
        if (in->en & 2u) {
            comp[3] = as_f(c, rd(c, 256u + in->vsrc[1], 0));
        }
    } else {
        for (i = 0; i < 4u; i++) {
            if (in->en & (1u << i)) {
                comp[i] = as_f(c, rd(c, 256u + in->vsrc[i], 0));
            }
        }
    }
    store_if_exec(c, c->v_mrt[mrt], vec4_of(c, comp));
    c->mod->mrt_written |= 1u << mrt;
    return true;
}

static bool lower_export(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t comp[4], i;

    if (c->stage == PROSPERO_STAGE_PS) {
        if (in->done) {
            c->has_done_export = true;
            store(c, c->v_alive,
                  U2(OpBitwiseOr, load(c, c->t_u32, c->v_alive),
                     load(c, c->t_u32, c->v_exec)));
        }
        if (in->target < 8u) {
            return export_color(c, in);
        }
        if (in->target == 8u) {
            if (in->en & 1u) {
                store_if_exec(c, c->v_fragdepth,
                              as_f(c, rd(c, 256u + in->vsrc[0], 0)));
            }
            return true;
        }
        return in->target == 9u || reject(c, "pixel export target");
    }
    if (c->stage != PROSPERO_STAGE_VS) {
        return reject(c, "export outside a graphics shader");
    }
    if (in->target == 12u) {
        for (i = 0; i < 4u; i++) {
            comp[i] = as_f(c, rd(c, 256u + in->vsrc[i], 0));
        }
        store_if_exec(c, c->v_pos, vec4_of(c, comp));
        return true;
    }
    if (in->target >= 32u) {
        if (in->target - 32u >= c->opt->nparams) {
            return true;
        }
        for (i = 0; i < 4u; i++) {
            comp[i] = (in->en & (1u << i))
                      ? as_f(c, rd(c, 256u + in->vsrc[i], 0))
                      : const_f32(c, 0);
        }
        store_if_exec(c, c->v_param[in->target - 32u], vec4_of(c, comp));
        return true;
    }
    /* null, miscellaneous position vectors and the NGG primitive export */
    if (in->target == 9u || (in->target >= 13u && in->target <= 15u) ||
        in->target == 20u) {
        return true;
    }
    return reject(c, "vertex export target");
}

static bool lower_interp(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t cntl, loc, vec;
    bool flat;

    if (c->stage != PROSPERO_STAGE_PS || in->attr >= 32u) {
        return reject(c, "interpolation outside a pixel shader");
    }
    cntl = c->opt->ps_input_cntl[in->attr];
    loc = cntl & 0x1fu;
    flat = cntl & (1u << 10);
    if ((cntl & (1u << 5)) || loc >= c->opt->nparams) {
        uint32_t def = (cntl >> 8) & 3u;
        bool one = in->chan < 3u ? (def & 2u) : (def & 1u);
        wr_v(c, in->dst, K(one ? 0x3f800000u : 0u));
        return true;
    }
    if (in->alu == 2u && !flat) {
        return reject(c, "v_interp_mov of a smooth attribute");
    }
    if (flat) {
        c->mod->flat_mask |= 1u << loc;
    } else {
        c->smooth_mask |= 1u << loc;
        if (c->bary_linear[in->vsrc[0] & 255u]) {
            c->linear_mask |= 1u << loc;
        } else {
            c->persp_mask |= 1u << loc;
        }
    }
    if (!c->v_param[loc]) {
        c->v_param[loc] = new_id(c);
        decorate(c, c->v_param[loc], DecLocation, loc);
        declare_var(&c->types, c->t_ptr_in_vec4, c->v_param[loc], ScInput);
        c->io[c->nio++] = c->v_param[loc];
    }
    vec = load(c, c->t_vec4, c->v_param[loc]);
    wr_v(c, in->dst, as_u(c, extract(c, c->t_f32, vec, in->chan)));
    return true;
}

/* ------------------------------------------------------------- the program */

/* VGPR[reg + index] for an index known only when the shader runs. */
static uint32_t vgpr_ptr_at(SpvCtx *c, uint32_t reg, uint32_t index)
{
    return op2(c, OpAccessChain, c->t_ptr_fn_u32, c->v_vgpr,
               U2(OpBitwiseAnd, U2(OpIAdd, K(reg & 255u), index), K(255u)));
}

static bool lower_movrel(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t m0 = load(c, c->t_u32, sgpr_ptr(c, 124u)), di = m0, si = m0;
    uint32_t val, ptr;

    if (in->alu == RDNA_LANE_MOVRELSD_2) {
        di = U2(OpBitwiseAnd, U2(OpShiftRightLogical, m0, K(16)), K(0x3ffu));
        si = U2(OpBitwiseAnd, m0, K(0x3ffu));
    }
    val = rd(c, in->src[0], in->lit);       /* also checks the first register */
    regs_flush(c);
    if (in->alu != RDNA_LANE_MOVRELD) {
        val = load(c, c->t_u32, vgpr_ptr_at(c, in->src[0] - 256u, si));
    }
    if (in->alu == RDNA_LANE_MOVRELS) {
        wr_v(c, in->dst, val);
        return true;
    }
    ptr = vgpr_ptr_at(c, in->dst, di);
    store(c, ptr, sel(c, exec_bool(c), val, load(c, c->t_u32, ptr)));
    regs_forget(c, REG_VGPR, REG_SCC);
    return true;
}

static bool lower_lane(SpvCtx *c, const RdnaInsn *in)
{
    if (in->alu >= RDNA_LANE_MOVRELD) {
        return lower_movrel(c, in);
    }
    if (c->stage == PROSPERO_STAGE_CS) {
        return reject(c, "lane operation in compute");
    }
    switch (in->alu) {
    case RDNA_LANE_READFIRST:
        wr_s(c, in->dst, rd(c, in->src[0], in->lit));
        return true;
    case RDNA_LANE_MBCNT_LO:
    case RDNA_LANE_MBCNT_HI:            /* no lanes below lane 0 */
        wr_v(c, in->dst, rd(c, in->src[1], in->lit));
        return true;
    default:
        return reject(c, "lane read or write");
    }
}

static bool lower_insn(SpvCtx *c, const RdnaInsn *in)
{
    c->cur_pc = in->pc;
    if (in->dpp && in->kind != RDNA_K_VALU && in->kind != RDNA_K_VCMP) {
        return reject(c, "DPP");
    }
    switch (in->kind) {
    case RDNA_K_NOP:
    case RDNA_K_ENDPGM:         /* block terminators are emitted by caller */
    case RDNA_K_BRANCH:
        return true;
    case RDNA_K_SALU: {
        bool ok = lower_salu(c, in);

        if (in->writes_scc || in->saveexec) {
            c->scc_node = ORIGIN_NONE;
        }
        return ok;
    }
    case RDNA_K_SCMP: {
        uint32_t a = rd(c, in->src[0], in->lit);
        uint32_t b = rd(c, in->src[1], in->lit);
        uint32_t res;
        if (in->cmp_type == RDNA_T_U64) {
            uint32_t diff = U2(OpBitwiseOr, U2(OpBitwiseXor, a, b),
                               U2(OpBitwiseXor, rd_hi(c, in->src[0]),
                                  rd_hi(c, in->src[1])));
            res = compare(c, in->alu, RDNA_T_U32, diff, K(0));
        } else {
            res = compare(c, in->alu, in->cmp_type, a, b);
        }
        if (!res) {
            return reject(c, "scalar compare predicate");
        }
        store(c, c->v_scc, from_bool(c, res));
        c->scc_node = ORIGIN_NONE;
        if (!(in->src_wide & 3u) && in->cmp_type != RDNA_T_U64) {
            int na = operand_node(c, in->src[0], in->lit);
            int nb = na < 0 ? na : operand_node(c, in->src[1], in->lit);

            if (nb >= 0) {
                c->scc_node = (int16_t)computed_node(
                    c, RDNA_NODE_CMP, na, nb, RDNA_SPIRV_NO_NODE,
                    in->alu | (uint32_t)in->cmp_type << 8);
            }
        }
        return true;
    }
    case RDNA_K_VALU:
        return lower_valu(c, in);
    case RDNA_K_VCMP:
        return lower_vcmp(c, in);
    case RDNA_K_SMEM:
        return lower_smem(c, in);
    case RDNA_K_BUFFER:
        return lower_buffer(c, in);
    case RDNA_K_IMAGE:
        return lower_image(c, in);
    case RDNA_K_EXP:
        return lower_export(c, in);
    case RDNA_K_INTERP:
        return lower_interp(c, in);
    case RDNA_K_LANE:
        return lower_lane(c, in);
    case RDNA_K_GETPC: {
        uint64_t next_pc = c->opt->pgm_addr + (uint64_t)(in->pc + 1u) * 4u;
        wr_s(c, in->dst, K((uint32_t)next_pc));
        if (is_sgpr_code(in->dst)) {
            c->origin[in->dst] = (int16_t)node_add(c, RDNA_NODE_CONST, 0, 0,
                                                   (uint32_t)next_pc);
        }
        if (in->dst_wide) {
            wr_s(c, in->dst + 1u, K((uint32_t)(next_pc >> 32)));
            if (is_sgpr_code(in->dst + 1u)) {
                c->origin[in->dst + 1u] = (int16_t)node_add(c, RDNA_NODE_CONST,
                                                            0, 0,
                                                            (uint32_t)(next_pc >> 32));
            }
        }
        return true;
    }
    case RDNA_K_SWAPPC:         /* sled jump, checked by sled_exit() */
        return true;
    case RDNA_K_BARRIER:
        return reject(c, "barrier");
    case RDNA_K_FLAT:
        return reject(c, "FLAT access");
    case RDNA_K_DS:
        return reject(c, "LDS/GDS access");
    default: {
        static char msg[96];
        snprintf(msg, sizeof(msg), "unsupported instruction (kind=%u enc=%u alu=%u)",
                 in->kind, in->enc, in->alu);
        return reject(c, msg);
    }
    }
}

/*
 * A computed delay: S_SWAPPC_B64 without a link register jumps through a table
 * into the instructions right after it, which only sleep or branch forward to
 * one common exit. Every target inside that sled behaves like a jump to the
 * exit. Returns the exit's instruction index, or 0 if the code has another
 * shape. Sled instructions are one dword each, so every dword-aligned address
 * in it starts an instruction.
 */
static uint32_t sled_exit(const RdnaInsn *insns, uint32_t n, uint32_t at)
{
    uint32_t exit = at + 1u, k;

    if (insns[at].dst != 125u /* null */) {
        return 0;
    }
    while (exit < n && insns[exit].len == 1u &&
           (insns[exit].kind == RDNA_K_NOP ||
            (insns[exit].kind == RDNA_K_BRANCH &&
             insns[exit].alu == RDNA_BR_ALWAYS && insns[exit].simm >= 0))) {
        exit++;
    }
    if (exit == n) {
        return 0;
    }
    for (k = at + 1u; k < exit; k++) {
        if (insns[k].kind == RDNA_K_BRANCH &&
            (int64_t)insns[k].pc + 1 + insns[k].simm > insns[exit].pc) {
            return 0;
        }
    }
    return exit;
}

/* Whether the S_SWAPPC_B64 target lies in the sled [first, exit]. */
static uint32_t sled_target_ok(SpvCtx *c, const RdnaInsn *in,
                               uint32_t first_pc, uint32_t exit_pc)
{
    uint64_t first = c->opt->pgm_addr + (uint64_t)first_pc * 4u;
    uint32_t delta = U2(OpISub, rd(c, in->src[0], in->lit),
                        K((uint32_t)first));
    uint32_t ok = op2(c, OpLogicalAnd, c->t_bool,
                      B2(OpULessThanEqual, delta,
                         K((exit_pc - first_pc) * 4u)),
                      B2(OpIEqual, U2(OpBitwiseAnd, delta, K(3)), K(0)));

    return op2(c, OpLogicalAnd, c->t_bool, ok,
               B2(OpIEqual, rd_hi(c, in->src[0]),
                  K((uint32_t)(first >> 32))));
}

/* Report a dispatch the host must not trust (RDNA_SPIRV_BIND_STATUS). */
static void set_status(SpvCtx *c, uint32_t bad)
{
    uint32_t merge = begin_if(c, bad), status = new_id(c);

    EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, status, c->v_status,
         K(0), K(0));
    store(c, status, K(1));
    end_if(c, merge);
}

/* Forget what is known about every SGPR an instruction writes. */
static void forget_writes(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t first = 128, n = 0, i;

    switch (in->kind) {
    case RDNA_K_SALU:
        first = in->dst;
        n = in->dst_wide ? 2u : 1u;
        break;
    case RDNA_K_SMEM:
        first = in->dst;
        n = in->count;
        break;
    case RDNA_K_GETPC:
        first = in->dst;
        n = 2;
        break;
    case RDNA_K_VCMP:
        first = in->sdst;
        n = 2;
        break;
    case RDNA_K_VALU:
        if (in->writes_carry) {
            first = in->sdst;
            n = 2;
        }
        break;
    case RDNA_K_LANE:
        if (in->alu == RDNA_LANE_READFIRST || in->alu == RDNA_LANE_READ) {
            first = in->dst;
            n = 1;
        }
        break;
    default:
        break;
    }
    for (i = first; i < first + n && i < 128u; i++) {
        c->origin[i] = ORIGIN_NONE;
    }
}

static bool same_origin(const SpvCtx *c, uint32_t reg, int16_t a, int16_t b)
{
    if (a == b) {
        return true;
    }
    if (a == ORIGIN_USER && b >= 0) {
        const RdnaSpirvNode *n = &c->mod->nodes[b];
        return n->kind == RDNA_NODE_USER && n->value == reg - c->user_base;
    }
    if (b == ORIGIN_USER && a >= 0) {
        const RdnaSpirvNode *n = &c->mod->nodes[a];
        return n->kind == RDNA_NODE_USER && n->value == reg - c->user_base;
    }
    return false;
}

static void propagate_origin(SpvCtx *c, int16_t *blk_origin,
                             int16_t *blk_add_node, uint32_t *blk_add_cv,
                             bool *blk_reached, uint32_t succ)
{
    int16_t *dst = blk_origin + succ * 128u;
    uint32_t r;

    c->blk_exec[succ] = exec_full(c) &&
                        (!blk_reached[succ] || c->blk_exec[succ]);
    if (!blk_reached[succ]) {
        memcpy(dst, c->origin, sizeof(c->origin));
        blk_add_node[succ] = c->last_add_node;
        blk_add_cv[succ] = c->last_add_cv;
        blk_reached[succ] = true;
        return;
    }
    for (r = 0; r < 128u; r++) {
        if (!same_origin(c, r, dst[r], c->origin[r])) {
            dst[r] = ORIGIN_NONE;
        }
    }
    if (blk_add_node[succ] != c->last_add_node ||
        blk_add_cv[succ] != c->last_add_cv) {
        blk_add_node[succ] = ORIGIN_NONE;
    }
}

/* Condition under which a branch is taken. */
static uint32_t branch_cond(SpvCtx *c, uint32_t kind)
{
    bool when_set = kind == RDNA_BR_SCC1 || kind == RDNA_BR_VCCNZ ||
                    kind == RDNA_BR_EXECNZ;
    uint32_t v;

    if (kind == RDNA_BR_SCC0 || kind == RDNA_BR_SCC1) {
        v = load(c, c->t_u32, c->v_scc);
    } else if (kind == RDNA_BR_VCCZ || kind == RDNA_BR_VCCNZ) {
        v = U2(OpBitwiseAnd, load(c, c->t_u32, sgpr_ptr(c, 106u)), K(1));
    } else {
        v = load(c, c->t_u32, c->v_exec);
    }
    return B2(when_set ? OpINotEqual : OpIEqual, v, K(0));
}

static uint32_t input_var(SpvCtx *c, uint32_t ptr_type, uint32_t builtin,
                          uint32_t storage)
{
    uint32_t id = new_id(c);

    decorate(c, id, DecBuiltIn, builtin);
    declare_var(&c->types, ptr_type, id, storage);
    c->io[c->nio++] = id;
    return id;
}

/* Pixel shader VGPR inputs, in SPI_PS_INPUT_ADDR bit order. */
static void init_pixel_inputs(SpvCtx *c)
{
    uint32_t addr = c->opt->ps_input_addr;
    uint32_t fc = load(c, c->t_vec4, c->v_fragcoord);
    uint32_t bit, reg = 0, i;

    for (bit = 0; bit < 16u; bit++) {
        uint32_t n = 1, value = 0;

        if (!(addr & (1u << bit))) {
            continue;
        }
        switch (bit) {
        case 0: case 1: case 2:         /* perspective I/J */
        case 4: case 5: case 6:         /* linear I/J */
            n = 2;
            /* fall through */
        case 3:                         /* pull model */
            if (bit == 3u) {
                n = 3;
            }
            /* Barycentrics only exist as the operand of v_interp. */
            for (i = 0; i < n; i++) {
                c->bary_live[(reg + i) & 255u] = true;
                c->bary_linear[(reg + i) & 255u] = bit >= 4u;
            }
            break;
        case 8: value = as_u(c, extract(c, c->t_f32, fc, 0)); break;
        case 9: value = as_u(c, extract(c, c->t_f32, fc, 1)); break;
        case 10: value = as_u(c, extract(c, c->t_f32, fc, 2)); break;
        case 11:                        /* hardware supplies W, not 1/W */
            value = as_u(c, F2(OpFDiv, const_f32(c, 0x3f800000u),
                               extract(c, c->t_f32, fc, 3)));
            break;
        case 12:
            value = sel(c, load(c, c->t_bool, c->v_frontface),
                        K(0x3f800000u), K(0xbf800000u));
            break;
        case 15: {
            uint32_t x = op1(c, OpConvertFToU, c->t_u32,
                             extract(c, c->t_f32, fc, 0));
            uint32_t y = op1(c, OpConvertFToU, c->t_u32,
                             extract(c, c->t_f32, fc, 1));
            value = U2(OpBitwiseOr, U2(OpShiftLeftLogical, y, K(16)), x);
            break;
        }
        default:
            break;
        }
        if (value) {
            store(c, vgpr_ptr(c, reg), value);
        }
        reg += n;
    }
}

static void begin_module(SpvCtx *c)
{
    c->next_id = 1;
    c->glsl = new_id(c);
    c->t_void = new_id(c);
    c->t_bool = new_id(c);
    c->t_u32 = new_id(c);
    c->t_f32 = new_id(c);
    c->t_vec2 = new_id(c);
    c->t_vec4 = new_id(c);
    c->t_uvec2 = new_id(c);
    c->t_uvec3 = new_id(c);
    c->t_uvec4 = new_id(c);
    c->t_pair = new_id(c);
    EMIT(&c->types, OpTypeVoid, c->t_void);
    EMIT(&c->types, OpTypeBool, c->t_bool);
    EMIT(&c->types, OpTypeInt, c->t_u32, 32, 0);
    EMIT(&c->types, OpTypeFloat, c->t_f32, 32);
    EMIT(&c->types, OpTypeVector, c->t_vec2, c->t_f32, 2);
    EMIT(&c->types, OpTypeVector, c->t_vec4, c->t_f32, 4);
    EMIT(&c->types, OpTypeVector, c->t_uvec2, c->t_u32, 2);
    EMIT(&c->types, OpTypeVector, c->t_uvec3, c->t_u32, 3);
    EMIT(&c->types, OpTypeVector, c->t_uvec4, c->t_u32, 4);
    EMIT(&c->types, OpTypeStruct, c->t_pair, c->t_u32, c->t_u32);
}

/* Header, entry point and execution modes, then concatenate the sections. */
static void finish_module(SpvCtx *c, uint32_t main_id, uint32_t model,
                          const uint32_t *modes, uint32_t nmodes,
                          RdnaSpirvModule *out)
{
    uint32_t i, off = 0;

    push(&c->hdr, SPV_MAGIC);
    push(&c->hdr, SPV_VERSION_1_3);
    push(&c->hdr, 0);                   /* generator */
    push(&c->hdr, c->next_id);          /* id bound */
    push(&c->hdr, 0);                   /* schema */
    EMIT(&c->hdr, OpCapability, 1 /* Shader */);
    if (model == 3u) {
        EMIT(&c->hdr, OpCapability, 2 /* Geometry */);
    }
    if (c->image_query) {
        EMIT(&c->hdr, OpCapability, 50 /* ImageQuery */);
    }
    if (c->subgroup_quad) {
        EMIT(&c->hdr, OpCapability, 68 /* GroupNonUniformQuad */);
    }
    push(&c->hdr, ((2u + 4u) << 16) | OpExtInstImport);
    push(&c->hdr, c->glsl);
    push_string(&c->hdr, "GLSL.std.450");   /* 13 bytes = 4 words */
    EMIT(&c->hdr, OpMemoryModel, 0 /* Logical */, 1 /* GLSL450 */);
    push(&c->hdr, ((3u + 2u + c->nio) << 16) | OpEntryPoint);
    push(&c->hdr, model);
    push(&c->hdr, main_id);
    push_string(&c->hdr, "main");           /* 5 bytes = 2 words */
    for (i = 0; i < c->nio; i++) {
        push(&c->hdr, c->io[i]);
    }
    for (i = 0; i < nmodes; ) {         /* {operand count, mode, operands} */
        uint32_t n = modes[i++], k;
        push(&c->hdr, ((3u + n) << 16) | OpExecutionMode);
        push(&c->hdr, main_id);
        push(&c->hdr, modes[i++]);
        for (k = 0; k < n; k++) {
            push(&c->hdr, modes[i++]);
        }
    }

    out->count = c->hdr.cnt + c->dec.cnt + c->types.cnt + c->ptrs.cnt +
                 c->body.cnt;
    out->capacity = out->count;
    out->words = g_new(uint32_t, out->count);
    memcpy(out->words, c->hdr.w, c->hdr.cnt * 4u);
    off += c->hdr.cnt;
    memcpy(out->words + off, c->dec.w, c->dec.cnt * 4u);
    off += c->dec.cnt;
    memcpy(out->words + off, c->types.w, c->types.cnt * 4u);
    off += c->types.cnt;
    memcpy(out->words + off, c->body.w, c->ptrs_at * 4u);
    off += c->ptrs_at;
    memcpy(out->words + off, c->ptrs.w, c->ptrs.cnt * 4u);
    off += c->ptrs.cnt;
    memcpy(out->words + off, c->body.w + c->ptrs_at,
           (c->body.cnt - c->ptrs_at) * 4u);
}

static void free_sections(SpvCtx *c)
{
    g_free(c->hdr.w);
    g_free(c->dec.w);
    g_free(c->types.w);
    g_free(c->body.w);
    g_free(c->ptrs.w);
    g_free(c->blk_exec);
    if (c->k_u32) {
        g_hash_table_destroy(c->k_u32);
    }
    if (c->k_f32) {
        g_hash_table_destroy(c->k_f32);
    }
}

bool rdna_spirv_compile(const uint32_t *code, uint32_t nwords,
                        const RdnaSpirvOptions *opt,
                        RdnaSpirvModule *out, char *err, size_t err_len)
{
    g_autofree RdnaInsn *insns = NULL;
    g_autofree int32_t *block_of_pc = NULL;
    g_autofree bool *leader = NULL;
    g_autofree uint32_t *target_of = NULL;
    g_autofree int16_t *blk_origin = NULL;
    g_autofree int16_t *blk_add_node = NULL;
    g_autofree uint32_t *blk_add_cv = NULL;
    g_autofree bool *blk_reached = NULL;
    ProsperoShaderStage stage = opt->stage;
    SpvCtx ctx = { 0 }, *c = &ctx;
    uint32_t t_arr_sgpr, t_arr_vgpr, t_arr_ubo, t_rtarr, t_ubo;
    uint32_t t_ptr_fn_sgpr, t_ptr_fn_vgpr, t_ptr_ubo, t_fn;
    uint32_t t_ptr_in_u32, t_ptr_in_uvec3, t_ptr_in_bool, t_ptr_out_f32;
    uint32_t null_sgpr, null_vgpr, main_id, entry, nblocks = 0, merge = 0;
    uint32_t loop_head = 0, loop_cont = 0, loop_merge = 0, cur_blk = 0;
    uint32_t modes[16], nmodes = 0, max_user, i, k;
    bool block_open = false, ok = true;
    int n;

    memset(out, 0, sizeof(*out));
    if (stage != PROSPERO_STAGE_CS && stage != PROSPERO_STAGE_VS &&
        stage != PROSPERO_STAGE_PS) {
        snprintf(err, err_len, "SPIR-V: unsupported shader stage");
        return false;
    }
    if (!nwords || nwords > MAX_INSNS || opt->nparams > 32u) {
        snprintf(err, err_len, "SPIR-V: bad program length %u", nwords);
        return false;
    }
    insns = g_new0(RdnaInsn, nwords);
    n = rdna_decode_program(code, nwords, insns, nwords, err, err_len);
    if (n <= 0) {
        return false;
    }

    /* Split into basic blocks. */
    leader = g_new0(bool, n);
    target_of = g_new0(uint32_t, n);
    block_of_pc = g_new(int32_t, nwords);
    memset(block_of_pc, 0xff, sizeof(int32_t) * nwords);
    leader[0] = true;
    for (i = 0; i < (uint32_t)n; i++) {
        const RdnaInsn *in = &insns[i];
        if (in->kind == RDNA_K_BRANCH) {
            int64_t target = (int64_t)in->pc + 1 + in->simm;
            for (k = 0; k < (uint32_t)n && insns[k].pc != target; k++) {
            }
            if (k == (uint32_t)n) {
                snprintf(err, err_len, "SPIR-V: bad branch target");
                return false;
            }
            leader[k] = true;
            target_of[i] = k;
            if (k <= i) {
                out->has_loop = true;
            }
        }
        if (in->kind == RDNA_K_SWAPPC) {
            uint64_t first = opt->pgm_addr + (uint64_t)(in->pc + 1u) * 4u;

            k = stage == PROSPERO_STAGE_CS ? sled_exit(insns, n, i) : 0;
            if (!k || (first >> 32) !=
                      ((first + (insns[k].pc - in->pc) * 4u) >> 32)) {
                snprintf(err, err_len,
                         "SPIR-V: indirect S_SWAPPC_B64 branch");
                return false;
            }
            leader[k] = true;
            target_of[i] = k;
            out->has_loop = true;       /* the host then checks the status */
        }
        if ((in->kind == RDNA_K_BRANCH || in->kind == RDNA_K_ENDPGM ||
             in->kind == RDNA_K_SWAPPC) && i + 1u < (uint32_t)n) {
            leader[i + 1u] = true;
        }
    }
    for (i = 0; i < (uint32_t)n; i++) {
        if (leader[i]) {
            block_of_pc[insns[i].pc] = (int32_t)nblocks++;
        }
    }

    c->opt = opt;
    c->mod = out;
    c->stage = stage;
    c->straight = nblocks == 1u;
    max_user = stage == PROSPERO_STAGE_CS ? 16u : RDNA_SPIRV_MAX_USER;
    c->user_sgprs = ((opt->rsrc2 >> 1) & 0x1fu) |
                    (((opt->rsrc2 >> 27) & 1u) << 5);
    c->user_sgprs = MIN(max_user, c->user_sgprs);
    c->user_base = (stage == PROSPERO_STAGE_VS && opt->ngg) ? 8u : 0u;
    for (i = 0; i < 128u; i++) {
        c->origin[i] = (i >= c->user_base &&
                        i < c->user_base + c->user_sgprs)
                       ? ORIGIN_USER : ORIGIN_NONE;
    }
    c->last_add_node = ORIGIN_NONE;

    begin_module(c);
    main_id = new_id(c);
    c->c_true = new_id(c);
    c->c_false = new_id(c);
    EMIT(&c->types, OpConstantTrue, c->t_bool, c->c_true);
    EMIT(&c->types, OpConstantFalse, c->t_bool, c->c_false);

    /* Uniform arrays need a 16-byte stride, hence uvec4[]. */
    t_arr_sgpr = new_id(c);
    t_arr_vgpr = new_id(c);
    t_arr_ubo = new_id(c);
    t_rtarr = new_id(c);
    t_ubo = new_id(c);
    c->t_ssbo = new_id(c);
    {
        uint32_t c128 = const_u32(c, 128), c256 = const_u32(c, 256);
        uint32_t cubo = const_u32(c, RDNA_SPIRV_UBO_DWORDS / 4u);
        EMIT(&c->types, OpTypeArray, t_arr_sgpr, c->t_u32, c128);
        EMIT(&c->types, OpTypeArray, t_arr_vgpr, c->t_u32, c256);
        EMIT(&c->types, OpTypeArray, t_arr_ubo, c->t_uvec4, cubo);
    }
    EMIT(&c->types, OpTypeRuntimeArray, t_rtarr, c->t_u32);
    EMIT(&c->types, OpTypeStruct, t_ubo, t_arr_ubo);
    EMIT(&c->types, OpTypeStruct, c->t_ssbo, t_rtarr);
    c->t_ptr_fn_u32 = pointer_type(c, ScFunction, c->t_u32);
    t_ptr_fn_sgpr = pointer_type(c, ScFunction, t_arr_sgpr);
    t_ptr_fn_vgpr = pointer_type(c, ScFunction, t_arr_vgpr);
    t_ptr_ubo = pointer_type(c, ScUniform, t_ubo);
    c->t_ptr_ubo_u32 = pointer_type(c, ScUniform, c->t_u32);
    c->t_ptr_ssbo = pointer_type(c, ScStorageBuffer, c->t_ssbo);
    c->t_ptr_ssbo_u32 = pointer_type(c, ScStorageBuffer, c->t_u32);
    t_ptr_in_u32 = pointer_type(c, ScInput, c->t_u32);
    t_ptr_in_uvec3 = pointer_type(c, ScInput, c->t_uvec3);
    t_ptr_in_bool = pointer_type(c, ScInput, c->t_bool);
    c->t_ptr_in_vec4 = pointer_type(c, ScInput, c->t_vec4);
    c->t_ptr_out_vec4 = pointer_type(c, ScOutput, c->t_vec4);
    t_ptr_out_f32 = pointer_type(c, ScOutput, c->t_f32);
    t_fn = new_id(c);
    EMIT(&c->types, OpTypeFunction, t_fn, c->t_void);
    null_sgpr = new_id(c);
    null_vgpr = new_id(c);
    EMIT(&c->types, OpConstantNull, t_arr_sgpr, null_sgpr);
    EMIT(&c->types, OpConstantNull, t_arr_vgpr, null_vgpr);

    decorate(c, t_arr_ubo, DecArrayStride, 16);
    decorate(c, t_rtarr, DecArrayStride, 4);
    EMIT(&c->dec, OpDecorate, t_ubo, DecBlock);
    EMIT(&c->dec, OpDecorate, c->t_ssbo, DecBlock);
    EMIT(&c->dec, OpMemberDecorate, t_ubo, 0, DecOffset, 0);
    EMIT(&c->dec, OpMemberDecorate, c->t_ssbo, 0, DecOffset, 0);

    c->v_ubo = new_id(c);
    decorate(c, c->v_ubo, DecSet, opt->set);
    decorate(c, c->v_ubo, DecBinding, RDNA_SPIRV_BIND_UBO);
    declare_var(&c->types, t_ptr_ubo, c->v_ubo, ScUniform);
    if (out->has_loop && stage == PROSPERO_STAGE_CS) {
        c->v_status = new_id(c);
        decorate(c, c->v_status, DecSet, opt->set);
        decorate(c, c->v_status, DecBinding, RDNA_SPIRV_BIND_STATUS);
        declare_var(&c->types, c->t_ptr_ssbo, c->v_status, ScStorageBuffer);
    }

    if (stage == PROSPERO_STAGE_CS) {
        c->v_wgid = input_var(c, t_ptr_in_uvec3, 26, ScInput);
        c->v_lid = input_var(c, t_ptr_in_uvec3, 27, ScInput);
    } else if (stage == PROSPERO_STAGE_VS) {
        c->v_vid = input_var(c, t_ptr_in_u32, 42, ScInput);
        c->v_iid = input_var(c, t_ptr_in_u32, 43, ScInput);
        c->v_pos = input_var(c, c->t_ptr_out_vec4, 0, ScOutput);
        for (i = 0; i < opt->nparams; i++) {
            c->v_param[i] = new_id(c);
            decorate(c, c->v_param[i], DecLocation, i);
            declare_var(&c->types, c->t_ptr_out_vec4, c->v_param[i], ScOutput);
            c->io[c->nio++] = c->v_param[i];
        }
    } else {
        c->v_fragcoord = input_var(c, c->t_ptr_in_vec4, 15, ScInput);
        if (opt->ps_input_addr & (1u << 12)) {
            c->v_frontface = input_var(c, t_ptr_in_bool, 17, ScInput);
        }
        for (i = 0; i < 8u; i++) {
            if (!(opt->mrt_mask & (1u << i))) {
                continue;
            }
            c->v_mrt[i] = new_id(c);
            decorate(c, c->v_mrt[i], DecLocation, i);
            declare_var(&c->types, c->t_ptr_out_vec4, c->v_mrt[i], ScOutput);
            c->io[c->nio++] = c->v_mrt[i];
        }
        for (i = 0; i < (uint32_t)n; i++) {
            if (insns[i].kind == RDNA_K_EXP && insns[i].target == 8u &&
                (insns[i].en & 1u)) {
                out->depth_export = true;
            }
        }
        if (out->depth_export) {
            c->v_fragdepth = input_var(c, t_ptr_out_f32, 22, ScOutput);
        }
    }

    /* Function prologue: all variables first, then register state. */
    entry = new_id(c);
    EMIT(&c->body, OpFunction, c->t_void, main_id, 0, t_fn);
    EMIT(&c->body, OpLabel, entry);
    c->v_sgpr = new_id(c);
    c->v_vgpr = new_id(c);
    c->reg_ids = c->next_id;
    c->next_id += REG_SLOTS;
    c->v_scc = c->reg_ids + REG_SCC;
    c->v_exec = c->reg_ids + REG_EXEC;
    c->v_pc = new_id(c);
    c->v_alive = new_id(c);
    c->v_iter = new_id(c);
    EMIT(&c->body, OpVariable, t_ptr_fn_sgpr, c->v_sgpr, ScFunction,
         null_sgpr);
    EMIT(&c->body, OpVariable, t_ptr_fn_vgpr, c->v_vgpr, ScFunction,
         null_vgpr);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_scc, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_exec, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_pc, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_alive, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_iter, ScFunction);
    c->ptrs_at = c->body.cnt;
    store(c, c->v_scc, K(0));
    store(c, c->v_exec, K(1));
    store(c, c->v_pc, K(0));
    store(c, c->v_alive, K(0));
    store(c, c->v_iter, K(0));
    for (i = 0; i < c->user_sgprs; i++) {
        store(c, sgpr_ptr(c, c->user_base + i),
              ubo_load(c, RDNA_SPIRV_UBO_USER + i));
    }
    if (stage == PROSPERO_STAGE_CS) {
        uint32_t wgid = load(c, c->t_uvec3, c->v_wgid);
        uint32_t lid = load(c, c->t_uvec3, c->v_lid);
        uint32_t s = c->user_sgprs;
        if (opt->rsrc2 & (1u << 10)) {
            reject(c, "thread group size SGPR");
        }
        for (k = 0; k < 3u; k++) {
            if (opt->rsrc2 & (1u << (7u + k))) {
                c->origin[s] = ORIGIN_NONE;
                store(c, sgpr_ptr(c, s++), extract(c, c->t_u32, wgid, k));
            }
            store(c, vgpr_ptr(c, k), extract(c, c->t_u32, lid, k));
        }
    } else if (stage == PROSPERO_STAGE_VS) {
        uint32_t vid = load(c, c->t_u32, c->v_vid);
        uint32_t iid = load(c, c->t_u32, c->v_iid);
        uint32_t zero = const_f32(c, 0);
        uint32_t comp[4] = { zero, zero, zero, zero };

        if (opt->ngg) {
            /* merged wave info: one ES vertex, no primitives */
            store(c, sgpr_ptr(c, 3), K(1));
            c->origin[3] = ORIGIN_NONE;
            store(c, vgpr_ptr(c, 5), vid);
            store(c, vgpr_ptr(c, 8), iid);
        } else {
            store(c, vgpr_ptr(c, 0), vid);
            store(c, vgpr_ptr(c, 3), iid);
        }
        /* A vertex that never exports must not produce primitives. */
        store(c, c->v_pos, vec4_of(c, comp));
        for (i = 0; i < opt->nparams; i++) {
            store(c, c->v_param[i], vec4_of(c, comp));
        }
    } else {
        init_pixel_inputs(c);
        if (out->depth_export) {
            uint32_t fc = load(c, c->t_vec4, c->v_fragcoord);
            store(c, c->v_fragdepth, extract(c, c->t_f32, fc, 2));
        }
    }

    /*
     * One selection construct per basic block. With backward branches the
     * whole sequence runs inside a bounded loop.
     */
    if (out->has_loop) {
        uint32_t body = new_id(c);
        loop_head = new_id(c);
        loop_cont = new_id(c);
        loop_merge = new_id(c);
        regs_flush(c);
        regs_forget(c, 0, REG_SLOTS);
        EMIT(&c->body, OpBranch, loop_head);
        EMIT(&c->body, OpLabel, loop_head);
        EMIT(&c->body, OpLoopMerge, loop_merge, loop_cont, 0);
        EMIT(&c->body, OpBranch, body);
        EMIT(&c->body, OpLabel, body);
    }
    blk_origin = g_new(int16_t, (size_t)nblocks * 128u);
    blk_add_node = g_new(int16_t, nblocks);
    blk_add_cv = g_new0(uint32_t, nblocks);
    blk_reached = g_new0(bool, nblocks);
    memcpy(blk_origin, c->origin, sizeof(c->origin));
    blk_add_node[0] = ORIGIN_NONE;
    c->scc_node = ORIGIN_NONE;
    blk_reached[0] = true;
    c->blk_exec = g_new0(bool, nblocks);
    c->blk_exec[0] = true;

    for (i = 0; ok && i < (uint32_t)n; i++) {
        const RdnaInsn *in = &insns[i];
        uint32_t blk;

        if (leader[i]) {
            uint32_t j, m;
            bool full;

            c->scc_node = ORIGIN_NONE;
            blk = (uint32_t)block_of_pc[in->pc];
            cur_blk = blk;
            if (blk_reached[blk]) {
                memcpy(c->origin, blk_origin + blk * 128u, sizeof(c->origin));
                c->last_add_node = blk_add_node[blk];
                c->last_add_cv = blk_add_cv[blk];
            } else {
                for (j = 0; j < 128u; j++) {
                    c->origin[j] = ORIGIN_NONE;
                }
                c->last_add_node = ORIGIN_NONE;
            }
            full = blk_reached[blk] && c->blk_exec[blk];
            /* Registers a loop rewrites are unknown from its header on. */
            for (j = i; j < (uint32_t)n; j++) {
                if (insns[j].kind == RDNA_K_BRANCH && target_of[j] == i) {
                    for (m = i; m <= j; m++) {
                        forget_writes(c, &insns[m]);
                    }
                    c->last_add_node = ORIGIN_NONE;
                    full = false;
                }
            }
            merge = begin_if(c, B2(OpIEqual, load(c, c->t_u32, c->v_pc),
                                   K(blk)));
            if (full) {
                c->reg.val[REG_EXEC] = K(1);
            }
            block_open = true;
        }
        ok = lower_insn(c, in);
        if (ok && (i + 1u == (uint32_t)n || leader[i + 1u])) {
            uint32_t next = i + 1u < (uint32_t)n
                            ? (uint32_t)block_of_pc[insns[i + 1u].pc]
                            : nblocks;
            uint32_t pc_val;

            if (blk_reached[cur_blk]) {
                if (in->kind == RDNA_K_BRANCH || in->kind == RDNA_K_SWAPPC) {
                    uint32_t tgt =
                        (uint32_t)block_of_pc[insns[target_of[i]].pc];
                    if (tgt > cur_blk) {
                        propagate_origin(c, blk_origin, blk_add_node,
                                         blk_add_cv, blk_reached, tgt);
                    }
                    if (in->kind == RDNA_K_BRANCH &&
                        in->alu != RDNA_BR_ALWAYS && next < nblocks) {
                        propagate_origin(c, blk_origin, blk_add_node,
                                         blk_add_cv, blk_reached, next);
                    }
                } else if (in->kind != RDNA_K_ENDPGM && next < nblocks) {
                    propagate_origin(c, blk_origin, blk_add_node,
                                     blk_add_cv, blk_reached, next);
                }
            }
            if (in->kind == RDNA_K_ENDPGM) {
                pc_val = K(nblocks);
            } else if (in->kind == RDNA_K_SWAPPC) {
                uint32_t inside = sled_target_ok(c, in, in->pc + 1u,
                                                 insns[target_of[i]].pc);

                set_status(c, op1(c, OpLogicalNot, c->t_bool, inside));
                pc_val = sel(c, inside,
                             K(block_of_pc[insns[target_of[i]].pc]),
                             K(nblocks));
            } else if (in->kind == RDNA_K_BRANCH) {
                uint32_t tgt = (uint32_t)block_of_pc[insns[target_of[i]].pc];
                pc_val = in->alu == RDNA_BR_ALWAYS
                         ? K(tgt)
                         : sel(c, branch_cond(c, in->alu), K(tgt), K(next));
            } else {
                pc_val = K(next);
            }
            store(c, c->v_pc, pc_val);
            end_if(c, merge);
            block_open = false;
        }
        ok = ok && !c->why;
    }
    if (!ok || c->why || block_open) {
        snprintf(err, err_len, "SPIR-V: %s",
                 c->why ? c->why : "translation failed");
        ok = false;
        goto done;
    }
    if (out->has_loop) {
        uint32_t iter, more;

        EMIT(&c->body, OpBranch, loop_cont);
        EMIT(&c->body, OpLabel, loop_cont);
        iter = U2(OpIAdd, load(c, c->t_u32, c->v_iter), K(1));
        store(c, c->v_iter, iter);
        more = op2(c, OpLogicalAnd, c->t_bool,
                   B2(OpULessThan, load(c, c->t_u32, c->v_pc), K(nblocks)),
                   B2(OpULessThan, iter, K(SPV_LOOP_BUDGET)));
        EMIT(&c->body, OpBranchConditional, more, loop_head, loop_merge);
        EMIT(&c->body, OpLabel, loop_merge);
        regs_forget(c, 0, REG_SLOTS);
        if (stage == PROSPERO_STAGE_CS) {
            set_status(c, B2(OpULessThan, load(c, c->t_u32, c->v_pc),
                             K(nblocks)));
        }
    }

    if (c->smooth_mask & out->flat_mask) {
        snprintf(err, err_len, "SPIR-V: input used both flat and smooth");
        ok = false;
        goto done;
    }
    if (c->linear_mask & c->persp_mask) {
        snprintf(err, err_len, "SPIR-V: input used linear and perspective");
        ok = false;
        goto done;
    }
    for (i = 0; i < 32u; i++) {
        if (stage != PROSPERO_STAGE_PS || !c->v_param[i]) {
            continue;
        }
        if (out->flat_mask & (1u << i)) {
            EMIT(&c->dec, OpDecorate, c->v_param[i], DecFlat);
        } else if (c->linear_mask & (1u << i)) {
            EMIT(&c->dec, OpDecorate, c->v_param[i], DecNoPerspective);
        }
    }
    /* Any BUFLOAD used to resolve a pointer/descriptor must be read-only. */
    if (bufload_from_written(out)) {
        snprintf(err, err_len, "SPIR-V: descriptor loaded from written buffer");
        ok = false;
        goto done;
    }
    /* Unwritten buffers must say so: graphics stages have no store feature. */
    for (i = 0; i < out->nbuffers; i++) {
        if (!out->buffers[i].written) {
            EMIT(&c->dec, OpDecorate, c->v_buffer[i], DecNonWritable);
        }
    }

    if (c->has_done_export) {
        uint32_t kill_lbl = new_id(c), keep = new_id(c);
        uint32_t dead = B2(OpIEqual, load(c, c->t_u32, c->v_alive), K(0));
        EMIT(&c->body, OpSelectionMerge, keep, 0);
        EMIT(&c->body, OpBranchConditional, dead, kill_lbl, keep);
        EMIT(&c->body, OpLabel, kill_lbl);
        emitn(&c->body, OpKill, NULL, 0);
        EMIT(&c->body, OpLabel, keep);
    }
    emitn(&c->body, OpReturn, NULL, 0);
    emitn(&c->body, OpFunctionEnd, NULL, 0);

    if (stage == PROSPERO_STAGE_CS) {
        modes[nmodes++] = 3;
        modes[nmodes++] = 17;           /* LocalSize */
        for (k = 0; k < 3u; k++) {
            modes[nmodes++] = MAX(1u, opt->local[k]);
        }
    } else if (stage == PROSPERO_STAGE_PS) {
        modes[nmodes++] = 0;
        modes[nmodes++] = 7;            /* OriginUpperLeft */
        if (out->depth_export) {
            modes[nmodes++] = 0;
            modes[nmodes++] = 12;       /* DepthReplacing */
        }
    }
    finish_module(c, main_id, stage == PROSPERO_STAGE_CS ? 5u
                  : stage == PROSPERO_STAGE_VS ? 0u : 4u, modes, nmodes, out);

done:
    free_sections(c);
    return ok;
}

bool rdna_spirv_rect_gs(uint32_t nparams, uint32_t flat_mask,
                        RdnaSpirvModule *out)
{
    static const uint32_t modes[] = {
        0, 22,          /* Triangles */
        1, 0, 1,        /* Invocations 1 */
        0, 29,          /* OutputTriangleStrip */
        1, 26, 4,       /* OutputVertices 4 */
    };
    SpvCtx ctx = { 0 }, *c = &ctx;
    uint32_t t_arr, t_ptr_in_arr, t_fn, c3, main_id, entry;
    uint32_t in_pos, out_pos, in_param[32], out_param[32];
    uint32_t pos[3], x[3], y[3], corner[2], idx[3], v, i, k;

    memset(out, 0, sizeof(*out));
    if (nparams > 32u) {
        return false;
    }
    begin_module(c);
    main_id = new_id(c);
    c3 = const_u32(c, 3);
    t_arr = new_id(c);
    EMIT(&c->types, OpTypeArray, t_arr, c->t_vec4, c3);
    t_ptr_in_arr = pointer_type(c, ScInput, t_arr);
    c->t_ptr_in_vec4 = pointer_type(c, ScInput, c->t_vec4);
    c->t_ptr_out_vec4 = pointer_type(c, ScOutput, c->t_vec4);
    t_fn = new_id(c);
    EMIT(&c->types, OpTypeFunction, t_fn, c->t_void);

    in_pos = input_var(c, t_ptr_in_arr, 0, ScInput);
    out_pos = input_var(c, c->t_ptr_out_vec4, 0, ScOutput);
    for (i = 0; i < nparams; i++) {
        in_param[i] = new_id(c);
        out_param[i] = new_id(c);
        decorate(c, in_param[i], DecLocation, i);
        decorate(c, out_param[i], DecLocation, i);
        declare_var(&c->types, t_ptr_in_arr, in_param[i], ScInput);
        declare_var(&c->types, c->t_ptr_out_vec4, out_param[i], ScOutput);
        c->io[c->nio++] = in_param[i];
        c->io[c->nio++] = out_param[i];
    }

    entry = new_id(c);
    EMIT(&c->body, OpFunction, c->t_void, main_id, 0, t_fn);
    EMIT(&c->body, OpLabel, entry);
    for (i = 0; i < 3u; i++) {
        uint32_t w;
        pos[i] = load(c, c->t_vec4,
                      op2(c, OpAccessChain, c->t_ptr_in_vec4, in_pos, K(i)));
        w = extract(c, c->t_f32, pos[i], 3);
        x[i] = F2(OpFDiv, extract(c, c->t_f32, pos[i], 0), w);
        y[i] = F2(OpFDiv, extract(c, c->t_f32, pos[i], 1), w);
    }
    /* The right-angle corner shares X with one neighbour, Y with the other. */
    for (i = 0; i < 2u; i++) {
        uint32_t a = (i + 1u) % 3u, b = (i + 2u) % 3u;
        uint32_t first = op2(c, OpLogicalAnd, c->t_bool,
                             B2(OpFOrdEqual, x[i], x[a]),
                             B2(OpFOrdEqual, y[i], y[b]));
        uint32_t second = op2(c, OpLogicalAnd, c->t_bool,
                              B2(OpFOrdEqual, x[i], x[b]),
                              B2(OpFOrdEqual, y[i], y[a]));
        corner[i] = op2(c, OpLogicalOr, c->t_bool, first, second);
    }
    idx[0] = sel(c, corner[0], K(0), sel(c, corner[1], K(1), K(2)));
    for (i = 1; i < 3u; i++) {
        idx[i] = sel(c, B2(OpIEqual, idx[i - 1u], K(2)), K(0),
                     U2(OpIAdd, idx[i - 1u], K(1)));
    }
    /* corner, neighbour, neighbour, then the opposite corner */
    for (v = 0; v < 4u; v++) {
        for (k = 0; k <= nparams; k++) {
            uint32_t var = k ? in_param[k - 1u] : in_pos;
            uint32_t dst = k ? out_param[k - 1u] : out_pos;
            uint32_t val;

            if (k && (flat_mask & (1u << (k - 1u)))) {
                val = load(c, c->t_vec4, op2(c, OpAccessChain,
                           c->t_ptr_in_vec4, var, K(0)));
            } else if (v < 3u) {
                val = load(c, c->t_vec4, op2(c, OpAccessChain,
                           c->t_ptr_in_vec4, var, idx[v]));
            } else {
                uint32_t q[3];
                for (i = 0; i < 3u; i++) {
                    q[i] = load(c, c->t_vec4, op2(c, OpAccessChain,
                                c->t_ptr_in_vec4, var, idx[i]));
                }
                val = op2(c, OpFSub, c->t_vec4,
                          op2(c, OpFAdd, c->t_vec4, q[1], q[2]), q[0]);
            }
            store(c, dst, val);
        }
        emitn(&c->body, OpEmitVertex, NULL, 0);
    }
    emitn(&c->body, OpEndPrimitive, NULL, 0);
    emitn(&c->body, OpReturn, NULL, 0);
    emitn(&c->body, OpFunctionEnd, NULL, 0);

    finish_module(c, main_id, 3u /* Geometry */, modes, ARRAY_SIZE(modes),
                  out);
    free_sections(c);
    return true;
}

void rdna_spirv_free(RdnaSpirvModule *mod)
{
    g_free(mod->words);
    memset(mod, 0, sizeof(*mod));
}
