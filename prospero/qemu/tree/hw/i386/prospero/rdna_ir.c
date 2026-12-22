/*
 * Shared RDNA/GFX10 decoder, ALU semantics and data formats.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/bswap.h"
#include <math.h>
#include "rdna_ir.h"

#define OPND_VCC   106u
#define OPND_VGPR0 256u

/* ------------------------------------------------------------ small utils */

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

static int32_t sext(uint32_t v, unsigned bits)
{
    unsigned sh = 32u - bits;
    return (int32_t)(v << sh) >> sh;
}

float rdna_f16_to_f32(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;

    if (exp == 0) {
        float f = (float)mant * (1.0f / 16777216.0f);   /* 2^-24 */
        return sign ? -f : f;
    }
    if (exp == 31u) {
        return as_f32(sign | 0x7f800000u | (mant << 13));
    }
    return as_f32(sign | ((exp + 112u) << 23) | (mant << 13));
}

uint16_t rdna_f32_to_f16(float f, bool round_to_zero)
{
    uint32_t x = as_u32(f);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t abs = x & 0x7fffffffu;
    uint32_t exp, mant, rest, half, out;

    if (abs > 0x7f800000u) {
        return (uint16_t)(sign | 0x7e00u);
    }
    if (abs >= 0x47800000u) {                    /* >= 65536 */
        return (uint16_t)(sign | ((round_to_zero && abs != 0x7f800000u)
                                  ? 0x7bffu : 0x7c00u));
    }
    exp = abs >> 23;
    mant = abs & 0x7fffffu;
    if (exp >= 113u) {                           /* normal half */
        out = ((exp - 112u) << 10) | (mant >> 13);
        rest = mant & 0x1fffu;
        half = 0x1000u;
    } else if (exp >= 102u) {                    /* subnormal half */
        unsigned shift = 126u - exp;
        mant |= 0x800000u;
        out = mant >> shift;
        rest = mant & ((1u << shift) - 1u);
        half = 1u << (shift - 1u);
    } else {
        return (uint16_t)sign;
    }
    if (!round_to_zero && (rest > half || (rest == half && (out & 1u)))) {
        out++;
    }
    return (uint16_t)(sign | out);
}

