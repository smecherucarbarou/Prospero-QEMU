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
#include <math.h>
#include <float.h>
#include "qemu/host-utils.h"
#include "rdna_spirv.h"

#define SPV_MAGIC          0x07230203u
#define SPV_VERSION_1_3    0x00010300u
#define MAX_INSNS          PROSPERO_MAX_SHADER_DWORDS
#define SPV_LOOP_BUDGET    65536u
#define ORIGIN_NONE        (-1)
#define ORIGIN_USER        (-2)

enum {
    OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22,
    OpTypeVector = 23, OpTypeArray = 28, OpTypeRuntimeArray = 29,
    OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33,
    OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43,
    OpConstantComposite = 44, OpConstantNull = 46, OpFunction = 54,
    OpFunctionEnd = 56,
    OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpDecorate = 71, OpMemberDecorate = 72, OpCompositeConstruct = 80,
    OpCompositeExtract = 81, OpConvertFToU = 109, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpUConvert = 113, OpFConvert = 115, OpBitcast = 124,
    OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132,
    OpFMul = 133, OpUDiv = 134, OpUMod = 137, OpFDiv = 136, OpUMulExtended = 151, OpSMulExtended = 152,
    OpIsNan = 156, OpIsInf = 157, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168,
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
    OpBitFieldSExtract = 202, OpBitFieldUExtract = 203, OpBitReverse = 204, OpBitCount = 205,
    OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249,
    OpControlBarrier = 224, OpPhi = 245, OpAtomicLoad = 227, OpAtomicExchange = 229,
    OpAtomicCompareExchange = 230, OpAtomicIAdd = 234, OpAtomicISub = 235,
    OpAtomicSMin = 236, OpAtomicUMin = 237, OpAtomicSMax = 238,
    OpAtomicUMax = 239, OpAtomicAnd = 240, OpAtomicOr = 241,
    OpAtomicXor = 242,
    OpBranchConditional = 250, OpKill = 252, OpReturn = 253,
    OpTypeImage = 25, OpTypeSampledImage = 27, OpImageSampleImplicitLod = 87,
    OpImageSampleExplicitLod = 88, OpImageFetch = 95, OpImageGather = 96,
    OpImage = 100,
    OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLod = 105,
    OpImageQueryLevels = 106, OpImageQuerySamples = 107,
    OpSMod = 139, OpDPdx = 207, OpDPdy = 208,
    OpEmitVertex = 218, OpEndPrimitive = 219,
    OpLoopMerge = 246,
    OpGroupNonUniformBallot = 339, OpGroupNonUniformShuffle = 345,
    OpGroupNonUniformShuffleXor = 346,
    OpGroupNonUniformQuadBroadcast = 365, OpGroupNonUniformQuadSwap = 366,
};

/* GLSL.std.450 */
enum {
    GlslRoundEven = 2, GlslTrunc = 3, GlslFAbs = 4, GlslSAbs = 5,
    GlslFloor = 8,
    GlslCeil = 9, GlslSin = 13, GlslCos = 14, GlslExp2 = 29, GlslLog2 = 30,
    GlslSqrt = 31, GlslUMin = 38, GlslSMin = 39, GlslUMax = 41,
    GlslSMax = 42, GlslFma = 50, GlslLdexp = 53, GlslPackHalf2x16 = 58,
    GlslUnpackHalf2x16 = 62, GlslFindILsb = 73, GlslFindUMsb = 75,
    GlslNMin = 79, GlslNMax = 80, GlslUnpackSnorm2x16 = 60,
    GlslUnpackUnorm2x16 = 61,
};

enum {
    ScUniformConstant = 0, ScInput = 1, ScUniform = 2, ScOutput = 3,
    ScWorkgroup = 4, ScPrivate = 6, ScFunction = 7, ScStorageBuffer = 12,
};

enum {
    DecBlock = 2, DecArrayStride = 6, DecBuiltIn = 11, DecNoPerspective = 13,
    DecFlat = 14, DecCoherent = 23, DecNonWritable = 24, DecLocation = 30,
    DecBinding = 33, DecNoContraction = 42,
    DecSet = 34, DecOffset = 35, DecPerVertex = 5285,
};

enum { BuiltInBaryCoord = 5286, BuiltInBaryCoordNoPersp = 5287 };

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
enum { REG_VGPR = 128, REG_SCC = 384, REG_EXEC = 385, REG_SPILL = 386,
       MAX_SPILLS = 64, REG_SLOTS = REG_SPILL + MAX_SPILLS };
/* What is known of s0-s127 and of the lanes that SGPRs are spilled to. */
enum { ORIGINS = 128 + MAX_SPILLS };

typedef struct SpvRegs {
    uint32_t val[REG_SLOTS];            /* id of the value, or 0: in memory */
    bool touched[REG_SLOTS];            /* written since the last begin_if() */
    uint32_t exec_nz;                   /* EXEC != 0, or 0 */
} SpvRegs;

/* How a value was made: for what low_zeros() can prove. op 0: unknown. */
typedef struct SpvDef {
    uint32_t op, a, b, d;               /* OpConstant: a is the value */
} SpvDef;

#define DEF_EXEC 0xffffffffu            /* EXEC or EXEC != 0: a is its first id */

typedef struct SpvCtx {
    SpvBuf hdr, dec, types, body;
    SpvDef *defs;                       /* by id */
    uint32_t ndefs;
    /* Ids that registers not in reg.val are equal to. They need not be
     * visible here: only their definitions are used. */
    uint32_t reg_was[REG_SLOTS];
    SpvBuf reg_vars;                    /* scalar register OpVariables */
    SpvBuf ptrs;                        /* register pointers, in the entry block */
    uint32_t ptrs_at;                   /* where in body they go */
    uint32_t reg_ids;                   /* REG_SLOTS ids; 0: no registers */
    bool dyn_sgpr, dyn_vgpr;            /* dynamic reg indexing (movrel/vswap) */
    bool reg_made[REG_SLOTS], reg_dirty[REG_SLOTS];
    uint32_t t_f64;             /* 0 until image_bvh_intersect_ray needs it */
    const RdnaInsn *insns;      /* the program, and where its blocks start */
    uint32_t ninsns;
    const bool *leader;
    uint32_t pick_dx[3], pick_dy[3];    /* derivatives of its coordinates */
    uint32_t pick;              /* image slot + 1 that lower_pick() is at */
    uint8_t pool[RDNA_SPIRV_PICK_POOLS];    /* its first slot + 1 */
    uint32_t v_stack, t_ptr_stack;  /* private memory, 0 until FLAT needs it */
    SpvRegs reg, reg_saved[24];
    uint32_t reg_depth;
    bool *blk_exec;                     /* EXEC is 1 on entry to the block */
    GHashTable *k_u32, *k_f32;          /* constant -> id */
    uint32_t next_id;
    uint32_t glsl;
    uint32_t t_void, t_bool, t_u32, t_f32, t_vec2, t_vec3, t_vec4;
    uint32_t t_uvec2, t_uvec3, t_uvec4;
    uint32_t t_pair;                    /* struct { u32, u32 } */
    uint32_t t_ssbo;
    uint32_t t_u8, t_ssbo_u8, t_ptr_ssbo_u8, t_ptr_ssbo_u8_elem;
    bool has_8bit_buf;
    /* one image type per RdnaSpirvView, made when first used */
    /* A sampled-image type includes both the coordinate rank and scalar type. */
    uint32_t t_image[2 * RDNA_VIEW_COUNT], t_sampled[2 * RDNA_VIEW_COUNT];
    uint32_t t_ptr_image[2 * RDNA_VIEW_COUNT];
    uint32_t t_ptr_fn_u32, t_ptr_ubo_u32, t_ptr_ssbo_u32, t_ptr_ssbo;
    uint32_t t_ptr_in_vec4, t_ptr_out_vec4, t_ptr_in_vec3;
    uint32_t c_true, c_false;
    uint32_t v_ubo, v_status;
    uint32_t v_lds, t_ptr_lds, lds_words;
    bool vertex_lds;            /* LDS of a one-vertex NGG group: a local array */
    bool mask_pair;             /* one lane of a wave64: masks have two words */
    bool pixel_lds;             /* PS: LDS only holds VGPRs, see lds_is_private() */
    bool wave64;
    uint32_t wave_lane, wave_shift, wave_low;
    uint32_t wave_threads, wave_base, wave_scratch, wave_scratch_end;
    uint32_t block_cond, block_merge;
    uint32_t v_buffer[RDNA_SPIRV_MAX_BUFFERS];
    uint32_t v_buffer_u8[RDNA_SPIRV_MAX_BUFFERS];
    uint32_t v_image[RDNA_SPIRV_MAX_IMAGES];
    uint32_t v_wgid, v_lid, v_vid, v_iid, v_pos;
    uint32_t v_base_vtx, v_base_inst, v_draw_id;
    bool draw_params;
    uint32_t v_fragcoord, v_frontface, v_fragdepth;
    uint32_t v_param[32], v_mrt[8];
    bool bary;                  /* barycentrics are values in VGPRs */
    bool want_bary;             /* rejected for want of them */
    uint32_t v_vert[32], t_ptr_in_verts, t_ptr_in_f32;
    uint32_t v_sgpr, v_vgpr, v_scc, v_exec, v_pc, v_alive, v_iter;
    uint32_t v_missed;          /* PS: this pixel reported to the status word */
    int stored, sampled;        /* slots of the current image instruction */
    uint32_t io[80], nio;               /* entry point interface */
    const RdnaSpirvOptions *opt;
    RdnaSpirvModule *mod;
    ProsperoShaderStage stage;
    uint32_t user_base, user_sgprs;
    int16_t origin[ORIGINS];            /* node, or ORIGIN_* */
    uint16_t spill[MAX_SPILLS];         /* PS: VGPR << 6 | lane, see find_spills() */
    uint32_t nspills;
    bool bary_live[256];                /* VGPR still holds a barycentric */
    bool bary_linear[256];
    uint32_t smooth_mask, linear_mask, persp_mask;
    bool image_query;
    bool image_gather_ext;
    bool min_lod;
    bool subgroup_quad;
    uint32_t ballot_at, v_ballot;       /* see wave_round() */
    bool sub32;                         /* full 32-lane subgroups (wave64) */
    uint8_t own;                /* OWN_*, of this instruction: own_masks() */
    uint8_t lds_open;           /* LDS_*: accesses since the last barrier */
    uint32_t v_subgroup, v_sublane;
    bool straight;                      /* one basic block */
    bool has_done_export;
    bool entry_block;                   /* lowering the first block */
    bool all_alive;                     /* it exports "done" for every pixel */
    uint32_t cur_pc;
    int16_t add_sum;                    /* block-local register ADD defining SCC */
    int16_t last_add_node;
    uint32_t last_add_cv;
    int16_t scc_node;                   /* CMP node in SCC, or ORIGIN_NONE */
    uint8_t guard;                      /* what holds in the current block */
    uint32_t nsmem;                     /* loads through known pointers */
    const char *why;                    /* first rejection reason */
} SpvCtx;

static void set_status(SpvCtx *c, uint32_t bad);
static int origin_of(SpvCtx *c, uint32_t sgpr);
static void track_salu(SpvCtx *c, const RdnaInsn *in, bool wide, int out[2]);
static int node_add_opt(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                        uint32_t value, bool fail_on_full);
static int operand_node(SpvCtx *c, uint32_t code, uint32_t lit);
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

static void def_note(SpvCtx *c, uint32_t id, uint32_t op, uint32_t a,
                     uint32_t b, uint32_t d)
{
    if (id >= c->ndefs) {
        uint32_t n = MAX(id + 1u, c->ndefs * 2u);

        c->defs = g_renew(SpvDef, c->defs, n);
        memset(c->defs + c->ndefs, 0, (n - c->ndefs) * sizeof(*c->defs));
        c->ndefs = n;
    }
    c->defs[id] = (SpvDef) { op, a, b, d };
}

static uint32_t const_u32(SpvCtx *c, uint32_t val)
{
    uint32_t id = const_of(c, &c->k_u32, c->t_u32, val);

    def_note(c, id, OpConstant, val, 0, 0);
    return id;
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
    if (type == c->t_u32) {
        def_note(c, id, op, a, b, 0);
    }
    return id;
}

static uint32_t op3(SpvCtx *c, uint32_t op, uint32_t type, uint32_t a,
                    uint32_t b, uint32_t d)
{
    uint32_t id = new_id(c);
    EMIT(&c->body, op, type, id, a, b, d);
    if (type == c->t_u32) {
        def_note(c, id, op, a, b, d);
    }
    return id;
}

static uint32_t same_exec(const SpvCtx *c, uint32_t id)
{
    return id < c->ndefs && c->defs[id].op == DEF_EXEC ? c->defs[id].a : id;
}

/* A constant, also after the masking of a shift count. */
static bool known_value(const SpvCtx *c, uint32_t id, uint32_t *val)
{
    const SpvDef *v = id < c->ndefs ? &c->defs[id] : NULL;

    if (v && v->op == OpBitwiseAnd && v->a < c->ndefs && v->b < c->ndefs &&
        c->defs[v->a].op == OpConstant && c->defs[v->b].op == OpConstant) {
        *val = c->defs[v->a].a & c->defs[v->b].a;
        return true;
    }
    if (v && v->op == OpConstant) {
        *val = v->a;
        return true;
    }
    return false;
}

static bool known_active_value(const SpvCtx *c, uint32_t id, uint32_t *val)
{
    const SpvDef *v = id < c->ndefs ? &c->defs[id] : NULL;

    if (known_value(c, id, val)) {
        return true;
    }
    if (v && v->op == OpSelect &&
        same_exec(c, v->a) == same_exec(c, c->reg.exec_nz)) {
        return known_value(c, v->b, val);
    }
    return false;
}

/*
 * How many low bits of a value are certainly zero, where the boolean "given"
 * holds. Values are SSA, so what was true when one was made stays true.
 */
static uint32_t low_zeros(const SpvCtx *c, uint32_t id, uint32_t given,
                          unsigned depth)
{
    const SpvDef *v = id < c->ndefs ? &c->defs[id] : NULL;
    uint32_t a, b;

    if (!v || !depth) {
        return 0;
    }
    switch (v->op) {
    case OpConstant:
        return v->a ? ctz32(v->a) : 32u;
    case OpShiftLeftLogical:
        /* a shift of 32 or more is undefined */
        return known_value(c, v->b, &b) && b < 32u
               ? MIN(32u, low_zeros(c, v->a, given, depth - 1u) + b) : 0;
    case OpIAdd: case OpISub: case OpBitwiseOr: case OpBitwiseXor:
        a = low_zeros(c, v->a, given, depth - 1u);
        b = low_zeros(c, v->b, given, depth - 1u);
        return MIN(a, b);
    case OpBitwiseAnd:
        a = low_zeros(c, v->a, given, depth - 1u);
        b = low_zeros(c, v->b, given, depth - 1u);
        return MAX(a, b);
    case OpIMul:
        a = low_zeros(c, v->a, given, depth - 1u);
        b = low_zeros(c, v->b, given, depth - 1u);
        return MIN(32u, a + b);
    case OpSelect:
        a = low_zeros(c, v->b, given, depth - 1u);
        if (same_exec(c, v->a) == same_exec(c, given)) {
            return a;
        }
        b = low_zeros(c, v->d, given, depth - 1u);
        return MIN(a, b);
    default:
        return 0;
    }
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
        uint32_t was = c->reg_was[ptr - c->reg_ids];

        *val = op1(c, OpLoad, type, ptr);
        if (was && ptr - c->reg_ids == REG_EXEC) {
            def_note(c, *val, DEF_EXEC, same_exec(c, was), 0, 0);
        } else if (was && was < c->ndefs) {
            SpvDef d = c->defs[was];

            def_note(c, *val, d.op, d.a, d.b, d.d);
        }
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
    c->reg_was[slot] = 0;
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
        c->reg_was[i] = 0;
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
        if (!c->reg.touched[i] && !old->val[i] && c->reg.val[i]) {
            c->reg_was[i] = c->reg.val[i];
        }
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
        if (array) {
            EMIT(&c->ptrs, OpAccessChain, c->t_ptr_fn_u32, c->reg_ids + slot,
                 array, K(n));
        } else {
            EMIT(&c->reg_vars, OpVariable, c->t_ptr_fn_u32, c->reg_ids + slot,
                 ScFunction, K(0));
        }
    }
    return c->reg_ids + slot;
}

static uint32_t sgpr_ptr(SpvCtx *c, uint32_t n)
{
    g_assert(n < REG_VGPR);
    return reg_ptr(c, n, c->v_sgpr, n);
}

/* Slot of the lane that a V_READLANE or V_WRITELANE of an SGPR uses, or -1. */
static int spill_slot(const SpvCtx *c, const RdnaInsn *in)
{
    uint32_t reg = in->alu == RDNA_LANE_WRITE ? in->dst : in->src[0] - 256u;
    uint32_t i;

    for (i = 0; i < c->nspills; i++) {
        if (c->spill[i] == (reg << 6 | (in->src[1] - 128u))) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t spill_ptr(SpvCtx *c, int slot)
{
    return reg_ptr(c, REG_SPILL + (uint32_t)slot, c->v_sgpr,
                   128u + (uint32_t)slot);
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
        uint32_t exec = load(c, c->t_u32, c->v_exec);

        c->reg.exec_nz = nz(c, exec);
        def_note(c, c->reg.exec_nz, DEF_EXEC, same_exec(c, exec), 0, 0);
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

/* Full mask words are uniform across the workgroup. VGPR writes and carry
 * inputs consume the bit for this guest lane, independent of host subgroups. */
static uint32_t wave_bit(SpvCtx *c, uint32_t lo, uint32_t hi)
{
    uint32_t word = sel(c, c->wave_low, lo, hi);

    return U2(OpBitwiseAnd, U2(OpShiftRightLogical, word, c->wave_shift), K(1));
}

static uint32_t wave_mask_any(SpvCtx *c, uint32_t reg)
{
    return U2(OpBitwiseOr, load(c, c->t_u32, sgpr_ptr(c, reg)),
              load(c, c->t_u32, sgpr_ptr(c, reg + 1u)));
}

static void wr_wave_mask(SpvCtx *c, uint32_t dst, uint32_t bit);

/* See own_masks() and mark_uniform_branches(). */
#define OWN_MASK 1u             /* of the mask it writes, a lane knows its bit */
#define OWN_SCC  2u             /* and SCC is the lane's bit of the result */
#define OWN_ANY  4u             /* a branch: any lane's bit counts, and
                                   READFIRSTLANE finds the first by them */
#define OWN_UNIF 8u             /* branch condition is uniform across the wave */

/* What lanes did in LDS since the last barrier. */
#define LDS_READ  1u
#define LDS_WRITE 2u

static uint32_t rd(SpvCtx *c, uint32_t code, uint32_t lit)
{
    uint32_t v;

    if (code >= 256u) {
        if (c->bary_live[(code - 256u) & 255u]) {
            c->want_bary = true;
            reject(c, "barycentric register used outside v_interp");
        }
        return load(c, c->t_u32, vgpr_ptr(c, code - 256u));
    }
    if (is_sgpr_code(code) || (c->wave64 && (code == 126 || code == 127))) {
        return load(c, c->t_u32, sgpr_ptr(c, code));
    }
    if (c->wave64 && (code == 251 || code == 252)) {
        return from_bool(c, B2(OpIEqual,
                               wave_mask_any(c, code == 251 ? 106 : 126), K(0)));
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
    if (is_sgpr_code(code) || (c->wave64 && code == 126)) {
        return load(c, c->t_u32, sgpr_ptr(c, code + 1u));
    }
    return K((code >= 193u && code <= 208u) ? 0xffffffffu : 0u);
}

static void wr_s(SpvCtx *c, uint32_t code, uint32_t val)
{
    if (is_sgpr_code(code)) {
        c->origin[code] = ORIGIN_NONE;
        store(c, sgpr_ptr(c, code), val);
    } else if (c->wave64 && (code == 126u || code == 127u)) {
        store(c, sgpr_ptr(c, code), val);
        store(c, c->v_exec, wave_bit(c, rd(c, 126, 0), rd(c, 127, 0)));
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

/* Guest address of the byte `off` into the program. */
static void pc_value(SpvCtx *c, uint32_t off, uint32_t *lo, uint32_t *hi)
{
    uint32_t base = ubo_load(c, RDNA_SPIRV_UBO_PC);

    *lo = U2(OpIAdd, base, K(off));
    *hi = U2(OpIAdd, ubo_load(c, RDNA_SPIRV_UBO_PC + 1u),
             sel(c, B2(OpULessThan, *lo, base), K(1), K(0)));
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

static uint32_t f2h_mode(SpvCtx *c, uint32_t x, bool rtz);

static uint32_t legacy_mul(SpvCtx *c, uint32_t fa, uint32_t fb)
{
    uint32_t zero = const_f32(c, 0);
    uint32_t any = op2(c, OpLogicalOr, c->t_bool,
                       B2(OpFOrdEqual, fa, zero), B2(OpFOrdEqual, fb, zero));

    return op3(c, OpSelect, c->t_f32, any, zero, F2(OpFMul, fa, fb));
}

/* ---------------------------------------------- 64-bit values as two words */

typedef struct W2 {
    uint32_t lo, hi;
} W2;

static uint32_t b_and(SpvCtx *c, uint32_t a, uint32_t b)
{
    return op2(c, OpLogicalAnd, c->t_bool, a, b);
}

static uint32_t b_or(SpvCtx *c, uint32_t a, uint32_t b)
{
    return op2(c, OpLogicalOr, c->t_bool, a, b);
}

static uint32_t b_not(SpvCtx *c, uint32_t a)
{
    return op1(c, OpLogicalNot, c->t_bool, a);
}

static W2 w2(uint32_t lo, uint32_t hi)
{
    return (W2){ lo, hi };
}

static W2 w2_k(SpvCtx *c, uint64_t v)
{
    return w2(K((uint32_t)v), K((uint32_t)(v >> 32)));
}

static W2 w2_sel(SpvCtx *c, uint32_t cond, W2 a, W2 b)
{
    return w2(sel(c, cond, a.lo, b.lo), sel(c, cond, a.hi, b.hi));
}

static W2 w2_or(SpvCtx *c, W2 a, W2 b)
{
    return w2(U2(OpBitwiseOr, a.lo, b.lo), U2(OpBitwiseOr, a.hi, b.hi));
}

static W2 w2_and(SpvCtx *c, W2 a, W2 b)
{
    return w2(U2(OpBitwiseAnd, a.lo, b.lo), U2(OpBitwiseAnd, a.hi, b.hi));
}

static W2 w2_not(SpvCtx *c, W2 a)
{
    return w2(op1(c, OpNot, c->t_u32, a.lo), op1(c, OpNot, c->t_u32, a.hi));
}

static uint32_t w2_nz(SpvCtx *c, W2 a)
{
    return nz(c, U2(OpBitwiseOr, a.lo, a.hi));
}

static W2 w2_add(SpvCtx *c, W2 a, W2 b)
{
    uint32_t lo = U2(OpIAdd, a.lo, b.lo);
    uint32_t carry = from_bool(c, B2(OpULessThan, lo, a.lo));

    return w2(lo, U2(OpIAdd, U2(OpIAdd, a.hi, b.hi), carry));
}

static W2 w2_sub(SpvCtx *c, W2 a, W2 b)
{
    uint32_t borrow = from_bool(c, B2(OpULessThan, a.lo, b.lo));

    return w2(U2(OpISub, a.lo, b.lo),
              U2(OpISub, U2(OpISub, a.hi, b.hi), borrow));
}

static uint32_t w2_lt(SpvCtx *c, W2 a, W2 b)
{
    return b_or(c, B2(OpULessThan, a.hi, b.hi),
                b_and(c, B2(OpIEqual, a.hi, b.hi),
                      B2(OpULessThan, a.lo, b.lo)));
}

static uint32_t w2_eq(SpvCtx *c, W2 a, W2 b)
{
    return b_and(c, B2(OpIEqual, a.lo, b.lo), B2(OpIEqual, a.hi, b.hi));
}

/* (hi:lo) >> n's high word after a left shift by n in 1..31; 0 when n is 0 */
static uint32_t spill_up(SpvCtx *c, uint32_t lo, uint32_t n)
{
    return U2(OpShiftRightLogical, U2(OpShiftRightLogical, lo, K(1)),
              U2(OpISub, K(31), n));
}

static uint32_t spill_down(SpvCtx *c, uint32_t hi, uint32_t n)
{
    return U2(OpShiftLeftLogical, U2(OpShiftLeftLogical, hi, K(1)),
              U2(OpISub, K(31), n));
}

/* a << n and a >> n for n in 0..63 */
static W2 w2_shl(SpvCtx *c, W2 a, uint32_t n)
{
    uint32_t m = U2(OpBitwiseAnd, n, K(31));
    uint32_t big = B2(OpUGreaterThanEqual, n, K(32));
    uint32_t lo = U2(OpShiftLeftLogical, a.lo, m);
    uint32_t hi = U2(OpBitwiseOr, U2(OpShiftLeftLogical, a.hi, m),
                     spill_up(c, a.lo, m));

    return w2(sel(c, big, K(0), lo), sel(c, big, lo, hi));
}

static W2 w2_shr(SpvCtx *c, W2 a, uint32_t n)
{
    uint32_t m = U2(OpBitwiseAnd, n, K(31));
    uint32_t big = B2(OpUGreaterThanEqual, n, K(32));
    uint32_t hi = U2(OpShiftRightLogical, a.hi, m);
    uint32_t lo = U2(OpBitwiseOr, U2(OpShiftRightLogical, a.lo, m),
                     spill_down(c, a.hi, m));

    return w2(sel(c, big, hi, lo), sel(c, big, K(0), hi));
}

static W2 w2_ashr(SpvCtx *c, W2 a, uint32_t n)
{
    uint32_t sign = U2(OpShiftRightArithmetic, a.hi, K(31));
    W2 r = w2_shr(c, w2(U2(OpBitwiseXor, a.lo, sign),
                        U2(OpBitwiseXor, a.hi, sign)), n);

    return w2(U2(OpBitwiseXor, r.lo, sign), U2(OpBitwiseXor, r.hi, sign));
}

/* a >> n, any n below 2^31; bits shifted out are kept in bit 0 */
static W2 w2_shr_jam(SpvCtx *c, W2 a, uint32_t n)
{
    uint32_t m = ext2(c, GlslUMin, c->t_u32, n, K(63));
    W2 r = w2_shr(c, a, m);
    W2 back = w2_shl(c, r, m);
    uint32_t lost = b_not(c, w2_eq(c, back, a));
    uint32_t all = B2(OpUGreaterThan, n, K(63));

    lost = b_or(c, lost, b_and(c, all, w2_nz(c, a)));
    r = w2_sel(c, all, w2(K(0), K(0)), r);
    return w2(U2(OpBitwiseOr, r.lo, from_bool(c, lost)), r.hi);
}

/* Leading zeros, 32 for 0. */
static uint32_t clz32_of(SpvCtx *c, uint32_t v)
{
    uint32_t msb = ext1(c, GlslFindUMsb, c->t_u32, v);

    return sel(c, nz(c, v), U2(OpISub, K(31), msb), K(32));
}

static uint32_t w2_clz(SpvCtx *c, W2 a)
{
    return sel(c, nz(c, a.hi), clz32_of(c, a.hi),
               U2(OpIAdd, K(32), clz32_of(c, a.lo)));
}

/* v_div_fixup_f{16,32}, as div_fixup(): `sign` is the sign bit, `inf` +inf. */
static uint32_t spv_div_fixup(SpvCtx *c, uint32_t q, uint32_t den,
                              uint32_t num, uint32_t sign_bit, uint32_t inf,
                              uint32_t qnan)
{
    uint32_t mag = K(sign_bit - 1u), top = K(inf);
    uint32_t d = U2(OpBitwiseAnd, den, mag), n = U2(OpBitwiseAnd, num, mag);
    uint32_t sign = U2(OpBitwiseAnd, U2(OpBitwiseXor, den, num), K(sign_bit));
    uint32_t d_zero = B2(OpIEqual, d, K(0)), n_zero = B2(OpIEqual, n, K(0));
    uint32_t d_inf = B2(OpIEqual, d, top), n_inf = B2(OpIEqual, n, top);
    uint32_t r = U2(OpBitwiseOr, U2(OpBitwiseAnd, q, mag), sign);

    r = sel(c, b_or(c, d_inf, n_zero), sign, r);
    r = sel(c, b_or(c, d_zero, n_inf), U2(OpBitwiseOr, sign, top), r);
    r = sel(c, b_or(c, b_and(c, d_zero, n_zero), b_and(c, d_inf, n_inf)),
            K(qnan), r);
    r = sel(c, B2(OpUGreaterThan, d, top), den, r);
    return sel(c, B2(OpUGreaterThan, n, top), num, r);
}

/* frexp() of an f32; zero, infinity and NaN keep their bits, exponent 0. */
static void spv_frexp32(SpvCtx *c, uint32_t a, uint32_t *mant, uint32_t *exp)
{
    uint32_t e = U2(OpBitwiseAnd, U2(OpShiftRightLogical, a, K(23)), K(0xff));
    uint32_t m = U2(OpBitwiseAnd, a, K(0x7fffff));
    uint32_t sub = B2(OpIEqual, e, K(0));
    uint32_t shift = U2(OpISub, clz32_of(c, m), K(8));
    uint32_t keep, r;

    /* a denormal is normalized first */
    shift = sel(c, b_and(c, sub, nz(c, m)), shift, K(0));
    m = U2(OpBitwiseAnd,
           U2(OpShiftLeftLogical, m, U2(OpBitwiseAnd, shift, K(31))),
           K(0x7fffff));
    e = sel(c, sub, U2(OpISub, K(1), shift), e);
    keep = b_or(c, B2(OpIEqual, U2(OpBitwiseAnd, a, K(0x7fffffff)), K(0)),
                B2(OpIEqual, U2(OpBitwiseAnd, a, K(0x7f800000u)),
                   K(0x7f800000u)));
    r = U2(OpBitwiseOr,
           U2(OpBitwiseOr, U2(OpBitwiseAnd, a, K(0x80000000u)),
              K(0x3f000000u)), m);
    *mant = sel(c, keep, a, r);
    *exp = sel(c, keep, K(0), U2(OpISub, e, K(126)));
}

/* One bit for every nibble of `a` that is not zero. */
static uint32_t spv_quadmask(SpvCtx *c, uint32_t a)
{
    uint32_t x = U2(OpBitwiseOr, a, U2(OpShiftRightLogical, a, K(2)));
    uint32_t r = K(0), i;

    x = U2(OpBitwiseOr, x, U2(OpShiftRightLogical, x, K(1)));
    for (i = 0; i < 8u; i++) {
        uint32_t bit = U2(OpBitwiseAnd,
                          U2(OpShiftRightLogical, x, K(4u * i)), K(1));

        r = U2(OpBitwiseOr, r, U2(OpShiftLeftLogical, bit, K(i)));
    }
    return r;
}

/* Every bit of a 16-bit value twice. */
static uint32_t spv_replicate(SpvCtx *c, uint32_t x)
{
    static const uint32_t mask[4] = {
        0x00ff00ffu, 0x0f0f0f0fu, 0x33333333u, 0x55555555u,
    };
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        x = U2(OpBitwiseAnd,
               U2(OpBitwiseOr, x,
                  U2(OpShiftLeftLogical, x, K(8u >> i))), K(mask[i]));
    }
    return U2(OpBitwiseOr, x, U2(OpShiftLeftLogical, x, K(1)));
}

/* v_cube{id,sc,tc,ma}_f32, as cube_op() */
static uint32_t spv_cube(SpvCtx *c, uint32_t alu, uint32_t x, uint32_t y,
                         uint32_t z)
{
    uint32_t fx = as_f(c, x), fy = as_f(c, y), fz = as_f(c, z);
    uint32_t ax = ext1(c, GlslFAbs, c->t_f32, fx);
    uint32_t ay = ext1(c, GlslFAbs, c->t_f32, fy);
    uint32_t az = ext1(c, GlslFAbs, c->t_f32, fz);
    uint32_t zmaj = b_and(c, B2(OpFOrdGreaterThanEqual, az, ax),
                          B2(OpFOrdGreaterThanEqual, az, ay));
    uint32_t ymaj = B2(OpFOrdGreaterThanEqual, ay, ax);
    uint32_t zero = const_f32(c, 0);
    uint32_t face = sel(c, B2(OpFOrdLessThan, fx, zero), K(1), K(0));
    uint32_t nx = U2(OpBitwiseXor, x, K(0x80000000u));
    uint32_t nyv = U2(OpBitwiseXor, y, K(0x80000000u));
    uint32_t nzv = U2(OpBitwiseXor, z, K(0x80000000u));
    uint32_t v;

    face = sel(c, ymaj, sel(c, B2(OpFOrdLessThan, fy, zero), K(3), K(2)),
               face);
    face = sel(c, zmaj, sel(c, B2(OpFOrdLessThan, fz, zero), K(5), K(4)),
               face);
    switch (alu) {
    case RDNA_A_CUBEID:
        return as_u(c, op1(c, OpConvertUToF, c->t_f32, face));
    case RDNA_A_CUBEMA:
        v = sel(c, B2(OpUGreaterThanEqual, face, K(2)), y, x);
        v = sel(c, B2(OpUGreaterThanEqual, face, K(4)), z, v);
        return as_u(c, F2(OpFMul, const_f32(c, 0x40000000u), as_f(c, v)));
    case RDNA_A_CUBESC:
        v = sel(c, B2(OpIEqual, face, K(0)), nzv, x);
        v = sel(c, B2(OpIEqual, face, K(1)), z, v);
        return sel(c, B2(OpIEqual, face, K(5)), nx, v);
    default:                        /* CUBETC */
        v = sel(c, B2(OpIEqual, face, K(2)), z, nyv);
        return sel(c, B2(OpIEqual, face, K(3)), nzv, v);
    }
}

/* v_perm_b32: each result byte is picked by a selector byte, as perm_byte() */
static uint32_t spv_perm(SpvCtx *c, uint32_t a, uint32_t b, uint32_t d)
{
    uint32_t r = K(0), i;

    for (i = 0; i < 4u; i++) {
        uint32_t s = U2(OpBitwiseAnd, U2(OpShiftRightLogical, d, K(8u * i)),
                        K(0xff));
        uint32_t src = sel(c, B2(OpULessThan, s, K(4)), b, a);
        uint32_t byte = U2(OpBitwiseAnd,
            U2(OpShiftRightLogical, src,
               U2(OpIMul, U2(OpBitwiseAnd, s, K(3)), K(8))), K(0xff));
        uint32_t word = sel(c, B2(OpULessThan, s, K(10)), b, a);
        uint32_t at = sel(c, nz(c, U2(OpBitwiseAnd, s, K(1))), K(31), K(15));
        uint32_t sign = U2(OpBitwiseAnd, U2(OpShiftRightLogical, word, at),
                           K(1));

        byte = sel(c, B2(OpUGreaterThanEqual, s, K(8)),
                   sel(c, nz(c, sign), K(0xff), K(0)), byte);
        byte = sel(c, B2(OpIEqual, s, K(12)), K(0), byte);
        byte = sel(c, B2(OpUGreaterThan, s, K(12)), K(0xff), byte);
        r = U2(OpBitwiseOr, r, U2(OpShiftLeftLogical, byte, K(8u * i)));
    }
    return r;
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
    case RDNA_A_MOV: return a;
    case RDNA_A_WQM:
        /* Collapse each quad to bit zero of its nibble, then expand.
         * No nibble crosses the boundary between the two SGPRs. */
        r = U2(OpBitwiseOr, a, U2(OpShiftRightLogical, a, K(1)));
        r = U2(OpBitwiseOr, r, U2(OpShiftRightLogical, r, K(2)));
        return U2(OpIMul, U2(OpBitwiseAnd, r, K(0x11111111u)), K(15));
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
    case RDNA_A_FFBH_I:
        a = U2(OpBitwiseXor, a, U2(OpShiftRightArithmetic, a, K(31)));
        t = U2(OpISub, K(31), ext1(c, GlslFindUMsb, c->t_u32, a));
        return sel(c, nz(c, a), t, K(0xffffffffu));
    case RDNA_A_QUADMASK: return spv_quadmask(c, a);
    case RDNA_A_DIV_SCALE:              /* never rescales: VCC stays clear */
        *flag = K(0);
        return a;
    case RDNA_A_PERM: return spv_perm(c, a, b, d);
    case RDNA_A_PACK_U8_F32: {
        uint32_t sh = U2(OpIMul, U2(OpBitwiseAnd, b, K(3)), K(8));
        uint32_t byte = ext2(c, GlslUMin, c->t_u32,
                             sat_to_int(c, as_f(c, a), false), K(255));
        uint32_t hole = op1(c, OpNot, c->t_u32,
                            U2(OpShiftLeftLogical, K(0xff), sh));

        return U2(OpBitwiseOr, U2(OpBitwiseAnd, d, hole),
                  U2(OpShiftLeftLogical, byte, sh));
    }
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
    case RDNA_A_DIV_FMAS: {
        uint32_t id = new_id(c), fa = as_f(c, a), fb = as_f(c, b);
        uint32_t fd = as_f(c, d);
        EMIT(&c->body, OpExtInst, c->t_f32, id, c->glsl, GlslFma, fa, fb, fd);
        return as_u(c, id);
    }
    case RDNA_A_DIV_FIXUP:
        return spv_div_fixup(c, a, b, d, 0x80000000u, 0x7f800000u,
                             0x7fc00000u);
    case RDNA_A_CUBEID:
    case RDNA_A_CUBESC:
    case RDNA_A_CUBETC:
    case RDNA_A_CUBEMA:
        return spv_cube(c, alu, a, b, d);
    case RDNA_A_FREXP_MANT:
    case RDNA_A_FREXP_EXP: {
        uint32_t mant, exp;

        spv_frexp32(c, a, &mant, &exp);
        return alu == RDNA_A_FREXP_MANT ? mant : exp;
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
    case RDNA_A_PKRTZ_F16: {
        /* V_CVT_PKRTZ_F16_F32 ignores the wave rounding mode. */
        uint32_t lo = f2h_mode(c, a, true);
        uint32_t hi = f2h_mode(c, b, true);

        return U2(OpBitwiseOr, lo, U2(OpShiftLeftLogical, hi, K(16)));
    }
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

/*
 * The 64-bit scalar operations that are not two independent words, as
 * rdna_eval_alu() computes them.
 */
static bool lower_salu64(SpvCtx *c, const RdnaInsn *in, const uint32_t src[3],
                         const uint32_t hi[3])
{
    W2 a = w2(src[0], hi[0]), r = w2(K(0), K(0));
    int from[2] = { ORIGIN_NONE, ORIGIN_NONE };
    uint32_t i;

    switch (in->alu) {
    case RDNA_A_BREV:
        r = w2(op1(c, OpBitReverse, c->t_u32, a.hi),
               op1(c, OpBitReverse, c->t_u32, a.lo));
        break;
    case RDNA_A_BCNT0:
    case RDNA_A_BCNT1:
        r.lo = U2(OpIAdd, op1(c, OpBitCount, c->t_u32, a.lo),
                  op1(c, OpBitCount, c->t_u32, a.hi));
        if (in->alu == RDNA_A_BCNT0) {
            r.lo = U2(OpISub, K(64), r.lo);
        }
        break;
    case RDNA_A_FF0:
    case RDNA_A_FF1:
        if (in->alu == RDNA_A_FF0) {
            a = w2_not(c, a);
        }
        r.lo = sel(c, nz(c, a.hi),
                   U2(OpIAdd, K(32), ext1(c, GlslFindILsb, c->t_u32, a.hi)),
                   K(0xffffffffu));
        r.lo = sel(c, nz(c, a.lo), ext1(c, GlslFindILsb, c->t_u32, a.lo),
                   r.lo);
        break;
    case RDNA_A_FFBH_I: {
        uint32_t sign = U2(OpShiftRightArithmetic, a.hi, K(31));

        a = w2(U2(OpBitwiseXor, a.lo, sign), U2(OpBitwiseXor, a.hi, sign));
    }
        /* fall through */
    case RDNA_A_FFBH_U:
        r.lo = sel(c, w2_nz(c, a), w2_clz(c, a), K(0xffffffffu));
        break;
    case RDNA_A_CMOV: {
        uint32_t take = nz(c, load(c, c->t_u32, c->v_scc));

        r = w2_sel(c, take, a, w2(rd(c, in->dst, 0), rd_hi(c, in->dst)));
        break;
    }
    case RDNA_A_BITSET0:
    case RDNA_A_BITSET1: {
        W2 bit = w2_shl(c, w2(K(1), K(0)),
                        U2(OpBitwiseAnd, src[0], K(63)));
        W2 old = w2(rd(c, in->dst, 0), rd_hi(c, in->dst));

        r = in->alu == RDNA_A_BITSET1 ? w2_or(c, old, bit)
                                      : w2_and(c, old, w2_not(c, bit));
        break;
    }
    case RDNA_A_ASHR:
        r = w2_ashr(c, a, U2(OpBitwiseAnd, src[1], K(63)));
        break;
    case RDNA_A_BFM: {
        W2 one = w2(K(1), K(0));
        W2 ones = w2_sub(c, w2_shl(c, one,
                                   U2(OpBitwiseAnd, src[0], K(63))), one);

        r = w2_shl(c, ones, U2(OpBitwiseAnd, src[1], K(63)));
        break;
    }
    case RDNA_A_QUADMASK:
        r.lo = U2(OpBitwiseOr, spv_quadmask(c, a.lo),
                  U2(OpShiftLeftLogical, spv_quadmask(c, a.hi), K(8)));
        break;
    case RDNA_A_BITREPLICATE:
        r = w2(spv_replicate(c, U2(OpBitwiseAnd, a.lo, K(0xffff))),
               spv_replicate(c, U2(OpShiftRightLogical, a.lo, K(16))));
        break;
    default:
        return false;
    }
    if (in->alu == RDNA_A_BFM && in->dst_wide && is_sgpr_code(in->dst) &&
        is_sgpr_code(in->dst + 1u)) {
        /* Shaders build the LOD range of an inline sampler with this. */
        int size = operand_node(c, in->src[0], in->lit);
        int at = operand_node(c, in->src[1], in->lit);

        if (size >= 0 && at >= 0 &&
            c->mod->nodes[size].kind == RDNA_NODE_CONST &&
            c->mod->nodes[at].kind == RDNA_NODE_CONST) {
            uint64_t v = ((1ULL << (c->mod->nodes[size].value & 63u)) - 1u)
                         << (c->mod->nodes[at].value & 63u);

            from[0] = node_add_opt(c, RDNA_NODE_CONST, 0, 0, (uint32_t)v,
                                   false);
            from[1] = node_add_opt(c, RDNA_NODE_CONST, 0, 0,
                                   (uint32_t)(v >> 32), false);
        }
    }
    for (i = 0; i < 2u; i++) {
        if (!i || in->dst_wide) {
            wr_s(c, in->dst + i, i ? r.hi : r.lo);
            if (from[i] >= 0) {
                c->origin[in->dst + i] = (int16_t)from[i];
            }
        }
    }
    if (in->writes_scc) {
        uint32_t any = in->dst_wide ? U2(OpBitwiseOr, r.lo, r.hi) : r.lo;

        store(c, c->v_scc, from_bool(c, nz(c, any)));
        c->last_add_node = ORIGIN_NONE;
    }
    return true;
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

        if (lower_salu64(c, in, src, hi)) {
            return true;
        }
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
    if (in->saveexec && c->wave64) {
        /* Source and destination may alias (e.g. VCC). Snapshot both
         * halves before saving EXEC or updating the active-lane bit. */
        uint32_t old_lo = rd(c, 126, 0), old_hi = rd(c, 127, 0);

        if (!wide || !in->dst_wide || (in->dst & 1u) ||
            !is_sgpr_code(in->dst) || !is_sgpr_code(in->dst + 1u)) {
            return reject(c, "unsupported wave SAVEEXEC destination");
        }
        res = lower_alu(c, in->alu, src[0], old_lo, K(0), K(0), &flag);
        res_hi = lower_alu(c, in->alu, hi[0], old_hi, K(0), K(0), &flag_hi);
        if (!res || !res_hi) {
            return reject(c, "wave SAVEEXEC operation");
        }
        wr_s(c, in->dst, old_lo);
        wr_s(c, in->dst + 1u, old_hi);
        wr_s(c, 126, res);
        wr_s(c, 127, res_hi);
        store(c, c->v_scc, c->own & OWN_SCC ? wave_bit(c, res, res_hi)
              : from_bool(c, nz(c, U2(OpBitwiseOr, res, res_hi))));
        c->last_add_node = ORIGIN_NONE;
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
            if (mask && !c->wave64) {
                v = U2(OpBitwiseAnd, res, K(1));
            } else if (c->own & OWN_SCC) {
                v = wave_bit(c, res, res_hi);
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

    if (c->vertex_lds) {
        unsigned from;
        bool zero;

        if (!rdna_dpp_lane(in, 0, &from, &zero)) {
            reject(c, "DPP");
            return 0;
        }
        return zero || from ? K(0) : v;
    }
    if (c->wave64) {
        /* MOV with an exchange is handled before normal ALU lowering. */
        reject(c, "unsupported wave DPP");
        return 0;
    }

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

/* ------------------------------------------------- 16-bit and typed ALU */

/*
 * The same operations as rdna_eval_x(), in integers and in f32 add, subtract
 * and multiply marked NoContraction, so that both backends give the same bits
 * whatever the device's f16 support, rounding of divisions and libm are.
 * A f16 value is a u32 with the value in its low half; a f32 value here is
 * also carried as its u32 bits.
 */
static uint32_t kf(SpvCtx *c, float v)
{
    uint32_t u;

    memcpy(&u, &v, sizeof(u));
    return const_f32(c, u);
}

/* A float operation the driver may neither fuse nor reassociate. */
static uint32_t exact(SpvCtx *c, uint32_t op, uint32_t a, uint32_t b)
{
    uint32_t id = op2(c, op, c->t_f32, a, b);

    EMIT(&c->dec, OpDecorate, id, DecNoContraction);
    return id;
}

#define FA(a, b) exact(c, OpFAdd, (a), (b))
#define FS(a, b) exact(c, OpFSub, (a), (b))
#define FM(a, b) exact(c, OpFMul, (a), (b))

static uint32_t both(SpvCtx *c, uint32_t a, uint32_t b)
{
    return op2(c, OpLogicalAnd, c->t_bool, a, b);
}

static uint32_t either(SpvCtx *c, uint32_t a, uint32_t b)
{
    return op2(c, OpLogicalOr, c->t_bool, a, b);
}

static uint32_t fsel(SpvCtx *c, uint32_t cond, uint32_t a, uint32_t b)
{
    return op3(c, OpSelect, c->t_f32, cond, a, b);
}

static uint32_t and_k(SpvCtx *c, uint32_t a, uint32_t k)
{
    return U2(OpBitwiseAnd, a, K(k));
}

static uint32_t or_u(SpvCtx *c, uint32_t a, uint32_t b)
{
    return U2(OpBitwiseOr, a, b);
}

static uint32_t shr_k(SpvCtx *c, uint32_t a, uint32_t k)
{
    return U2(OpShiftRightLogical, a, K(k));
}

static uint32_t shl_k(SpvCtx *c, uint32_t a, uint32_t k)
{
    return U2(OpShiftLeftLogical, a, K(k));
}

static uint32_t f16_is_nan(SpvCtx *c, uint32_t h)
{
    return B2(OpUGreaterThan, and_k(c, h, 0x7fffu), K(0x7c00u));
}

static uint32_t f32_is_nan(SpvCtx *c, uint32_t u)
{
    return B2(OpUGreaterThan, and_k(c, u, 0x7fffffffu), K(0x7f800000u));
}

/* f16 to f32 bits, exact; a NaN keeps its payload (used by v_cvt_f32_f16). */
static uint32_t h2f_exact(SpvCtx *c, uint32_t h)
{
    uint32_t sign = shl_k(c, and_k(c, h, 0x8000u), 16);
    uint32_t mag = and_k(c, h, 0x7fffu);
    uint32_t normal = U2(OpIAdd, shl_k(c, mag, 13), K(112u << 23));
    uint32_t special = or_u(c, shl_k(c, and_k(c, mag, 0x3ffu), 13),
                            K(0x7f800000u));
    uint32_t tiny = as_u(c, FM(op1(c, OpConvertUToF, c->t_f32, mag),
                               const_f32(c, 0x33800000u)));     /* 2^-24 */
    uint32_t r = sel(c, B2(OpUGreaterThanEqual, mag, K(0x400u)), normal, tiny);

    r = sel(c, B2(OpUGreaterThanEqual, mag, K(0x7c00u)), special, r);
    return or_u(c, sign, r);
}

/* Hardware f16 -> f32 via UnpackHalf2x16 (exact for all non-NaNs). */
static uint32_t h2f(SpvCtx *c, uint32_t h)
{
    uint32_t vec = ext1(c, GlslUnpackHalf2x16, c->t_vec2, h);

    return as_u(c, extract(c, c->t_f32, vec, 0));
}

/* Exact f16 NaN -> quiet f32 NaN payload (for v_fma_mix). */
static uint32_t h2f_nan(SpvCtx *c, uint32_t h)
{
    uint32_t sign = shl_k(c, and_k(c, h, 0x8000u), 16);
    uint32_t payload = shl_k(c, and_k(c, h, 0x3ffu), 13);

    return or_u(c, sign, or_u(c, K(0x7fc00000u), payload));
}

/* Exact f32 NaN -> f16 NaN payload preservation (for v_cvt_f16_f32 / v_fma_mix). */
static uint32_t f2h_nan(SpvCtx *c, uint32_t x)
{
    uint32_t sign = and_k(c, shr_k(c, x, 16), 0x8000u);
    uint32_t payload = and_k(c, shr_k(c, x, 13), 0x1ffu);

    return or_u(c, sign, or_u(c, K(0x7e00u), payload));
}

/* Bit-exact counterpart of rdna_f32_to_f16 for RTZ (v_cvt_pkrtz_f16_f32). */
static uint32_t f2h_mode(SpvCtx *c, uint32_t x, bool rtz)
{
    uint32_t sign = and_k(c, shr_k(c, x, 16), 0x8000u);
    uint32_t a = and_k(c, x, 0x7fffffffu);
    uint32_t nan = or_u(c, K(0x7e00u), and_k(c, shr_k(c, a, 13), 0x1ffu));
    uint32_t v = U2(OpISub, a, K(112u << 23));
    /* Only shifts 14..24 contribute. Keep both arms of OpSelect defined. */
    uint32_t shift = and_k(c, U2(OpISub, K(126u), shr_k(c, a, 23)), 31u);
    uint32_t m = or_u(c, and_k(c, a, 0x7fffffu), K(0x800000u));
    uint32_t overflow = K(0x7c00u), r;

    if (rtz) {
        overflow = sel(c, B2(OpIEqual, a, K(0x7f800000u)), overflow, K(0x7bffu));
    } else {
        uint32_t half = U2(OpShiftLeftLogical, K(1),
                           and_k(c, U2(OpISub, shift, K(1)), 31u));
        uint32_t odd = and_k(c, U2(OpShiftRightLogical, m, shift), 1u);

        m = U2(OpIAdd, U2(OpIAdd, m, U2(OpISub, half, K(1))), odd);
        v = U2(OpIAdd, U2(OpIAdd, v, K(0xfffu)), and_k(c, shr_k(c, v, 13), 1u));
    }
    r = sel(c, B2(OpUGreaterThanEqual, a, K(0x33000000u)),
            U2(OpShiftRightLogical, m, shift), K(0));
    r = sel(c, B2(OpUGreaterThanEqual, a, K(0x38800000u)), shr_k(c, v, 13), r);
    r = sel(c, B2(OpUGreaterThanEqual, a, K(0x47800000u)), overflow, r);
    r = sel(c, B2(OpUGreaterThan, a, K(0x7f800000u)), nan, r);
    return or_u(c, sign, r);
}

/* Hardware f32 -> f16 (RTE) via PackHalf2x16 (exact for all non-NaNs). */
static uint32_t f2h(SpvCtx *c, uint32_t x)
{
    uint32_t vec = op2(c, OpCompositeConstruct, c->t_vec2, as_f(c, x),
                       kf(c, 0.0f));

    return and_k(c, ext1(c, GlslPackHalf2x16, c->t_u32, vec), 0xffffu);
}

/* Output modifiers on f32 bits; a NaN clamps to 0. */
static uint32_t spv_omod(SpvCtx *c, uint32_t u, uint32_t omod, bool clamp)
{
    uint32_t f;

    if (!omod && !clamp) {
        return u;
    }
    f = as_f(c, u);
    if (omod) {
        f = FM(f, kf(c, omod == 1u ? 2.0f : omod == 2u ? 4.0f : 0.5f));
    }
    if (clamp) {
        f = fsel(c, B2(OpFOrdGreaterThan, f, kf(c, 0.0f)),
                 ext2(c, GlslNMin, c->t_f32, f, kf(c, 1.0f)), kf(c, 0.0f));
    }
    return as_u(c, f);
}

/* f32 result to f16 with the output modifiers; an invented NaN is positive. */
static uint32_t f16_done(SpvCtx *c, uint32_t u, uint32_t omod, bool clamp)
{
    u = spv_omod(c, u, omod, clamp);
    return sel(c, f32_is_nan(c, u), K(0x7e00u), f2h(c, u));
}

/* A NaN input wins over `r`: the first one, quietened, or 0 when clamping. */
static uint32_t f16_nan_in(SpvCtx *c, const uint32_t *s, unsigned n,
                           uint32_t r, bool clamp)
{
    unsigned i;

    for (i = n; i-- > 0;) {
        uint32_t q = clamp ? K(0) : or_u(c, s[i], K(0x200u));
        r = sel(c, f16_is_nan(c, s[i]), q, r);
    }
    return r;
}

/* s0 * s1 + s2 in f32 rounded to odd, so that f2h() rounds only once. */
static uint32_t f16_fma_sum(SpvCtx *c, const uint32_t s[3])
{
    uint32_t p = FM(as_f(c, h2f(c, s[0])), as_f(c, h2f(c, s[1])));
    uint32_t z = as_f(c, h2f(c, s[2]));
    uint32_t sum = FA(p, z);
    uint32_t back = FS(sum, p);
    uint32_t err = FA(FS(p, FS(sum, back)), FS(z, back));
    uint32_t bits = as_u(c, sum);
    uint32_t grow = op2(c, OpIEqual, c->t_bool,
                        from_bool(c, B2(OpFOrdGreaterThan, err, kf(c, 0.0f))),
                        from_bool(c, B2(OpFOrdGreaterThan, sum, kf(c, 0.0f))));
    uint32_t next = sel(c, grow, U2(OpIAdd, bits, K(1)),
                        U2(OpISub, bits, K(1)));
    uint32_t fix = both(c, B2(OpFOrdNotEqual, err, kf(c, 0.0f)),
                        B2(OpIEqual, and_k(c, bits, 1u), K(0)));

    return sel(c, fix, next, bits);
}

/* -0 below +0 */
static uint32_t f16_key(SpvCtx *c, uint32_t h)
{
    uint32_t mag = and_k(c, h, 0x7fffu);

    return sel(c, nz(c, and_k(c, h, 0x8000u)), op1(c, OpNot, c->t_u32, mag),
               mag);
}

static uint32_t f16_minmax(SpvCtx *c, uint32_t a, uint32_t b, bool max)
{
    uint32_t nan_a = f16_is_nan(c, a), nan_b = f16_is_nan(c, b);
    uint32_t pick = B2(max ? OpSGreaterThan : OpSLessThan,
                       f16_key(c, a), f16_key(c, b));
    uint32_t r = sel(c, nan_b, a, sel(c, pick, a, b));
    uint32_t bad = sel(c, nan_b, or_u(c, b, K(0x200u)), b);

    return sel(c, nan_a, bad, r);
}

static uint32_t f16_med3(SpvCtx *c, const uint32_t s[3])
{
    uint32_t nan = either(c, either(c, f16_is_nan(c, s[0]),
                                    f16_is_nan(c, s[1])),
                          f16_is_nan(c, s[2]));
    uint32_t low = f16_minmax(c, f16_minmax(c, s[0], s[1], false), s[2], false);
    uint32_t top = f16_minmax(c, f16_minmax(c, s[0], s[1], true), s[2], true);
    uint32_t r;

    r = sel(c, B2(OpIEqual, top, s[1]), f16_minmax(c, s[0], s[2], true),
            f16_minmax(c, s[0], s[1], true));
    r = sel(c, B2(OpIEqual, top, s[0]), f16_minmax(c, s[1], s[2], true), r);
    return sel(c, nan, low, r);
}

/* 1/m for m in [1, 2), from f32 bits. */
static uint32_t spv_recip(SpvCtx *c, uint32_t m)
{
    uint32_t r = FS(kf(c, 1.45710678f), FM(kf(c, 0.5f), m));
    int i;

    for (i = 0; i < 3; i++) {
        r = FM(r, FS(kf(c, 2.0f), FM(m, r)));
    }
    return r;
}

static uint32_t spv_rsqrt(SpvCtx *c, uint32_t m)
{
    uint32_t y = FS(kf(c, 1.25f), FM(kf(c, 0.1875f), m));
    int i;

    for (i = 0; i < 5; i++) {
        y = FM(y, FS(kf(c, 1.5f), FM(FM(kf(c, 0.5f), m), FM(y, y))));
    }
    return y;
}

/* 2^e as a float, e a signed integer in the normal range. */
static uint32_t spv_pow2(SpvCtx *c, uint32_t e)
{
    return as_f(c, shl_k(c, U2(OpIAdd, e, K(127)), 23));
}

static uint32_t horner(SpvCtx *c, uint32_t x, const float *k, unsigned n)
{
    uint32_t p = kf(c, k[0]);
    unsigned i;

    for (i = 1; i < n; i++) {
        p = FA(FM(p, x), kf(c, k[i]));
    }
    return p;
}

static uint32_t spv_sin_turns(SpvCtx *c, uint32_t x)
{
    static const float k[] = {
        -2.50521084e-8f, 2.75573192e-6f, -1.98412698e-4f, 8.33333333e-3f,
        -1.66666667e-1f,
    };
    uint32_t r = FS(x, ext1(c, GlslRoundEven, c->t_f32, x)), t, t2;
    uint32_t hi = B2(OpFOrdGreaterThan, r, kf(c, 0.25f));
    uint32_t lo = B2(OpFOrdLessThan, r, kf(c, -0.25f));

    r = fsel(c, hi, FS(kf(c, 0.5f), r), fsel(c, lo, FS(kf(c, -0.5f), r), r));
    t = FM(r, kf(c, 6.28318530718f));
    t2 = FM(t, t);
    return FA(t, FM(FM(t, t2), horner(c, t2, k, ARRAY_SIZE(k))));
}

static uint32_t spv_exp2(SpvCtx *c, uint32_t x)
{
    static const float k[] = {
        1.98412698e-4f, 1.38888889e-3f, 8.33333333e-3f, 4.16666667e-2f,
        1.66666667e-1f, 0.5f, 1.0f, 1.0f,
    };
    uint32_t n = ext1(c, GlslRoundEven, c->t_f32, x);
    uint32_t f = FM(FS(x, n), kf(c, 0.693147181f));
    uint32_t e = op1(c, OpConvertFToS, c->t_u32, n);

    return FM(horner(c, f, k, ARRAY_SIZE(k)), spv_pow2(c, e));
}

/* log2 of a positive, finite, normal f32 given as bits. */
static uint32_t spv_log2(SpvCtx *c, uint32_t u)
{
    static const float k[] = {
        0.111111111f, 0.142857143f, 0.2f, 0.333333333f, 1.0f,
    };
    uint32_t e = U2(OpISub, shr_k(c, u, 23), K(127));
    uint32_t m = as_f(c, or_u(c, and_k(c, u, 0x7fffffu), K(0x3f800000u)));
    uint32_t big = B2(OpFOrdGreaterThan, m, kf(c, 1.41421354f));
    uint32_t d, r, s, p;
    int i;

    m = fsel(c, big, FM(m, kf(c, 0.5f)), m);
    e = U2(OpIAdd, e, from_bool(c, big));
    d = FA(m, kf(c, 1.0f));
    r = kf(c, 0.48f);
    for (i = 0; i < 4; i++) {
        r = FM(r, FS(kf(c, 2.0f), FM(d, r)));
    }
    s = FM(FS(m, kf(c, 1.0f)), r);
    p = horner(c, FM(s, s), k, ARRAY_SIZE(k));
    return FA(op1(c, OpConvertSToF, c->t_f32, e),
              FM(FM(s, p), kf(c, 2.88539013f)));
}

/* A unary f16 function, on the f32 bits of a value that is not a NaN. */
static uint32_t spv_f16_unary(SpvCtx *c, uint32_t xop, uint32_t u)
{
    uint32_t sign = and_k(c, u, 0x80000000u);
    uint32_t a = and_k(c, u, 0x7fffffffu);
    uint32_t x = as_f(c, u);
    uint32_t zero = B2(OpIEqual, a, K(0));
    uint32_t inf = B2(OpIEqual, a, K(0x7f800000u));
    uint32_t neg = B2(OpFOrdLessThan, x, kf(c, 0.0f));
    uint32_t nan = K(0x7fc00000u), r, m, e, odd, half;

    switch (xop) {
    case RDNA_X_RCP_F16:
        m = as_f(c, or_u(c, and_k(c, a, 0x7fffffu), K(0x3f800000u)));
        e = U2(OpISub, K(127), shr_k(c, a, 23));
        r = as_u(c, FM(spv_recip(c, m), spv_pow2(c, e)));
        r = sel(c, inf, K(0), sel(c, zero, K(0x7f800000u), r));
        return or_u(c, sign, r);
    case RDNA_X_SQRT_F16:
    case RDNA_X_RSQ_F16:
        e = U2(OpISub, shr_k(c, a, 23), K(127));
        odd = and_k(c, e, 1u);
        e = U2(OpISub, e, odd);
        half = U2(OpShiftRightArithmetic, e, K(1));
        m = as_f(c, or_u(c, and_k(c, a, 0x7fffffu),
                         shl_k(c, U2(OpIAdd, odd, K(127)), 23)));
        if (xop == RDNA_X_SQRT_F16) {
            r = as_u(c, FM(FM(m, spv_rsqrt(c, m)), spv_pow2(c, half)));
            r = sel(c, inf, u, r);
            r = sel(c, neg, nan, r);
            return sel(c, zero, u, r);
        }
        r = as_u(c, FM(spv_rsqrt(c, m),
                       spv_pow2(c, U2(OpISub, K(0), half))));
        r = sel(c, inf, K(0), r);
        r = sel(c, neg, nan, r);
        return sel(c, zero, or_u(c, sign, K(0x7f800000u)), r);
    case RDNA_X_LOG_F16:
        r = sel(c, inf, u, as_u(c, spv_log2(c, u)));
        r = sel(c, neg, nan, r);
        return sel(c, zero, K(0xff800000u), r);
    case RDNA_X_EXP_F16:
        r = as_u(c, spv_exp2(c, x));
        r = sel(c, B2(OpFOrdLessThanEqual, x, kf(c, -26.0f)), K(0), r);
        return sel(c, B2(OpFOrdGreaterThanEqual, x, kf(c, 16.0f)),
                   K(0x7f800000u), r);
    case RDNA_X_SIN_F16:
        r = sel(c, zero, u, as_u(c, spv_sin_turns(c, x)));
        return sel(c, inf, nan, r);
    case RDNA_X_COS_F16:
        r = as_u(c, spv_sin_turns(c, FA(x, kf(c, 0.25f))));
        return sel(c, inf, nan, r);
    case RDNA_X_FLOOR_F16:
    case RDNA_X_CEIL_F16:
    case RDNA_X_TRUNC_F16:
    case RDNA_X_RNDNE_F16: {
        uint32_t inst = xop == RDNA_X_FLOOR_F16 ? GlslFloor
                      : xop == RDNA_X_CEIL_F16 ? GlslCeil
                      : xop == RDNA_X_TRUNC_F16 ? GlslTrunc : GlslRoundEven;
        r = as_u(c, ext1(c, inst, c->t_f32, x));
        return or_u(c, sign, and_k(c, r, 0x7fffffffu));
    }
    default: {                                  /* RDNA_X_FRACT_F16 */
        uint32_t d = FS(x, ext1(c, GlslFloor, c->t_f32, x));
        uint32_t top = B2(OpUGreaterThanEqual, f2h(c, as_u(c, d)), K(0x3c00u));

        r = sel(c, top, K(0x3f7fe000u), as_u(c, d));
        return sel(c, inf, nan, r);
    }
    }
}

static uint32_t sext16(SpvCtx *c, uint32_t v)
{
    uint32_t id = new_id(c);

    EMIT(&c->body, OpBitFieldSExtract, c->t_u32, id, v, K(0), K(16));
    return id;
}

/* Saturate a signed 32-bit result to i16 when clamping, then keep 16 bits. */
static uint32_t i16_done(SpvCtx *c, uint32_t v, bool clamp)
{
    if (clamp) {
        v = ext2(c, GlslSMax, c->t_u32,
                 ext2(c, GlslSMin, c->t_u32, v, K(0x7fffu)),
                 K(0xffff8000u));
    }
    return and_k(c, v, 0xffffu);
}

static uint32_t u16_done(SpvCtx *c, uint32_t v, bool clamp)
{
    return clamp ? ext2(c, GlslUMin, c->t_u32, v, K(0xffffu))
                 : and_k(c, v, 0xffffu);
}

static uint32_t med3_u(SpvCtx *c, const uint32_t s[3], uint32_t lo,
                       uint32_t hi)
{
    uint32_t low = ext2(c, lo, c->t_u32, s[0], s[1]);
    uint32_t high = ext2(c, hi, c->t_u32, s[0], s[1]);

    return ext2(c, hi, c->t_u32, low, ext2(c, lo, c->t_u32, high, s[2]));
}

/* ------------------------------------------------------------ 64-bit floats */

/*
 * The host device is not required to have shaderFloat64, and a GPU's doubles
 * would not give the interpreter's bits everywhere, so f64 operations are
 * done on two 32-bit words: exact intermediate results, rounded once to
 * nearest even, denormals kept, as rdna_eval_x() computes them.
 */
typedef struct W4 {
    uint32_t w[4];                      /* least significant first */
} W4;

/* sig is in [2^52, 2^53) and value = sig * 2^(exp - 1075), unless zero. */
typedef struct F64 {
    W2 bits, sig;
    uint32_t sign, exp;                 /* sign is 0 or 0x80000000 */
    uint32_t nan, inf, zero;            /* bools */
} F64;

/* ---- 128 bits */

static W4 w4_sel(SpvCtx *c, uint32_t cond, W4 a, W4 b)
{
    W4 r;

    for (unsigned i = 0; i < 4; i++) {
        r.w[i] = sel(c, cond, a.w[i], b.w[i]);
    }
    return r;
}

/* word `i` + `k` of x, 0 past either end; k is a run-time 0..3 */
static uint32_t w4_word(SpvCtx *c, W4 x, int i, uint32_t k, int dir)
{
    uint32_t r = K(0);

    for (int n = 0; n < 4; n++) {
        int at = i + dir * n;

        if (at >= 0 && at < 4) {
            r = sel(c, B2(OpIEqual, k, K((uint32_t)n)), x.w[at], r);
        }
    }
    return r;
}

/* x << n or x >> n for n in 0..127 */
static W4 w4_shift(SpvCtx *c, W4 x, uint32_t n, bool left)
{
    uint32_t k = U2(OpShiftRightLogical, n, K(5));
    uint32_t m = U2(OpBitwiseAnd, n, K(31));
    W4 words, r;
    int i;

    for (i = 0; i < 4; i++) {
        words.w[i] = w4_word(c, x, i, k, left ? -1 : 1);
    }
    for (i = 0; i < 4; i++) {
        int next = left ? i - 1 : i + 1;
        uint32_t other = next >= 0 && next < 4 ? words.w[next] : K(0);

        r.w[i] = left
            ? U2(OpBitwiseOr, U2(OpShiftLeftLogical, words.w[i], m),
                 spill_up(c, other, m))
            : U2(OpBitwiseOr, U2(OpShiftRightLogical, words.w[i], m),
                 spill_down(c, other, m));
    }
    return r;
}

static uint32_t w4_nz(SpvCtx *c, W4 a)
{
    return nz(c, U2(OpBitwiseOr, U2(OpBitwiseOr, a.w[0], a.w[1]),
                    U2(OpBitwiseOr, a.w[2], a.w[3])));
}

static W4 w4_shr_jam(SpvCtx *c, W4 x, uint32_t n)
{
    uint32_t all = B2(OpUGreaterThan, n, K(127));
    uint32_t m = U2(OpBitwiseAnd, n, K(127));
    W4 r = w4_shift(c, x, m, false);
    W4 back = w4_shift(c, r, m, true);
    uint32_t diff = K(0);

    for (unsigned i = 0; i < 4; i++) {
        diff = U2(OpBitwiseOr, diff, U2(OpBitwiseXor, back.w[i], x.w[i]));
    }
    uint32_t lost = sel(c, all, from_bool(c, w4_nz(c, x)),
                        from_bool(c, nz(c, diff)));

    r = w4_sel(c, all, (W4){ { K(0), K(0), K(0), K(0) } }, r);
    r.w[0] = U2(OpBitwiseOr, r.w[0], lost);
    return r;
}

/* a + b or a - b modulo 2^128 */
static W4 w4_add(SpvCtx *c, W4 a, W4 b, bool subtract)
{
    uint32_t carry = K(subtract ? 1 : 0);
    W4 r;

    for (unsigned i = 0; i < 4; i++) {
        uint32_t y = subtract ? op1(c, OpNot, c->t_u32, b.w[i]) : b.w[i];
        uint32_t s = U2(OpIAdd, a.w[i], y);
        uint32_t t = U2(OpIAdd, s, carry);

        carry = U2(OpBitwiseOr, from_bool(c, B2(OpULessThan, s, a.w[i])),
                   from_bool(c, B2(OpULessThan, t, s)));
        r.w[i] = t;
    }
    return r;
}

static uint32_t w4_lt(SpvCtx *c, W4 a, W4 b)
{
    uint32_t lt = c->c_false, eq = c->c_true;

    for (int i = 3; i >= 0; i--) {
        lt = b_or(c, lt, b_and(c, eq, B2(OpULessThan, a.w[i], b.w[i])));
        eq = b_and(c, eq, B2(OpIEqual, a.w[i], b.w[i]));
    }
    return lt;
}

static uint32_t w4_clz(SpvCtx *c, W4 a)
{
    uint32_t r = U2(OpIAdd, K(96), clz32_of(c, a.w[0]));

    for (unsigned i = 1; i < 4; i++) {
        r = sel(c, nz(c, a.w[i]),
                U2(OpIAdd, K(96 - 32 * i), clz32_of(c, a.w[i])), r);
    }
    return r;
}

/* 53 x 53 bits */
static W4 w4_mul(SpvCtx *c, W2 a, W2 b)
{
    uint32_t x[2] = { a.lo, a.hi }, y[2] = { b.lo, b.hi };
    W4 r = { { K(0), K(0), K(0), K(0) } };

    for (unsigned i = 0; i < 2; i++) {
        for (unsigned j = 0; j < 2; j++) {
            uint32_t pair = op2(c, OpUMulExtended, c->t_pair, x[i], y[j]);
            W4 p = { { K(0), K(0), K(0), K(0) } };

            p.w[i + j] = extract(c, c->t_u32, pair, 0);
            p.w[i + j + 1] = extract(c, c->t_u32, pair, 1);
            r = w4_add(c, r, p, false);
        }
    }
    return r;
}

/* ---- unpack and pack */

static F64 f64_unpack(SpvCtx *c, W2 v)
{
    F64 f;
    uint32_t exp, mant_hi, frac_nz, top, sub, shift;

    f.bits = v;
    f.sign = U2(OpBitwiseAnd, v.hi, K(0x80000000u));
    exp = U2(OpBitwiseAnd, U2(OpShiftRightLogical, v.hi, K(20)), K(0x7ff));
    mant_hi = U2(OpBitwiseAnd, v.hi, K(0xfffff));
    frac_nz = w2_nz(c, w2(v.lo, mant_hi));
    top = B2(OpIEqual, exp, K(0x7ff));
    sub = B2(OpIEqual, exp, K(0));
    f.nan = b_and(c, top, frac_nz);
    f.inf = b_and(c, top, b_not(c, frac_nz));
    f.zero = b_and(c, sub, b_not(c, frac_nz));
    /* a denormal is normalized: its exponent goes below 1 */
    shift = U2(OpISub, w2_clz(c, w2(v.lo, mant_hi)), K(11));
    shift = sel(c, sub, sel(c, frac_nz, shift, K(0)), K(0));
    f.sig = w2_shl(c, w2(v.lo, sel(c, sub, mant_hi,
                                   U2(OpBitwiseOr, mant_hi, K(0x100000)))),
                   shift);
    f.exp = sel(c, sub, U2(OpISub, K(1), shift), exp);
    return f;
}

/*
 * The double nearest to sig * 2^(e - 1085), where sig is 0 or has its top bit
 * at 62 (bit 0 stands for the bits below); e is a signed number.
 */
static W2 f64_round(SpvCtx *c, uint32_t sign, uint32_t e, W2 sig)
{
    uint32_t tiny = B2(OpSLessThan, e, K(1));
    uint32_t huge = B2(OpSGreaterThanEqual, e, K(0x7ff));
    W2 s = w2_sel(c, tiny, w2_shr_jam(c, sig, U2(OpISub, K(1), e)), sig);
    uint32_t base = sel(c, tiny, K(0), U2(OpISub, e, K(1)));
    uint32_t rest = U2(OpBitwiseAnd, s.lo, K(0x3ff));
    W2 r = w2_shr(c, w2_add(c, s, w2(K(0x200), K(0))), K(10));
    uint32_t tie = B2(OpIEqual, rest, K(0x200));

    r.lo = sel(c, tie, U2(OpBitwiseAnd, r.lo, K(~1u)), r.lo);
    r.hi = U2(OpIAdd, r.hi, U2(OpShiftLeftLogical, base, K(20)));
    r = w2_sel(c, huge, w2(K(0), K(0x7ff00000u)), r);
    r = w2_sel(c, w2_nz(c, sig), r, w2(K(0), K(0)));
    return w2(r.lo, U2(OpBitwiseOr, r.hi, sign));
}

/* sig * 2^(e - 1085) for any sig below 2^63 */
static W2 f64_pack(SpvCtx *c, uint32_t sign, uint32_t e, W2 sig)
{
    uint32_t up = U2(OpISub, w2_clz(c, sig), K(1));

    up = sel(c, w2_nz(c, sig), up, K(0));
    return f64_round(c, sign, U2(OpISub, e, up), w2_shl(c, sig, up));
}

static const uint64_t F64_QNAN = 0x7ff8000000000000ULL;

/* a * b + c with one rounding; the NaN inputs are the caller's business */
static W2 f64_fma(SpvCtx *c, const F64 *a, const F64 *b, const F64 *d)
{
    uint32_t psign = U2(OpBitwiseXor, a->sign, b->sign);
    uint32_t pzero = b_or(c, a->zero, b->zero);
    uint32_t pinf = b_or(c, a->inf, b->inf);
    uint32_t same = B2(OpIEqual, psign, d->sign);
    W4 p = w4_mul(c, a->sig, b->sig);
    /* the product's top bit is 105 or 104: move it to 125 */
    uint32_t high = nz(c, U2(OpBitwiseAnd, p.w[3], K(1u << 9)));
    uint32_t pk = sel(c, high, K(20), K(21));
    uint32_t pe = U2(OpISub, U2(OpISub, U2(OpIAdd, a->exp, b->exp), K(1002)),
                     pk);
    W2 addend = w2_shl(c, d->sig, K(9));    /* MSB 61, of the top two words */
    W4 q = { { K(0), K(0), addend.lo, addend.hi } };
    W4 pa, qa, sum, big, small;
    uint32_t gap, pfirst, e, q_bigger, swapped, rsign, lead, rs;
    W2 sig, r;

    p = w4_shift(c, p, pk, true);
    p = w4_sel(c, pzero, (W4){ { K(0), K(0), K(0), K(0) } }, p);
    pe = sel(c, pzero, d->exp, pe);         /* nothing to align against */
    gap = U2(OpISub, pe, sel(c, d->zero, pe, d->exp));
    pfirst = B2(OpSGreaterThanEqual, gap, K(0));
    pa = w4_sel(c, pfirst, p, w4_shr_jam(c, p, U2(OpISub, K(0), gap)));
    qa = w4_sel(c, pfirst, w4_shr_jam(c, q, gap), q);
    e = sel(c, pfirst, pe, d->exp);

    q_bigger = w4_lt(c, pa, qa);
    swapped = b_and(c, b_not(c, same), q_bigger);
    big = w4_sel(c, swapped, qa, pa);
    small = w4_sel(c, swapped, pa, qa);
    sum = w4_sel(c, same, w4_add(c, pa, qa, false),
                 w4_add(c, big, small, true));
    rsign = sel(c, swapped, d->sign, psign);
    /* bring the top bit to 126; value = sum * 2^(e - 1023 - 125) */
    lead = U2(OpISub, w4_clz(c, sum), K(1));
    lead = sel(c, w4_nz(c, sum), lead, K(0));
    sum = w4_shift(c, sum, lead, true);
    rs = U2(OpBitwiseOr, sum.w[0], sum.w[1]);
    sig = w2(U2(OpBitwiseOr, sum.w[2], from_bool(c, nz(c, rs))), sum.w[3]);
    /* sig = sum >> 64, so value = sig * 2^(e - lead - 1084) */
    r = f64_round(c, rsign, U2(OpISub, U2(OpIAdd, e, K(1)), lead), sig);
    /* exact cancellation is +0; two zeros keep a sign they share */
    r = w2_sel(c, w4_nz(c, sum), r,
               w2(K(0), sel(c, b_and(c, pzero, b_and(c, d->zero, same)),
                            psign, K(0))));

    /* infinities */
    W2 pinf_v = w2(K(0), U2(OpBitwiseOr, psign, K(0x7ff00000u)));
    uint32_t bad = b_or(c, b_and(c, pinf, pzero),
                        b_and(c, pinf, b_and(c, d->inf, b_not(c, same))));

    r = w2_sel(c, d->inf, d->bits, r);
    r = w2_sel(c, pinf, pinf_v, r);
    return w2_sel(c, bad, w2_k(c, F64_QNAN), r);
}

static F64 f64_const(SpvCtx *c, uint64_t v)
{
    return f64_unpack(c, w2_k(c, v));
}

static W2 f64_mul(SpvCtx *c, const F64 *a, const F64 *b)
{
    F64 minus_zero = f64_const(c, 1ULL << 63);

    return f64_fma(c, a, b, &minus_zero);
}

/* OMOD and CLAMP on a result, as f64_finish(); a NaN clamps to 0 */
static W2 f64_output(SpvCtx *c, W2 r, uint32_t omod, bool clamp)
{
    if (!omod && !clamp) {
        return r;
    }
    F64 v = f64_unpack(c, r);

    if (omod) {
        F64 k = f64_const(c, omod == 1 ? 0x4000000000000000ULL
                             : omod == 2 ? 0x4010000000000000ULL
                                         : 0x3fe0000000000000ULL);
        /* a multiplication hands a NaN back quiet */
        r = w2_sel(c, v.nan, w2(r.lo, U2(OpBitwiseOr, r.hi, K(0x80000u))),
                   f64_mul(c, &v, &k));
        v = f64_unpack(c, r);
    }
    if (clamp) {
        uint32_t zero = b_or(c, v.nan, b_or(c, nz(c, v.sign), v.zero));
        uint32_t over = w2_lt(c, w2_k(c, 0x3ff0000000000000ULL), r);

        r = w2_sel(c, over, w2_k(c, 0x3ff0000000000000ULL), r);
        r = w2_sel(c, zero, w2(K(0), K(0)), r);
    }
    return r;
}

/* The quiet form of the first NaN of s[0..n), else the invented NaN. */
static W2 f64_nan_result(SpvCtx *c, const F64 *s, unsigned n, uint32_t *any)
{
    W2 r = w2_k(c, F64_QNAN);

    *any = c->c_false;
    for (unsigned i = n; i-- > 0;) {
        W2 quiet = w2(s[i].bits.lo,
                      U2(OpBitwiseOr, s[i].bits.hi, K(0x80000u)));

        r = w2_sel(c, s[i].nan, quiet, r);
        *any = b_or(c, *any, s[i].nan);
    }
    return r;
}

static W2 f64_div(SpvCtx *c, const F64 *a, const F64 *b)
{
    uint32_t sign = U2(OpBitwiseXor, a->sign, b->sign);
    uint32_t less = w2_lt(c, a->sig, b->sig);
    W2 rem = w2_sel(c, less, w2_add(c, a->sig, a->sig), a->sig);
    W2 q = w2(K(0), K(0));
    uint32_t e = U2(OpIAdd, U2(OpISub, a->exp, b->exp), K(1023));
    W2 inf = w2(K(0), U2(OpBitwiseOr, sign, K(0x7ff00000u)));
    W2 r;

    e = U2(OpISub, e, from_bool(c, less));
    for (int bit = 62; bit >= 8; bit--) {
        uint32_t fits = b_not(c, w2_lt(c, rem, b->sig));

        rem = w2_sel(c, fits, w2_sub(c, rem, b->sig), rem);
        rem = w2_add(c, rem, rem);
        if (bit >= 32) {
            q.hi = U2(OpBitwiseOr, q.hi,
                      sel(c, fits, K(1u << (bit - 32)), K(0)));
        } else {
            q.lo = U2(OpBitwiseOr, q.lo, sel(c, fits, K(1u << bit), K(0)));
        }
    }
    q.lo = U2(OpBitwiseOr, q.lo, from_bool(c, w2_nz(c, rem)));
    r = f64_round(c, sign, e, q);
    r = w2_sel(c, b_or(c, a->zero, b->inf), w2(K(0), sign), r);
    r = w2_sel(c, b_or(c, b->zero, a->inf), inf, r);
    r = w2_sel(c, b_or(c, b_and(c, a->zero, b->zero),
                       b_and(c, a->inf, b->inf)), w2_k(c, F64_QNAN), r);
    return w2_sel(c, b_or(c, a->nan, b->nan), w2_k(c, F64_QNAN), r);
}

static W2 f64_sqrt(SpvCtx *c, const F64 *a)
{
    /* an even exponent: value = m * 2^(2h) */
    uint32_t x = U2(OpISub, a->exp, K(1075));
    uint32_t odd = U2(OpBitwiseAnd, x, K(1));
    W2 m = w2_shl(c, a->sig, odd);
    W2 rem = w2(K(0), K(0)), root = w2(K(0), K(0));
    uint32_t half, e, special;
    W2 r;

    /* restoring square root of m << 56, two bits a step */
    for (int i = 54; i >= 0; i--) {
        uint32_t two = K(0);

        for (int k = 2 * i + 1; k >= 2 * i; k--) {
            int at = k - 56;
            uint32_t bit = K(0);

            if (at >= 0) {
                bit = U2(OpBitwiseAnd,
                         U2(OpShiftRightLogical, at >= 32 ? m.hi : m.lo,
                            K((uint32_t)at & 31u)), K(1));
            }
            two = U2(OpBitwiseOr, U2(OpShiftLeftLogical, two, K(1)), bit);
        }
        rem = w2_add(c, rem, rem);
        rem = w2_add(c, rem, rem);
        rem.lo = U2(OpBitwiseOr, rem.lo, two);
        W2 trial = w2_add(c, root, root);
        trial = w2_add(c, trial, trial);
        trial.lo = U2(OpBitwiseOr, trial.lo, K(1));
        uint32_t fits = b_not(c, w2_lt(c, rem, trial));
        rem = w2_sel(c, fits, w2_sub(c, rem, trial), rem);
        root = w2_add(c, root, root);
        root.lo = U2(OpBitwiseOr, root.lo, from_bool(c, fits));
    }
    root = w2_shl(c, root, K(8));
    root.lo = U2(OpBitwiseOr, root.lo, from_bool(c, w2_nz(c, rem)));
    half = U2(OpShiftRightArithmetic, U2(OpISub, U2(OpISub, x, odd), K(56)),
              K(1));
    e = U2(OpIAdd, half, K(1077));
    r = f64_round(c, K(0), e, root);
    special = b_or(c, a->zero, b_and(c, a->inf, b_not(c, nz(c, a->sign))));
    r = w2_sel(c, nz(c, a->sign), w2_k(c, F64_QNAN), r);
    r = w2_sel(c, special, a->bits, r);
    return w2_sel(c, a->nan, w2_k(c, F64_QNAN), r);
}

typedef enum F64Round { F64_TRUNC, F64_FLOOR, F64_CEIL, F64_EVEN } F64Round;

static W2 f64_to_integral(SpvCtx *c, const F64 *a, F64Round how)
{
    uint32_t e = U2(OpISub, a->exp, K(1023));
    uint32_t whole = B2(OpSGreaterThanEqual, e, K(52));
    uint32_t small = B2(OpSLessThan, e, K(0));
    uint32_t neg = nz(c, a->sign);
    /* |x| >= 1: clear the fraction bits, then step the magnitude */
    uint32_t n = sel(c, small, K(0), sel(c, whole, K(0),
                                         U2(OpISub, K(52), e)));
    W2 unit = w2_shl(c, w2(K(1), K(0)), n);
    W2 mask = w2_sub(c, unit, w2(K(1), K(0)));
    W2 frac = w2_and(c, a->bits, mask);
    W2 t = w2_and(c, a->bits, w2_not(c, mask));
    uint32_t inexact = w2_nz(c, frac), up, r_one;
    W2 r, zero = w2(K(0), a->sign), one;

    if (how == F64_EVEN) {
        W2 halfway = w2_shr(c, unit, K(1));
        uint32_t odd = w2_nz(c, w2_and(c, t, unit));

        up = b_or(c, w2_lt(c, halfway, frac),
                  b_and(c, w2_eq(c, frac, halfway), odd));
        up = b_and(c, up, inexact);
    } else {
        up = how == F64_TRUNC ? c->c_false
             : b_and(c, inexact, how == F64_FLOOR ? neg : b_not(c, neg));
    }
    r = w2_sel(c, up, w2_add(c, t, unit), t);

    /* |x| < 1: a signed zero or one */
    one = w2(K(0), U2(OpBitwiseOr, a->sign, K(0x3ff00000u)));
    if (how == F64_EVEN) {
        W2 mag = w2(a->bits.lo, U2(OpBitwiseAnd, a->bits.hi, K(0x7fffffffu)));

        r_one = w2_lt(c, w2(K(0), K(0x3fe00000u)), mag);
    } else {
        r_one = how == F64_TRUNC ? c->c_false
                : b_and(c, b_not(c, a->zero),
                        how == F64_FLOOR ? neg : b_not(c, neg));
    }
    r = w2_sel(c, small, w2_sel(c, r_one, one, zero), r);
    return w2_sel(c, b_or(c, whole, a->inf), a->bits, r);
}

/* a << or >> to a 32-bit integer: the value of sig * 2^(exp - 1075) */
static W2 f64_to_magnitude(SpvCtx *c, const F64 *a)
{
    uint32_t shift = U2(OpISub, K(1075), a->exp);
    uint32_t below = B2(OpSGreaterThan, shift, K(63));

    shift = ext2(c, GlslSMax, c->t_u32, shift, K(0));
    W2 r = w2_shr(c, a->sig, U2(OpBitwiseAnd, shift, K(63)));

    return w2_sel(c, b_or(c, below, a->zero), w2(K(0), K(0)), r);
}

static W2 f64_from_u32(SpvCtx *c, uint32_t sign, uint32_t v)
{
    return f64_pack(c, sign, K(1085), w2(v, K(0)));
}

static W2 f64_from_f32(SpvCtx *c, uint32_t v)
{
    uint32_t sign = U2(OpBitwiseAnd, v, K(0x80000000u));
    uint32_t exp = U2(OpBitwiseAnd, U2(OpShiftRightLogical, v, K(23)),
                      K(0xff));
    uint32_t mant = U2(OpBitwiseAnd, v, K(0x7fffff));
    uint32_t sub = B2(OpIEqual, exp, K(0));
    uint32_t top = B2(OpIEqual, exp, K(0xff));
    uint32_t sig = sel(c, sub, mant, U2(OpBitwiseOr, mant, K(0x800000)));
    uint32_t e = sel(c, sub, K(1), exp);
    /* value = sig * 2^(e - 150) */
    W2 r = f64_pack(c, sign, U2(OpIAdd, e, K(935)), w2(sig, K(0)));
    W2 special = w2_shl(c, w2(mant, K(0)), K(29));
    uint32_t nan = b_and(c, top, nz(c, mant));

    special.hi = U2(OpBitwiseOr, special.hi,
                    U2(OpBitwiseOr, sign,
                       sel(c, nan, K(0x7ff80000u), K(0x7ff00000u))));
    return w2_sel(c, top, special, r);
}

static uint32_t f64_to_f32(SpvCtx *c, const F64 *a)
{
    /* f32 exponent and significand with its top bit at 30 */
    uint32_t e = U2(OpISub, a->exp, K(896));
    uint32_t s = w2_shr_jam(c, a->sig, K(22)).lo;
    uint32_t tiny = B2(OpSLessThan, e, K(1));
    uint32_t down = ext2(c, GlslSMin, c->t_u32, U2(OpISub, K(1), e), K(31));
    uint32_t shr = U2(OpShiftRightLogical, s, down);
    uint32_t lost = nz(c, U2(OpBitwiseXor, U2(OpShiftLeftLogical, shr, down), s));
    uint32_t base, rest, r, nan;

    s = sel(c, tiny, U2(OpBitwiseOr, shr, from_bool(c, lost)), s);
    base = sel(c, tiny, K(0), U2(OpISub, e, K(1)));
    rest = U2(OpBitwiseAnd, s, K(0x7f));
    r = U2(OpShiftRightLogical, U2(OpIAdd, s, K(0x40)), K(7));
    r = sel(c, B2(OpIEqual, rest, K(0x40)), U2(OpBitwiseAnd, r, K(~1u)), r);
    r = U2(OpIAdd, r, U2(OpShiftLeftLogical, base, K(23)));
    r = sel(c, B2(OpSGreaterThanEqual, e, K(0xff)), K(0x7f800000u), r);
    r = sel(c, a->zero, K(0), r);
    r = sel(c, a->inf, K(0x7f800000u), r);
    nan = U2(OpBitwiseOr, K(0x7fc00000u), w2_shr(c, a->bits, K(29)).lo);
    nan = U2(OpBitwiseAnd, nan, K(0x7fffffffu));
    r = sel(c, a->nan, nan, r);
    return U2(OpBitwiseOr, r, a->sign);
}

/* v_trig_preop_f64, as trig_preop(): 53 bits of 2/pi, scaled */
static W2 f64_trig_preop(SpvCtx *c, const F64 *a, uint32_t segment)
{
    uint32_t biased = U2(OpBitwiseAnd,
                         U2(OpShiftRightLogical, a->bits.hi, K(20)), K(0x7ff));
    uint32_t shift = U2(OpIMul, U2(OpBitwiseAnd, segment, K(31)), K(53));
    uint32_t word, off, scale, t[3], under;
    W2 bits;

    shift = U2(OpIAdd, shift,
               sel(c, B2(OpUGreaterThan, biased, K(1077)),
                   U2(OpISub, biased, K(1077)), K(0)));
    word = U2(OpShiftRightLogical, shift, K(5));
    off = U2(OpBitwiseAnd, shift, K(31));
    for (unsigned k = 0; k < 3; k++) {
        t[k] = K(0);
        for (unsigned i = 0; i < 38; i++) {
            uint32_t v = rdna_two_over_pi_word(i);

            if (i >= k) {
                t[k] = sel(c, B2(OpIEqual, word, K(i - k)), K(v), t[k]);
            }
        }
    }
    /* the 64 bits from `shift` on, then their top 53 */
    bits.hi = U2(OpBitwiseOr, U2(OpShiftLeftLogical, t[0], off),
                 spill_up(c, t[1], off));
    bits.lo = U2(OpBitwiseOr, U2(OpShiftLeftLogical, t[1], off),
                 spill_up(c, t[2], off));
    bits = w2_shr(c, bits, K(11));
    scale = U2(OpISub, U2(OpISub, K(0), K(53)), shift);
    scale = U2(OpIAdd, scale,
               sel(c, B2(OpUGreaterThanEqual, biased, K(1968)), K(128), K(0)));
    /* below the smallest denormal unit: round towards zero */
    under = B2(OpSLessThan, scale, K((uint32_t)-1074));
    {
        uint32_t drop = U2(OpISub, K((uint32_t)-1074), scale);

        drop = ext2(c, GlslUMin, c->t_u32, drop, K(63));
        bits = w2_sel(c, under, w2_shr(c, bits, drop), bits);
        scale = sel(c, under, K((uint32_t)-1074), scale);
    }
    /* value = bits * 2^scale */
    return f64_pack(c, K(0), U2(OpIAdd, scale, K(1085)), bits);
}

/*
 * One f64 operation on sources already modified, as rdna_eval_x().  Sources
 * are {low, high} words; a 32-bit one is in its low word.  A 32-bit result is
 * out->lo.
 */
static void lower_f64(SpvCtx *c, uint32_t xop, const W2 v[3], uint32_t omod,
                      bool clamp, W2 *out)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    F64 s[3];
    uint32_t any_nan, x32 = v[0].lo;
    W2 r, nan;

    switch (xop) {
    case RDNA_X_CVT_F64_I32: {
        uint32_t neg = U2(OpBitwiseAnd, x32, K(0x80000000u));
        uint32_t mag = ext1(c, GlslSAbs, c->t_u32, x32);

        *out = f64_output(c, f64_from_u32(c, neg, mag), omod, clamp);
        return;
    }
    case RDNA_X_CVT_F64_U32:
        *out = f64_output(c, f64_from_u32(c, K(0), x32), omod, clamp);
        return;
    case RDNA_X_CVT_F64_F32:
        r = f64_from_f32(c, x32);
        *out = f64_output(c, r, omod, clamp);
        return;
    default:
        break;
    }

    for (unsigned i = 0; i < info->nsrc; i++) {
        if (info->src_bits[i] == 64u) {
            s[i] = f64_unpack(c, v[i]);
        }
    }
    switch (xop) {
    case RDNA_X_CVT_F32_F64:
        out->lo = spv_omod(c, f64_to_f32(c, &s[0]), omod, clamp);
        out->hi = K(0);
        return;
    case RDNA_X_CVT_I32_F64:
    case RDNA_X_CVT_U32_F64: {
        bool sign = xop == RDNA_X_CVT_I32_F64;
        W2 mag = f64_to_magnitude(c, &s[0]);
        uint32_t neg = nz(c, s[0].sign);
        uint32_t big = B2(OpSGreaterThanEqual, s[0].exp,
                          K(1023 + (sign ? 31 : 32)));
        uint32_t res;

        big = b_or(c, big, s[0].inf);
        if (sign) {
            res = sel(c, neg, U2(OpISub, K(0), mag.lo), mag.lo);
            res = sel(c, big, sel(c, neg, K(0x80000000u), K(0x7fffffffu)),
                      res);
        } else {
            res = sel(c, big, K(0xffffffffu), mag.lo);
            res = sel(c, neg, K(0), res);
        }
        out->lo = sel(c, s[0].nan, K(0), res);
        out->hi = K(0);
        return;
    }
    case RDNA_X_MIN_F64:
    case RDNA_X_MAX_F64: {
        bool max = xop == RDNA_X_MAX_F64;
        uint32_t both_zero = b_and(c, s[0].zero, s[1].zero);
        uint32_t eq = b_or(c, w2_eq(c, v[0], v[1]), both_zero);
        uint32_t neg0 = nz(c, s[0].sign), neg1 = nz(c, s[1].sign);
        /* ordered doubles compare as sign and magnitude */
        W2 ma = w2(v[0].lo, U2(OpBitwiseAnd, v[0].hi, K(0x7fffffffu)));
        W2 mb = w2(v[1].lo, U2(OpBitwiseAnd, v[1].hi, K(0x7fffffffu)));
        uint32_t lt = b_or(c, b_and(c, neg0, b_not(c, neg1)),
                           b_or(c, b_and(c, b_and(c, neg0, neg1),
                                         w2_lt(c, mb, ma)),
                                b_and(c, b_and(c, b_not(c, neg0),
                                               b_not(c, neg1)),
                                      w2_lt(c, ma, mb))));
        uint32_t take_a = max ? b_not(c, neg0) : neg0;
        W2 quiet_b = w2(v[1].lo, U2(OpBitwiseOr, v[1].hi, K(0x80000u)));

        r = w2_sel(c, max ? b_not(c, lt) : lt, v[0], v[1]);
        r = w2_sel(c, eq, w2_sel(c, take_a, v[0], v[1]), r);
        r = w2_sel(c, s[1].nan, v[0], r);
        r = w2_sel(c, s[0].nan,
                   w2_sel(c, s[1].nan, quiet_b, v[1]), r);
        *out = f64_output(c, r, omod, clamp);
        return;
    }
    case RDNA_X_FREXP_EXP_I32_F64: {
        uint32_t plain = b_not(c, b_or(c, s[0].zero,
                                       b_or(c, s[0].inf, s[0].nan)));

        out->lo = sel(c, plain, U2(OpISub, s[0].exp, K(1022)), K(0));
        out->hi = K(0);
        return;
    }
    case RDNA_X_FREXP_MANT_F64: {
        uint32_t keep = b_or(c, s[0].inf, s[0].nan);

        r.lo = s[0].sig.lo;
        r.hi = U2(OpBitwiseOr, U2(OpBitwiseAnd, s[0].sig.hi, K(0xfffff)),
                  U2(OpBitwiseOr, s[0].sign, K(0x3fe00000u)));
        r = w2_sel(c, s[0].zero, v[0], r);
        r = f64_output(c, r, omod, clamp);
        *out = w2_sel(c, keep, v[0], r);
        return;
    }
    case RDNA_X_DIV_SCALE_F64:
        *out = f64_output(c, v[0], omod, clamp);
        return;
    case RDNA_X_DIV_FIXUP_F64: {
        /* (quotient, denominator, numerator) */
        uint32_t sign = U2(OpBitwiseXor, s[1].sign, s[2].sign);
        W2 inf = w2(K(0), U2(OpBitwiseOr, sign, K(0x7ff00000u)));
        uint32_t bad = b_or(c, b_and(c, s[1].zero, s[2].zero),
                            b_and(c, s[1].inf, s[2].inf));

        r = w2(v[0].lo,
               U2(OpBitwiseOr, U2(OpBitwiseAnd, v[0].hi, K(0x7fffffffu)),
                  sign));
        r = w2_sel(c, b_or(c, s[1].inf, s[2].zero), w2(K(0), sign), r);
        r = w2_sel(c, b_or(c, s[1].zero, s[2].inf), inf, r);
        r = w2_sel(c, bad, w2_k(c, F64_QNAN), r);
        r = w2_sel(c, s[1].nan, v[1], r);
        r = w2_sel(c, s[2].nan, v[2], r);
        *out = f64_output(c, r, omod, clamp);
        return;
    }
    case RDNA_X_TRIG_PREOP_F64:
        *out = f64_output(c, f64_trig_preop(c, &s[0], v[1].lo), omod, clamp);
        return;
    default:
        break;
    }

    switch (xop) {
    case RDNA_X_TRUNC_F64: r = f64_to_integral(c, &s[0], F64_TRUNC); break;
    case RDNA_X_CEIL_F64: r = f64_to_integral(c, &s[0], F64_CEIL); break;
    case RDNA_X_FLOOR_F64: r = f64_to_integral(c, &s[0], F64_FLOOR); break;
    case RDNA_X_RNDNE_F64: r = f64_to_integral(c, &s[0], F64_EVEN); break;
    case RDNA_X_FRACT_F64: {
        W2 floor = f64_to_integral(c, &s[0], F64_FLOOR);
        F64 one = f64_const(c, 0x3ff0000000000000ULL);
        F64 minus = f64_unpack(c, w2(floor.lo, U2(OpBitwiseXor, floor.hi,
                                                  K(0x80000000u))));
        W2 limit = w2_k(c, 0x3fefffffffffffffULL);

        r = f64_fma(c, &s[0], &one, &minus);
        /* x - floor(x) is never negative */
        r = w2_sel(c, w2_lt(c, limit, r), limit, r);
        r = w2_sel(c, s[0].inf, w2_k(c, F64_QNAN), r);
        break;
    }
    case RDNA_X_RCP_F64: {
        F64 one = f64_const(c, 0x3ff0000000000000ULL);

        r = f64_div(c, &one, &s[0]);
        break;
    }
    case RDNA_X_SQRT_F64: r = f64_sqrt(c, &s[0]); break;
    case RDNA_X_RSQ_F64: {
        F64 one = f64_const(c, 0x3ff0000000000000ULL);
        F64 root = f64_unpack(c, f64_sqrt(c, &s[0]));

        r = f64_div(c, &one, &root);
        break;
    }
    case RDNA_X_LDEXP_F64: {
        uint32_t n = ext2(c, GlslSMax, c->t_u32,
                          ext2(c, GlslSMin, c->t_u32, v[1].lo, K(3000)),
                          K((uint32_t)-3000));
        /* value = sig * 2^(exp + n - 1075) */
        W2 sig = w2_shl(c, s[0].sig, K(10));

        r = f64_round(c, s[0].sign, U2(OpIAdd, s[0].exp, n), sig);
        r = w2_sel(c, b_or(c, s[0].zero, s[0].inf), v[0], r);
        break;
    }
    case RDNA_X_ADD_F64: {
        F64 one = f64_const(c, 0x3ff0000000000000ULL);

        r = f64_fma(c, &s[0], &one, &s[1]);
        break;
    }
    case RDNA_X_MUL_F64: r = f64_mul(c, &s[0], &s[1]); break;
    default: r = f64_fma(c, &s[0], &s[1], &s[2]); break;  /* fma, div_fmas */
    }
    /* NaN inputs, then NaN results, as eval_f64() */
    nan = f64_nan_result(c, s, info->src_bits[1] == 64u ? info->nsrc : 1,
                         &any_nan);
    F64 res = f64_unpack(c, r);
    uint32_t made = res.nan;

    r = f64_output(c, r, omod, clamp);
    r = w2_sel(c, made, clamp ? w2(K(0), K(0)) : w2_k(c, F64_QNAN), r);
    *out = w2_sel(c, any_nan, clamp ? w2(K(0), K(0)) : nan, r);
}

/* a + b, saturated to u32 when `clamp` */
static uint32_t spv_add_u32(SpvCtx *c, uint32_t a, uint32_t b, bool clamp)
{
    uint32_t r = U2(OpIAdd, a, b);

    return clamp ? sel(c, B2(OpULessThan, r, a), K(0xffffffffu), r) : r;
}

/* Sum of absolute differences of four bytes; `masked` skips b's zeros. */
static uint32_t spv_sad_u8x4(SpvCtx *c, uint32_t a, uint32_t b, bool masked)
{
    uint32_t sum = K(0), i;

    for (i = 0; i < 32u; i += 8u) {
        uint32_t y = and_k(c, shr_k(c, b, i), 0xffu);
        uint32_t d = U2(OpISub, and_k(c, shr_k(c, a, i), 0xffu), y);

        d = ext1(c, GlslSAbs, c->t_u32, d);
        if (masked) {
            d = sel(c, nz(c, y), d, K(0));
        }
        sum = U2(OpIAdd, sum, d);
    }
    return sum;
}

/* v_dot*: the products of the `bits` wide fields of a and b, added to z. */
static uint32_t spv_dot(SpvCtx *c, uint32_t a, uint32_t b, uint32_t z,
                        unsigned bits, bool sign, bool clamp)
{
    W2 acc = w2(z, sign ? U2(OpShiftRightArithmetic, z, K(31)) : K(0));
    uint32_t i, over, limit;

    for (i = 0; i < 32u; i += bits) {
        uint32_t id[2], k;

        for (k = 0; k < 2u; k++) {
            id[k] = new_id(c);
            EMIT(&c->body, sign ? OpBitFieldSExtract : OpBitFieldUExtract,
                 c->t_u32, id[k], k ? b : a, K(i), K(bits));
        }
        uint32_t p = U2(OpIMul, id[0], id[1]);

        acc = w2_add(c, acc,
                     w2(p, sign ? U2(OpShiftRightArithmetic, p, K(31))
                                : K(0)));
    }
    if (!clamp) {
        return acc.lo;
    }
    if (!sign) {
        return sel(c, nz(c, acc.hi), K(0xffffffffu), acc.lo);
    }
    over = B2(OpINotEqual, acc.hi,
              U2(OpShiftRightArithmetic, acc.lo, K(31)));
    limit = sel(c, B2(OpSLessThan, acc.hi, K(0)), K(0x80000000u),
                K(0x7fffffffu));
    return sel(c, over, limit, acc.lo);
}

/* One of the four 16-bit sums of v_qsad / v_mqsad_pk, or a word of _u32. */
static uint32_t spv_qsad(SpvCtx *c, uint32_t lo, uint32_t hi, uint32_t ref,
                         unsigned i, bool masked)
{
    uint32_t v = i ? U2(OpBitwiseOr,
                        U2(OpShiftRightLogical, lo, K(8u * i)),
                        U2(OpShiftLeftLogical, hi, K(32u - 8u * i)))
                   : lo;

    return spv_sad_u8x4(c, v, ref, masked);
}

/*
 * One operation on sources already selected and modified.  Returns 0 when the
 * translator has no form for it (64-bit float, lane permutation).
 */
static uint32_t lower_x(SpvCtx *c, uint32_t xop, const uint32_t s[3],
                        uint32_t omod, bool clamp)
{
    uint32_t x = s[0], y = s[1], z = s[2], r, f, i, sx[3];

    if (xop >= RDNA_X_ADD_F16 && xop <= RDNA_X_FMA_F16) {
        if (xop == RDNA_X_FMA_F16) {
            r = f16_fma_sum(c, s);
        } else {
            uint32_t a = as_f(c, h2f(c, x)), b = as_f(c, h2f(c, y));
            r = as_u(c, xop == RDNA_X_ADD_F16 ? FA(a, b)
                      : xop == RDNA_X_SUB_F16 ? FS(a, b)
                      : xop == RDNA_X_SUBREV_F16 ? FS(b, a) : FM(a, b));
        }
        return f16_nan_in(c, s, xop == RDNA_X_FMA_F16 ? 3 : 2,
                          f16_done(c, r, omod, clamp), clamp);
    }
    if (xop >= RDNA_X_RCP_F16 && xop <= RDNA_X_COS_F16) {
        r = f16_done(c, spv_f16_unary(c, xop, h2f(c, x)), omod, clamp);
        return f16_nan_in(c, s, 1, r, clamp);
    }
    switch (xop) {
    case RDNA_X_MAX_F16:
    case RDNA_X_MIN_F16:
    case RDNA_X_MIN3_F16:
    case RDNA_X_MAX3_F16:
    case RDNA_X_MED3_F16: {
        bool max = xop == RDNA_X_MAX_F16 || xop == RDNA_X_MAX3_F16;

        if (xop == RDNA_X_MED3_F16) {
            r = f16_med3(c, s);
        } else {
            r = f16_minmax(c, x, y, max);
            if (xop == RDNA_X_MIN3_F16 || xop == RDNA_X_MAX3_F16) {
                r = f16_minmax(c, r, z, max);
            }
        }
        if (!omod && !clamp) {
            return r;
        }
        f = f16_done(c, h2f(c, r), omod, clamp);
        return sel(c, f16_is_nan(c, r), clamp ? K(0) : r, f);
    }
    case RDNA_X_CVT_F16_U16:
        return f16_done(c, as_u(c, op1(c, OpConvertUToF, c->t_f32, x)),
                        omod, clamp);
    case RDNA_X_CVT_F16_I16:
        return f16_done(c, as_u(c, op1(c, OpConvertSToF, c->t_f32,
                                       sext16(c, x))), omod, clamp);
    case RDNA_X_CVT_U16_F16:
    case RDNA_X_CVT_I16_F16: {
        bool sign = xop == RDNA_X_CVT_I16_F16;
        uint32_t v = as_f(c, h2f(c, x));

        v = ext2(c, GlslNMax, c->t_f32, v, kf(c, sign ? -32768.0f : 0.0f));
        v = ext2(c, GlslNMin, c->t_f32, v, kf(c, sign ? 32767.0f : 65535.0f));
        r = op1(c, sign ? OpConvertFToS : OpConvertFToU, c->t_u32, v);
        return sel(c, f16_is_nan(c, x), K(0), and_k(c, r, 0xffffu));
    }
    case RDNA_X_CVT_F16_F32:
        r = f16_done(c, x, omod, clamp);
        return sel(c, f32_is_nan(c, x), clamp ? K(0) : f2h_nan(c, x), r);
    case RDNA_X_CVT_F32_F16:
        r = h2f_exact(c, x);
        r = sel(c, f16_is_nan(c, x), or_u(c, r, K(0x400000u)), r);
        return spv_omod(c, r, omod, clamp);
    case RDNA_X_ADD_U16:
        return u16_done(c, U2(OpIAdd, x, y), clamp);
    case RDNA_X_SUB_U16:
        r = and_k(c, U2(OpISub, x, y), 0xffffu);
        return clamp ? sel(c, B2(OpULessThan, x, y), K(0), r) : r;
    case RDNA_X_ADD_I16:
        return i16_done(c, U2(OpIAdd, sext16(c, x), sext16(c, y)), clamp);
    case RDNA_X_SUB_I16:
        return i16_done(c, U2(OpISub, sext16(c, x), sext16(c, y)), clamp);
    case RDNA_X_MUL_LO_U16:
        return and_k(c, U2(OpIMul, x, y), 0xffffu);
    case RDNA_X_LSHL_B16:
        return and_k(c, U2(OpShiftLeftLogical, y, and_k(c, x, 15u)), 0xffffu);
    case RDNA_X_LSHR_B16:
        return U2(OpShiftRightLogical, y, and_k(c, x, 15u));
    case RDNA_X_ASHR_I16:
        return and_k(c, U2(OpShiftRightArithmetic, sext16(c, y),
                           and_k(c, x, 15u)), 0xffffu);
    case RDNA_X_MAX_U16: return ext2(c, GlslUMax, c->t_u32, x, y);
    case RDNA_X_MIN_U16: return ext2(c, GlslUMin, c->t_u32, x, y);
    case RDNA_X_MAX_I16:
        return and_k(c, ext2(c, GlslSMax, c->t_u32, sext16(c, x),
                             sext16(c, y)), 0xffffu);
    case RDNA_X_MIN_I16:
        return and_k(c, ext2(c, GlslSMin, c->t_u32, sext16(c, x),
                             sext16(c, y)), 0xffffu);
    case RDNA_X_MAD_U16:
        return u16_done(c, U2(OpIAdd, U2(OpIMul, x, y), z), clamp);
    case RDNA_X_MAD_I16:
        return i16_done(c, U2(OpIAdd, U2(OpIMul, sext16(c, x), sext16(c, y)),
                              sext16(c, z)), clamp);
    case RDNA_X_MIN3_U16:
    case RDNA_X_MAX3_U16: {
        uint32_t inst = xop == RDNA_X_MIN3_U16 ? GlslUMin : GlslUMax;
        return ext2(c, inst, c->t_u32, ext2(c, inst, c->t_u32, x, y), z);
    }
    case RDNA_X_MED3_U16:
        return med3_u(c, s, GlslUMin, GlslUMax);
    case RDNA_X_MIN3_I16:
    case RDNA_X_MAX3_I16:
    case RDNA_X_MED3_I16:
        for (i = 0; i < 3u; i++) {
            sx[i] = sext16(c, s[i]);
        }
        if (xop == RDNA_X_MED3_I16) {
            r = med3_u(c, sx, GlslSMin, GlslSMax);
        } else {
            uint32_t inst = xop == RDNA_X_MIN3_I16 ? GlslSMin : GlslSMax;
            r = ext2(c, inst, c->t_u32,
                     ext2(c, inst, c->t_u32, sx[0], sx[1]), sx[2]);
        }
        return and_k(c, r, 0xffffu);
    case RDNA_X_LERP_U8:
        r = K(0);
        for (i = 0; i < 32u; i += 8u) {
            uint32_t sum = U2(OpIAdd,
                              U2(OpIAdd, and_k(c, shr_k(c, x, i), 0xffu),
                                 and_k(c, shr_k(c, y, i), 0xffu)),
                              and_k(c, shr_k(c, z, i), 1u));

            r = or_u(c, r, shl_k(c, shr_k(c, sum, 1), i));
        }
        return r;
    case RDNA_X_SAD_U8:
        return spv_add_u32(c, spv_sad_u8x4(c, x, y, false), z, clamp);
    case RDNA_X_SAD_HI_U8:
        return spv_add_u32(c, shl_k(c, spv_sad_u8x4(c, x, y, false), 16), z,
                           clamp);
    case RDNA_X_SAD_U16:
        r = K(0);
        for (i = 0; i < 32u; i += 16u) {
            uint32_t d = U2(OpISub, and_k(c, shr_k(c, x, i), 0xffffu),
                            and_k(c, shr_k(c, y, i), 0xffffu));

            r = U2(OpIAdd, r, ext1(c, GlslSAbs, c->t_u32, d));
        }
        return spv_add_u32(c, r, z, clamp);
    case RDNA_X_DOT2_I32_I16: return spv_dot(c, x, y, z, 16, true, clamp);
    case RDNA_X_DOT2_U32_U16: return spv_dot(c, x, y, z, 16, false, clamp);
    case RDNA_X_DOT4_I32_I8:
    case RDNA_X_DOT4C_I32_I8: return spv_dot(c, x, y, z, 8, true, clamp);
    case RDNA_X_DOT4_U32_U8: return spv_dot(c, x, y, z, 8, false, clamp);
    case RDNA_X_DOT8_I32_I4: return spv_dot(c, x, y, z, 4, true, clamp);
    case RDNA_X_DOT8_U32_U4: return spv_dot(c, x, y, z, 4, false, clamp);
    case RDNA_X_SAT_PK_U8_I16:
        r = K(0);
        for (i = 0; i < 2u; i++) {
            uint32_t v = sext16(c, shr_k(c, x, 16u * i));

            v = ext2(c, GlslSMax, c->t_u32, v, K(0));
            v = ext2(c, GlslSMin, c->t_u32, v, K(255u));
            r = or_u(c, r, shl_k(c, v, 8u * i));
        }
        return r;
    case RDNA_X_CVT_NORM_I16_F16:
    case RDNA_X_CVT_NORM_U16_F16:
    case RDNA_X_PKNORM_I16_F16:
    case RDNA_X_PKNORM_U16_F16: {
        bool sign = xop == RDNA_X_CVT_NORM_I16_F16 ||
                    xop == RDNA_X_PKNORM_I16_F16;
        bool pair = xop == RDNA_X_PKNORM_I16_F16 ||
                    xop == RDNA_X_PKNORM_U16_F16;
        uint32_t wide[3] = { h2f(c, x), pair ? h2f(c, y) : K(0), K(0) };

        return lower_x(c, sign ? RDNA_X_PKNORM_I16_F32
                               : RDNA_X_PKNORM_U16_F32, wide, 0, false);
    }
    case RDNA_X_MAD_U32_U16:
        return spv_add_u32(c, U2(OpIMul, x, y), z, clamp);
    case RDNA_X_MAD_I32_I16: {
        uint32_t p = U2(OpIMul, sext16(c, x), sext16(c, y));
        uint32_t over;

        r = U2(OpIAdd, p, z);
        if (!clamp) {
            return r;
        }
        over = U2(OpBitwiseAnd, U2(OpBitwiseXor, p, r),
                  U2(OpBitwiseXor, z, r));
        return sel(c, B2(OpSLessThan, over, K(0)),
                   sel(c, B2(OpSLessThan, z, K(0)), K(0x80000000u),
                       K(0x7fffffffu)), r);
    }
    case RDNA_X_LDEXP_F16: {
        uint32_t n = ext2(c, GlslSMax, c->t_u32,
                          ext2(c, GlslSMin, c->t_u32, sext16(c, y), K(100)),
                          K((uint32_t)-100));

        f = as_u(c, ext2(c, GlslLdexp, c->t_f32, as_f(c, h2f(c, x)), n));
        r = f16_done(c, f, omod, clamp);
        return f16_nan_in(c, s, 1, r, clamp);
    }
    case RDNA_X_FREXP_MANT_F16:
    case RDNA_X_FREXP_EXP_I16_F16: {
        uint32_t mant, exp, finite;

        spv_frexp32(c, h2f(c, x), &mant, &exp);
        if (xop == RDNA_X_FREXP_EXP_I16_F16) {
            return and_k(c, exp, 0xffffu);
        }
        finite = B2(OpINotEqual, and_k(c, x, 0x7c00u), K(0x7c00u));
        return sel(c, finite, f16_done(c, mant, omod, clamp), x);
    }
    case RDNA_X_DIV_FIXUP_F16:
        r = spv_div_fixup(c, x, y, z, 0x8000u, 0x7c00u, 0x7e00u);
        if (!omod && !clamp) {
            return r;
        }
        f = f16_done(c, h2f(c, r), omod, clamp);
        return sel(c, f16_is_nan(c, r), clamp ? K(0) : r, f);
    case RDNA_X_DOT2_F32_F16:
    case RDNA_X_DOT2C_F32: {
        uint32_t p = FM(as_f(c, h2f(c, x)), as_f(c, h2f(c, y)));
        uint32_t q = FM(as_f(c, h2f(c, shr_k(c, x, 16))),
                        as_f(c, h2f(c, shr_k(c, y, 16))));

        r = as_u(c, FA(FA(p, q), as_f(c, z)));
        return sel(c, f32_is_nan(c, r), K(0x7fc00000u),
                   spv_omod(c, r, omod, clamp));
    }
    case RDNA_X_PK_FMAC_F16:
        r = K(0);
        for (i = 0; i < 32u; i += 16u) {
            uint32_t half[3] = { and_k(c, shr_k(c, x, i), 0xffffu),
                                 and_k(c, shr_k(c, y, i), 0xffffu),
                                 and_k(c, shr_k(c, z, i), 0xffffu) };
            uint32_t v = lower_x(c, RDNA_X_FMA_F16, half, 0, clamp);
            r = or_u(c, r, shl_k(c, v, i));
        }
        return r;
    case RDNA_X_CVT_OFF_F32_I4:
        r = U2(OpISub, U2(OpBitwiseXor, and_k(c, x, 0xfu), K(8)), K(8));
        f = FM(op1(c, OpConvertSToF, c->t_f32, r), kf(c, 0.0625f));
        return spv_omod(c, as_u(c, f), omod, clamp);
    case RDNA_X_PKNORM_I16_F32:
    case RDNA_X_PKNORM_U16_F32: {
        bool sign = xop == RDNA_X_PKNORM_I16_F32;

        r = K(0);
        for (i = 0; i < 2u; i++) {
            uint32_t v = as_f(c, s[i]), n;

            v = ext2(c, GlslNMax, c->t_f32, v, kf(c, sign ? -1.0f : 0.0f));
            v = ext2(c, GlslNMin, c->t_f32, v, kf(c, 1.0f));
            v = FM(v, kf(c, sign ? 32767.0f : 65535.0f));
            v = ext1(c, GlslRoundEven, c->t_f32, v);
            n = op1(c, sign ? OpConvertFToS : OpConvertFToU, c->t_u32, v);
            n = sel(c, f32_is_nan(c, s[i]), K(0), and_k(c, n, 0xffffu));
            r = or_u(c, r, shl_k(c, n, i * 16u));
        }
        return r;
    }
    case RDNA_X_PK_U16_U32:
        return or_u(c, u16_done(c, x, true),
                    shl_k(c, u16_done(c, y, true), 16));
    case RDNA_X_PK_I16_I32:
        return or_u(c, i16_done(c, x, true),
                    shl_k(c, i16_done(c, y, true), 16));
    case RDNA_X_MSAD_U8:
        r = z;
        for (i = 0; i < 32u; i += 8u) {
            uint32_t ref = and_k(c, shr_k(c, y, i), 0xffu);
            uint32_t d = U2(OpISub, and_k(c, shr_k(c, x, i), 0xffu), ref);

            d = ext1(c, GlslSAbs, c->t_u32, d);
            r = U2(OpIAdd, r, sel(c, nz(c, ref), d, K(0)));
        }
        return r;
    default:
        return 0;
    }
}

/* The half of `v`, read from operand `code`, that a 16-bit source takes. */
static uint32_t spv_src16(SpvCtx *c, uint32_t code, uint32_t v, unsigned half)
{
    if (code >= 240u && code <= 248u) {
        return K(rdna_src16(code, 0, half));
    }
    return and_k(c, half ? shr_k(c, v, 16) : v, 0xffffu);
}

static uint32_t spv_bits_mod(SpvCtx *c, uint32_t v, bool abs, bool neg,
                             uint32_t sign)
{
    if (abs) {
        v = and_k(c, v, ~sign);
    }
    if (neg) {
        v = U2(OpBitwiseXor, v, K(sign));
    }
    return v;
}

/* Both halves of a packed VOP3P operation on sources already read. */
static uint32_t lower_packed(SpvCtx *c, const RdnaInsn *in, uint32_t xop,
                             const uint32_t raw[3])
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    uint32_t out = K(0), half, i;

    if (info->dst_bits == 32u) {        /* dot products: whole registers */
        return lower_x(c, xop, raw, 0, in->clamp);
    }
    for (half = 0; half < 2u; half++) {
        uint32_t pick = half ? in->op_sel_hi : in->op_sel;
        uint32_t neg = half ? in->neg_hi : in->neg;
        uint32_t s[3] = { K(0), K(0), K(0) }, r;

        for (i = 0; i < info->nsrc; i++) {
            s[i] = spv_src16(c, in->src[i], raw[i], (pick >> i) & 1u);
            s[i] = spv_bits_mod(c, s[i], false,
                                ((info->fmods & neg) >> i) & 1u, 0x8000u);
        }
        r = lower_x(c, xop, s, 0, in->clamp);
        if (!r) {
            return 0;
        }
        out = or_u(c, out, shl_k(c, r, half * 16u));
    }
    return out;
}

/* A 64-bit float operand, as rd_f64() in the interpreter. */
static W2 rd_f64(SpvCtx *c, uint32_t code, uint32_t lit)
{
    static const uint32_t hi[9] = {
        0x3fe00000u, 0xbfe00000u, 0x3ff00000u, 0xbff00000u, 0x40000000u,
        0xc0000000u, 0x40100000u, 0xc0100000u, 0x3fc45f30u,
    };

    if (code >= 240u && code <= 248u) {
        return w2(K(code == 248u ? 0x6dc9c882u : 0), K(hi[code - 240u]));
    }
    if (code == 255u) {
        return w2(K(0), K(lit));
    }
    return w2(rd(c, code, lit), rd_hi(c, code));
}

/* v_{q,mq}sad: a 64-bit source slid by one byte per result. */
static bool lower_qsad(SpvCtx *c, const RdnaInsn *in, uint32_t xop)
{
    W2 a = w2(rd(c, in->src[0], in->lit), rd_hi(c, in->src[0]));
    uint32_t ref = rd(c, in->src[1], in->lit), acc[4], res[4], i;

    if (in->dpp || in->sdwa) {
        return reject(c, "modifiers on a sum of absolute differences");
    }
    if (xop == RDNA_X_MQSAD_U32_U8) {
        for (i = 0; i < 4u; i++) {
            /* a register quad, or one constant for all four words */
            uint32_t code = in->src[2] >= 256u || in->src[2] < 124u
                            ? in->src[2] + i : in->src[2];

            acc[i] = rd(c, code, in->lit);
        }
        for (i = 0; i < 4u; i++) {
            res[i] = spv_add_u32(c, spv_qsad(c, a.lo, a.hi, ref, i, true),
                                 acc[i], in->clamp);
        }
        for (i = 0; i < 4u; i++) {
            wr_v(c, in->dst + i, res[i]);
        }
        return true;
    }
    W2 old = w2(rd(c, in->src[2], in->lit), rd_hi(c, in->src[2]));

    res[0] = res[1] = K(0);
    for (i = 0; i < 4u; i++) {
        uint32_t sum = spv_qsad(c, a.lo, a.hi, ref, i,
                                xop == RDNA_X_MQSAD_PK_U16_U8);
        uint32_t half = and_k(c, shr_k(c, i < 2u ? old.lo : old.hi,
                                       16u * (i & 1u)), 0xffffu);

        sum = u16_done(c, U2(OpIAdd, sum, half), in->clamp);
        res[i / 2u] = or_u(c, res[i / 2u], shl_k(c, sum, 16u * (i & 1u)));
    }
    wr_v(c, in->dst, res[0]);
    wr_v(c, in->dst + 1u, res[1]);
    return true;
}

/* Operations with a 64-bit float source or result. */
static bool lower_valux_f64(SpvCtx *c, const RdnaInsn *in, uint32_t xop)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    W2 v[3], out;
    uint32_t i;

    if (in->dpp || in->sdwa) {
        return reject(c, "modifiers on a 64-bit float operation");
    }
    for (i = 0; i < 3u; i++) {
        v[i] = w2(K(0), K(0));
    }
    for (i = 0; i < info->nsrc; i++) {
        bool wide = info->src_bits[i] == 64u;
        uint32_t *top;

        if (wide) {
            v[i] = rd_f64(c, in->src[i], in->lit);
        } else {
            v[i].lo = rd(c, in->src[i], in->lit);
        }
        if ((info->fmods >> i) & 1u) {
            top = wide ? &v[i].hi : &v[i].lo;
            *top = spv_bits_mod(c, *top, (in->abs >> i) & 1u,
                                (in->neg >> i) & 1u, 0x80000000u);
        }
    }
    lower_f64(c, xop, v, in->omod, in->clamp, &out);
    wr_v(c, in->dst, out.lo);
    if (info->dst_bits == 64u) {
        wr_v(c, in->dst + 1u, out.hi);
    }
    if (in->writes_carry) {
        wr_wave_mask(c, in->sdst, K(0)); /* v_div_scale: nothing rescaled */
    }
    return true;
}

static bool lower_valux(SpvCtx *c, const RdnaInsn *in, uint32_t xop)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    unsigned dst_half = (in->op_sel >> 3) & 1u;
    uint32_t src[3] = { K(0), K(0), K(0) }, res, i;

    if (xop == RDNA_X_PERMLANE16 || xop == RDNA_X_PERMLANEX16) {
        return reject(c, "lane permutation");
    }
    if (xop == RDNA_X_QSAD_PK_U16_U8 || xop == RDNA_X_MQSAD_PK_U16_U8 ||
        xop == RDNA_X_MQSAD_U32_U8) {
        return lower_qsad(c, in, xop);
    }
    if (xop >= RDNA_X_CVT_F64_I32) {
        return lower_valux_f64(c, in, xop);
    }
    if (in->enc == RDNA_ENC_VOP3P) {
        for (i = 0; i < 3u; i++) {
            src[i] = rd(c, in->src[i], in->lit);
        }
        res = lower_packed(c, in, xop, src);
        if (!res) {
            return reject(c, "packed operation");
        }
        wr_v(c, in->dst, res);
        return true;
    }
    for (i = 0; i < info->nsrc; i++) {
        unsigned bits = info->src_bits[i];

        if (in->src2_is_dst && i == 2u) {
            src[i] = load(c, c->t_u32, vgpr_ptr(c, in->dst));
            if (bits == 16u) {
                src[i] = and_k(c, dst_half ? shr_k(c, src[i], 16) : src[i],
                               0xffffu);
            }
        } else {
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
            if (bits == 16u) {
                src[i] = spv_src16(c, in->src[i], src[i],
                                   (in->op_sel >> i) & 1u);
            }
        }
        if ((info->fmods >> i) & 1u) {
            src[i] = spv_bits_mod(c, src[i],
                ((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true),
                ((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false),
                1u << (bits - 1u));
        }
    }
    res = lower_x(c, xop, src, in->omod, in->clamp);
    if (!res) {
        return reject(c, "16-bit vector ALU operation");
    }
    if (in->sdwa) {
        res = spv_sdwa_merge(c, load(c, c->t_u32, vgpr_ptr(c, in->dst)), res,
                             in->dst_sel, in->dst_unused);
    } else if (info->dst_bits == 16u) {
        /* the other half of the register keeps its value */
        uint32_t old = load(c, c->t_u32, vgpr_ptr(c, in->dst));

        res = or_u(c, and_k(c, old, dst_half ? 0xffffu : 0xffff0000u),
                   shl_k(c, res, 16u * dst_half));
    }
    wr_v(c, in->dst, res);
    return true;
}

/* VOP3P floats, as exec_vop3p() in the interpreter. */
static bool lower_vop3p(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t raw[3], hsrc[3] = { 0 }, r, f, i;

    for (i = 0; i < 3u; i++) {
        raw[i] = rd(c, in->src[i], in->lit);
    }
    if (in->alu < 0x20u) {
        r = lower_packed(c, in, rdna_vop3p_xop(in->alu), raw);
        if (!r) {
            return reject(c, "packed operation");
        }
        wr_v(c, in->dst, r);
        return true;
    }
    for (i = 0; i < 3u; i++) {
        if ((in->op_sel_hi >> i) & 1u) {
            hsrc[i] = spv_src16(c, in->src[i], raw[i], (in->op_sel >> i) & 1u);
            raw[i] = h2f(c, hsrc[i]);
            hsrc[i] = spv_bits_mod(c, h2f_nan(c, hsrc[i]),
                                   (in->neg_hi >> i) & 1u,
                                   (in->neg >> i) & 1u, 0x80000000u);
        }
        raw[i] = spv_bits_mod(c, raw[i], (in->neg_hi >> i) & 1u,
                              (in->neg >> i) & 1u, 0x80000000u);
    }
    f = new_id(c);
    {
        uint32_t a = as_f(c, raw[0]), b = as_f(c, raw[1]);
        uint32_t d = as_f(c, raw[2]);

        EMIT(&c->body, OpExtInst, c->t_f32, f, c->glsl, GlslFma, a, b, d);
        EMIT(&c->dec, OpDecorate, f, DecNoContraction);
    }
    r = spv_omod(c, as_u(c, f), 0, in->clamp);
    r = sel(c, f32_is_nan(c, r), K(0x7fc00000u), r);
    for (i = 3; i-- > 0;) {
        uint32_t nan = f32_is_nan(c, raw[i]);
        uint32_t q = ((in->op_sel_hi >> i) & 1u) ? hsrc[i]
                     : or_u(c, raw[i], K(0x400000u));

        r = sel(c, nan, in->clamp ? K(0) : q, r);
    }
    if (in->alu != 0x20u) {
        uint32_t shift = in->alu == 0x22u ? 16u : 0u;
        uint32_t old = load(c, c->t_u32, vgpr_ptr(c, in->dst));
        uint32_t h = sel(c, f32_is_nan(c, r), f2h_nan(c, r), f2h(c, r));

        r = or_u(c, and_k(c, old, ~(0xffffu << shift)), shl_k(c, h, shift));
    }
    wr_v(c, in->dst, r);
    return true;
}

/* v_cmp_class from the exponent and mantissa of a f16 or f64. */
static uint32_t class_test(SpvCtx *c, uint32_t top, uint32_t mant,
                           uint32_t quiet, uint32_t neg, uint32_t zero_exp,
                           uint32_t mask)
{
    uint32_t nan_bit = sel(c, quiet, K(1), K(0));
    uint32_t inf_bit = sel(c, neg, K(2), K(9));
    uint32_t special = sel(c, mant, nan_bit, inf_bit);
    uint32_t tiny = sel(c, mant, sel(c, neg, K(4), K(7)),
                        sel(c, neg, K(5), K(6)));
    uint32_t finite = sel(c, zero_exp, tiny, sel(c, neg, K(3), K(8)));
    uint32_t bit = sel(c, top, special, finite);

    return nz(c, and_k(c, U2(OpShiftRightLogical, mask, bit), 1u));
}

/* cmp 1..6 on integers: LT, EQ, LE, GT, LG (not equal), GE. */
static uint32_t cmp64(SpvCtx *c, uint32_t cmp, const uint32_t a[2],
                      const uint32_t b[2])
{
    uint32_t hi_eq = B2(OpIEqual, a[1], b[1]);
    uint32_t eq = both(c, hi_eq, B2(OpIEqual, a[0], b[0]));
    uint32_t lt = either(c, B2(OpULessThan, a[1], b[1]),
                         both(c, hi_eq, B2(OpULessThan, a[0], b[0])));
    uint32_t le = either(c, lt, eq);

    switch (cmp) {
    case RDNA_C_LT: return lt;
    case RDNA_C_EQ: return eq;
    case RDNA_C_LE: return le;
    case RDNA_C_GT: return op1(c, OpLogicalNot, c->t_bool, le);
    case RDNA_C_LG: return op1(c, OpLogicalNot, c->t_bool, eq);
    case RDNA_C_GE: return op1(c, OpLogicalNot, c->t_bool, lt);
    default: return 0;
    }
}

/* A float predicate from the integer one, given whether an input is a NaN. */
static uint32_t float_cmp(SpvCtx *c, uint32_t cmp, uint32_t un, uint32_t base)
{
    uint32_t ordered = op1(c, OpLogicalNot, c->t_bool, un);

    if (cmp == RDNA_C_F) {
        return c->c_false;
    }
    if (cmp == RDNA_C_TRU) {
        return c->c_true;
    }
    if (cmp == RDNA_C_O) {
        return ordered;
    }
    if (cmp == RDNA_C_U) {
        return un;
    }
    return cmp > RDNA_C_U ? either(c, un, base) : both(c, ordered, base);
}

/* The integer predicate 1..6 a float one is built on. */
static uint32_t float_base(uint32_t cmp)
{
    return cmp > RDNA_C_U ? cmp - 8u : cmp >= RDNA_C_LT && cmp <= RDNA_C_GE
                                       ? cmp : RDNA_C_EQ;
}

static void rd_wide(SpvCtx *c, const RdnaInsn *in, unsigned i, uint32_t out[2])
{
    uint32_t code = in->src[i];

    if (in->cmp_type == RDNA_T_F64 && code >= 240u && code <= 248u) {
        static const uint32_t hi[9] = {
            0x3fe00000u, 0xbfe00000u, 0x3ff00000u, 0xbff00000u, 0x40000000u,
            0xc0000000u, 0x40100000u, 0xc0100000u, 0x3fc45f30u,
        };
        out[0] = K(code == 248u ? 0x6dc9c882u : 0);
        out[1] = K(hi[code - 240u]);
    } else if (in->cmp_type == RDNA_T_F64 && code == 255u) {
        out[0] = K(0);
        out[1] = K(in->lit);
    } else {
        out[0] = rd(c, code, in->lit);
        out[1] = rd_hi(c, code);
    }
}

static bool lower_vcmpx(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t type = in->cmp_type, a[2], b[2], res, bit, i;
    bool is_class = in->alu == RDNA_C_CLASS;
    bool is16 = type == RDNA_T_F16 || type == RDNA_T_I16 ||
                type == RDNA_T_U16;

    if (is16) {
        uint32_t s[2];

        for (i = 0; i < 2u; i++) {
            s[i] = rd(c, in->src[i], in->lit);
            if (in->dpp && i == 0u) {
                s[0] = spv_dpp_src0(c, in, s[0]);
                if (!s[0]) {
                    return false;
                }
            }
            if (in->sdwa) {
                s[i] = spv_sdwa_select(c, s[i], in->src_sel[i], in->sext[i]);
            }
            if (is_class && i == 1u) {
                continue;
            }
            s[i] = spv_src16(c, in->src[i], s[i], (in->op_sel >> i) & 1u);
            if (type == RDNA_T_F16) {
                s[i] = spv_bits_mod(c, s[i],
                    ((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true),
                    ((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false),
                    0x8000u);
            }
        }
        if (is_class) {
            uint32_t exp = and_k(c, s[0], 0x7c00u);

            res = class_test(c, B2(OpIEqual, exp, K(0x7c00u)),
                             nz(c, and_k(c, s[0], 0x3ffu)),
                             nz(c, and_k(c, s[0], 0x200u)),
                             nz(c, and_k(c, s[0], 0x8000u)),
                             B2(OpIEqual, exp, K(0)), s[1]);
        } else if (type == RDNA_T_F16) {
            uint32_t un = either(c, f16_is_nan(c, s[0]), f16_is_nan(c, s[1]));
            uint32_t k[2];

            /* signed magnitudes: -0 equals +0 */
            for (i = 0; i < 2u; i++) {
                uint32_t mag = and_k(c, s[i], 0x7fffu);
                k[i] = sel(c, nz(c, and_k(c, s[i], 0x8000u)),
                           U2(OpISub, K(0), mag), mag);
            }
            res = float_cmp(c, in->alu, un,
                            compare(c, float_base(in->alu), RDNA_T_I32,
                                    k[0], k[1]));
        } else {
            bool sign = type == RDNA_T_I16;

            res = compare(c, in->alu, sign ? RDNA_T_I32 : RDNA_T_U32,
                          sign ? sext16(c, s[0]) : s[0],
                          sign ? sext16(c, s[1]) : s[1]);
        }
    } else {
        if (in->dpp || in->sdwa) {
            return reject(c, "64-bit vector compare with DPP or SDWA");
        }
        rd_wide(c, in, 0, a);
        if (is_class) {
            uint32_t exp = and_k(c, a[1], 0x7ff00000u), mant;

            if (in->neg & 1u || in->abs & 1u) {
                a[1] = spv_bits_mod(c, a[1], in->abs & 1u, in->neg & 1u,
                                    0x80000000u);
            }
            mant = nz(c, or_u(c, and_k(c, a[1], 0xfffffu), a[0]));
            res = class_test(c, B2(OpIEqual, exp, K(0x7ff00000u)), mant,
                             nz(c, and_k(c, a[1], 0x80000u)),
                             nz(c, and_k(c, a[1], 0x80000000u)),
                             B2(OpIEqual, exp, K(0)),
                             rd(c, in->src[1], in->lit));
        } else {
            uint32_t base = in->alu, un = 0;

            rd_wide(c, in, 1, b);
            if (type == RDNA_T_F64) {
                uint32_t *v[2] = { a, b };

                un = c->c_false;
                for (i = 0; i < 2u; i++) {
                    uint32_t *p = v[i], mag, nan, neg, lo0;

                    p[1] = spv_bits_mod(c, p[1], (in->abs >> i) & 1u,
                                        (in->neg >> i) & 1u, 0x80000000u);
                    mag = and_k(c, p[1], 0x7fffffffu);
                    lo0 = B2(OpIEqual, p[0], K(0));
                    nan = either(c, B2(OpUGreaterThan, mag, K(0x7ff00000u)),
                                 both(c, B2(OpIEqual, mag, K(0x7ff00000u)),
                                      nz(c, p[0])));
                    un = either(c, un, nan);
                    /* two's complement of the magnitude, then biased */
                    neg = nz(c, and_k(c, p[1], 0x80000000u));
                    p[1] = sel(c, neg,
                               U2(OpIAdd, op1(c, OpNot, c->t_u32, mag),
                                  from_bool(c, lo0)), mag);
                    p[1] = U2(OpBitwiseXor, p[1], K(0x80000000u));
                    p[0] = sel(c, neg, U2(OpISub, K(0), p[0]), p[0]);
                }
                base = float_base(in->alu);
            } else if (type == RDNA_T_I64) {
                a[1] = U2(OpBitwiseXor, a[1], K(0x80000000u));
                b[1] = U2(OpBitwiseXor, b[1], K(0x80000000u));
            }
            if (type == RDNA_T_F64) {
                res = float_cmp(c, in->alu, un, cmp64(c, base, a, b));
            } else if (in->alu == RDNA_C_F) {
                res = c->c_false;
            } else if (in->alu == RDNA_C_TRU) {
                res = c->c_true;
            } else {
                res = cmp64(c, base, a, b);
            }
        }
    }
    if (!res) {
        return reject(c, "vector compare predicate");
    }
    bit = U2(OpBitwiseAnd, from_bool(c, res),
             load(c, c->t_u32, c->v_exec));
    wr_wave_mask(c, in->cmpx ? 126 : in->sdst, bit);
    return true;
}

static bool lower_valu(SpvCtx *c, const RdnaInsn *in)
{
    bool fin = rdna_alu_float_in(in->alu);
    uint32_t src[3], res, flag = 0, cin, i, xop = rdna_valu_xop(in);

    if (xop) {
        return lower_valux(c, in, xop);     /* f16 conversions */
    }

    if ((in->alu == RDNA_A_MAD_U64 || in->alu == RDNA_A_MAD_I64) &&
        !in->dpp && !in->sdwa && !in->clamp) {
        bool sign = in->alu == RDNA_A_MAD_I64;
        uint32_t a = rd(c, in->src[0], in->lit);
        uint32_t b = rd(c, in->src[1], in->lit);
        uint32_t c_lo = rd(c, in->src[2], in->lit);
        uint32_t c_hi = rd_hi(c, in->src[2]);
        uint32_t pair = op2(c, sign ? OpSMulExtended : OpUMulExtended,
                            c->t_pair, a, b);
        uint32_t p_lo = extract(c, c->t_u32, pair, 0);
        uint32_t p_hi = extract(c, c->t_u32, pair, 1);
        uint32_t s_lo = U2(OpIAdd, p_lo, c_lo);
        uint32_t c0 = from_bool(c, B2(OpULessThan, s_lo, p_lo));
        uint32_t s_hi1 = U2(OpIAdd, p_hi, c_hi);
        uint32_t c1 = from_bool(c, B2(OpULessThan, s_hi1, p_hi));
        uint32_t s_hi = U2(OpIAdd, s_hi1, c0);
        uint32_t c2 = from_bool(c, B2(OpULessThan, s_hi, s_hi1));
        /* as the interpreter, the signed form reports no carry */
        uint32_t carry = sign ? K(0) : U2(OpBitwiseOr, c1, c2);

        wr_v(c, in->dst, s_lo);
        wr_v(c, in->dst + 1u, s_hi);
        if (in->writes_carry) {
            wr_wave_mask(c, in->sdst,
                 U2(OpBitwiseAnd, carry, load(c, c->t_u32, c->v_exec)));
        }
        return true;
    }
    if (in->dst_wide && !in->dpp && !in->sdwa && !in->clamp &&
        (in->alu == RDNA_A_LSHL || in->alu == RDNA_A_LSHR ||
         in->alu == RDNA_A_ASHR)) {
        W2 v = w2(rd(c, in->src[0], in->lit), rd_hi(c, in->src[0]));
        uint32_t n = U2(OpBitwiseAnd, rd(c, in->src[1], in->lit), K(63));

        v = in->alu == RDNA_A_LSHL ? w2_shl(c, v, n)
            : in->alu == RDNA_A_LSHR ? w2_shr(c, v, n) : w2_ashr(c, v, n);
        wr_v(c, in->dst, v.lo);
        wr_v(c, in->dst + 1u, v.hi);
        return true;
    }
    if (in->dst_wide || in->src_wide) {
        return reject(c, "64-bit vector ALU");
    }
    cin = in->reads_cin
          ? U2(OpBitwiseAnd, rd(c, in->src[2], in->lit), K(1)) : K(0);
    if (c->wave64 && in->reads_cin) {
        cin = wave_bit(c, rd(c, in->src[2], in->lit), rd_hi(c, in->src[2]));
    }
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
    if (in->dpp && in->alu == RDNA_A_MOV && !(in->w[1] & (1u << 18))) {
        /* Quad exchanges execute in every host lane. Apply the same
         * permutation to guest EXEC to honor FI and BOUND_CTRL. */
        uint32_t valid = spv_dpp_src0(c, in, load(c, c->t_u32, c->v_exec));
        uint32_t missing = (in->w[1] & (1u << 19))
                           ? apply_fmod(c, K(0), in, 0)
                           : load(c, c->t_u32, vgpr_ptr(c, in->dst));
        res = sel(c, nz(c, valid), res, missing);
    }
    wr_v(c, in->dst, res);
    if (in->writes_carry) {
        if (!flag) {
            return reject(c, "carry-out operation");
        }
        wr_wave_mask(c, in->sdst,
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
    if (in->alu == RDNA_C_CLASS && in->cmp_type == RDNA_T_F32) {
        /* Classify the original bits, including signed zeros and sNaNs. */
        uint32_t exp = and_k(c, src[0], 0x7f800000u);

        res = class_test(c, B2(OpIEqual, exp, K(0x7f800000u)),
                         nz(c, and_k(c, src[0], 0x007fffffu)),
                         nz(c, and_k(c, src[0], 0x00400000u)),
                         nz(c, and_k(c, src[0], 0x80000000u)),
                         B2(OpIEqual, exp, K(0)), src[1]);
    } else {
        res = compare(c, in->alu, in->cmp_type, src[0], src[1]);
    }
    if (!res) {
        return reject(c, "vector compare predicate");
    }
    bit = U2(OpBitwiseAnd, from_bool(c, res),
             load(c, c->t_u32, c->v_exec));
    wr_wave_mask(c, in->cmpx ? 126 : in->sdst, bit);
    return true;
}

/* ------------------------------------------------------------- descriptors */

/* The narrowest guard that holds wherever `a` or `b` does. */
static uint8_t guard_common(const RdnaSpirvModule *m, uint8_t a, uint8_t b)
{
    while (a != b) {                    /* a parent has a lower index */
        if (a > b) {
            a = m->guard[a].parent;
        } else {
            b = m->guard[b].parent;
        }
    }
    return a;
}

/*
 * Is a node known without a read that nothing else needs? A guard must not
 * bring new reads of guest memory.
 */
static bool guard_node_ok(const RdnaSpirvModule *m, uint32_t i, uint32_t depth)
{
    const RdnaSpirvNode *n;

    if (i == RDNA_SPIRV_NO_NODE) {
        return true;
    }
    if (i >= m->nnodes || depth > 8u) {
        return false;
    }
    n = &m->nodes[i];
    switch (n->kind) {
    case RDNA_NODE_USER:
    case RDNA_NODE_CONST:
    case RDNA_NODE_PC:
        return true;
    case RDNA_NODE_ADD:
        return guard_node_ok(m, n->lo, depth + 1u);
    case RDNA_NODE_LOAD:                /* the host reads these anyway */
    case RDNA_NODE_ADDC:
        return guard_node_ok(m, n->lo, depth + 1u) &&
               guard_node_ok(m, n->hi, depth + 1u);
    case RDNA_NODE_ALU:
    case RDNA_NODE_ALU64:
    case RDNA_NODE_ALU64_HI:
    case RDNA_NODE_CMP:
    case RDNA_NODE_SELECT:
        return guard_node_ok(m, n->lo, depth + 1u) &&
               guard_node_ok(m, n->hi, depth + 1u) &&
               guard_node_ok(m, n->x, depth + 1u);
    default:
        return false;
    }
}

/* What holds after a branch in the current block that depends on SCC. */
static uint8_t guard_add(SpvCtx *c, bool want)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t i;

    if (c->scc_node < 0 || !guard_node_ok(m, (uint32_t)c->scc_node, 0)) {
        return c->guard;
    }
    for (i = 1; i < m->nguards; i++) {
        if (m->guard[i].node == c->scc_node && m->guard[i].want == want &&
            m->guard[i].parent == c->guard) {
            return (uint8_t)i;
        }
    }
    m->nguards = MAX(1u, m->nguards);
    if (m->nguards == RDNA_SPIRV_MAX_GUARDS) {
        return c->guard;
    }
    m->guard[m->nguards] = (RdnaSpirvGuard){
        .node = (uint16_t)c->scc_node, .parent = c->guard, .want = want,
    };
    return (uint8_t)m->nguards++;
}

static bool node_reads(uint8_t kind)
{
    return kind == RDNA_NODE_LOAD || kind == RDNA_NODE_LOADX ||
           kind == RDNA_NODE_BUFLOAD || kind == RDNA_NODE_BUFLOADX;
}

static int node_add_x(SpvCtx *c, uint8_t kind, uint16_t lo, uint16_t hi,
                      uint16_t x, uint32_t value, bool fail_on_full)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t i;

    for (i = 0; i < m->nnodes; i++) {
        RdnaSpirvNode *n = &m->nodes[i];
        if (n->kind == kind && n->lo == lo && n->hi == hi && n->x == x &&
            n->value == value) {
            n->guard = guard_common(m, n->guard, c->guard);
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
        .guard = node_reads(kind) ? c->guard : 0,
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

    /* S_BITSET{0,1}_B32 reads the old destination as operand 2. Capture
     * it before wr_s invalidates the register. A descriptor can be resolved
     * only if both the index and the unmodified dword are bind-time values. */
    if (!wide && !in->dst_wide && in->src2_is_dst && in->nsrc == 1 &&
        (in->alu == RDNA_A_BITSET0 || in->alu == RDNA_A_BITSET1) &&
        is_sgpr_code(in->dst)) {
        int old = origin_of(c, in->dst);
        int bit = operand_node(c, in->src[0], in->lit);

        if (old >= 0 && bit >= 0) {
            out[0] = computed_node(c, RDNA_NODE_ALU, bit,
                                   RDNA_SPIRV_NO_NODE, old, in->alu);
        }
        return;
    }
    if (!in->nsrc || in->nsrc > 3u || in->src2_is_dst || in->saveexec ||
        !is_sgpr_code(in->dst)) {
        return;
    }
    if (in->alu == RDNA_A_ADDC && !wide && in->nsrc == 2 &&
        c->add_sum >= 0) {
        const RdnaSpirvNode *sum = &c->mod->nodes[c->add_sum];
        int a = operand_node(c, in->src[0], in->lit);
        int b = operand_node(c, in->src[1], in->lit);

        /* ADD_U32 carries iff the wrapped result is below its first
         * original operand, including when ADD overwrote that register. */
        if (a >= 0 && b >= 0) {
            int carry = computed_node(c, RDNA_NODE_CMP, c->add_sum, sum->lo,
                                      RDNA_SPIRV_NO_NODE,
                                      RDNA_C_LT | (RDNA_T_U32 << 8));

            if (carry >= 0) {
                out[0] = computed_node(c, RDNA_NODE_ALU, a, b, carry,
                                       RDNA_A_ADD3);
            }
        }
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

/*
 * What an image or a typed buffer is made of keeps being read: a descriptor
 * of zeros is not one that every kind of them takes.
 */
static void unguard_formats(RdnaSpirvModule *m)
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
        const RdnaSpirvBuffer *b = &m->buffers[i];

        if (b->typed || b->typed_store || b->image) {
            for (k = 0; k < 4u; k++) {
                LIVE(b->node[k]);
                if (b->image) {
                    LIVE(b->image_node[k]);
                }
            }
            LIVE(b->soffset);
        }
    }
    for (i = 0; i < m->nimages; i++) {
        for (k = 0; k < 8u; k++) {
            LIVE(m->images[i].tnode[k]);
        }
        for (k = 0; m->images[i].has_sampler && k < 4u; k++) {
            LIVE(m->images[i].snode[k]);
        }
    }
    for (i = m->nnodes; i-- > 0;) {
        RdnaSpirvNode *n = &m->nodes[i];

        if (!live[i] || n->kind == RDNA_NODE_USER ||
            n->kind == RDNA_NODE_CONST || n->kind == RDNA_NODE_PC ||
            n->kind == RDNA_NODE_PICK) {
            continue;
        }
        n->guard = 0;
        if (n->kind == RDNA_NODE_BUFLOAD || n->kind == RDNA_NODE_BUFLOADX) {
            for (k = 0; k < 4u; k++) {
                LIVE(m->buffers[n->lo].node[k]);
            }
        } else {
            LIVE(n->lo);
            if (n->kind != RDNA_NODE_ADD) {
                LIVE(n->hi);
            }
        }
        if (n->kind != RDNA_NODE_ADD && n->kind != RDNA_NODE_ADDC &&
            n->kind != RDNA_NODE_LOAD && n->kind != RDNA_NODE_BUFLOAD) {
            LIVE(n->x);
        }
    }
#undef LIVE
}

/* Does a descriptor or a bind-time load depend on a buffer the shader writes? */
static bool bufload_from_written(RdnaSpirvModule *m)
{
    bool live[RDNA_SPIRV_MAX_NODES] = { false };
    uint32_t i, k, hosts = m->data_loads;

#define LIVE(n) do {                                                    \
        uint32_t n_ = (n);                                              \
        if (n_ < m->nnodes) {                                           \
            live[n_] = true;                                            \
        }                                                               \
    } while (0)
    for (i = 0; i < m->nbuffers; i++) {
        for (k = 0; !m->buffers[i].pages &&
                    k < (m->buffers[i].raw_ptr ? 2u : 4u); k++) {
            LIVE(m->buffers[i].node[k]);
        }
        for (k = m->buffers[i].ptr_guard; k; k = m->guard[k].parent) {
            LIVE(m->guard[k].node);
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
    if (m->fill_dwords) {
        LIVE(m->fill_node);
    }
    m->data_loads = 0;
    /* A node only refers to nodes before it. */
    for (i = m->nnodes; i-- > 0;) {
        const RdnaSpirvNode *n = &m->nodes[i];

        if (n->kind == RDNA_NODE_LOAD && n->smem) {
            m->data_loads |= 1u << (n->smem - 1u);
            hosts |= live[i] ? 1u << (n->smem - 1u) : 0;
        }

        for (k = n->guard; k && (live[i] || n->kind == RDNA_NODE_LOAD ||
                                 n->kind == RDNA_NODE_LOADX);
             k = m->guard[k].parent) {
            LIVE(m->guard[k].node);
        }
        switch (n->kind) {
        case RDNA_NODE_USER:
        case RDNA_NODE_CONST:
        case RDNA_NODE_PC:
        case RDNA_NODE_PICK:
            break;
        case RDNA_NODE_BUFLOAD:
            if (!live[i]) {
                /* As below: only the shader itself uses it. */
                m->nodes[i] = (RdnaSpirvNode){
                    .kind = RDNA_NODE_CONST, .x = RDNA_SPIRV_NO_NODE,
                };
                break;
            }
            if (m->buffers[n->lo].written) {
                return true;
            }
            break;
        case RDNA_NODE_BUFLOADX:
            if (!live[i]) {
                /* The shader reads the buffer itself: spare the host this. */
                m->nodes[i] = (RdnaSpirvNode){
                    .kind = RDNA_NODE_CONST, .x = RDNA_SPIRV_NO_NODE,
                };
                break;
            }
            if (m->buffers[n->lo].written) {
                return true;
            }
            for (k = 0; k < 4u; k++) {
                LIVE(m->buffers[n->lo].node[k]);
            }
            LIVE(n->x);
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
    m->data_loads &= ~hosts;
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
    b->store_any = b->store_index = false;
    b->store_lo = b->store_hi = 0;
    b->image = false;
    b->loaded = false;
    c->v_buffer[m->nbuffers] = new_id(c);
    decorate(c, c->v_buffer[m->nbuffers], DecSet, c->opt->set);
    decorate(c, c->v_buffer[m->nbuffers], DecBinding,
             RDNA_SPIRV_BIND_BUFFER + m->nbuffers);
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
    declare_var(&c->types, c->t_ptr_ssbo, c->v_buffer[m->nbuffers],
                ScStorageBuffer);
    return (int)m->nbuffers++;
}

/* `bytes` from a pointer on, as a buffer of its own. */
static int claim_ptr_bytes(SpvCtx *c, uint16_t lo, uint16_t hi, uint32_t bytes)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t i, k;
    int slot;

    for (i = 0; i < m->nbuffers; i++) {
        RdnaSpirvBuffer *b = &m->buffers[i];

        if (b->ptr_bytes && b->node[0] == lo && b->node[1] == hi) {
            b->ptr_bytes = MAX(b->ptr_bytes, bytes);
            b->ptr_guard = guard_common(m, b->ptr_guard, c->guard);
            return (int)i;
        }
    }
    /* As another program's pointer, but for what the host makes of it. */
    for (i = 0; i < m->nbuffers; i++) {
        if (m->buffers[i].raw_ptr && m->buffers[i].node[0] == lo &&
            m->buffers[i].node[1] == hi) {
            return reject(c, "pointer is both a window and a buffer"), -1;
        }
    }
    slot = claim_ptr_buffer(c, lo, hi);
    if (slot >= 0) {
        m->buffers[slot].raw_ptr = false;
        m->buffers[slot].ptr_bytes = bytes;
        m->buffers[slot].ptr_guard = c->guard;
        for (k = 2; k < 4u; k++) {
            m->buffers[slot].node[k] = RDNA_SPIRV_NO_NODE;
        }
    }
    return slot;
}

static int declare_image(SpvCtx *c, const RdnaInsn *in, RdnaSpirvImage img);

/* Whether the host knows the `n` SGPRs of a descriptor before the draw. */
static bool descriptor_known(SpvCtx *c, uint32_t sgpr, uint32_t n)
{
    while (n && origin_of(c, sgpr + n - 1u) >= 0) {
        n--;
    }
    return !n;
}

static int claim_image(SpvCtx *c, const RdnaInsn *in, uint32_t view)
{
    RdnaSpirvModule *m = c->mod;
    RdnaSpirvImage img = {
        .has_sampler = in->img_sample || in->img_gather, .view = view,
    };
    /*
     * Opcode 0xa0 (see decode_mimg): the last sampler dword is a mask of quads
     * shifted above the border colour index. Without it the border is black.
     */
    bool quad_word = in->op == 0xa0u && origin_of(c, in->ssamp + 3u) < 0;
    uint32_t i;

    if (c->pick) {
        c->sampled = (int)c->pick - 1;
        return c->sampled;
    }
    if (!descriptor_nodes(c, in->srsrc, 8, img.tnode) ||
        (img.has_sampler &&
         !descriptor_nodes(c, in->ssamp, quad_word ? 3 : 4, img.snode))) {
        return -1;
    }
    if (quad_word) {
        int zero = node_add(c, RDNA_NODE_CONST, 0, 0, 0);

        if (zero < 0) {
            return -1;
        }
        img.snode[3] = (uint16_t)zero;
    }
    for (i = 0; i < m->nimages; i++) {
        const RdnaSpirvImage *o = &m->images[i];
        if (o->has_sampler == img.has_sampler && o->view == img.view &&
            !memcmp(o->tnode, img.tnode, sizeof(img.tnode)) &&
            !memcmp(o->snode, img.snode, sizeof(img.snode))) {
            c->sampled = (int)i;
            return (int)i;
        }
    }
    return declare_image(c, in, img);
}

static int declare_image(SpvCtx *c, const RdnaInsn *in, RdnaSpirvImage img)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t view = img.view;

    if (m->nimages == RDNA_SPIRV_MAX_IMAGES) {
        reject(c, "too many image resources");
        return -1;
    }
    if (rdna_spirv_uint_images(c->opt) >> m->nimages & 1u) {
        if ((view != RDNA_VIEW_2D &&
             ((view != RDNA_VIEW_3D && view != RDNA_VIEW_2D_ARRAY) ||
              img.has_sampler)) ||
            (img.has_sampler ? (in->img_compare || in->d16)
                             : in->mem_op != RDNA_M_LOAD)) {
            reject(c, "unsupported integer image operation");
            return -1;
        }
        img.uint_fetch = true;
        view += RDNA_VIEW_COUNT;
    }
    if (!c->t_image[view]) {
        uint32_t dim = img.view == RDNA_VIEW_3D ? 2u /* 3D */ : 1u /* 2D */;
        uint32_t arrayed = img.view == RDNA_VIEW_2D_ARRAY ||
                           img.view == RDNA_VIEW_2DMS_ARRAY;
        uint32_t ms = img.view == RDNA_VIEW_2DMS ||
                      img.view == RDNA_VIEW_2DMS_ARRAY;

        c->t_image[view] = new_id(c);
        c->t_sampled[view] = new_id(c);
        EMIT(&c->types, OpTypeImage, c->t_image[view],
             img.uint_fetch ? c->t_u32 : c->t_f32, dim, 0,
             arrayed, ms, 1, 0);
        EMIT(&c->types, OpTypeSampledImage, c->t_sampled[view],
             c->t_image[view]);
        c->t_ptr_image[view] = pointer_type(c, ScUniformConstant,
                                            c->t_sampled[view]);
    }
    m->images[m->nimages] = img;
    c->v_image[m->nimages] = new_id(c);
    decorate(c, c->v_image[m->nimages], DecSet, c->opt->set);
    decorate(c, c->v_image[m->nimages], DecBinding,
             RDNA_SPIRV_BIND_IMAGE + m->nimages);
    declare_var(&c->types, c->t_ptr_image[view], c->v_image[m->nimages],
                ScUniformConstant);
    c->sampled = (int)m->nimages;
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

static void status_or(SpvCtx *c, uint32_t bad);

/* The status word is declared by the first use: SPIR-V types come first. */
static void need_status(SpvCtx *c)
{
    if (!c->v_status) {
        c->v_status = new_id(c);
        decorate(c, c->v_status, DecSet, c->opt->set);
        decorate(c, c->v_status, DecBinding, RDNA_SPIRV_BIND_STATUS);
        declare_var(&c->types, c->t_ptr_ssbo, c->v_status, ScStorageBuffer);
    }
}

static int claim_pages(SpvCtx *c)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t i;

    for (i = 0; i < m->nbuffers; i++) {
        if (m->buffers[i].pages) {
            return (int)i;
        }
    }
    if (m->nbuffers == RDNA_SPIRV_MAX_BUFFERS) {
        reject(c, "too many buffer resources");
        return -1;
    }
    need_status(c);
    m->uses_pages = true;
    memset(&m->buffers[m->nbuffers], 0, sizeof(m->buffers[0]));
    for (i = 0; i < 4u; i++) {
        m->buffers[m->nbuffers].node[i] = RDNA_SPIRV_NO_NODE;
    }
    m->buffers[m->nbuffers].soffset = RDNA_SPIRV_NO_NODE;
    m->buffers[m->nbuffers].pages = true;
    c->v_buffer[m->nbuffers] = new_id(c);
    decorate(c, c->v_buffer[m->nbuffers], DecSet, c->opt->set);
    decorate(c, c->v_buffer[m->nbuffers], DecBinding,
             RDNA_SPIRV_BIND_BUFFER + m->nbuffers);
    declare_var(&c->types, c->t_ptr_ssbo, c->v_buffer[m->nbuffers],
                ScStorageBuffer);
    return (int)m->nbuffers++;
}

/*
 * Where in the buffer the copy of the dword at guest address hi:lo is; 0, and
 * *ok false, when there is none. `live`: a lane needs it. A scalar load runs
 * without a live lane too, perhaps with a pointer nobody filled in: then a
 * missing page is only noted. The windows of FLAT into LDS and private memory
 * are no guest addresses either. Where no address can be (bits 63..47 differ)
 * a load finds 0, and there is nothing for the host to add.
 */
static uint32_t page_find(SpvCtx *c, int slot, uint32_t lo, uint32_t hi,
                          uint32_t live, bool scalar, uint32_t *ok)
{
    uint32_t page = or_u(c, shr_k(c, lo, 12), shl_k(c, hi, 20));
    /* 44 bits of address, and the byte offset within the dword */
    uint32_t sane = b_and(c, B2(OpULessThan, hi, K(0x1000)),
                          B2(OpIEqual, and_k(c, lo, 3), K(0)));
    uint32_t h[2], hit[2], at[2], i, found, word, merge, log;

    for (i = 0; i < 2u; i++) {
        h[i] = shr_k(c, U2(OpIMul, page, K(i ? 0x85ebca77u : 0x9e3779b1u)),
                     32u - RDNA_SPIRV_PAGES_BITS);
        at[i] = shl_k(c, h[i], 1);
        hit[i] = B2(OpIEqual, page,
                    load(c, c->t_u32, buffer_word(c, slot, at[i])));
    }
    found = b_and(c, sane, b_or(c, hit[0], hit[1]));
    word = load(c, c->t_u32,
                buffer_word(c, slot, U2(OpIAdd, sel(c, hit[0], at[0], at[1]),
                                        K(1))));
    word = U2(OpIAdd, shl_k(c, word, 10), and_k(c, shr_k(c, lo, 2), 1023));
    word = U2(OpIAdd, word, K(2u * RDNA_SPIRV_PAGES_SLOTS));
    log = b_and(c, sane, b_not(c, found));
    merge = begin_if(c, scalar ? log : b_and(c, log, live));
    {
        uint32_t ptr = new_id(c);

        EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, ptr, c->v_status,
             K(0), U2(OpIAdd, and_k(c, h[0], RDNA_SPIRV_PAGES_LOGGED - 1u),
                      K(RDNA_SPIRV_PAGES_LOG)));
        store(c, ptr, U2(OpIAdd, page, K(1)));
    }
    end_if(c, merge);
    status_or(c, b_and(c, b_and(c, live, b_not(c, found)),
                       B2(OpULessThan, U2(OpIAdd, hi, K(0x8000)),
                          K(0x10000))));
    *ok = found;
    return sel(c, found, word, K(0));
}

/* hi:lo + a 32-bit value, zero extended, or a constant, sign extended */
static void add_address(SpvCtx *c, uint32_t *lo, uint32_t *hi, uint32_t v,
                        int32_t k)
{
    uint32_t sum = U2(OpIAdd, *lo, v);

    *hi = U2(OpIAdd, *hi, sel(c, B2(OpULessThan, sum, v), K(1), K(0)));
    *lo = sum;
    if (k) {
        sum = U2(OpIAdd, *lo, K((uint32_t)k));
        *hi = U2(OpIAdd, *hi, sel(c, B2(OpULessThan, sum, *lo), K(1), K(0)));
        *hi = U2(OpIAdd, *hi, K(k < 0 ? UINT32_MAX : 0));
        *lo = sum;
    }
}

/* `n` dwords from guest address hi:lo on, 0 where there is no page. */
static void page_words(SpvCtx *c, int slot, uint32_t lo, uint32_t hi,
                       uint32_t n, uint32_t live, bool scalar, uint32_t *v)
{
    uint32_t ok[2], at[2] = { 0 }, left = 0, i;

    at[0] = page_find(c, slot, lo, hi, live, scalar, &ok[0]);
    if (n > 1u) {                       /* they may end on the next page */
        add_address(c, &lo, &hi, K((n - 1u) * 4u), 0);
        at[1] = page_find(c, slot, lo, hi, live, scalar, &ok[1]);
        left = and_k(c, shr_k(c, lo, 2), 1023);
    }
    for (i = 0; i < n; i++) {
        uint32_t here = at[0], good = ok[0];

        if (i) {                        /* is it on the page of the last? */
            uint32_t same = B2(OpUGreaterThanEqual, left, K(n - 1u - i));

            good = op3(c, OpSelect, c->t_bool, same, ok[1], ok[0]);
            here = sel(c, same, U2(OpISub, at[1], K(n - 1u - i)),
                       U2(OpIAdd, at[0], K(i)));
            here = sel(c, good, here, K(0));
        }
        v[i] = sel(c, good, load(c, c->t_u32, buffer_word(c, slot, here)),
                   K(0));
    }
}

/* S_LOAD_DWORD through a pointer that is only known while the program runs */
static bool lower_smem_pages(SpvCtx *c, const RdnaInsn *in)
{
    int slot = claim_pages(c);
    uint32_t lo, hi, live, i, v[16];

    if (slot < 0) {
        return false;
    }
    assert(in->count <= ARRAY_SIZE(v));
    lo = rd(c, in->sbase, 0);
    hi = rd(c, in->sbase + 1u, 0);
    add_address(c, &lo, &hi,
                in->soffset == 125u ? K(0) : rd(c, in->soffset, 0),
                in->offset);
    lo = and_k(c, lo, ~3u);
    live = exec_bool(c);
    page_words(c, slot, lo, hi, in->count, live, true, v);
    for (i = 0; i < in->count; i++) {
        wr_s(c, in->dst + i, v[i]);
    }
    return true;
}

#define PTR_BYTES_MAX 4096u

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

            if (c->stage == PROSPERO_STAGE_CS || c->stage == PROSPERO_STAGE_PS) {
                return lower_smem_pages(c, in);
            }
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
            c->mod->buffers[slot].quiet = true;
            off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, in->soffset, 0));
            off = U2(OpBitwiseAnd, off, K(~3u));
            for (i = 0; i < in->count; i++) {
                uint32_t ok, ptr;
                ptr = buffer_ptr(c, slot, U2(OpIAdd, off, K(i * 4u)), &ok);
                wr_s(c, in->dst + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
            }
            return true;
        }
        off = (uint32_t)in->offset + soff;
        bool fits = c->stage == PROSPERO_STAGE_CS && off <= PTR_BYTES_MAX &&
                    off + in->count * 4u <= PTR_BYTES_MAX && !(off & 3u) &&
                    c->nsmem < 32u;
        uint32_t smem = c->nsmem++;

        if (fits && c->opt->mrt_mask & 1u << smem) {
            int slot = claim_ptr_bytes(c, (uint16_t)lo, (uint16_t)hi,
                                       off + in->count * 4u);

            if (slot < 0) {
                return false;
            }
            for (i = 0; i < in->count; i++) {
                uint32_t ok, ptr = buffer_ptr(c, slot, K(off + i * 4u), &ok);

                wr_s(c, in->dst + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
            }
            return true;
        }
        for (i = 0; i < in->count; i++) {
            uint32_t had = c->mod->nnodes;
            int n = node_add(c, RDNA_NODE_LOAD, (uint16_t)lo, (uint16_t)hi,
                             off + i * 4u);
            if (n < 0 || in->dst + i >= 128u) {
                return reject(c, "pointer load destination");
            }
            /*
             * One that two instructions load is left to the host: until the
             * end, data_loads has those that are.
             */
            if (fits && (uint32_t)n == had) {
                c->mod->nodes[n].smem = smem + 1u;
            } else {
                c->mod->data_loads |= fits ? 1u << smem : 0;
                c->mod->data_loads |= c->mod->nodes[n].smem
                                      ? 1u << (c->mod->nodes[n].smem - 1u) : 0;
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
        /* An index another table gives, as materials pick their textures.
         * Before wr_s: the offset may be overwritten by the result. */
        int x = const_off || c->mod->buffers[slot].written
                ? ORIGIN_NONE : operand_node(c, in->soffset, 0);

        off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, in->soffset, 0));
        off = U2(OpBitwiseAnd, off, K(~3u));
        for (i = 0; i < in->count; i++) {
            uint32_t ok, ptr;
            ptr = buffer_ptr(c, slot, U2(OpIAdd, off, K(i * 4u)), &ok);
            wr_s(c, in->dst + i, sel(c, ok, load(c, c->t_u32, ptr), K(0)));
            if (x >= 0 && is_sgpr_code(in->dst + i)) {
                c->origin[in->dst + i] = (int16_t)computed_node(
                    c, RDNA_NODE_BUFLOADX, slot, 0, x,
                    (uint32_t)in->offset + i * 4u);
            }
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
 * from the live V# (MUBUF) exactly as the interpreter applies it: a load returns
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
    /* XYZW where the instruction brings the format: see lower_packed_offen() */
    word3 = in->enc == RDNA_ENC_MTBUF ? K(0xfac)
            : load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 3u));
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

/* f32 "a < b" from the bits, denormals kept (the host may flush them). */
static uint32_t spv_f32_lt(SpvCtx *c, uint32_t a, uint32_t b)
{
    uint32_t ma = U2(OpBitwiseAnd, a, K(0x7fffffffu));
    uint32_t mb = U2(OpBitwiseAnd, b, K(0x7fffffffu));
    uint32_t inf = K(0x7f800000u);
    /* sign and magnitude to two's complement: both zeros become 0 */
    uint32_t ka = sel(c, B2(OpSLessThan, a, K(0)), U2(OpISub, K(0), ma), ma);
    uint32_t kb = sel(c, B2(OpSLessThan, b, K(0)), U2(OpISub, K(0), mb), mb);

    return b_and(c, B2(OpSLessThan, ka, kb),
                 b_not(c, b_or(c, B2(OpUGreaterThan, ma, inf),
                               B2(OpUGreaterThan, mb, inf))));
}

/* The new value of an atomic that has no SPIR-V instruction. */
static uint32_t atomic_next(SpvCtx *c, uint32_t alu, uint32_t old,
                            uint32_t src, uint32_t cmp)
{
    switch (alu) {
    case RDNA_A_RSUB:
        return U2(OpISub, src, old);
    case RDNA_A_CSUB:
        return sel(c, B2(OpUGreaterThanEqual, old, src),
                   U2(OpISub, old, src), K(0));
    case RDNA_A_INC:
        return sel(c, B2(OpUGreaterThanEqual, old, src), K(0),
                   U2(OpIAdd, old, K(1)));
    case RDNA_A_DEC:
        return sel(c, b_or(c, B2(OpIEqual, old, K(0)),
                           B2(OpUGreaterThan, old, src)),
                   src, U2(OpISub, old, K(1)));
    case RDNA_A_FCMPSWAP: {
        uint32_t ma = U2(OpBitwiseAnd, old, K(0x7fffffffu));
        uint32_t mb = U2(OpBitwiseAnd, cmp, K(0x7fffffffu));
        uint32_t eq = b_or(c, B2(OpIEqual, old, cmp),
                           B2(OpIEqual, U2(OpBitwiseOr, ma, mb), K(0)));

        eq = b_and(c, eq, B2(OpULessThanEqual, ma, K(0x7f800000u)));
        return sel(c, eq, src, old);
    }
    case RDNA_A_AFMIN:
        return sel(c, spv_f32_lt(c, src, old), src, old);
    case RDNA_A_AFMAX:
        return sel(c, spv_f32_lt(c, old, src), src, old);
    default:                    /* replace the bits `cmp` of a word */
        return U2(OpBitwiseOr,
                  U2(OpBitwiseAnd, old, op1(c, OpNot, c->t_u32, cmp)), src);
    }
}

/*
 * Apply one atomic to the word at `ptr` and return its old value.  An `alu`
 * of 0 replaces the bits in `cmp` with `src`.
 */
static uint32_t spv_atomic(SpvCtx *c, bool local, uint32_t ptr, uint32_t alu,
                           uint32_t src, uint32_t cmp)
{
    uint32_t scope = K(local ? 2 : 1), order = K(0) /* relaxed */;
    uint32_t op = 0, id, pre, head, body, cont, merge, first, prev, old, next;

    switch (alu) {
    case RDNA_A_SWAP: op = OpAtomicExchange; break;
    case RDNA_A_ADD: op = OpAtomicIAdd; break;
    case RDNA_A_SUB: op = OpAtomicISub; break;
    case RDNA_A_MIN_I: op = OpAtomicSMin; break;
    case RDNA_A_MIN_U: op = OpAtomicUMin; break;
    case RDNA_A_MAX_I: op = OpAtomicSMax; break;
    case RDNA_A_MAX_U: op = OpAtomicUMax; break;
    case RDNA_A_AND: op = OpAtomicAnd; break;
    case RDNA_A_OR: op = OpAtomicOr; break;
    case RDNA_A_XOR: op = OpAtomicXor; break;
    case RDNA_A_CMPSWAP:
        id = new_id(c);
        EMIT(&c->body, OpAtomicCompareExchange, c->t_u32, id, ptr, scope,
             order, order, src, cmp);
        return id;
    default:
        break;
    }
    if (op) {
        id = new_id(c);
        EMIT(&c->body, op, c->t_u32, id, ptr, scope, order, src);
        return id;
    }
    /* compare-and-swap until no other invocation was in between */
    pre = new_id(c);
    head = new_id(c);
    body = new_id(c);
    cont = new_id(c);
    merge = new_id(c);
    first = new_id(c);
    old = new_id(c);
    prev = new_id(c);
    EMIT(&c->body, OpBranch, pre);
    EMIT(&c->body, OpLabel, pre);
    EMIT(&c->body, OpAtomicLoad, c->t_u32, first, ptr, scope, order);
    EMIT(&c->body, OpBranch, head);
    EMIT(&c->body, OpLabel, head);
    EMIT(&c->body, OpPhi, c->t_u32, old, first, pre, prev, cont);
    EMIT(&c->body, OpLoopMerge, merge, cont, 0);
    EMIT(&c->body, OpBranch, body);
    EMIT(&c->body, OpLabel, body);
    next = atomic_next(c, alu, old, src, cmp);
    EMIT(&c->body, OpAtomicCompareExchange, c->t_u32, prev, ptr, scope, order,
         order, next, old);
    EMIT(&c->body, OpBranchConditional, B2(OpIEqual, prev, old), merge, cont);
    EMIT(&c->body, OpLabel, cont);
    EMIT(&c->body, OpBranch, head);
    EMIT(&c->body, OpLabel, merge);
    return old;
}

/* The pointer to the word holding byte `at`; word 0 when not `ok`. */
static uint32_t byte_word(SpvCtx *c, int slot, uint32_t at, uint32_t ok)
{
    return buffer_word(c, slot,
                       sel(c, ok, U2(OpShiftRightLogical, at, K(2)), K(0)));
}

/*
 * Untyped loads, stores and 32-bit atomics at byte `off` of a buffer, with the
 * register rules of lane_access() in the interpreter.  `ok` is the range check
 * of the whole access: outside it loads give 0 and nothing is written.
 */
static void lower_access(SpvCtx *c, const RdnaInsn *in, int slot,
                         uint32_t off, uint32_t ok, uint32_t vdata,
                         uint32_t vdst)
{
    uint32_t i, k, merge;

    if (in->mem_op == RDNA_M_ATOMIC) {
        uint32_t data = rd(c, 256u + (vdata & 255u), 0), cmp = K(0), old;

        if (in->alu == RDNA_A_CMPSWAP || in->alu == RDNA_A_FCMPSWAP) {
            cmp = rd(c, 256u + ((vdata + 1u) & 255u), 0);
        }
        if (in->glc) {
            /* an access out of range returns 0 */
            wr_v(c, vdst, sel(c, ok, load(c, c->t_u32, vgpr_ptr(c, vdst)),
                              K(0)));
        }
        merge = begin_if(c, b_and(c, ok, exec_bool(c)));
        old = spv_atomic(c, false, byte_word(c, slot, off, ok), in->alu, data, cmp);
        if (in->glc) {
            store(c, vgpr_ptr(c, vdst), old);
        }
        end_if(c, merge);
        return;
    }
    if (in->mem_op == RDNA_M_STORE) {
        uint32_t data[4];

        for (i = 0; i < in->count; i++) {
            data[i] = rd(c, 256u + ((vdata + i) & 255u), 0);
        }
        merge = begin_if(c, b_and(c, ok, exec_bool(c)));
        for (i = 0; i < in->count; i++) {
            uint32_t at = U2(OpIAdd, off, K(i * in->elem_bytes));

            if (in->elem_bytes == 4u) {
                store(c, byte_word(c, slot, at, ok), data[i]);
                continue;
            }
            /* a byte at a time: its neighbours may be other invocations' */
            for (k = 0; k < in->elem_bytes; k++) {
                uint32_t one = U2(OpIAdd, at, K(k));
                uint32_t sh = U2(OpIMul, U2(OpBitwiseAnd, one, K(3)), K(8));
                uint32_t v = U2(OpShiftRightLogical, data[i],
                                K(8u * k + (in->d16_hi ? 16u : 0u)));

                v = U2(OpShiftLeftLogical,
                       U2(OpBitwiseAnd, v, K(0xff)), sh);
                spv_atomic(c, false, byte_word(c, slot, one, ok), 0, v,
                           U2(OpShiftLeftLogical, K(0xff), sh));
            }
        }
        end_if(c, merge);
        return;
    }
    if (in->elem_bytes == 4u) {
        for (i = 0; i < in->count; i++) {
            uint32_t at = U2(OpIAdd, off, K(i * 4u));

            wr_v(c, vdst + i,
                 sel(c, ok, load(c, c->t_u32, byte_word(c, slot, at, ok)),
                     K(0)));
        }
        return;
    }
    {
        uint32_t v = K(0);

        for (k = 0; k < in->elem_bytes; k++) {
            uint32_t one = U2(OpIAdd, off, K(k));
            uint32_t word = load(c, c->t_u32, byte_word(c, slot, one, ok));
            uint32_t sh = U2(OpIMul, U2(OpBitwiseAnd, one, K(3)), K(8));

            word = U2(OpBitwiseAnd, U2(OpShiftRightLogical, word, sh),
                      K(0xff));
            v = U2(OpBitwiseOr, v, U2(OpShiftLeftLogical, word, K(8u * k)));
        }
        if (in->sign_ext) {
            uint32_t id = new_id(c);

            EMIT(&c->body, OpBitFieldSExtract, c->t_u32, id, v, K(0),
                 K(8u * in->elem_bytes));
            v = id;
        }
        v = sel(c, ok, v, K(0));
        if (in->d16) {                          /* one half of the register */
            uint32_t sh = K(in->d16_hi ? 16u : 0u);
            uint32_t old = load(c, c->t_u32, vgpr_ptr(c, vdst));

            v = U2(OpBitwiseOr,
                   U2(OpBitwiseAnd, old,
                      K(in->d16_hi ? 0xffffu : 0xffff0000u)),
                   U2(OpShiftLeftLogical,
                      U2(OpBitwiseAnd, v, K(0xffff)), sh));
        }
        wr_v(c, vdst, v);
    }
}

/*
 * GLOBAL accesses relative to a scalar pointer that is known before the
 * dispatch: they use a window from that address.  An access outside it sets
 * the status word, so that the host runs the dispatch in software instead.
 */
/* A node of a ray's tree: two parts of 16 dwords, on two pages perhaps. */
typedef struct BvhNode {
    int slot;
    uint32_t at[2];
} BvhNode;

static uint32_t node_word(SpvCtx *c, const BvhNode *n, uint32_t index)
{
    uint32_t base = sel(c, B2(OpULessThan, index, K(16)), n->at[0],
                        U2(OpISub, n->at[1], K(16)));

    return load(c, c->t_u32, buffer_word(c, n->slot,
                                         U2(OpIAdd, base, index)));
}

/* gpu_shader.c bvh_boxes(): the children a ray enters. */
static void bvh_boxes(SpvCtx *c, const BvhNode *node, uint32_t full,
                      uint32_t desc1, const uint32_t org[3],
                      const uint32_t inv[3], uint32_t extent, uint32_t out[4])
{
    uint32_t child[4], hit[4], dist[4], rank[4], i, j, k;
    uint32_t big = kf(c, FLT_MAX), low = kf(c, -FLT_MAX), limit[3];
    uint32_t sort = B2(OpUGreaterThanEqual, desc1, K(0x80000000u));
    uint32_t grow = op1(c, OpConvertUToF, c->t_f32,
                        and_k(c, shr_k(c, desc1, 23), 0xff));

    grow = FA(kf(c, 1.0f), F2(OpFMul, grow, kf(c, 0x1p-23f)));
    for (k = 0; k < 3u; k++) {          /* a NaN stays one */
        limit[k] = op3(c, OpSelect, c->t_f32,
                       B2(OpFOrdGreaterThan, inv[k], big), big, inv[k]);
        limit[k] = op3(c, OpSelect, c->t_f32,
                       B2(OpFOrdLessThan, limit[k], low), low, limit[k]);
    }
    for (i = 0; i < 4u; i++) {
        uint32_t lo = kf(c, 0.0f), hi = kf(c, INFINITY), empty;

        child[i] = node_word(c, node, K(i));
        empty = B2(OpIEqual, child[i], K(UINT32_MAX));
        for (k = 0; k < 3u; k++) {
            uint32_t side[2], a, b;

            for (j = 0; j < 2u; j++) {
                uint32_t h = j * 3u + k, word, half;

                word = node_word(c, node, sel(c, full, K(4u + i * 6u + h),
                                              K(4u + i * 3u + h / 2u)));
                half = ext1(c, GlslUnpackHalf2x16, c->t_vec2, word);
                side[j] = op3(c, OpSelect, c->t_f32, full, as_f(c, word),
                              extract(c, c->t_f32, half, h & 1u));
            }
            empty = b_or(c, empty, op1(c, OpIsNan, c->t_bool, side[0]));
            a = exact(c, OpFMul, exact(c, OpFSub, side[0], org[k]), limit[k]);
            b = exact(c, OpFMul, exact(c, OpFSub, side[1], org[k]), limit[k]);
            lo = ext2(c, GlslNMax, c->t_f32, lo,
                      ext2(c, GlslNMin, c->t_f32, a, b));
            hi = ext2(c, GlslNMin, c->t_f32, hi,
                      ext2(c, GlslNMax, c->t_f32, a, b));
        }
        hit[i] = b_and(c, B2(OpFOrdLessThanEqual, lo,
                             exact(c, OpFMul, hi, grow)),
                       B2(OpFOrdLessThanEqual, lo, extent));
        hit[i] = b_and(c, hit[i], b_not(c, empty));
        dist[i] = lo;
    }
    for (i = 0; i < 4u; i++) {          /* nearest first, else in place */
        rank[i] = K(0);
        for (j = 0; j < 4u; j++) {
            if (j != i) {
                uint32_t before = B2(j < i ? OpFOrdLessThanEqual
                                           : OpFOrdLessThan, dist[j], dist[i]);

                rank[i] = U2(OpIAdd, rank[i],
                             from_bool(c, b_and(c, hit[j], before)));
            }
        }
        rank[i] = sel(c, sort, rank[i], K(i));
    }
    for (j = 0; j < 4u; j++) {
        out[j] = K(UINT32_MAX);
        for (i = 0; i < 4u; i++) {
            out[j] = sel(c, b_and(c, hit[i], B2(OpIEqual, rank[i], K(j))),
                         child[i], out[j]);
        }
    }
}

static uint32_t f64_op(SpvCtx *c, uint32_t op, uint32_t a, uint32_t b)
{
    uint32_t id = op2(c, op, c->t_f64, a, b);

    EMIT(&c->dec, OpDecorate, id, DecNoContraction);
    return id;
}

static uint32_t f64_from(SpvCtx *c, uint32_t f)
{
    return op1(c, OpFConvert, c->t_f64, f);
}

static uint32_t f64_sel(SpvCtx *c, uint32_t cond, uint32_t a, uint32_t b)
{
    return op3(c, OpSelect, c->t_f64, cond, a, b);
}

/* v[index], index being 0 to 2 */
static uint32_t f64_pick(SpvCtx *c, uint32_t index, const uint32_t v[3])
{
    return f64_sel(c, B2(OpIEqual, index, K(0)), v[0],
                   f64_sel(c, B2(OpIEqual, index, K(1)), v[1], v[2]));
}

/* gpu_shader.c bvh_triangle(), in doubles as well. */
static void bvh_triangle(SpvCtx *c, const BvhNode *node, uint32_t which,
                         uint32_t desc3, const uint32_t org32[3],
                         const uint32_t dir32[3], uint32_t out[4])
{
    static const uint32_t vertex[3] = { 0x2210, 0x4331, 0x0422 };
    uint32_t mode = nz(c, and_k(c, desc3, 1u << 24));
    uint32_t id = U2(OpShiftRightLogical, node_word(c, node, K(15)),
                     shl_k(c, which, 3));
    uint32_t p[3][3], q[3][2], e[3], org[3], dir[3], mag[3], zero, one;
    uint32_t kx, ky, kz, flip, dx, dy, dz, inv, det, t, hit, neg, pos, back;
    uint32_t i, k, miss2 = sel(c, mode, K(0), and_k(c, id, 0xff));

    if (!c->t_f64) {
        c->t_f64 = new_id(c);
        EMIT(&c->types, OpTypeFloat, c->t_f64, 64);
    }
    zero = f64_from(c, kf(c, 0.0f));
    one = f64_from(c, kf(c, 1.0f));
    for (k = 0; k < 3u; k++) {
        org[k] = f64_from(c, org32[k]);
        dir[k] = f64_from(c, dir32[k]);
        mag[k] = ext1(c, GlslFAbs, c->t_f32, dir32[k]);
    }
    kz = from_bool(c, B2(OpFOrdGreaterThan, mag[1], mag[0]));
    kz = sel(c, B2(OpFOrdGreaterThan, mag[2],
                   op3(c, OpSelect, c->t_f32, nz(c, kz), mag[1], mag[0])),
             K(2), kz);
    dz = f64_pick(c, kz, dir);
    flip = B2(OpFOrdLessThan, dz, zero);        /* keeps the winding */
    kx = and_k(c, U2(OpShiftRightLogical, K(0x021), shl_k(c, kz, 2)), 3);
    ky = and_k(c, U2(OpShiftRightLogical, K(0x102), shl_k(c, kz, 2)), 3);
    i = sel(c, flip, ky, kx);
    ky = sel(c, flip, kx, ky);
    kx = i;
    dx = f64_pick(c, kx, dir);
    dy = f64_pick(c, ky, dir);
    inv = f64_op(c, OpFDiv, one, dz);
    for (i = 0; i < 3u; i++) {
        uint32_t v = U2(OpShiftRightLogical, K(vertex[i]), shl_k(c, which, 2));
        uint32_t z;

        v = U2(OpIMul, and_k(c, v, 15), K(3));
        for (k = 0; k < 3u; k++) {
            uint32_t at = node_word(c, node, U2(OpIAdd, v, K(k)));

            p[i][k] = f64_op(c, OpFSub, f64_from(c, as_f(c, at)), org[k]);
        }
        z = f64_pick(c, kz, p[i]);
        q[i][0] = f64_op(c, OpFSub, f64_pick(c, kx, p[i]),
                         f64_op(c, OpFMul, f64_op(c, OpFMul, dx, inv), z));
        q[i][1] = f64_op(c, OpFSub, f64_pick(c, ky, p[i]),
                         f64_op(c, OpFMul, f64_op(c, OpFMul, dy, inv), z));
        p[i][0] = z;
    }
    neg = pos = 0;
    for (i = 0; i < 3u; i++) {          /* the weight of vertex i */
        const uint32_t *a = q[(i + 1u) % 3u], *b = q[(i + 2u) % 3u];
        uint32_t lt, gt;

        e[i] = f64_op(c, OpFSub, f64_op(c, OpFMul, b[0], a[1]),
                      f64_op(c, OpFMul, b[1], a[0]));
        lt = B2(OpFOrdLessThan, e[i], zero);
        gt = B2(OpFOrdGreaterThan, e[i], zero);
        neg = i ? b_or(c, neg, lt) : lt;
        pos = i ? b_or(c, pos, gt) : gt;
    }
    det = f64_op(c, OpFAdd, f64_op(c, OpFAdd, e[0], e[1]), e[2]);
    hit = b_and(c, B2(OpFOrdNotEqual, det, zero),
                b_not(c, op1(c, OpIsInf, c->t_bool, det)));
    hit = b_and(c, hit, b_not(c, b_and(c, neg, pos)));
    t = f64_op(c, OpFAdd,
               f64_op(c, OpFAdd, f64_op(c, OpFMul, e[0], p[0][0]),
                      f64_op(c, OpFMul, e[1], p[1][0])),
               f64_op(c, OpFMul, e[2], p[2][0]));
    t = f64_op(c, OpFDiv, f64_op(c, OpFMul, t, inv), det);
    hit = b_and(c, hit, B2(OpFOrdGreaterThanEqual, t, zero));
    /* What the program divides by, so that a back face keeps its sign. */
    back = B2(OpFOrdLessThan, det, zero);
    t = f64_sel(c, back, f64_op(c, OpFSub, zero, t), t);
    out[0] = sel(c, hit, as_u(c, op1(c, OpFConvert, c->t_f32, t)),
                 K(0x7f800000u));
    out[1] = sel(c, b_and(c, hit, back), K(0xbf800000u), K(0x3f800000u));
    det = ext1(c, GlslFAbs, c->t_f64, det);
    for (i = 0; i < 2u; i++) {          /* two vertices chosen by the node */
        uint32_t v = and_k(c, shr_k(c, id, i * 2u), 3), w;

        w = f64_op(c, OpFDiv, f64_pick(c, v, e), det);
        w = sel(c, B2(OpIEqual, v, K(3)), K(0),
                as_u(c, op1(c, OpFConvert, c->t_f32, w)));
        out[2u + i] = sel(c, b_and(c, hit, mode), w,
                          i ? from_bool(c, b_and(c, hit, b_not(c, mode)))
                            : miss2);
    }
}

/* image_bvh_intersect_ray: gpu_shader.c exec_bvh() */
static bool lower_bvh(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t a[13], t[4], org[3], dir[3], inv[3], out[4], i, k = in->alu;
    uint32_t live, type, lo, hi, last, full, ok[2], extent, merge, branch;
    BvhNode node;

    if (c->stage != PROSPERO_STAGE_CS ||
        !(c->opt->host_views & RDNA_HOST_DOUBLES)) {
        return reject(c, "ray intersection needs a compute shader and doubles");
    }
    node.slot = claim_pages(c);
    if (node.slot < 0) {
        return false;
    }
    assert(in->naddr <= ARRAY_SIZE(a));
    for (i = 0; i < in->naddr; i++) {
        a[i] = rd(c, 256u + in->addr_reg[i], 0);
    }
    for (i = 0; i < 4u; i++) {
        t[i] = rd(c, (in->srsrc + i) & 127u, 0);
    }
    extent = as_f(c, a[1u + k]);
    for (i = 0; i < 3u; i++) {
        org[i] = as_f(c, a[2u + k + i]);
        if (!in->a16) {
            dir[i] = as_f(c, a[5u + k + i]);
            inv[i] = as_f(c, a[8u + k + i]);
        }
    }
    for (i = 0; i < 6u && in->a16; i++) {
        uint32_t v = ext1(c, GlslUnpackHalf2x16, c->t_vec2, a[5u + k + i / 2u]);

        *(i < 3u ? &dir[i] : &inv[i - 3u]) = extract(c, c->t_f32, v, i & 1u);
    }
    live = exec_bool(c);
    /* A program that uses anything else as a tree is not one to trust. */
    status_or(c, b_and(c, live, B2(OpINotEqual, shr_k(c, t[3], 28), K(8))));
    type = and_k(c, a[0], 7);
    lo = shr_k(c, a[0], 3);
    hi = K(0);
    if (k) {
        lo = or_u(c, lo, shl_k(c, a[1], 29));
        hi = shr_k(c, a[1], 3);
    } else {
        live = b_and(c, live, B2(OpINotEqual, a[0], K(UINT32_MAX)));
    }
    last = and_k(c, t[3], 0x3ff);
    live = b_and(c, live, B2(OpULessThan, type, K(6)));
    live = b_and(c, live, b_or(c, B2(OpULessThan, hi, last),
                               b_and(c, B2(OpIEqual, hi, last),
                                     B2(OpULessThanEqual, lo, t[2]))));
    for (i = 0; i < 4u; i++) {
        wr_v(c, in->vdata + i, K(UINT32_MAX));
    }
    branch = begin_if(c, live);
    hi = or_u(c, shl_k(c, hi, 6), shr_k(c, lo, 26));
    lo = shl_k(c, lo, 6);
    hi = U2(OpIAdd, hi, or_u(c, shl_k(c, and_k(c, t[1], 0xff), 8),
                             shr_k(c, t[0], 24)));
    add_address(c, &lo, &hi, shl_k(c, t[0], 8), 0);
    full = B2(OpIEqual, type, K(5));
    node.at[0] = page_find(c, node.slot, lo, hi, c->c_true, false, &ok[0]);
    add_address(c, &lo, &hi, K(64), 0);
    node.at[1] = page_find(c, node.slot, lo, hi, full, false, &ok[1]);
    ok[0] = b_and(c, ok[0], b_or(c, ok[1], b_not(c, full)));
    merge = begin_if(c, b_and(c, ok[0], B2(OpULessThan, type, K(4))));
    bvh_triangle(c, &node, type, t[3], org, dir, out);
    for (i = 0; i < 4u; i++) {
        wr_v(c, in->vdata + i, out[i]);
    }
    end_if(c, merge);
    merge = begin_if(c, b_and(c, ok[0], B2(OpUGreaterThanEqual, type, K(4))));
    bvh_boxes(c, &node, full, t[1], org, inv, extent, out);
    for (i = 0; i < 4u; i++) {
        wr_v(c, in->vdata + i, out[i]);
    }
    end_if(c, merge);
    end_if(c, branch);
    return true;
}

/* What gpu_shader.c flat_window() has: the windows and the private memory. */
#define FLAT_LDS_HI     0x80000000u
#define FLAT_SCRATCH_HI 0x70000000u
#define SCRATCH_DWORDS  1024u

static uint32_t lds_ptr(SpvCtx *c, uint32_t word);
static void wave_sync(SpvCtx *c);

static uint32_t stack_ptr(SpvCtx *c, uint32_t word)
{
    uint32_t ptr = new_id(c);

    if (!c->v_stack) {
        uint32_t arr = new_id(c);

        EMIT(&c->types, OpTypeArray, arr, c->t_u32, K(SCRATCH_DWORDS));
        c->t_ptr_stack = pointer_type(c, ScPrivate, c->t_u32);
        c->v_stack = new_id(c);
        declare_var(&c->types, pointer_type(c, ScPrivate, arr), c->v_stack,
                    ScPrivate);
    }
    EMIT(&c->body, OpAccessChain, c->t_ptr_stack, ptr, c->v_stack, word);
    return ptr;
}

/*
 * FLAT through an address made by the program: guest memory (loads only), or
 * with seg 0 the windows into LDS and into the lane's private memory, which
 * is where a ray keeps the nodes it still has to visit. Seg 1 is an offset
 * into the latter.
 */
static bool lower_flat_pages(SpvCtx *c, const RdnaInsn *in, bool has_saddr)
{
    bool write = in->mem_op == RDNA_M_STORE, windows = !in->seg;
    bool stack = in->seg == 1u;
    uint32_t lo, hi, live, i, v[4], own, lds, at, ok, merge;
    int slot = -1;

    if (in->mem_op == RDNA_M_ATOMIC || in->elem_bytes != 4u ||
        in->count > 4u || in->add_tid) {
        return reject(c, "FLAT atomic or byte access through a VGPR address");
    }
    if (write && !windows && !stack) {
        return reject(c, "FLAT store through a VGPR address");
    }
    if (!write && !stack) {
        slot = claim_pages(c);
        if (slot < 0) {
            return false;
        }
    }
    need_status(c);
    if (c->wave64 && c->lds_words && windows) {
        wave_sync(c);                   /* as lower_ds() */
        c->lds_open = LDS_READ | LDS_WRITE;
    }
    lo = rd(c, 256u + in->vaddr, 0);
    if (stack) {
        if (in->saddr != 0x7fu && in->saddr != 125u) {
            return reject(c, "scratch access with an SGPR");
        }
        lo = U2(OpIAdd, lo, K((uint32_t)in->offset));
        hi = K(FLAT_SCRATCH_HI);
    } else if (has_saddr) {
        uint32_t index = lo;

        lo = rd(c, in->saddr, 0);
        hi = rd(c, in->saddr + 1u, 0);
        add_address(c, &lo, &hi, index, in->offset);
    } else {
        hi = rd(c, 256u + ((in->vaddr + 1u) & 255u), 0);
        add_address(c, &lo, &hi, K(0), in->offset);
    }
    live = exec_bool(c);
    at = shr_k(c, lo, 2);
    ok = lds = c->c_false;
    if (windows || stack) {
        uint32_t aligned = B2(OpIEqual, and_k(c, lo, 3), K(0)), fits;

        own = b_and(c, live, B2(OpIEqual, hi, K(FLAT_SCRATCH_HI)));
        lds = b_and(c, live, B2(OpIEqual, hi, K(FLAT_LDS_HI)));
        fits = B2(OpULessThanEqual, at, K(SCRATCH_DWORDS - in->count));
        ok = b_and(c, own, b_and(c, aligned, fits));
        status_or(c, b_and(c, own, b_not(c, ok)));
        status_or(c, b_and(c, lds, b_not(c, aligned)));
        live = b_and(c, live, b_not(c, b_or(c, own, lds)));
    }
    if (write) {
        for (i = 0; i < in->count; i++) {
            v[i] = rd(c, 256u + ((in->vdata + i) & 255u), 0);
        }
        merge = begin_if(c, ok);
        for (i = 0; i < in->count; i++) {
            store(c, stack_ptr(c, U2(OpIAdd, at, K(i))), v[i]);
        }
        end_if(c, merge);
        for (i = 0; i < in->count && c->lds_words && windows; i++) {
            uint32_t word = U2(OpIAdd, at, K(i));

            merge = begin_if(c, b_and(c, lds, B2(OpULessThan, word,
                                                 K(c->lds_words))));
            store(c, lds_ptr(c, word), v[i]);
            end_if(c, merge);
        }
        status_or(c, live);
        return true;
    }
    if (stack) {
        for (i = 0; i < in->count; i++) {
            v[i] = K(0);
        }
    } else {
        page_words(c, slot, lo, hi, in->count, live, false, v);
    }
    at = sel(c, b_or(c, ok, lds), at, K(0));
    for (i = 0; i < in->count && (windows || stack); i++) {
        uint32_t word = U2(OpIAdd, at, K(i)), w;

        w = load(c, c->t_u32, stack_ptr(c, sel(c, ok, word, K(0))));
        v[i] = sel(c, ok, w, v[i]);
        if (c->lds_words) {
            uint32_t in_lds = b_and(c, lds, B2(OpULessThan, word,
                                               K(c->lds_words)));

            w = load(c, c->t_u32, lds_ptr(c, sel(c, in_lds, word, K(0))));
            v[i] = sel(c, in_lds, w, v[i]);
        }
    }
    for (i = 0; i < in->count; i++) {
        wr_v(c, in->vdst + i, v[i]);
    }
    return true;
}

static bool lower_flat(SpvCtx *c, const RdnaInsn *in)
{
    bool has_saddr = in->seg == 2u && in->saddr != 0x7fu &&
                     in->saddr != 125u;
    uint32_t len = (uint32_t)in->count * in->elem_bytes;
    uint32_t vg, off, size, ok;
    int lo, hi, slot;

    if (in->seg == 1u) {
        return c->stage == PROSPERO_STAGE_CS
               ? lower_flat_pages(c, in, false)
               : reject(c, "scratch memory access");
    }
    /* A pixel shader has no status word. A load past the host's window of the
     * pointer reads 0 there, like S_LOAD_DWORD with a computed offset. */
    if (c->stage != PROSPERO_STAGE_CS &&
        (c->stage != PROSPERO_STAGE_PS || in->mem_op != RDNA_M_LOAD ||
         in->elem_bytes != 4u)) {
        return reject(c, "FLAT access from a graphics shader");
    }
    if (in->add_tid) {
        return reject(c, "thread-indexed global access (lane id)");
    }
    if (!has_saddr) {
        return c->stage == PROSPERO_STAGE_CS
               ? lower_flat_pages(c, in, false)
               : reject(c, "FLAT access through a VGPR address");
    }
    if (in->mem_op == RDNA_M_ATOMIC && in->count != 1u) {
        return reject(c, "64-bit memory atomic");
    }
    lo = origin_of(c, in->saddr);
    hi = origin_of(c, in->saddr + 1u);
    if (lo < 0 || hi < 0) {
        return c->stage == PROSPERO_STAGE_CS
               ? lower_flat_pages(c, in, true)
               : reject(c, "global pointer is not resolvable before the "
                        "dispatch");
    }
    slot = claim_ptr_buffer(c, (uint16_t)lo, (uint16_t)hi);
    if (slot < 0) {
        return false;
    }
    c->mod->buffers[slot].written |= in->mem_op != RDNA_M_LOAD;
    c->mod->buffers[slot].quiet |= c->stage != PROSPERO_STAGE_CS;
    vg = rd(c, 256u + in->vaddr, 0);
    off = U2(OpIAdd, vg, K((uint32_t)in->offset));
    size = ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot);
    ok = b_and(c, B2(OpULessThan, vg, K(0x20000)),
               B2(OpSGreaterThanEqual, off, K(0)));
    ok = b_and(c, ok, B2(OpSLessThanEqual, U2(OpIAdd, off, K(len)), size));
    if (in->elem_bytes == 4u) {
        ok = b_and(c, ok, B2(OpIEqual, U2(OpBitwiseAnd, off, K(3)), K(0)));
    }
    if (c->stage == PROSPERO_STAGE_CS) {
        set_status(c, b_and(c, exec_bool(c), b_not(c, ok)));
    }
    lower_access(c, in, slot, off, ok, in->vdata,
                 in->mem_op == RDNA_M_STORE ? in->vdata : in->vdst);
    return true;
}

/* Components of a format of whole 32-bit floats, else 0. */
static uint32_t float_words(uint32_t format)
{
    return format == 22 ? 1 : format == 64 ? 2 : format == 74 ? 3 :
           format == 77 ? 4 : 0;
}

static bool packed_offen_load(const RdnaInsn *in)
{
    return in->kind == RDNA_K_BUFFER && in->enc == RDNA_ENC_MTBUF &&
           in->formatted && !in->d16 && in->mem_op == RDNA_M_LOAD &&
           in->offen && !in->idxen && in->soffset == 128 &&
           ((in->format == 36 && in->count == 3) || float_words(in->format) ||
            ((in->format == 1 || in->format == 5) && in->count == 1));
}

/* AnyKyty 4ee1c6d9, spirvEmitterMemoryHelpers.cpp, EmitUnormToF32Bits
 * (GPL v2), specialized for a byte. Repeat the binary fraction for x/255,
 * round once and include the leading bit in the exponent addition. */
static uint32_t unorm8_bits(SpvCtx *c, uint32_t byte)
{
    uint32_t nonzero = nz(c, byte);
    uint32_t safe = sel(c, nonzero, byte, K(1));
    uint32_t msb = ext1(c, GlslFindUMsb, c->t_u32, safe);
    uint32_t pattern = U2(OpShiftLeftLogical, safe, U2(OpISub, K(31), msb));
    uint32_t exponent = shl_k(c, U2(OpIAdd, msb, K(118)), 23);
    uint32_t rounded;

    pattern = or_u(c, pattern, shr_k(c, pattern, 8));
    pattern = or_u(c, pattern, shr_k(c, pattern, 16));
    rounded = U2(OpIAdd, shr_k(c, pattern, 8), and_k(c, shr_k(c, pattern, 7), 1));
    return sel(c, nonzero, U2(OpIAdd, exponent, rounded), K(0));
}

/* The dword at byte `at` of a buffer, of any alignment: 1 load if aligned, 2 if not. */
static uint32_t unaligned_word(SpvCtx *c, int slot, uint32_t at, uint32_t ok)
{
    uint32_t idx = sel(c, ok, shr_k(c, at, 2), K(0));
    uint32_t w0 = load(c, c->t_u32, buffer_word(c, slot, idx));
    uint32_t rem = and_k(c, at, 3);
    uint32_t unaligned = b_and(c, ok, nz(c, rem));
    uint32_t slow = new_id(c), fast = new_id(c), merge = new_id(c);
    uint32_t raw = new_id(c);
    uint32_t w1, sh, hi_sh, comb;

    EMIT(&c->body, OpSelectionMerge, merge, 0);
    EMIT(&c->body, OpBranchConditional, unaligned, slow, fast);
    EMIT(&c->body, OpLabel, slow);
    w1 = load(c, c->t_u32, buffer_word(c, slot, U2(OpIAdd, idx, K(1))));
    sh = shl_k(c, rem, 3);
    hi_sh = U2(OpISub, K(32), sh);
    comb = or_u(c, U2(OpShiftRightLogical, w0, sh),
                U2(OpShiftLeftLogical, w1, hi_sh));
    EMIT(&c->body, OpBranch, merge);
    EMIT(&c->body, OpLabel, fast);
    EMIT(&c->body, OpBranch, merge);
    EMIT(&c->body, OpLabel, merge);
    EMIT(&c->body, OpPhi, c->t_u32, raw, w0, fast, comb, slow);
    return raw;
}

/* MTBUF brings the format, and the components in its order: DST_SEL of the V#
 * is for MUBUF. RE3 reads the colours of its light probes through a V# that is
 * made for single dwords, and all of them were red. OFFEN addresses bytes, so
 * converting one texel per descriptor record is wrong. */
static bool lower_packed_offen(SpvCtx *c, const RdnaInsn *in)
{
    int slot = claim_buffer(c, in->srsrc, false, 0, 0, false);
    uint32_t off, size, stride, valid, raw, component[4], i;
    uint32_t words = float_words(in->format), len = MAX(words, 1u) * 4u;
    uint32_t ncomp = words ? words : 3u;

    if (slot < 0) {
        return false;
    }
    off = U2(OpIAdd, K((uint32_t)in->offset), rd(c, 256u + in->vaddr, 0));
    size = ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot);
    stride = and_k(c, shr_k(c, rd(c, in->srsrc + 1, 0), 16), 0x3fff);
    if (in->count == 1 && !words) {
        valid = B2(OpULessThan, off, size);
    } else {
        valid = b_and(c, B2(OpUGreaterThanEqual, size, K(len)),
                      B2(OpULessThanEqual, off, U2(OpISub, size, K(len))));
    }
    /* With stride, index zero can legally read beyond the mirrored range.
     * Replay such accesses in software, including partial trailing words.
     * A draw cannot be replayed: they read zero, as from a raw buffer. */
    if (c->stage == PROSPERO_STAGE_CS) {
        set_status(c, b_and(c, exec_bool(c), b_and(c, b_not(c, valid),
                   b_or(c, nz(c, stride),
                        nz(c, and_k(c, rd(c, in->srsrc + 2, 0), 3))))));
    }
    if (in->count == 1 && !words) {
        uint32_t word = load(c, c->t_u32, byte_word(c, slot, off, valid));
        uint32_t shift = shl_k(c, and_k(c, off, 3), 3);
        uint32_t byte = and_k(c, U2(OpShiftRightLogical, word, shift), 255);
        uint32_t x = in->format == 1 ? unorm8_bits(c, byte) : byte;

        wr_v(c, in->vdata, sel(c, valid, x, K(0)));
        return true;
    }
    for (i = 0; i < words; i++) {
        component[i] = unaligned_word(c, slot, U2(OpIAdd, off, K(i * 4)),
                                      valid);
    }
    raw = words ? 0 : unaligned_word(c, slot, off, valid);
    for (i = 0; !words && i < 3; i++) {
        /* Unsigned 5-bit exponents share binary16's bias. */
        uint32_t field = and_k(c, shr_k(c, raw, i * 11), i == 2 ? 1023 : 2047);
        uint32_t half = shl_k(c, field, i == 2 ? 5 : 4);
        uint32_t vec = ext1(c, GlslUnpackHalf2x16, c->t_vec2, half);
        component[i] = sel(c, B2(OpUGreaterThan, half, K(0x7c00)),
                           K(0x7fc00000), as_u(c, extract(c, c->t_f32, vec, 0)));
    }
    for (i = 0; i < in->count; i++) {
        uint32_t v = i < ncomp ? component[i] : K(i == 3 ? 0x3f800000 : 0);

        wr_v(c, (in->vdata + i) & 255, sel(c, valid, v, K(0)));
    }
    return true;
}

/* A load through a V# that is only known while the program runs. */
static bool lower_buffer_pages(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t d[4], lo, hi, live, index, off, stride, wide, in_range, i, v[4];
    int slot = claim_pages(c);

    if (slot < 0) {
        return false;
    }
    for (i = 0; i < 4u; i++) {
        d[i] = rd(c, in->srsrc + i, 0);
    }
    live = exec_bool(c);
    /* swizzled, or indexed by lane */
    status_or(c, b_and(c, live, nz(c, or_u(c, and_k(c, d[1], 1u << 31),
                                           and_k(c, d[3], 1u << 23)))));
    index = in->idxen ? rd(c, 256u + in->vaddr, 0) : K(0);
    off = K((uint32_t)in->offset);
    if (in->offen) {
        off = U2(OpIAdd, off, rd(c, 256u + ((in->vaddr + in->idxen) & 255u),
                                 0));
    }
    stride = and_k(c, shr_k(c, d[1], 16), 0x3fff);
    lo = d[0];
    hi = and_k(c, d[1], 0xffff);
    in_range = nz(c, or_u(c, lo, hi));
    in_range = b_and(c, in_range, op3(c, OpSelect, c->t_bool, nz(c, stride),
        B2(OpULessThan, index, d[2]),
        b_and(c, B2(OpUGreaterThanEqual, d[2], K(in->count * 4u)),
              B2(OpULessThanEqual, off,
                 U2(OpISub, d[2], K(in->count * 4u))))));
    wide = op2(c, OpUMulExtended, c->t_pair, index, stride);
    hi = U2(OpIAdd, hi, extract(c, c->t_u32, wide, 1));
    add_address(c, &lo, &hi, extract(c, c->t_u32, wide, 0), 0);
    add_address(c, &lo, &hi, off, 0);
    add_address(c, &lo, &hi, rd(c, in->soffset, 0), 0);
    page_words(c, slot, lo, hi, in->count, b_and(c, live, in_range), false, v);
    for (i = 0; i < in->count; i++) {
        wr_v(c, in->vdata + i, sel(c, in_range, v[i], K(0)));
    }
    return true;
}

/* What of a buffer the instruction may write, if the program tells. */
static void note_store(RdnaSpirvBuffer *b, const RdnaInsn *in)
{
    uint32_t lo = (uint32_t)in->offset & ~3u;
    uint32_t hi = ROUND_UP((uint32_t)in->offset +
                           (uint32_t)in->count * in->elem_bytes, 4u);

    if (b->store_any || in->offen || in->soffset != 128u || in->offset < 0) {
        b->store_any = true;            /* 128: the number 0 */
        b->store_hi = 0;
        return;
    }
    b->store_index |= in->idxen;
    b->store_lo = b->store_hi ? MIN(b->store_lo, lo) : lo;
    b->store_hi = MAX(b->store_hi, hi);
}

static bool lower_buffer(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t off, i;
    int slot;

    if (in->formatted) {
        if (in->d16) {
            return reject(c, "16-bit (D16) buffer format");
        }
        if (packed_offen_load(in)) {
            return lower_packed_offen(c, in);
        }
        return lower_typed(c, in);
    }
    if (in->mem_op == RDNA_M_ATOMIC && in->count != 1u) {
        return reject(c, "64-bit memory atomic");
    }
    if (in->mem_op != RDNA_M_LOAD && c->stage == PROSPERO_STAGE_PS) {
        if (in->mem_op != RDNA_M_STORE) {
            return reject(c, "atomic from a pixel shader");
        }
        c->mod->early_tests = true;
    }
    if ((c->stage == PROSPERO_STAGE_CS || c->stage == PROSPERO_STAGE_PS) &&
        in->mem_op == RDNA_M_LOAD && in->elem_bytes == 4u && !in->d16 && in->count <= 4u &&
        !descriptor_known(c, in->srsrc, 4)) {
        return lower_buffer_pages(c, in);
    }
    slot = claim_buffer(c, in->srsrc, false, 0, 0,
                        in->mem_op != RDNA_M_LOAD);
    if (slot < 0) {
        return false;
    }
    if (in->mem_op != RDNA_M_LOAD) {
        note_store(&c->mod->buffers[slot], in);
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
    if (in->elem_bytes != 4u || in->d16 || in->mem_op == RDNA_M_ATOMIC) {
        uint32_t size = ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot);
        uint32_t len = K((uint32_t)in->count * in->elem_bytes);
        uint32_t ok = b_and(c, B2(OpULessThan, off, size),
                            B2(OpULessThanEqual, U2(OpIAdd, off, len), size));

        lower_access(c, in, slot, off, ok, in->vdata, in->vdata);
        return true;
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

static uint32_t img_part(SpvCtx *c, const RdnaInsn *in, RdnaImagePart p,
                         bool is_float);

/*
 * image_get_resinfo: the answer is all in the live T#, decoded as
 * prospero_surf_parse_image() does; no image is bound for it.
 */
static bool lower_resinfo(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t t[5], val[4], have, type, msaa, linear, base, last, mip, i, n = 0;
    uint32_t layers;
    RdnaImageAddr at;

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
    rdna_image_address(in, &at);
    mip = ext2(c, GlslUMin, c->t_u32,
               U2(OpIAdd, base, img_part(c, in, at.last, false)), K(15));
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
    /* array layers from BASE_ARRAY on, as tex_layers() */
    layers = sel(c, B2(OpUGreaterThan, val[2], FIELD(4, 16, 0x1fffu)),
                 U2(OpISub, val[2], FIELD(4, 16, 0x1fffu)), K(1));
    layers = sel(c, either(c, B2(OpULessThan, type, K(11)),
                           B2(OpIEqual, type, K(14))), K(1), layers);
    for (i = 0; i < 3u; i++) {
        if (i < 2u || in->dim == 2u) {
            val[i] = ext2(c, GlslUMax, c->t_u32,
                          U2(OpShiftRightLogical, val[i], mip), K(1));
        }
    }
    if (in->dim == 4u) {
        val[1] = layers;
    } else if (in->dim == 3u || in->dim == 5u || in->dim == 7u) {
        val[2] = layers;
    }
    for (i = 0; i < 4u; i++) {
        if (in->dmask & (1u << i)) {
            wr_v(c, in->vdata + n++, sel(c, have, val[i], K(0)));
        }
    }
#undef FIELD
    return true;
}

/* f32 bits to an unsigned float with 5 exponent bits, as f32_to_ufloat(). */
static uint32_t pack_ufloat(SpvCtx *c, uint32_t f, uint32_t mbits)
{
    uint32_t exp = U2(OpShiftRightLogical, f, K(23));
    uint32_t normal = U2(OpISub, U2(OpShiftRightLogical, f, K(13)),
                         K(112u << 10));
    uint32_t shift = ext2(c, GlslUMin, c->t_u32, U2(OpISub, K(126), exp),
                          K(31));
    uint32_t small = U2(OpShiftRightLogical,
                        U2(OpBitwiseOr, U2(OpBitwiseAnd, f, K(0x7fffff)),
                           K(0x800000)), shift);
    uint32_t v = sel(c, B2(OpUGreaterThanEqual, exp, K(113)),
                     ext2(c, GlslUMin, c->t_u32, normal, K(0x7bff)), small);

    v = sel(c, B2(OpIEqual, f, K(0x7f800000)), K(0x7c00), v);
    v = U2(OpShiftRightLogical, v, K(10u - mbits));
    v = sel(c, B2(OpUGreaterThanEqual, f, K(0x80000000)), K(0), v);
    return sel(c, B2(OpUGreaterThan, U2(OpBitwiseAnd, f, K(0x7fffffff)),
                     K(0x7f800000)), K(31u << mbits | 1u), v);
}

/* Match rdna_format_pack, including NaNs, signed saturation and ties. */
static uint32_t pack_snorm8x4(SpvCtx *c, const uint32_t data[4])
{
    uint32_t result = K(0);

    for (uint32_t i = 0; i < 4; i++) {
        uint32_t v = as_f(c, data[i]);
        uint32_t byte;

        v = fsel(c, op1(c, OpIsNan, c->t_bool, v), kf(c, 0), v);
        v = ext2(c, GlslNMax, c->t_f32, v, kf(c, -1));
        v = ext2(c, GlslNMin, c->t_f32, v, kf(c, 1));
        v = ext1(c, GlslRoundEven, c->t_f32, FM(v, kf(c, 127)));
        byte = and_k(c, op1(c, OpConvertFToS, c->t_u32, v), 255);
        result = U2(OpBitwiseOr, result, U2(OpShiftLeftLogical, byte, K(8 * i)));
    }
    return result;
}

/* Match rdna_format_pack for RGBA16_SNORM (ties to even, NaN -> 0). */
static void pack_snorm16x4(SpvCtx *c, const uint32_t data[4],
                           uint32_t *w0, uint32_t *w1)
{
    uint32_t u[4], i;

    for (i = 0; i < 4u; i++) {
        uint32_t v = as_f(c, data[i]);

        v = fsel(c, op1(c, OpIsNan, c->t_bool, v), kf(c, 0.0f), v);
        v = ext2(c, GlslNMax, c->t_f32, v, kf(c, -1.0f));
        v = ext2(c, GlslNMin, c->t_f32, v, kf(c, 1.0f));
        v = ext1(c, GlslRoundEven, c->t_f32, FM(v, kf(c, 32767.0f)));
        u[i] = and_k(c, op1(c, OpConvertFToS, c->t_u32, v), 0xffffu);
    }
    *w0 = or_u(c, u[0], shl_k(c, u[1], 16));
    *w1 = or_u(c, u[2], shl_k(c, u[3], 16));
}

/* Match rdna_format_pack for RGBA16_UNORM (NaN / <=0 -> 0, +0.5 truncate). */
static void pack_unorm16x4(SpvCtx *c, const uint32_t data[4],
                           uint32_t *w0, uint32_t *w1)
{
    uint32_t u[4], i;

    for (i = 0; i < 4u; i++) {
        uint32_t v = as_f(c, data[i]);
        uint32_t pos = both(c, B2(OpULessThanEqual,
                                  and_k(c, data[i], 0x7fffffffu),
                                  K(0x7f800000u)),
                            B2(OpFOrdGreaterThan, v, kf(c, 0.0f)));

        v = fsel(c, pos, ext2(c, GlslNMin, c->t_f32, v, kf(c, 1.0f)),
                 kf(c, 0.0f));
        u[i] = op1(c, OpConvertFToU, c->t_u32,
                   FA(FM(v, kf(c, 65535.0f)), kf(c, 0.5f)));
    }
    *w0 = or_u(c, u[0], shl_k(c, u[1], 16));
    *w1 = or_u(c, u[2], shl_k(c, u[3], 16));
}

/* Match pvk_img_store_spv f16() for RGBA16_FLOAT (RTE, NaN -> sgn|0x7e00). */
static void pack_f16x4(SpvCtx *c, const uint32_t data[4],
                       uint32_t *w0, uint32_t *w1)
{
    uint32_t u[4], i;

    for (i = 0; i < 4u; i++) {
        uint32_t h = f2h(c, data[i]);
        uint32_t nan = or_u(c, and_k(c, shr_k(c, data[i], 16), 0x8000u),
                            K(0x7e00u));

        u[i] = sel(c, f32_is_nan(c, data[i]), nan, h);
    }
    *w0 = or_u(c, u[0], shl_k(c, u[1], 16));
    *w1 = or_u(c, u[2], shl_k(c, u[3], 16));
}

/* Match pvk_img_store_spv unorm(v, n) (NaN / <=0 -> 0, +0.5 truncate). */
static uint32_t pack_unorm_ch(SpvCtx *c, uint32_t bits, float scale)
{
    uint32_t v = as_f(c, bits);
    uint32_t pos = both(c, B2(OpULessThanEqual, and_k(c, bits, 0x7fffffffu),
                              K(0x7f800000u)),
                        B2(OpFOrdGreaterThan, v, kf(c, 0.0f)));

    v = fsel(c, pos, ext2(c, GlslNMin, c->t_f32, v, kf(c, 1.0f)), kf(c, 0.0f));
    return op1(c, OpConvertFToU, c->t_u32, FA(FM(v, kf(c, scale)), kf(c, 0.5f)));
}

static uint32_t pack_unorm8x4(SpvCtx *c, const uint32_t data[4])
{
    uint32_t r = pack_unorm_ch(c, data[0], 255.0f);
    uint32_t g = pack_unorm_ch(c, data[1], 255.0f);
    uint32_t b = pack_unorm_ch(c, data[2], 255.0f);
    uint32_t a = pack_unorm_ch(c, data[3], 255.0f);

    return or_u(c, or_u(c, r, shl_k(c, g, 8)),
                or_u(c, shl_k(c, b, 16), shl_k(c, a, 24)));
}

static uint32_t pack_a2bgr10(SpvCtx *c, const uint32_t data[4])
{
    uint32_t r = pack_unorm_ch(c, data[0], 1023.0f);
    uint32_t g = pack_unorm_ch(c, data[1], 1023.0f);
    uint32_t b = pack_unorm_ch(c, data[2], 1023.0f);
    uint32_t a = pack_unorm_ch(c, data[3], 3.0f);

    return or_u(c, or_u(c, r, shl_k(c, g, 10)),
                or_u(c, shl_k(c, b, 20), shl_k(c, a, 30)));
}

static uint32_t pack_f16x2(SpvCtx *c, const uint32_t data[4])
{
    uint32_t u[2], i;

    for (i = 0; i < 2u; i++) {
        uint32_t h = f2h(c, data[i]);
        uint32_t nan = or_u(c, and_k(c, shr_k(c, data[i], 16), 0x8000u),
                            K(0x7e00u));

        u[i] = sel(c, f32_is_nan(c, data[i]), nan, h);
    }
    return or_u(c, u[0], shl_k(c, u[1], 16));
}

/*
 * image_store to a 2D image from a vertex or compute shader. Its texels are records like
 * those of a typed buffer; the host stores the marked ones after the draw
 * exactly as the interpreter's image_store does.
 */
static bool lower_image_store(SpvCtx *c, const RdnaInsn *in)
{
    RdnaSpirvModule *m = c->mod;
    uint32_t x, y, width, height, index, base, ok, merge, data[4], i, n = 0;
    uint32_t size, packed, red, snorm, direct, direct2, slice = 0;
    bool sliced = in->dim != 1u;
    RdnaImageAddr at;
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
    if ((c->opt->host_views & RDNA_HOST_8BIT_STORAGE) &&
        !c->v_buffer_u8[slot]) {
        if (!c->t_u8) {
            uint32_t rtarr_u8 = new_id(c);

            c->t_u8 = new_id(c);
            c->t_ssbo_u8 = new_id(c);
            c->t_ptr_ssbo_u8 = new_id(c);
            c->t_ptr_ssbo_u8_elem = new_id(c);
            EMIT(&c->types, OpTypeInt, c->t_u8, 8, 0);
            EMIT(&c->types, OpTypeRuntimeArray, rtarr_u8, c->t_u8);
            decorate(c, rtarr_u8, DecArrayStride, 1);
            EMIT(&c->types, OpTypeStruct, c->t_ssbo_u8, rtarr_u8);
            EMIT(&c->dec, OpDecorate, c->t_ssbo_u8, DecBlock);
            EMIT(&c->dec, OpMemberDecorate, c->t_ssbo_u8, 0, DecOffset, 0);
            EMIT(&c->types, OpTypePointer, c->t_ptr_ssbo_u8, ScStorageBuffer,
                 c->t_ssbo_u8);
            EMIT(&c->types, OpTypePointer, c->t_ptr_ssbo_u8_elem,
                 ScStorageBuffer, c->t_u8);
            c->has_8bit_buf = true;
        }
        c->v_buffer_u8[slot] = new_id(c);
        decorate(c, c->v_buffer_u8[slot], DecSet, c->opt->set);
        decorate(c, c->v_buffer_u8[slot], DecBinding,
                 RDNA_SPIRV_BIND_BUFFER + (uint32_t)slot);
        declare_var(&c->types, c->t_ptr_ssbo_u8, c->v_buffer_u8[slot],
                    ScStorageBuffer);
    }
    m->buffers[slot].image_sliced |= sliced;
    c->stored = slot;
    rdna_image_address(in, &at);
    x = img_part(c, in, at.coord[0], false);
    y = img_part(c, in, at.coord[1], false);
    if (sliced) {
        slice = img_part(c, in, at.coord[2], false);
    }
    for (i = 0; i < 4u; i++) {
        data[i] = K(0);
        if (in->dmask & (1u << i)) {
            uint32_t reg = in->d16 ? n / 2u : n;

            data[i] = rd(c, 256u + ((in->vdata + reg) & 255u), 0);
            if (in->d16) {              /* two components a VGPR, low first */
                data[i] = n & 1u ? shr_k(c, data[i], 16)
                                 : and_k(c, data[i], 0xffffu);
            }
            n++;
        }
    }
    width = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 1u));
    height = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 2u));
    width = U2(OpIAdd, K(1), U2(OpBitwiseOr,
               U2(OpShiftLeftLogical, U2(OpBitwiseAnd, height, K(0xfff)), K(2)),
               U2(OpShiftRightLogical, width, K(30))));
    height = U2(OpIAdd, K(1), U2(OpBitwiseAnd,
                U2(OpShiftRightLogical, height, K(14)), K(0x3fff)));
    /* A 2D store addresses the first mip in the live T# view. */
    uint32_t mip = and_k(c, shr_k(c, load(c, c->t_u32,
                                         sgpr_ptr(c, in->srsrc + 3u)), 12), 15);
    width = ext2(c, GlslUMax, c->t_u32, K(1), U2(OpShiftRightLogical, width, mip));
    height = ext2(c, GlslUMax, c->t_u32, K(1), U2(OpShiftRightLogical, height, mip));
    index = U2(OpIAdd, U2(OpIMul, y, width), x);
    if (sliced) {
        index = U2(OpIAdd, index,
                   U2(OpIMul, slice, U2(OpIMul, width, height)));
    }
    size = ubo_load(c, RDNA_SPIRV_UBO_BUFSIZE + (uint32_t)slot);
    packed = nz(c, U2(OpBitwiseAnd, size, K(RDNA_SPIRV_IMAGE_PACKED)));
    red = nz(c, U2(OpBitwiseAnd, size, K(RDNA_SPIRV_IMAGE_RED)));
    snorm = nz(c, and_k(c, size, RDNA_SPIRV_IMAGE_SNORM8));
    direct = nz(c, and_k(c, size, RDNA_SPIRV_IMAGE_DIRECT));
    direct2 = nz(c, and_k(c, size, RDNA_SPIRV_IMAGE_DIRECT2));
    if (in->d16) {
        /* As d16_store(): integers widen, everything else is a half float. */
        uint32_t uns = nz(c, and_k(c, size, RDNA_SPIRV_IMAGE_UINT));
        uint32_t sig = nz(c, and_k(c, size, RDNA_SPIRV_IMAGE_SINT));

        for (i = 0; i < 4u; i++) {
            if (in->dmask & (1u << i)) {
                uint32_t wide = U2(OpISub, U2(OpBitwiseXor, data[i],
                                              K(0x8000u)), K(0x8000u));

                data[i] = sel(c, uns, data[i],
                              sel(c, sig, wide, h2f(c, data[i])));
            }
        }
    }
    size = U2(OpBitwiseAnd, size, K(~RDNA_SPIRV_IMAGE_FLAGS));
    ok = op2(c, OpLogicalAnd, c->t_bool,
             op2(c, OpLogicalAnd, c->t_bool, B2(OpULessThan, x, width),
                 B2(OpULessThan, y, height)),
             B2(OpULessThan, index, size));
    if (sliced) {
        ok = op2(c, OpLogicalAnd, c->t_bool, ok,
                 B2(OpULessThan, slice,
                    U2(OpUDiv, size, U2(OpIMul, width, height))));
    }
    merge = begin_if(c, op2(c, OpLogicalAnd, c->t_bool, ok, exec_bool(c)));
    {
        uint32_t d2_then = new_id(c), d2_else = new_id(c), d2_merge = new_id(c);

        EMIT(&c->body, OpSelectionMerge, d2_merge, 0);
        EMIT(&c->body, OpBranchConditional, direct2, d2_then, d2_else);

        /* Direct 2-dword texels (RGBA16_SNORM / RGBA16_UNORM / RGBA16_FLOAT). */
        EMIT(&c->body, OpLabel, d2_then);
        {
            uint32_t base2 = shl_k(c, index, 1);
            uint32_t p_then = new_id(c), p_else = new_id(c), p_merge = new_id(c);
            uint32_t w0, w1;

            EMIT(&c->body, OpSelectionMerge, p_merge, 0);
            EMIT(&c->body, OpBranchConditional, packed, p_then, p_else);

            EMIT(&c->body, OpLabel, p_then);
            {
                uint32_t rb_then = 0, rb_else = 0, rb_merge = 0;

                if (c->v_buffer_u8[slot]) {
                    rb_then = new_id(c);
                    rb_else = new_id(c);
                    rb_merge = new_id(c);
                    EMIT(&c->body, OpSelectionMerge, rb_merge, 0);
                    EMIT(&c->body, OpBranchConditional, red, rb_then, rb_else);

                    /* Direct 1-byte texels (R8_UNORM). */
                    EMIT(&c->body, OpLabel, rb_then);
                    {
                        uint32_t ptr8 = new_id(c);
                        uint32_t u8 = op1(c, OpUConvert, c->t_u8,
                                          pack_unorm_ch(c, data[0], 255.0f));

                        EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u8_elem,
                             ptr8, c->v_buffer_u8[slot], K(0), index);
                        store(c, ptr8, u8);
                    }
                    EMIT(&c->body, OpBranch, rb_merge);
                    EMIT(&c->body, OpLabel, rb_else);
                }
                {
                    uint32_t s_then = new_id(c), s_else = new_id(c);
                    uint32_t s_merge = new_id(c);

                    EMIT(&c->body, OpSelectionMerge, s_merge, 0);
                    EMIT(&c->body, OpBranchConditional, snorm, s_then, s_else);

                    EMIT(&c->body, OpLabel, s_then);
                    pack_snorm16x4(c, data, &w0, &w1);
                    store(c, buffer_word(c, slot, base2), w0);
                    store(c, buffer_word(c, slot, U2(OpIAdd, base2, K(1))), w1);
                    EMIT(&c->body, OpBranch, s_merge);

                    EMIT(&c->body, OpLabel, s_else);
                    pack_unorm16x4(c, data, &w0, &w1);
                    store(c, buffer_word(c, slot, base2), w0);
                    store(c, buffer_word(c, slot, U2(OpIAdd, base2, K(1))), w1);
                    EMIT(&c->body, OpBranch, s_merge);

                    EMIT(&c->body, OpLabel, s_merge);
                }
                if (rb_merge) {
                    EMIT(&c->body, OpBranch, rb_merge);
                    EMIT(&c->body, OpLabel, rb_merge);
                }
            }
            EMIT(&c->body, OpBranch, p_merge);

            EMIT(&c->body, OpLabel, p_else);
            {
                uint32_t r_then = new_id(c), r_else = new_id(c);
                uint32_t r_merge = new_id(c);

                EMIT(&c->body, OpSelectionMerge, r_merge, 0);
                EMIT(&c->body, OpBranchConditional, red, r_then, r_else);

                /* Raw 2-dword direct (R32G32_SFLOAT / R32G32_UINT). */
                EMIT(&c->body, OpLabel, r_then);
                store(c, buffer_word(c, slot, base2), data[0]);
                store(c, buffer_word(c, slot, U2(OpIAdd, base2, K(1))), data[1]);
                EMIT(&c->body, OpBranch, r_merge);

                EMIT(&c->body, OpLabel, r_else);
                pack_f16x4(c, data, &w0, &w1);
                store(c, buffer_word(c, slot, base2), w0);
                store(c, buffer_word(c, slot, U2(OpIAdd, base2, K(1))), w1);
                EMIT(&c->body, OpBranch, r_merge);

                EMIT(&c->body, OpLabel, r_merge);
            }
            EMIT(&c->body, OpBranch, p_merge);

            EMIT(&c->body, OpLabel, p_merge);
        }
        EMIT(&c->body, OpBranch, d2_merge);

        /* 1-dword direct or staged record formats. */
        EMIT(&c->body, OpLabel, d2_else);
        {
            uint32_t ext_d1 = both(c, direct, red);
            uint32_t ed_then = new_id(c), ed_else = new_id(c);
            uint32_t ed_merge = new_id(c);

            EMIT(&c->body, OpSelectionMerge, ed_merge, 0);
            EMIT(&c->body, OpBranchConditional, ext_d1, ed_then, ed_else);

            /* Extended 1-dword direct (RGBA8_UNORM, RG16F, A2BGR10, RGBA8_SNORM). */
            EMIT(&c->body, OpLabel, ed_then);
            {
                uint32_t ep_then = new_id(c), ep_else = new_id(c);
                uint32_t ep_merge = new_id(c);

                EMIT(&c->body, OpSelectionMerge, ep_merge, 0);
                EMIT(&c->body, OpBranchConditional, packed, ep_then, ep_else);

                EMIT(&c->body, OpLabel, ep_then);
                {
                    uint32_t es_then = new_id(c), es_else = new_id(c);
                    uint32_t es_merge = new_id(c);

                    EMIT(&c->body, OpSelectionMerge, es_merge, 0);
                    EMIT(&c->body, OpBranchConditional, snorm,
                         es_then, es_else);

                    EMIT(&c->body, OpLabel, es_then);
                    store(c, buffer_word(c, slot, index),
                          pack_snorm8x4(c, data));
                    EMIT(&c->body, OpBranch, es_merge);

                    EMIT(&c->body, OpLabel, es_else);
                    store(c, buffer_word(c, slot, index),
                          pack_a2bgr10(c, data));
                    EMIT(&c->body, OpBranch, es_merge);

                    EMIT(&c->body, OpLabel, es_merge);
                }
                EMIT(&c->body, OpBranch, ep_merge);

                EMIT(&c->body, OpLabel, ep_else);
                {
                    uint32_t ef_then = new_id(c), ef_else = new_id(c);
                    uint32_t ef_merge = new_id(c);

                    EMIT(&c->body, OpSelectionMerge, ef_merge, 0);
                    EMIT(&c->body, OpBranchConditional, snorm,
                         ef_then, ef_else);

                    EMIT(&c->body, OpLabel, ef_then);
                    store(c, buffer_word(c, slot, index), pack_f16x2(c, data));
                    EMIT(&c->body, OpBranch, ef_merge);

                    EMIT(&c->body, OpLabel, ef_else);
                    store(c, buffer_word(c, slot, index),
                          pack_unorm8x4(c, data));
                    EMIT(&c->body, OpBranch, ef_merge);

                    EMIT(&c->body, OpLabel, ef_merge);
                }
                EMIT(&c->body, OpBranch, ep_merge);

                EMIT(&c->body, OpLabel, ep_merge);
            }
            EMIT(&c->body, OpBranch, ed_merge);

            EMIT(&c->body, OpLabel, ed_else);
            {
                uint32_t pack_cond = both(c, packed, b_not(c, red));
                uint32_t pk_then = new_id(c), pk_else = new_id(c);
                uint32_t pk_merge = new_id(c);
                uint32_t m_then = new_id(c), m_merge = new_id(c);

                base = U2(OpIMul, index,
                          sel(c, packed, K(RDNA_SPIRV_IMAGE_PACKED_DWORDS),
                              K(RDNA_SPIRV_STORE_RECORD_DWORDS)));
                base = sel(c, direct, index, base);

                EMIT(&c->body, OpSelectionMerge, pk_merge, 0);
                EMIT(&c->body, OpBranchConditional, pack_cond,
                     pk_then, pk_else);

                EMIT(&c->body, OpLabel, pk_then);
                {
                    uint32_t s_then = new_id(c), s_else = new_id(c);
                    uint32_t s_merge = new_id(c);

                    EMIT(&c->body, OpSelectionMerge, s_merge, 0);
                    EMIT(&c->body, OpBranchConditional, snorm, s_then, s_else);

                    EMIT(&c->body, OpLabel, s_then);
                    store(c, buffer_word(c, slot, base),
                          pack_snorm8x4(c, data));
                    EMIT(&c->body, OpBranch, s_merge);

                    EMIT(&c->body, OpLabel, s_else);
                    {
                        uint32_t uf = U2(OpBitwiseOr, pack_ufloat(c, data[0], 6),
                            U2(OpBitwiseOr,
                               U2(OpShiftLeftLogical, pack_ufloat(c, data[1], 6),
                                  K(11)),
                               U2(OpShiftLeftLogical, pack_ufloat(c, data[2], 5),
                                  K(22))));

                        store(c, buffer_word(c, slot, base), uf);
                    }
                    EMIT(&c->body, OpBranch, s_merge);

                    EMIT(&c->body, OpLabel, s_merge);
                }
                EMIT(&c->body, OpBranch, pk_merge);

                EMIT(&c->body, OpLabel, pk_else);
                store(c, buffer_word(c, slot, base), data[0]);
                EMIT(&c->body, OpBranch, pk_merge);

                EMIT(&c->body, OpLabel, pk_merge);

                {
                    uint32_t not_direct = b_not(c, direct);

                    EMIT(&c->body, OpSelectionMerge, m_merge, 0);
                    EMIT(&c->body, OpBranchConditional, not_direct,
                         m_then, m_merge);
                }

                EMIT(&c->body, OpLabel, m_then);
                store(c, buffer_word(c, slot, U2(OpIAdd, base, K(1))),
                      sel(c, packed, K(1), data[1]));
                {
                    uint32_t not_packed = b_not(c, packed);
                    uint32_t f_then = new_id(c), f_merge = new_id(c);

                    EMIT(&c->body, OpSelectionMerge, f_merge, 0);
                    EMIT(&c->body, OpBranchConditional, not_packed,
                         f_then, f_merge);

                    EMIT(&c->body, OpLabel, f_then);
                    for (i = 2; i < 5u; i++) {
                        store(c, buffer_word(c, slot, U2(OpIAdd, base, K(i))),
                              i < 4u ? data[i] : K(1));
                    }
                    EMIT(&c->body, OpBranch, f_merge);

                    EMIT(&c->body, OpLabel, f_merge);
                }
                EMIT(&c->body, OpBranch, m_merge);

                EMIT(&c->body, OpLabel, m_merge);
            }
            EMIT(&c->body, OpBranch, ed_merge);

            EMIT(&c->body, OpLabel, ed_merge);
        }
        EMIT(&c->body, OpBranch, d2_merge);

        EMIT(&c->body, OpLabel, d2_merge);
    }
    end_if(c, merge);
    return true;
}

/*
 * image_sample, gather4, get_lod and load. The CPU backend (gpu_shader.c) is
 * the reference; where a SPIR-V sample operation cannot express a form exactly
 * (compare on a non-depth format, a per-lane offset, a minimum LOD, gather at
 * a computed level, cube faces), the shader filters itself with texel fetches,
 * step for step as tex_sample() does.
 */

/* The value of one address component; floats as f32 bits. */
static uint32_t img_part(SpvCtx *c, const RdnaInsn *in, RdnaImagePart p,
                         bool is_float)
{
    uint32_t v;

    if (p.slot == RDNA_IMG_ABSENT) {
        return K(0);
    }
    v = rd(c, 256u + in->addr_reg[p.slot], 0);
    if (p.half) {
        v = p.half == 2u ? shr_k(c, v, 16) : and_k(c, v, 0xffffu);
        if (is_float) {
            v = h2f(c, v);
        }
    }
    return v;
}

static uint32_t img_partf(SpvCtx *c, const RdnaInsn *in, RdnaImagePart p)
{
    return as_f(c, img_part(c, in, p, true));
}

/* Write the results of a load or sample: DMASK order, packed when D16. */
static void img_write(SpvCtx *c, const RdnaInsn *in, const uint32_t val[4])
{
    uint32_t i, n = 0;

    for (i = 0; i < 4u; i++) {
        uint32_t reg, old, half;

        if (!in->img_gather && !(in->dmask & (1u << i))) {
            continue;
        }
        if (!in->d16) {
            wr_v(c, in->vdata + n++, val[i]);
            continue;
        }
        reg = in->vdata + n / 2u;
        old = load(c, c->t_u32, vgpr_ptr(c, reg));
        half = f2h(c, val[i]);
        wr_v(c, reg, (n & 1u)
             ? or_u(c, and_k(c, old, 0xffffu), shl_k(c, half, 16))
             : or_u(c, and_k(c, old, 0xffff0000u), half));
        n++;
    }
}

static uint32_t img_vector(SpvCtx *c, uint32_t type, const uint32_t *v,
                           uint32_t n)
{
    return n == 2u ? op2(c, OpCompositeConstruct, type, v[0], v[1])
                   : op3(c, OpCompositeConstruct, type, v[0], v[1], v[2]);
}

/* Level `lod`'s size, or the multisampled image's: uvec2 or uvec3. */
static void img_size(SpvCtx *c, uint32_t view, uint32_t image, uint32_t lod,
                     uint32_t size[3])
{
    bool three = view != RDNA_VIEW_2D && view != RDNA_VIEW_2DMS;
    uint32_t type = three ? c->t_uvec3 : c->t_uvec2;
    uint32_t v = lod ? op2(c, OpImageQuerySizeLod, type, image, lod)
                     : op1(c, OpImageQuerySize, type, image);
    uint32_t i;

    c->image_query = true;
    for (i = 0; i < (three ? 3u : 2u); i++) {
        size[i] = extract(c, c->t_u32, v, i);
    }
}

/* The slice or face a float coordinate selects: tex_slice(). */
static uint32_t img_slice(SpvCtx *c, uint32_t f)
{
    uint32_t r = ext1(c, GlslRoundEven, c->t_f32, f);
    uint32_t n;

    r = ext2(c, GlslNMin, c->t_f32, r, kf(c, 65535.0f));
    r = ext2(c, GlslNMax, c->t_f32, r, kf(c, 0.0f));
    n = op1(c, OpConvertFToU, c->t_u32, r);
    return sel(c, B2(OpFOrdGreaterThan, f, kf(c, 0.0f)), n, K(0));
}

/* tex_wrap(); *inside is 0 for a border texel (the index is then in range). */
static uint32_t img_wrap(SpvCtx *c, uint32_t i, uint32_t n, uint32_t mode,
                         uint32_t *inside)
{
    uint32_t neg = B2(OpSLessThan, i, K(0));
    uint32_t top = U2(OpISub, n, K(1));
    uint32_t two = shl_k(c, n, 1);
    uint32_t rep = U2(OpSMod, i, n);
    uint32_t m = U2(OpSMod, i, two);
    uint32_t mirror = sel(c, B2(OpSLessThan, m, n), m,
                          U2(OpISub, U2(OpISub, two, K(1)), m));
    uint32_t pos = sel(c, neg, U2(OpISub, K(0xffffffffu), i), i);
    uint32_t once = ext2(c, GlslSMin, c->t_u32, pos, top);
    uint32_t edge = ext2(c, GlslSMin, c->t_u32,
                         ext2(c, GlslSMax, c->t_u32, i, K(0)), top);
    uint32_t odd = both(c, nz(c, and_k(c, mode, 1u)),
                           B2(OpINotEqual, mode, K(1)));
    uint32_t r = sel(c, B2(OpIEqual, mode, K(0)), rep, edge);
    uint32_t in6, in7;

    r = sel(c, B2(OpIEqual, mode, K(1)), mirror, r);
    r = sel(c, odd, once, r);
    in6 = either(c, B2(OpINotEqual, mode, K(6)),
                 both(c, op1(c, OpLogicalNot, c->t_bool, neg),
                         B2(OpSLessThan, i, n)));
    in7 = either(c, B2(OpINotEqual, mode, K(7)), B2(OpSLessThan, pos, n));
    *inside = both(c, in6, in7);
    return ext2(c, GlslUMin, c->t_u32, r, top);
}

/* What one filtering instruction needs at every level. */
typedef struct SpvTex {
    uint32_t view, image, axes;
    bool uint_fetch;
    uint32_t co[3];             /* f32 */
    uint32_t off[3];
    uint32_t layer;             /* arrayed views: unclamped layer */
    uint32_t unnorm, linear;    /* bool */
    uint32_t mode[3];           /* CLAMP_X/Y/Z */
    uint32_t func, border_rgb, border_a;
    uint32_t zref;              /* f32, 0: no compare */
} SpvTex;

/* depth_compare(): 1.0 or 0.0. */
static uint32_t img_compare(SpvCtx *c, const SpvTex *t, uint32_t x)
{
    uint32_t less = both(c, nz(c, and_k(c, t->func, 1u)),
                            B2(OpFOrdLessThan, t->zref, x));
    uint32_t eq = both(c, nz(c, and_k(c, t->func, 2u)),
                          B2(OpFOrdEqual, t->zref, x));
    uint32_t gt = both(c, nz(c, and_k(c, t->func, 4u)),
                          B2(OpFOrdGreaterThan, t->zref, x));
    uint32_t pass = either(c, less, either(c, eq, gt));

    pass = op3(c, OpSelect, c->t_bool, B2(OpIEqual, t->func, K(5)),
               B2(OpFUnordNotEqual, t->zref, x), pass);
    pass = either(c, pass, B2(OpIEqual, t->func, K(7)));
    return fsel(c, pass, kf(c, 1.0f), kf(c, 0.0f));
}

/* a * (1 - w) + b * w; w = 0 keeps a: tex_lerp(). */
static void img_lerp(SpvCtx *c, uint32_t a[4], const uint32_t b[4], uint32_t w,
                     uint32_t nchan)
{
    uint32_t keep = B2(OpFOrdEqual, w, kf(c, 0.0f));
    uint32_t inv = F2(OpFSub, kf(c, 1.0f), w);
    uint32_t i;

    for (i = 0; i < nchan; i++) {
        a[i] = fsel(c, keep, a[i], FA(FM(a[i], inv), FM(b[i], w)));
    }
}

/* One level: tex_level(). chan < 0 filters, otherwise gathers that channel. */
static void img_level(SpvCtx *c, const SpvTex *t, uint32_t level, int chan,
                      uint32_t out[4])
{
    static const uint8_t gx[4] = { 0, 1, 1, 0 };
    static const uint8_t gy[4] = { 1, 1, 0, 0 };
    bool arrayed = t->view == RDNA_VIEW_2D_ARRAY;
    uint32_t size[3], idx[3][2], in[3][2], w[3];
    uint32_t tap[8][4], layer = 0, i, a, ch, n;
    /* a compare only reads red; a gather only its channel */
    uint32_t nchan = chan >= 0 || t->zref ? 1u : 4u;

    img_size(c, t->view, t->image, level, size);
    if (arrayed) {
        layer = ext2(c, GlslUMin, c->t_u32, t->layer,
                     U2(OpISub, size[2], K(1)));
    }
    for (a = 0; a < t->axes; a++) {
        uint32_t sf = op1(c, OpConvertUToF, c->t_f32, size[a]);
        uint32_t p = fsel(c, t->unnorm, t->co[a], FM(t->co[a], sf));
        uint32_t low, first;

        p = fsel(c, B2(OpFOrdLessThan, ext1(c, GlslFAbs, c->t_f32, p),
                       kf(c, 1e9f)), p, kf(c, 0.0f));
        p = fsel(c, t->linear, F2(OpFSub, p, kf(c, 0.5f)), p);
        low = ext1(c, GlslFloor, c->t_f32, p);
        first = U2(OpIAdd, op1(c, OpConvertFToS, c->t_u32, low), t->off[a]);
        w[a] = fsel(c, t->linear, F2(OpFSub, p, low), kf(c, 0.0f));
        idx[a][0] = img_wrap(c, first, size[a], t->mode[a], &in[a][0]);
        idx[a][1] = img_wrap(c, sel(c, t->linear, U2(OpIAdd, first, K(1)),
                                    first), size[a], t->mode[a], &in[a][1]);
    }
    n = chan >= 0 ? 4u : t->uint_fetch ? 1u : 1u << t->axes;
    for (i = 0; i < n; i++) {
        uint32_t x = chan >= 0 ? gx[i] : i & 1u;
        uint32_t y = chan >= 0 ? gy[i] : (i >> 1) & 1u;
        uint32_t z = chan >= 0 ? 0 : (i >> 2) & 1u;
        uint32_t at[3] = { idx[0][x], idx[1][y], layer };
        uint32_t ok = both(c, in[0][x], in[1][y]);
        uint32_t coord, texel;

        if (t->axes == 3u) {
            at[2] = idx[2][z];
            ok = both(c, ok, in[2][z]);
        }
        coord = img_vector(c, t->axes == 3u || arrayed ? c->t_uvec3
                                                       : c->t_uvec2,
                           at, t->axes == 3u || arrayed ? 3u : 2u);
        texel = new_id(c);
        EMIT(&c->body, OpImageFetch, t->uint_fetch ? c->t_uvec4 : c->t_vec4,
             texel, t->image, coord,
             0x2 /* Lod */, level);
        for (ch = 0; ch < nchan; ch++) {
            uint32_t from = chan >= 0 && !t->zref ? (uint32_t)chan : ch;
            uint32_t border = from == 3u ? t->border_a : t->border_rgb;

            tap[i][ch] = t->uint_fetch
                ? sel(c, ok, extract(c, c->t_u32, texel, from), as_u(c, border))
                : fsel(c, ok, extract(c, c->t_f32, texel, from), border);
        }
        if (t->zref) {
            tap[i][0] = img_compare(c, t, tap[i][0]);
        }
    }
    if (chan >= 0) {
        for (i = 0; i < 4u; i++) {
            out[i] = tap[i][0];
        }
        return;
    }
    if (t->uint_fetch) {
        memcpy(out, tap[0], sizeof(tap[0]));
        return;
    }
    for (a = 0; a < t->axes; a++) {
        n >>= 1;
        for (i = 0; i < n; i++) {
            img_lerp(c, tap[i * 2u], tap[i * 2u + 1u], w[a], nchan);
            memcpy(tap[i], tap[i * 2u], sizeof(tap[i]));
        }
    }
    for (ch = 0; ch < 4u; ch++) {
        out[ch] = tap[0][nchan == 1u ? 0 : ch];
    }
}

/* log2 of the longer footprint axis in texels: tex_derivative_lod(). */
static uint32_t img_derivative_lod(SpvCtx *c, const uint32_t size[3],
                                   uint32_t unnorm, uint32_t axes,
                                   const uint32_t dh[3], const uint32_t dv[3])
{
    uint32_t h = kf(c, 0.0f), v = kf(c, 0.0f), rho, a;

    for (a = 0; a < axes; a++) {
        uint32_t s = fsel(c, unnorm, kf(c, 1.0f),
                          op1(c, OpConvertUToF, c->t_f32, size[a]));
        uint32_t x = FM(dh[a], s), y = FM(dv[a], s);

        h = FA(h, FM(x, x));
        v = FA(v, FM(y, y));
    }
    rho = ext2(c, GlslNMax, c->t_f32, h, v);
    /* rho 0 gives -inf, which the sampler's clamp turns into MIN_LOD */
    return fsel(c, B2(OpFOrdGreaterThan, rho, kf(c, 0.0f)),
                FM(kf(c, 0.5f), ext1(c, GlslLog2, c->t_f32, rho)),
                as_f(c, K(0xff800000u)));
}

/*
 * Filter in the shader. `co`, `layer` and the derivatives have been read;
 * val gets the four results as bits.
 */
static void img_filter(SpvCtx *c, const RdnaInsn *in, const RdnaImageAddr *at,
                       SpvTex *t, uint32_t sampled, const uint32_t dh[3],
                       const uint32_t dv[3], uint32_t val[4])
{
    bool implicit = !in->img_deriv && c->stage == PROSPERO_STAGE_PS &&
                    (in->lod_mode == RDNA_LOD_NONE ||
                     in->lod_mode == RDNA_LOD_BIAS);
    uint32_t t0, t1, s0, s1, s2, s3, size[3], levels, q, lambda, bias, i;
    uint32_t min_lod, max_lod, mip, none, low, high, lam, floor_arg, d, nearest;
    uint32_t res[4], next[4], l0, l1, f, mip_linear, have, type;

    t->image = op1(c, OpImage,
                   c->t_image[t->uint_fetch ? RDNA_VIEW_COUNT : t->view], sampled);
    s0 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp));
    s1 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp + 1u));
    s2 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp + 2u));
    s3 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp + 3u));
    t0 = load(c, c->t_u32, sgpr_ptr(c, in->srsrc));
    t1 = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 1u));

    t->unnorm = in->img_unrm ? c->c_true : nz(c, and_k(c, s0, 0x8000u));
    for (i = 0; i < 3u; i++) {
        t->mode[i] = in->dim == 3u && i < 2u
                     ? K(2) : and_k(c, shr_k(c, s0, i * 3u), 7u);
        t->off[i] = K(0);
    }
    if (in->img_offset) {
        uint32_t offs = img_part(c, in, at->offset, false);
        /* a 1D image read as 2D has no offset down its height */
        uint32_t noff = in->dim == 0u || in->dim == 4u ? 1u : 3u;

        for (i = 0; i < noff; i++) {
            t->off[i] = op3(c, OpBitFieldSExtract, c->t_u32, offs, K(8u * i),
                            K(6));
        }
    }
    t->func = and_k(c, shr_k(c, s0, 12), 7u);
    type = shr_k(c, s3, 30);
    t->border_rgb = fsel(c, B2(OpIEqual, type, K(2)), kf(c, 1.0f), kf(c, 0.0f));
    t->border_a = fsel(c, either(c, B2(OpIEqual, type, K(1)),
                                 B2(OpIEqual, type, K(2))),
                       kf(c, 1.0f), kf(c, 0.0f));
    t->zref = 0;
    if (in->img_compare) {
        uint32_t z = img_partf(c, in, at->zcompare);
        uint32_t one = ext2(c, GlslNMin, c->t_f32,
                            ext2(c, GlslNMax, c->t_f32, z, kf(c, 0.0f)),
                            kf(c, 1.0f));
        uint32_t d16 = B2(OpIEqual, and_k(c, shr_k(c, t1, 20), 0x1ffu), K(7));

        t->zref = fsel(c, d16, one, z);
    }

    levels = op1(c, OpImageQueryLevels, c->t_u32, t->image);
    c->image_query = true;
    q = U2(OpISub, levels, K(1));
    img_size(c, t->view, t->image, K(0), size);

    /* the LOD: tex_sample()'s steps */
    if (in->img_deriv) {
        lambda = img_derivative_lod(c, size, t->unnorm, at->ngrad, dh, dv);
    } else if (in->lod_mode == RDNA_LOD_EXPLICIT) {
        lambda = img_partf(c, in, at->last);
    } else if (implicit) {
        uint32_t x[3], y[3];

        for (i = 0; c->pick && i < t->axes; i++) {
            x[i] = c->pick_dx[i];
            y[i] = c->pick_dy[i];
        }
        for (i = c->pick ? t->axes : 0; i < t->axes; i++) {
            x[i] = op1(c, OpDPdx, c->t_f32, t->co[i]);
            y[i] = op1(c, OpDPdy, c->t_f32, t->co[i]);
        }
        lambda = img_derivative_lod(c, size, t->unnorm, t->axes, x, y);
    } else {
        lambda = kf(c, 0.0f);
    }
    bias = op1(c, OpConvertSToF, c->t_f32,
               op3(c, OpBitFieldSExtract, c->t_u32, s2, K(0), K(14)));
    bias = FM(bias, kf(c, 1.0f / 256.0f));
    bias = ext2(c, GlslNMin, c->t_f32,
                ext2(c, GlslNMax, c->t_f32, bias, kf(c, -15.0f)),
                kf(c, 15.0f));
    lambda = FA(lambda, bias);
    if (in->lod_mode == RDNA_LOD_BIAS) {
        lambda = FA(lambda, img_partf(c, in, at->bias));
    }
    min_lod = FM(op1(c, OpConvertUToF, c->t_f32, and_k(c, s1, 0xfffu)),
                 kf(c, 1.0f / 256.0f));
    max_lod = FM(op1(c, OpConvertUToF, c->t_f32,
                     and_k(c, shr_k(c, s1, 12), 0xfffu)),
                 kf(c, 1.0f / 256.0f));
    mip = and_k(c, shr_k(c, s2, 26), 3u);
    none = B2(OpIEqual, mip, K(0));
    low = fsel(c, none, kf(c, 0.0f), min_lod);
    high = fsel(c, none, kf(c, 0.25f),
                ext2(c, GlslNMax, c->t_f32, max_lod, min_lod));
    floor_arg = in->img_clamp ? img_partf(c, in, at->last) : kf(c, 0.0f);
    lam = ext2(c, GlslNMin, c->t_f32,
               ext2(c, GlslNMax, c->t_f32, lambda,
                    ext2(c, GlslNMax, c->t_f32, low, floor_arg)), high);
    t->linear = nz(c, and_k(c, sel(c, B2(OpFOrdLessThanEqual, lam,
                                         kf(c, 0.0f)),
                                   shr_k(c, s2, 20), shr_k(c, s2, 22)), 1u));
    d = ext2(c, GlslNMin, c->t_f32,
             ext2(c, GlslNMax, c->t_f32, lam, kf(c, 0.0f)),
             op1(c, OpConvertUToF, c->t_f32, q));
    nearest = U2(OpISub, op1(c, OpConvertFToU, c->t_u32,
                             ext1(c, GlslCeil, c->t_f32,
                                  FA(d, kf(c, 0.5f)))), K(1));
    nearest = ext2(c, GlslUMin, c->t_u32, nearest, q);

    if (in->img_gather) {
        t->linear = c->c_true;
        img_level(c, t, nearest, (int)ctz32(in->dmask), res);
    } else if (t->uint_fetch) {
        t->linear = c->c_false;                 /* integers are not filtered */
        img_level(c, t, nearest, -1, res);
    } else {
        uint32_t fl = ext1(c, GlslFloor, c->t_f32, d);

        mip_linear = B2(OpIEqual, mip, K(2));
        l0 = sel(c, mip_linear, op1(c, OpConvertFToU, c->t_u32, fl), nearest);
        l1 = sel(c, mip_linear,
                 ext2(c, GlslUMin, c->t_u32, U2(OpIAdd, l0, K(1)), q), l0);
        f = fsel(c, mip_linear, F2(OpFSub, d, fl), kf(c, 0.0f));
        img_level(c, t, l0, -1, res);
        img_level(c, t, l1, -1, next);
        img_lerp(c, res, next, fsel(c, B2(OpIEqual, l0, l1), kf(c, 0.0f), f),
                 4u);
    }
    /* A null T# reads zeros, whatever the compare would say of them. */
    have = nz(c, or_u(c, t0, and_k(c, t1, 0xffu)));
    for (i = 0; i < 4u; i++) {
        val[i] = sel(c, have, t->uint_fetch ? res[i] : as_u(c, res[i]), K(0));
    }
}

static bool lower_image_sample(SpvCtx *c, const RdnaInsn *in, uint32_t view)
{
    RdnaImageAddr at;
    SpvTex t = { .view = view, .axes = view == RDNA_VIEW_3D ? 3u : 2u };
    uint32_t dh[3], dv[3], val[4], sampled, i, res, vec, xyz[3] = { 0 };
    bool native, native_gather;
    uint32_t const_off = 0;
    int slot;

    rdna_image_address(in, &at);
    for (i = 0; i < t.axes; i++) {
        t.co[i] = img_partf(c, in, at.coord[i]);
        dh[i] = dv[i] = kf(c, 0.0f);
    }
    if (in->dim == 0u || in->dim == 4u) {       /* 1D: a row of height 1 */
        t.co[1] = kf(c, 0.5f);
    }
    for (i = 0; i < at.ngrad; i++) {
        dh[i] = img_partf(c, in, at.dh[i]);
        dv[i] = img_partf(c, in, at.dv[i]);
    }
    if (in->dim == 3u) {
        uint32_t id = img_slice(c, img_partf(c, in, at.coord[2]));

        t.co[0] = F2(OpFSub, t.co[0], kf(c, 1.0f));
        t.co[1] = F2(OpFSub, t.co[1], kf(c, 1.0f));
        t.layer = U2(OpIAdd, U2(OpIMul, shr_k(c, id, 3), K(6)),
                     and_k(c, id, 7u));
    } else if (in->dim == 4u || in->dim == 5u) {
        t.layer = img_slice(c, img_partf(c, in, at.coord[in->dim - 3u]));
    }
    if (in->img_offset) {
        uint32_t raw_off = img_part(c, in, at.offset, false), ov;

        if (known_active_value(c, raw_off, &ov)) {
            int32_t ox = (int32_t)(ov << 26) >> 26;
            int32_t oy = (in->dim == 0u || in->dim == 4u)
                         ? 0 : (int32_t)(ov << 18) >> 26;
            int32_t oz = view == RDNA_VIEW_3D ? (int32_t)(ov << 10) >> 26 : 0;

            if (ox >= -8 && ox <= 7 && oy >= -8 && oy <= 7 &&
                oz >= -8 && oz <= 7) {
                const_off = new_id(c);
                if (view == RDNA_VIEW_3D) {
                    EMIT(&c->types, OpConstantComposite, c->t_uvec3, const_off,
                         K((uint32_t)ox), K((uint32_t)oy), K((uint32_t)oz));
                } else {
                    EMIT(&c->types, OpConstantComposite, c->t_uvec2, const_off,
                         K((uint32_t)ox), K((uint32_t)oy));
                }
            }
        }
    }
    bool can_clamp = !in->img_clamp ||
                     (c->opt->host_views & RDNA_HOST_MIN_LOD) ||
                     (c->stage != PROSPERO_STAGE_PS && !in->img_deriv);

    slot = claim_image(c, in, view);
    if (slot < 0) {
        return false;
    }
    t.uint_fetch = c->mod->images[slot].uint_fetch;
    if (t.uint_fetch && (in->img_compare || in->d16)) {
        return reject(c, "unsupported integer sampler operation");
    }
    sampled = load(c, c->t_sampled[t.uint_fetch ? RDNA_VIEW_COUNT : view],
                   c->v_image[slot]);
    /* Hardware texture sampling (3D, ConstOffset, and MinLod). */
    native = !t.uint_fetch && !in->img_gather && !in->img_compare &&
             (!in->img_offset || const_off) &&
             can_clamp && !in->img_unrm;
    native_gather = in->img_gather && in->dmask != 0 && !t.uint_fetch &&
                    (view == RDNA_VIEW_2D || view == RDNA_VIEW_2D_ARRAY) &&
                    in->dim != 3u && !in->img_compare && !in->img_clamp &&
                    !in->img_unrm &&
                    (in->lod_mode == RDNA_LOD_ZERO ||
                     (in->lod_mode == RDNA_LOD_NONE &&
                      c->stage != PROSPERO_STAGE_PS)) &&
                    (!in->img_offset || const_off ||
                     (c->opt->host_views & RDNA_HOST_GATHER_EXT));
    if (!native && !native_gather) {
        bool lod_zero = in->lod_mode == RDNA_LOD_ZERO ||
                        (in->lod_mode == RDNA_LOD_NONE &&
                         c->stage != PROSPERO_STAGE_PS);
        if (!lod_zero && in->lod_mode == RDNA_LOD_EXPLICIT) {
            uint32_t lv = 0;

            if (known_active_value(c, img_part(c, in, at.last, false), &lv) &&
                (lv & 0x7fffffffu) == 0u) {
                lod_zero = true;
            }
        }
        bool native_compare =
            in->img_compare && !t.uint_fetch &&
            (view == RDNA_VIEW_2D || view == RDNA_VIEW_2D_ARRAY) &&
            in->dim != 3u && !in->img_clamp && !in->img_unrm &&
            !in->img_deriv && lod_zero &&
            (!in->img_gather || in->dmask != 0) &&
            (!in->img_offset || const_off ||
             (c->opt->host_views & RDNA_HOST_GATHER_EXT));

        if (native_compare) {
            uint32_t s0 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp));
            uint32_t s2 = load(c, c->t_u32, sgpr_ptr(c, in->ssamp + 2u));
            uint32_t t0 = load(c, c->t_u32, sgpr_ptr(c, in->srsrc));
            uint32_t t1 = load(c, c->t_u32, sgpr_ptr(c, in->srsrc + 1u));
            uint32_t z = img_partf(c, in, at.zcompare);
            uint32_t one = ext2(c, GlslNMin, c->t_f32,
                                ext2(c, GlslNMax, c->t_f32, z, kf(c, 0.0f)),
                                kf(c, 1.0f));
            uint32_t d16 = B2(OpIEqual, and_k(c, shr_k(c, t1, 20), 0x1ffu),
                              K(7));
            uint32_t have = nz(c, or_u(c, t0, and_k(c, t1, 0xffu)));
            uint32_t g, cmp[4];

            t.func = and_k(c, shr_k(c, s0, 12), 7u);
            t.zref = fsel(c, d16, one, z);
            xyz[0] = t.co[0];
            xyz[1] = t.co[1];
            if (view == RDNA_VIEW_2D_ARRAY) {
                xyz[2] = op1(c, OpConvertUToF, c->t_f32, t.layer);
            }
            vec = img_vector(c, view == RDNA_VIEW_2D ? c->t_vec2 : c->t_vec3,
                             xyz, view == RDNA_VIEW_2D ? 2u : 3u);
            g = new_id(c);
            if (const_off) {
                EMIT(&c->body, OpImageGather, c->t_vec4, g, sampled, vec,
                     K(0), 0x8 /* ConstOffset */, const_off);
            } else if (in->img_offset) {
                uint32_t raw_off = img_part(c, in, at.offset, false);
                uint32_t oxy[2] = {
                    op3(c, OpBitFieldSExtract, c->t_u32, raw_off, K(0), K(6)),
                    op3(c, OpBitFieldSExtract, c->t_u32, raw_off, K(8), K(6)),
                };
                uint32_t off_vec = img_vector(c, c->t_uvec2, oxy, 2u);

                c->image_gather_ext = true;
                EMIT(&c->body, OpImageGather, c->t_vec4, g, sampled, vec,
                     K(0), 0x10 /* Offset */, off_vec);
            } else {
                EMIT(&c->body, OpImageGather, c->t_vec4, g, sampled, vec,
                     K(0));
            }
            for (i = 0; i < 4u; i++) {
                cmp[i] = img_compare(c, &t, extract(c, c->t_f32, g, i));
            }
            if (in->img_gather) {
                for (i = 0; i < 4u; i++) {
                    val[i] = sel(c, have, as_u(c, cmp[i]), K(0));
                }
            } else {
                uint32_t image = op1(c, OpImage, c->t_image[view], sampled);
                uint32_t size[3], u, v, fu, fv, fx, fy, row0, row1, lin, nr;
                uint32_t unnorm = nz(c, and_k(c, s0, 0x8000u));
                uint32_t linear = nz(c, and_k(c, shr_k(c, s2, 20), 1u));
                uint32_t ix, iy, out_f, out_u;

                c->image_query = true;
                img_size(c, view, image, K(0), size);
                u = fsel(c, unnorm, t.co[0],
                         FM(t.co[0], op1(c, OpConvertUToF, c->t_f32, size[0])));
                v = fsel(c, unnorm, t.co[1],
                         FM(t.co[1], op1(c, OpConvertUToF, c->t_f32, size[1])));
                u = F2(OpFSub, u, kf(c, 0.5f));
                v = F2(OpFSub, v, kf(c, 0.5f));
                fu = ext1(c, GlslFloor, c->t_f32, u);
                fv = ext1(c, GlslFloor, c->t_f32, v);
                fx = F2(OpFSub, u, fu);
                fy = F2(OpFSub, v, fv);
                /* Vulkan gather order: w=(0,0), z=(1,0), x=(0,1), y=(1,1). */
                row0 = FA(FM(cmp[3], F2(OpFSub, kf(c, 1.0f), fx)),
                          FM(cmp[2], fx));
                row1 = FA(FM(cmp[0], F2(OpFSub, kf(c, 1.0f), fx)),
                          FM(cmp[1], fx));
                lin = FA(FM(row0, F2(OpFSub, kf(c, 1.0f), fy)),
                         FM(row1, fy));
                ix = B2(OpFOrdGreaterThanEqual, fx, kf(c, 0.5f));
                iy = B2(OpFOrdGreaterThanEqual, fy, kf(c, 0.5f));
                nr = fsel(c, iy, fsel(c, ix, cmp[1], cmp[0]),
                          fsel(c, ix, cmp[2], cmp[3]));
                out_f = fsel(c, linear, lin, nr);
                out_u = sel(c, have, as_u(c, out_f), K(0));
                for (i = 0; i < 4u; i++) {
                    val[i] = out_u;
                }
            }
            img_write(c, in, val);
            return true;
        }
    }
    if (!native && !native_gather) {
        img_filter(c, in, &at, &t, sampled, dh, dv, val);
        img_write(c, in, val);
        return true;
    }

    xyz[0] = t.co[0];
    xyz[1] = t.co[1];
    if (view == RDNA_VIEW_3D) {
        xyz[2] = t.co[2];
    } else if (view == RDNA_VIEW_2D_ARRAY) {
        xyz[2] = op1(c, OpConvertUToF, c->t_f32, t.layer);
    }
    vec = img_vector(c, view == RDNA_VIEW_2D ? c->t_vec2 : c->t_vec3, xyz,
                     view == RDNA_VIEW_2D ? 2u : 3u);
    res = new_id(c);
    if (native_gather) {
        uint32_t vec_t = t.uint_fetch ? c->t_uvec4 : c->t_vec4;
        uint32_t elem_t = t.uint_fetch ? c->t_u32 : c->t_f32;
        uint32_t comp = K(ctz32(in->dmask));

        if (const_off) {
            EMIT(&c->body, OpImageGather, vec_t, res, sampled, vec, comp,
                 0x8 /* ConstOffset */, const_off);
        } else if (in->img_offset) {
            uint32_t raw_off = img_part(c, in, at.offset, false);
            uint32_t oxy[2] = {
                op3(c, OpBitFieldSExtract, c->t_u32, raw_off, K(0), K(6)),
                op3(c, OpBitFieldSExtract, c->t_u32, raw_off, K(8), K(6)),
            };
            uint32_t off_vec = img_vector(c, c->t_uvec2, oxy, 2u);

            c->image_gather_ext = true;
            EMIT(&c->body, OpImageGather, vec_t, res, sampled, vec, comp,
                 0x10 /* Offset */, off_vec);
        } else {
            EMIT(&c->body, OpImageGather, vec_t, res, sampled, vec, comp);
        }
        for (i = 0; i < 4u; i++) {
            uint32_t v = extract(c, elem_t, res, i);

            val[i] = t.uint_fetch ? v : as_u(c, v);
        }
        img_write(c, in, val);
        return true;
    }
    {
        uint32_t args[12], na = 0, op, mask = 0, mask_at;

        args[na++] = c->t_vec4;
        args[na++] = res;
        args[na++] = sampled;
        args[na++] = vec;
        mask_at = na++;
        if (in->img_deriv) {
            uint32_t type = view == RDNA_VIEW_3D ? c->t_vec3 : c->t_vec2;

            op = OpImageSampleExplicitLod;
            mask |= 0x4u /* Grad */;
            args[na++] = img_vector(c, type, dh, t.axes);
            args[na++] = img_vector(c, type, dv, t.axes);
        } else if (in->lod_mode == RDNA_LOD_EXPLICIT ||
                   in->lod_mode == RDNA_LOD_ZERO ||
                   c->stage != PROSPERO_STAGE_PS) {
            /* only a pixel shader has quads: the computed LOD is 0 elsewhere */
            uint32_t lod = in->lod_mode == RDNA_LOD_EXPLICIT
                           ? img_partf(c, in, at.last)
                           : in->lod_mode == RDNA_LOD_BIAS
                           ? img_partf(c, in, at.bias) : kf(c, 0.0f);

            if (in->img_clamp) {
                lod = ext2(c, GlslNMax, c->t_f32, lod,
                           img_partf(c, in, at.last));
            }
            op = OpImageSampleExplicitLod;
            mask |= 0x2u /* Lod */;
            args[na++] = lod;
        } else if (c->pick) {
            /* The other pixels of the quad may be at another texture. */
            uint32_t x[3], y[3];
            uint32_t gtype = view == RDNA_VIEW_3D ? c->t_vec3 : c->t_vec2;

            for (i = 0; i < t.axes; i++) {
                x[i] = c->pick_dx[i];
                y[i] = c->pick_dy[i];
                if (in->lod_mode == RDNA_LOD_BIAS) {
                    uint32_t scale = ext1(c, GlslExp2, c->t_f32,
                                          img_partf(c, in, at.bias));

                    x[i] = FM(x[i], scale);
                    y[i] = FM(y[i], scale);
                }
            }
            op = OpImageSampleExplicitLod;
            mask |= 0x4u /* Grad */;
            args[na++] = img_vector(c, gtype, x, t.axes);
            args[na++] = img_vector(c, gtype, y, t.axes);
        } else if (in->lod_mode == RDNA_LOD_BIAS) {
            op = OpImageSampleImplicitLod;
            mask |= 0x1u /* Bias */;
            args[na++] = img_partf(c, in, at.bias);
        } else {
            op = OpImageSampleImplicitLod;
        }
        if (const_off) {
            mask |= 0x8u /* ConstOffset */;
            args[na++] = const_off;
        }
        if (in->img_clamp && !(mask & 0x2u)) {
            c->min_lod = true;
            mask |= 0x80u /* MinLod */;
            args[na++] = img_partf(c, in, at.last);
        }
        if (mask) {
            args[mask_at] = mask;
        } else {
            na = mask_at;
        }
        emitn(&c->body, op, args, na);
    }
    for (i = 0; i < 4u; i++) {
        if (in->dmask & (1u << i)) {
            val[i] = as_u(c, extract(c, c->t_f32, res, i));
        }
    }
    img_write(c, in, val);
    return true;
}

static bool lower_get_lod(SpvCtx *c, const RdnaInsn *in, uint32_t view)
{
    uint32_t axes = view == RDNA_VIEW_3D ? 3u : 2u;
    uint32_t co[3], sampled, res, vec, i, n = 0;
    RdnaImageAddr at;
    int slot;

    if (c->stage != PROSPERO_STAGE_PS) {
        return reject(c, "image_get_lod outside a pixel shader");
    }
    rdna_image_address(in, &at);
    for (i = 0; i < axes; i++) {
        co[i] = img_partf(c, in, at.coord[i]);
    }
    if (in->dim == 0u || in->dim == 4u) {
        co[1] = kf(c, 0.5f);
    }
    slot = claim_image(c, in, view);
    if (slot < 0) {
        return false;
    }
    sampled = load(c, c->t_sampled[view], c->v_image[slot]);
    vec = img_vector(c, axes == 2u ? c->t_vec2 : c->t_vec3, co, axes);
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

/* image_load and image_load_mip: texels outside the image read as zero. */
static bool lower_image_load(SpvCtx *c, const RdnaInsn *in, uint32_t view)
{
    bool msaa = view == RDNA_VIEW_2DMS || view == RDNA_VIEW_2DMS_ARRAY;
    bool three = view != RDNA_VIEW_2D && view != RDNA_VIEW_2DMS;
    uint32_t p[3], size[3], at_id[3], val[4];
    uint32_t sampled, image, lod = K(0), sample = 0, ok = c->c_true;
    uint32_t i, n, vec, res, type;
    bool integer;
    RdnaImageAddr at;
    int slot;

    if (in->op > 1u) {
        return reject(c, "packed image load");
    }
    rdna_image_address(in, &at);
    n = three ? 3u : 2u;
    p[0] = img_part(c, in, at.coord[0], false);
    p[1] = in->dim == 0u || in->dim == 4u ? K(0)
           : img_part(c, in, at.coord[1], false);
    if (three) {
        p[2] = img_part(c, in, at.coord[at.ncoord - 1u], false);
    }
    slot = claim_image(c, in, view);
    if (slot < 0) {
        return false;
    }
    integer = c->mod->images[slot].uint_fetch;
    if (integer && in->d16) {
        return reject(c, "integer D16 fetch");
    }
    type = view + (integer ? RDNA_VIEW_COUNT : 0);
    sampled = load(c, c->t_sampled[type], c->v_image[slot]);
    image = op1(c, OpImage, c->t_image[type], sampled);
    c->image_query = true;
    if (msaa) {
        uint32_t count = op1(c, OpImageQuerySamples, c->t_u32, image);

        sample = img_part(c, in, at.last, false);
        sample = sel(c, B2(OpULessThan, sample, count), sample, K(0));
        img_size(c, view, image, 0, size);
    } else {
        if (in->op == 1u) {
            uint32_t levels = op1(c, OpImageQueryLevels, c->t_u32, image);
            uint32_t mip = img_part(c, in, at.last, false);

            ok = B2(OpULessThan, mip, levels);
            lod = sel(c, ok, mip, K(0));
        }
        img_size(c, view, image, lod, size);
    }
    for (i = 0; i < n; i++) {
        ok = both(c, ok, B2(OpULessThan, p[i], size[i]));
    }
    for (i = 0; i < n; i++) {
        at_id[i] = sel(c, ok, p[i], K(0));
    }
    vec = img_vector(c, three ? c->t_uvec3 : c->t_uvec2, at_id, n);
    res = new_id(c);
    EMIT(&c->body, OpImageFetch, integer ? c->t_uvec4 : c->t_vec4,
         res, image, vec,
         msaa ? 0x40u /* Sample */ : 0x2u /* Lod */, msaa ? sample : lod);
    for (i = 0; i < 4u; i++) {
        if (in->dmask & (1u << i)) {
            uint32_t v = integer ? extract(c, c->t_u32, res, i)
                                 : as_u(c, extract(c, c->t_f32, res, i));
            val[i] = sel(c, ok, v, K(0));
        }
    }
    img_write(c, in, val);
    return true;
}

/*
 * An image instruction whose T# or S# the program finds while it runs: in the
 * slot that holds the same ones, see RDNA_SPIRV_PICK_NODE.
 */
static bool lower_pick(SpvCtx *c, const RdnaInsn *in, uint32_t view)
{
    bool sampler = in->img_sample || in->img_gather;
    uint32_t pool = view * 2u + sampler, slots = rdna_spirv_pick_slots(pool);
    uint32_t key[12], zero[4], live, real, seen, merge, i, k, n, ptr, at;

    if (!c->pool[pool]) {
        uint32_t first = c->mod->nimages;

        for (k = 0; k < slots; k++) {
            RdnaSpirvImage img = { .has_sampler = sampler, .view = view };

            for (i = 0; i < 12u; i++) {
                int node = node_add(c, RDNA_NODE_PICK, RDNA_SPIRV_NO_NODE,
                                    RDNA_SPIRV_NO_NODE,
                                    RDNA_SPIRV_PICK_NODE(pool, k, i));

                if (node < 0) {
                    return reject(c, "too many descriptor nodes");
                }
                *(i < 8u ? &img.tnode[i] : &img.snode[i - 8u]) = (uint16_t)node;
            }
            if (declare_image(c, in, img) < 0) {
                return false;
            }
        }
        c->pool[pool] = (uint8_t)(first + 1u);
    }
    if (sampler && c->stage == PROSPERO_STAGE_PS && !in->img_deriv) {
        RdnaImageAddr a;

        rdna_image_address(in, &a);
        for (i = 0; i < (view == RDNA_VIEW_3D ? 3u : 2u); i++) {
            uint32_t co = i && (in->dim == 0u || in->dim == 4u)
                          ? kf(c, 0.5f) : img_partf(c, in, a.coord[i]);

            c->pick_dx[i] = op1(c, OpDPdx, c->t_f32, co);
            c->pick_dy[i] = op1(c, OpDPdy, c->t_f32, co);
        }
    }
    need_status(c);
    c->mod->uses_pages = true;
    for (i = 0; i < 12u; i++) {
        key[i] = i < 8u ? rd(c, in->srsrc + i, 0)
                 : sampler ? rd(c, in->ssamp + i - 8u, 0) : K(0);
    }
    if (in->op == 0xa0u) {
        key[11] = K(0);                 /* a mask of quads: claim_image() */
    }
    live = exec_bool(c);
    real = nz(c, or_u(c, key[0], and_k(c, key[1], 0xffu)));
    live = b_and(c, live, real);        /* a null T# reads zeros */
    seen = c->c_false;
    for (k = 0; k < slots; k++) {
        const RdnaSpirvImage *img = &c->mod->images[c->pool[pool] - 1u + k];
        uint32_t diff = 0, hit;
        bool ok;

        for (i = 0; i < (sampler ? 12u : 8u); i++) {
            uint32_t node = i < 8u ? img->tnode[i] : img->snode[i - 8u];
            uint32_t d = U2(OpBitwiseXor, key[i],
                            ubo_load(c, RDNA_SPIRV_UBO_NODES + node));

            diff = i ? or_u(c, diff, d) : d;
        }
        hit = b_and(c, live, B2(OpIEqual, diff, K(0)));
        seen = b_or(c, seen, hit);
        merge = begin_if(c, hit);
        c->pick = c->pool[pool] + k;
        ok = sampler ? lower_image_sample(c, in, view)
                     : lower_image_load(c, in, view);
        c->pick = 0;
        end_if(c, merge);
        if (!ok) {
            return false;
        }
    }
    merge = begin_if(c, b_not(c, seen));
    for (i = 0; i < 4u; i++) {
        zero[i] = K(0);
    }
    img_write(c, in, zero);
    end_if(c, merge);
    live = b_and(c, live, b_not(c, seen));
    status_or(c, live);
    merge = begin_if(c, live);
    at = shr_k(c, U2(OpIMul, U2(OpBitwiseXor, key[0], key[8]), K(0x9e3779b1u)),
               16);
    at = U2(OpIAdd, shl_k(c, and_k(c, at, RDNA_SPIRV_PICK_LOGGED - 1u), 4),
            K(RDNA_SPIRV_PICK_LOG));
    ptr = new_id(c);
    EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, ptr, c->v_status, K(0),
         at);
    /* Only the first to come writes the entry: it never mixes two. */
    n = begin_if(c, B2(OpIEqual, spv_atomic(c, false, ptr, RDNA_A_OR,
                                            K(RDNA_SPIRV_PICK_SEEN | pool), 0),
                       K(0)));
    for (i = 0; i < 12u; i++) {
        ptr = new_id(c);
        EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, ptr, c->v_status,
             K(0), U2(OpIAdd, at, K(i + 1u)));
        store(c, ptr, key[i]);
    }
    end_if(c, n);
    end_if(c, merge);
    return true;
}

static bool lower_image(SpvCtx *c, const RdnaInsn *in)
{
    static const uint8_t views[8] = {
        RDNA_VIEW_2D, RDNA_VIEW_2D, RDNA_VIEW_3D, RDNA_VIEW_2D_ARRAY,
        RDNA_VIEW_2D_ARRAY, RDNA_VIEW_2D_ARRAY, RDNA_VIEW_2DMS,
        RDNA_VIEW_2DMS_ARRAY,
    };
    bool filtered = in->img_sample || in->img_gather;
    uint32_t view = views[in->dim];

    if (in->d16 && (in->mem_op == RDNA_M_RESINFO || in->mem_op == RDNA_M_LOD)) {
        return reject(c, "image D16 on get_resinfo or get_lod");
    }
    if (in->mem_op == RDNA_M_ATOMIC) {
        return reject(c, "image atomic: textures are bound read-only");
    }
    if (in->mem_op == RDNA_M_RESINFO) {
        return lower_resinfo(c, in);
    }
    if (in->mem_op == RDNA_M_STORE) {
        /* 2D, 3D, cube and 2D array */
        if (in->op != 8u || !((1u << in->dim) & 0x2eu) ||
            c->stage == PROSPERO_STAGE_PS) {
            return reject(c, "image store other than 2D or layered from a "
                             "vertex or compute shader");
        }
        return lower_image_store(c, in);
    }
    if (filtered && (view == RDNA_VIEW_2DMS || view == RDNA_VIEW_2DMS_ARRAY)) {
        return reject(c, "MSAA image sample");
    }
    if (view != RDNA_VIEW_2D && !(c->opt->host_views & (1u << view))) {
        return reject(c, "3D, cube, array or MSAA image: the host creates no "
                         "such view (RdnaSpirvOptions.host_views)");
    }
    if (in->mem_op == RDNA_M_LOD) {
        return lower_get_lod(c, in, view);
    }
    if ((c->stage == PROSPERO_STAGE_CS || c->stage == PROSPERO_STAGE_PS) &&
        (!descriptor_known(c, in->srsrc, 8) ||
         (filtered && !descriptor_known(c, in->ssamp,
                                        in->op == 0xa0u ? 3 : 4)))) {
        return lower_pick(c, in, view);
    }
    return filtered ? lower_image_sample(c, in, view)
                    : lower_image_load(c, in, view);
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
            c->all_alive |= c->entry_block && exec_full(c);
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

/* What a vertex of the primitive exported. */
static uint32_t vertex_param(SpvCtx *c, uint32_t loc, uint32_t vertex,
                             uint32_t chan)
{
    uint32_t ptr = new_id(c);

    if (!c->v_vert[loc]) {
        c->v_vert[loc] = new_id(c);
        decorate(c, c->v_vert[loc], DecLocation, loc);
        EMIT(&c->dec, OpDecorate, c->v_vert[loc], DecPerVertex);
        declare_var(&c->types, c->t_ptr_in_verts, c->v_vert[loc], ScInput);
        c->io[c->nio++] = c->v_vert[loc];
    }
    EMIT(&c->body, OpAccessChain, c->t_ptr_in_f32, ptr, c->v_vert[loc],
         K(vertex), K(chan));
    return load(c, c->t_f32, ptr);
}

/* V_INTERP_* with the barycentrics that the program itself has in VGPRs. */
static bool lower_interp_bary(SpvCtx *c, const RdnaInsn *in, uint32_t loc,
                              bool raw)
{
    uint32_t p0, delta;

    if (in->alu == 2u) {
        uint32_t vertex = ((in->vsrc[0] & 3u) + 1u) % 3u;

        p0 = vertex_param(c, loc, vertex, in->chan);
        if (vertex && !raw) {
            p0 = F2(OpFSub, p0, vertex_param(c, loc, 0, in->chan));
        }
        wr_v(c, in->dst, as_u(c, p0));
        return true;
    }
    p0 = vertex_param(c, loc, 0, in->chan);
    delta = F2(OpFSub, vertex_param(c, loc, in->alu + 1u, in->chan), p0);
    delta = F2(OpFMul, delta, as_f(c, rd(c, 256u + (in->vsrc[0] & 255u), 0)));
    if (in->alu) {                      /* P2 adds to what P1 left */
        p0 = as_f(c, rd(c, 256u + in->dst, 0));
    }
    wr_v(c, in->dst, as_u(c, F2(OpFAdd, p0, delta)));
    return true;
}

static bool lower_interp(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t cntl, loc, vec;
    bool flat;

    if (c->stage != PROSPERO_STAGE_PS || in->attr >= 32u) {
        return reject(c, "interpolation outside a pixel shader");
    }
    if (in->alu > 2u) {
        return reject(c, "16-bit interpolation");
    }
    cntl = c->opt->ps_input_cntl[in->attr];
    loc = cntl & 0x1fu;
    flat = cntl & (1u << 10);
    if (loc < c->opt->nparams && in->alu == 2u && rdna_param_per_vertex(cntl)) {
        if (!c->bary) {
            c->want_bary = true;
            return reject(c, "values of single vertices");
        }
        return lower_interp_bary(c, in, loc, true);
    }
    /* P10 and P20 of a constant attribute are 0; P0 is its value. */
    if (in->alu == 2u && (in->vsrc[0] & 3u) != 2u &&
        (flat || (cntl & (1u << 5)) || loc >= c->opt->nparams)) {
        wr_v(c, in->dst, K(0));
        return true;
    }
    if ((cntl & (1u << 5)) || loc >= c->opt->nparams) {
        uint32_t def = (cntl >> 8) & 3u;
        bool one = in->chan < 3u ? (def & 2u) : (def & 1u);
        wr_v(c, in->dst, K(one ? 0x3f800000u : 0u));
        return true;
    }
    if (c->bary && !flat) {
        return lower_interp_bary(c, in, loc, false);
    }
    /*
     * P0, P10 and P20 of a smooth attribute are per vertex values: they need
     * VK_KHR_fragment_shader_barycentric.
     */
    if (in->alu == 2u && !flat) {
        c->want_bary = true;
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

/*
 * S_MOVREL*: the register number comes from M0.  An index past the SGPRs reads
 * s0 and a write there is dropped, as exec_smovrel().
 */
static bool lower_smovrel(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t m0 = load(c, c->t_u32, sgpr_ptr(c, 124u)), si = K(0), di = K(0);
    uint32_t n = in->dst_wide ? 2u : 1u, i, val[2];

    if (in->alu == RDNA_SREL_SOURCE) {
        si = m0;
    } else if (in->alu == RDNA_SREL_DEST) {
        di = m0;
    } else {
        si = U2(OpBitwiseAnd, m0, K(0x3ffu));
        di = U2(OpBitwiseAnd, U2(OpShiftRightLogical, m0, K(16)), K(0x3ffu));
    }
    regs_flush(c);
    for (i = 0; i < n; i++) {
        uint32_t at = U2(OpIAdd, K(in->src[0] + i), si);

        at = sel(c, B2(OpULessThan, at, K(106u)), at, K(0));
        val[i] = load(c, c->t_u32, op2(c, OpAccessChain, c->t_ptr_fn_u32,
                                       c->v_sgpr, at));
    }
    for (i = 0; i < n; i++) {
        uint32_t at = U2(OpIAdd, K(in->dst + i), di);
        uint32_t ok = B2(OpULessThan, at, K(106u));
        uint32_t ptr = op2(c, OpAccessChain, c->t_ptr_fn_u32, c->v_sgpr,
                           sel(c, ok, at, K(0)));

        store(c, ptr, sel(c, ok, val[i], load(c, c->t_u32, ptr)));
    }
    regs_forget(c, 0, REG_VGPR);
    for (i = in->dst; i < 106u; i++) {
        c->origin[i] = ORIGIN_NONE;
    }
    return true;
}

static bool lower_vswap(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t src = in->src[0] - 256u, m0, pd, ps, d, s;

    if (!in->alu) {
        d = rd(c, 256u + (in->dst & 255u), 0);
        s = rd(c, in->src[0], in->lit);
        wr_v(c, in->dst, s);
        wr_v(c, src, d);
        return true;
    }
    m0 = load(c, c->t_u32, sgpr_ptr(c, 124u));
    rd(c, in->src[0], in->lit);             /* checks the first register */
    regs_flush(c);
    pd = vgpr_ptr_at(c, in->dst,
                     U2(OpBitwiseAnd, U2(OpShiftRightLogical, m0, K(16)),
                        K(0x3ffu)));
    ps = vgpr_ptr_at(c, src, U2(OpBitwiseAnd, m0, K(0x3ffu)));
    d = load(c, c->t_u32, pd);
    s = load(c, c->t_u32, ps);
    store(c, pd, sel(c, exec_bool(c), s, d));
    store(c, ps, sel(c, exec_bool(c), d, load(c, c->t_u32, ps)));
    regs_forget(c, REG_VGPR, REG_SCC);
    return true;
}

static void lds_barrier(SpvCtx *c)
{
    c->lds_open = 0;
    /* Workgroup execution and memory scope,
     * AcquireRelease | UniformMemory | WorkgroupMemory. */
    EMIT(&c->body, OpControlBarrier, K(2), K(2), K(0x148));
}

static uint32_t lds_ptr(SpvCtx *c, uint32_t word)
{
    uint32_t ptr = new_id(c);

    EMIT(&c->body, OpAccessChain, c->t_ptr_lds, ptr, c->v_lds, word);
    return ptr;
}

/* A forward-only multi-wave program visits every PC guard once. Close
 * the guard before a collective so even waves skipping this block arrive.
 * The condition dominates both guards. No block-local SSA value may cross
 * the split except via a register or Workgroup storage. */
static void wave_sync(SpvCtx *c)
{
    if (c->wave_threads > 64) {
        for (uint32_t i = 0; i < REG_SLOTS; i++) {
            if (c->reg.val[i]) {
                c->reg_was[i] = c->reg.val[i];
            }
        }
        end_if(c, c->block_merge);
        lds_barrier(c);
        c->block_merge = begin_if(c, c->block_cond);
    } else {
        lds_barrier(c);
    }
}

/*
 * Both halves of a wave tell each other a word, or two, with one barrier: two
 * sets of words take turns. The set written now was last read before the
 * barrier of the round in between, so nobody still needs it. Only a half's
 * first lane writes. Every lane takes part in every round, so all agree on
 * whose turn it is.
 */
static void wave_round2(SpvCtx *c, const uint32_t *word, unsigned n,
                        uint32_t *lo, uint32_t *hi)
{
    uint32_t turn = load(c, c->t_u32, c->v_ballot);
    uint32_t at = U2(OpIAdd, K(c->ballot_at), turn);
    uint32_t merge = begin_if(c, B2(OpIEqual, c->wave_shift, K(0)));
    uint32_t half = U2(OpIAdd, at, shr_k(c, c->wave_lane, 5));
    unsigned i;

    for (i = 0; i < n; i++) {
        store(c, lds_ptr(c, i ? U2(OpIAdd, half, K(2u * i)) : half), word[i]);
    }
    end_if(c, merge);
    lds_barrier(c);
    for (i = 0; i < n; i++) {
        lo[i] = load(c, c->t_u32,
                     lds_ptr(c, i ? U2(OpIAdd, at, K(2u * i)) : at));
        hi[i] = load(c, c->t_u32, lds_ptr(c, U2(OpIAdd, at, K(2u * i + 1u))));
    }
    store(c, c->v_ballot, U2(OpBitwiseXor, turn, K(4)));
}

static void wave_round(SpvCtx *c, uint32_t word, uint32_t *lo, uint32_t *hi)
{
    wave_round2(c, &word, 1, lo, hi);
}

/*
 * READFIRSTLANE by the lanes' own bits of EXEC: each half offers what its
 * first active lane has, and says whether it has one. With none in the whole
 * wave it is lane 0's.
 */
static uint32_t wave_first(SpvCtx *c, uint32_t src)
{
    uint32_t ballot = new_id(c), word[2], lo[2], hi[2], at;

    EMIT(&c->body, OpGroupNonUniformBallot, c->t_uvec4, ballot, K(3),
         exec_bool(c));
    word[0] = extract(c, c->t_u32, ballot, 0);
    at = sel(c, nz(c, word[0]), ext1(c, GlslFindILsb, c->t_u32, word[0]),
             K(0));
    word[1] = new_id(c);
    EMIT(&c->body, OpGroupNonUniformShuffle, c->t_u32, word[1], K(3), src, at);
    wave_round2(c, word, 2, lo, hi);
    return sel(c, b_and(c, b_not(c, nz(c, lo[0])), nz(c, hi[0])),
               hi[1], lo[1]);
}

/* Collect active compare/carry bits from both halves of a full wave.
 * The last two words are private to the lowering, outside guest LDS bounds.
 * All lanes execute each collective, including lanes with zero EXEC. */
static void wr_wave_mask(SpvCtx *c, uint32_t dst, uint32_t bit)
{
    uint32_t lo, hi, ptr, merge;

    if (!c->wave64) {
        wr_s(c, dst, bit);
        if (c->mask_pair && is_sgpr_code(dst) && is_sgpr_code(dst + 1u)) {
            wr_s(c, dst + 1u, K(0));    /* RE3 counts the bits of both */
        }
        return;
    }
    if (dst > 126 || (dst & 1)) {
        reject(c, "unaligned wave mask destination");
        return;
    }
    if (c->own & OWN_MASK) {
        /* Nobody looks at another lane's bit: no need to ask for it. */
        uint32_t word = U2(OpISub, K(0), bit);

        wr_s(c, dst, word);
        wr_s(c, dst + 1u, word);
        return;
    }
    if (c->wave_threads > 64) {
        /* One zero-initialized pair per wave per instruction. There are
         * no back edges, so a skipped ballot cannot leave a stale value. */
        uint32_t offset = c->wave_scratch;
        uint32_t slot = U2(OpIAdd, K(offset), shr_k(c, c->wave_lane, 5));

        c->wave_scratch += c->wave_threads / 32;
        if (c->wave_scratch > c->wave_scratch_end) {
            reject(c, "wave ballot storage exhausted");
            return;
        }
        if (c->sub32) {
            uint32_t ballot = new_id(c);

            EMIT(&c->body, OpGroupNonUniformBallot, c->t_uvec4, ballot, K(3),
                 nz(c, bit));
            merge = begin_if(c, B2(OpIEqual, c->wave_shift, K(0)));
            store(c, lds_ptr(c, slot), extract(c, c->t_u32, ballot, 0));
            end_if(c, merge);
        } else {
            spv_atomic(c, true, lds_ptr(c, slot), RDNA_A_OR,
                       U2(OpShiftLeftLogical, bit, c->wave_shift), K(0));
        }
        wave_sync(c);
        slot = U2(OpIAdd, K(offset), shr_k(c, c->wave_base, 5));
        lo = lds_ptr(c, slot);
        hi = lds_ptr(c, U2(OpIAdd, slot, K(1)));
        wr_s(c, dst, load(c, c->t_u32, lo));
        wr_s(c, dst + 1, load(c, c->t_u32, hi));
        return;
    }
    if (c->ballot_at) {
        /* A half is a subgroup, in the order of its lanes: see init_lds(). */
        uint32_t ballot = new_id(c);

        EMIT(&c->body, OpGroupNonUniformBallot, c->t_uvec4, ballot, K(3),
             nz(c, bit));
        wave_round(c, extract(c, c->t_u32, ballot, 0), &lo, &hi);
        wr_s(c, dst, lo);
        wr_s(c, dst + 1, hi);
        return;
    }
    lo = lds_ptr(c, K(c->lds_words));
    hi = lds_ptr(c, K(c->lds_words + 1));
    merge = begin_if(c, B2(OpIEqual, c->wave_lane, K(0)));
    store(c, lo, K(0));
    store(c, hi, K(0));
    end_if(c, merge);
    lds_barrier(c);
    ptr = lds_ptr(c, sel(c, c->wave_low, K(c->lds_words), K(c->lds_words + 1)));
    spv_atomic(c, true, ptr, RDNA_A_OR,
               U2(OpShiftLeftLogical, bit, c->wave_shift), K(0));
    lds_barrier(c);
    wr_s(c, dst, load(c, c->t_u32, lo));
    wr_s(c, dst + 1, load(c, c->t_u32, hi));
    lds_barrier(c);
}

/* The local ID of the guest lane that an invocation stands for. */
static uint32_t local_of_lane(SpvCtx *c)
{
    uint32_t lane = U2(OpIAdd, shl_k(c, load(c, c->t_u32, c->v_subgroup), 5),
                       load(c, c->t_u32, c->v_sublane));
    uint32_t nx = MAX(1u, c->opt->local[0]), ny = MAX(1u, c->opt->local[1]);
    uint32_t row = U2(OpUDiv, lane, K(nx)), id = new_id(c);

    EMIT(&c->body, OpCompositeConstruct, c->t_uvec3, id,
         U2(OpUMod, lane, K(nx)), U2(OpUMod, row, K(ny)),
         U2(OpUDiv, row, K(ny)));
    return id;
}

static void init_lds(SpvCtx *c, uint32_t lid, uint32_t threads)
{
    uint32_t x = extract(c, c->t_u32, lid, 0);
    uint32_t y = extract(c, c->t_u32, lid, 1);
    uint32_t z = extract(c, c->t_u32, lid, 2);
    uint32_t row = U2(OpIAdd, y, U2(OpIMul, z, K(c->opt->local[1])));
    uint32_t lane = U2(OpIAdd, x, U2(OpIMul, row, K(c->opt->local[0])));

    if (c->wave64) {
        c->wave_lane = lane;
        c->wave_shift = and_k(c, lane, 31);
        c->wave_low = B2(OpIEqual, and_k(c, lane, 32), K(0));
        c->wave_base = and_k(c, lane, ~63u);
        /* Lanes that a small group does not have are off. */
        store(c, sgpr_ptr(c, 126),
              K(threads < 32u ? (1u << threads) - 1u : ~0u));
        store(c, sgpr_ptr(c, 127),
              K(threads <= 32u ? 0u
                : threads < 64u ? (1u << (threads - 32u)) - 1u : ~0u));
    }

    /* The interpreter clears LDS once per group. Distribute that work. */
    uint32_t words = c->wave_threads > 64 ? c->wave_scratch_end : c->lds_words;
    for (uint32_t i = 0; i < words; i += threads) {
        uint32_t word = U2(OpIAdd, lane, K(i));
        uint32_t merge = 0;

        if (i + threads > words) {
            merge = begin_if(c, B2(OpULessThan, word, K(words)));
        }
        store(c, lds_ptr(c, word), K(0));
        if (merge) {
            end_if(c, merge);
        }
    }
    lds_barrier(c);
}

/* For a comparison: a barrier before every access, loads too. */
static bool lds_every_access(void)
{
    static int on = -1;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_LDS_ORDER"), "0") == 0;
    }
    return on;
}

static bool lower_ds(SpvCtx *c, const RdnaInsn *in)
{
    uint32_t base, active, merged, scale = in->ds_st64 ? 256u : 4u;
    uint32_t offsets[2] = { in->offset, in->offset1 };
    uint32_t width = in->elem_bytes;

    if (!c->v_lds || in->gds || (width != 1 && width != 2 && width != 4)) {
        return reject(c, "unsupported LDS/GDS access");
    }
    if (c->pixel_lds) {
        uint32_t slot = lds_ptr(c, K((in->offset | in->offset1 << 8) >> 8));

        merged = begin_if(c, exec_bool(c));
        if (in->mem_op == RDNA_M_LOAD) {
            store(c, vgpr_ptr(c, in->vdst), load(c, c->t_u32, slot));
        } else {
            store(c, slot, load(c, c->t_u32, vgpr_ptr(c, in->vdata)));
        }
        end_if(c, merged);
        return true;
    }
    if (in->mem_op == RDNA_M_ATOMIC) {
        switch (in->alu) {
        case RDNA_A_ADD: case RDNA_A_SUB: case RDNA_A_RSUB:
        case RDNA_A_INC: case RDNA_A_DEC:
        case RDNA_A_MIN_I: case RDNA_A_MAX_I:
        case RDNA_A_MIN_U: case RDNA_A_MAX_U:
        case RDNA_A_AND: case RDNA_A_OR: case RDNA_A_XOR:
        case RDNA_A_SWAP: case RDNA_A_CMPSWAP:
        case RDNA_A_FMIN: case RDNA_A_FMAX:
            break;
        default:
            return reject(c, "unsupported LDS atomic");
        }
        if (width != 4 || in->count != 1 || in->ds_two) {
            return reject(c, "unsupported LDS atomic width");
        }
    }
    if (c->vertex_lds && width != 4) {
        return reject(c, "narrow LDS access from a vertex shader");
    }
    if (in->add_tid && !c->wave64) {
        return reject(c, "LDS access by lane without whole waves");
    }
    if (!in->ds_two) {
        offsets[0] |= offsets[1] << 8;
        scale = 1;
    }
    /* A guest wave can exchange data through DS without S_BARRIER. Its
     * invocations may span multiple host subgroups. Order before masking.
     * Loads behind loads read the same in any order. */
    if (c->wave64) {
        if ((in->mem_op == RDNA_M_LOAD ? c->lds_open & LDS_WRITE
                                       : c->lds_open) || lds_every_access()) {
            wave_sync(c);
        }
        c->lds_open |= in->mem_op == RDNA_M_LOAD ? LDS_READ : LDS_WRITE;
    }
    base = in->add_tid
        ? U2(OpIAdd, and_k(c, load(c, c->t_u32, sgpr_ptr(c, 124u)), 0xffffu),
             shl_k(c, and_k(c, c->wave_lane, 63), 2))
        : load(c, c->t_u32, vgpr_ptr(c, in->vaddr));
    active = exec_bool(c);
    merged = begin_if(c, active);
    for (unsigned k = 0; k < (in->ds_two ? 2u : 1u); k++) {
        for (unsigned i = 0; i < in->count; i++) {
            uint32_t off = offsets[k] * scale + i * 4u;
            uint32_t reg = (in->vdst + k * in->count + i) & 255u;
            uint32_t bytes = c->lds_words * 4;
            uint32_t ok, addr, ptr, inner;
            uint32_t src = (k ? in->data1 : in->vdata) + i;
            uint32_t val = in->mem_op == RDNA_M_LOAD ? 0 :
                load(c, c->t_u32, vgpr_ptr(c, src & 255u));
            uint32_t cmp = K(0);

            /* Snapshot both inputs before clearing a possibly aliased
             * return register. DS_CMPST compares DATA0 and stores DATA1. */
            if (in->mem_op == RDNA_M_ATOMIC && in->alu == RDNA_A_CMPSWAP) {
                cmp = val;
                val = load(c, c->t_u32, vgpr_ptr(c, in->data1));
            }
            if (in->mem_op == RDNA_M_LOAD || in->glc) {
                store(c, vgpr_ptr(c, reg), K(0));
            }
            if (off > bytes - width) {
                continue;
            }
            /* Compare before adding so a wrapped address stays out of range.
             * Replay misaligned accesses through the existing status path. */
            ok = B2(OpULessThanEqual, base, K(bytes - width - off));
            addr = U2(OpIAdd, base, K(off));
            if (width != 1 &&
                low_zeros(c, addr, active, 12) < ctz32(width)) {
                uint32_t bad = nz(c, and_k(c, addr, width - 1));

                if (!c->vertex_lds) {
                    set_status(c, b_and(c, ok, bad));
                }
                ok = b_and(c, ok, b_not(c, bad));
            }
            inner = begin_if(c, ok);
            ptr = lds_ptr(c, shr_k(c, addr, 2));
            if (width < 4) {
                /* Adjacent lanes can write disjoint bytes of the same word.
                 * A plain read-modify-write would lose one of the updates. */
                uint32_t shift = shl_k(c, and_k(c, addr, 3), 3);
                uint32_t bits = width * 8;

                if (in->mem_op == RDNA_M_LOAD) {
                    uint32_t word = new_id(c);
                    uint32_t op = in->sign_ext ? OpBitFieldSExtract : OpBitFieldUExtract;

                    EMIT(&c->body, OpAtomicLoad, c->t_u32, word, ptr, K(2), K(0));
                    store(c, vgpr_ptr(c, reg), op3(c, op, c->t_u32, word, shift, K(bits)));
                } else {
                    uint32_t mask = (1u << bits) - 1u;
                    uint32_t data = U2(OpShiftLeftLogical, and_k(c, val, mask), shift);

                    spv_atomic(c, true, ptr, 0, data, U2(OpShiftLeftLogical, K(mask), shift));
                }
            } else if (in->mem_op == RDNA_M_LOAD) {
                store(c, vgpr_ptr(c, reg), load(c, c->t_u32, ptr));
            } else if (in->mem_op == RDNA_M_STORE) {
                store(c, ptr, val);
            } else {
                uint32_t alu = in->alu == RDNA_A_FMIN ? RDNA_A_AFMIN :
                               in->alu == RDNA_A_FMAX ? RDNA_A_AFMAX : in->alu;
                uint32_t old = spv_atomic(c, true, ptr, alu, val, cmp);

                if (in->glc) {
                    store(c, vgpr_ptr(c, reg), old);
                }
            }
            end_if(c, inner);
        }
    }
    end_if(c, merged);
    return true;
}

/* Exchange the old VGPR value, including when dst aliases src. Reuse
 * storage only after every wave has finished its previous reads. */
static bool wave_exchange(SpvCtx *c, const RdnaInsn *in, bool dpp)
{
    uint32_t src, other, value, delta = 0;
    bool permute = in->kind == RDNA_K_VALUX && !dpp;
    bool first = in->kind == RDNA_K_LANE && in->alu == RDNA_LANE_READFIRST;
    bool alu = dpp && in->alu != RDNA_A_MOV;
    uint32_t cols[2] = { 0 }, skip[2] = { 0 }, zeros[2] = { 0 };

    /* A per-lane selector would make a scalar READLANE result divergent. */
    if (!dpp && (in->src[1] >= 256 || (permute && in->src[2] >= 256))) {
        return reject(c, "non-scalar lane selector");
    }
    if (!dpp && (in->sdwa || in->abs || in->neg || in->clamp || in->omod ||
                 (in->op_sel & (permute ? ~3u : ~0u)) ||
                 in->src[0] < 256 || (!permute && in->dst >= 126))) {
        return reject(c, "unsupported wave exchange operands");
    }
    if (dpp) {
        uint32_t x = in->w[1], ctrl = (x >> 8) & 511u;

        if (in->kind != RDNA_K_VALU || (in->w[0] & 511) != 250 ||
            (x & 0x00f00000) || in->clamp || in->omod) {
            return reject(c, "unsupported wave DPP modifiers");
        }
        if (alu && (rdna_valu_xop(in) || in->sdwa ||
                    in->dst_wide || in->src_wide || in->writes_carry ||
                    in->reads_cin || (in->nsrc > 2 && !in->src2_is_dst))) {
            return reject(c, "unsupported wave DPP operation");
        }
        /* The column mapping is the same in each row. Pack the interpreter's
         * columns as PERMLANE selectors. Row and bank masks and row edges
         * differ by lane: those lanes keep a safe index until the select. */
        for (unsigned i = 0; i < 64; i++) {
            uint32_t bit = 1u << (i & 31);
            unsigned from;
            bool zero;

            if (!rdna_dpp_lane(in, i, &from, &zero)) {
                skip[i / 32] |= bit;
            } else if (zero) {
                zeros[i / 32] |= bit;
            } else if (from / 16 != i / 16) {
                return reject(c, "DPP source outside row");
            } else {
                unsigned at = (i & 7) * 4;

                cols[(i & 15) / 8] &= ~(15u << at);
                cols[(i & 15) / 8] |= (from & 15) << at;
            }
        }
        if ((skip[0] & skip[1]) == ~0u) {
            return reject(c, "unsupported wave DPP permutation");
        }
        switch (ctrl) {
        case 0xb1: delta = 1; break; /* adjacent lanes */
        case 0x4e: delta = 2; break;
        case 0x128: delta = 8; break; /* row_ror:8 */
        case 0x164: delta = 4; break; /* row_xmask:4 */
        }
    }
    if (first && (c->own & OWN_ANY)) {
        wr_s(c, in->dst, wave_first(c, rd(c, in->src[0], in->lit)));
        return true;
    }
    if (!c->sub32) {
        wave_sync(c);
    }
    src = rd(c, in->src[0], in->lit);
    if (!c->sub32) {
        store(c, lds_ptr(c, U2(OpIAdd, K(c->lds_words), c->wave_lane)), src);
        wave_sync(c);
    }
    if (first) {
        uint32_t lo = rd(c, 126, 0), hi = rd(c, 127, 0);

        other = sel(c, nz(c, lo), ext1(c, GlslFindILsb, c->t_u32, lo),
                    sel(c, nz(c, hi), U2(OpIAdd, K(32),
                        ext1(c, GlslFindILsb, c->t_u32, hi)), K(0)));
        other = U2(OpIAdd, c->wave_base, other);
    } else if (dpp && delta) {
        other = U2(OpBitwiseXor, c->wave_lane, K(delta));
    } else if (permute || dpp) {
        uint32_t lo = dpp ? K(cols[0]) : rd(c, in->src[1], in->lit);
        uint32_t hi = dpp ? K(cols[1]) : rd(c, in->src[2], in->lit);
        uint32_t select = sel(c, nz(c, and_k(c, c->wave_lane, 8)), hi, lo);
        uint32_t shift = U2(OpIMul, and_k(c, c->wave_lane, 7), K(4));
        uint32_t col = and_k(c, U2(OpShiftRightLogical, select, shift), 15);
        uint32_t row = and_k(c, c->wave_lane, ~15u);

        if (permute && in->alu == RDNA_X_PERMLANEX16) {
            row = U2(OpBitwiseXor, row, K(16));
        }
        other = U2(OpBitwiseOr, row, col);
    } else {
        other = U2(OpIAdd, c->wave_base, and_k(c, rd(c, in->src[1], in->lit), 63));
    }
    if (c->sub32) {
        /*
         * DPP and PERMLANE stay in a row or go to the one beside it, which is
         * in the same half. For the others each half offers its lane of that
         * number, and all take the one of the right half.
         */
        value = new_id(c);
        if (dpp && delta) {
            EMIT(&c->body, OpGroupNonUniformShuffleXor, c->t_u32, value, K(3),
                 src, K(delta));
        } else {
            EMIT(&c->body, OpGroupNonUniformShuffle, c->t_u32, value, K(3), src,
                 and_k(c, other, 31));
        }
        if (!permute && !dpp) {
            uint32_t lo, hi;

            if (c->ballot_at) {
                wave_round(c, value, &lo, &hi);
                value = sel(c, nz(c, and_k(c, other, 32)), hi, lo);
            } else {
                uint32_t offset = c->wave_scratch;
                uint32_t slot = U2(OpIAdd, K(offset),
                                   shr_k(c, c->wave_lane, 5));
                uint32_t merge;

                c->wave_scratch += c->wave_threads / 32;
                if (c->wave_scratch > c->wave_scratch_end) {
                    return reject(c, "wave exchange storage exhausted");
                }
                /* Keep half-select across wave_sync() in Function storage. */
                store(c, c->v_ballot, and_k(c, other, 32));
                merge = begin_if(c, B2(OpIEqual, c->wave_shift, K(0)));
                store(c, lds_ptr(c, slot), value);
                end_if(c, merge);
                wave_sync(c);
                slot = U2(OpIAdd, K(offset), shr_k(c, c->wave_base, 5));
                lo = load(c, c->t_u32, lds_ptr(c, slot));
                hi = load(c, c->t_u32, lds_ptr(c, U2(OpIAdd, slot, K(1))));
                value = sel(c, nz(c, load(c, c->t_u32, c->v_ballot)), hi, lo);
            }
        }
    } else {
        value = load(c, c->t_u32,
                     lds_ptr(c, U2(OpIAdd, K(c->lds_words), other)));
    }
    if (c->wave_threads == 64 && !c->sub32) {
        /* Subsequent branch consensus and ballots reuse the scratch. */
        lds_barrier(c);
    }
    /* PERMLANE encodes FI and BOUND_CTRL in the low OP_SEL bits. */
    uint32_t policy = dpp ? in->w[1] >> 18 : in->op_sel;
    if ((permute || (dpp && !alu)) && !(policy & 1)) {
        uint32_t mask = sel(c, nz(c, and_k(c, other, 32)),
                            rd(c, 127, 0), rd(c, 126, 0));
        uint32_t active = and_k(c, U2(OpShiftRightLogical, mask,
                                      and_k(c, other, 31)), 1);
        uint32_t missing = policy & 2 ? K(0) : rd(c, 256 + in->dst, 0);

        value = sel(c, nz(c, active), value, missing);
    }
    if (zeros[0] | zeros[1]) {
        value = sel(c, nz(c, wave_bit(c, K(zeros[0]), K(zeros[1]))), K(0), value);
    }
    if (alu) {
        uint32_t flag = 0;
        /* Only a full EXEC has matching inactive-source rules across both
         * backends. Discard partial results otherwise. */
        uint32_t mask = U2(OpBitwiseAnd, rd(c, 126, 0), rd(c, 127, 0));

        set_status(c, B2(OpINotEqual, mask, K(~0u)));
        value = lower_alu(c, in->alu, value,
                          in->nsrc > 1 ? rd(c, in->src[1], in->lit) : K(0),
                          in->src2_is_dst ? rd(c, 256 + in->dst, 0) : K(0),
                          K(0), &flag);
        if (!value) {
            return reject(c, "unsupported wave DPP operation");
        }
    }
    if (skip[0] | skip[1]) {
        value = sel(c, nz(c, wave_bit(c, K(skip[0]), K(skip[1]))),
                    rd(c, 256 + in->dst, 0), value);
    }
    if (dpp || permute) {
        wr_v(c, in->dst, value);
    } else {
        wr_s(c, in->dst, value);
    }
    return true;
}

/* EXEC, or a register that the program puts back into it */
static bool holds_exec(const SpvCtx *c, uint32_t reg)
{
    uint32_t i;

    for (i = 0; reg != 126u && i < c->ninsns; i++) {
        const RdnaInsn *o = &c->insns[i];

        if (o->kind == RDNA_K_SALU && o->alu == RDNA_A_MOV &&
            o->dst == 126u && o->src[0] == reg) {
            return true;
        }
    }
    return reg == 126u;
}

/*
 * A loop over the values that the lanes of a VGPR hold: it takes the value of
 * a live lane, the first one, and goes on with the lanes that have the same.
 * Each lane gets its turn, so one that runs by itself takes its own value.
 * That is what the comparison right behind the read says.
 */
static bool reads_own_lane(const SpvCtx *c, const RdnaInsn *in)
{
    uint32_t at = (uint32_t)(in - c->insns), i, k, mask;

    for (i = at + 1u; i < c->ninsns && !c->leader[i]; i++) {
        const RdnaInsn *o = &c->insns[i];

        if (o->kind == RDNA_K_VCMP && o->alu == RDNA_C_EQ && !o->dpp &&
            o->src_sel[0] >= 6u && o->src_sel[1] >= 6u && !o->abs && !o->neg &&
            ((o->src[0] == in->dst && o->src[1] == in->src[0]) ||
                        (o->src[1] == in->dst && o->src[0] == in->src[0]))) {
            break;
        }
        if (o->kind != RDNA_K_NOP && o->kind != RDNA_K_VCMP &&
            (o->kind != RDNA_K_LANE || o->alu > RDNA_LANE_READ ||
             o->src[1] == in->dst || o->src[0] == in->dst)) {
            return false;
        }
        if (o->kind == RDNA_K_VCMP && (o->src[0] == in->dst ||
                                       o->src[1] == in->dst)) {
            return false;
        }
    }
    if (i >= c->ninsns || c->leader[i]) {
        return false;
    }
    if (in->alu == RDNA_LANE_READFIRST) {
        return true;
    }
    /* The lane is the lowest bit of a copy of EXEC. */
    for (i = at;; i--) {
        const RdnaInsn *o = &c->insns[i];

        if (i < at && o->kind == RDNA_K_SALU && o->dst == in->src[1]) {
            if (o->alu != RDNA_A_FF1) {
                return false;
            }
            mask = o->src[0];
            break;
        }
        if (i < at && o->kind != RDNA_K_NOP && o->kind != RDNA_K_SALU &&
            (o->kind != RDNA_K_LANE || o->dst == in->src[1])) {
            return false;
        }
        if (!i || c->leader[i]) {
            return false;
        }
    }
    for (k = 0; k < c->ninsns; k++) {
        const RdnaInsn *o = &c->insns[k];

        if (o->kind == RDNA_K_SALU && o->dst == mask &&
            (o->saveexec || (o->alu == RDNA_A_MOV &&
                             holds_exec(c, o->src[0])))) {
            return true;
        }
    }
    return holds_exec(c, mask);
}

static bool lower_lane(SpvCtx *c, const RdnaInsn *in)
{
    int slot;

    if (in->alu >= RDNA_LANE_MOVRELD) {
        return lower_movrel(c, in);
    }
    if (c->stage == PROSPERO_STAGE_CS) {
        if (!c->wave64 && (in->alu == RDNA_LANE_READFIRST ||
                           in->alu == RDNA_LANE_READ) &&
            in->src[0] >= 256u && reads_own_lane(c, in)) {
            if (in->alu == RDNA_LANE_READ) {
                need_status(c);
                status_or(c, b_and(c, exec_bool(c),
                                   nz(c, rd(c, in->src[1], in->lit))));
            }
            wr_s(c, in->dst, rd(c, in->src[0], 0));
            return true;
        }
        if (!c->wave64) {
            static char msg[64];

            snprintf(msg, sizeof(msg), "lane operation in compute @+0x%x",
                     in->pc * 4u);
            return reject(c, msg);
        }
        if (in->sdwa || in->abs || in->neg || in->clamp || in->omod ||
            in->op_sel) {
            return reject(c, "unsupported lane modifiers");
        }
        /* Adapt the lane select and two half-mask algorithms of simnJS/AnyPS5
         * AnyKyty 4ee1c6d9, EmitWriteLane and V_MBCNT_U32_B32 (GPL v2).
         * Use guest local indices, never the host subgroup lane. */
        if (in->alu == RDNA_LANE_WRITE) {
            uint32_t ptr, lane, hit;

            if (in->src[0] >= 256 || in->src[1] >= 256) {
                return reject(c, "non-scalar WRITELANE operand");
            }
            ptr = vgpr_ptr(c, in->dst);
            lane = and_k(c, rd(c, in->src[1], in->lit), 63);
            hit = B2(OpIEqual, and_k(c, c->wave_lane, 63), lane);
            /* WRITELANE ignores EXEC, even when EXEC is empty. */
            store(c, ptr, sel(c, hit, rd(c, in->src[0], in->lit),
                              load(c, c->t_u32, ptr)));
            return true;
        }
        if (in->alu == RDNA_LANE_MBCNT_LO || in->alu == RDNA_LANE_MBCNT_HI) {
            uint32_t below = U2(OpISub, U2(OpShiftLeftLogical, K(1),
                                           c->wave_shift), K(1));
            uint32_t mask = in->alu == RDNA_LANE_MBCNT_LO
                            ? sel(c, c->wave_low, below, K(~0u))
                            : sel(c, c->wave_low, K(0), below);
            uint32_t bits = U2(OpBitwiseAnd, rd(c, in->src[0], in->lit), mask);

            wr_v(c, in->dst, U2(OpIAdd, op1(c, OpBitCount, c->t_u32, bits),
                                rd(c, in->src[1], in->lit)));
            return true;
        }
        return reject(c, "unsupported wave lane operation");
    }
    slot = in->alu == RDNA_LANE_READ || in->alu == RDNA_LANE_WRITE
           ? spill_slot(c, in) : -1;
    if (slot >= 0 && in->alu == RDNA_LANE_WRITE) {      /* whatever EXEC says */
        int from = in->src[0] < 128u ? origin_of(c, in->src[0]) : ORIGIN_NONE;

        store(c, spill_ptr(c, slot), rd(c, in->src[0], in->lit));
        c->origin[128 + slot] = from < 0 ? ORIGIN_NONE : (int16_t)from;
        return true;
    }
    if (slot >= 0 && in->dst < 126u) {
        wr_s(c, in->dst, load(c, c->t_u32, spill_ptr(c, slot)));
        c->origin[in->dst] = c->origin[128 + slot];
        return true;
    }
    switch (in->alu) {
    case RDNA_LANE_READ:                /* see pixel_reduction_step() */
        if (c->stage != PROSPERO_STAGE_PS || in->src[0] < 256 ||
            in->src[1] >= 256 || in->dst >= 126) {
            return reject(c, "lane read or write");
        }
        /* fall through */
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

/*
 * A pixel shader runs without its guest wave: which pixels share one is up to
 * the hardware. Reductions over a wave (RE3 merges the light masks of a tile
 * and visits every light in the result) see a wave made of copies of this
 * pixel. OR, AND, minimum and maximum of equal values are that value, whatever
 * the row shifts, so each step leaves the register as it is. A sum is not.
 */
static bool pixel_reduction_step(const RdnaInsn *in)
{
    return in->kind == RDNA_K_VALU && in->dpp && !in->sdwa &&
           (in->w[0] & 511u) == 250u && (in->w[1] >> 8 & 511u) >= 0x100u &&
           !(in->w[1] & 0x00f80000u) && !in->clamp && !in->omod &&
           !in->dst_wide && !in->src_wide && !rdna_valu_xop(in) &&
           (in->alu == RDNA_A_OR || in->alu == RDNA_A_AND ||
            in->alu == RDNA_A_MIN_U || in->alu == RDNA_A_MAX_U ||
            in->alu == RDNA_A_MIN_I || in->alu == RDNA_A_MAX_I) &&
           in->src[0] == 256u + in->dst && in->src[1] == 256u + in->dst;
}

/*
 * The group of a culling NGG program is one vertex (see vertex_lds): this is
 * lane 0, and the lanes it exchanges values with when it compacts the group
 * are empty and read as 0. Returns false if the normal lowering applies.
 */
static bool lower_single_lane(SpvCtx *c, const RdnaInsn *in)
{
    bool plain = !in->sdwa && !in->abs && !in->neg && !in->clamp && !in->omod;
    unsigned from;
    bool zero;

    if (in->dpp) {
        /* spv_dpp_src0() has the source; a masked lane keeps its register. */
        return !rdna_dpp_lane(in, 0, &from, &zero) &&
               in->kind == RDNA_K_VALU && !in->dst_wide && !in->writes_carry;
    }
    if (in->kind == RDNA_K_VALUX && plain && !(in->op_sel & ~3u) &&
        in->alu == RDNA_X_PERMLANEX16) {
        wr_v(c, in->dst, K(0));                 /* from the other row */
        return true;
    }
    if (in->kind == RDNA_K_VALUX && plain && !(in->op_sel & ~3u) &&
        in->alu == RDNA_X_PERMLANE16) {
        wr_v(c, in->dst, sel(c, B2(OpIEqual,
                                   and_k(c, rd(c, in->src[1], in->lit), 15),
                                   K(0)),
                             rd(c, in->src[0], in->lit), K(0)));
        return true;
    }
    if (in->kind == RDNA_K_LANE && plain && !in->op_sel &&
        in->src[1] < 256 &&
        ((in->alu == RDNA_LANE_READ && in->src[0] >= 256 && in->dst < 126) ||
         (in->alu == RDNA_LANE_WRITE && in->src[0] < 256))) {
        uint32_t first = B2(OpIEqual,
                            and_k(c, rd(c, in->src[1], in->lit), 63), K(0));

        if (in->alu == RDNA_LANE_READ) {
            wr_s(c, in->dst, sel(c, first, rd(c, in->src[0], in->lit), K(0)));
        } else {                                /* whatever EXEC says */
            uint32_t ptr = vgpr_ptr(c, in->dst);

            store(c, ptr, sel(c, first, rd(c, in->src[0], in->lit),
                              load(c, c->t_u32, ptr)));
        }
        return true;
    }
    return false;
}

/*
 * In a compute program the lanes that keep SGPRs stay lanes, as the others of
 * the wave may read them. But what comes back is what was saved: a V# that RE3
 * saves around a loop is still the one from memory.
 */
static void spill_origin(SpvCtx *c, const RdnaInsn *in)
{
    int slot = in->kind == RDNA_K_LANE && (in->alu == RDNA_LANE_READ ||
                                           in->alu == RDNA_LANE_WRITE)
               ? spill_slot(c, in) : -1;

    if (slot < 0) {
        return;
    }
    if (in->alu == RDNA_LANE_WRITE) {
        int from = in->src[0] < 128u ? origin_of(c, in->src[0]) : ORIGIN_NONE;

        c->origin[128 + slot] = from < 0 ? ORIGIN_NONE : (int16_t)from;
    } else if (in->dst < 126u) {
        c->origin[in->dst] = c->origin[128 + slot];
    }
}

static bool lower_insn(SpvCtx *c, const RdnaInsn *in)
{
    c->cur_pc = in->pc;
    if (c->vertex_lds && lower_single_lane(c, in)) {
        return !c->why;
    }
    if (c->stage == PROSPERO_STAGE_PS) {
        if (pixel_reduction_step(in)) {
            return true;
        }
        if (in->kind == RDNA_K_VALUX && !in->dpp && !in->sdwa &&
            (in->alu == RDNA_X_PERMLANE16 || in->alu == RDNA_X_PERMLANEX16) &&
            in->src[0] >= 256 && !in->abs && !in->neg && !in->clamp &&
            !in->omod && !(in->op_sel & ~3u)) {
            wr_v(c, in->dst, rd(c, in->src[0], in->lit));
            return true;
        }
    }
    if (c->wave64 &&
        (in->dpp ||
         (in->kind == RDNA_K_LANE &&
          (in->alu == RDNA_LANE_READ || in->alu == RDNA_LANE_READFIRST)) ||
         (in->kind == RDNA_K_VALUX &&
          (in->alu == RDNA_X_PERMLANE16 || in->alu == RDNA_X_PERMLANEX16)))) {
        return wave_exchange(c, in, in->dpp);
    }
    if (in->dpp && in->kind != RDNA_K_VALU && in->kind != RDNA_K_VCMP &&
        in->kind != RDNA_K_VALUX && in->kind != RDNA_K_VCMPX) {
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
            /* Only ADD_U32 can leave a new immediate carry for ADDC. */
            if (in->alu != RDNA_A_ADD) {
                c->last_add_node = ORIGIN_NONE;
            }
            c->scc_node = ORIGIN_NONE;
            c->add_sum = ORIGIN_NONE;
            if (ok && in->alu == RDNA_A_ADD && is_sgpr_code(in->dst) &&
                c->origin[in->dst] >= 0) {
                int16_t id = c->origin[in->dst];
                const RdnaSpirvNode *sum = &c->mod->nodes[id];

                if (sum->kind == RDNA_NODE_ALU && sum->value == RDNA_A_ADD) {
                    c->add_sum = id;
                }
            }
        }
        return ok;
    }
    case RDNA_K_SCMP: {
        uint32_t a = rd(c, in->src[0], in->lit);
        uint32_t b = rd(c, in->src[1], in->lit);
        uint32_t res;
        if (in->cmp_type == RDNA_T_U64) {
            uint32_t lo = U2(OpBitwiseXor, a, b);
            uint32_t hi = U2(OpBitwiseXor, rd_hi(c, in->src[0]),
                             rd_hi(c, in->src[1]));
            uint32_t diff;

            if (c->own & OWN_ANY) {     /* a lane knows of its bits alone */
                uint32_t ballot = new_id(c);

                EMIT(&c->body, OpGroupNonUniformBallot, c->t_uvec4, ballot,
                     K(3), nz(c, wave_bit(c, lo, hi)));
                wave_round(c, extract(c, c->t_u32, ballot, 0), &lo, &hi);
            }
            diff = U2(OpBitwiseOr, lo, hi);
            res = compare(c, in->alu, RDNA_T_U32, diff, K(0));
        } else {
            res = compare(c, in->alu, in->cmp_type, a, b);
        }
        if (!res) {
            return reject(c, "scalar compare predicate");
        }
        store(c, c->v_scc, from_bool(c, res));
        c->last_add_node = ORIGIN_NONE;
        c->add_sum = ORIGIN_NONE;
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
    case RDNA_K_VALUX:
        return lower_valux(c, in, in->alu);
    case RDNA_K_VCMPX:
        return lower_vcmpx(c, in);
    case RDNA_K_VOP3P:
        return lower_vop3p(c, in);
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
        /*
         * The address comes from the uniform block. As a constant it would
         * give every copy of a program in guest memory a host pipeline of its
         * own, and those can take seconds to build.
         */
        uint32_t off = (in->pc + 1u) * 4u, lo, hi;
        int nlo = node_add(c, RDNA_NODE_PC, 0, 0, 0);
        int nhi = node_add(c, RDNA_NODE_PC, 0, 0, 1);

        pc_value(c, off, &lo, &hi);
        wr_s(c, in->dst, lo);
        if (is_sgpr_code(in->dst)) {
            c->origin[in->dst] = nlo < 0 ? ORIGIN_NONE :
                (int16_t)node_add(c, RDNA_NODE_ADD, (uint16_t)nlo, 0, off);
        }
        if (in->dst_wide) {
            wr_s(c, in->dst + 1u, hi);
            if (is_sgpr_code(in->dst + 1u)) {
                c->origin[in->dst + 1u] = nlo < 0 || nhi < 0 ? ORIGIN_NONE :
                    (int16_t)node_add(c, RDNA_NODE_ADDC, (uint16_t)nlo,
                                      (uint16_t)nhi, off);
            }
        }
        return true;
    }
    case RDNA_K_SWAPPC:         /* jumps are emitted by the caller */
    case RDNA_K_SETPC:
    case RDNA_K_CALL:
    case RDNA_K_TRAP:
        return true;
    case RDNA_K_SUBVLOOP:
        /*
         * A wave of one lane runs the body once: the start stores no waiting
         * half and the end falls through.
         */
        if (!in->alu) {
            wr_s(c, in->dst, sel(c, exec_bool(c), K(0), rd(c, in->dst, 0)));
        }
        return true;
    case RDNA_K_SMOVREL:
        return lower_smovrel(c, in);
    case RDNA_K_WREXEC: {
        uint32_t exec = load(c, c->t_u32, c->v_exec), flag;
        uint32_t v = lower_alu(c, in->alu, rd(c, in->src[0], in->lit), exec,
                               K(0), K(0), &flag);

        v = U2(OpBitwiseAnd, v, K(1));
        wr_s(c, in->dst, v);
        if (in->dst_wide && is_sgpr_code(in->dst)) {
            wr_s(c, in->dst + 1u, K(0));
        }
        store(c, c->v_exec, v);
        store(c, c->v_scc, v);
        c->last_add_node = ORIGIN_NONE;
        c->add_sum = ORIGIN_NONE;
        c->scc_node = ORIGIN_NONE;
        return true;
    }
    case RDNA_K_VSWAP:
        return lower_vswap(c, in);
    case RDNA_K_BARRIER:
        return true; /* emitted at the converged block boundary */
    case RDNA_K_FLAT:
        return lower_flat(c, in);
    case RDNA_K_BVH:
        return lower_bvh(c, in);
    case RDNA_K_DS:
        return lower_ds(c, in);
    default: {
        static char msg[96];
        snprintf(msg, sizeof(msg),
                 "%s instruction %s op 0x%x (0x%08x) @+0x%x",
                 in->kind == RDNA_K_INVALID ? "unknown" : "unsupported",
                 rdna_enc_name(in->enc), in->op, in->w[0], in->pc * 4u);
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

/*
 * AgcCompositor's delay program (delay_shift): it loads a dword, loops over a
 * sleep sled and stores the dword shifted. The loop is only scalar and leaves
 * s0-s6 alone, so nothing of it reaches the store.
 */
static bool is_delay_shift(const RdnaInsn *insns, uint32_t n,
                           const RdnaSpirvOptions *opt)
{
    static const uint32_t head[] = {
        0xd7460000u, 0x04010807u,       /* v_lshl_add_u32 v0, s7, 4, v0 */
        0xbeeb0380u,                    /* s_mov_b32 vcc_hi, 0 */
        0xe000e000u, 0x80400100u,       /* buffer_load_format_x v1, s[0:3] */
    };
    static const uint32_t tail[] = {
        0xbf8c3f70u,                    /* s_waitcnt */
        0x2c02029fu,                    /* v_lshrrev_b32 v1, 31, v1 */
        0x4a020204u,                    /* v_add_nc_u32 v1, s4, v1 */
        0xe010e000u, 0x80000100u,       /* buffer_store_format_x v1, s[0:3] */
        0xbf810000u,                    /* s_endpgm */
    };
    uint32_t first = 0, last, end, i, k, at;
    bool swap = false;

    if (opt->stage != PROSPERO_STAGE_CS || opt->local[0] != 16u ||
        opt->local[1] != 1u || opt->local[2] != 1u ||
        ((opt->rsrc2 >> 1) & 0x1fu) != 7u || !(opt->rsrc2 & (1u << 7))) {
        return false;                   /* s7 is TGID_X */
    }
    if (n && insns[0].kind == RDNA_K_NOP) {
        first = 1;                      /* s_inst_prefetch */
    }
    for (end = first; end < n && insns[end].kind != RDNA_K_ENDPGM; end++) {
    }
    if (end == n || end < first + 8u) {
        return false;
    }
    for (i = first, at = 0; at < ARRAY_SIZE(head); i++) {
        for (k = 0; k < insns[i].len; k++, at++) {
            if (at >= ARRAY_SIZE(head) || insns[i].w[k] != head[at]) {
                return false;
            }
        }
    }
    first = i;
    last = end - 4u;
    for (i = last, at = 0; i <= end; i++) {
        for (k = 0; k < insns[i].len; k++, at++) {
            if (at >= ARRAY_SIZE(tail) || insns[i].w[k] != tail[at]) {
                return false;
            }
        }
    }
    for (i = first; i < last; i++) {
        const RdnaInsn *in = &insns[i];

        switch (in->kind) {
        case RDNA_K_NOP:
        case RDNA_K_SCMP:
            break;
        case RDNA_K_BRANCH:
            if ((int64_t)in->pc + 1 + in->simm < insns[first].pc ||
                (int64_t)in->pc + 1 + in->simm > insns[last].pc) {
                return false;
            }
            break;
        case RDNA_K_SWAPPC:
            k = sled_exit(insns, n, i);
            if (!k || k > last) {
                return false;
            }
            swap = true;
            break;
        case RDNA_K_SMEM:
            if (in->mem_op != RDNA_M_LOAD || in->count != 1u) {
                return false;
            }
            /* fall through */
        case RDNA_K_SALU:
        case RDNA_K_GETPC:
            if (in->saveexec || in->dst < 7u ||
                (in->dst > 9u && in->dst != 106u && in->dst != 107u)) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return swap;
}

/*
 * The program games fill memory with, such as a target they are about to draw
 * to: s4 is TGID_X, and each of the 256 threads stores one dword twice.
 */
static bool is_fill(const uint32_t *code, uint32_t nwords,
                    const RdnaSpirvOptions *opt)
{
    static const uint32_t words[] = {
        0xbfa00001u,                    /* s_inst_prefetch */
        0xd7460002u, 0x04011204u,       /* v_lshl_add_u32 v2, s4, 9, v0 */
        0xf4041a80u, 0xfa000000u,       /* s_load_dwordx2 vcc, s[0:1], 0 */
        0xbf8cc07fu,                    /* s_waitcnt */
        0xf4000035u, 0xfa000000u,       /* s_load_dword s0, vcc, 0 */
        0xbf8cc07fu,
        0x7e020200u,                    /* v_mov_b32 v1, s0 */
        0xf4080201u, 0xfa000000u,       /* s_load_dwordx4 s[8:11], s[2:3], 0 */
        0xbf8cc07fu,
        0xe0702000u, 0x80420102u,       /* buffer_store_dword v1, v2 idxen */
        0x8f6a8904u,                    /* s_lshl_b32 vcc_lo, s4, 9 */
        0xd76d0000u, 0x0401fe6au, 0x100u,   /* v_add3_u32 v0, vcc_lo, 256, v0 */
        0xe0702000u, 0x80420100u,       /* buffer_store_dword v1, v0 idxen */
        0xbf810000u,                    /* s_endpgm */
    };

    return opt->stage == PROSPERO_STAGE_CS && opt->local[0] == 256u &&
           opt->local[1] == 1u && opt->local[2] == 1u &&
           ((opt->rsrc2 >> 1) & 0x1fu) == 4u && (opt->rsrc2 & (1u << 7)) &&
           nwords >= ARRAY_SIZE(words) && !memcmp(code, words, sizeof(words));
}

/*
 * Simple buffer-to-buffer copy compute shader (256 threads/group, 2 dwords per
 * thread = 512 dwords/group): copies buf[0][idx] to buf[1][idx] for
 * idx = (TGID_X << 9) + tid_x and (TGID_X << 9) + 256 + tid_x.
 */
static bool is_copy(const RdnaInsn *insns, uint32_t n,
                    const RdnaSpirvOptions *opt, const RdnaSpirvModule *out)
{
    enum {
        CP_UNK = 0, CP_TID_X, CP_TGID_X, CP_TGID_SHL9,
        CP_IDX0, CP_IDX1, CP_LD0, CP_LD1,
    };
    uint8_t s_tag[128] = { 0 }, v_tag[256] = { 0 };
    uint32_t tgid_s, i, k, loads = 0, stores = 0;
    int32_t load_srsrc = -1, store_srsrc = -1;

    if (opt->stage != PROSPERO_STAGE_CS || opt->local[0] != 256u ||
        opt->local[1] != 1u || opt->local[2] != 1u ||
        !(opt->rsrc2 & (1u << 7)) || (opt->rsrc2 & (1u << 10)) ||
        out->nbuffers != 2u || out->nimages || out->has_loop ||
        out->uses_lds || out->can_fail || out->uses_time ||
        out->uses_pages || out->split_waves ||
        out->buffers[0].written || !out->buffers[1].written) {
        return false;
    }
    for (k = 0; k < 2u; k++) {
        const RdnaSpirvBuffer *b = &out->buffers[k];

        if (b->typed || b->raw_ptr || b->image || b->pages || b->ptr_bytes ||
            b->offset || b->soffset != RDNA_SPIRV_NO_NODE) {
            return false;
        }
    }
    tgid_s = (opt->rsrc2 >> 1) & 0x1fu;
    if (tgid_s >= 126u) {
        return false;
    }
    s_tag[tgid_s] = CP_TGID_X;
    v_tag[0] = CP_TID_X;

    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        uint32_t cv = 0;

        switch (in->kind) {
        case RDNA_K_NOP:
            break;
        case RDNA_K_ENDPGM:
            if (i + 1u != n) {
                return false;
            }
            break;
        case RDNA_K_SMEM:
            for (k = 0; k < in->count; k++) {
                if (in->dst + k < 126u) {
                    s_tag[in->dst + k] = CP_UNK;
                } else {
                    return false;
                }
            }
            break;
        case RDNA_K_SALU:
            if (in->saveexec || in->dst >= 126u ||
                (in->dst_wide && in->dst + 1u >= 126u)) {
                return false;
            }
            if (!in->dst_wide && in->alu == RDNA_A_LSHL &&
                in->src[0] < 126u && s_tag[in->src[0]] == CP_TGID_X &&
                rdna_const_operand(in->src[1], in->lit, &cv) && cv == 9u) {
                s_tag[in->dst] = CP_TGID_SHL9;
            } else if (!in->dst_wide && in->alu == RDNA_A_MOV &&
                       in->src[0] < 126u) {
                s_tag[in->dst] = s_tag[in->src[0]];
            } else {
                s_tag[in->dst] = CP_UNK;
                if (in->dst_wide) {
                    s_tag[in->dst + 1u] = CP_UNK;
                }
            }
            break;
        case RDNA_K_VALU: {
            uint8_t t[3];
            uint32_t cval[3] = { 0, 0, 0 };
            bool is_c[3] = { false, false, false };
            uint8_t res = CP_UNK;

            if (in->dst >= 256u || in->sdwa || in->dpp || in->omod ||
                in->clamp || in->dst_wide || in->abs || in->neg ||
                (in->writes_carry && in->sdst >= 126u)) {
                return false;
            }
            for (k = 0; k < 3u; k++) {
                if (k < in->nsrc) {
                    uint32_t sc = in->src[k];
                    t[k] = sc < 126u ? s_tag[sc]
                           : (sc >= 256u && sc < 512u) ? v_tag[sc - 256u]
                           : CP_UNK;
                    is_c[k] = rdna_const_operand(sc, in->lit, &cval[k]);
                } else {
                    t[k] = CP_UNK;
                }
            }
            if (in->alu == RDNA_A_LSHL_ADD && t[0] == CP_TGID_X &&
                is_c[1] && cval[1] == 9u && t[2] == CP_TID_X) {
                res = CP_IDX0;
            } else if (in->alu == RDNA_A_ADD3) {
                bool has_shl = false, has_256 = false, has_tid = false;

                for (k = 0; k < 3u; k++) {
                    if (t[k] == CP_TGID_SHL9) {
                        has_shl = true;
                    } else if (is_c[k] && cval[k] == 256u) {
                        has_256 = true;
                    } else if (t[k] == CP_TID_X) {
                        has_tid = true;
                    }
                }
                if (has_shl && has_256 && has_tid) {
                    res = CP_IDX1;
                }
            } else if (in->alu == RDNA_A_ADD) {
                if ((t[0] == CP_TGID_SHL9 && t[1] == CP_TID_X) ||
                    (t[1] == CP_TGID_SHL9 && t[0] == CP_TID_X)) {
                    res = CP_IDX0;
                } else if ((t[0] == CP_IDX0 && is_c[1] && cval[1] == 256u) ||
                           (t[1] == CP_IDX0 && is_c[0] && cval[0] == 256u)) {
                    res = CP_IDX1;
                }
            } else if (in->alu == RDNA_A_LSHL && t[0] == CP_TGID_X &&
                       is_c[1] && cval[1] == 9u) {
                res = CP_TGID_SHL9;
            } else if (in->alu == RDNA_A_MOV) {
                res = t[0];
            }
            v_tag[in->dst] = res;
            if (in->writes_carry) {
                s_tag[in->sdst] = CP_UNK;
                if (in->sdst + 1u < 126u) {
                    s_tag[in->sdst + 1u] = CP_UNK;
                }
            }
            break;
        }
        case RDNA_K_BUFFER:
            if (in->count != 1u || in->elem_bytes != 4u || in->formatted ||
                !in->idxen || in->offen || in->offset || in->vaddr >= 256u ||
                in->vdata >= 256u ||
                !rdna_const_operand(in->soffset, in->lit, &cv) || cv != 0u) {
                return false;
            }
            if (in->mem_op == RDNA_M_LOAD) {
                if (load_srsrc < 0) {
                    load_srsrc = (int32_t)in->srsrc;
                } else if (load_srsrc != (int32_t)in->srsrc) {
                    return false;
                }
                if (v_tag[in->vaddr] == CP_IDX0 && !(loads & 1u)) {
                    loads |= 1u;
                    v_tag[in->vdata] = CP_LD0;
                } else if (v_tag[in->vaddr] == CP_IDX1 && !(loads & 2u)) {
                    loads |= 2u;
                    v_tag[in->vdata] = CP_LD1;
                } else {
                    return false;
                }
            } else if (in->mem_op == RDNA_M_STORE) {
                if (store_srsrc < 0) {
                    store_srsrc = (int32_t)in->srsrc;
                } else if (store_srsrc != (int32_t)in->srsrc) {
                    return false;
                }
                if (v_tag[in->vaddr] == CP_IDX0 &&
                    v_tag[in->vdata] == CP_LD0 && !(stores & 1u)) {
                    stores |= 1u;
                } else if (v_tag[in->vaddr] == CP_IDX1 &&
                           v_tag[in->vdata] == CP_LD1 && !(stores & 2u)) {
                    stores |= 2u;
                } else {
                    return false;
                }
            } else {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return loads == 3u && stores == 3u && load_srsrc >= 0 &&
           store_srsrc >= 0 && load_srsrc != store_srsrc;
}

/* Whether the S_SWAPPC_B64 target lies in the sled [first, exit]. */
static uint32_t sled_target_ok(SpvCtx *c, const RdnaInsn *in,
                               uint32_t first_pc, uint32_t exit_pc)
{
    uint32_t lo, hi, target, delta, ok;

    pc_value(c, first_pc * 4u, &lo, &hi);
    target = rd(c, in->src[0], in->lit);
    delta = U2(OpISub, target, lo);
    ok = op2(c, OpLogicalAnd, c->t_bool,
             B2(OpULessThanEqual, delta, K((exit_pc - first_pc) * 4u)),
             B2(OpIEqual, U2(OpBitwiseAnd, delta, K(3)), K(0)));

    /* The sled may cross a 4 GiB boundary: the high half then carries. */
    hi = U2(OpIAdd, hi, sel(c, B2(OpULessThan, target, lo), K(1), K(0)));
    return op2(c, OpLogicalAnd, c->t_bool, ok,
               B2(OpIEqual, rd_hi(c, in->src[0]), hi));
}

/* Report a dispatch the host must not trust (RDNA_SPIRV_BIND_STATUS). */
static void set_status(SpvCtx *c, uint32_t bad)
{
    status_or(c, bad);
}

static void status_or(SpvCtx *c, uint32_t bad)
{
    c->mod->can_fail = true;
    store(c, c->v_missed, or_u(c, load(c, c->t_u32, c->v_missed),
                               from_bool(c, bad)));
}

/*
 * The block a computed jump goes to.  Targets must start a block: any other
 * address, which the interpreter could still run, sets the status word so
 * that the host runs the dispatch in software.
 */
static uint32_t jump_block(SpvCtx *c, const RdnaInsn *insns, uint32_t n,
                           const bool *leader, const int32_t *block_of_pc,
                           uint32_t nblocks, uint32_t lo, uint32_t hi)
{
    uint32_t base_lo, base_hi, delta, high, found = K(nblocks), i;

    pc_value(c, 0, &base_lo, &base_hi);
    delta = U2(OpISub, lo, base_lo);
    high = U2(OpISub, U2(OpISub, hi, base_hi),
              sel(c, B2(OpULessThan, lo, base_lo), K(1), K(0)));
    for (i = 0; i < n; i++) {
        if (leader[i]) {
            found = sel(c, B2(OpIEqual, delta, K(insns[i].pc * 4u)),
                        K((uint32_t)block_of_pc[insns[i].pc]), found);
        }
    }
    found = sel(c, B2(OpIEqual, high, K(0)), found, K(nblocks));
    set_status(c, B2(OpIEqual, found, K(nblocks)));
    return found;
}

/*
 * For every image that is stored to: the images some instruction may load
 * after a store on its way through the program. store_at and image_at hold the
 * slots of each instruction, or -1.
 */
static void find_reloads(RdnaSpirvModule *m, const RdnaInsn *insns, uint32_t n,
                         const uint32_t *target_of, const int16_t *store_at,
                         const int16_t *image_at)
{
    g_autofree bool *seen = g_new(bool, n);
    g_autofree uint32_t *todo = g_new(uint32_t, 2u * n + 2u);
    bool unknown = false;
    uint32_t i;

    for (i = 0; i < n; i++) {
        unknown |= insns[i].kind == RDNA_K_SETPC ||
                   insns[i].kind == RDNA_K_SWAPPC ||
                   insns[i].kind == RDNA_K_CALL ||
                   insns[i].kind == RDNA_K_SUBVLOOP;
    }
    for (i = 0; i < n; i++) {
        uint32_t left = 0;

        if (store_at[i] < 0) {
            continue;
        }
        if (unknown) {
            m->buffers[store_at[i]].image_reload = ~0ull;
            continue;
        }
        memset(seen, 0, n);
        todo[left++] = i + 1u;
        while (left) {
            uint32_t at = todo[--left];

            while (at < n && !seen[at]) {
                const RdnaInsn *in = &insns[at];

                seen[at] = true;
                if (image_at[at] >= 0) {
                    m->buffers[store_at[i]].image_reload |=
                        1ull << image_at[at];
                }
                if (in->kind == RDNA_K_ENDPGM) {
                    break;
                }
                if (in->kind == RDNA_K_BRANCH) {
                    todo[left++] = target_of[at];
                    if (in->alu == RDNA_BR_ALWAYS) {
                        break;
                    }
                }
                at++;
            }
        }
    }
}

/*
 * Forward CFG analysis for CS image stores: marks b->image_full_write on 2D
 * write-only image buffers where every pixel (gid.x, gid.y) within
 * [0, full_w) x [0, full_h) is guaranteed to execute image_store on every path
 * to ENDPGM (with EXEC either untouched/restored to -1 or masked solely by
 * bounds checks gid.x < w_node && gid.y < h_node).
 */
typedef struct CsFullBound {
    uint16_t w_node, h_node;
    bool w_float, h_float;
} CsFullBound;

typedef struct CsFullState {
    bool reached;
    uint8_t exec_kind;          /* 0 = unknown, 1 = full (-1), 2 = bounds */
    CsFullBound eb;
    uint32_t written;
    uint8_t vtag[256];          /* 0=unk, 1=tid_x, 2=tid_y, 3=gid_x, 4=gid_y, 5=node */
    uint16_t vnode[256];
    bool vfloat[256];
    uint8_t stag[128];          /* 0=unk, 1=tgid_x, 2=tgid_y, 3=tgid_x_shl, 4=tgid_y_shl, 5=cmp_x, 6=cmp_y */
    uint16_t snode[128];
    bool sfloat[128];
} CsFullState;

static void cs_full_meet(CsFullState *dst, const CsFullState *src)
{
    uint32_t r;

    if (!dst->reached) {
        *dst = *src;
        return;
    }
    dst->written &= src->written;
    if (dst->exec_kind != src->exec_kind ||
        dst->eb.w_node != src->eb.w_node ||
        dst->eb.h_node != src->eb.h_node ||
        dst->eb.w_float != src->eb.w_float ||
        dst->eb.h_float != src->eb.h_float) {
        dst->exec_kind = 0;
    }
    for (r = 0; r < 256u; r++) {
        if (dst->vtag[r] &&
            (dst->vtag[r] != src->vtag[r] ||
             (dst->vtag[r] == 5u &&
              (dst->vnode[r] != src->vnode[r] ||
               dst->vfloat[r] != src->vfloat[r])))) {
            dst->vtag[r] = 0;
        }
    }
    for (r = 0; r < 128u; r++) {
        if (dst->stag[r] &&
            (dst->stag[r] != src->stag[r] ||
             (dst->stag[r] >= 5u &&
              (dst->snode[r] != src->snode[r] ||
               dst->sfloat[r] != src->sfloat[r])))) {
            dst->stag[r] = 0;
        }
    }
}

static bool cs_full_apply_bound(CsFullState *s, bool is_y,
                                uint16_t node, bool is_flt)
{
    if (s->exec_kind == 0) {
        return false;
    }
    if (is_y) {
        if (s->eb.h_node != RDNA_SPIRV_NO_NODE &&
            (s->eb.h_node != node || s->eb.h_float != is_flt)) {
            s->exec_kind = 0;
            return false;
        }
        s->eb.h_node = node;
        s->eb.h_float = is_flt;
    } else {
        if (s->eb.w_node != RDNA_SPIRV_NO_NODE &&
            (s->eb.w_node != node || s->eb.w_float != is_flt)) {
            s->exec_kind = 0;
            return false;
        }
        s->eb.w_node = node;
        s->eb.w_float = is_flt;
    }
    s->exec_kind = 2;
    return true;
}

static bool cs_full_match_cmp(const CsFullState *s, const RdnaInsn *in,
                              int16_t n0, int16_t n1,
                              bool *is_y, uint16_t *node, bool *is_flt)
{
    uint32_t g_op, b_op;
    int16_t b_snode;
    uint8_t gt;

    if (in->cmp_type != RDNA_T_U32 || in->sdwa || in->dpp) {
        return false;
    }
    if (in->alu == RDNA_C_LT) {
        g_op = in->src[0];
        b_op = in->src[1];
        b_snode = n1;
    } else if (in->alu == RDNA_C_GT) {
        g_op = in->src[1];
        b_op = in->src[0];
        b_snode = n0;
    } else {
        return false;
    }
    if (g_op < 256u || g_op >= 512u) {
        return false;
    }
    gt = s->vtag[g_op - 256u];
    if (gt != 3u && gt != 4u) {
        return false;
    }
    *is_y = gt == 4u;
    if (b_op >= 256u && b_op < 512u && s->vtag[b_op - 256u] == 5u) {
        *node = s->vnode[b_op - 256u];
        *is_flt = s->vfloat[b_op - 256u];
        return true;
    }
    if (b_op < 128u && b_snode >= 0) {
        *node = (uint16_t)b_snode;
        *is_flt = false;
        return true;
    }
    return false;
}

static void cs_full_clear_vgprs(CsFullState *s, uint32_t base, uint32_t cnt)
{
    uint32_t k;

    for (k = 0; k < cnt && base + k < 256u; k++) {
        s->vtag[base + k] = 0;
    }
}

static void cs_full_clear_sgprs(CsFullState *s, uint32_t base, uint32_t cnt)
{
    uint32_t k;

    for (k = 0; k < cnt && base + k < 126u; k++) {
        s->stag[base + k] = 0;
    }
}

static void find_image_full_writes(RdnaSpirvModule *out,
                                   const RdnaInsn *insns, uint32_t n,
                                   const RdnaSpirvOptions *opt,
                                   const uint32_t *target_of,
                                   const int16_t *store_at,
                                   const int16_t *src0_node,
                                   const int16_t *src1_node,
                                   bool wave64)
{
    g_autofree int16_t *tgt_slot = NULL;
    g_autofree CsFullState *at = NULL;
    CsFullState s;
    CsFullBound slot_bound[32];
    uint8_t slot_dmask[32] = { 0 };
    uint32_t slot_seen = 0, all_written = 0;
    uint32_t tgid_x, tgid_y, lx = 0, ly = 0, ntgts = 0, i, k;
    bool has_cand = false, any_end = false, pow2_x, pow2_y;

    if (opt->stage != PROSPERO_STAGE_CS || out->has_loop || out->can_fail ||
        out->uses_pages || !src0_node || !src1_node ||
        !(opt->rsrc2 & (1u << 7)) || !(opt->rsrc2 & (1u << 8)) ||
        (opt->rsrc2 & (1u << 10)) || !opt->local[0] || !opt->local[1] ||
        opt->local[2] != 1u || n > 8192u) {
        return;
    }
    for (i = 0; i < out->nbuffers && i < 32u; i++) {
        const RdnaSpirvBuffer *b = &out->buffers[i];

        if (b->image && !b->image_sliced && !b->loaded && !b->image_reload) {
            has_cand = true;
            break;
        }
    }
    if (!has_cand) {
        return;
    }
    tgid_x = (opt->rsrc2 >> 1) & 0x1fu;
    tgid_y = tgid_x + 1u;
    if (tgid_y >= 126u) {
        return;
    }
    tgt_slot = g_new(int16_t, n);
    memset(tgt_slot, 0xff, sizeof(int16_t) * n);
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];

        if (in->kind == RDNA_K_SETPC || in->kind == RDNA_K_SWAPPC ||
            in->kind == RDNA_K_CALL || in->kind == RDNA_K_SUBVLOOP ||
            in->kind == RDNA_K_TRAP) {
            return;
        }
        if (in->kind == RDNA_K_BRANCH) {
            if (target_of[i] <= i || target_of[i] >= n) {
                return;
            }
            if (tgt_slot[target_of[i]] < 0) {
                if (ntgts >= 128u) {
                    return;
                }
                tgt_slot[target_of[i]] = (int16_t)ntgts++;
            }
        }
    }
    if (ntgts) {
        at = g_new0(CsFullState, ntgts);
    }
    pow2_x = is_power_of_2(opt->local[0]);
    pow2_y = is_power_of_2(opt->local[1]);
    if (pow2_x) {
        lx = ctz32(opt->local[0]);
    }
    if (pow2_y) {
        ly = ctz32(opt->local[1]);
    }
    memset(&s, 0, sizeof(s));
    s.reached = true;
    s.exec_kind = 1;
    s.eb.w_node = RDNA_SPIRV_NO_NODE;
    s.eb.h_node = RDNA_SPIRV_NO_NODE;
    s.vtag[0] = 1;              /* TID_X */
    s.vtag[1] = 2;              /* TID_Y */
    s.stag[tgid_x] = 1;         /* TGID_X */
    s.stag[tgid_y] = 2;         /* TGID_Y */

    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        uint32_t cv = 0;

        if (tgt_slot[i] >= 0 && at[tgt_slot[i]].reached) {
            if (s.reached) {
                cs_full_meet(&at[tgt_slot[i]], &s);
            }
            s = at[tgt_slot[i]];
        }
        if (!s.reached) {
            continue;
        }
        switch (in->kind) {
        case RDNA_K_NOP:
        case RDNA_K_BARRIER:
        case RDNA_K_SCMP:
            break;
        case RDNA_K_ENDPGM:
            if (!any_end) {
                all_written = s.written;
                any_end = true;
            } else {
                all_written &= s.written;
            }
            s.reached = false;
            break;
        case RDNA_K_BRANCH: {
            uint32_t tgt = target_of[i];

            if (in->alu == RDNA_BR_EXECZ &&
                (s.exec_kind == 1u || s.exec_kind == 2u)) {
                /*
                 * Taken iff EXEC == 0 for the whole wave; under EXEC_FULL or
                 * EXEC_BOUNDS no lane inside [0, w) x [0, h) takes this edge.
                 */
                break;
            }
            cs_full_meet(&at[tgt_slot[tgt]], &s);
            if (in->alu == RDNA_BR_ALWAYS) {
                s.reached = false;
            }
            break;
        }
        case RDNA_K_VCMP: {
            bool is_y = false, is_flt = false;
            uint16_t node = RDNA_SPIRV_NO_NODE;
            bool ok_cmp = cs_full_match_cmp(&s, in, src0_node[i], src1_node[i],
                                            &is_y, &node, &is_flt);

            if (in->cmpx) {
                if (ok_cmp) {
                    cs_full_apply_bound(&s, is_y, node, is_flt);
                } else {
                    s.exec_kind = 0;
                }
            }
            if (!in->cmpx || in->sdst < 126u) {
                if (in->sdst >= 126u) {
                    s.exec_kind = 0;
                } else if (ok_cmp) {
                    s.stag[in->sdst] = is_y ? 6u : 5u;
                    s.snode[in->sdst] = node;
                    s.sfloat[in->sdst] = is_flt;
                    if (in->sdst + 1u < 126u) {
                        s.stag[in->sdst + 1u] = 0;
                    }
                } else {
                    cs_full_clear_sgprs(&s, in->sdst, 2u);
                }
            }
            break;
        }
        case RDNA_K_VCMPX:
            if (in->cmpx || in->sdst >= 126u) {
                s.exec_kind = 0;
            }
            if (in->sdst < 126u) {
                cs_full_clear_sgprs(&s, in->sdst, 2u);
            }
            break;
        case RDNA_K_WREXEC: {
            uint8_t prev_exec = s.exec_kind;

            cs_full_clear_sgprs(&s, in->dst, 2u);
            if (in->alu == RDNA_A_AND && in->src[0] < 126u &&
                (s.stag[in->src[0]] == 5u || s.stag[in->src[0]] == 6u)) {
                cs_full_apply_bound(&s, s.stag[in->src[0]] == 6u,
                                    s.snode[in->src[0]], s.sfloat[in->src[0]]);
            } else {
                s.exec_kind = 0;
            }
            if (prev_exec == 1u && in->dst < 126u) {
                s.stag[in->dst] = 7u;   /* saved full EXEC */
            }
            break;
        }
        case RDNA_K_SALU:
            if (in->dst == 126u && (in->dst_wide || !wave64) && !in->saveexec &&
                ((in->alu == RDNA_A_MOV &&
                  ((rdna_const_operand(in->src[0], in->lit, &cv) &&
                    cv == ~0u) ||
                   (in->src[0] < 126u && s.stag[in->src[0]] == 7u))) ||
                 (in->alu == RDNA_A_OR &&
                  ((in->src[0] < 126u && s.stag[in->src[0]] == 7u) ||
                   (in->src[1] < 126u && s.stag[in->src[1]] == 7u))))) {
                s.exec_kind = 1;
                s.eb.w_node = RDNA_SPIRV_NO_NODE;
                s.eb.h_node = RDNA_SPIRV_NO_NODE;
                s.eb.w_float = s.eb.h_float = false;
                break;
            }
            if (in->saveexec || in->dst == 126u || in->dst == 127u ||
                (in->dst_wide && in->dst + 1u == 126u)) {
                s.exec_kind = 0;
            }
            if (in->dst < 126u) {
                if (!in->dst_wide && in->alu == RDNA_A_LSHL &&
                    in->src[0] < 126u &&
                    rdna_const_operand(in->src[1], in->lit, &cv)) {
                    if (pow2_x && s.stag[in->src[0]] == 1u && cv == lx) {
                        s.stag[in->dst] = 3u;
                    } else if (pow2_y && s.stag[in->src[0]] == 2u && cv == ly) {
                        s.stag[in->dst] = 4u;
                    } else {
                        s.stag[in->dst] = 0;
                    }
                } else if (!in->dst_wide && in->alu == RDNA_A_MOV &&
                           in->src[0] < 126u) {
                    s.stag[in->dst] = s.stag[in->src[0]];
                    s.snode[in->dst] = s.snode[in->src[0]];
                    s.sfloat[in->dst] = s.sfloat[in->src[0]];
                } else {
                    cs_full_clear_sgprs(&s, in->dst, in->dst_wide ? 2u : 1u);
                }
            }
            break;
        case RDNA_K_SMEM:
            cs_full_clear_sgprs(&s, in->dst, in->count);
            break;
        case RDNA_K_GETPC:
            cs_full_clear_sgprs(&s, in->dst, 2u);
            break;
        case RDNA_K_SMOVREL:
            memset(s.stag, 0, sizeof(s.stag));
            break;
        case RDNA_K_VALU: {
            uint8_t res_tag = 0;
            uint16_t res_node = RDNA_SPIRV_NO_NODE;
            bool res_flt = false;

            if (!in->sdwa && !in->dpp && !in->omod && !in->clamp &&
                !in->dst_wide && !in->abs && !in->neg && in->dst < 256u) {
                if (in->alu == RDNA_A_LSHL_ADD && in->src[0] < 126u &&
                    in->src[2] >= 256u && in->src[2] < 512u &&
                    rdna_const_operand(in->src[1], in->lit, &cv)) {
                    if (pow2_x && s.stag[in->src[0]] == 1u && cv == lx &&
                        s.vtag[in->src[2] - 256u] == 1u) {
                        res_tag = 3u;   /* GID_X */
                    } else if (pow2_y && s.stag[in->src[0]] == 2u &&
                               cv == ly && s.vtag[in->src[2] - 256u] == 2u) {
                        res_tag = 4u;   /* GID_Y */
                    }
                } else if (in->alu == RDNA_A_MAD_U24 && in->src[0] < 126u &&
                           in->src[2] >= 256u && in->src[2] < 512u &&
                           rdna_const_operand(in->src[1], in->lit, &cv)) {
                    if (s.stag[in->src[0]] == 1u && cv == opt->local[0] &&
                        s.vtag[in->src[2] - 256u] == 1u) {
                        res_tag = 3u;
                    } else if (s.stag[in->src[0]] == 2u &&
                               cv == opt->local[1] &&
                               s.vtag[in->src[2] - 256u] == 2u) {
                        res_tag = 4u;
                    }
                } else if (in->alu == RDNA_A_ADD) {
                    uint32_t s0 = in->src[0], s1 = in->src[1];
                    if (s0 < 126u && s1 >= 256u && s1 < 512u) {
                        if (s.stag[s0] == 3u && s.vtag[s1 - 256u] == 1u) {
                            res_tag = 3u;
                        } else if (s.stag[s0] == 4u &&
                                   s.vtag[s1 - 256u] == 2u) {
                            res_tag = 4u;
                        }
                    } else if (s1 < 126u && s0 >= 256u && s0 < 512u) {
                        if (s.stag[s1] == 3u && s.vtag[s0 - 256u] == 1u) {
                            res_tag = 3u;
                        } else if (s.stag[s1] == 4u &&
                                   s.vtag[s0 - 256u] == 2u) {
                            res_tag = 4u;
                        }
                    }
                } else if (in->alu == RDNA_A_U32_F32) {
                    if (in->src[0] < 128u && src0_node[i] >= 0) {
                        res_tag = 5u;
                        res_node = (uint16_t)src0_node[i];
                        res_flt = true;
                    } else if (in->src[0] >= 256u && in->src[0] < 512u &&
                               s.vtag[in->src[0] - 256u] == 5u &&
                               !s.vfloat[in->src[0] - 256u]) {
                        res_tag = 5u;
                        res_node = s.vnode[in->src[0] - 256u];
                        res_flt = true;
                    }
                } else if (in->alu == RDNA_A_MOV) {
                    if (in->src[0] >= 256u && in->src[0] < 512u) {
                        uint32_t vr = in->src[0] - 256u;
                        res_tag = s.vtag[vr];
                        res_node = s.vnode[vr];
                        res_flt = s.vfloat[vr];
                    } else if (in->src[0] < 128u && src0_node[i] >= 0) {
                        res_tag = 5u;
                        res_node = (uint16_t)src0_node[i];
                        res_flt = false;
                    }
                }
            }
            if (in->dst < 256u) {
                s.vtag[in->dst] = res_tag;
                s.vnode[in->dst] = res_node;
                s.vfloat[in->dst] = res_flt;
                if (in->dst_wide && in->dst + 1u < 256u) {
                    s.vtag[in->dst + 1u] = 0;
                }
            }
            if (in->writes_carry) {
                if (in->sdst >= 126u) {
                    s.exec_kind = 0;
                } else {
                    cs_full_clear_sgprs(&s, in->sdst, 2u);
                }
            }
            break;
        }
        case RDNA_K_VALUX:
        case RDNA_K_VOP3P:
            if (in->dst < 256u) {
                cs_full_clear_vgprs(&s, in->dst, in->dst_wide ? 2u : 1u);
            }
            break;
        case RDNA_K_LANE:
            if (in->alu == RDNA_LANE_READFIRST || in->alu == RDNA_LANE_READ) {
                if (in->dst >= 126u) {
                    s.exec_kind = 0;
                } else {
                    cs_full_clear_sgprs(&s, in->dst, 1u);
                }
            } else if (in->alu == RDNA_LANE_MOVRELD ||
                       in->alu == RDNA_LANE_MOVRELSD ||
                       in->alu == RDNA_LANE_MOVRELSD_2) {
                memset(s.vtag, 0, sizeof(s.vtag));
            } else if (in->dst < 256u) {
                cs_full_clear_vgprs(&s, in->dst, 1u);
            }
            break;
        case RDNA_K_VSWAP:
            if (in->alu) {
                memset(s.vtag, 0, sizeof(s.vtag));
            } else {
                if (in->dst < 256u) {
                    s.vtag[in->dst] = 0;
                }
                if (in->src[0] >= 256u && in->src[0] < 512u) {
                    s.vtag[in->src[0] - 256u] = 0;
                }
            }
            break;
        case RDNA_K_BUFFER:
        case RDNA_K_FLAT:
            if (in->mem_op != RDNA_M_STORE) {
                cs_full_clear_vgprs(&s, in->mem_op == RDNA_M_LOAD
                                    ? in->vdata : in->vdst,
                                    MAX(in->count, 1u));
            }
            break;
        case RDNA_K_DS:
            if (in->mem_op != RDNA_M_STORE) {
                cs_full_clear_vgprs(&s, in->vdst,
                                    MAX(in->count, 1u) * (in->ds_two ? 2u : 1u));
            }
            break;
        case RDNA_K_IMAGE:
            if (in->mem_op == RDNA_M_STORE) {
                if (store_at[i] >= 0 && store_at[i] < 32 &&
                    (s.exec_kind == 1u || s.exec_kind == 2u) &&
                    in->dim == 1u && !in->a16) {
                    uint32_t slot = (uint32_t)store_at[i];
                    const RdnaSpirvBuffer *b = &out->buffers[slot];
                    RdnaImageAddr at_addr;

                    rdna_image_address(in, &at_addr);
                    if (b->image && !b->image_sliced && !b->loaded &&
                        !b->image_reload &&
                        at_addr.coord[0].slot < in->naddr &&
                        at_addr.coord[1].slot < in->naddr &&
                        !at_addr.coord[0].half && !at_addr.coord[1].half &&
                        s.vtag[in->addr_reg[at_addr.coord[0].slot]] == 3u &&
                        s.vtag[in->addr_reg[at_addr.coord[1].slot]] == 4u) {
                        if (!(slot_seen & (1u << slot))) {
                            slot_bound[slot] = s.eb;
                            slot_dmask[slot] = in->dmask;
                            slot_seen |= 1u << slot;
                            s.written |= 1u << slot;
                        } else if (slot_bound[slot].w_node == s.eb.w_node &&
                                   slot_bound[slot].h_node == s.eb.h_node &&
                                   slot_bound[slot].w_float == s.eb.w_float &&
                                   slot_bound[slot].h_float == s.eb.h_float) {
                            slot_dmask[slot] |= in->dmask;
                            s.written |= 1u << slot;
                        }
                    }
                }
            } else {
                uint32_t cnt = in->img_gather ? 4u : ctpop32(in->dmask);
                cs_full_clear_vgprs(&s, in->vdata, MAX(cnt, 1u));
            }
            break;
        case RDNA_K_BVH:
            cs_full_clear_vgprs(&s, in->vdata, 4u);
            break;
        default:
            s.exec_kind = 0;
            memset(s.vtag, 0, sizeof(s.vtag));
            memset(s.stag, 0, sizeof(s.stag));
            break;
        }
    }
    if (!any_end || !all_written) {
        return;
    }
    for (k = 0; k < out->nbuffers && k < 32u; k++) {
        if (all_written & (1u << k)) {
            RdnaSpirvBuffer *b = &out->buffers[k];

            b->image_full_write = true;
            b->full_dmask = slot_dmask[k];
            b->full_w_node = slot_bound[k].w_node;
            b->full_h_node = slot_bound[k].h_node;
            b->full_w_float = slot_bound[k].w_float;
            b->full_h_float = slot_bound[k].h_float;
        }
    }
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
    case RDNA_K_CALL:
    case RDNA_K_SWAPPC:
    case RDNA_K_WREXEC:
        first = in->dst;
        n = 2;
        break;
    case RDNA_K_SUBVLOOP:
        first = in->dst;
        n = in->alu ? 0 : 1;
        break;
    case RDNA_K_SMOVREL:
        first = in->dst;
        n = 128;
        break;
    case RDNA_K_VALUX:
        if (in->writes_carry) {
            first = in->sdst;
            n = 2;
        }
        break;
    case RDNA_K_VCMP:
    case RDNA_K_VCMPX:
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
        } else if (in->alu == RDNA_LANE_WRITE && spill_slot(c, in) >= 0) {
            c->origin[128 + spill_slot(c, in)] = ORIGIN_NONE;
        }
        break;
    default:
        break;
    }
    for (i = first; i < first + n && i < 128u; i++) {
        c->origin[i] = ORIGIN_NONE;
    }
}

static bool vgpr_in(uint32_t reg, uint32_t first, uint32_t count)
{
    return reg - first < count;
}

/* Whether an instruction reads or writes a VGPR other than by lane. */
static bool uses_vgpr(const RdnaInsn *in, uint32_t reg)
{
    bool lane_read = in->kind == RDNA_K_LANE &&
                     (in->alu == RDNA_LANE_READ ||
                      in->alu == RDNA_LANE_READFIRST);
    uint32_t i;

    switch (in->enc) {
    case RDNA_ENC_VINTERP:
    case RDNA_ENC_VOP1:
    case RDNA_ENC_VOP2:
    case RDNA_ENC_VOP3:
    case RDNA_ENC_VOP3P:
    case RDNA_ENC_VOPC:
        if (in->kind == RDNA_K_LANE && in->alu >= RDNA_LANE_MOVRELD) {
            return true;
        }
        if (!lane_read && vgpr_in(reg, in->dst, in->dst_wide ? 2u : 1u)) {
            return true;
        }
        for (i = 0; i < 3u; i++) {
            if (in->src[i] >= 256u &&
                vgpr_in(reg, in->src[i] - 256u,
                        (in->src_wide >> i) & 1u ? 2u : 1u)) {
                return true;
            }
        }
        return in->kind == RDNA_K_INTERP &&
               (vgpr_in(reg, in->vsrc[0] & 255u, 1) ||
                vgpr_in(reg, in->vsrc[1] & 255u, 1));
    case RDNA_ENC_EXP:
        for (i = 0; i < 4u; i++) {
            if (vgpr_in(reg, in->vsrc[i], 1)) {
                return true;
            }
        }
        return false;
    case RDNA_ENC_MIMG:
        for (i = 0; i < in->naddr; i++) {
            if (vgpr_in(reg, in->addr_reg[i], 1)) {
                return true;
            }
        }
        return vgpr_in(reg, in->vdata,
                       in->img_gather ? 4u : ctpop32(in->dmask));
    case RDNA_ENC_MUBUF:
    case RDNA_ENC_MTBUF:
    case RDNA_ENC_FLAT:
    case RDNA_ENC_DS:
        return vgpr_in(reg, in->vaddr, 2) ||
               vgpr_in(reg, in->vdata, in->count) ||
               vgpr_in(reg, in->data1, in->count) ||
               vgpr_in(reg, in->vdst, in->count * (in->ds_two ? 2u : 1u));
    default:
        return false;
    }
}

/* Whether an instruction gives a VGPR a whole new value without reading it. */
static bool sets_vgpr(const RdnaInsn *in, uint32_t reg)
{
    RdnaInsn rest = *in;

    if (in->sdwa || in->dpp || in->d16 || in->src2_is_dst ||
        (in->op_sel & 8u)) {
        return false;
    }
    if (in->kind == RDNA_K_VALU ||
        (in->kind == RDNA_K_LANE && (in->alu == RDNA_LANE_MBCNT_LO ||
                                     in->alu == RDNA_LANE_MBCNT_HI))) {
        if (in->enc == RDNA_ENC_VOP3P ||
            !vgpr_in(reg, in->dst, in->dst_wide ? 2u : 1u)) {
            return false;
        }
        rest.dst = 1024;                /* no such register */
        return !uses_vgpr(&rest, reg);
    }
    if (in->kind == RDNA_K_IMAGE && in->mem_op == RDNA_M_LOAD) {
        if (!vgpr_in(reg, in->vdata,
                     in->img_gather ? 4u : ctpop32(in->dmask))) {
            return false;
        }
        rest.vdata = 1024;
        return !uses_vgpr(&rest, reg);
    }
    return false;
}

/*
 * Whether the lanes in `lanes`, which V_WRITELANE writes in `reg`, are scalar
 * registers of their own. The register may hold a vector elsewhere in the
 * program. So nothing but a lane read may see a value of V_WRITELANE, and a
 * lane read may see nothing else, on any path. With `keep` the lanes stay in the
 * register too, and only the latter matters.
 */
static bool lanes_are_scalars(const RdnaInsn *insns, uint32_t n,
                              const bool *leader, const uint32_t *target_of,
                              uint32_t reg, uint64_t lanes, bool keep)
{
    /* At each leader. `own`: lanes last written by lane, on every path;
     * `mixed`: a lane was written since the last vector, on some path. */
    g_autofree uint64_t *own_in = g_new(uint64_t, n);
    g_autofree bool *mixed_in = g_new0(bool, n);
    bool vector = false, change = true;
    uint32_t i;

    for (i = 0; i < n && !vector; i++) {
        vector = uses_vgpr(&insns[i], reg);
    }
    memset(own_in, 0xff, n * sizeof(*own_in));
    own_in[0] = vector ? 0 : ~0ull;     /* no vector: nothing to mix up */
    while (change) {
        uint64_t own = ~0ull;
        bool mixed = false, live = false;

        change = false;
        for (i = 0; i < n; i++) {
            const RdnaInsn *in = &insns[i];
            bool by_lane = in->kind == RDNA_K_LANE &&
                ((in->alu == RDNA_LANE_WRITE && in->dst == reg) ||
                 (in->alu == RDNA_LANE_READ && in->src[0] == 256u + reg));

            if (leader[i]) {
                if (live) {
                    change |= (own_in[i] & ~own) || (mixed && !mixed_in[i]);
                    own_in[i] &= own;
                    mixed_in[i] |= mixed;
                }
                own = own_in[i];
                mixed = mixed_in[i];
                live = true;
            }
            if (by_lane) {
                uint32_t lane = in->src[1] - 128u;

                if (lane >= 64u) {
                    return false;
                }
                if (in->alu == RDNA_LANE_WRITE) {
                    own |= 1ull << lane;
                    mixed = !keep;
                } else if ((lanes >> lane) & 1u ? !((own >> lane) & 1u)
                                                : mixed) {
                    return false;
                }
            } else if (sets_vgpr(in, reg)) {
                own = 0;
                mixed = false;
            } else if (uses_vgpr(in, reg)) {
                if (mixed) {
                    return false;
                }
                own = 0;
            }
            if (in->kind == RDNA_K_BRANCH) {
                uint32_t to = target_of[i];

                change |= (own_in[to] & ~own) || (mixed && !mixed_in[to]);
                own_in[to] &= own;
                mixed_in[to] |= mixed;
                live = in->alu != RDNA_BR_ALWAYS;
            } else if (in->kind == RDNA_K_ENDPGM) {
                live = false;
            }
        }
    }
    return true;
}

/*
 * A program short of SGPRs keeps some in the lanes of a VGPR. Lanes are not
 * pixels then: each is one more scalar register.
 */
static void find_spills(SpvCtx *c, const RdnaInsn *insns, uint32_t n,
                        const bool *leader, const uint32_t *target_of)
{
    uint64_t lanes[256] = { 0 };
    uint32_t i, reg, lane;

    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];

        if (in->kind == RDNA_K_SETPC || in->kind == RDNA_K_SWAPPC ||
            in->kind == RDNA_K_CALL || in->kind == RDNA_K_SUBVLOOP) {
            return;                     /* paths unknown here */
        }
        if (in->kind == RDNA_K_LANE && in->alu == RDNA_LANE_WRITE &&
            in->src[0] < 256u && in->src[1] - 128u < 64u) {
            lanes[in->dst & 255u] |= 1ull << (in->src[1] - 128u);
        }
    }
    for (reg = 0; reg < 256u; reg++) {
        if (!lanes[reg] || !lanes_are_scalars(insns, n, leader, target_of,
                                              reg, lanes[reg],
                                              c->stage ==
                                              PROSPERO_STAGE_CS)) {
            continue;
        }
        if (c->nspills + ctpop64(lanes[reg]) > MAX_SPILLS) {
            c->nspills = 0;             /* all or none */
            return;
        }
        for (lane = 0; lane < 64u; lane++) {
            if ((lanes[reg] >> lane) & 1u) {
                c->spill[c->nspills++] = (uint16_t)(reg << 6 | lane);
            }
        }
    }
}

/* Whether M0 is 0 before insns[i], from the instructions of its block. */
static bool m0_is_zero(const RdnaInsn *insns, const bool *leader, uint32_t i)
{
    while (i && !leader[i]) {
        const RdnaInsn *o = &insns[--i];

        switch (o->kind) {
        case RDNA_K_NOP: case RDNA_K_SCMP: case RDNA_K_DS: case RDNA_K_BUFFER:
        case RDNA_K_IMAGE: case RDNA_K_EXP: case RDNA_K_INTERP:
        case RDNA_K_VOP3P: case RDNA_K_VSWAP:
            break;
        case RDNA_K_VALU: case RDNA_K_VALUX:
        case RDNA_K_VCMP: case RDNA_K_VCMPX:
            if (o->sdst == 123u || o->sdst == 124u) {
                return false;
            }
            break;
        case RDNA_K_LANE:
            if (o->dst == 124u && o->alu <= RDNA_LANE_READ) {
                return false;
            }
            break;
        case RDNA_K_SMEM:
            if (o->dst <= 124u && o->dst + o->count > 124u) {
                return false;
            }
            break;
        case RDNA_K_SALU:
            if (o->dst == 124u) {
                return o->alu == RDNA_A_MOV && !o->dst_wide &&
                       (o->src[0] == 128u ||
                        (o->src[0] == 255u && !(o->lit & 0xffffu)));
            }
            if (o->dst == 123u && o->dst_wide) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return false;
}

/*
 * The compiler keeps VGPRs it has no room for in LDS: DS_WRITE_ADDTID and
 * DS_READ_ADDTID at M0 + offset + lane * 4. With M0 = 0 and offsets that are
 * multiples of 256, each of up to 64 lanes only ever sees its own slots.
 */
static bool lds_is_private(const RdnaInsn *insns, const bool *leader, uint32_t i)
{
    const RdnaInsn *in = &insns[i];

    return in->add_tid && !in->gds && !in->ds_two && in->elem_bytes == 4u &&
           in->count == 1u && in->mem_op != RDNA_M_ATOMIC &&
           !in->offset && m0_is_zero(insns, leader, i);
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

/*
 * At the head of the loop insns[first..last]: forget the SGPRs and spill slots
 * that it gives new values. One that it only saves or restores, from where the
 * same value already is, keeps its own.
 */
static void forget_loop(SpvCtx *c, const RdnaInsn *insns, uint32_t first,
                        uint32_t last)
{
    int16_t before[ORIGINS];
    uint32_t i;

    do {
        memcpy(before, c->origin, sizeof(before));
        for (i = first; i <= last; i++) {
            const RdnaInsn *in = &insns[i];
            int slot = in->kind == RDNA_K_LANE &&
                       (in->alu == RDNA_LANE_READ ||
                        in->alu == RDNA_LANE_WRITE) ? spill_slot(c, in) : -1;

            if (slot >= 0) {
                bool save = in->alu == RDNA_LANE_WRITE;
                uint32_t to = save ? 128u + (uint32_t)slot : in->dst;
                uint32_t from = save ? in->src[0] : 128u + (uint32_t)slot;

                if (to < ORIGINS && from < ORIGINS && (!save || from < 128u) &&
                    c->origin[from] != ORIGIN_NONE &&
                    c->origin[to] != ORIGIN_USER &&
                    same_origin(c, from, c->origin[from], c->origin[to])) {
                    continue;
                }
            }
            forget_writes(c, in);
        }
    } while (memcmp(before, c->origin, sizeof(before)));
}

/* `guard`: what holds on the way from the current block to `succ`. */
static void propagate_origin(SpvCtx *c, int16_t *blk_origin,
                             int16_t *blk_add_node, uint32_t *blk_add_cv,
                             bool *blk_reached, uint8_t *blk_guard,
                             uint32_t succ, uint8_t guard)
{
    int16_t *dst = blk_origin + succ * ORIGINS;
    uint32_t r;

    blk_guard[succ] = blk_reached[succ]
                      ? guard_common(c->mod, blk_guard[succ], guard) : guard;

    c->blk_exec[succ] = exec_full(c) &&
                        (!blk_reached[succ] || c->blk_exec[succ]);
    if (!blk_reached[succ]) {
        memcpy(dst, c->origin, sizeof(c->origin));
        blk_add_node[succ] = c->last_add_node;
        blk_add_cv[succ] = c->last_add_cv;
        blk_reached[succ] = true;
        return;
    }
    for (r = 0; r < ORIGINS; r++) {
        if (!same_origin(c, r, dst[r], c->origin[r])) {
            dst[r] = ORIGIN_NONE;
        }
    }
    if (blk_add_node[succ] != c->last_add_node ||
        blk_add_cv[succ] != c->last_add_cv) {
        blk_add_node[succ] = ORIGIN_NONE;
    }
}

/*
 * Whole masks cost a barrier: the two halves of a wave tell each other their
 * bits. A lane that only selects by a mask, or runs under it, needs no more
 * than its own bit, and AND, OR, NOT and the like keep to the bit as well. So,
 * from the end of the program to its start: of which SGPRs, and is it SCC,
 * does something read more than the lane's own bit? With subgroups a branch
 * collects the bits itself (`any`). RE3's largest program had 130 barriers.
 */
typedef struct MaskNeed {
    uint64_t reg[2];
    bool scc;
} MaskNeed;

static bool mask_op(const RdnaInsn *in);
static bool has_src(const RdnaInsn *in, uint32_t i);

/* SGPRs that some instruction puts a mask of lanes into. */
static void mask_regs(const RdnaInsn *insns, uint32_t n, uint64_t reg[2])
{
    bool again = true;
    uint32_t i, k;

#define MASKED(r) ((r) < 127u && (reg[(r) >> 6] >> ((r) & 63u) & 1u))
    reg[0] = 0;
    reg[1] = 3ULL << (126u - 64u);
    while (again) {
        again = false;
        for (i = 0; i < n; i++) {
            const RdnaInsn *in = &insns[i];
            uint32_t dst = in->sdst;
            bool is = in->kind == RDNA_K_VCMP || in->writes_carry;

            if (in->kind == RDNA_K_SALU) {
                dst = in->dst;
                is = in->saveexec;
                for (k = 0; mask_op(in) && k < 3u; k++) {
                    is |= has_src(in, k) && MASKED(in->src[k]);
                }
            }
            if (is && dst < 127u && !MASKED(dst)) {
                reg[dst >> 6] |= 1ULL << (dst & 63u);
                again = true;
            }
        }
    }
#undef MASKED
}

static void need_reg(MaskNeed *s, uint32_t code, uint32_t n)
{
    if (code == 125u || code >= 256u) {
        return;                         /* null; a VGPR */
    }
    if (code == 253u) {
        s->scc = true;
    } else if (code == 251u || code == 252u) {
        code = code == 251u ? 106u : 126u;
        n = 2;
    }
    for (; n && code < 128u; code++, n--) {
        s->reg[code >> 6] |= 1ULL << (code & 63u);
    }
}

/* Does the instruction have this source? Decoders may leave out nsrc. */
static bool has_src(const RdnaInsn *in, uint32_t i)
{
    return i < in->nsrc || in->src[i];
}

static bool need_take(MaskNeed *s, uint32_t code)
{
    uint64_t bit = 1ULL << (code & 63u);
    bool was = code < 128u && (s->reg[code >> 6] & bit);

    if (code < 128u) {
        s->reg[code >> 6] &= ~bit;
    }
    return was;
}

/* Bit n of the result comes from bit n of the sources. */
static bool mask_op(const RdnaInsn *in)
{
    return in->kind == RDNA_K_SALU && in->dst_wide && is_bitwise(in->alu) &&
           in->alu != RDNA_A_WQM && !in->src2_is_dst &&
           (!in->reads_cin || in->alu == RDNA_A_CSELECT);
}

/* A vector operation on 32 bits or fewer: one SGPR of each source. */
static bool one_word(const RdnaInsn *in)
{
    if (in->kind == RDNA_K_VCMP || in->kind == RDNA_K_VCMPX) {
        return in->cmp_type != RDNA_T_U64 && in->cmp_type != RDNA_T_I64 &&
               in->cmp_type != RDNA_T_F64 && !in->src_wide;
    }
    return in->kind == RDNA_K_VALU && !in->dst_wide && !in->src_wide &&
           in->alu != RDNA_A_MAD_U64 && in->alu != RDNA_A_MAD_I64 &&
           !rdna_valu_xop(in);
}

/* `s` behind the instruction becomes `s` before it. */
static uint8_t need_step(MaskNeed *s, const RdnaInsn *in, bool any,
                         const uint64_t masks[2])
{
    uint8_t own = 0;
    bool lo, hi, saved_lo = false, saved_hi = false;
    uint32_t i;

    switch (in->kind) {
    case RDNA_K_NOP:
    case RDNA_K_BARRIER:
    case RDNA_K_GETPC:
    case RDNA_K_EXP:
        return 0;
    case RDNA_K_SALU:
        if (mask_op(in)) {
            uint32_t dst = in->saveexec ? 126u : in->dst;

            lo = need_take(s, dst);
            hi = need_take(s, dst + 1u);
            if (in->saveexec) {         /* EXEC is saved, and is a source */
                saved_lo = need_take(s, in->dst);
                saved_hi = need_take(s, in->dst + 1u);
            }
            if (in->writes_scc || in->saveexec) {
                lo |= s->scc;
                hi |= s->scc;
                own = s->scc ? 0 : OWN_SCC;
                s->scc = false;
            }
            if (in->saveexec) {
                need_reg(s, 126u, lo || saved_lo);
                need_reg(s, 127u, hi || saved_hi);
            }
            for (i = 0; i < in->nsrc; i++) {
                if (in->src[i] >= 128u) {
                    need_reg(s, in->src[i], 1);     /* VCCZ and such: a number */
                } else {
                    need_reg(s, in->src[i], lo);
                    if (in->src[i] != 125u) {
                        need_reg(s, in->src[i] + 1u, hi);
                    }
                }
            }
            s->scc |= in->alu == RDNA_A_CSELECT;
            return own;
        }
        if (in->saveexec) {
            break;
        }
        if (in->writes_scc) {
            s->scc = false;
        }
        if (!in->src2_is_dst) {
            need_take(s, in->dst);
            if (in->dst_wide) {
                need_take(s, in->dst + 1u);
            }
        } else {
            need_reg(s, in->dst, 2);
        }
        s->scc |= in->reads_cin || in->alu == RDNA_A_CSELECT ||
                  in->alu == RDNA_A_CMOV;
        for (i = 0; i < 3u; i++) {
            if (has_src(in, i)) {
                need_reg(s, in->src[i],
                         in->dst_wide || in->src_wide ? 2u : 1u);
            }
        }
        return 0;
    case RDNA_K_SCMP:
        s->scc = false;
        for (i = 0; any && i < 2u && in->cmp_type == RDNA_T_U64; i++) {
            /*
             * Two masks are equal if each lane finds its bits to be: that is
             * so for any 64 bits, but only masks are worth asking for.
             */
            if (in->src[i] < 127u &&
                (masks[in->src[i] >> 6] >> (in->src[i] & 63u) & 1u) &&
                (in->alu == RDNA_C_EQ || in->alu == RDNA_C_LG)) {
                return OWN_ANY;
            }
        }
        need_reg(s, in->src[0], 2);
        need_reg(s, in->src[1], 2);
        return 0;
    case RDNA_K_VCMP:
    case RDNA_K_VCMPX:
    case RDNA_K_VALU:
    case RDNA_K_VALUX:
    case RDNA_K_VOP3P:
    case RDNA_K_INTERP:
        if (in->kind == RDNA_K_VCMP || in->kind == RDNA_K_VCMPX ||
            in->writes_carry) {
            uint32_t dst = in->cmpx ? 126u : in->sdst;

            lo = need_take(s, dst);
            hi = need_take(s, dst + 1u);
            own = lo || hi ? 0 : OWN_MASK;
        }
        for (i = 0; i < 3u; i++) {
            /* The lane mask it selects by, or adds. */
            if (has_src(in, i) &&
                !(i == 2u && in->reads_cin && in->kind == RDNA_K_VALU)) {
                need_reg(s, in->src[i], one_word(in) ? 1 : 2);
            }
        }
        if (in->dpp || (in->kind == RDNA_K_VALUX &&
                        (in->alu == RDNA_X_PERMLANE16 ||
                         in->alu == RDNA_X_PERMLANEX16))) {
            need_reg(s, 126u, 2);       /* which lanes have a value */
        }
        return own;
    case RDNA_K_SMEM:
        for (i = 0; in->mem_op == RDNA_M_LOAD && i < in->count; i++) {
            need_take(s, in->dst + i);  /* VCC may hold a number from now on */
        }
        need_reg(s, in->sbase, 4);
        need_reg(s, in->soffset, 1);
        return 0;
    case RDNA_K_BUFFER:
        need_reg(s, in->srsrc, 4);
        need_reg(s, in->soffset, 1);
        return 0;
    case RDNA_K_IMAGE:
        need_reg(s, in->srsrc, 8);
        need_reg(s, in->ssamp, 4);
        return 0;
    case RDNA_K_FLAT:
        if (in->saddr != 127u) {        /* none */
            need_reg(s, in->saddr, 2);
        }
        return 0;
    case RDNA_K_DS:
        return 0;                       /* M0 is no mask */
    case RDNA_K_LANE:
        if (in->alu == RDNA_LANE_READFIRST || in->alu == RDNA_LANE_READ) {
            need_take(s, in->dst);
        }
        for (i = 0; i < 3u; i++) {
            if (has_src(in, i)) {
                need_reg(s, in->src[i], 2);
            }
        }
        if (in->alu == RDNA_LANE_READFIRST) {
            if (any) {
                return OWN_ANY;
            }
            need_reg(s, 126u, 2);
        }
        return 0;
    case RDNA_K_BRANCH:
        if (in->alu == RDNA_BR_ALWAYS) {
            return 0;
        }
        if (any && in->alu > RDNA_BR_SCC1) {
            return OWN_ANY;
        }
        need_reg(s, in->alu <= RDNA_BR_SCC1 ? 253u :
                    in->alu <= RDNA_BR_VCCNZ ? 106u : 126u, 2);
        return 0;
    default:
        break;
    }
    s->reg[0] = s->reg[1] = ~0ULL;
    s->scc = true;
    return 0;
}

/* NULL: every mask whole, as without this. */
static uint8_t *own_masks(const RdnaInsn *insns, const uint32_t *target_of,
                          const bool *leader, uint32_t n, bool any)
{
    static int on = -1;
    g_autofree MaskNeed *need = NULL;
    uint8_t *own;
    bool again = true;
    uint64_t masks[2];
    uint32_t i, k;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_OWN_MASKS"), "0") != 0;
    }
    for (i = 0; i < n; i++) {
        if (insns[i].kind == RDNA_K_SWAPPC || insns[i].kind == RDNA_K_SETPC ||
            insns[i].kind == RDNA_K_CALL || insns[i].kind == RDNA_K_SUBVLOOP) {
            return NULL;                /* goes who knows where */
        }
    }
    if (!on || !n) {
        return NULL;
    }
    need = g_new0(MaskNeed, n + 1u);    /* before each; none behind the end */
    own = g_new0(uint8_t, n);
    mask_regs(insns, n, masks);
    while (again) {
        again = false;
        for (i = n; i-- > 0;) {
            const RdnaInsn *in = &insns[i];
            MaskNeed s = { 0 };

            if (in->kind != RDNA_K_ENDPGM) {
                bool jump = in->kind == RDNA_K_BRANCH;
                const RdnaInsn *def = NULL;

                if (!jump || in->alu != RDNA_BR_ALWAYS) {
                    s = need[i + 1u];
                }
                if (jump && target_of[i] < n) {
                    const MaskNeed *t = &need[target_of[i]];

                    s.reg[0] |= t->reg[0];
                    s.reg[1] |= t->reg[1];
                    s.scc |= t->scc;
                }
                /* Is SCC the outcome of a mask, right here? */
                for (k = i; any && jump && !leader[k] && k-- > 0;) {
                    if (insns[k].writes_scc || insns[k].saveexec ||
                        insns[k].kind == RDNA_K_SCMP) {
                        def = &insns[k];
                        break;
                    }
                }
                own[i] = jump && in->alu <= RDNA_BR_SCC1 &&
                         in->alu != RDNA_BR_ALWAYS && !s.scc && def &&
                         mask_op(def)
                         ? OWN_ANY : need_step(&s, in, any, masks);
            }
            if (memcmp(&s.reg, &need[i].reg, sizeof(s.reg)) ||
                s.scc != need[i].scc) {
                need[i] = s;
                again = true;
            }
        }
    }
    return own;
}

/*
 * Forward uniformity analysis for wave64: track which SGPRs (0..127) and SCC
 * may differ across the 64 lanes of a wave. Any register/SCC not marked here
 * is provably identical across both halves, so a branch on it needs no
 * half-wave barrier or disagreement check.
 */
typedef struct {
    uint64_t reg[2];
    bool scc;
} ScalarDiv;

static bool div_get(const ScalarDiv *d, uint32_t r)
{
    return r < 128u && ((d->reg[r >> 6] >> (r & 63u)) & 1u);
}

static void div_set(ScalarDiv *d, uint32_t r, bool v)
{
    if (r < 128u) {
        uint64_t bit = 1ULL << (r & 63u);

        if (v) {
            d->reg[r >> 6] |= bit;
        } else {
            d->reg[r >> 6] &= ~bit;
        }
    }
}

static bool div_src(const ScalarDiv *d, uint32_t code, bool wide)
{
    if (code >= 256u) {
        return true;
    }
    if (code == 253u) {
        return d->scc;
    }
    if (code == 251u) {
        return div_get(d, 106u) || div_get(d, 107u);
    }
    if (code == 252u) {
        return div_get(d, 126u) || div_get(d, 127u);
    }
    if (code <= 124u || code == 126u || code == 127u) {
        return div_get(d, code) || (wide && code < 127u &&
                                    div_get(d, code + 1u));
    }
    return false;
}

static void div_step(ScalarDiv *d, const RdnaInsn *in, uint8_t own_i)
{
    uint32_t k;

    switch (in->kind) {
    case RDNA_K_NOP:
    case RDNA_K_BARRIER:
    case RDNA_K_EXP:
    case RDNA_K_BUFFER:
    case RDNA_K_IMAGE:
    case RDNA_K_FLAT:
    case RDNA_K_DS:
    case RDNA_K_BVH:
    case RDNA_K_VSWAP:
    case RDNA_K_INTERP:
    case RDNA_K_TRAP:
    case RDNA_K_BRANCH:
    case RDNA_K_ENDPGM:
        return;
    case RDNA_K_GETPC:
        div_set(d, in->dst, false);
        if (in->dst_wide) {
            div_set(d, in->dst + 1u, false);
        }
        return;
    case RDNA_K_VCMP:
    case RDNA_K_VCMPX:
    case RDNA_K_VALU:
    case RDNA_K_VALUX:
    case RDNA_K_VOP3P:
        if (in->kind == RDNA_K_VCMP || in->kind == RDNA_K_VCMPX ||
            in->writes_carry ||
            (in->kind == RDNA_K_VALU && in->alu == RDNA_A_DIV_SCALE)) {
            uint32_t dst = in->cmpx ? 126u : in->sdst;
            bool per_lane = (own_i & OWN_MASK) != 0;

            div_set(d, dst, per_lane);
            div_set(d, dst + 1u, per_lane);
        }
        return;
    case RDNA_K_SALU:
        if (in->saveexec) {
            bool old_lo = div_get(d, 126u), old_hi = div_get(d, 127u);
            bool rdiv = div_src(d, in->src[0], true) || old_lo || old_hi;

            div_set(d, in->dst, old_lo);
            div_set(d, in->dst + 1u, old_hi);
            div_set(d, 126u, rdiv);
            div_set(d, 127u, rdiv);
            d->scc = (own_i & OWN_SCC) ? true : rdiv;
            return;
        }
        {
            bool wide = in->dst_wide || in->src_wide != 0;
            bool in_div = false;

            for (k = 0; k < in->nsrc; k++) {
                in_div |= div_src(d, in->src[k], wide);
            }
            if (in->src2_is_dst || in->alu == RDNA_A_CMOV ||
                in->alu == RDNA_A_BITSET0 || in->alu == RDNA_A_BITSET1) {
                in_div |= div_src(d, in->dst, in->dst_wide);
            }
            if (in->reads_cin || in->alu == RDNA_A_CSELECT ||
                in->alu == RDNA_A_CMOV) {
                in_div |= d->scc;
            }
            if (in->dst <= 124u || in->dst == 126u || in->dst == 127u) {
                div_set(d, in->dst, in_div);
                if (in->dst_wide) {
                    div_set(d, in->dst + 1u, in_div);
                }
            }
            if (in->writes_scc) {
                d->scc = (own_i & OWN_SCC) ? true : in_div;
            }
        }
        return;
    case RDNA_K_SCMP:
        if (in->cmp_type == RDNA_T_U64 && (own_i & OWN_ANY)) {
            d->scc = false;
        } else {
            bool wide = in->cmp_type == RDNA_T_U64;

            d->scc = div_src(d, in->src[0], wide) ||
                     div_src(d, in->src[1], wide);
        }
        return;
    case RDNA_K_SMEM:
        if (in->mem_op == RDNA_M_TIME) {
            div_set(d, in->dst, false);
            div_set(d, in->dst + 1u, false);
        } else if (in->mem_op == RDNA_M_LOAD) {
            bool in_div = div_src(d, in->sbase, true) ||
                          (in->buffer_rsrc &&
                           div_src(d, in->sbase + 2u, true)) ||
                          (in->soffset != 125u &&
                           div_src(d, in->soffset, false));

            for (k = 0; k < in->count; k++) {
                div_set(d, in->dst + k, in_div);
            }
        }
        return;
    case RDNA_K_LANE:
        if (in->alu == RDNA_LANE_READFIRST) {
            bool rdiv = (own_i & OWN_ANY)
                        ? false : (div_get(d, 126u) || div_get(d, 127u));

            div_set(d, in->dst, rdiv);
        } else if (in->alu == RDNA_LANE_READ) {
            div_set(d, in->dst, div_src(d, in->src[1], false));
        }
        return;
    default:
        d->reg[0] = d->reg[1] = ~0ULL;
        d->scc = true;
        return;
    }
}

static bool div_merge(ScalarDiv *dst, bool *seen, uint32_t at,
                      const ScalarDiv *src)
{
    if (!seen[at]) {
        seen[at] = true;
        dst[at] = *src;
        return true;
    }
    uint64_t r0 = dst[at].reg[0] | src->reg[0];
    uint64_t r1 = dst[at].reg[1] | src->reg[1];
    bool scc = dst[at].scc || src->scc;

    if (r0 != dst[at].reg[0] || r1 != dst[at].reg[1] || scc != dst[at].scc) {
        dst[at].reg[0] = r0;
        dst[at].reg[1] = r1;
        dst[at].scc = scc;
        return true;
    }
    return false;
}

static uint8_t *mark_uniform_branches(const RdnaInsn *insns,
                                      const uint32_t *target_of,
                                      uint8_t *own, uint32_t n)
{
    static int on = -1;
    g_autofree ScalarDiv *in_div = NULL;
    g_autofree bool *seen = NULL;
    bool again = true;
    uint32_t i;

    if (on < 0) {
        on = g_strcmp0(getenv("PROSPERO_VK_UNIFORM_BRANCH"), "0") != 0;
    }
    if (!on || !n) {
        return own;
    }
    for (i = 0; i < n; i++) {
        if (insns[i].kind == RDNA_K_SWAPPC || insns[i].kind == RDNA_K_SETPC ||
            insns[i].kind == RDNA_K_CALL || insns[i].kind == RDNA_K_SUBVLOOP ||
            insns[i].kind == RDNA_K_SMOVREL) {
            return own;
        }
    }
    if (!own) {
        own = g_new0(uint8_t, n);
    }
    in_div = g_new0(ScalarDiv, n);
    seen = g_new0(bool, n);
    seen[0] = true;
    while (again) {
        again = false;
        for (i = 0; i < n; i++) {
            const RdnaInsn *in = &insns[i];
            ScalarDiv d;

            if (!seen[i]) {
                continue;
            }
            d = in_div[i];
            div_step(&d, in, own[i]);
            if (in->kind != RDNA_K_ENDPGM &&
                !(in->kind == RDNA_K_BRANCH && in->alu == RDNA_BR_ALWAYS) &&
                i + 1u < n) {
                again |= div_merge(in_div, seen, i + 1u, &d);
            }
            if (in->kind == RDNA_K_BRANCH && target_of[i] < n) {
                again |= div_merge(in_div, seen, target_of[i], &d);
            }
        }
    }
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        bool unif = false;

        if (!seen[i] || in->kind != RDNA_K_BRANCH ||
            in->alu == RDNA_BR_ALWAYS || (own[i] & OWN_ANY)) {
            continue;
        }
        if (in->alu == RDNA_BR_SCC0 || in->alu == RDNA_BR_SCC1) {
            unif = !in_div[i].scc;
        } else if (in->alu == RDNA_BR_VCCZ || in->alu == RDNA_BR_VCCNZ) {
            unif = !div_get(&in_div[i], 106u) && !div_get(&in_div[i], 107u);
        } else {
            unif = !div_get(&in_div[i], 126u) && !div_get(&in_div[i], 127u);
        }
        if (unif) {
            own[i] |= OWN_UNIF;
        }
    }
    return own;
}

/* Condition under which a branch is taken. */
static uint32_t branch_cond(SpvCtx *c, uint32_t kind)
{
    bool when_set = kind == RDNA_BR_SCC1 || kind == RDNA_BR_VCCNZ ||
                    kind == RDNA_BR_EXECNZ;
    uint32_t v;

    if (c->own & OWN_ANY) {
        /*
         * Each lane has its bit, each half says whether it has any, and both
         * take the same words for it: they cannot disagree.
         */
        uint32_t ballot = new_id(c), lo, hi;

        if (kind == RDNA_BR_SCC0 || kind == RDNA_BR_SCC1) {
            v = load(c, c->t_u32, c->v_scc);
        } else if (kind == RDNA_BR_VCCZ || kind == RDNA_BR_VCCNZ) {
            v = wave_bit(c, rd(c, 106, 0), rd(c, 107, 0));
        } else {
            v = load(c, c->t_u32, c->v_exec);
        }
        EMIT(&c->body, OpGroupNonUniformBallot, c->t_uvec4, ballot, K(3),
             nz(c, v));
        wave_round(c, extract(c, c->t_u32, ballot, 0), &lo, &hi);
        return B2(when_set ? OpINotEqual : OpIEqual, U2(OpBitwiseOr, lo, hi),
                  K(0));
    }
    if (kind == RDNA_BR_SCC0 || kind == RDNA_BR_SCC1) {
        v = load(c, c->t_u32, c->v_scc);
    } else if (c->wave64) {
        v = wave_mask_any(c, kind == RDNA_BR_VCCZ || kind == RDNA_BR_VCCNZ
                             ? 106 : 126);
    } else if (kind == RDNA_BR_VCCZ || kind == RDNA_BR_VCCNZ) {
        v = U2(OpBitwiseAnd, load(c, c->t_u32, sgpr_ptr(c, 106u)), K(1));
    } else {
        v = load(c, c->t_u32, c->v_exec);
    }
    if (c->wave64 && c->wave_threads == 64 && !(c->own & OWN_UNIF)) {
        /* Even a bad scalar input must never diverge around a collective.
         * Broadcast the branch and invalidate the dispatch on disagreement. */
        uint32_t shared;

        if (c->ballot_at) {
            uint32_t other;

            wave_round(c, v, &shared, &other);
        } else {
            uint32_t ptr = lds_ptr(c, K(c->lds_words));
            uint32_t merge = begin_if(c, B2(OpIEqual, c->wave_lane, K(0)));

            store(c, ptr, v);
            end_if(c, merge);
            lds_barrier(c);
            shared = load(c, c->t_u32, ptr);
            lds_barrier(c);
        }
        set_status(c, B2(OpINotEqual, shared, v));
        v = shared;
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
    uint32_t bit, reg = 0, i, weights[2] = { 0, 0 };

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
            if (c->bary) {              /* I and J: of vertices 1 and 2 */
                uint32_t *w = &weights[bit >= 4u], vec;
                uint32_t scale = bit == 3u ? extract(c, c->t_f32, fc, 3) : 0;

                if (!*w) {
                    *w = input_var(c, c->t_ptr_in_vec3, bit >= 4u
                                   ? BuiltInBaryCoordNoPersp : BuiltInBaryCoord,
                                   ScInput);
                }
                vec = load(c, c->t_vec3, *w);
                for (i = 0; i < 2u; i++) {
                    uint32_t v = extract(c, c->t_f32, vec, i + 1u);

                    store(c, vgpr_ptr(c, reg + i),
                          as_u(c, scale ? F2(OpFMul, v, scale) : v));
                }
                if (scale) {
                    store(c, vgpr_ptr(c, reg + 2u), as_u(c, scale));
                }
                break;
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
    c->t_vec3 = new_id(c);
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
    EMIT(&c->types, OpTypeVector, c->t_vec3, c->t_f32, 3);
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
    if (c->draw_params) {
        EMIT(&c->hdr, OpCapability, 4427 /* DrawParameters */);
    }
    if (c->image_query) {
        EMIT(&c->hdr, OpCapability, 50 /* ImageQuery */);
    }
    if (c->image_gather_ext) {
        EMIT(&c->hdr, OpCapability, 25 /* ImageGatherExtended */);
    }
    if (c->min_lod) {
        EMIT(&c->hdr, OpCapability, 51 /* MinLod */);
    }
    if (c->t_f64) {
        EMIT(&c->hdr, OpCapability, 10 /* Float64 */);
    }
    if (c->sub32) {
        EMIT(&c->hdr, OpCapability, 61 /* GroupNonUniform */);
        EMIT(&c->hdr, OpCapability, 64 /* GroupNonUniformBallot */);
        EMIT(&c->hdr, OpCapability, 65 /* GroupNonUniformShuffle */);
    }
    if (c->subgroup_quad) {
        EMIT(&c->hdr, OpCapability, 68 /* GroupNonUniformQuad */);
    }
    if (c->bary) {
        EMIT(&c->hdr, OpCapability, 5284 /* FragmentBarycentricKHR */);
        push(&c->hdr, ((1u + 9u) << 16) | OpExtension);
        push_string(&c->hdr, "SPV_KHR_fragment_shader_barycentric");
    }
    if (c->has_8bit_buf) {
        EMIT(&c->hdr, OpCapability, 4448 /* StorageBuffer8BitAccess */);
        push(&c->hdr, ((1u + 6u) << 16) | OpExtension);
        push_string(&c->hdr, "SPV_KHR_8bit_storage");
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

    out->count = c->hdr.cnt + c->dec.cnt + c->types.cnt + c->reg_vars.cnt +
                 c->ptrs.cnt + c->body.cnt;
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
    memcpy(out->words + off, c->reg_vars.w, c->reg_vars.cnt * 4u);
    off += c->reg_vars.cnt;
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
    g_free(c->reg_vars.w);
    g_free(c->ptrs.w);
    g_free(c->blk_exec);
    g_free(c->defs);
    if (c->k_u32) {
        g_hash_table_destroy(c->k_u32);
    }
    if (c->k_f32) {
        g_hash_table_destroy(c->k_f32);
    }
}

/*
 * May the loop from instruction `head` to the branch at `end`, between two
 * barriers, run with every invocation on its own? The lanes of a guest wave
 * run in step, so what they do to LDS inside must not depend on the order:
 * loads alone, or one atomic that returns nothing and commutes with itself.
 * A barrier at the head then keeps what came before apart, and nothing may
 * use LDS from the end to the next barrier. All must arrive at the head.
 */
static bool loop_between_barriers(const RdnaInsn *insns,
                                  const uint32_t *target_of, uint32_t n,
                                  uint32_t last_barrier, uint32_t head,
                                  uint32_t end)
{
    const RdnaInsn *first = NULL;
    uint32_t i;

    if (head <= last_barrier) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (insns[i].kind == RDNA_K_BRANCH &&
            (i < head || i > end) && target_of[i] > head &&
            target_of[i] <= end) {
            return false;               /* past the head, into the loop */
        }
        if (i < head && insns[i].kind == RDNA_K_BRANCH && target_of[i] > head) {
            return false;               /* around it */
        }
    }
    for (i = head; i < n && insns[i].kind != RDNA_K_BARRIER; i++) {
        const RdnaInsn *in = &insns[i];

        if (in->kind != RDNA_K_DS) {
            continue;
        }
        if (i > end) {
            return false;
        }
        first = first ? first : in;
        if (in->mem_op != first->mem_op ||
            (in->mem_op != RDNA_M_LOAD &&
             (in->mem_op != RDNA_M_ATOMIC || in->glc || in->alu != first->alu ||
              (in->alu != RDNA_A_ADD && in->alu != RDNA_A_AND &&
               in->alu != RDNA_A_OR && in->alu != RDNA_A_XOR &&
               in->alu != RDNA_A_MIN_I && in->alu != RDNA_A_MAX_I &&
               in->alu != RDNA_A_MIN_U && in->alu != RDNA_A_MAX_U)))) {
            return false;
        }
    }
    return true;
}

/*
 * Whether the lanes of a wave agree about scalar state, for programs with LDS
 * that run with every invocation on its own. There a lane has one bit of each
 * mask, and SGPRs as its own path through the program left them.
 */
#define UNI_EXEC    126u
#define UNI_SCC     128u
#define UNI_REGS    129u

typedef struct UniVal {
    bool vary:1;        /* another lane, or the wave this lane left, differs */
    bool mask:1;        /* can be a lane mask, */
    bool data:1;        /* can be data: 0 and -1 are both, a mix is neither */
    bool written:1;     /* for uni_missed() */
} UniVal;

typedef struct UniState {
    bool reached;
    UniVal reg[UNI_REGS];
} UniState;

static bool uni_merge(UniState *to, const UniState *from)
{
    bool changed = !to->reached;
    uint32_t i;

    if (!to->reached) {
        *to = *from;
        to->reached = true;
        return true;
    }
    for (i = 0; i < UNI_REGS; i++) {
        UniVal *a = &to->reg[i], b = from->reg[i];

        b.vary |= a->vary;
        b.mask &= a->mask;
        b.data &= a->data;
        if (b.vary != a->vary || b.mask != a->mask || b.data != a->data) {
            *a = b;
            changed = true;
        }
    }
    return changed;
}

static UniVal uni_get(const UniState *s, uint32_t reg)
{
    UniVal v = s->reg[reg];

    /* Data on one way here and a mask on another. */
    v.vary |= !v.mask && !v.data;
    return v;
}

static void uni_set(UniState *s, uint32_t reg, UniVal v)
{
    if (reg < UNI_REGS) {
        v.written = true;
        s->reg[reg] = v;
    }
}

static UniVal uni_src(const UniState *s, uint32_t code, bool wide)
{
    UniVal v = { true, false, true, false }, hi;

    if (code < 128u) {
        v = uni_get(s, code);
        /* The upper half of a mask says nothing of its own. */
        if (wide && code < 127u && !v.mask) {
            hi = uni_get(s, code + 1u);
            v.vary |= hi.vary;
        }
    } else if (code == 128u || code == 193u) {
        v = (UniVal){ false, true, true, false };
    } else if (code <= 208u || (code >= 235u && code <= 238u) ||
               (code >= 240u && code <= 248u) || code == 255u) {
        v.vary = false;
    } else if (code == 253u) {
        v = uni_get(s, UNI_SCC);
        v.data = !v.mask;
    }
    return v;
}

/* False for an instruction whose scalar results are not modelled. */
static bool uni_step(UniState *s, const RdnaInsn *in)
{
    static const UniVal lane_mask = { true, true, false, true };
    static const UniVal lane_data = { true, false, true, true };
    UniVal v = { false, true, true, false }, x, exec, scc;
    bool logical = false;
    uint32_t i;

    switch (in->kind) {
    case RDNA_K_SALU:
        exec = uni_get(s, UNI_EXEC);
        scc = uni_get(s, UNI_SCC);
        for (i = 0; i < in->nsrc; i++) {
            x = uni_src(s, in->src[i], in->src_wide >> i & 1u);
            v.vary |= x.vary;
            v.mask &= x.mask;
            v.data &= x.data;
        }
        if (in->src2_is_dst) {
            x = uni_src(s, in->dst, in->dst_wide);
            v.vary |= x.vary;
            v.mask &= x.mask;
            v.data &= x.data;
        }
        if (in->saveexec) {
            v.vary |= exec.vary;
            v.mask &= exec.mask;
            v.data &= exec.data;
        }
        if (in->reads_cin || in->alu == RDNA_A_CSELECT ||
            in->alu == RDNA_A_CMOV) {
            v.vary |= scc.vary;
        }
        switch (in->alu) {
        case RDNA_A_MOV: case RDNA_A_NOT: case RDNA_A_CSELECT:
        case RDNA_A_CMOV: case RDNA_A_AND: case RDNA_A_OR: case RDNA_A_XOR:
        case RDNA_A_ANDN2: case RDNA_A_ORN2: case RDNA_A_ANDN1:
        case RDNA_A_ORN1: case RDNA_A_NAND: case RDNA_A_NOR:
        case RDNA_A_XNOR:
            logical = true;
            break;
        case RDNA_A_WQM:
            return false;
        default:
            break;
        }
        if (!logical) {
            /* Arithmetic on a mask needs the bits of the other lanes. */
            v.vary |= !v.data;
            v.mask = false;
            v.data = true;
        }
        if (in->saveexec) {
            uni_set(s, UNI_EXEC, v);
            uni_set(s, UNI_EXEC + 1u, v);
        }
        x = in->saveexec ? exec : v;
        for (i = 0; i < (in->dst_wide || in->saveexec ? 2u : 1u); i++) {
            if (in->dst + i < 128u) {
                uni_set(s, in->dst + i, x);
            }
        }
        if (in->writes_scc) {
            /* "Not zero": of a mask, whether this lane is in it. */
            uni_set(s, UNI_SCC, v);
        }
        return true;
    case RDNA_K_SCMP:
        for (i = 0; i < in->nsrc; i++) {
            x = uni_src(s, in->src[i], in->src_wide >> i & 1u);
            v.vary |= x.vary || !x.data;
        }
        v.mask = false;
        uni_set(s, UNI_SCC, v);
        return true;
    case RDNA_K_SMEM:
        x = uni_src(s, in->sbase, true);
        v.vary = x.vary || !x.data || uni_get(s, in->sbase + 2u).vary;
        if (in->soffset < 128u) {
            v.vary |= uni_get(s, in->soffset).vary;
        }
        v.mask = false;
        for (i = 0; i < in->count && in->dst + i < 128u; i++) {
            uni_set(s, in->dst + i, v);
        }
        return true;
    case RDNA_K_VCMP:
    case RDNA_K_VCMPX:
    case RDNA_K_VALU:
    case RDNA_K_VALUX:
        if (in->kind == RDNA_K_VCMP || in->kind == RDNA_K_VCMPX ||
            in->writes_carry) {
            if (in->cmpx) {
                uni_set(s, UNI_EXEC, lane_mask);
                uni_set(s, UNI_EXEC + 1u, lane_mask);
            }
            if (!in->cmpx || in->sdst < 126u) {
                uni_set(s, in->sdst, lane_mask);
                uni_set(s, in->sdst + 1u, lane_mask);
            }
        }
        return true;
    case RDNA_K_LANE:
        if (in->alu == RDNA_LANE_READFIRST || in->alu == RDNA_LANE_READ) {
            uni_set(s, in->dst, lane_data);
        }
        return true;
    case RDNA_K_GETPC:
        v.mask = false;
        uni_set(s, in->dst, v);
        uni_set(s, in->dst + 1u, v);
        return true;
    case RDNA_K_CALL: case RDNA_K_SETPC: case RDNA_K_SWAPPC:
    case RDNA_K_SUBVLOOP: case RDNA_K_SMOVREL: case RDNA_K_WREXEC:
        return false;
    default:
        return true;
    }
}

/* What [from, to) writes is unknown to a lane that did not go that way. */
static void uni_missed(UniState *s, const RdnaInsn *insns, uint32_t from,
                       uint32_t to)
{
    UniState w = { 0 };
    uint32_t i;

    for (i = from; i < to; i++) {
        uni_step(&w, &insns[i]);
    }
    for (i = 0; i < UNI_REGS; i++) {
        s->reg[i].vary |= w.reg[i].written;
    }
}

/*
 * Does each lane that a branch before `alone` matters to take it as its wave
 * does? Also returns the loops, in order and without overlap, as
 * [head, end] in `loop`, and their number in *nloops.
 */
static bool branches_agree(const RdnaInsn *insns, const uint32_t *target_of,
                           uint32_t n, uint32_t alone, uint32_t *loop,
                           uint32_t *nloops)
{
    g_autofree UniState *in = g_new0(UniState, n + 1u);
    bool again = true;
    uint32_t i, k, m = 0;

    for (i = 0; i < n; i++) {
        uint32_t head = target_of[i], end = i;

        if (insns[i].kind != RDNA_K_BRANCH || head > i) {
            continue;
        }
        while (m && loop[2u * m - 1u] >= head) {
            head = MIN(head, loop[2u * m - 2u]);
            m--;
        }
        loop[2u * m] = head;
        loop[2u * m + 1u] = end;
        m++;
    }
    *nloops = m;
    in[0].reached = true;
    for (i = 0; i < UNI_REGS; i++) {
        uni_set(&in[0], i, (UniVal){ false, false, true, false });
    }
    uni_set(&in[0], UNI_EXEC, (UniVal){ false, true, false, false });
    uni_set(&in[0], UNI_EXEC + 1u, (UniVal){ false, true, false, false });
    while (again) {
        again = false;
        for (i = 0; i < n; i++) {
            const RdnaInsn *b = &insns[i];
            UniState out = in[i], next;
            uint32_t to = target_of[i], from = i + 1u;
            UniVal v;

            if (!out.reached || b->kind == RDNA_K_ENDPGM ||
                b->kind == RDNA_K_TRAP) {
                continue;
            }
            if (!uni_step(&out, b)) {
                return false;
            }
            if (b->kind != RDNA_K_BRANCH) {
                again |= uni_merge(&in[i + 1u], &out);
                continue;
            }
            v = uni_get(&out, b->alu <= RDNA_BR_SCC1 ? UNI_SCC :
                        b->alu <= RDNA_BR_VCCNZ ? 106u : UNI_EXEC);
            if (b->alu == RDNA_BR_ALWAYS) {
                v.vary = false;
            }
            next = out;
            if (v.vary) {
                if (to > i) {
                    for (k = 0; k < m; k++) {
                        if (loop[2u * k] <= i && loop[2u * k + 1u] >= i &&
                            loop[2u * k + 1u] < to) {
                            from = loop[2u * k];
                        }
                    }
                    uni_missed(&out, insns, from, to);
                } else {
                    uni_missed(&next, insns, to, i);
                }
            }
            again |= uni_merge(&in[to], &out);
            if (b->alu != RDNA_BR_ALWAYS) {
                again |= uni_merge(&in[i + 1u], &next);
            }
        }
    }
    for (i = 0; i < n && i < alone; i++) {
        const RdnaInsn *b = &insns[i];
        bool back = target_of[i] <= i;
        UniVal v;

        if (b->kind != RDNA_K_BRANCH || b->alu == RDNA_BR_ALWAYS ||
            !in[i].reached || (b->alu == RDNA_BR_EXECZ && !back) ||
            (b->alu == RDNA_BR_EXECNZ && back)) {
            continue;
        }
        v = uni_get(&in[i], b->alu <= RDNA_BR_SCC1 ? UNI_SCC :
                    b->alu <= RDNA_BR_VCCNZ ? 106u : UNI_EXEC);
        /* "Lanes are left in the mask" sends those that are around again. */
        if (v.vary && !(b->alu == RDNA_BR_SCC1 && back && v.mask && !v.data)) {
            return false;
        }
    }
    return true;
}

/* Accesses that the lanes may do in any order: 0 for none. */
static uint32_t lds_order_class(const RdnaInsn *in)
{
    if (in->kind != RDNA_K_DS) {
        return 0;
    }
    if (in->mem_op != RDNA_M_ATOMIC) {
        return in->mem_op == RDNA_M_LOAD ? 1u : 2u;
    }
    switch (in->alu) {
    case RDNA_A_ADD: case RDNA_A_AND: case RDNA_A_OR: case RDNA_A_XOR:
    case RDNA_A_MIN_I: case RDNA_A_MAX_I: case RDNA_A_MIN_U:
    case RDNA_A_MAX_U: case RDNA_A_FMIN: case RDNA_A_FMAX:
        return 3u + in->alu;
    default:
        return UINT32_MAX;
    }
}

/*
 * Every lane of a wave does an LDS access before any does the next one. Lanes
 * on their own keep to that with a barrier wherever loads turn into stores or
 * into atomics, or back. All of them get to one that is in no loop, so a loop
 * may have a single kind of access.
 */
static bool order_lds(const RdnaInsn *insns, uint32_t n, uint32_t alone,
                      const uint32_t *loop, uint32_t nloops, bool *split)
{
    uint32_t i, k = 0, seen = 0;

    for (i = 0; i < n && i < alone; i++) {
        uint32_t kind = 0, at = i;

        if (insns[i].kind == RDNA_K_BARRIER) {
            seen = 0;
            continue;
        }
        if (insns[i].kind == RDNA_K_FLAT && !insns[i].seg) {
            return false;               /* may be LDS */
        }
        if (k < nloops && i == loop[2u * k]) {
            for (; i <= loop[2u * k + 1u]; i++) {
                uint32_t more = lds_order_class(&insns[i]);

                if (insns[i].kind == RDNA_K_BARRIER ||
                    (insns[i].kind == RDNA_K_FLAT && !insns[i].seg) ||
                    (more && kind && more != kind) || more == UINT32_MAX) {
                    return false;
                }
                kind = more ? more : kind;
            }
            i--;
            k++;
        } else {
            kind = lds_order_class(&insns[i]);
        }
        if (kind && seen && (kind != seen || kind == UINT32_MAX)) {
            split[at] = true;
        }
        seen = kind ? kind : seen;
    }
    return true;
}

/* Does a branch lead back between here and the next barrier or split? */
static bool loops_until_sync(const RdnaInsn *insns, const uint32_t *target_of,
                             const bool *split, uint32_t n, uint32_t from)
{
    uint32_t i;

    for (i = from; i < n; i++) {
        if (i > from && (split[i] || insns[i].kind == RDNA_K_BARRIER)) {
            return false;
        }
        if (insns[i].kind == RDNA_K_BRANCH && target_of[i] <= i) {
            return true;
        }
    }
    return false;
}

static void start_loop(SpvCtx *c, uint32_t *loop_head, uint32_t *loop_cont,
                       uint32_t *loop_merge)
{
    uint32_t body = new_id(c);

    *loop_head = new_id(c);
    *loop_cont = new_id(c);
    *loop_merge = new_id(c);
    regs_flush(c);
    regs_forget(c, 0, REG_SLOTS);
    EMIT(&c->body, OpBranch, *loop_head);
    EMIT(&c->body, OpLabel, *loop_head);
    EMIT(&c->body, OpLoopMerge, *loop_merge, *loop_cont, 0);
    EMIT(&c->body, OpBranch, body);
    EMIT(&c->body, OpLabel, body);
}

static void finish_loop(SpvCtx *c, uint32_t loop_head, uint32_t loop_cont,
                        uint32_t loop_merge, uint32_t limit)
{
    uint32_t iter, more;

    EMIT(&c->body, OpBranch, loop_cont);
    EMIT(&c->body, OpLabel, loop_cont);
    iter = U2(OpIAdd, load(c, c->t_u32, c->v_iter), K(1));
    store(c, c->v_iter, iter);
    more = op2(c, OpLogicalAnd, c->t_bool,
               B2(OpULessThan, load(c, c->t_u32, c->v_pc), K(limit)),
               B2(OpULessThan, iter, K(SPV_LOOP_BUDGET)));
    EMIT(&c->body, OpBranchConditional, more, loop_head, loop_merge);
    EMIT(&c->body, OpLabel, loop_merge);
    regs_forget(c, 0, REG_SLOTS);
    if (c->stage == PROSPERO_STAGE_CS) {
        set_status(c, B2(OpULessThan, load(c, c->t_u32, c->v_pc),
                         K(limit)));
    }
}

static void finish_loop_header(SpvCtx *c, uint32_t loop_head,
                               uint32_t loop_cont, uint32_t loop_merge,
                               uint32_t header)
{
    uint32_t iter, more;

    regs_flush(c);
    EMIT(&c->body, OpBranch, loop_cont);
    EMIT(&c->body, OpLabel, loop_cont);
    iter = U2(OpIAdd, load(c, c->t_u32, c->v_iter), K(1));
    store(c, c->v_iter, iter);
    more = op2(c, OpLogicalAnd, c->t_bool,
               B2(OpIEqual, load(c, c->t_u32, c->v_pc), K(header)),
               B2(OpULessThan, iter, K(SPV_LOOP_BUDGET)));
    EMIT(&c->body, OpBranchConditional, more, loop_head, loop_merge);
    EMIT(&c->body, OpLabel, loop_merge);
    regs_forget(c, 0, REG_SLOTS);
    if (c->stage == PROSPERO_STAGE_CS) {
        set_status(c, B2(OpIEqual, load(c, c->t_u32, c->v_pc), K(header)));
    }
}

/* Specialize the first straight-line PS test:
 *   image_load red -> vN, [independent loads], cmpx_lt_f32 0, vN, execz L.
 * The host must prove the whole first texture has no positive red value
 * on every bind. Out-of-bounds loads read zero. Then EXEC is empty for
 * every wave at the branch, irrespective of how fragments are grouped.
 * Keep the compare, mask restoration and actual output computations. */
static int ps_nonpositive_path(RdnaInsn *insns, int n)
{
    int i = 0, next;
    uint32_t reg;
    const RdnaInsn *cmp, *br;
    bool saved[106] = { false };

    while (i < n && insns[i].kind != RDNA_K_IMAGE) {
        const RdnaInsn *a = &insns[i++];
        switch (a->kind) {
        case RDNA_K_NOP:
            break;
        case RDNA_K_VALU:
            if (a->enc != RDNA_ENC_VOP1 || a->dpp || a->sdwa ||
                (a->alu != RDNA_A_MOV && a->alu != RDNA_A_U32_F32 &&
                 a->alu != RDNA_A_I32_F32) || a->src[0] < 255) {
                return 0;
            }
            break;
        case RDNA_K_SMEM:
            if (a->mem_op != RDNA_M_LOAD || a->dst + a->count > 106 ||
                a->sbase > 104 || a->soffset != 125 || a->buffer_rsrc ||
                saved[a->sbase] || saved[a->sbase + 1]) {
                return 0;
            }
            for (unsigned j = 0; j < a->count; j++) {
                if (saved[a->dst + j]) {
                    return 0;
                }
            }
            break;
        case RDNA_K_SALU:
            if (a->alu != RDNA_A_MOV || !a->dst_wide || a->src[0] != 126 ||
                a->dst > 104 || (a->dst & 1)) {
                return 0;
            }
            saved[a->dst] = saved[a->dst + 1] = true;
            break;
        default:
            return 0;
        }
    }
    if (i == n || insns[i].dmask != 1 || insns[i].d16 ||
        insns[i].op || insns[i].dim != 1) {
        return 0;
    }
    reg = insns[i++].vdata;
    for (int j = i - 1; j < n && (insns[j].kind == RDNA_K_IMAGE ||
                                  insns[j].kind == RDNA_K_NOP); j++) {
        if (insns[j].kind == RDNA_K_IMAGE) {
            uint32_t t = insns[j].srsrc;
            if (t + 8 > 106) {
                return 0;
            }
            for (unsigned k = 0; k < 8; k++) {
                if (saved[t + k]) {
                    return 0;
                }
            }
        }
    }
    for (; i < n; i++) {
        const RdnaInsn *a = &insns[i];
        if (a->kind == RDNA_K_NOP) {
            continue;
        }
        if (a->kind != RDNA_K_IMAGE) {
            break;
        }
        if (a->op || a->dim != 1 || a->d16 ||
            ((reg - a->vdata) & 255u) < 4u) {
            return 0;
        }
    }
    if (i + 2 >= n) {
        return 0;
    }
    cmp = &insns[i];
    br = &insns[i + 1];
    if (cmp->kind != RDNA_K_VCMP || cmp->enc != RDNA_ENC_VOPC ||
        !cmp->cmpx || cmp->alu != RDNA_C_LT || cmp->cmp_type != RDNA_T_F32 ||
        cmp->dpp || cmp->sdwa || cmp->neg || cmp->abs ||
        cmp->src[0] != 128 || cmp->src[1] != 256 + reg ||
        br->kind != RDNA_K_BRANCH || br->alu != RDNA_BR_EXECZ || br->simm <= 0) {
        return 0;
    }
    next = i + 2;
    for (i = next; i < n && insns[i].pc != br->pc + 1u + br->simm; i++) {
    }
    if (i == n || i == next) {
        return 0;
    }
    /* A fragment invocation models its own EXEC bit. A popcount or any
     * other observation of the full saved mask would require the wave. */
    for (int j = i; j < n; j++) {
        const RdnaInsn *a = &insns[j];
        switch (a->kind) {
        case RDNA_K_SALU:
            if (a->alu != RDNA_A_MOV || !a->dst_wide || a->dst != 126 ||
                a->src[0] > 104 || (a->src[0] & 1) || !saved[a->src[0]]) {
                return 0;
            }
            break;
        case RDNA_K_VALU:
            if (a->alu != RDNA_A_PKRTZ_F16 || a->dpp || a->sdwa ||
                a->src[0] < 256 || (a->src[1] < 256 && a->src[1] != 128)) {
                return 0;
            }
            break;
        case RDNA_K_NOP:
        case RDNA_K_EXP: case RDNA_K_ENDPGM:
            break;
        default:
            return 0;
        }
    }
    memmove(insns + next, insns + i, (n - i) * sizeof(*insns));
    return next + n - i;
}

/* *bary: use barycentrics; if not, it is set when they would have helped. */
static bool compile_program(const uint32_t *code, uint32_t nwords,
                            const RdnaSpirvOptions *opt, RdnaSpirvModule *out,
                            char *err, size_t err_len, bool guarded, bool *bary)
{
    g_autofree RdnaInsn *insns = NULL;
    g_autofree int32_t *block_of_pc = NULL;
    g_autofree bool *leader = NULL;
    g_autofree bool *split = NULL;      /* a barrier of ours before it */
    g_autofree uint8_t *own = NULL;
    g_autofree uint8_t *blk_lds = NULL; /* lds_open where a block starts */
    uint32_t last_write = 0;            /* the last that may write LDS */
    g_autofree uint32_t *target_of = NULL;
    g_autofree int16_t *store_at = NULL, *image_at = NULL;
    g_autofree int16_t *src0_node = NULL, *src1_node = NULL;
    g_autofree int16_t *blk_origin = NULL;
    g_autofree int16_t *blk_add_node = NULL;
    g_autofree uint32_t *blk_add_cv = NULL;
    g_autofree bool *blk_reached = NULL;
    g_autofree uint8_t *blk_guard = NULL;
    ProsperoShaderStage stage = opt->stage;
    SpvCtx ctx = { 0 }, *c = &ctx;
    bool loop_open = false;
    uint32_t threads = 0;
    uint32_t t_arr_sgpr, t_arr_vgpr, t_arr_ubo, t_rtarr, t_ubo;
    uint32_t t_ptr_fn_sgpr, t_ptr_fn_vgpr, t_ptr_ubo, t_fn;
    uint32_t t_ptr_fn_lds = 0, null_lds = 0;
    uint32_t t_ptr_in_u32, t_ptr_in_uvec3, t_ptr_in_bool, t_ptr_out_f32;
    uint32_t null_sgpr, null_vgpr, main_id, entry, nblocks = 0, merge = 0;
    uint32_t loop_head = 0, loop_cont = 0, loop_merge = 0, cur_blk = 0;
    uint32_t modes[16], nmodes = 0, max_user, i, k;
    bool block_open = false, ok = true, indirect = false;
    int16_t unwritten[ORIGINS];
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

    if (guarded) {
        n = ps_nonpositive_path(insns, n);
        if (!n) {
            return false;
        }
        out->guard_nonpositive = true;
    }
    out->delay_shift = is_delay_shift(insns, (uint32_t)n, opt);

    /* Split into basic blocks. */
    leader = g_new0(bool, n);
    split = g_new0(bool, n);
    target_of = g_new0(uint32_t, n);
    store_at = g_new(int16_t, n);
    image_at = g_new(int16_t, n);
    if (stage == PROSPERO_STAGE_CS) {
        src0_node = g_new(int16_t, n);
        src1_node = g_new(int16_t, n);
    }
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
        if (in->kind == RDNA_K_CALL ||
            (in->kind == RDNA_K_SUBVLOOP && !in->alu)) {
            int64_t target = (int64_t)in->pc + 1 + in->simm;
            for (k = 0; k < (uint32_t)n && insns[k].pc != target; k++) {
            }
            if (k == (uint32_t)n ||
                (in->kind == RDNA_K_SUBVLOOP && k <= i)) {
                snprintf(err, err_len, "SPIR-V: bad branch target");
                return false;
            }
            leader[k] = true;
            target_of[i] = k;
        }
        if (in->kind == RDNA_K_SWAPPC && stage == PROSPERO_STAGE_CS) {
            k = sled_exit(insns, n, i);
            if (k) {
                leader[k] = true;
                target_of[i] = k;
            }
        }
        if (in->kind == RDNA_K_SWAPPC || in->kind == RDNA_K_SETPC ||
            in->kind == RDNA_K_CALL || in->kind == RDNA_K_TRAP) {
            /* all of these need the status word, which only compute has */
            if (stage != PROSPERO_STAGE_CS) {
                snprintf(err, err_len, "SPIR-V: %s outside a compute shader",
                         in->kind == RDNA_K_TRAP ? "trap or halt"
                         : in->kind == RDNA_K_CALL ? "S_CALL_B64"
                         : in->kind == RDNA_K_SETPC
                           ? "indirect S_SETPC_B64 branch"
                           : "indirect S_SWAPPC_B64 branch");
                return false;
            }
            /* a delay sled is not a computed jump */
            if (in->kind == RDNA_K_SETPC || in->kind == RDNA_K_CALL ||
                (in->kind == RDNA_K_SWAPPC && !target_of[i])) {
                indirect = true;
            }
            out->has_loop = true;       /* the host then checks the status */
        }
        if ((in->kind == RDNA_K_FLAT || packed_offen_load(in)) &&
            stage == PROSPERO_STAGE_CS) {
            out->has_loop = true;       /* out-of-window accesses */
        }
        if ((in->kind == RDNA_K_BRANCH || in->kind == RDNA_K_ENDPGM ||
             in->kind == RDNA_K_SWAPPC || in->kind == RDNA_K_SETPC ||
             in->kind == RDNA_K_CALL || in->kind == RDNA_K_TRAP ||
             (in->kind == RDNA_K_SUBVLOOP && !in->alu)) &&
            i + 1u < (uint32_t)n) {
            leader[i + 1u] = true;
        }
    }
    for (i = 0; i < (uint32_t)n; i++) {
        /* A program for wave32 handles EXEC as one word. */
        c->mask_pair |= insns[i].kind == RDNA_K_SALU && insns[i].dst_wide &&
                        (insns[i].dst == 126 || insns[i].saveexec);
        /* FLAT without a segment can reach LDS, if the program has any. */
        if (insns[i].kind == RDNA_K_DS ||
            (insns[i].kind == RDNA_K_FLAT && !insns[i].seg &&
             stage == PROSPERO_STAGE_CS && (opt->rsrc2 >> 15 & 511u))) {
            uint64_t count = (uint64_t)opt->local[0] * opt->local[1] * opt->local[2];

            /*
             * An NGG program that culls keeps the positions of its group in
             * LDS. Here a group is one vertex and no primitive: nothing is
             * culled or compacted (the rasteriser culls), and every address
             * is a static offset from entry 0.
             */
            if (stage == PROSPERO_STAGE_VS && opt->ngg &&
                insns[i].mem_op != RDNA_M_ATOMIC && !insns[i].gds) {
                const RdnaInsn *in = &insns[i];
                uint32_t scale = in->ds_st64 ? 256u : 4u;
                uint32_t end = in->ds_two
                    ? MAX(in->offset, in->offset1) * scale
                    : in->offset | in->offset1 << 8;

                end = DIV_ROUND_UP(end, 4u) + in->count + 16u;
                if (end > 4096u) {
                    snprintf(err, err_len, "SPIR-V: unsupported LDS allocation");
                    return false;
                }
                c->vertex_lds = true;
                c->lds_words = MAX(c->lds_words, end);
                continue;
            }
            if (stage == PROSPERO_STAGE_PS && lds_is_private(insns, leader, i)) {
                c->pixel_lds = true;
                c->lds_words = MAX(c->lds_words, insns[i].offset1 + 1u);
                continue;
            }
            c->lds_words = ((opt->rsrc2 >> 15) & 511u) * 128u;
            if (stage != PROSPERO_STAGE_CS || !count || count > 1024 ||
                !c->lds_words || c->lds_words > 4096 ||
                c->lds_words > 64 * count) {
                snprintf(err, err_len, "SPIR-V: unsupported LDS allocation");
                return false;
            }
            threads = count;
            out->uses_lds = true;
        }
    }
    if (stage == PROSPERO_STAGE_CS && !out->uses_lds) {
        uint64_t count = (uint64_t)opt->local[0] * opt->local[1] * opt->local[2];
        bool barrier = false, lanes = false;

        /* A barrier between buffer accesses needs the group too, and none of
         * its LDS. Lanes that talk to each other stay with the rules below. */
        for (i = 0; i < (uint32_t)n; i++) {
            barrier |= insns[i].kind == RDNA_K_BARRIER;
            lanes |= insns[i].kind == RDNA_K_LANE || insns[i].dpp ||
                     (insns[i].kind == RDNA_K_VALUX &&
                      (insns[i].alu == RDNA_X_PERMLANE16 ||
                       insns[i].alu == RDNA_X_PERMLANEX16));
        }
        if (barrier && !lanes && count > 1 && count <= 1024) {
            threads = count;
            c->lds_words = 1;
            out->uses_lds = true;
        }
    }
    /* The only wave of a group may have fewer than 64 lanes. */
    c->wave64 = out->uses_lds && opt->wave64_count == 1 && threads <= 64;
    c->wave_scratch_end = c->lds_words + (c->wave64 ? 2 : 0);
    /* The only wave of a group uses branch consensus, including across loop
     * iterations. Its ballot and exchange slots may overlap because each
     * read phase finishes with a workgroup barrier. Never use private
     * scratch alone to admit a previously unproven S_BARRIER. */
    if (stage == PROSPERO_STAGE_CS && opt->wave64_count == 1 &&
        (uint64_t)opt->local[0] * opt->local[1] * opt->local[2] <= 64) {
        bool lanes = false, barrier = false;

        for (i = 0; i < (uint32_t)n; i++) {
            const RdnaInsn *in = &insns[i];

            lanes |= (in->kind == RDNA_K_BRANCH &&
                      (in->alu == RDNA_BR_VCCZ || in->alu == RDNA_BR_VCCNZ)) ||
                     (in->dpp && (out->uses_lds ||
                                  (in->kind == RDNA_K_VALU &&
                                   (in->alu == RDNA_A_MOV || in->alu == RDNA_A_OR ||
                                    ((in->w[0] & 511) == 250 &&
                                     ((in->w[1] >> 8 & 511) >= 0x100 ||
                                      in->w[1] >> 24 != 255)))))) ||
                     (in->kind == RDNA_K_LANE && in->alu < RDNA_LANE_MOVRELD) ||
                     (in->kind == RDNA_K_VALUX &&
                      (in->alu == RDNA_X_PERMLANE16 ||
                       in->alu == RDNA_X_PERMLANEX16));
            barrier |= in->kind == RDNA_K_BARRIER;
        }
        if (lanes && (out->uses_lds || !barrier)) {
            c->wave64 = out->uses_lds = true;
            threads = opt->local[0] * opt->local[1] * opt->local[2];
            c->wave_scratch_end = c->lds_words + 64u;   /* by lane */
        }
    }
    if (stage == PROSPERO_STAGE_CS && opt->wave64_count > 1 &&
        opt->wave64_count <= 16 && !out->has_loop && !indirect &&
        (uint64_t)opt->local[0] * opt->local[1] * opt->local[2] ==
            opt->wave64_count * 64u) {
        uint32_t ballots = 0, lane_ops = 0;
        bool exchange = false, vcc_branch = false;
        bool use_sub32 = (opt->host_views & RDNA_HOST_SUBGROUP32) != 0;

        for (i = 0; i < (uint32_t)n; i++) {
            const RdnaInsn *in = &insns[i];

            if (in->kind == RDNA_K_VCMP || in->kind == RDNA_K_VCMPX ||
                in->writes_carry) {
                ballots++;
            }
            if (in->kind == RDNA_K_LANE &&
                (in->alu == RDNA_LANE_READ ||
                 in->alu == RDNA_LANE_READFIRST)) {
                lane_ops++;
            }
            exchange |= in->dpp || in->kind == RDNA_K_LANE ||
                        (in->kind == RDNA_K_VALUX &&
                         (in->alu == RDNA_X_PERMLANE16 ||
                          in->alu == RDNA_X_PERMLANEX16));
            vcc_branch |= in->kind == RDNA_K_BRANCH &&
                          (in->alu == RDNA_BR_VCCZ || in->alu == RDNA_BR_VCCNZ);
        }
        /* Even a straight-line DS pair can communicate between the host
         * subgroups of a guest wave. Use full masks and order each DS.
         * VCC branches also need the whole mask without guest LDS. */
        c->wave64 = exchange || out->uses_lds || vcc_branch;
        if (c->wave64) {
            out->uses_lds = true;
            threads = opt->wave64_count * 64u;
            c->wave_scratch = c->lds_words +
                              (!use_sub32 && exchange ? threads : 0);
            c->wave_scratch_end = MAX(1u, c->wave_scratch +
                                          (ballots +
                                           (use_sub32 ? lane_ops : 0)) *
                                          (threads / 32));
        }
    }
    /* A loop can run a different number of iterations per wave. Only split
     * groups with no guest inter-wave synchronization or shared LDS. */
    if (stage == PROSPERO_STAGE_CS && opt->wave64_count == 4 &&
        opt->local[0] == 256 && opt->local[1] == 1 && opt->local[2] == 1 &&
        out->has_loop && !indirect && !out->uses_lds &&
        getenv("PROSPERO_EXPERIMENTAL_SPLIT_WAVES") &&
        !(opt->rsrc2 & (511u << 15))) {
        bool exchange = false, independent = true;
        for (i = 0; i < (uint32_t)n; i++) {
            const RdnaInsn *a = &insns[i];
            exchange |= a->kind == RDNA_K_LANE && a->alu == RDNA_LANE_READFIRST;
            if (a->kind == RDNA_K_BARRIER || a->kind == RDNA_K_DS ||
                a->kind == RDNA_K_FLAT ||
                (a->kind == RDNA_K_BUFFER && a->mem_op == RDNA_M_ATOMIC) ||
                (a->kind == RDNA_K_IMAGE && a->mem_op == RDNA_M_ATOMIC)) {
                independent = false;
            }
        }
        if (exchange && independent) {
            out->uses_lds = out->split_waves = c->wave64 = true;
            threads = c->wave_scratch_end = 64;
        }
    }
    c->wave_threads = c->wave64 ? ROUND_UP(threads, 64u) : 0;
    /*
     * One complete wave: each half of it runs as one subgroup of the host,
     * which then collects the half's mask by itself. The host may put the
     * invocations of a group into subgroups in any order, so that the lane
     * number comes from the subgroup and the local ID from the lane.
     */
    if (c->wave64 && (threads == 64u || c->wave_threads > 64u) &&
        (opt->host_views & RDNA_HOST_SUBGROUP32)) {
        c->sub32 = true;
        if (threads == 64u) {
            c->ballot_at = c->wave_scratch_end;
            c->wave_scratch_end += 8u;      /* two sets of two pairs */
        }
        out->full_subgroups = true;
    }
    /* Every invocation must reach each barrier in order. Allow forward
     * diamonds and bounded loops between barriers, never a jump around one
     * or an early exit. Behind the last barrier, with LDS only read from
     * there on, invocations no longer meet: the control flow is then as free
     * as in a program without LDS. */
    {
        uint32_t alone = UINT32_MAX, last_barrier = 0, nloops;
        g_autofree uint32_t *loop = g_new(uint32_t, 2u * n + 2u);
        bool barrier_seen = false, agree = false;

        for (i = 0; i < (uint32_t)n; i++) {
            if (insns[i].kind == RDNA_K_BARRIER) {
                alone = i + 1u;
            } else if (insns[i].kind == RDNA_K_DS &&
                       insns[i].mem_op != RDNA_M_LOAD) {
                alone = UINT32_MAX;
            }
        }
        if (c->wave64) {
            alone = UINT32_MAX;
        } else if (out->uses_lds && threads > 1 && !indirect) {
            bool plain = true, seen = false;
            uint32_t last = 0;

            /* Only where the simple rules below would refuse the program. */
            for (i = 0; i < (uint32_t)n; i++) {
                if (insns[i].kind == RDNA_K_BARRIER) {
                    seen = true;
                    last = i;
                }
                if (insns[i].kind != RDNA_K_BRANCH || i >= alone) {
                    continue;
                }
                if ((insns[i].alu != RDNA_BR_ALWAYS &&
                     (insns[i].alu != RDNA_BR_EXECZ || target_of[i] <= i)) ||
                    (seen && target_of[i] <= i &&
                     !loop_between_barriers(insns, target_of, (uint32_t)n,
                                            last, target_of[i], i))) {
                    plain = false;
                }
            }
            agree = !plain &&
                    branches_agree(insns, target_of, (uint32_t)n, alone, loop,
                                   &nloops) &&
                    order_lds(insns, (uint32_t)n, alone, loop, nloops, split);
            for (i = 0; i < (uint32_t)n; i++) {
                leader[i] |= split[i];
            }
        }
        for (i = 0; i < (uint32_t)n; i++) {
            const RdnaInsn *in = &insns[i];

            if (c->wave64) {
                if (indirect || in->kind == RDNA_K_SWAPPC ||
                    in->kind == RDNA_K_SUBVLOOP || in->kind == RDNA_K_CALL ||
                    in->kind == RDNA_K_SETPC || in->kind == RDNA_K_WREXEC ||
                    in->kind == RDNA_K_SMOVREL ||
                    c->wave_scratch_end > 4096) {
                    snprintf(err, err_len, "SPIR-V: unsupported wave64 LDS control");
                    return false;
                }
            } else if (out->uses_lds && threads > 1) {
                /* An EXECZ forward skip can guard a masked vector region.
                 * VCC/SCC tests and EXECNZ loops need a wave-wide decision.
                 * A literal partial EXEC cannot be represented by bit zero. */
                if (i < alone && in->kind == RDNA_K_BRANCH && !agree &&
                    in->alu != RDNA_BR_ALWAYS &&
                    (in->alu != RDNA_BR_EXECZ || target_of[i] <= i)) {
                    snprintf(err, err_len, "SPIR-V: wave branch with LDS");
                    return false;
                }
                if (in->kind == RDNA_K_SALU &&
                    (in->dst == 126 || in->saveexec) && in->src[0] >= 128 &&
                    in->src[0] != 128 && in->src[0] != 193) {
                    snprintf(err, err_len, "SPIR-V: partial EXEC mask with LDS");
                    return false;
                }
            }
            if (insns[i].kind == RDNA_K_BRANCH) {
                if (agree) {
                    continue;
                }
                if (barrier_seen && target_of[i] <= i && target_of[i] < alone) {
                    if (c->wave64 || indirect ||
                        !loop_between_barriers(insns, target_of, (uint32_t)n,
                                               last_barrier, target_of[i], i)) {
                        snprintf(err, err_len, "SPIR-V: loop after barrier");
                        return false;
                    }
                    split[target_of[i]] = true;
                }
            } else if (insns[i].kind == RDNA_K_BARRIER) {
                /* Ballots and lane exchanges use private workgroup scratch.
                 * Only guest DS instructions establish an LDS allocation.
                 * Barriers are outside of the blocks: a lane that ended or
                 * jumped over one still gets to it. */
                bool inside = false;

                for (k = i + 1u; k < (uint32_t)n && !inside; k++) {
                    inside = insns[k].kind == RDNA_K_BRANCH &&
                             target_of[k] <= i;
                }
                if (!c->lds_words || indirect || inside) {
                    snprintf(err, err_len, "SPIR-V: unproven workgroup barrier");
                    return false;
                }
                barrier_seen = leader[i] = true;
                last_barrier = i;
            }
        }
    }
    for (i = 0; i < (uint32_t)n; i++) {
        if (leader[i]) {
            block_of_pc[insns[i].pc] = (int32_t)nblocks++;
        }
    }

    c->opt = opt;
    c->mod = out;
    c->insns = insns;
    c->ninsns = (uint32_t)n;
    c->leader = leader;
    c->bary = *bary;
    c->stage = stage;
    if (stage == PROSPERO_STAGE_PS || stage == PROSPERO_STAGE_CS) {
        find_spills(c, insns, (uint32_t)n, leader, target_of);
    }
    for (i = 0; i < (uint32_t)n; i++) {
        if (insns[i].kind == RDNA_K_SMOVREL) {
            c->dyn_sgpr = true;
        } else if ((insns[i].kind == RDNA_K_LANE &&
                    insns[i].alu >= RDNA_LANE_MOVRELD) ||
                   (insns[i].kind == RDNA_K_VSWAP && insns[i].alu != 0)) {
            c->dyn_vgpr = true;
        }
    }
    c->straight = nblocks == 1u;
    max_user = stage == PROSPERO_STAGE_CS ? 16u : RDNA_SPIRV_MAX_USER;
    c->user_sgprs = ((opt->rsrc2 >> 1) & 0x1fu) |
                    (((opt->rsrc2 >> 27) & 1u) << 5);
    c->user_sgprs = MIN(max_user, c->user_sgprs);
    c->user_base = (stage == PROSPERO_STAGE_VS && opt->ngg) ? 8u : 0u;
    c->draw_params = stage == PROSPERO_STAGE_VS &&
                     (opt->host_views & RDNA_HOST_DRAW_PARAMS) != 0u;
    for (i = 0; i < ORIGINS; i++) {
        c->origin[i] = (i >= c->user_base &&
                        i < c->user_base + c->user_sgprs)
                       ? ORIGIN_USER : ORIGIN_NONE;
    }
    if (c->draw_params) {
        uint32_t vtx_u = opt->ps_input_addr & 0xffu;
        uint32_t inst_u = (opt->ps_input_addr >> 8) & 0xffu;
        uint32_t draw_u = (opt->ps_input_addr >> 16) & 0xffu;
        if (vtx_u && vtx_u <= c->user_sgprs) {
            c->origin[c->user_base + vtx_u - 1u] = ORIGIN_NONE;
        }
        if (inst_u && inst_u <= c->user_sgprs) {
            c->origin[c->user_base + inst_u - 1u] = ORIGIN_NONE;
        }
        if (draw_u && draw_u <= c->user_sgprs) {
            c->origin[c->user_base + draw_u - 1u] = ORIGIN_NONE;
        }
    }
    c->last_add_node = ORIGIN_NONE;

    begin_module(c);
    main_id = new_id(c);
    c->c_true = new_id(c);
    c->c_false = new_id(c);
    EMIT(&c->types, OpConstantTrue, c->t_bool, c->c_true);
    EMIT(&c->types, OpConstantFalse, c->t_bool, c->c_false);

    /* Uniform arrays need a 16-byte stride, hence uvec4[]. */
    t_arr_sgpr = c->dyn_sgpr ? new_id(c) : 0;
    t_arr_vgpr = c->dyn_vgpr ? new_id(c) : 0;
    t_arr_ubo = new_id(c);
    t_rtarr = new_id(c);
    t_ubo = new_id(c);
    c->t_ssbo = new_id(c);
    {
        uint32_t cubo = const_u32(c, RDNA_SPIRV_UBO_DWORDS / 4u);
        if (c->dyn_sgpr) {
            uint32_t c128 = const_u32(c, 128);
            EMIT(&c->types, OpTypeArray, t_arr_sgpr, c->t_u32,
                 c->nspills && stage == PROSPERO_STAGE_PS
                 ? K(128u + c->nspills) : c128);
        }
        if (c->dyn_vgpr) {
            uint32_t c256 = const_u32(c, 256);
            EMIT(&c->types, OpTypeArray, t_arr_vgpr, c->t_u32, c256);
        }
        EMIT(&c->types, OpTypeArray, t_arr_ubo, c->t_uvec4, cubo);
    }
    EMIT(&c->types, OpTypeRuntimeArray, t_rtarr, c->t_u32);
    EMIT(&c->types, OpTypeStruct, t_ubo, t_arr_ubo);
    EMIT(&c->types, OpTypeStruct, c->t_ssbo, t_rtarr);
    c->t_ptr_fn_u32 = pointer_type(c, ScFunction, c->t_u32);
    t_ptr_fn_sgpr = c->dyn_sgpr ? pointer_type(c, ScFunction, t_arr_sgpr) : 0;
    t_ptr_fn_vgpr = c->dyn_vgpr ? pointer_type(c, ScFunction, t_arr_vgpr) : 0;
    t_ptr_ubo = pointer_type(c, ScUniform, t_ubo);
    c->t_ptr_ubo_u32 = pointer_type(c, ScUniform, c->t_u32);
    c->t_ptr_ssbo = pointer_type(c, ScStorageBuffer, c->t_ssbo);
    c->t_ptr_ssbo_u32 = pointer_type(c, ScStorageBuffer, c->t_u32);
    t_ptr_in_u32 = pointer_type(c, ScInput, c->t_u32);
    t_ptr_in_uvec3 = pointer_type(c, ScInput, c->t_uvec3);
    t_ptr_in_bool = pointer_type(c, ScInput, c->t_bool);
    c->t_ptr_in_vec4 = pointer_type(c, ScInput, c->t_vec4);
    if (c->bary) {
        uint32_t arr = new_id(c);

        EMIT(&c->types, OpTypeArray, arr, c->t_vec4, K(3));
        c->t_ptr_in_verts = pointer_type(c, ScInput, arr);
        c->t_ptr_in_f32 = pointer_type(c, ScInput, c->t_f32);
        c->t_ptr_in_vec3 = pointer_type(c, ScInput, c->t_vec3);
    }
    c->t_ptr_out_vec4 = pointer_type(c, ScOutput, c->t_vec4);
    t_ptr_out_f32 = pointer_type(c, ScOutput, c->t_f32);
    t_fn = new_id(c);
    EMIT(&c->types, OpTypeFunction, t_fn, c->t_void);
    null_sgpr = 0;
    null_vgpr = 0;
    if (c->dyn_sgpr) {
        null_sgpr = new_id(c);
        EMIT(&c->types, OpConstantNull, t_arr_sgpr, null_sgpr);
    }
    if (c->dyn_vgpr) {
        null_vgpr = new_id(c);
        EMIT(&c->types, OpConstantNull, t_arr_vgpr, null_vgpr);
    }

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
    if (out->uses_lds) {
        uint32_t arr = new_id(c);

        EMIT(&c->types, OpTypeArray, arr, c->t_u32, K(c->wave_scratch_end));
        c->t_ptr_lds = pointer_type(c, ScWorkgroup, c->t_u32);
        c->v_lds = new_id(c);
        declare_var(&c->types, pointer_type(c, ScWorkgroup, arr),
                    c->v_lds, ScWorkgroup);
    }
    if (c->vertex_lds || c->pixel_lds) {
        uint32_t arr = new_id(c);

        EMIT(&c->types, OpTypeArray, arr, c->t_u32, K(c->lds_words));
        t_ptr_fn_lds = pointer_type(c, ScFunction, arr);
        null_lds = new_id(c);
        EMIT(&c->types, OpConstantNull, arr, null_lds);
        c->t_ptr_lds = c->t_ptr_fn_u32;
        c->v_lds = new_id(c);
    }
    if ((out->has_loop || out->uses_lds) && stage == PROSPERO_STAGE_CS) {
        need_status(c);
    }

    if (stage == PROSPERO_STAGE_CS) {
        c->v_wgid = input_var(c, t_ptr_in_uvec3, 26, ScInput);
        if (c->sub32) {
            c->v_subgroup = input_var(c, t_ptr_in_u32, 40, ScInput);
            c->v_sublane = input_var(c, t_ptr_in_u32, 41, ScInput);
        } else {
            c->v_lid = input_var(c, t_ptr_in_uvec3, 27, ScInput);
        }
    } else if (stage == PROSPERO_STAGE_VS) {
        c->v_vid = input_var(c, t_ptr_in_u32, 42, ScInput);
        c->v_iid = input_var(c, t_ptr_in_u32, 43, ScInput);
        if (c->draw_params) {
            c->v_base_vtx = input_var(c, t_ptr_in_u32, 4424, ScInput);
            c->v_base_inst = input_var(c, t_ptr_in_u32, 4425, ScInput);
            if ((opt->ps_input_addr >> 16) & 0xffu) {
                c->v_draw_id = input_var(c, t_ptr_in_u32, 4426, ScInput);
            }
        }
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
    c->v_sgpr = c->dyn_sgpr ? new_id(c) : 0;
    c->v_vgpr = c->dyn_vgpr ? new_id(c) : 0;
    c->reg_ids = c->next_id;
    c->next_id += REG_SLOTS;
    c->v_scc = c->reg_ids + REG_SCC;
    c->v_exec = c->reg_ids + REG_EXEC;
    c->v_pc = new_id(c);
    c->v_alive = new_id(c);
    c->v_iter = new_id(c);
    c->v_missed = new_id(c);
    c->v_ballot = new_id(c);
    if (c->dyn_sgpr) {
        EMIT(&c->body, OpVariable, t_ptr_fn_sgpr, c->v_sgpr, ScFunction,
             null_sgpr);
    }
    if (c->dyn_vgpr) {
        EMIT(&c->body, OpVariable, t_ptr_fn_vgpr, c->v_vgpr, ScFunction,
             null_vgpr);
    }
    if (c->vertex_lds || c->pixel_lds) {
        EMIT(&c->body, OpVariable, t_ptr_fn_lds, c->v_lds, ScFunction,
             null_lds);
    }
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_scc, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_exec, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_pc, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_alive, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_iter, ScFunction);
    declare_var(&c->body, c->t_ptr_fn_u32, c->v_missed, ScFunction);
    if (c->sub32) {
        declare_var(&c->body, c->t_ptr_fn_u32, c->v_ballot, ScFunction);
    }
    c->ptrs_at = c->body.cnt;
    if (c->sub32) {
        store(c, c->v_ballot, K(0));
    }
    store(c, c->v_scc, K(0));
    store(c, c->v_exec, K(1));
    store(c, c->v_pc, K(0));
    store(c, c->v_alive, K(0));
    store(c, c->v_iter, K(0));
    store(c, c->v_missed, K(0));
    {
        uint32_t base_vtx = 0, base_inst = 0, draw_id = 0;
        uint32_t vtx_u = c->draw_params ? (opt->ps_input_addr & 0xffu) : 0u;
        uint32_t inst_u = c->draw_params
                          ? ((opt->ps_input_addr >> 8) & 0xffu) : 0u;
        uint32_t draw_u = c->draw_params
                          ? ((opt->ps_input_addr >> 16) & 0xffu) : 0u;
        if (c->draw_params) {
            base_vtx = load(c, c->t_u32, c->v_base_vtx);
            base_inst = load(c, c->t_u32, c->v_base_inst);
            if (c->v_draw_id) {
                draw_id = load(c, c->t_u32, c->v_draw_id);
            }
        }
        for (i = 0; i < c->user_sgprs; i++) {
            uint32_t val;
            if (inst_u && i == inst_u - 1u) {
                val = base_inst;
            } else if (vtx_u && i == vtx_u - 1u) {
                val = base_vtx;
            } else if (draw_u && i == draw_u - 1u) {
                val = draw_id;
            } else {
                val = ubo_load(c, RDNA_SPIRV_UBO_USER + i);
            }
            store(c, sgpr_ptr(c, c->user_base + i), val);
        }
        if (stage == PROSPERO_STAGE_VS && c->draw_params) {
            /* Kept in base_vtx / base_inst below via c->v_base_vtx / v_base_inst. */
        }
    }
    if (stage == PROSPERO_STAGE_CS) {
        uint32_t wgid = load(c, c->t_uvec3, c->v_wgid);
        uint32_t lid = c->sub32 ? local_of_lane(c)
                                : load(c, c->t_uvec3, c->v_lid);
        uint32_t s = c->user_sgprs;
        if (out->uses_lds) {
            init_lds(c, lid, threads);
        }
        if (opt->rsrc2 & (1u << 10)) {
            reject(c, "thread group size SGPR");
        }
        for (k = 0; k < 3u; k++) {
            if (!k && out->split_waves) {
                uint32_t group = extract(c, c->t_u32, wgid, k);
                uint32_t local = extract(c, c->t_u32, lid, k);
                local = U2(OpIAdd, local, U2(OpIMul, and_k(c, group, 3), K(64)));
                if (opt->rsrc2 & (1u << 7)) {
                    c->origin[s] = ORIGIN_NONE;
                    store(c, sgpr_ptr(c, s++), shr_k(c, group, 2));
                }
                store(c, vgpr_ptr(c, k), local);
                continue;
            }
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

        if (c->draw_params) {
            vid = U2(OpISub, vid, load(c, c->t_u32, c->v_base_vtx));
            iid = U2(OpISub, iid, load(c, c->t_u32, c->v_base_inst));
        }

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
     * One selection construct per basic block. When all backward branches form
     * reducible, properly nested natural loops without interior barriers, emit
     * an OpLoopMerge per loop; otherwise wrap the whole stretch in a single
     * bounded dispatch loop.
     */
    typedef struct {
        uint32_t header, end_blk;
        uint32_t if_merge, head, cont, merge;
    } SpvLoop;
    SpvLoop lstack[16];
    uint32_t ldepth = 0, n_back = 0;
    g_autofree int32_t *loop_end = g_new(int32_t, nblocks);
    g_autofree bool *blk_sync = g_new0(bool, nblocks);
    bool structured = false, block_if_open = false;

    for (i = 0; i < nblocks; i++) {
        loop_end[i] = -1;
    }
    {
        uint32_t b = 0;

        for (i = 0; i < (uint32_t)n; i++) {
            if (leader[i]) {
                b = (uint32_t)block_of_pc[insns[i].pc];
                if (insns[i].kind == RDNA_K_BARRIER || split[i]) {
                    blk_sync[b] = true;
                }
            }
            if (insns[i].kind == RDNA_K_BRANCH && target_of[i] <= i) {
                uint32_t h = (uint32_t)block_of_pc[insns[target_of[i]].pc];

                if ((int32_t)b > loop_end[h]) {
                    loop_end[h] = (int32_t)b;
                }
                n_back++;
            }
        }
    }
    if (!indirect && n_back > 0) {
        uint32_t h, b;

        structured = true;
        for (h = 0; structured && h < nblocks; h++) {
            uint32_t L, depth = 0, p;

            if (loop_end[h] < 0) {
                continue;
            }
            L = (uint32_t)loop_end[h];
            for (b = h + 1u; b <= L; b++) {
                if (blk_sync[b] ||
                    (loop_end[b] >= 0 && (uint32_t)loop_end[b] > L)) {
                    structured = false;
                    break;
                }
            }
            for (p = 0; p <= h; p++) {
                if (loop_end[p] >= (int32_t)L) {
                    depth++;
                }
            }
            if (depth > ARRAY_SIZE(lstack)) {
                structured = false;
            }
        }
        if (structured) {
            uint32_t cur = 0;

            for (i = 0; structured && i < (uint32_t)n; i++) {
                const RdnaInsn *in = &insns[i];

                if (leader[i]) {
                    cur = (uint32_t)block_of_pc[in->pc];
                }
                if (in->kind == RDNA_K_BRANCH || in->kind == RDNA_K_CALL ||
                    (in->kind == RDNA_K_SUBVLOOP && !in->alu) ||
                    (in->kind == RDNA_K_SWAPPC && target_of[i])) {
                    uint32_t t = (uint32_t)block_of_pc[insns[target_of[i]].pc];

                    for (h = 0; h < t; h++) {
                        if (loop_end[h] >= (int32_t)t &&
                            (cur < h || cur > (uint32_t)loop_end[h])) {
                            structured = false;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (out->has_loop && !structured && (indirect || n_back > 0)) {
        start_loop(c, &loop_head, &loop_cont, &loop_merge);
        loop_open = true;
    }
    blk_origin = g_new(int16_t, (size_t)nblocks * ORIGINS);
    blk_add_node = g_new(int16_t, nblocks);
    blk_add_cv = g_new0(uint32_t, nblocks);
    blk_reached = g_new0(bool, nblocks);
    blk_guard = g_new0(uint8_t, nblocks);
    c->guard = 0;
    blk_lds = g_new0(uint8_t, nblocks + 1u);
    for (i = 0; i < (uint32_t)n; i++) {
        if (insns[i].kind == RDNA_K_FLAT ||
            (insns[i].kind == RDNA_K_DS && insns[i].mem_op != RDNA_M_LOAD)) {
            last_write = i;
        }
    }
    if (c->wave64) {
        own = own_masks(insns, target_of, leader, (uint32_t)n, c->ballot_at);
        if (c->wave_threads == 64) {
            own = mark_uniform_branches(insns, target_of, own, (uint32_t)n);
        }
    }
    memcpy(blk_origin, c->origin, sizeof(c->origin));
    blk_add_node[0] = ORIGIN_NONE;
    c->scc_node = ORIGIN_NONE;
    blk_reached[0] = true;
    c->blk_exec = g_new0(bool, nblocks);
    c->blk_exec[0] = true;

    /*
     * With computed jumps a block has no known predecessors: only the SGPRs
     * no instruction writes keep their origin.
     */
    {
        int16_t before[ORIGINS];

        memcpy(before, c->origin, sizeof(before));
        for (i = 0; i < (uint32_t)n; i++) {
            forget_writes(c, &insns[i]);
        }
        memcpy(unwritten, c->origin, sizeof(unwritten));
        memcpy(c->origin, before, sizeof(before));
    }

    for (i = 0; ok && i < (uint32_t)n; i++) {
        const RdnaInsn *in = &insns[i];
        uint32_t blk;

        if (leader[i]) {
            uint32_t j;
            bool full;

            c->add_sum = ORIGIN_NONE;
            c->scc_node = ORIGIN_NONE;
            blk = (uint32_t)block_of_pc[in->pc];
            cur_blk = blk;
            c->entry_block = !blk;
            if (in->kind == RDNA_K_BARRIER || split[i]) {
                if (loop_open) {
                    finish_loop(c, loop_head, loop_cont, loop_merge, blk);
                }
                lds_barrier(c);
                if (!structured) {
                    loop_open = loops_until_sync(insns, target_of, split,
                                                 (uint32_t)n, i);
                    if (loop_open) {
                        start_loop(c, &loop_head, &loop_cont, &loop_merge);
                    }
                }
            }
            if (blk_reached[blk]) {
                memcpy(c->origin, blk_origin + blk * ORIGINS, sizeof(c->origin));
                c->last_add_node = blk_add_node[blk];
                c->last_add_cv = blk_add_cv[blk];
            } else {
                for (j = 0; j < ORIGINS; j++) {
                    c->origin[j] = ORIGIN_NONE;
                }
                c->last_add_node = ORIGIN_NONE;
            }
            /* Not known where a later block jumps back to. */
            c->guard = blk_reached[blk] && !indirect ? blk_guard[blk] : 0;
            for (j = i; c->guard && j < (uint32_t)n; j++) {
                if (target_of[j] == i && (insns[j].kind == RDNA_K_BRANCH ||
                                          insns[j].kind == RDNA_K_SWAPPC ||
                                          insns[j].kind == RDNA_K_SUBVLOOP ||
                                          insns[j].kind == RDNA_K_CALL)) {
                    c->guard = 0;
                }
            }
            full = blk_reached[blk] && c->blk_exec[blk];
            /* Registers a loop rewrites are unknown from its header on. */
            for (j = i; j < (uint32_t)n; j++) {
                if (insns[j].kind == RDNA_K_BRANCH && target_of[j] == i) {
                    forget_loop(c, insns, i, j);
                    c->last_add_node = ORIGIN_NONE;
                    full = false;
                }
            }
            if (indirect) {
                memcpy(c->origin, unwritten, sizeof(c->origin));
                c->last_add_node = ORIGIN_NONE;
                full = false;
            }
            /* What came before, and what a later block that jumps back did. */
            c->lds_open = blk_lds[blk];
            for (j = i; j < (uint32_t)n; j++) {
                if (insns[j].kind == RDNA_K_BRANCH && target_of[j] == i) {
                    c->lds_open |= LDS_READ;
                    c->lds_open |= last_write >= i ? LDS_WRITE : 0;
                }
            }
            if (indirect || !blk_reached[blk]) {
                c->lds_open = LDS_READ | LDS_WRITE;
            }
            if (structured && loop_end[blk] >= 0) {
                SpvLoop *lp = &lstack[ldepth++];

                lp->header = blk;
                lp->end_blk = (uint32_t)loop_end[blk];
                lp->if_merge = begin_if(c, B2(OpIEqual,
                                              load(c, c->t_u32, c->v_pc),
                                              K(blk)));
                start_loop(c, &lp->head, &lp->cont, &lp->merge);
                block_if_open = false;
            } else {
                c->block_cond = B2(OpIEqual, load(c, c->t_u32, c->v_pc),
                                   K(blk));
                c->block_merge = begin_if(c, c->block_cond);
                block_if_open = true;
            }
            if (full) {
                c->reg.val[REG_EXEC] = K(1);
            }
            block_open = true;
        }
        c->stored = c->sampled = -1;
        c->own = own ? own[i] : 0;
        if (src0_node) {
            src0_node[i] = in->nsrc > 0 && in->src[0] < 128u
                           ? (int16_t)origin_of(c, in->src[0]) : ORIGIN_NONE;
            src1_node[i] = in->nsrc > 1 && in->src[1] < 128u
                           ? (int16_t)origin_of(c, in->src[1]) : ORIGIN_NONE;
        }
        ok = lower_insn(c, in);
        if (ok && stage == PROSPERO_STAGE_CS) {
            spill_origin(c, in);
        }
        store_at[i] = (int16_t)c->stored;
        image_at[i] = (int16_t)c->sampled;
        merge = c->block_merge;
        if (ok && (i + 1u == (uint32_t)n || leader[i + 1u])) {
            uint32_t next = i + 1u < (uint32_t)n
                            ? (uint32_t)block_of_pc[insns[i + 1u].pc]
                            : nblocks;
            uint32_t pc_val;

            if (indirect) {
                /* every block starts from `unwritten` */
            } else if (blk_reached[cur_blk]) {
                bool jumps = in->kind == RDNA_K_BRANCH ||
                             in->kind == RDNA_K_SWAPPC ||
                             (in->kind == RDNA_K_SUBVLOOP && !in->alu);

                if (jumps) {
                    uint32_t tgt =
                        (uint32_t)block_of_pc[insns[target_of[i]].pc];
                    bool scc = in->kind == RDNA_K_BRANCH && tgt != next &&
                               (in->alu == RDNA_BR_SCC0 ||
                                in->alu == RDNA_BR_SCC1);
                    bool set = in->alu == RDNA_BR_SCC1;

                    if (tgt > cur_blk) {
                        propagate_origin(c, blk_origin, blk_add_node,
                                         blk_add_cv, blk_reached, blk_guard,
                                         tgt, scc ? guard_add(c, set)
                                                  : c->guard);
                    }
                    if (((in->kind == RDNA_K_BRANCH &&
                          in->alu != RDNA_BR_ALWAYS) ||
                         in->kind == RDNA_K_SUBVLOOP) && next < nblocks) {
                        propagate_origin(c, blk_origin, blk_add_node,
                                         blk_add_cv, blk_reached, blk_guard,
                                         next, scc ? guard_add(c, !set)
                                                   : c->guard);
                    }
                } else if (in->kind != RDNA_K_ENDPGM && next < nblocks) {
                    propagate_origin(c, blk_origin, blk_add_node,
                                     blk_add_cv, blk_reached, blk_guard, next,
                                     c->guard);
                }
            }
            if (in->kind == RDNA_K_ENDPGM) {
                pc_val = K(nblocks);
            } else if (in->kind == RDNA_K_TRAP) {
                /* the software run then reports the halt */
                set_status(c, c->c_true);
                pc_val = K(nblocks);
            } else if (in->kind == RDNA_K_CALL || in->kind == RDNA_K_SETPC ||
                       (in->kind == RDNA_K_SWAPPC && !target_of[i])) {
                uint32_t lo = K(0), hi = K(0);

                /* the target is read before the link replaces it */
                if (in->kind != RDNA_K_CALL) {
                    lo = rd(c, in->src[0], in->lit);
                    hi = rd_hi(c, in->src[0]);
                }
                if (in->kind != RDNA_K_SETPC) {
                    uint32_t ret_lo, ret_hi;

                    pc_value(c, (in->pc + in->len) * 4u, &ret_lo, &ret_hi);
                    wr_s(c, in->dst, ret_lo);
                    wr_s(c, in->dst + 1u, ret_hi);
                }
                pc_val = in->kind == RDNA_K_CALL
                         ? K((uint32_t)block_of_pc[insns[target_of[i]].pc])
                         : jump_block(c, insns, n, leader, block_of_pc,
                                      nblocks, lo, hi);
            } else if (in->kind == RDNA_K_SUBVLOOP && !in->alu) {
                pc_val = sel(c, branch_cond(c, RDNA_BR_EXECZ),
                             K((uint32_t)block_of_pc[insns[target_of[i]].pc]),
                             K(next));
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
            blk_lds[next] |= c->lds_open;
            if (in->kind == RDNA_K_BRANCH || in->kind == RDNA_K_SWAPPC) {
                blk_lds[block_of_pc[insns[target_of[i]].pc]] |= c->lds_open;
            }
            store(c, c->v_pc, pc_val);
            if (block_if_open) {
                end_if(c, merge);
            }
            while (structured && ldepth &&
                   lstack[ldepth - 1u].end_blk == cur_blk) {
                SpvLoop *lp = &lstack[--ldepth];

                finish_loop_header(c, lp->head, lp->cont, lp->merge,
                                   lp->header);
                end_if(c, lp->if_merge);
            }
            /* Invocations that jumped over the block did not make its values. */
            memset(c->reg_was, 0, sizeof(c->reg_was));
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
    find_reloads(out, insns, (uint32_t)n, target_of, store_at, image_at);
    out->covers = stage == PROSPERO_STAGE_VS &&
                  rdna_vertex_covers(insns, (uint32_t)n, opt->ngg ? 5u : 0u);
    out->mrt_all = stage == PROSPERO_STAGE_PS
                   ? out->mrt_written & rdna_pixel_overwrites(insns, (uint32_t)n)
                   : 0;
    if (is_fill(code, nwords, opt) && out->nbuffers == 1u && !out->nimages) {
        /* The value: a load through a pointer that was loaded itself. */
        for (i = 0; i < out->nnodes; i++) {
            const RdnaSpirvNode *v = &out->nodes[i];

            if (v->kind == RDNA_NODE_LOAD && v->lo < out->nnodes &&
                out->nodes[v->lo].kind == RDNA_NODE_LOAD) {
                out->fill_dwords = 512u;
                out->fill_node = (uint16_t)i;
            }
        }
    }
    if (is_copy(insns, (uint32_t)n, opt, out)) {
        out->copy_dwords = 512u;
    }
    /* What a slot of a pool holds, and where it is read, may be anything. */
    for (i = 0; i < out->nimages; i++) {
        uint32_t j;

        for (j = 0; out->nodes[out->images[i].tnode[0]].kind ==
                    RDNA_NODE_PICK && j < out->nbuffers; j++) {
            if (out->buffers[j].image) {
                out->buffers[j].image_reload |= 1ull << i;
            }
        }
    }
    find_image_full_writes(out, insns, (uint32_t)n, opt, target_of, store_at,
                           src0_node, src1_node, c->wave64);
    if (loop_open) {
        finish_loop(c, loop_head, loop_cont, loop_merge, nblocks);
    }

    /* Tested early, a pixel that is dropped later would still write depth. */
    if (out->early_tests && (out->depth_export ||
                             (c->has_done_export && !c->all_alive))) {
        snprintf(err, err_len, "SPIR-V: store in a pixel shader that may drop "
                 "the pixel");
        ok = false;
        goto done;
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
        if (c->v_vert[i]) {
            snprintf(err, err_len, "SPIR-V: input used both flat and per vertex");
            ok = false;
            goto done;
        }
        if (out->flat_mask & (1u << i)) {
            EMIT(&c->dec, OpDecorate, c->v_param[i], DecFlat);
        } else if (c->linear_mask & (1u << i)) {
            EMIT(&c->dec, OpDecorate, c->v_param[i], DecNoPerspective);
        }
    }
    unguard_formats(out);
    /* Any BUFLOAD used to resolve a pointer/descriptor must be read-only. */
    if (bufload_from_written(out)) {
        snprintf(err, err_len, "SPIR-V: descriptor loaded from written buffer");
        ok = false;
        goto done;
    }
    /*
     * Lanes see each other's stores without a barrier, through any descriptor.
     * A program that stores nothing has none to see, and the host may keep
     * what it reads in its caches. That goes for each buffer that a compute
     * program only loads from, too: no dispatch is run where one that is
     * written overlaps another (pvk_stage_check_aliasing()).
     * PROSPERO_VK_COHERENT_ALL=1: all of them, if any is written.
     */
    for (i = 0; i < out->nbuffers && !out->buffers[i].written; i++) {
    }
    for (k = 0; i < out->nbuffers && k < out->nbuffers; k++) {
        static int all = -1;

        if (all < 0) {
            all = g_strcmp0(getenv("PROSPERO_VK_COHERENT_ALL"), "1") == 0;
        }
        if (all || stage != PROSPERO_STAGE_CS || out->buffers[k].written) {
            EMIT(&c->dec, OpDecorate, c->v_buffer[k], DecCoherent);
            if (c->v_buffer_u8[k]) {
                EMIT(&c->dec, OpDecorate, c->v_buffer_u8[k], DecCoherent);
            }
        }
    }
    /* Unwritten buffers must say so: graphics stages have no store feature. */
    for (i = 0; i < out->nbuffers; i++) {
        if (!out->buffers[i].written) {
            EMIT(&c->dec, OpDecorate, c->v_buffer[i], DecNonWritable);
        }
    }

    if (out->can_fail && c->v_status) {
        uint32_t smerge = begin_if(c, nz(c, load(c, c->t_u32, c->v_missed)));
        uint32_t status = new_id(c);

        EMIT(&c->body, OpAccessChain, c->t_ptr_ssbo_u32, status, c->v_status,
             K(0), K(0));
        /* Multiple invocations can report a failed dispatch concurrently. */
        spv_atomic(c, false, status, RDNA_A_OR, K(1), K(0));
        end_if(c, smerge);
    }

    /*
     * A pixel that missed a page or a texture has wrong values: it leaves
     * nothing, so that the draw can be repeated (gpu_vk_draw.c: g_redo).
     */
    if ((c->has_done_export && !c->all_alive) ||
        (stage == PROSPERO_STAGE_PS && c->v_status)) {
        uint32_t kill_lbl = new_id(c), keep = new_id(c);
        uint32_t dead = 0;

        if (c->has_done_export && !c->all_alive) {
            dead = B2(OpIEqual, load(c, c->t_u32, c->v_alive), K(0));
        }
        if (stage == PROSPERO_STAGE_PS && c->v_status) {
            uint32_t missed = nz(c, load(c, c->t_u32, c->v_missed));

            dead = dead ? b_or(c, dead, missed) : missed;
        }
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
            modes[nmodes++] = c->sub32 ? (k ? 1u : threads)
                              : !k && out->split_waves ? 64
                              : MAX(1u, opt->local[k]);
        }
    } else if (stage == PROSPERO_STAGE_PS) {
        modes[nmodes++] = 0;
        modes[nmodes++] = 7;            /* OriginUpperLeft */
        if (out->depth_export) {
            modes[nmodes++] = 0;
            modes[nmodes++] = 12;       /* DepthReplacing */
        }
        if (out->early_tests) {
            modes[nmodes++] = 0;
            modes[nmodes++] = 9;        /* EarlyFragmentTests */
        }
    }
    finish_module(c, main_id, stage == PROSPERO_STAGE_CS ? 5u
                  : stage == PROSPERO_STAGE_VS ? 0u : 4u, modes, nmodes, out);

done:
    *bary = c->want_bary;
    free_sections(c);
    return ok;
}

bool rdna_spirv_compile(const uint32_t *code, uint32_t nwords,
                        const RdnaSpirvOptions *opt,
                        RdnaSpirvModule *out, char *err, size_t err_len)
{
    bool bary = false;

    if (compile_program(code, nwords, opt, out, err, err_len, false, &bary)) {
        return true;
    }
    /* Only then: plain inputs leave the interpolation to the host. */
    return bary && (opt->host_views & RDNA_HOST_BARYCENTRIC) &&
           compile_program(code, nwords, opt, out, err, err_len, false, &bary);
}

bool rdna_spirv_guarded_ps(const uint32_t *code, uint32_t nwords,
                           const RdnaSpirvOptions *opt, RdnaSpirvModule *out)
{
    char err[160];
    bool bary = false;

    return opt->stage == PROSPERO_STAGE_PS &&
           compile_program(code, nwords, opt, out, err, sizeof(err), true,
                           &bary);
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