bool rdna_const_operand(uint32_t code, uint32_t lit, uint32_t *val)
{
    static const uint32_t fconst[9] = {
        0x3f000000u, 0xbf000000u,   /* 240: 0.5, -0.5 */
        0x3f800000u, 0xbf800000u,   /* 242: 1.0, -1.0 */
        0x40000000u, 0xc0000000u,   /* 244: 2.0, -2.0 */
        0x40800000u, 0xc0800000u,   /* 246: 4.0, -4.0 */
        0x3e22f983u,                /* 248: 1/(2*pi) */
    };

    if (code >= 128u && code <= 192u) {
        *val = code - 128u;
    } else if (code >= 193u && code <= 208u) {
        *val = (uint32_t)(-(int32_t)(code - 192u));
    } else if (code >= 240u && code <= 248u) {
        *val = fconst[code - 240u];
    } else if (code == 255u) {
        *val = lit;
    } else if (code == 125u) {      /* NULL */
        *val = 0;
    } else {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ ALU decode */

static void set_valu(RdnaInsn *o, uint32_t alu, uint32_t nsrc)
{
    o->kind = RDNA_K_VALU;
    o->alu = alu;
    o->nsrc = nsrc;
}

static void set_salu(RdnaInsn *o, uint32_t alu, uint32_t nsrc, bool scc)
{
    o->kind = RDNA_K_SALU;
    o->alu = alu;
    o->nsrc = nsrc;
    o->writes_scc = scc;
}

static void set_wide(RdnaInsn *o, unsigned srcmask)
{
    o->dst_wide = true;
    o->src_wide = (uint8_t)srcmask;
}

/* Swap the first two operands (and their modifiers) for *REV opcodes. */
static void swap01(RdnaInsn *o)
{
    uint32_t t = o->src[0];
    uint8_t a = o->abs, n = o->neg;
    bool s;
    uint8_t sel;

    o->src[0] = o->src[1];
    o->src[1] = t;
    o->abs = (uint8_t)((a & 4u) | ((a & 1u) << 1) | ((a >> 1) & 1u));
    o->neg = (uint8_t)((n & 4u) | ((n & 1u) << 1) | ((n >> 1) & 1u));
    sel = o->src_sel[0];
    o->src_sel[0] = o->src_sel[1];
    o->src_sel[1] = sel;
    s = o->sext[0];
    o->sext[0] = o->sext[1];
    o->sext[1] = s;
}

static void decode_sop2(RdnaInsn *o, uint32_t op)
{
    static const struct {
        uint8_t alu;
        uint8_t scc;
    } logic[8] = {
        { RDNA_A_AND, 1 }, { RDNA_A_OR, 1 }, { RDNA_A_XOR, 1 },
        { RDNA_A_ANDN2, 1 }, { RDNA_A_ORN2, 1 }, { RDNA_A_NAND, 1 },
        { RDNA_A_NOR, 1 }, { RDNA_A_XNOR, 1 },
    };
    static const uint8_t simple[10] = {
        RDNA_A_ADD, RDNA_A_SUB, RDNA_A_ADD_I, RDNA_A_SUB_I, RDNA_A_ADDC,
        RDNA_A_SUBB, RDNA_A_MIN_I, RDNA_A_MIN_U, RDNA_A_MAX_I, RDNA_A_MAX_U,
    };

    if (op < 10u) {
        set_salu(o, simple[op], 2, true);
        o->reads_cin = (op == 4u || op == 5u);
        return;
    }
    if (op >= 14u && op <= 29u) {
        set_salu(o, logic[(op - 14u) >> 1].alu, 2, true);
        if (op & 1u) {
            set_wide(o, 3);
        }
        return;
    }
    switch (op) {
    case 10: case 11:
        set_salu(o, RDNA_A_CSELECT, 2, false);
        o->reads_cin = true;
        if (op == 11u) {
            set_wide(o, 3);
        }
        break;
    case 30: case 31:
        set_salu(o, RDNA_A_LSHL, 2, true);
        if (op == 31u) {
            set_wide(o, 1);
        }
        break;
    case 32: case 33:
        set_salu(o, RDNA_A_LSHR, 2, true);
        if (op == 33u) {
            set_wide(o, 1);
        }
        break;
    case 34: case 35:
        set_salu(o, RDNA_A_ASHR, 2, true);
        if (op == 35u) {
            set_wide(o, 1);
        }
        break;
    case 36: case 37:
        set_salu(o, RDNA_A_BFM, 2, false);
        if (op == 37u) {
            set_wide(o, 0);
        }
        break;
    case 38: set_salu(o, RDNA_A_MUL_LO, 2, false); break;
    case 39: set_salu(o, RDNA_A_SBFE_U, 2, true); break;
    case 40: set_salu(o, RDNA_A_SBFE_I, 2, true); break;
    case 41: set_salu(o, RDNA_A_SBFE_U, 2, true); set_wide(o, 1); break;
    case 42: set_salu(o, RDNA_A_SBFE_I, 2, true); set_wide(o, 1); break;
    case 44: set_salu(o, RDNA_A_ABSDIFF, 2, true); break;
    case 46: case 47: case 48: case 49:
        /* s_lshlN_add_u32: (s0 << N) + s1 */
        set_salu(o, RDNA_A_LSHL_ADD, 3, true);
        o->src[2] = o->src[1];
        o->src[1] = 128u + (op - 45u);
        break;
    case 50: set_salu(o, RDNA_A_PACK_LL, 2, false); break;
    case 51: set_salu(o, RDNA_A_PACK_LH, 2, false); break;
    case 52: set_salu(o, RDNA_A_PACK_HH, 2, false); break;
    case 53: set_salu(o, RDNA_A_MUL_HI_U, 2, false); break;
    case 54: set_salu(o, RDNA_A_MUL_HI_I, 2, false); break;
    default: break;
    }
}

static void decode_sop1(RdnaInsn *o, uint32_t op)
{
    static const uint8_t saveexec[8] = {
        RDNA_A_AND, RDNA_A_OR, RDNA_A_XOR, RDNA_A_ANDN2,
        RDNA_A_ORN2, RDNA_A_NAND, RDNA_A_NOR, RDNA_A_XNOR,
    };

    if ((op >= 36u && op <= 43u) || (op >= 60u && op <= 67u)) {
        set_salu(o, saveexec[(op >= 60u) ? op - 60u : op - 36u], 1, true);
        o->saveexec = true;
        if (op < 60u) {
            set_wide(o, 1);
        }
        return;
    }
    switch (op) {
    case 3: set_salu(o, RDNA_A_MOV, 1, false); break;
    case 4: set_salu(o, RDNA_A_MOV, 1, false); set_wide(o, 1); break;
    case 5: case 6:
        set_salu(o, RDNA_A_CMOV, 1, false);
        o->reads_cin = true;
        o->src2_is_dst = true;
        if (op == 6u) {
            set_wide(o, 1);
        }
        break;
    case 7: set_salu(o, RDNA_A_NOT, 1, true); break;
    case 8: set_salu(o, RDNA_A_NOT, 1, true); set_wide(o, 1); break;
    case 9: set_salu(o, RDNA_A_WQM, 1, true); break;
    case 10: set_salu(o, RDNA_A_WQM, 1, true); set_wide(o, 1); break;
    case 11: set_salu(o, RDNA_A_BREV, 1, false); break;
    case 12: set_salu(o, RDNA_A_BREV, 1, false); set_wide(o, 1); break;
    case 13: set_salu(o, RDNA_A_BCNT0, 1, true); break;
    case 14: set_salu(o, RDNA_A_BCNT0, 1, true); o->src_wide = 1; break;
    case 15: set_salu(o, RDNA_A_BCNT1, 1, true); break;
    case 16: set_salu(o, RDNA_A_BCNT1, 1, true); o->src_wide = 1; break;
    case 17: set_salu(o, RDNA_A_FF0, 1, false); break;
    case 18: set_salu(o, RDNA_A_FF0, 1, false); o->src_wide = 1; break;
    case 19: set_salu(o, RDNA_A_FF1, 1, false); break;
    case 20: set_salu(o, RDNA_A_FF1, 1, false); o->src_wide = 1; break;
    case 21: set_salu(o, RDNA_A_FFBH_U, 1, false); break;
    case 22: set_salu(o, RDNA_A_FFBH_U, 1, false); o->src_wide = 1; break;
    case 23: set_salu(o, RDNA_A_FFBH_I, 1, false); break;
    case 24: set_salu(o, RDNA_A_FFBH_I, 1, false); o->src_wide = 1; break;
    case 25: set_salu(o, RDNA_A_SEXT8, 1, false); break;
    case 26: set_salu(o, RDNA_A_SEXT16, 1, false); break;
    case 27: set_salu(o, RDNA_A_BITSET0, 1, false); o->src2_is_dst = true; break;
    case 28:
        set_salu(o, RDNA_A_BITSET0, 1, false);
        o->src2_is_dst = true;
        set_wide(o, 0);
        break;
    case 29: set_salu(o, RDNA_A_BITSET1, 1, false); o->src2_is_dst = true; break;
    case 30:
        set_salu(o, RDNA_A_BITSET1, 1, false);
        o->src2_is_dst = true;
        set_wide(o, 0);
        break;
    case 44: set_salu(o, RDNA_A_QUADMASK, 1, true); break;
    case 45: set_salu(o, RDNA_A_QUADMASK, 1, true); set_wide(o, 1); break;
    case 59:                     /* s_bitreplicate_b64_b32: 32 -> 64 */
        set_salu(o, RDNA_A_BITREPLICATE, 1, false);
        set_wide(o, 0);
        break;
    case 31:
        o->kind = RDNA_K_GETPC;
        o->dst_wide = true;
        break;
    case 33: /* RDNA 2 ISA, SOP1 S_SWAPPC_B64 */
        o->kind = RDNA_K_SWAPPC;
        o->src_wide = 1;
        o->dst_wide = true;
        break;
    case 52: set_salu(o, RDNA_A_ABS_I, 1, true); break;
    case 55:
        set_salu(o, RDNA_A_ANDN1, 1, true);
        o->saveexec = true;
        set_wide(o, 1);
        break;
    case 56:
        set_salu(o, RDNA_A_ORN1, 1, true);
        o->saveexec = true;
        set_wide(o, 1);
        break;
    case 68: set_salu(o, RDNA_A_ANDN1, 1, true); o->saveexec = true; break;
    case 69: set_salu(o, RDNA_A_ORN1, 1, true); o->saveexec = true; break;
    default: break;
    }
}

/* SOPK: the immediate is normalised into the literal operand. */
static void decode_sopk(RdnaInsn *o, uint32_t op)
{
    static const uint8_t cmp[6] = {
        RDNA_C_EQ, RDNA_C_LG, RDNA_C_GT, RDNA_C_GE, RDNA_C_LT, RDNA_C_LE,
    };

    o->lit = (uint32_t)o->simm;
    o->src[0] = o->dst;
    o->src[1] = 255u;
    if (op >= 3u && op <= 14u) {
        o->kind = RDNA_K_SCMP;
        o->alu = cmp[(op - 3u) % 6u];
        o->cmp_type = (op >= 9u) ? RDNA_T_U32 : RDNA_T_I32;
        o->nsrc = 2;
        if (op >= 9u) {
            o->lit = (uint32_t)o->simm & 0xffffu;
        }
        return;
    }
    switch (op) {
    case 0:
        set_salu(o, RDNA_A_MOV, 1, false);
        o->src[0] = 255u;
        break;
    case 1:                                     /* s_version */
    case 19: case 21:                           /* s_setreg*: no state modelled */
    case 23: case 24: case 25: case 26:         /* s_waitcnt_*cnt */
        o->kind = RDNA_K_NOP;
        break;
    case 2:
        set_salu(o, RDNA_A_CMOV, 1, false);
        o->src[0] = 255u;
        o->reads_cin = true;
        o->src2_is_dst = true;
        break;
    case 15: set_salu(o, RDNA_A_ADD_I, 2, true); break;
    case 16: set_salu(o, RDNA_A_MUL_LO, 2, false); break;
    case 18:                                    /* s_getreg_b32: reads 0 */
        set_salu(o, RDNA_A_MOV, 1, false);
        o->src[0] = 128u;
        break;
    default: break;
    }
}

static void decode_sopc(RdnaInsn *o, uint32_t op)
{
    static const uint8_t cmp[6] = {
        RDNA_C_EQ, RDNA_C_LG, RDNA_C_GT, RDNA_C_GE, RDNA_C_LT, RDNA_C_LE,
    };

    o->nsrc = 2;
    if (op < 12u) {
        o->kind = RDNA_K_SCMP;
        o->alu = cmp[op % 6u];
        o->cmp_type = (op >= 6u) ? RDNA_T_U32 : RDNA_T_I32;
    } else if (op <= 15u) {
        o->kind = RDNA_K_SCMP;
        o->alu = (op & 1u) ? RDNA_C_BITCMP1 : RDNA_C_BITCMP0;
        o->cmp_type = RDNA_T_U32;
        if (op >= 14u) {
            o->cmp_type = RDNA_T_U64;
            o->src_wide = 1;
        }
    } else if (op == 18u || op == 19u) {
        o->kind = RDNA_K_SCMP;
        o->alu = (op == 18u) ? RDNA_C_EQ : RDNA_C_LG;
        o->cmp_type = RDNA_T_U64;
        o->src_wide = 3;
    }
}

/* Predicate/type decode shared by VOPC (e32/SDWA) and VOP3 opcodes < 0x100. */
static void decode_vopc(RdnaInsn *o, uint32_t op)
{
    static const uint8_t icmp[8] = {
        RDNA_C_F, RDNA_C_LT, RDNA_C_EQ, RDNA_C_LE,
        RDNA_C_GT, RDNA_C_LG, RDNA_C_GE, RDNA_C_TRU,
    };

    o->nsrc = 2;
    if (op < 0x20u) {
        o->kind = RDNA_K_VCMP;
        o->alu = op & 0xfu;
        o->cmp_type = RDNA_T_F32;
        o->cmpx = (op & 0x10u) != 0;
    } else if ((op >= 0x80u && op <= 0x87u) || (op >= 0x90u && op <= 0x97u)) {
        o->kind = RDNA_K_VCMP;
        o->alu = icmp[op & 7u];
        o->cmp_type = RDNA_T_I32;
        o->cmpx = (op & 0x10u) != 0;
    } else if (op == 0x88u || op == 0x98u) {
        o->kind = RDNA_K_VCMP;
        o->alu = RDNA_C_CLASS;
        o->cmp_type = RDNA_T_F32;
        o->cmpx = (op & 0x10u) != 0;
    } else if ((op >= 0xc0u && op <= 0xc7u) || (op >= 0xd0u && op <= 0xd7u)) {
        o->kind = RDNA_K_VCMP;
        o->alu = icmp[op & 7u];
        o->cmp_type = RDNA_T_U32;
        o->cmpx = (op & 0x10u) != 0;
    }
}

static void decode_vop1(RdnaInsn *o, uint32_t op)
{
    uint32_t alu = RDNA_A_NONE;

    switch (op) {
    case 0x00: o->kind = RDNA_K_NOP; return;
    case 0x01: alu = RDNA_A_MOV; break;
    case 0x02:
        o->kind = RDNA_K_LANE;
        o->alu = RDNA_LANE_READFIRST;
        o->nsrc = 1;
        return;
    case 0x05: alu = RDNA_A_F32_I32; break;
    case 0x06: alu = RDNA_A_F32_U32; break;
    case 0x07: alu = RDNA_A_U32_F32; break;
    case 0x08: alu = RDNA_A_I32_F32; break;
    case 0x0a: alu = RDNA_A_F16_F32; break;
    case 0x0b: alu = RDNA_A_F32_F16; break;
    case 0x0c: alu = RDNA_A_RPI_I32; break;
    case 0x0d: alu = RDNA_A_FLR_I32; break;
    case 0x11: alu = RDNA_A_F32_UB0; break;
    case 0x12: alu = RDNA_A_F32_UB1; break;
    case 0x13: alu = RDNA_A_F32_UB2; break;
    case 0x14: alu = RDNA_A_F32_UB3; break;
    case 0x20: alu = RDNA_A_FRACT; break;
    case 0x21: alu = RDNA_A_TRUNC; break;
    case 0x22: alu = RDNA_A_CEIL; break;
    case 0x23: alu = RDNA_A_RNDNE; break;
    case 0x24: alu = RDNA_A_FLOOR; break;
    case 0x25: alu = RDNA_A_EXP2; break;
    case 0x27: alu = RDNA_A_LOG2; break;
    case 0x2a: case 0x2b: alu = RDNA_A_RCP; break;
    case 0x2e: alu = RDNA_A_RSQ; break;
    case 0x33: alu = RDNA_A_SQRT; break;
    case 0x35: alu = RDNA_A_SIN; break;
    case 0x36: alu = RDNA_A_COS; break;
    case 0x37: alu = RDNA_A_NOT; break;
    case 0x38: alu = RDNA_A_BREV; break;
    case 0x39: alu = RDNA_A_FFBH_U; break;
    case 0x3a: alu = RDNA_A_FF1; break;
    case 0x3b: alu = RDNA_A_FFBH_I; break;
    case 0x3f: alu = RDNA_A_FREXP_EXP; break;
    case 0x40: alu = RDNA_A_FREXP_MANT; break;
    case 0x42: case 0x43: case 0x44: case 0x48:     /* v_movrel*_b32 */
        if (o->sdwa || o->dpp || (op != 0x42 && o->src[0] < OPND_VGPR0)) {
            return;
        }
        o->kind = RDNA_K_LANE;
        o->alu = op == 0x42 ? RDNA_LANE_MOVRELD : op == 0x43 ? RDNA_LANE_MOVRELS :
                 op == 0x44 ? RDNA_LANE_MOVRELSD : RDNA_LANE_MOVRELSD_2;
        o->nsrc = 1;
        return;
    default: return;
    }
    set_valu(o, alu, 1);
}

/*
 * VOP2 opcode decode shared by e32/SDWA and the VOP3 forms (0x100 + op).
 * e32 callers pre-load src[2] = VCC and sdst = VCC for the carry/mask uses.
 */
static void decode_vop2(RdnaInsn *o, uint32_t op, bool vop3)
{
    switch (op) {
    case 0x01: set_valu(o, RDNA_A_CNDMASK, 2); o->reads_cin = true; break;
    case 0x03: set_valu(o, RDNA_A_FADD, 2); break;
    case 0x04: set_valu(o, RDNA_A_FSUB, 2); break;
    case 0x05: set_valu(o, RDNA_A_FSUB, 2); swap01(o); break;
    case 0x06:
        set_valu(o, RDNA_A_FMA_LEGACY, 2);
        o->src2_is_dst = true;
        break;
    case 0x07: set_valu(o, RDNA_A_FMUL_LEGACY, 2); break;
    case 0x08: set_valu(o, RDNA_A_FMUL, 2); break;
    case 0x09: set_valu(o, RDNA_A_MUL_I24, 2); break;
    case 0x0a: set_valu(o, RDNA_A_MULHI_I24, 2); break;
    case 0x0b: set_valu(o, RDNA_A_MUL_U24, 2); break;
    case 0x0c: set_valu(o, RDNA_A_MULHI_U24, 2); break;
    case 0x0f: set_valu(o, RDNA_A_FMIN, 2); break;
    case 0x10: set_valu(o, RDNA_A_FMAX, 2); break;
    case 0x11: set_valu(o, RDNA_A_MIN_I, 2); break;
    case 0x12: set_valu(o, RDNA_A_MAX_I, 2); break;
    case 0x13: set_valu(o, RDNA_A_MIN_U, 2); break;
    case 0x14: set_valu(o, RDNA_A_MAX_U, 2); break;
    case 0x16: set_valu(o, RDNA_A_LSHR, 2); swap01(o); break;
    case 0x18: set_valu(o, RDNA_A_ASHR, 2); swap01(o); break;
    case 0x1a: set_valu(o, RDNA_A_LSHL, 2); swap01(o); break;
    case 0x1b: set_valu(o, RDNA_A_AND, 2); break;
    case 0x1c: set_valu(o, RDNA_A_OR, 2); break;
    case 0x1d: set_valu(o, RDNA_A_XOR, 2); break;
    case 0x1e: set_valu(o, RDNA_A_XNOR, 2); break;
    case 0x1f: case 0x2b:
        set_valu(o, RDNA_A_FMA, 2);
        o->src2_is_dst = true;
        break;
    case 0x20: case 0x2c:                       /* src0 * K + vsrc1 */
        if (!vop3) {
            set_valu(o, RDNA_A_FMA, 3);
            o->src[2] = o->src[1];
            o->src[1] = 255u;
        }
        break;
    case 0x21: case 0x2d:                       /* src0 * vsrc1 + K */
        if (!vop3) {
            set_valu(o, RDNA_A_FMA, 3);
            o->src[2] = 255u;
        }
        break;
    case 0x25: set_valu(o, RDNA_A_ADD, 2); break;
    case 0x26: set_valu(o, RDNA_A_SUB, 2); break;
    case 0x27: set_valu(o, RDNA_A_SUB, 2); swap01(o); break;
    case 0x28: case 0x29: case 0x2a:
        set_valu(o, op == 0x28u ? RDNA_A_ADDC : RDNA_A_SUBB, 2);
        o->reads_cin = true;
        o->writes_carry = true;
        if (op == 0x2au) {
            swap01(o);
        }
        break;
    case 0x2f: set_valu(o, RDNA_A_PKRTZ_F16, 2); break;
    default: break;
    }
}

static void decode_vop3_only(RdnaInsn *o, uint32_t op)
{
    static const struct {
        uint16_t op;
        uint8_t alu, nsrc;
    } tab[] = {
        { 0x140, RDNA_A_FMA_LEGACY, 3 }, { 0x141, RDNA_A_FMA, 3 },
        { 0x142, RDNA_A_MAD_I24, 3 }, { 0x143, RDNA_A_MAD_U24, 3 },
        { 0x144, RDNA_A_CUBEID, 3 }, { 0x145, RDNA_A_CUBESC, 3 },
        { 0x146, RDNA_A_CUBETC, 3 }, { 0x147, RDNA_A_CUBEMA, 3 },
        { 0x148, RDNA_A_BFE_U, 3 }, { 0x149, RDNA_A_BFE_I, 3 },
        { 0x14a, RDNA_A_BFI, 3 }, { 0x14b, RDNA_A_FMA, 3 },
        { 0x14e, RDNA_A_ALIGNBIT, 3 }, { 0x14f, RDNA_A_ALIGNBYTE, 3 },
        { 0x151, RDNA_A_FMIN3, 3 }, { 0x152, RDNA_A_MIN3_I, 3 },
        { 0x153, RDNA_A_MIN3_U, 3 }, { 0x154, RDNA_A_FMAX3, 3 },
        { 0x155, RDNA_A_MAX3_I, 3 }, { 0x156, RDNA_A_MAX3_U, 3 },
        { 0x157, RDNA_A_FMED3, 3 }, { 0x158, RDNA_A_MED3_I, 3 },
        { 0x159, RDNA_A_MED3_U, 3 }, { 0x15d, RDNA_A_SAD_U32, 3 },
        { 0x15e, RDNA_A_PACK_U8_F32, 3 }, { 0x15f, RDNA_A_DIV_FIXUP, 3 },
        { 0x169, RDNA_A_MUL_LO, 2 }, { 0x16a, RDNA_A_MUL_HI_U, 2 },
        { 0x16b, RDNA_A_MUL_LO, 2 }, { 0x16c, RDNA_A_MUL_HI_I, 2 },
        { 0x16f, RDNA_A_DIV_FMAS, 3 }, { 0x178, RDNA_A_XOR3, 3 },
        { 0x311, RDNA_A_PACK_B32_F16, 2 }, { 0x344, RDNA_A_PERM, 3 },
        { 0x345, RDNA_A_XAD, 3 }, { 0x346, RDNA_A_LSHL_ADD, 3 },
        { 0x347, RDNA_A_ADD_LSHL, 3 }, { 0x362, RDNA_A_LDEXP, 2 },
        { 0x363, RDNA_A_BFM, 2 }, { 0x364, RDNA_A_BCNT_ADD, 2 },
        { 0x36d, RDNA_A_ADD3, 3 }, { 0x36f, RDNA_A_LSHL_OR, 3 },
        { 0x371, RDNA_A_AND_OR, 3 }, { 0x372, RDNA_A_OR3, 3 },
        { 0x376, RDNA_A_SUB_I, 2 }, { 0x37f, RDNA_A_ADD_I, 2 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(tab); i++) {
        if (tab[i].op == op) {
            /* div_fmas also reads VCC, but never rescales here. */
            set_valu(o, tab[i].alu, tab[i].nsrc);
            return;
        }
    }
    switch (op) {
    case 0x16d:                                  /* div_scale_f32 (VOP3B) */
        set_valu(o, RDNA_A_DIV_SCALE, 3);
        o->writes_carry = true;
        break;
    case 0x176: case 0x177:                      /* mad_[ui]64 (VOP3B) */
        set_valu(o, op == 0x176u ? RDNA_A_MAD_U64 : RDNA_A_MAD_I64, 3);
        o->writes_carry = true;
        o->dst_wide = true;
        o->src_wide = 4;
        break;
    case 0x2ff: case 0x300: case 0x301:          /* *rev_b64 */
        set_valu(o, op == 0x2ffu ? RDNA_A_LSHL
                    : op == 0x300u ? RDNA_A_LSHR : RDNA_A_ASHR, 2);
        swap01(o);
        set_wide(o, 1);
        break;
    case 0x30f: case 0x310: case 0x319:          /* *_co_u32 (VOP3B) */
        set_valu(o, op == 0x30fu ? RDNA_A_ADD : RDNA_A_SUB, 2);
        o->writes_carry = true;
        if (op == 0x319u) {
            swap01(o);
        }
        break;
    case 0x360:
        o->kind = RDNA_K_LANE;
        o->alu = RDNA_LANE_READ;
        o->nsrc = 2;
        break;
    case 0x361:
        o->kind = RDNA_K_LANE;
        o->alu = RDNA_LANE_WRITE;
        o->nsrc = 2;
        break;
    case 0x365: case 0x366:
        o->kind = RDNA_K_LANE;
        o->alu = (op == 0x365u) ? RDNA_LANE_MBCNT_LO : RDNA_LANE_MBCNT_HI;
        o->nsrc = 2;
        break;
    default:
        break;
    }
}

/* ----------------------------------------------------------- memory decode */

static uint32_t atomic_alu(uint32_t sel)
{
    switch (sel) {
    case 0x0: return RDNA_A_SWAP;
    case 0x1: return RDNA_A_CMPSWAP;
    case 0x2: return RDNA_A_ADD;
    case 0x3: return RDNA_A_SUB;
    case 0x5: return RDNA_A_MIN_I;
    case 0x6: return RDNA_A_MIN_U;
    case 0x7: return RDNA_A_MAX_I;
    case 0x8: return RDNA_A_MAX_U;
    case 0x9: return RDNA_A_AND;
    case 0xa: return RDNA_A_OR;
    case 0xb: return RDNA_A_XOR;
    case 0xc: return RDNA_A_INC;
    case 0xd: return RDNA_A_DEC;
    default: return RDNA_A_NONE;
    }
}

/* Opcodes 8..63/80..93 are shared by MUBUF and FLAT/GLOBAL. */
static bool decode_mem_op(RdnaInsn *o, uint32_t op)
{
    static const uint8_t ndw[4] = { 1, 2, 4, 3 };

    o->elem_bytes = 4;
    if (op >= 8u && op <= 11u) {
        o->mem_op = RDNA_M_LOAD;
        o->count = 1;
        o->elem_bytes = (op < 10u) ? 1 : 2;
        o->sign_ext = (op & 1u) != 0;
    } else if (op >= 12u && op <= 15u) {
        o->mem_op = RDNA_M_LOAD;
        o->count = ndw[op - 12u];
    } else if (op == 24u || op == 26u) {
        o->mem_op = RDNA_M_STORE;
        o->count = 1;
        o->elem_bytes = (op == 24u) ? 1 : 2;
    } else if (op >= 28u && op <= 31u) {
        o->mem_op = RDNA_M_STORE;
        o->count = ndw[op - 28u];
    } else if ((op >= 48u && op <= 61u) || (op >= 80u && op <= 93u)) {
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = atomic_alu((op >= 80u) ? op - 80u : op - 48u);
        o->count = (op >= 80u) ? 2 : 1;
        if (o->alu == RDNA_A_NONE) {
            return false;
        }
    } else {
        return false;
    }
    return true;
}

static void decode_ds(RdnaInsn *o, uint32_t op)
{
    static const uint8_t rmw[12] = {
        RDNA_A_ADD, RDNA_A_SUB, RDNA_A_RSUB, RDNA_A_INC, RDNA_A_DEC,
        RDNA_A_MIN_I, RDNA_A_MAX_I, RDNA_A_MIN_U, RDNA_A_MAX_U,
        RDNA_A_AND, RDNA_A_OR, RDNA_A_XOR,
    };
    bool rtn = op >= 32u && op < 64u;
    uint32_t base = rtn ? op - 32u : op;

    o->kind = RDNA_K_DS;
    o->elem_bytes = 4;
    o->count = 1;
    if (base < 12u) {
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = rmw[base];
        o->glc = rtn;
    } else if (base == 16u) {
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = RDNA_A_CMPSWAP;
        o->glc = rtn;
    } else if (op == 45u) {                      /* wrxchg_rtn */
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = RDNA_A_SWAP;
        o->glc = true;
    } else if (op == 13u) {
        o->mem_op = RDNA_M_STORE;
    } else if (op == 14u || op == 15u) {
        o->mem_op = RDNA_M_STORE;
        o->ds_two = true;
        o->ds_st64 = op == 15u;
    } else if (op == 30u || op == 31u) {
        o->mem_op = RDNA_M_STORE;
        o->elem_bytes = (op == 30u) ? 1 : 2;
    } else if (op == 54u) {
        o->mem_op = RDNA_M_LOAD;
    } else if (op == 55u || op == 56u) {
        o->mem_op = RDNA_M_LOAD;
        o->ds_two = true;
        o->ds_st64 = op == 56u;
    } else if (op >= 57u && op <= 60u) {
        o->mem_op = RDNA_M_LOAD;
        o->elem_bytes = (op <= 58u) ? 1 : 2;
        o->sign_ext = (op == 57u || op == 59u);
    } else if (op == 77u) {
        o->mem_op = RDNA_M_STORE;
        o->count = 2;
    } else if (op == 118u) {
        o->mem_op = RDNA_M_LOAD;
        o->count = 2;
    } else {
        o->kind = RDNA_K_INVALID;
    }
}

static void decode_mimg(RdnaInsn *o, uint32_t op)
{
    static const uint8_t ncoord[8] = { 1, 2, 3, 3, 2, 3, 3, 4 };
    uint32_t n;

    o->kind = RDNA_K_IMAGE;
    n = ncoord[o->dim];
    if (op == 0u || op == 1u) {
        o->mem_op = RDNA_M_LOAD;
        n += (op == 1u);
    } else if (op == 8u || op == 9u) {
        o->mem_op = RDNA_M_STORE;
        n += (op == 9u);
    } else if (op == 14u) {
        o->mem_op = RDNA_M_RESINFO;
        n = 1;
    } else if (op >= 32u && op <= 95u) {
        uint32_t v = (op - 32u) & 31u;
        uint32_t mode = v & 7u;
        o->mem_op = RDNA_M_LOAD;
        o->img_gather = op >= 64u;
        o->img_sample = !o->img_gather;
        o->img_compare = (v & 8u) != 0;
        o->img_offset = (v & 16u) != 0;
        o->img_deriv = (mode == 2u || mode == 3u) && !o->img_gather;
        o->lod_mode = (mode == 4u) ? RDNA_LOD_EXPLICIT
                      : (mode == 5u || mode == 6u) ? RDNA_LOD_BIAS
                      : (mode == 7u) ? RDNA_LOD_ZERO : RDNA_LOD_NONE;
        n += o->img_compare + o->img_offset +
             (o->lod_mode == RDNA_LOD_BIAS) +
             (o->lod_mode == RDNA_LOD_EXPLICIT) +
             (o->img_deriv ? 2u * MIN(ncoord[o->dim], 2u) : 0u);
    } else if (op == 96u) {
        o->mem_op = RDNA_M_LOD;
        o->img_sample = true;
    } else {
        o->kind = RDNA_K_INVALID;
    }
    o->naddr = MIN(n, 13u);
}

/* -------------------------------------------------------------- decoder */

/* SDWA / DPP extension dword following a VOP1/VOP2/VOPC instruction. */
static bool decode_ext(RdnaInsn *o, const uint32_t *code, uint32_t nwords)
{
    uint32_t src0 = o->src[0];
    uint32_t x;

    if (src0 != 249u && src0 != 250u && src0 != 233u && src0 != 234u) {
        return true;
    }
    if (o->pc + 1u >= nwords) {
        return false;
    }
    x = code[o->pc + 1u];
    o->len = 2;
    if (src0 != 249u) {
        o->dpp = true;
        o->src[0] = OPND_VGPR0 + (x & 0xffu);
        return true;
    }
    o->sdwa = true;
    o->src[0] = (x & 0xffu) + ((x & (1u << 23)) ? 0u : OPND_VGPR0);
    o->src_sel[0] = (x >> 16) & 7u;
    o->sext[0] = (x >> 19) & 1u;
    o->neg = (uint8_t)(((x >> 20) & 1u) | (((x >> 28) & 1u) << 1));
    o->abs = (uint8_t)(((x >> 21) & 1u) | (((x >> 29) & 1u) << 1));
    o->src_sel[1] = (x >> 24) & 7u;
    o->sext[1] = (x >> 27) & 1u;
    if (x & (1u << 31)) {                       /* S1: vsrc1 is scalar */
        o->src[1] -= OPND_VGPR0;
    }
    if (o->enc == RDNA_ENC_VOPC) {
        if (x & (1u << 15)) {
            o->sdst = (x >> 8) & 0x7fu;
        }
    } else {
        o->dst_sel = (x >> 8) & 7u;
        o->dst_unused = (x >> 11) & 3u;
        o->clamp = (x >> 13) & 1u;
        o->omod = (x >> 14) & 3u;
    }
    return true;
}

bool rdna_decode_insn(const uint32_t *code, uint32_t nwords, uint32_t pc,
                      RdnaInsn *out, char *err, size_t err_len)
{
    uint32_t w0, w1, i;
    bool lit_used = false;

    if (pc >= nwords) {
        snprintf(err, err_len, "RDNA PC 0x%x out of bounds (%u)",
                 pc * 4u, nwords * 4u);
        return false;
    }
    memset(out, 0, sizeof(*out));
    w0 = code[pc];
    w1 = (pc + 1u < nwords) ? code[pc + 1u] : 0;
    out->pc = pc;
    out->w[0] = w0;
    out->len = 1u;
    out->sdst = OPND_VCC;
    out->dst_sel = out->src_sel[0] = out->src_sel[1] = 6;   /* DWORD */

    if ((w0 & 0xff800000u) == 0xbf800000u) {                /* SOPP */
        out->enc = RDNA_ENC_SOPP;
        out->op = (w0 >> 16) & 0x7fu;
        out->simm = (int16_t)(w0 & 0xffffu);
        switch (out->op) {
        case 1: case 27: case 30:
            out->kind = RDNA_K_ENDPGM;
            break;
        case 31:                                /* s_code_end padding */
            out->kind = RDNA_K_ENDPGM;
            break;
        case 2:
            out->kind = RDNA_K_BRANCH;
            out->alu = RDNA_BR_ALWAYS;
            break;
        case 4: case 5: case 6: case 7: case 8: case 9:
            out->kind = RDNA_K_BRANCH;
            out->alu = RDNA_BR_SCC0 + (out->op - 4u);
            break;
        case 10:
            out->kind = RDNA_K_BARRIER;
            break;
        case 0: case 3: case 12: case 14: case 15: case 16: case 19:
        case 20: case 21: case 22: case 32: case 33: case 34: case 35:
        case 36: case 37:
            out->kind = RDNA_K_NOP;
            break;
        default:
            break;
        }
    } else if ((w0 & 0xff800000u) == 0xbf000000u) {         /* SOPC */
        out->enc = RDNA_ENC_SOPC;
        out->op = (w0 >> 16) & 0x7fu;
        out->src[0] = w0 & 0xffu;
        out->src[1] = (w0 >> 8) & 0xffu;
        lit_used = out->src[0] == 255u || out->src[1] == 255u;
        decode_sopc(out, out->op);
    } else if ((w0 & 0xff800000u) == 0xbe800000u) {         /* SOP1 */
        out->enc = RDNA_ENC_SOP1;
        out->op = (w0 >> 8) & 0xffu;
        out->dst = (w0 >> 16) & 0x7fu;
        out->src[0] = w0 & 0xffu;
        lit_used = out->src[0] == 255u;
        decode_sop1(out, out->op);
    } else if ((w0 & 0xf0000000u) == 0xb0000000u) {         /* SOPK */
        out->enc = RDNA_ENC_SOPK;
        out->op = (w0 >> 23) & 0x1fu;
        out->dst = (w0 >> 16) & 0x7fu;
        out->simm = (int16_t)(w0 & 0xffffu);
        decode_sopk(out, out->op);
        if (out->op == 21u) {                   /* s_setreg_imm32_b32 */
            out->len = 2;
        }
    } else if ((w0 & 0xc0000000u) == 0x80000000u) {         /* SOP2 */
        out->enc = RDNA_ENC_SOP2;
        out->op = (w0 >> 23) & 0x7fu;
        out->dst = (w0 >> 16) & 0x7fu;
        out->src[0] = w0 & 0xffu;
        out->src[1] = (w0 >> 8) & 0xffu;
        lit_used = out->src[0] == 255u || out->src[1] == 255u;
        decode_sop2(out, out->op);
    } else if ((w0 >> 26) == 0x3du) {                       /* SMEM */
        out->enc = RDNA_ENC_SMEM;
        out->op = (w0 >> 18) & 0xffu;
        out->sbase = (w0 & 0x3fu) << 1;
        out->dst = (w0 >> 6) & 0x7fu;
        out->glc = (w0 >> 16) & 1u;
        out->offset = sext(w1 & 0x1fffffu, 21);
        out->soffset = (w1 >> 25) & 0x7fu;
        out->len = 2u;
        if (out->op <= 4u || (out->op >= 8u && out->op <= 12u)) {
            out->kind = RDNA_K_SMEM;
            out->mem_op = RDNA_M_LOAD;
            out->buffer_rsrc = out->op >= 8u;
            out->count = (uint8_t)(1u << (out->op & 7u));
        } else if (out->op == 36u || out->op == 37u) {
            out->kind = RDNA_K_SMEM;
            out->mem_op = RDNA_M_TIME;
            out->count = 2;
        } else if (out->op == 31u || out->op == 32u) {      /* dcache inv/wb */
            out->kind = RDNA_K_NOP;
        }
    } else if ((w0 >> 26) == 0x3eu) {                       /* EXP */
        out->enc = RDNA_ENC_EXP;
        out->kind = RDNA_K_EXP;
        out->en = w0 & 0xfu;
        out->target = (w0 >> 4) & 0x3fu;
        out->compr = (w0 >> 10) & 1u;
        out->done = (w0 >> 11) & 1u;
        out->vm = (w0 >> 12) & 1u;
        for (i = 0; i < 4u; i++) {
            out->vsrc[i] = (w1 >> (i * 8u)) & 0xffu;
        }
        out->len = 2u;
    } else if ((w0 >> 26) == 0x3cu) {                       /* MIMG */
        uint32_t nsa = (w0 >> 1) & 3u;
        out->enc = RDNA_ENC_MIMG;
        out->op = ((w0 >> 18) & 0x7fu) | ((w0 & 1u) << 7);
        out->dim = (w0 >> 3) & 7u;
        out->dmask = (w0 >> 8) & 0xfu;
        out->glc = (w0 >> 13) & 1u;
        out->vaddr = w1 & 0xffu;
        out->vdata = (w1 >> 8) & 0xffu;
        out->srsrc = ((w1 >> 16) & 0x1fu) << 2;
        out->ssamp = ((w1 >> 21) & 0x1fu) << 2;
        out->len = 2u + nsa;
        decode_mimg(out, out->op);
        out->addr_reg[0] = (uint8_t)out->vaddr;
        for (i = 1; i < 13u; i++) {
            if (nsa) {
                uint32_t d = (i - 1u) / 4u;
                uint32_t word = (d < nsa && pc + 2u + d < nwords)
                                ? code[pc + 2u + d] : 0;
                out->addr_reg[i] = (word >> (((i - 1u) % 4u) * 8u)) & 0xffu;
            } else {
                out->addr_reg[i] = (uint8_t)(out->vaddr + i);
            }
        }
    } else if ((w0 >> 26) == 0x38u || (w0 >> 26) == 0x3au) { /* MUBUF, MTBUF */
        bool typed = (w0 >> 26) == 0x3au;
        out->enc = typed ? RDNA_ENC_MTBUF : RDNA_ENC_MUBUF;
        out->offset = (int32_t)(w0 & 0xfffu);
        out->offen = (w0 >> 12) & 1u;
        out->idxen = (w0 >> 13) & 1u;
        out->glc = (w0 >> 14) & 1u;
        out->vaddr = w1 & 0xffu;
        out->vdata = (w1 >> 8) & 0xffu;
        out->srsrc = ((w1 >> 16) & 0x1fu) << 2;
        out->soffset = (w1 >> 24) & 0xffu;
        out->len = 2u;
        out->kind = RDNA_K_BUFFER;
        out->elem_bytes = 4;
        if (typed) {
            out->op = ((w0 >> 16) & 7u) | (((w1 >> 21) & 1u) << 3);
            out->format = (w0 >> 19) & 0x7fu;
        } else {
            out->op = (w0 >> 18) & 0x7fu;
        }
        if (out->op < 8u) {                     /* (t)buffer_*_format_* */
            out->formatted = true;
            out->mem_op = (out->op >= 4u) ? RDNA_M_STORE : RDNA_M_LOAD;
            out->count = (uint8_t)((out->op & 3u) + 1u);
        } else if (typed || !decode_mem_op(out, out->op)) {
            out->kind = RDNA_K_INVALID;
        }
        /* Store-from-LDS and TFE forms are not implemented. */
        if (!typed && ((w0 >> 16) & 1u)) {
            out->kind = RDNA_K_INVALID;
        }
    } else if ((w0 >> 26) == 0x37u) {                       /* FLAT */
        out->enc = RDNA_ENC_FLAT;
        out->op = (w0 >> 18) & 0x7fu;
        out->offset = sext(w0 & 0xfffu, 12);
        out->seg = (w0 >> 14) & 3u;
        out->glc = (w0 >> 16) & 1u;
        out->vaddr = w1 & 0xffu;
        out->vdata = (w1 >> 8) & 0xffu;
        out->saddr = (w1 >> 16) & 0x7fu;
        out->vdst = (w1 >> 24) & 0xffu;
        out->len = 2u;
        if (out->seg != 3u && decode_mem_op(out, out->op)) {
            out->kind = RDNA_K_FLAT;
        }
    } else if ((w0 >> 26) == 0x36u) {                       /* DS */
        out->enc = RDNA_ENC_DS;
        out->op = (w0 >> 18) & 0xffu;
        out->gds = (w0 >> 17) & 1u;
        out->offset = (int32_t)(w0 & 0xffu);
        out->offset1 = (w0 >> 8) & 0xffu;
        out->vaddr = w1 & 0xffu;
        out->vdata = (w1 >> 8) & 0xffu;
        out->data1 = (w1 >> 16) & 0xffu;
        out->vdst = (w1 >> 24) & 0xffu;
        out->len = 2u;
        decode_ds(out, out->op);
    } else if ((w0 >> 26) == 0x35u) {                       /* VOP3 */
        bool vop3b;
        out->enc = RDNA_ENC_VOP3;
        out->op = (w0 >> 16) & 0x3ffu;
        out->dst = w0 & 0xffu;
        out->src[0] = w1 & 0x1ffu;
        out->src[1] = (w1 >> 9) & 0x1ffu;
        out->src[2] = (w1 >> 18) & 0x1ffu;
        out->len = 2u;
        vop3b = (out->op >= 0x128u && out->op <= 0x12au) ||
                out->op == 0x30fu || out->op == 0x310u || out->op == 0x319u ||
                out->op == 0x16du || out->op == 0x176u || out->op == 0x177u;
        lit_used = out->src[0] == 255u || out->src[1] == 255u ||
                   (out->src[2] == 255u && !(out->op >= 0x180u &&
                                             out->op < 0x200u));
        out->neg = (w1 >> 29) & 7u;
        out->omod = (w1 >> 27) & 3u;
        out->clamp = (w0 >> 15) & 1u;
        if (vop3b) {
            out->sdst = (w0 >> 8) & 0x7fu;
        } else {
            out->abs = (w0 >> 8) & 7u;
        }
        if (out->op < 0x100u) {
            out->sdst = out->dst;
            out->clamp = false;
            decode_vopc(out, out->op);
        } else if (out->op < 0x140u) {
            decode_vop2(out, out->op - 0x100u, true);
            if (out->writes_carry && !vop3b) {
                out->writes_carry = false;
            }
        } else if (out->op >= 0x180u && out->op < 0x200u) {
            decode_vop1(out, out->op - 0x180u);
            if (out->kind == RDNA_K_LANE) {
                out->kind = RDNA_K_INVALID;
            }
        } else if (out->op >= 0x200u && out->op <= 0x202u) {
            out->kind = RDNA_K_INTERP;
            out->alu = out->op - 0x200u;
            out->attr = out->src[0] & 0x3fu;
            out->chan = (out->src[0] >> 6) & 3u;
            out->vsrc[0] = out->src[1] & 0xffu;
        } else {
            decode_vop3_only(out, out->op);
        }
    } else if ((w0 >> 26) == 0x33u) {                       /* VOP3P */
        out->enc = RDNA_ENC_VOP3P;
        out->op = (w0 >> 16) & 0x7fu;
        out->len = 2u;
        lit_used = (w1 & 0x1ffu) == 255u || ((w1 >> 9) & 0x1ffu) == 255u ||
                   ((w1 >> 18) & 0x1ffu) == 255u;
        out->dst = w0 & 0xffu;
        out->src[0] = w1 & 0x1ffu;
        out->src[1] = (w1 >> 9) & 0x1ffu;
        out->src[2] = (w1 >> 18) & 0x1ffu;
        out->nsrc = 3u;
        out->op_sel = (w0 >> 11) & 7u;
        out->op_sel_hi = ((w1 >> 27) & 3u) | (((w0 >> 14) & 1u) << 2);
        out->neg = (w1 >> 29) & 7u;
        out->neg_hi = (w0 >> 8) & 7u;
        out->clamp = (w0 >> 15) & 1u;
        /* fma/mad_mix* (0x20..0x22) and packed f16 fma..max (0x0e..0x12) */
        if ((out->op >= 0x20u && out->op <= 0x22u) ||
            (out->op >= 0x0eu && out->op <= 0x12u)) {
            out->kind = RDNA_K_VOP3P;
            out->alu = out->op;
        }
    } else if ((w0 >> 26) == 0x32u) {                       /* VINTRP */
        out->enc = RDNA_ENC_VINTERP;
        out->op = (w0 >> 16) & 3u;
        out->kind = (out->op <= 2u) ? RDNA_K_INTERP : RDNA_K_INVALID;
        out->alu = out->op;
        out->dst = (w0 >> 18) & 0xffu;
        out->attr = (w0 >> 10) & 0x3fu;
        out->chan = (w0 >> 8) & 3u;
        out->vsrc[0] = w0 & 0xffu;
    } else if ((w0 >> 25) == 0x3fu) {                       /* VOP1 */
        out->enc = RDNA_ENC_VOP1;
        out->op = (w0 >> 9) & 0xffu;
        out->dst = (w0 >> 17) & 0xffu;
        out->src[0] = w0 & 0x1ffu;
        if (!decode_ext(out, code, nwords)) {
            goto truncated;
        }
        lit_used = out->src[0] == 255u && !out->sdwa;
        decode_vop1(out, out->op);
    } else if ((w0 >> 25) == 0x3eu) {                       /* VOPC */
        out->enc = RDNA_ENC_VOPC;
        out->op = (w0 >> 17) & 0xffu;
        out->src[0] = w0 & 0x1ffu;
        out->src[1] = OPND_VGPR0 + ((w0 >> 9) & 0xffu);
        if (!decode_ext(out, code, nwords)) {
            goto truncated;
        }
        lit_used = out->src[0] == 255u && !out->sdwa;
        decode_vopc(out, out->op);
    } else if ((w0 >> 31) == 0) {                           /* VOP2 */
        bool k_literal;
        out->enc = RDNA_ENC_VOP2;
        out->op = (w0 >> 25) & 0x3fu;
        out->dst = (w0 >> 17) & 0xffu;
        out->src[0] = w0 & 0x1ffu;
        out->src[1] = OPND_VGPR0 + ((w0 >> 9) & 0xffu);
        out->src[2] = OPND_VCC;
        k_literal = out->op == 0x20u || out->op == 0x21u ||
                    out->op == 0x2cu || out->op == 0x2du ||
                    out->op == 0x37u || out->op == 0x38u;
        if (!decode_ext(out, code, nwords)) {
            goto truncated;
        }
        lit_used = k_literal || (out->src[0] == 255u && !out->sdwa);
        decode_vop2(out, out->op, false);
    } else {
        snprintf(err, err_len, "unrecognized RDNA word 0x%08x @+0x%x",
                 w0, pc * 4u);
        return false;
    }

    if (lit_used) {
        out->has_lit = true;
        out->len += 1u;
    }
    if (pc + out->len > nwords) {
        goto truncated;
    }
    for (i = 1u; i < out->len && i < 5u; i++) {
        out->w[i] = code[pc + i];
    }
    if (out->has_lit) {
        out->lit = code[pc + out->len - 1u];
    }
    return true;

truncated:
    snprintf(err, err_len, "truncated RDNA insn @+0x%x", pc * 4u);
    return false;
}

uint32_t rdna_program_extent(const uint32_t *code, uint32_t nwords,
                             bool *complete)
{
    uint32_t pc = 0;
    int64_t furthest = 0;
    char err[64];

    *complete = false;
    while (pc < nwords) {
        RdnaInsn ins;
        if (!rdna_decode_insn(code, nwords, pc, &ins, err, sizeof(err))) {
            return pc;
        }
        if (ins.enc == RDNA_ENC_SOPP && ins.op == 31u) {
            *complete = true;                   /* s_code_end */
            return pc;
        }
        if (ins.kind == RDNA_K_BRANCH) {
            int64_t target = (int64_t)pc + 1 + ins.simm;
            furthest = MAX(furthest, target);
            if (ins.alu == RDNA_BR_ALWAYS && ins.simm < 0 &&
                (int64_t)(pc + ins.len) > furthest) {
                *complete = true;
                return pc + ins.len;
            }
        }
        pc += ins.len;
        if (ins.kind == RDNA_K_ENDPGM && (int64_t)pc > furthest) {
            *complete = true;
            return pc;
        }
    }
    return pc;
}

int rdna_decode_program(const uint32_t *code, uint32_t nwords,
                        RdnaInsn *out_insns, uint32_t max_insns,
                        char *err, size_t err_len)
{
    uint32_t pc = 0;
    uint32_t count = 0;
    bool complete = false;
    uint32_t end = rdna_program_extent(code, nwords, &complete);

    if (!complete) {
        end = nwords;
    }
    while (pc < end) {
        if (count >= max_insns) {
            snprintf(err, err_len, "RDNA program exceeds %u instructions",
                     max_insns);
            return -1;
        }
        if (!rdna_decode_insn(code, nwords, pc, &out_insns[count],
                              err, err_len)) {
            return -1;
        }
        pc += out_insns[count].len;
        count++;
    }
    return (int)count;
}

/* ------------------------------------------------------------- semantics */

bool rdna_alu_float_in(uint32_t alu)
{
    return alu >= RDNA_A_FADD && alu <= RDNA_A_PACK_U8_F32;
}

bool rdna_alu_float_out(uint32_t alu)
{
    return (alu >= RDNA_A_FADD && alu <= RDNA_A_DIV_FMAS) ||
           (alu >= RDNA_A_F32_I32 && alu <= RDNA_A_F32_UB3);
}

uint32_t rdna_apply_fmod(uint32_t v, bool abs, bool neg)
{
    if (abs) {
        v &= 0x7fffffffu;
    }
    if (neg) {
        v ^= 0x80000000u;
    }
    return v;
}

uint32_t rdna_apply_omod(uint32_t v, uint32_t omod, bool clamp)
{
    float f = as_f32(v);

    if (omod == 1u) {
        f *= 2.0f;
    } else if (omod == 2u) {
        f *= 4.0f;
    } else if (omod == 3u) {
        f *= 0.5f;
    }
    if (clamp) {
        f = (f > 0.0f) ? MIN(f, 1.0f) : 0.0f;   /* NaN clamps to 0 */
    }
    return (omod || clamp) ? as_u32(f) : v;
}

static uint32_t sat_u32(float f)
{
    if (!(f > 0.0f)) {
        return 0;
    }
    return (f >= 4294967296.0f) ? 0xffffffffu : (uint32_t)f;
}

static uint32_t sat_i32(float f)
{
    if (isnan(f)) {
        return 0;
    }
    if (f >= 2147483648.0f) {
        return 0x7fffffffu;
    }
    if (f <= -2147483648.0f) {
        return 0x80000000u;
    }
    return (uint32_t)(int32_t)f;
}

static float med3f(float a, float b, float c)
{
    return fmaxf(fminf(a, b), fminf(fmaxf(a, b), c));
}

static float legacy_mul(float a, float b)
{
    return (a == 0.0f || b == 0.0f) ? 0.0f : a * b;
}

static float div_fixup(float q, float den, float num)
{
    bool neg = signbit(den) != signbit(num);

    if (isnan(num)) {
        return num;
    }
    if (isnan(den)) {
        return den;
    }
    if ((den == 0.0f && num == 0.0f) || (isinf(den) && isinf(num))) {
        return NAN;
    }
    if (den == 0.0f || isinf(num)) {
        return neg ? -INFINITY : INFINITY;
    }
    if (isinf(den) || num == 0.0f) {
        return neg ? -0.0f : 0.0f;
    }
    return neg ? -fabsf(q) : fabsf(q);
}

static uint64_t bfm(uint64_t width, uint64_t off, bool wide)
{
    unsigned mod = wide ? 63u : 31u;
    return ((1ULL << (width & mod)) - 1ULL) << (off & mod);
}

static uint32_t perm_byte(uint32_t s0, uint32_t s1, uint32_t sel)
{
    uint64_t pair = ((uint64_t)s0 << 32) | s1;

    if (sel < 8u) {
        return (uint32_t)(pair >> (sel * 8u)) & 0xffu;
    }
    if (sel < 12u) {                            /* sign of bytes 1,3,5,7 */
        return ((pair >> ((sel - 8u) * 16u + 15u)) & 1u) ? 0xffu : 0u;
    }
    return (sel == 12u) ? 0u : 0xffu;
}

/* v_cube{id,sc,tc,ma}_f32: face selection for a cube map direction. */
static float cube_op(uint32_t alu, float x, float y, float z)
{
    uint32_t face;

    if (fabsf(z) >= fabsf(x) && fabsf(z) >= fabsf(y)) {
        face = z < 0.0f ? 5u : 4u;
    } else if (fabsf(y) >= fabsf(x)) {
        face = y < 0.0f ? 3u : 2u;
    } else {
        face = x < 0.0f ? 1u : 0u;
    }
    switch (alu) {
    case RDNA_A_CUBEID:
        return (float)face;
    case RDNA_A_CUBEMA:             /* twice the major axis */
        return 2.0f * (face >= 4u ? z : face >= 2u ? y : x);
    case RDNA_A_CUBESC:
        return face == 0u ? -z : face == 1u ? z : face == 5u ? -x : x;
    default:                        /* CUBETC */
        return face == 2u ? z : face == 3u ? -z : -y;
    }
}

bool rdna_eval_alu(uint32_t alu, bool wide, uint64_t a, uint64_t b,
                   uint64_t c, uint32_t cin, uint64_t *val, int *flag)
{
    uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b, c32 = (uint32_t)c;
    int32_t ia = (int32_t)a32, ib = (int32_t)b32, ic = (int32_t)c32;
    float fa = as_f32(a32), fb = as_f32(b32), fc = as_f32(c32);
    unsigned bits = wide ? 64u : 32u;
    uint64_t mask = wide ? ~0ULL : 0xffffffffULL;
    uint64_t r = 0;
    int f = -1;
    unsigned i;

    switch (alu) {
    case RDNA_A_MOV:
    case RDNA_A_SWAP: r = (alu == RDNA_A_SWAP) ? b : a; break;
    case RDNA_A_NOT: r = ~a; break;
    case RDNA_A_BREV:
        r = wide ? ((uint64_t)revbit32(a32) << 32) | revbit32((uint32_t)(a >> 32))
                 : revbit32(a32);
        break;
    case RDNA_A_BCNT0: r = bits - ctpop64(a & mask); break;
    case RDNA_A_BCNT1: r = ctpop64(a & mask); break;
    case RDNA_A_FF0:
        a = ~a & mask;
        r = a ? ctz64(a) : 0xffffffffu;
        break;
    case RDNA_A_FF1:
        a &= mask;
        r = a ? ctz64(a) : 0xffffffffu;
        break;
    case RDNA_A_FFBH_U:
        if (wide) {
            r = a ? clz64(a) : 0xffffffffu;
            break;
        }
        r = a32 ? clz32(a32) : 0xffffffffu;
        break;
    case RDNA_A_FFBH_I:
        if (wide) {
            a = ((int64_t)a < 0) ? ~a : a;
            r = a ? clz64(a) : 0xffffffffu;
            break;
        }
        a32 = (ia < 0) ? ~a32 : a32;
        r = a32 ? clz32(a32) : 0xffffffffu;
        break;
    case RDNA_A_SEXT8: r = (uint32_t)(int32_t)(int8_t)a32; break;
    case RDNA_A_SEXT16: r = (uint32_t)(int32_t)(int16_t)a32; break;
    case RDNA_A_ABS_I: r = (ia < 0) ? 0u - a32 : a32; break;
    case RDNA_A_WQM:
        for (i = 0; i < bits; i += 4u) {
            if ((a >> i) & 0xfu) {
                r |= 0xfULL << i;
            }
        }
        break;
    case RDNA_A_QUADMASK:
        for (i = 0; i < bits; i += 4u) {
            if ((a >> i) & 0xfu) {
                r |= 1ULL << (i / 4u);
            }
        }
        break;
    case RDNA_A_BITREPLICATE:
        for (i = 0; i < 32u; i++) {
            if ((a32 >> i) & 1u) {
                r |= 3ULL << (2u * i);
            }
        }
        break;
    case RDNA_A_BITSET0: r = c & ~(1ULL << (a & (bits - 1u))); break;
    case RDNA_A_BITSET1: r = c | (1ULL << (a & (bits - 1u))); break;

    case RDNA_A_ADD:
        r = (uint64_t)a32 + b32;
        f = (int)(r >> 32);
        break;
    case RDNA_A_SUB:
        r = (uint64_t)a32 - b32;
        f = a32 < b32;
        break;
    case RDNA_A_RSUB:
        r = (uint64_t)b32 - a32;
        f = b32 < a32;
        break;
    case RDNA_A_ADD_I: {
        int64_t s = (int64_t)ia + ib;
        r = (uint32_t)s;
        f = s != (int32_t)s;
        break;
    }
    case RDNA_A_SUB_I: {
        int64_t s = (int64_t)ia - ib;
        r = (uint32_t)s;
        f = s != (int32_t)s;
        break;
    }
    case RDNA_A_ADDC:
        r = (uint64_t)a32 + b32 + (cin & 1u);
        f = (int)(r >> 32);
        break;
    case RDNA_A_SUBB:
        r = (uint64_t)a32 - b32 - (cin & 1u);
        f = (uint64_t)b32 + (cin & 1u) > a32;
        break;
    case RDNA_A_MIN_I: f = ia < ib; r = f ? a32 : b32; break;
    case RDNA_A_MIN_U: f = a32 < b32; r = f ? a32 : b32; break;
    case RDNA_A_MAX_I: f = ia > ib; r = f ? a32 : b32; break;
    case RDNA_A_MAX_U: f = a32 > b32; r = f ? a32 : b32; break;
    case RDNA_A_CSELECT: r = (cin & 1u) ? a : b; break;
    case RDNA_A_CMOV: r = (cin & 1u) ? a : c; break;
    case RDNA_A_CNDMASK: r = (cin & 1u) ? b : a; break;
    case RDNA_A_AND: r = a & b; break;
    case RDNA_A_OR: r = a | b; break;
    case RDNA_A_XOR: r = a ^ b; break;
    case RDNA_A_ANDN2: r = a & ~b; break;
    case RDNA_A_ORN2: r = a | ~b; break;
    case RDNA_A_ANDN1: r = ~a & b; break;
    case RDNA_A_ORN1: r = ~a | b; break;
    case RDNA_A_NAND: r = ~(a & b); break;
    case RDNA_A_NOR: r = ~(a | b); break;
    case RDNA_A_XNOR: r = ~(a ^ b); break;
    case RDNA_A_LSHL: r = a << (b & (bits - 1u)); break;
    case RDNA_A_LSHR: r = (a & mask) >> (b & (bits - 1u)); break;
    case RDNA_A_ASHR:
        r = wide ? (uint64_t)((int64_t)a >> (b & 63u))
                 : (uint64_t)(uint32_t)(ia >> (b & 31u));
        break;
    case RDNA_A_BFM: r = bfm(a, b, wide); break;
    case RDNA_A_MUL_LO: r = a32 * b32; break;
    case RDNA_A_MUL_HI_U: r = ((uint64_t)a32 * b32) >> 32; break;
    case RDNA_A_MUL_HI_I: r = (uint64_t)(((int64_t)ia * ib) >> 32); break;
    case RDNA_A_ABSDIFF: {
        int64_t d = (int64_t)ia - ib;
        r = (uint32_t)(d < 0 ? -d : d);
        break;
    }
    case RDNA_A_PACK_LL: r = (a32 & 0xffffu) | (b32 << 16); break;
    case RDNA_A_PACK_LH: r = (a32 & 0xffffu) | (b32 & 0xffff0000u); break;
    case RDNA_A_PACK_HH: r = (a32 >> 16) | (b32 & 0xffff0000u); break;
    case RDNA_A_SBFE_U:
    case RDNA_A_SBFE_I: {
        unsigned off = b32 & (bits - 1u);
        unsigned width = (b32 >> 16) & 0x7fu;
        uint64_t v = (a & mask) >> off;
        if (!width) {
            r = 0;
            break;
        }
        width = MIN(width, bits - off);
        if (width < 64u) {
            v &= (1ULL << width) - 1ULL;
            if (alu == RDNA_A_SBFE_I && ((v >> (width - 1u)) & 1u)) {
                v |= ~0ULL << width;
            }
        }
        r = v;
        break;
    }
    case RDNA_A_BCNT_ADD: r = ctpop32(a32) + b32; break;

    case RDNA_A_LSHL_ADD:
        r = ((uint64_t)a32 << (b32 & 31u)) + c32;
        f = r > 0xffffffffULL;
        break;
    case RDNA_A_ADD_LSHL: r = (uint32_t)(a32 + b32) << (c32 & 31u); break;
    case RDNA_A_XAD: r = (a32 ^ b32) + c32; break;
    case RDNA_A_ADD3: r = a32 + b32 + c32; break;
    case RDNA_A_LSHL_OR: r = (a32 << (b32 & 31u)) | c32; break;
    case RDNA_A_AND_OR: r = (a32 & b32) | c32; break;
    case RDNA_A_OR3: r = a32 | b32 | c32; break;
    case RDNA_A_XOR3: r = a32 ^ b32 ^ c32; break;
    case RDNA_A_BFE_U:
    case RDNA_A_BFE_I: {
        unsigned off = b32 & 31u, width = c32 & 31u;
        if (!width) {
            r = 0;
        } else if (off + width < 32u) {
            uint32_t sh = a32 << (32u - off - width);
            r = (alu == RDNA_A_BFE_I)
                ? (uint32_t)((int32_t)sh >> (32u - width))
                : sh >> (32u - width);
        } else {
            r = (alu == RDNA_A_BFE_I) ? (uint32_t)(ia >> off) : a32 >> off;
        }
        break;
    }
    case RDNA_A_BFI: r = (a32 & b32) | (~a32 & c32); break;
    case RDNA_A_ALIGNBIT:
        r = (uint32_t)((((uint64_t)a32 << 32) | b32) >> (c32 & 31u));
        break;
    case RDNA_A_ALIGNBYTE:
        r = (uint32_t)((((uint64_t)a32 << 32) | b32) >> ((c32 & 3u) * 8u));
        break;
    case RDNA_A_PERM:
        for (i = 0; i < 4u; i++) {
            r |= (uint64_t)perm_byte(a32, b32, (c32 >> (i * 8u)) & 0xffu)
                 << (i * 8u);
        }
        break;
    case RDNA_A_SAD_U32: r = (a32 > b32 ? a32 - b32 : b32 - a32) + c32; break;
    case RDNA_A_MUL_U24:
    case RDNA_A_MAD_U24:
        r = (uint32_t)((uint64_t)(a32 & 0xffffffu) * (b32 & 0xffffffu));
        if (alu == RDNA_A_MAD_U24) {
            r = (uint32_t)r + c32;
        }
        break;
    case RDNA_A_MUL_I24:
    case RDNA_A_MAD_I24:
        r = (uint32_t)((int64_t)sext(a32, 24) * sext(b32, 24));
        if (alu == RDNA_A_MAD_I24) {
            r = (uint32_t)r + c32;
        }
        break;
    case RDNA_A_MULHI_U24:
        r = ((uint64_t)(a32 & 0xffffffu) * (b32 & 0xffffffu)) >> 32;
        break;
    case RDNA_A_MULHI_I24:
        r = (uint64_t)(((int64_t)sext(a32, 24) * sext(b32, 24)) >> 32);
        break;
    case RDNA_A_MIN3_I: r = (uint32_t)MIN(ia, MIN(ib, ic)); break;
    case RDNA_A_MIN3_U: r = MIN(a32, MIN(b32, c32)); break;
    case RDNA_A_MAX3_I: r = (uint32_t)MAX(ia, MAX(ib, ic)); break;
    case RDNA_A_MAX3_U: r = MAX(a32, MAX(b32, c32)); break;
    case RDNA_A_MED3_I:
        r = (uint32_t)MAX(MIN(ia, ib), MIN(MAX(ia, ib), ic));
        break;
    case RDNA_A_MED3_U:
        r = MAX(MIN(a32, b32), MIN(MAX(a32, b32), c32));
        break;
    case RDNA_A_MAD_U64: r = (uint64_t)a32 * b32 + c; break;
    case RDNA_A_MAD_I64: r = (uint64_t)((int64_t)ia * ib) + c; break;
    case RDNA_A_CMPSWAP: r = ((a & mask) == (c & mask)) ? b : a; break;
    case RDNA_A_INC: r = (a32 >= b32) ? 0 : a32 + 1u; break;
    case RDNA_A_DEC: r = (!a32 || a32 > b32) ? b32 : a32 - 1u; break;

    case RDNA_A_FADD: r = as_u32(fa + fb); break;
    case RDNA_A_FSUB: r = as_u32(fa - fb); break;
    case RDNA_A_FMUL: r = as_u32(fa * fb); break;
    case RDNA_A_FMUL_LEGACY: r = as_u32(legacy_mul(fa, fb)); break;
    case RDNA_A_FMIN: r = as_u32(fminf(fa, fb)); break;
    case RDNA_A_FMAX: r = as_u32(fmaxf(fa, fb)); break;
    case RDNA_A_FMA: r = as_u32(fmaf(fa, fb, fc)); break;
    case RDNA_A_FMA_LEGACY: r = as_u32(legacy_mul(fa, fb) + fc); break;
    case RDNA_A_FMIN3: r = as_u32(fminf(fa, fminf(fb, fc))); break;
    case RDNA_A_FMAX3: r = as_u32(fmaxf(fa, fmaxf(fb, fc))); break;
    case RDNA_A_FMED3: r = as_u32(med3f(fa, fb, fc)); break;
    case RDNA_A_FRACT:
        r = as_u32(fminf(fa - floorf(fa), 0.999999940395355224609375f));
        break;
    case RDNA_A_TRUNC: r = as_u32(truncf(fa)); break;
    case RDNA_A_CEIL: r = as_u32(ceilf(fa)); break;
    case RDNA_A_RNDNE: r = as_u32(rintf(fa)); break;
    case RDNA_A_FLOOR: r = as_u32(floorf(fa)); break;
    case RDNA_A_EXP2: r = as_u32(exp2f(fa)); break;
    case RDNA_A_LOG2: r = as_u32(log2f(fa)); break;
    case RDNA_A_RCP: r = as_u32(1.0f / fa); break;
    case RDNA_A_RSQ: r = as_u32(1.0f / sqrtf(fa)); break;
    case RDNA_A_SQRT: r = as_u32(sqrtf(fa)); break;
    case RDNA_A_SIN: r = as_u32(sinf(fa * 6.28318530717958647692f)); break;
    case RDNA_A_COS: r = as_u32(cosf(fa * 6.28318530717958647692f)); break;
    case RDNA_A_LDEXP: r = as_u32(ldexpf(fa, ib)); break;
    case RDNA_A_DIV_FIXUP: r = as_u32(div_fixup(fa, fb, fc)); break;
    case RDNA_A_CUBEID:
    case RDNA_A_CUBESC:
    case RDNA_A_CUBETC:
    case RDNA_A_CUBEMA:
        r = as_u32(cube_op(alu, fa, fb, fc));
        break;
    case RDNA_A_FREXP_MANT:
    case RDNA_A_FREXP_EXP: {
        int exponent = 0;
        float mant = isfinite(fa) ? frexpf(fa, &exponent) : fa;
        r = alu == RDNA_A_FREXP_MANT ? as_u32(mant) : (uint32_t)exponent;
        break;
    }
    case RDNA_A_DIV_SCALE: r = a32; f = 0; break;       /* never rescale */
    case RDNA_A_DIV_FMAS: r = as_u32(fmaf(fa, fb, fc)); break;
    case RDNA_A_U32_F32: r = sat_u32(fa); break;
    case RDNA_A_I32_F32: r = sat_i32(fa); break;
    case RDNA_A_RPI_I32: r = sat_i32(floorf(fa + 0.5f)); break;
    case RDNA_A_FLR_I32: r = sat_i32(floorf(fa)); break;
    case RDNA_A_F16_F32: r = rdna_f32_to_f16(fa, false); break;
    case RDNA_A_PKRTZ_F16:
    case RDNA_A_PACK_B32_F16:
        r = (alu == RDNA_A_PKRTZ_F16)
            ? ((uint32_t)rdna_f32_to_f16(fa, true) |
               ((uint32_t)rdna_f32_to_f16(fb, true) << 16))
            : ((a32 & 0xffffu) | (b32 << 16));
        break;
    case RDNA_A_PACK_U8_F32: {
        unsigned sh = (b32 & 3u) * 8u;
        uint32_t byte = MIN(sat_u32(fa), 255u);
        r = (c32 & ~(0xffu << sh)) | (byte << sh);
        break;
    }
    case RDNA_A_F32_I32: r = as_u32((float)ia); break;
    case RDNA_A_F32_U32: r = as_u32((float)a32); break;
    case RDNA_A_F32_F16: r = as_u32(rdna_f16_to_f32((uint16_t)a32)); break;
    case RDNA_A_F32_UB0:
    case RDNA_A_F32_UB1:
    case RDNA_A_F32_UB2:
    case RDNA_A_F32_UB3:
        r = as_u32((float)((a32 >> ((alu - RDNA_A_F32_UB0) * 8u)) & 0xffu));
        break;
    default:
        return false;
    }
    *val = r & mask;
    if (alu == RDNA_A_MAD_U64 || alu == RDNA_A_MAD_I64) {
        *val = r;
    }
    *flag = f;
    return true;
}

static bool fclass(uint32_t v, uint32_t mask)
{
    uint32_t exp = (v >> 23) & 0xffu, mant = v & 0x7fffffu;
    bool neg = v >> 31;
    unsigned bit;

    if (exp == 0xffu && mant) {
        bit = (mant & 0x400000u) ? 1u : 0u;
    } else if (exp == 0xffu) {
        bit = neg ? 2u : 9u;
    } else if (exp) {
        bit = neg ? 3u : 8u;
    } else if (mant) {
        bit = neg ? 4u : 7u;
    } else {
        bit = neg ? 5u : 6u;
    }
    return (mask >> bit) & 1u;
}

bool rdna_eval_cmp(uint32_t cmp, uint32_t type, uint64_t a, uint64_t b)
{
    if (cmp == RDNA_C_BITCMP0 || cmp == RDNA_C_BITCMP1) {
        unsigned n = b & ((type == RDNA_T_U64) ? 63u : 31u);
        return (((a >> n) & 1u) != 0) == (cmp == RDNA_C_BITCMP1);
    }
    if (cmp == RDNA_C_CLASS) {
        return fclass((uint32_t)a, (uint32_t)b);
    }
    if (type == RDNA_T_F32) {
        float x = as_f32((uint32_t)a), y = as_f32((uint32_t)b);
        bool un = isnan(x) || isnan(y);
        switch (cmp) {
        case RDNA_C_LT: return x < y;
        case RDNA_C_EQ: return x == y;
        case RDNA_C_LE: return x <= y;
        case RDNA_C_GT: return x > y;
        case RDNA_C_LG: return !un && x != y;
        case RDNA_C_GE: return x >= y;
        case RDNA_C_O: return !un;
        case RDNA_C_U: return un;
        case RDNA_C_NGE: return !(x >= y);
        case RDNA_C_NLG: return un || x == y;
        case RDNA_C_NGT: return !(x > y);
        case RDNA_C_NLE: return !(x <= y);
        case RDNA_C_NEQ: return !(x == y);
        case RDNA_C_NLT: return !(x < y);
        case RDNA_C_TRU: return true;
        default: return false;
        }
    }
    if (type != RDNA_T_U64) {
        a = (uint32_t)a;
        b = (uint32_t)b;
    }
    if (type == RDNA_T_I32) {
        a ^= 0x80000000u;       /* order signed values as unsigned */
        b ^= 0x80000000u;
    }
    switch (cmp) {
    case RDNA_C_LT: return a < b;
    case RDNA_C_EQ: return a == b;
    case RDNA_C_LE: return a <= b;
    case RDNA_C_GT: return a > b;
    case RDNA_C_LG: return a != b;
    case RDNA_C_GE: return a >= b;
    case RDNA_C_TRU: return true;
    default: return false;
    }
}

/* ------------------------------------------------------------- formats */

enum {
    LY_8, LY_16, LY_8_8, LY_32, LY_16_16, LY_10_11_11, LY_11_11_10,
    LY_10_10_10_2, LY_2_10_10_10, LY_8_8_8_8, LY_32_32, LY_16X4,
    LY_32X3, LY_32X4, LY_5_6_5, LY_1_5_5_5, LY_5_5_5_1, LY_4_4_4_4,
};

/* Names are most-significant first; widths here are least-significant first. */
static const struct {
    uint8_t bytes, ncomp, bits[4];
} layouts[] = {
    [LY_8] = { 1, 1, { 8 } },
    [LY_16] = { 2, 1, { 16 } },
    [LY_8_8] = { 2, 2, { 8, 8 } },
    [LY_32] = { 4, 1, { 32 } },
    [LY_16_16] = { 4, 2, { 16, 16 } },
    [LY_10_11_11] = { 4, 3, { 11, 11, 10 } },
    [LY_11_11_10] = { 4, 3, { 10, 11, 11 } },
    [LY_10_10_10_2] = { 4, 4, { 2, 10, 10, 10 } },
    [LY_2_10_10_10] = { 4, 4, { 10, 10, 10, 2 } },
    [LY_8_8_8_8] = { 4, 4, { 8, 8, 8, 8 } },
    [LY_32_32] = { 8, 2, { 32, 32 } },
    [LY_16X4] = { 8, 4, { 16, 16, 16, 16 } },
    [LY_32X3] = { 12, 3, { 32, 32, 32 } },
    [LY_32X4] = { 16, 4, { 32, 32, 32, 32 } },
    [LY_5_6_5] = { 2, 3, { 5, 6, 5 } },
    [LY_1_5_5_5] = { 2, 4, { 5, 5, 5, 1 } },
    [LY_5_5_5_1] = { 2, 4, { 1, 5, 5, 5 } },
    [LY_4_4_4_4] = { 2, 4, { 4, 4, 4, 4 } },
};

static void make_format(RdnaFormat *out, unsigned ly, unsigned num)
{
    out->bytes = layouts[ly].bytes;
    out->ncomp = layouts[ly].ncomp;
    memcpy(out->bits, layouts[ly].bits, 4);
    out->num = (uint8_t)num;
}

bool rdna_format_from_unified(uint32_t fmt, RdnaFormat *out)
{
    static const struct {
        uint8_t first, count, layout;
    } families[] = {
        { 1, 6, LY_8 }, { 7, 7, LY_16 }, { 14, 6, LY_8_8 },
        { 23, 7, LY_16_16 }, { 30, 7, LY_10_11_11 }, { 37, 7, LY_11_11_10 },
        { 44, 6, LY_10_10_10_2 }, { 50, 6, LY_2_10_10_10 },
        { 56, 6, LY_8_8_8_8 }, { 65, 7, LY_16X4 },
    };
    static const struct {
        uint8_t first, layout;
    } wide[] = {
        { 20, LY_32 }, { 62, LY_32_32 }, { 72, LY_32X3 }, { 75, LY_32X4 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(families); i++) {
        if (fmt >= families[i].first &&
            fmt < (uint32_t)families[i].first + families[i].count) {
            make_format(out, families[i].layout, fmt - families[i].first);
            return true;
        }
    }
    for (i = 0; i < ARRAY_SIZE(wide); i++) {
        if (fmt >= wide[i].first && fmt < (uint32_t)wide[i].first + 3u) {
            make_format(out, wide[i].layout,
                        RDNA_NUM_UINT + (fmt - wide[i].first));
            return true;
        }
    }
    /* Image-only encodings */
    switch (fmt) {
    case 128: make_format(out, LY_8, RDNA_NUM_SRGB); return true;
    case 129: make_format(out, LY_8_8, RDNA_NUM_SRGB); return true;
    case 130: make_format(out, LY_8_8_8_8, RDNA_NUM_SRGB); return true;
    case 133: make_format(out, LY_5_6_5, RDNA_NUM_UNORM); return true;
    case 134: make_format(out, LY_1_5_5_5, RDNA_NUM_UNORM); return true;
    case 135: make_format(out, LY_5_5_5_1, RDNA_NUM_UNORM); return true;
    case 136: make_format(out, LY_4_4_4_4, RDNA_NUM_UNORM); return true;
    default: return false;      /* block-compressed etc. */
    }
}

bool rdna_format_from_cb(uint32_t cb_format, uint32_t number_type,
                         RdnaFormat *out)
{
    static const int8_t ly[20] = {
        -1, LY_8, LY_16, LY_8_8, LY_32, LY_16_16, LY_10_11_11, LY_11_11_10,
        LY_10_10_10_2, LY_2_10_10_10, LY_8_8_8_8, LY_32_32, LY_16X4, -1,
        LY_32X4, -1, LY_5_6_5, LY_1_5_5_5, LY_5_5_5_1, LY_4_4_4_4,
    };
    unsigned num;

    if (cb_format >= ARRAY_SIZE(ly) || ly[cb_format] < 0) {
        return false;
    }
    switch (number_type) {
    case 0: num = RDNA_NUM_UNORM; break;
    case 1: num = RDNA_NUM_SNORM; break;
    case 4: num = RDNA_NUM_UINT; break;
    case 5: num = RDNA_NUM_SINT; break;
    case 6: num = RDNA_NUM_SRGB; break;
    case 7: num = RDNA_NUM_FLOAT; break;
    default: return false;
    }
    make_format(out, (unsigned)ly[cb_format], num);
    return true;
}

static float srgb_to_linear(float v)
{
    return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float linear_to_srgb(float v)
{
    return v <= 0.0031308f ? v * 12.92f
                           : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

/* Unsigned 11/10-bit floats: 5-bit exponent, 6/5-bit mantissa. */
static float ufloat_to_f32(uint32_t v, unsigned bits)
{
    unsigned mbits = bits - 5u;
    uint32_t exp = v >> mbits, mant = v & ((1u << mbits) - 1u);

    if (!exp) {
        return ldexpf((float)mant, -14 - (int)mbits);
    }
    if (exp == 31u) {
        return mant ? NAN : INFINITY;
    }
    return ldexpf(1.0f + ldexpf((float)mant, -(int)mbits), (int)exp - 15);
}

static uint32_t f32_to_ufloat(float f, unsigned bits)
{
    unsigned mbits = bits - 5u;
    uint16_t h;

    if (isnan(f)) {
        return (31u << mbits) | 1u;
    }
    if (!(f > 0.0f)) {
        return 0;
    }
    h = rdna_f32_to_f16(f, true);
    return (uint32_t)(h & 0x7fffu) >> (10u - mbits);
}

static uint32_t get_bits(const uint32_t w[4], unsigned off, unsigned n)
{
    uint32_t v = w[off / 32u] >> (off % 32u);
    return (n < 32u) ? v & ((1u << n) - 1u) : v;
}

void rdna_format_unpack(const RdnaFormat *f, const uint8_t *src,
                        uint32_t out[4])
{
    uint8_t raw[16] = { 0 };
    uint32_t w[4];
    unsigned i, off = 0;
    bool integer = f->num == RDNA_NUM_UINT || f->num == RDNA_NUM_SINT;

    memcpy(raw, src, f->bytes);
    for (i = 0; i < 4u; i++) {
        w[i] = ldl_le_p(raw + i * 4u);
    }
    out[0] = out[1] = out[2] = 0;
    out[3] = integer ? 1u : as_u32(1.0f);
    for (i = 0; i < f->ncomp; i++) {
        unsigned n = f->bits[i];
        uint32_t u = get_bits(w, off, n);
        int32_t s = (n < 32u) ? sext(u, n) : (int32_t)u;
        float maxu = (float)((n < 32u ? (1ULL << n) : (1ULL << 32)) - 1ULL);
        off += n;
        switch (f->num) {
        case RDNA_NUM_UNORM:
        case RDNA_NUM_SRGB: {
            float v = (float)u / maxu;
            if (f->num == RDNA_NUM_SRGB && i < 3u) {
                v = srgb_to_linear(v);
            }
            out[i] = as_u32(v);
            break;
        }
        case RDNA_NUM_SNORM:
            out[i] = as_u32(n > 1u
                            ? fmaxf((float)s / (float)((1u << (n - 1u)) - 1u),
                                    -1.0f)
                            : (float)s);
            break;
        case RDNA_NUM_USCALED: out[i] = as_u32((float)u); break;
        case RDNA_NUM_SSCALED: out[i] = as_u32((float)s); break;
        case RDNA_NUM_UINT: out[i] = u; break;
        case RDNA_NUM_SINT: out[i] = (uint32_t)s; break;
        default:
            out[i] = (n == 32u) ? u
                     : (n == 16u) ? as_u32(rdna_f16_to_f32((uint16_t)u))
                     : as_u32(ufloat_to_f32(u, n));
            break;
        }
    }
}

void rdna_format_pack(const RdnaFormat *f, const uint32_t in[4],
                      uint8_t *dst)
{
    uint32_t w[4] = { 0 };
    uint8_t raw[16];
    unsigned i, off = 0;

    for (i = 0; i < f->ncomp; i++) {
        unsigned n = f->bits[i];
        uint32_t maxu = (n < 32u) ? (1u << n) - 1u : 0xffffffffu;
        float v = as_f32(in[i]);
        uint32_t u = 0;
        switch (f->num) {
        case RDNA_NUM_UNORM:
        case RDNA_NUM_SRGB:
            v = (v > 0.0f) ? MIN(v, 1.0f) : 0.0f;
            if (f->num == RDNA_NUM_SRGB && i < 3u) {
                v = linear_to_srgb(v);
            }
            u = (uint32_t)(v * (float)maxu + 0.5f);
            break;
        case RDNA_NUM_SNORM: {
            float lim = (float)(maxu >> 1);
            v = isnan(v) ? 0.0f : fminf(fmaxf(v, -1.0f), 1.0f);
            u = (uint32_t)(int32_t)rintf(v * lim);
            break;
        }
        case RDNA_NUM_USCALED:
            u = MIN(sat_u32(v), maxu);
            break;
        case RDNA_NUM_SSCALED: {
            int32_t s = (int32_t)sat_i32(v);
            int32_t hi = (int32_t)(maxu >> 1);
            u = (uint32_t)MAX(MIN(s, hi), -hi - 1);
            break;
        }
        case RDNA_NUM_UINT:
            u = MIN(in[i], maxu);
            break;
        case RDNA_NUM_SINT: {
            int32_t s = (int32_t)in[i];
            int32_t hi = (int32_t)(maxu >> 1);
            u = (uint32_t)MAX(MIN(s, hi), -hi - 1);
            break;
        }
        default:
            u = (n == 32u) ? in[i]
                : (n == 16u) ? rdna_f32_to_f16(v, false)
                : f32_to_ufloat(v, n);
            break;
        }
        w[off / 32u] |= (u & maxu) << (off % 32u);
        off += n;
    }
    for (i = 0; i < 4u; i++) {
        stl_le_p(raw + i * 4u, w[i]);
    }
    memcpy(dst, raw, f->bytes);
}

/* ------------------------------------------------------------------ DPP */

/*
 * DPP source lane for src0 (RDNA ISA "DPP16"/"DPP8"); rows of 16 lanes,
 * so it serves wave32 and wave64. Returns false when the
 * lane must not be written (row/bank mask, or invalid source without
 * bound_ctrl); *zero = invalid source with bound_ctrl (reads 0).
 */
bool rdna_dpp_lane(const RdnaInsn *in, unsigned lane, unsigned *src, bool *zero)
{
    uint32_t enc = in->w[0] & 0x1ff, x = in->w[1];
    unsigned r = lane % 16, row = lane / 16, s;
    int t;

    *zero = false;
    if (enc == 233u || enc == 234u) {                   /* DPP8 */
        *src = (lane & ~7u) + ((x >> (8 + 3 * (lane % 8))) & 7);
        return true;
    }
    {
        uint32_t ctrl = (x >> 8) & 0x1ff, bound = (x >> 19) & 1;

        if (!(((x >> 28) >> row) & 1) || !(((x >> 24) >> ((lane % 16) / 4)) & 1)) {
            return false;
        }
        if (ctrl < 0x100) {
            *src = (lane & ~3u) + ((ctrl >> (2 * (lane & 3))) & 3);
            return true;
        }
        if (ctrl >= 0x101 && ctrl <= 0x10f) {
            t = r + (ctrl & 0xf);
        } else if (ctrl >= 0x111 && ctrl <= 0x11f) {
            t = (int)r - (int)(ctrl & 0xf);
        } else if (ctrl >= 0x121 && ctrl <= 0x12f) {
            t = (r - (ctrl & 0xf)) & 15;
        } else if (ctrl == 0x140) {
            t = 15 - r;
        } else if (ctrl == 0x141) {
            t = (r & 8) + 7 - (r & 7);
        } else if (ctrl >= 0x150 && ctrl <= 0x15f) {
            t = ctrl & 0xf;
        } else if (ctrl >= 0x160 && ctrl <= 0x16f) {
            t = r ^ (ctrl & 0xf);
        } else {
            return false;
        }
        if (t < 0 || t > 15) {
            if (!bound) {
                return false;
            }
            *zero = true;
            t = 0;
        }
        s = row * 16 + t;
        *src = s;
        return true;
    }
}

uint32_t rdna_dpp_mods(const RdnaInsn *in, unsigned i, bool abs_not_neg)
{
    uint32_t enc = in->w[0] & 0x1ff, x = in->w[1];

    if (!in->dpp || enc != 250u || i > 1) {
        return 0;
    }
    return (x >> (20 + 2 * i + (abs_not_neg ? 1 : 0))) & 1;
}
