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
        return (uint16_t)(sign | 0x7e00u | ((abs >> 13) & 0x1ffu));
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

static void set_valux(RdnaInsn *o, uint32_t xop)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    unsigned i;

    o->kind = RDNA_K_VALUX;
    o->alu = xop;
    o->nsrc = info->nsrc;
    o->dst_wide = info->dst_bits == 64u;
    for (i = 0; i < info->nsrc; i++) {
        o->src_wide |= (uint8_t)((info->src_bits[i] == 64u) << i);
    }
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
    case 32:
        o->kind = RDNA_K_SETPC;
        o->src_wide = 1;
        break;
    case 46: case 47: case 48: case 49: case 73:
        o->kind = RDNA_K_SMOVREL;
        o->alu = op == 73u ? RDNA_SREL_BOTH_2
                 : op >= 48u ? RDNA_SREL_DEST : RDNA_SREL_SOURCE;
        if (op == 47u || op == 49u) {
            o->dst_wide = true;
            o->src_wide = 1;
        }
        break;
    case 57: case 58: case 70: case 71:       /* s_andn[12]_wrexec */
        o->kind = RDNA_K_WREXEC;
        o->alu = (op & 1u) == (op < 64u) ? RDNA_A_ANDN1 : RDNA_A_ANDN2;
        if (op < 64u) {
            o->dst_wide = true;
            o->src_wide = 1;
        }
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
    case 22:
        o->kind = RDNA_K_CALL;
        o->dst_wide = true;
        break;
    case 27: case 28:
        o->kind = RDNA_K_SUBVLOOP;
        o->alu = op - 27u;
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
    if ((op >= 0x20u && op < 0x40u) || (op >= 0x89u && op <= 0x8fu) ||
        (op >= 0x99u && op <= 0xbfu) || (op >= 0xc8u && op <= 0xcfu) ||
        (op >= 0xd8u && op <= 0xffu)) {
        uint32_t n = op & 7u;

        o->kind = RDNA_K_VCMPX;
        o->cmpx = (op & 0x10u) != 0;
        if (op < 0x40u) {                       /* f64 */
            o->alu = op & 0xfu;
            o->cmp_type = RDNA_T_F64;
            o->src_wide = 3;
        } else if (op == 0x8fu || op == 0x9fu) {
            o->alu = RDNA_C_CLASS;
            o->cmp_type = RDNA_T_F16;
        } else if (op == 0xa8u || op == 0xb8u) {
            o->alu = RDNA_C_CLASS;              /* the mask is 32-bit */
            o->cmp_type = RDNA_T_F64;
            o->src_wide = 1;
        } else if (op < 0xa0u) {                /* 0x89..0x8e, 0x99..0x9e */
            o->alu = icmp[n];
            o->cmp_type = RDNA_T_I16;
        } else if (op >= 0xa9u && op <= 0xbfu && (op & 0xfu) >= 9u &&
                   (op & 0xfu) <= 0xeu) {       /* 0xa9..0xae, 0xb9..0xbe */
            o->alu = icmp[n];
            o->cmp_type = RDNA_T_U16;
        } else if (op >= 0xa0u && op <= 0xa7u) {
            o->alu = icmp[n];
            o->cmp_type = RDNA_T_I64;
            o->src_wide = 3;
        } else if (op >= 0xb0u && op <= 0xb7u) {
            o->alu = icmp[n];
            o->cmp_type = RDNA_T_I64;
            o->src_wide = 3;
        } else if ((op >= 0xe0u && op <= 0xe7u) ||
                   (op >= 0xf0u && op <= 0xf7u)) {
            o->alu = icmp[n];
            o->cmp_type = RDNA_T_U64;
            o->src_wide = 3;
        } else if (op >= 0xc8u && op <= 0xdfu) {    /* F .. O */
            o->alu = n;
            o->cmp_type = RDNA_T_F16;
        } else if (op >= 0xe8u) {                   /* U .. TRU */
            o->alu = 8u + n;
            o->cmp_type = RDNA_T_F16;
        } else {
            o->kind = RDNA_K_INVALID;
        }
    } else if (op < 0x20u) {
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
    case 0x04: set_valux(o, RDNA_X_CVT_F64_I32); return;
    case 0x0a: alu = RDNA_A_F16_F32; break;
    case 0x0b: alu = RDNA_A_F32_F16; break;
    case 0x0c: alu = RDNA_A_RPI_I32; break;
    case 0x0d: alu = RDNA_A_FLR_I32; break;
    case 0x0e: set_valux(o, RDNA_X_CVT_OFF_F32_I4); return;
    case 0x0f: set_valux(o, RDNA_X_CVT_F32_F64); return;
    case 0x10: set_valux(o, RDNA_X_CVT_F64_F32); return;
    case 0x16: set_valux(o, RDNA_X_CVT_F64_U32); return;
    case 0x17: set_valux(o, RDNA_X_TRUNC_F64); return;
    case 0x18: set_valux(o, RDNA_X_CEIL_F64); return;
    case 0x1a: set_valux(o, RDNA_X_FLOOR_F64); return;
    case 0x2f: set_valux(o, RDNA_X_RCP_F64); return;
    case 0x3e: set_valux(o, RDNA_X_FRACT_F64); return;
    case 0x50: set_valux(o, RDNA_X_CVT_F16_U16); return;
    case 0x51: set_valux(o, RDNA_X_CVT_F16_I16); return;
    case 0x52: set_valux(o, RDNA_X_CVT_U16_F16); return;
    case 0x53: set_valux(o, RDNA_X_CVT_I16_F16); return;
    case 0x54: set_valux(o, RDNA_X_RCP_F16); return;
    case 0x55: set_valux(o, RDNA_X_SQRT_F16); return;
    case 0x56: set_valux(o, RDNA_X_RSQ_F16); return;
    case 0x57: set_valux(o, RDNA_X_LOG_F16); return;
    case 0x58: set_valux(o, RDNA_X_EXP_F16); return;
    case 0x5b: set_valux(o, RDNA_X_FLOOR_F16); return;
    case 0x5c: set_valux(o, RDNA_X_CEIL_F16); return;
    case 0x5d: set_valux(o, RDNA_X_TRUNC_F16); return;
    case 0x5e: set_valux(o, RDNA_X_RNDNE_F16); return;
    case 0x5f: set_valux(o, RDNA_X_FRACT_F16); return;
    case 0x60: set_valux(o, RDNA_X_SIN_F16); return;
    case 0x61: set_valux(o, RDNA_X_COS_F16); return;
    case 0x03: set_valux(o, RDNA_X_CVT_I32_F64); return;
    case 0x15: set_valux(o, RDNA_X_CVT_U32_F64); return;
    case 0x19: set_valux(o, RDNA_X_RNDNE_F64); return;
    case 0x1b: case 0x41:           /* v_pipeflush, v_clrexcp: no such state */
        o->kind = RDNA_K_NOP;
        return;
    case 0x31: set_valux(o, RDNA_X_RSQ_F64); return;
    case 0x34: set_valux(o, RDNA_X_SQRT_F64); return;
    case 0x3c: set_valux(o, RDNA_X_FREXP_EXP_I32_F64); return;
    case 0x3d: set_valux(o, RDNA_X_FREXP_MANT_F64); return;
    case 0x59: set_valux(o, RDNA_X_FREXP_MANT_F16); return;
    case 0x5a: set_valux(o, RDNA_X_FREXP_EXP_I16_F16); return;
    case 0x62: set_valux(o, RDNA_X_SAT_PK_U8_I16); return;
    case 0x63: set_valux(o, RDNA_X_CVT_NORM_I16_F16); return;
    case 0x64: set_valux(o, RDNA_X_CVT_NORM_U16_F16); return;
    case 0x65: case 0x68:
        if (o->sdwa || o->dpp || o->src[0] < OPND_VGPR0) {
            return;
        }
        o->kind = RDNA_K_VSWAP;
        o->alu = op == 0x68u;
        o->nsrc = 1;
        return;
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
    case 0x02:
        set_valux(o, RDNA_X_DOT2C_F32);
        o->src2_is_dst = true;
        break;
    case 0x0d:
        set_valux(o, RDNA_X_DOT4C_I32_I8);
        o->src2_is_dst = true;
        break;
    case 0x3b: set_valux(o, RDNA_X_LDEXP_F16); break;
    case 0x22: set_valu(o, RDNA_A_BCNT_ADD, 2); break;
    case 0x23: case 0x24:
        o->kind = RDNA_K_LANE;
        o->alu = op == 0x23u ? RDNA_LANE_MBCNT_LO : RDNA_LANE_MBCNT_HI;
        o->nsrc = 2;
        break;
    case 0x32: set_valux(o, RDNA_X_ADD_F16); break;
    case 0x33: set_valux(o, RDNA_X_SUB_F16); break;
    case 0x34: set_valux(o, RDNA_X_SUBREV_F16); break;
    case 0x35: set_valux(o, RDNA_X_MUL_F16); break;
    case 0x36:
        set_valux(o, RDNA_X_FMA_F16);
        o->src2_is_dst = true;
        break;
    case 0x37:                                  /* src0 * K + vsrc1 */
        if (!vop3) {
            set_valux(o, RDNA_X_FMA_F16);
            o->src[2] = o->src[1];
            o->src[1] = 255u;
        }
        break;
    case 0x38:                                  /* src0 * vsrc1 + K */
        if (!vop3) {
            set_valux(o, RDNA_X_FMA_F16);
            o->src[2] = 255u;
        }
        break;
    case 0x39: set_valux(o, RDNA_X_MAX_F16); break;
    case 0x3a: set_valux(o, RDNA_X_MIN_F16); break;
    case 0x3c:
        set_valux(o, RDNA_X_PK_FMAC_F16);
        o->src2_is_dst = true;
        break;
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
    static const struct {
        uint16_t op;
        uint8_t xop;
    } xtab[] = {
        { 0x14c, RDNA_X_FMA_F64 }, { 0x164, RDNA_X_ADD_F64 },
        { 0x165, RDNA_X_MUL_F64 }, { 0x166, RDNA_X_MIN_F64 },
        { 0x167, RDNA_X_MAX_F64 }, { 0x171, RDNA_X_MSAD_U8 },
        { 0x303, RDNA_X_ADD_U16 }, { 0x304, RDNA_X_SUB_U16 },
        { 0x305, RDNA_X_MUL_LO_U16 }, { 0x307, RDNA_X_LSHR_B16 },
        { 0x308, RDNA_X_ASHR_I16 }, { 0x309, RDNA_X_MAX_U16 },
        { 0x30a, RDNA_X_MAX_I16 }, { 0x30b, RDNA_X_MIN_U16 },
        { 0x30c, RDNA_X_MIN_I16 }, { 0x30d, RDNA_X_ADD_I16 },
        { 0x30e, RDNA_X_SUB_I16 }, { 0x314, RDNA_X_LSHL_B16 },
        { 0x340, RDNA_X_MAD_U16 }, { 0x34b, RDNA_X_FMA_F16 },
        { 0x351, RDNA_X_MIN3_F16 }, { 0x352, RDNA_X_MIN3_I16 },
        { 0x353, RDNA_X_MIN3_U16 }, { 0x354, RDNA_X_MAX3_F16 },
        { 0x355, RDNA_X_MAX3_I16 }, { 0x356, RDNA_X_MAX3_U16 },
        { 0x357, RDNA_X_MED3_F16 }, { 0x358, RDNA_X_MED3_I16 },
        { 0x359, RDNA_X_MED3_U16 }, { 0x35e, RDNA_X_MAD_I16 },
        { 0x368, RDNA_X_PKNORM_I16_F32 }, { 0x369, RDNA_X_PKNORM_U16_F32 },
        { 0x36a, RDNA_X_PK_U16_U32 }, { 0x36b, RDNA_X_PK_I16_I32 },
        { 0x377, RDNA_X_PERMLANE16 }, { 0x378, RDNA_X_PERMLANEX16 },
        { 0x14d, RDNA_X_LERP_U8 }, { 0x15a, RDNA_X_SAD_U8 },
        { 0x15b, RDNA_X_SAD_HI_U8 }, { 0x15c, RDNA_X_SAD_U16 },
        { 0x160, RDNA_X_DIV_FIXUP_F64 }, { 0x168, RDNA_X_LDEXP_F64 },
        { 0x16e, RDNA_X_DIV_SCALE_F64 }, { 0x170, RDNA_X_DIV_FMAS_F64 },
        { 0x172, RDNA_X_QSAD_PK_U16_U8 }, { 0x173, RDNA_X_MQSAD_PK_U16_U8 },
        { 0x174, RDNA_X_TRIG_PREOP_F64 }, { 0x175, RDNA_X_MQSAD_U32_U8 },
        { 0x312, RDNA_X_PKNORM_I16_F16 }, { 0x313, RDNA_X_PKNORM_U16_F16 },
        { 0x35f, RDNA_X_DIV_FIXUP_F16 }, { 0x373, RDNA_X_MAD_U32_U16 },
        { 0x375, RDNA_X_MAD_I32_I16 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(xtab); i++) {
        if (xtab[i].op == op) {
            set_valux(o, xtab[i].xop);
            /* VOP3B: VCC or sdst gets "rescaled", which is never here */
            o->writes_carry = op == 0x16eu;
            return;
        }
    }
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
    case 0x4: return RDNA_A_CSUB;
    case 0x5: return RDNA_A_MIN_I;
    case 0x6: return RDNA_A_MIN_U;
    case 0x7: return RDNA_A_MAX_I;
    case 0x8: return RDNA_A_MAX_U;
    case 0x9: return RDNA_A_AND;
    case 0xa: return RDNA_A_OR;
    case 0xb: return RDNA_A_XOR;
    case 0xc: return RDNA_A_INC;
    case 0xd: return RDNA_A_DEC;
    case 0xe: return RDNA_A_FCMPSWAP;
    case 0xf: return RDNA_A_AFMIN;
    case 0x10: return RDNA_A_AFMAX;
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
    } else if (op == 25u || op == 27u) {         /* store_*_d16_hi */
        o->mem_op = RDNA_M_STORE;
        o->count = 1;
        o->elem_bytes = (op == 25u) ? 1 : 2;
        o->d16 = o->d16_hi = true;
    } else if (op >= 32u && op <= 37u) {         /* load_*_d16[_hi] */
        o->mem_op = RDNA_M_LOAD;
        o->count = 1;
        o->elem_bytes = (op < 36u) ? 1 : 2;
        o->sign_ext = op == 34u || op == 35u;
        o->d16 = true;
        o->d16_hi = op & 1u;
    } else if ((op >= 48u && op <= 64u) || (op >= 80u && op <= 96u)) {
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = atomic_alu((op >= 80u) ? op - 80u : op - 48u);
        o->count = (op >= 80u) ? 2 : 1;
        /* there is no 64-bit conditional subtract */
        if (o->alu == RDNA_A_NONE || (op >= 80u && o->alu == RDNA_A_CSUB)) {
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
    } else if (op == 18u || op == 19u) {        /* DS_MIN/MAX_F32 */
        o->mem_op = RDNA_M_ATOMIC;
        o->alu = op == 18u ? RDNA_A_FMIN : RDNA_A_FMAX;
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
    } else if (op == 78u || op == 79u || op == 119u || op == 120u) {
        /* DS_{WRITE,READ}2[ST64]_B64. Adapt AnyKyty 4ee1c6d9
         * MemoryOps.cpp (GPL v2) to this IR's paired dword units.
         * All backends scale these offsets by 4 or 256 bytes. */
        o->mem_op = op < 119u ? RDNA_M_STORE : RDNA_M_LOAD;
        o->count = 2;
        o->ds_two = true;
        o->ds_st64 = op == 79u || op == 120u;
        o->offset *= 2;
        o->offset1 *= 2;
    } else if (op == 0xb0u || op == 0xb1u) {
        /* DS_WRITE/READ_ADDTID_B32: M0[15:0] is the address, not a VGPR. */
        o->mem_op = op == 0xb0u ? RDNA_M_STORE : RDNA_M_LOAD;
        o->add_tid = true;
    } else if (op == 0xdeu || op == 0xfeu) {   /* DS_WRITE/READ_B96 */
        o->mem_op = op == 0xdeu ? RDNA_M_STORE : RDNA_M_LOAD;
        o->count = 3;
    } else if (op == 0xdfu || op == 0xffu) {   /* DS_WRITE/READ_B128 */
        o->mem_op = op == 0xdfu ? RDNA_M_STORE : RDNA_M_LOAD;
        o->count = 4;
    } else {
        o->kind = RDNA_K_INVALID;
    }
}

static void image_part(RdnaImagePart *p, uint32_t slot, bool half,
                       uint32_t k)
{
    p->slot = (uint8_t)(slot + (half ? k / 2u : k));
    p->half = half ? (uint8_t)(1u + (k & 1u)) : 0;
}

void rdna_image_address(const RdnaInsn *in, RdnaImageAddr *a)
{
    /* by DIM, without the fragment index of MSAA */
    static const uint8_t ncoord[8] = { 1, 2, 3, 3, 2, 3, 2, 3 };
    static const uint8_t ngrad[8] = { 1, 2, 3, 2, 1, 2, 2, 2 };
    bool half = in->a16 || in->img_g16;
    uint32_t slot = 0, i, k = 0;

    memset(a, RDNA_IMG_ABSENT, sizeof(*a));
    a->ncoord = 0;
    a->ngrad = 0;
    if (in->mem_op == RDNA_M_RESINFO) {
        image_part(&a->last, 0, in->a16, 0);
        a->ndwords = 1;
        return;
    }
    if (in->img_offset) {
        image_part(&a->offset, slot++, false, 0);
    }
    if (in->lod_mode == RDNA_LOD_BIAS) {
        image_part(&a->bias, slot++, in->a16, 0);
    }
    if (in->img_compare) {
        image_part(&a->zcompare, slot++, false, 0);
    }
    if (in->img_deriv) {
        a->ngrad = ngrad[in->dim];
        for (i = 0; i < a->ngrad; i++) {
            image_part(&a->dh[i], slot, half, i);
        }
        slot += half ? (a->ngrad + 1u) / 2u : a->ngrad;
        for (i = 0; i < a->ngrad; i++) {
            image_part(&a->dv[i], slot, half, i);
        }
        slot += half ? (a->ngrad + 1u) / 2u : a->ngrad;
    }
    a->ncoord = ncoord[in->dim];
    for (i = 0; i < a->ncoord; i++) {
        image_part(&a->coord[i], slot, in->a16, k++);
    }
    /* A fragment index, a mip level (load/store_mip), a LOD or a clamp. */
    if (in->dim >= 6u || in->lod_mode == RDNA_LOD_EXPLICIT || in->img_clamp ||
        ((in->op == 1u || in->op == 9u) && !in->img_sample &&
         !in->img_gather)) {
        image_part(&a->last, slot, in->a16, k++);
    }
    a->ndwords = (uint8_t)(slot + (in->a16 ? (k + 1u) / 2u : k));
}

/*
 * Sample and gather opcodes from 0x20: bits 2:0 the LOD mode (and _cl), bit 3
 * compare, bit 4 offset.
 */
static bool decode_mimg_sample(RdnaInsn *o, uint32_t op)
{
    uint32_t v = op - 32u, mode;

    o->img_gather = op >= 64u && op < 96u;
    o->img_sample = !o->img_gather;
    if (op >= 0x68u && op <= 0x6fu) {       /* _cd: coarse derivatives */
        v = op - 0x68u;
        o->img_deriv = true;
        o->img_clamp = (v & 1u) != 0;
        o->img_compare = (v & 2u) != 0;
        o->img_offset = (v & 4u) != 0;
        return true;
    }
    mode = v & 7u;
    o->img_compare = (v & 8u) != 0;
    o->img_offset = (v & 16u) != 0;
    o->img_deriv = mode == 2u || mode == 3u;
    o->img_clamp = mode == 1u || mode == 3u || mode == 6u;
    o->lod_mode = (mode == 4u) ? RDNA_LOD_EXPLICIT
                  : (mode == 5u || mode == 6u) ? RDNA_LOD_BIAS
                  : (mode == 7u) ? RDNA_LOD_ZERO : RDNA_LOD_NONE;
    /* gather4 has no derivative forms and selects one channel */
    return !o->img_gather ||
           (!o->img_deriv && o->dmask && !(o->dmask & (o->dmask - 1u)));
}

/* 0x0f..0x1f; 0x13 (rsub) is not in GFX10. */
static bool decode_mimg_atomic(RdnaInsn *o, uint32_t op)
{
    o->mem_op = RDNA_M_ATOMIC;
    switch (op) {
    case 0x13:
        return false;
    case 0x1d:
        o->alu = RDNA_A_CMPSWAP;
        break;
    case 0x1e:
        o->alu = RDNA_A_FMIN;
        break;
    case 0x1f:
        o->alu = RDNA_A_FMAX;
        break;
    default:
        o->alu = atomic_alu(op - 0x0fu);
        break;
    }
    return o->alu != RDNA_A_NONE;
}

static void decode_mimg(RdnaInsn *o, uint32_t op)
{
    RdnaImageAddr a;
    bool ok = true;

    if (op == 0xe6u || op == 0xe7u) {
        /*
         * Node (one or two dwords), ray extent, origin, direction, inverse
         * direction.  A16: the last two are six halves.
         */
        o->kind = RDNA_K_BVH;
        o->alu = op & 1u;
        o->naddr = (o->a16 ? 8u : 11u) + o->alu;
        return;
    }
    o->kind = RDNA_K_IMAGE;
    if (op == 0u || op == 1u) {
        o->mem_op = RDNA_M_LOAD;
    } else if (op == 8u || op == 9u) {
        o->mem_op = RDNA_M_STORE;
    } else if (op == 14u) {
        o->mem_op = RDNA_M_RESINFO;
    } else if (op >= 0x0fu && op <= 0x1fu) {
        ok = decode_mimg_atomic(o, op);
    } else if ((op >= 32u && op <= 95u) || (op >= 0x68u && op <= 0x6fu)) {
        o->mem_op = RDNA_M_LOAD;
        ok = decode_mimg_sample(o, op);
    } else if (op == 0xa0u) {
        /*
         * No public table names this one. RE3's pixel shaders use it with the
         * operands of image_sample and set one bit per quad, from bit 8 of an
         * input VGPR, above the border colour index of an inline sampler:
         * presumably an adjustment of the implicit derivatives. Taken as a
         * plain sample, which it must equal where those bits are clear.
         */
        o->mem_op = RDNA_M_LOAD;
        ok = decode_mimg_sample(o, 0x20u);
    } else if (op == 96u) {
        o->mem_op = RDNA_M_LOD;
        o->img_sample = true;
    } else if ((op >= 0xa2u && op <= 0xbbu && (op & 6u) == 2u) ||
               (op >= 0xe8u && op <= 0xefu)) {
        /* the _g16 form of the derivative opcode 0x80 below */
        o->mem_op = RDNA_M_LOAD;
        o->img_g16 = true;
        ok = decode_mimg_sample(o, op - 0x80u) && o->img_deriv;
    } else {
        ok = false;
    }
    if (!ok) {
        o->kind = RDNA_K_INVALID;
        return;
    }
    rdna_image_address(o, &a);
    o->naddr = MIN(a.ndwords, 13u);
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

const char *rdna_enc_name(uint32_t enc)
{
    static const char *const name[] = {
        [RDNA_ENC_SOPP] = "SOPP", [RDNA_ENC_SOPC] = "SOPC",
        [RDNA_ENC_SOP1] = "SOP1", [RDNA_ENC_SOPK] = "SOPK",
        [RDNA_ENC_SOP2] = "SOP2", [RDNA_ENC_SMEM] = "SMEM",
        [RDNA_ENC_VINTERP] = "VINTRP", [RDNA_ENC_VOP1] = "VOP1",
        [RDNA_ENC_VOPC] = "VOPC", [RDNA_ENC_VOP2] = "VOP2",
        [RDNA_ENC_VOP3] = "VOP3", [RDNA_ENC_VOP3P] = "VOP3P",
        [RDNA_ENC_EXP] = "EXP", [RDNA_ENC_MIMG] = "MIMG",
        [RDNA_ENC_MUBUF] = "MUBUF", [RDNA_ENC_MTBUF] = "MTBUF",
        [RDNA_ENC_FLAT] = "FLAT", [RDNA_ENC_DS] = "DS",
    };

    return enc < ARRAY_SIZE(name) && name[enc] ? name[enc] : "?";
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
        case 11:                                /* s_setkill */
            out->kind = (out->simm & 1) ? RDNA_K_ENDPGM : RDNA_K_NOP;
            break;
        case 13:                                /* s_sethalt */
            out->kind = (out->simm & 1) ? RDNA_K_TRAP : RDNA_K_NOP;
            break;
        case 17: case 18:                       /* s_sendmsghalt, s_trap */
            out->kind = RDNA_K_TRAP;
            break;
        case 0: case 3: case 12: case 14: case 15: case 16: case 19:
        case 20: case 21: case 22: case 32: case 33: case 34: case 35:
        case 36: case 37:
        /* s_cbranch_cdbg*: the debug conditions are never set without a
         * debugger, so the branch is never taken.  s_ttracedata_imm. */
        case 23: case 24: case 25: case 26: case 40:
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
        } else if (out->op == 31u || out->op == 32u ||     /* dcache inv/wb */
                   out->op == 38u || out->op == 39u) {     /* s_atc_probe* */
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
        out->img_unrm = (w0 >> 12) & 1u;
        /*
         * TFE and LWE (bits 16, 17) add a status dword that the hardware
         * writes only when a texel is not resident; all are, here.
         */
        out->a16 = (w1 >> 30) & 1u;
        out->d16 = w1 >> 31;
        out->len = 2u + nsa;
        decode_mimg(out, out->op);
        if (nsa && out->naddr > 1u + 4u * nsa) {
            out->kind = RDNA_K_INVALID;     /* NSA with too few registers */
        }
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
            /* OP[7] sits apart from the other bits. */
            out->op = ((w0 >> 18) & 0x7fu) | (((w0 >> 25) & 1u) << 7);
        }
        /* (t)buffer_*_format_*, and buffer_*_format_d16_* at 0x80. */
        if (out->op < 8u || (!typed && out->op >= 0x80u && out->op < 0x88u)) {
            out->formatted = true;
            out->d16 = out->op >= 0x80u;
            out->mem_op = (out->op & 4u) ? RDNA_M_STORE : RDNA_M_LOAD;
            out->count = (uint8_t)((out->op & 3u) + 1u);
        } else if (!typed && (out->op == 0x71u || out->op == 0x72u)) {
            out->kind = RDNA_K_NOP;             /* buffer_gl[01]_inv */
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
        if (out->seg == 2u && (out->op == 0x16u || out->op == 0x17u)) {
            /* global_{load,store}_dword_addtid */
            out->kind = RDNA_K_FLAT;
            out->mem_op = out->op == 0x16u ? RDNA_M_LOAD : RDNA_M_STORE;
            out->count = 1;
            out->elem_bytes = 4;
            out->add_tid = true;
        } else if (out->seg != 3u && decode_mem_op(out, out->op) &&
                   !(out->mem_op == RDNA_M_ATOMIC &&
                     out->alu == RDNA_A_CSUB && out->seg != 2u)) {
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
                out->op == 0x16du || out->op == 0x16eu || out->op == 0x176u ||
                out->op == 0x177u;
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
            out->op_sel = (w0 >> 11) & 0xfu;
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
            if (out->kind == RDNA_K_LANE || out->kind == RDNA_K_VSWAP) {
                out->kind = RDNA_K_INVALID;
            }
        } else if (out->op == 0x342u || out->op == 0x35au) {
            /* v_interp_p1ll_f16, v_interp_p2_f16 */
            out->kind = RDNA_K_INTERP;
            out->alu = out->op == 0x342u ? 3u : 4u;
            out->attr = out->src[0] & 0x3fu;
            out->chan = (out->src[0] >> 6) & 3u;
            /* bit 0: the attribute is in the high half */
            out->op_sel = (out->op_sel & 8u) | ((out->src[0] >> 8) & 1u);
            out->vsrc[0] = out->src[1] & 0xffu;
            out->vsrc[1] = out->src[2] & 0xffu;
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
        if (out->op <= 0x0du) {                 /* packed int16 */
            out->kind = RDNA_K_VALUX;
            out->alu = rdna_vop3p_xop(out->op);
        }
        /* fma/mad_mix* (0x20..0x22) and packed f16 fma..max (0x0e..0x12) */
        if ((out->op >= 0x20u && out->op <= 0x22u) ||
            (out->op >= 0x0eu && out->op <= 0x12u)) {
            out->kind = RDNA_K_VOP3P;
            out->alu = out->op;
        }
        /*
         * Dot products (0x13..0x19), with the default modifiers only: what
         * OP_SEL and NEG mean for them is not confirmed, so those forms are
         * reported as unsupported.
         */
        if (out->op >= 0x13u && out->op <= 0x19u && !out->op_sel &&
            (out->op_sel_hi & 3u) == 3u && !out->neg && !out->neg_hi) {
            out->kind = RDNA_K_VALUX;
            out->alu = rdna_vop3p_xop(out->op);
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

bool rdna_writes_sgpr(const RdnaInsn *in, uint32_t reg)
{
    uint32_t n = in->enc == RDNA_ENC_SMEM ? MAX(1u, in->count) : 2u;

    return (in->enc == RDNA_ENC_SOP1 || in->enc == RDNA_ENC_SOP2 ||
            in->enc == RDNA_ENC_SOPK || in->enc == RDNA_ENC_SMEM) &&
           in->dst <= reg && reg < in->dst + n;
}

uint32_t rdna_program_extent(const uint32_t *code, uint32_t nwords,
                             bool *complete)
{
    uint32_t pc = 0;
    int64_t furthest = 0;
    bool ended = false, own_s6 = false;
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
        if (ins.kind == RDNA_K_CALL || ins.kind == RDNA_K_SUBVLOOP) {
            furthest = MAX(furthest, (int64_t)pc + 1 + ins.simm);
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
        ended |= ins.kind == RDNA_K_ENDPGM;
        own_s6 |= rdna_writes_sgpr(&ins, 6) || rdna_writes_sgpr(&ins, 7);
        /*
         * s_setpc_b64 after the end of the program returns from a function.
         * With s[6:7] as the hardware left it, it ends an LS program: there is
         * the address of the HS program of the same wave.
         */
        if ((ins.kind == RDNA_K_ENDPGM ||
             (ins.kind == RDNA_K_SETPC &&
              (ended || (ins.src[0] == 6u && !own_s6)))) &&
            (int64_t)pc > furthest) {
            *complete = true;
            return pc;
        }
    }
    return pc;
}

/*
 * An NGG program that culls (it has LDS) jumps over the exports of its
 * parameters when no primitive survives. Its group is one vertex and no
 * primitive here, and the rasteriser does what it would have done: RE3's
 * scene had no normals and no texture coordinates (run 497). So a forward
 * branch over nothing but parameter exports, and what computes them, is not
 * taken. EXEC still decides which vertices export.
 */
static void keep_params(RdnaInsn *insns, uint32_t n)
{
    uint32_t i, k;

    for (i = 0; i < n && insns[i].kind != RDNA_K_DS; i++) {
    }
    if (i == n) {
        return;
    }
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        int64_t target = (int64_t)in->pc + 1 + in->simm;
        bool params = false;

        if (in->kind != RDNA_K_BRANCH || in->alu == RDNA_BR_ALWAYS ||
            in->simm <= 0) {
            continue;
        }
        for (k = i + 1u; k < n && insns[k].pc < target; k++) {
            const RdnaInsn *skip = &insns[k];

            if (skip->kind == RDNA_K_EXP && skip->target >= 32u) {
                params = true;
            } else if (skip->kind != RDNA_K_NOP &&
                       skip->kind != RDNA_K_VALU &&
                       skip->kind != RDNA_K_VALUX) {
                break;
            }
        }
        if (params && k < n && insns[k].pc == target) {
            insns[i].kind = RDNA_K_NOP;
        }
    }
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
    keep_params(out_insns, count);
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

static double as_f64(uint64_t u)
{
    double d;

    memcpy(&d, &u, sizeof(d));
    return d;
}

static uint64_t as_u64(double d)
{
    uint64_t u;

    memcpy(&u, &d, sizeof(u));
    return u;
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
    case RDNA_A_MAD_U64:
        r = (uint64_t)a32 * b32 + c;
        f = r < c;                      /* the carry out of the 64-bit add */
        break;
    case RDNA_A_MAD_I64: r = (uint64_t)((int64_t)ia * ib) + c; break;
    case RDNA_A_CMPSWAP: r = ((a & mask) == (c & mask)) ? b : a; break;
    case RDNA_A_INC: r = (a32 >= b32) ? 0 : a32 + 1u; break;
    case RDNA_A_DEC: r = (!a32 || a32 > b32) ? b32 : a32 - 1u; break;
    case RDNA_A_CSUB: r = a32 >= b32 ? a32 - b32 : 0; break;
    case RDNA_A_FCMPSWAP:
        r = (wide ? as_f64(a) == as_f64(c) : fa == fc) ? b : a;
        break;
    case RDNA_A_AFMIN:
    case RDNA_A_AFMAX: {
        /* a NaN on either side leaves the memory value */
        double x = wide ? as_f64(a) : fa, y = wide ? as_f64(b) : fb;

        r = (alu == RDNA_A_AFMIN ? y < x : y > x) ? b : a;
        break;
    }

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

/* ------------------------------------------------- 16-bit and typed ALU */

/*
 * f16 arithmetic keeps denormals and rounds to nearest even.  A NaN input
 * comes out quietened (the first one in source order) and an invented NaN is
 * positive.  rcp, sqrt, rsq, log2, exp2, sin and cos use only add, subtract
 * and multiply on f32, so that rdna_spirv.c computes the same bits.
 */
#define F16_QNAN 0x7e00u

static bool f16_nan(uint32_t h)
{
    return (h & 0x7fffu) > 0x7c00u;
}

static float f16f(uint64_t h)
{
    return rdna_f16_to_f32((uint16_t)h);
}

/* Order of f16 values as integers, with -0 below +0. */
static int f16_key(uint32_t h)
{
    int mag = (int)(h & 0x7fffu);

    return (h & 0x8000u) ? -mag - 1 : mag;
}

/* The exact (or faithful) result `d` with the output modifiers, as f16. */
static uint32_t f16_finish(double d, uint32_t omod, bool clamp)
{
    float f;

    if (isnan(d)) {
        return clamp ? 0 : F16_QNAN;
    }
    d *= omod == 1u ? 2.0 : omod == 2u ? 4.0 : omod == 3u ? 0.5 : 1.0;
    if (clamp) {
        d = d > 0.0 ? MIN(d, 1.0) : 0.0;
    }
    /* round to odd on the way to f32, so that the f16 rounding is the only one */
    f = (float)d;
    if ((double)f != d && !(as_u32(f) & 1u)) {
        f = nextafterf(f, d > (double)f ? INFINITY : -INFINITY);
    }
    return rdna_f32_to_f16(f, false);
}

/* Output modifiers on a value that is already f16. */
static uint32_t f16_omod(uint32_t h, uint32_t omod, bool clamp)
{
    if (!omod && !clamp) {
        return h;
    }
    if (f16_nan(h)) {
        return clamp ? 0 : h;
    }
    return f16_finish(f16f(h), omod, clamp);
}

static uint32_t f16_min(uint32_t a, uint32_t b)
{
    if (f16_nan(a)) {
        return f16_nan(b) ? b | 0x200u : b;
    }
    if (f16_nan(b)) {
        return a;
    }
    return f16_key(a) < f16_key(b) ? a : b;
}

static uint32_t f16_max(uint32_t a, uint32_t b)
{
    if (f16_nan(a)) {
        return f16_nan(b) ? b | 0x200u : b;
    }
    if (f16_nan(b)) {
        return a;
    }
    return f16_key(a) > f16_key(b) ? a : b;
}

static uint32_t f16_med3(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t top;

    if (f16_nan(a) || f16_nan(b) || f16_nan(c)) {
        return f16_min(f16_min(a, b), c);
    }
    top = f16_max(f16_max(a, b), c);
    return top == a ? f16_max(b, c) : top == b ? f16_max(a, c) : f16_max(a, b);
}

/* 1/m for m in [1, 2): a line, then three Newton steps. */
static float poly_recip(float m)
{
    float r = 1.45710678f - 0.5f * m;
    int i;

    for (i = 0; i < 3; i++) {
        r = r * (2.0f - m * r);
    }
    return r;
}

/* 2^e for e in the normal range. */
static float pow2i(int e)
{
    return as_f32((uint32_t)(e + 127) << 23);
}

/* m * 2^e = x (positive, normal), m in [1, 4) and e even. */
static float split_even(float x, int *e)
{
    uint32_t u = as_u32(x);
    int exp = (int)(u >> 23) - 127;
    int odd = exp & 1;

    *e = exp - odd;
    return as_f32((u & 0x7fffffu) | (uint32_t)(127 + odd) << 23);
}

static float poly_rsqrt(float m)
{
    float y = 1.25f - 0.1875f * m;
    int i;

    for (i = 0; i < 5; i++) {
        y = y * (1.5f - (0.5f * m) * (y * y));
    }
    return y;
}

static float poly_sin_turns(float x)
{
    float r = x - rintf(x), t, t2, p;

    if (r > 0.25f) {
        r = 0.5f - r;
    } else if (r < -0.25f) {
        r = -0.5f - r;
    }
    t = r * 6.28318530718f;
    t2 = t * t;
    p = -2.50521084e-8f;
    p = p * t2 + 2.75573192e-6f;
    p = p * t2 - 1.98412698e-4f;
    p = p * t2 + 8.33333333e-3f;
    p = p * t2 - 1.66666667e-1f;
    return t + (t * t2) * p;
}

/* x in (-26, 16). */
static float poly_exp2(float x)
{
    float n = rintf(x);
    float f = (x - n) * 0.693147181f;
    float p = 1.98412698e-4f;

    p = p * f + 1.38888889e-3f;
    p = p * f + 8.33333333e-3f;
    p = p * f + 4.16666667e-2f;
    p = p * f + 1.66666667e-1f;
    p = p * f + 0.5f;
    p = p * f + 1.0f;
    p = p * f + 1.0f;
    return p * pow2i((int)n);
}

/* x positive, finite and normal. */
static float poly_log2(float x)
{
    uint32_t u = as_u32(x);
    int e = (int)(u >> 23) - 127, i;
    float m = as_f32((u & 0x7fffffu) | 0x3f800000u), d, r, s, s2, p;

    if (m > 1.41421354f) {
        m = m * 0.5f;
        e++;
    }
    d = m + 1.0f;
    r = 0.48f;
    for (i = 0; i < 4; i++) {
        r = r * (2.0f - d * r);
    }
    s = (m - 1.0f) * r;
    s2 = s * s;
    p = 0.111111111f;
    p = p * s2 + 0.142857143f;
    p = p * s2 + 0.2f;
    p = p * s2 + 0.333333333f;
    p = p * s2 + 1.0f;
    return (float)e + (s * p) * 2.88539013f;    /* 2 / ln 2 */
}

/* A unary f16 function; `x` is not a NaN. */
static double f16_unary(uint32_t xop, float x)
{
    float a = fabsf(x), m, r;
    int e;

    switch (xop) {
    case RDNA_X_RCP_F16:
        if (a == 0.0f || isinf(a)) {
            r = a == 0.0f ? INFINITY : 0.0f;
        } else {
            e = (int)(as_u32(a) >> 23) - 127;
            m = as_f32((as_u32(a) & 0x7fffffu) | 0x3f800000u);
            r = poly_recip(m) * pow2i(-e);
        }
        return copysignf(r, x);
    case RDNA_X_SQRT_F16:
        if (a == 0.0f) {
            return x;
        }
        if (x < 0.0f) {
            return NAN;
        }
        if (isinf(x)) {
            return x;
        }
        m = split_even(x, &e);
        r = m * poly_rsqrt(m);
        return r * pow2i(e / 2);
    case RDNA_X_RSQ_F16:
        if (a == 0.0f) {
            return copysignf(INFINITY, x);
        }
        if (x < 0.0f) {
            return NAN;
        }
        if (isinf(x)) {
            return 0.0;
        }
        m = split_even(x, &e);
        return poly_rsqrt(m) * pow2i(-e / 2);
    case RDNA_X_LOG_F16:
        if (a == 0.0f) {
            return -INFINITY;
        }
        if (x < 0.0f) {
            return NAN;
        }
        return isinf(x) ? x : poly_log2(x);
    case RDNA_X_EXP_F16:
        if (x >= 16.0f) {
            return INFINITY;
        }
        return x <= -26.0f ? 0.0f : poly_exp2(x);
    case RDNA_X_SIN_F16:
        if (isinf(x)) {
            return NAN;
        }
        return a == 0.0f ? x : poly_sin_turns(x);
    case RDNA_X_COS_F16:
        return isinf(x) ? NAN : poly_sin_turns(x + 0.25f);
    case RDNA_X_FLOOR_F16:
        return copysignf(floorf(x), x);
    case RDNA_X_CEIL_F16:
        return copysignf(ceilf(x), x);
    case RDNA_X_TRUNC_F16:
        return copysignf(truncf(x), x);
    case RDNA_X_RNDNE_F16:
        return copysignf(rintf(x), x);
    default:                                    /* RDNA_X_FRACT_F16 */
        if (isinf(x)) {
            return NAN;
        }
        r = x - floorf(x);
        /* never 1.0: the largest f16 below it */
        return f16_finish(r, 0, false) >= 0x3c00u ? 0.99951171875f : r;
    }
}

/* f32 NaN: quietened, else the invented one. */
static uint32_t f32_nan_of(const uint32_t *s, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if ((s[i] & 0x7fffffffu) > 0x7f800000u) {
            return s[i] | 0x400000u;
        }
    }
    return 0x7fc00000u;
}

static uint32_t snorm16(uint32_t u)
{
    float f = as_f32(u);

    if (isnan(f)) {
        return 0;
    }
    f = f > -1.0f ? MIN(f, 1.0f) : -1.0f;
    return (uint16_t)(int16_t)rintf(f * 32767.0f);
}

static uint32_t unorm16(uint32_t u)
{
    float f = as_f32(u);

    f = f > 0.0f ? MIN(f, 1.0f) : 0.0f;
    return (uint16_t)rintf(f * 65535.0f);
}

static uint32_t sat_u16(int64_t v, bool clamp)
{
    return (uint16_t)(clamp ? MIN(MAX(v, 0), 0xffff) : v);
}

static uint32_t sat_i16(int64_t v, bool clamp)
{
    return (uint16_t)(clamp ? MIN(MAX(v, -0x8000), 0x7fff) : v);
}

#define MED3(a, b, c) MAX(MIN(a, b), MIN(MAX(a, b), c))

/* The sum of absolute differences of four bytes; a masked SAD skips the
 * bytes whose reference (b) is zero. */
static uint32_t sad_u8x4(uint32_t a, uint32_t b, bool masked)
{
    uint32_t sum = 0, i;

    for (i = 0; i < 32u; i += 8u) {
        int x = (a >> i) & 0xffu, y = (b >> i) & 0xffu;

        if (!masked || y) {
            sum += abs(x - y);
        }
    }
    return sum;
}

/* An unsigned 32-bit accumulation, saturated by CLAMP. */
static uint32_t acc_u32(uint64_t sum, bool clamp)
{
    return clamp && sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
}

static uint32_t acc_i32(int64_t sum, bool clamp)
{
    if (clamp) {
        sum = MIN(MAX(sum, INT32_MIN), INT32_MAX);
    }
    return (uint32_t)sum;
}

/* v_dot*: the products of the `bits` wide fields of a and b, added to c. */
static uint32_t dot_int(uint32_t a, uint32_t b, uint32_t c, unsigned bits,
                        bool sign, bool clamp)
{
    int64_t sum = sign ? (int64_t)(int32_t)c : (int64_t)c;
    uint32_t i;

    for (i = 0; i < 32u; i += bits) {
        uint32_t x = (a >> i) & ((1u << bits) - 1u);
        uint32_t y = (b >> i) & ((1u << bits) - 1u);

        sum += sign ? (int64_t)sext(x, bits) * sext(y, bits)
                    : (int64_t)x * y;
    }
    return sign ? acc_i32(sum, clamp) : acc_u32((uint64_t)sum, clamp);
}

/* v_div_fixup_f16, as div_fixup() */
static uint32_t div_fixup_f16(uint32_t q, uint32_t den, uint32_t num)
{
    float d = f16f(den), n = f16f(num);
    uint32_t sign = ((den ^ num) & 0x8000u);

    if (f16_nan(num)) {
        return num;
    }
    if (f16_nan(den)) {
        return den;
    }
    if ((d == 0.0f && n == 0.0f) || (isinf(d) && isinf(n))) {
        return F16_QNAN;
    }
    if (d == 0.0f || isinf(n)) {
        return sign | 0x7c00u;
    }
    if (isinf(d) || n == 0.0f) {
        return sign;
    }
    return sign | (q & 0x7fffu);
}

static uint64_t f64_nan_of(const uint64_t *s, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if ((s[i] & INT64_MAX) > 0x7ff0000000000000ULL) {
            return s[i] | 0x0008000000000000ULL;
        }
    }
    return 0x7ff8000000000000ULL;
}

static uint64_t f64_finish(double d, uint32_t omod, bool clamp)
{
    d *= omod == 1u ? 2.0 : omod == 2u ? 4.0 : omod == 3u ? 0.5 : 1.0;
    if (clamp) {
        d = d > 0.0 ? MIN(d, 1.0) : 0.0;
    }
    return as_u64(d);
}

static uint64_t f64_minmax(uint64_t a, uint64_t b, bool max)
{
    double x = as_f64(a), y = as_f64(b);

    if (isnan(x)) {
        return isnan(y) ? b | 0x0008000000000000ULL : b;
    }
    if (isnan(y)) {
        return a;
    }
    if (x == y) {                       /* -0 is below +0 */
        return (signbit(x) != 0) != max ? a : b;
    }
    return (x < y) != max ? a : b;
}

/* floor(2/pi * 2^1201), most significant word first; the last 15 bits pad. */
static const uint64_t two_over_pi[19] = {
    0xa2f9836e4e441529ULL, 0xfc2757d1f534ddc0ULL, 0xdb6295993c439041ULL,
    0xfe5163abdebbc561ULL, 0xb7246e3a424dd2e0ULL, 0x06492eea09d1921cULL,
    0xfe1deb1cb129a73eULL, 0xe88235f52ebb4484ULL, 0xe99c7026b45f7e41ULL,
    0x3991d639835339f4ULL, 0x9c845f8bbdf9283bULL, 0x1ff897ffde05980fULL,
    0xef2f118b5a0a6d1fULL, 0x6d367ecf27cb09b7ULL, 0x4f463f669e5fea2dULL,
    0x7527bac7ebe5f17bULL, 0x3d0739f78a5292eaULL, 0x6bfb5fb11f8d5d08ULL,
    0x56033046fc7b0000ULL,
};

uint32_t rdna_two_over_pi_word(unsigned i)
{
    return i < 38u ? (uint32_t)(two_over_pi[i / 2u] >> (i & 1u ? 0 : 32)) : 0;
}

/* v_trig_preop_f64: 53 bits of 2/pi picked by a segment and by the exponent */
static uint64_t trig_preop(uint64_t a, uint32_t segment, uint32_t omod,
                           bool clamp)
{
    int exponent = (int)(a >> 52) & 0x7ff;
    int shift = (int)(segment & 31u) * 53;
    int scale, i;
    uint64_t bits = 0;

    if (exponent > 1077) {
        shift += exponent - 1077;
    }
    /* table bits [1200 - shift : 1148 - shift], zeros below bit 0 */
    for (i = shift; i < shift + 53; i++) {
        bits <<= 1;
        if (i < 1201) {
            bits |= (two_over_pi[i / 64] >> (63 - i % 64)) & 1u;
        }
    }
    scale = -53 - shift + (exponent >= 1968 ? 128 : 0);
    if (scale < -1074) {                        /* rounds towards zero */
        bits = scale > -1074 - 64 ? bits >> (-1074 - scale) : 0;
        scale = -1074;
    }
    return f64_finish(ldexp((double)bits, scale), omod, clamp);
}

/* v_div_fixup_f64, as div_fixup() */
static uint64_t div_fixup_f64(uint64_t q, uint64_t den, uint64_t num)
{
    double d = as_f64(den), n = as_f64(num);
    bool neg = signbit(d) != signbit(n);
    uint64_t sign = neg ? 1ULL << 63 : 0;

    if (isnan(n)) {
        return num;
    }
    if (isnan(d)) {
        return den;
    }
    if ((d == 0.0 && n == 0.0) || (isinf(d) && isinf(n))) {
        return 0x7ff8000000000000ULL;
    }
    if (d == 0.0 || isinf(n)) {
        return sign | 0x7ff0000000000000ULL;
    }
    if (isinf(d) || n == 0.0) {
        return sign;
    }
    return sign | (q & INT64_MAX);
}

static uint64_t eval_f64(uint32_t xop, uint64_t a, uint64_t b, uint64_t c,
                         uint32_t omod, bool clamp)
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    uint64_t s[3] = { a, b, c };
    double x = as_f64(a), r;
    int exponent = 0;
    unsigned i;

    /* Operations with their own handling of the special values */
    switch (xop) {
    case RDNA_X_MIN_F64:
    case RDNA_X_MAX_F64:
        r = as_f64(f64_minmax(a, b, xop == RDNA_X_MAX_F64));
        return omod || clamp ? f64_finish(r, omod, clamp) : as_u64(r);
    case RDNA_X_CVT_I32_F64:
        return isnan(x) ? 0 : x >= 2147483647.0 ? 0x7fffffffu :
               x <= -2147483648.0 ? 0x80000000u : (uint32_t)(int32_t)x;
    case RDNA_X_CVT_U32_F64:
        return !(x > 0.0) ? 0 : x >= 4294967295.0 ? 0xffffffffu : (uint32_t)x;
    case RDNA_X_FREXP_EXP_I32_F64:
        if (isfinite(x)) {
            frexp(x, &exponent);
        }
        return (uint32_t)exponent;
    case RDNA_X_FREXP_MANT_F64:
        return isfinite(x) ? f64_finish(frexp(x, &exponent), omod, clamp) : a;
    case RDNA_X_DIV_SCALE_F64:                  /* never rescales */
        return omod || clamp ? f64_finish(x, omod, clamp) : a;
    case RDNA_X_DIV_FIXUP_F64:
        a = div_fixup_f64(a, b, c);
        return omod || clamp ? f64_finish(as_f64(a), omod, clamp) : a;
    case RDNA_X_TRIG_PREOP_F64:
        return trig_preop(a, (uint32_t)b, omod, clamp);
    default:
        break;
    }
    for (i = 0; i < info->nsrc; i++) {
        if (info->src_bits[i] == 64u && isnan(as_f64(s[i]))) {
            return clamp ? 0 : f64_nan_of(s, info->nsrc);
        }
    }
    switch (xop) {
    case RDNA_X_TRUNC_F64: r = trunc(x); break;
    case RDNA_X_CEIL_F64: r = ceil(x); break;
    case RDNA_X_FLOOR_F64: r = floor(x); break;
    case RDNA_X_FRACT_F64:
        r = isinf(x) ? NAN : fmin(x - floor(x), 0x1.fffffffffffffp-1);
        break;
    case RDNA_X_RCP_F64: r = 1.0 / x; break;
    case RDNA_X_RNDNE_F64: r = rint(x); break;
    case RDNA_X_SQRT_F64: r = sqrt(x); break;
    case RDNA_X_RSQ_F64: r = 1.0 / sqrt(x); break;
    case RDNA_X_LDEXP_F64: r = ldexp(x, (int32_t)b); break;
    case RDNA_X_ADD_F64: r = x + as_f64(b); break;
    case RDNA_X_MUL_F64: r = x * as_f64(b); break;
    default: r = fma(x, as_f64(b), as_f64(c)); break;  /* fma, div_fmas */
    }
    if (isnan(r)) {
        return clamp ? 0 : 0x7ff8000000000000ULL;
    }
    return f64_finish(r, omod, clamp);
}

uint64_t rdna_eval_x(uint32_t xop, uint64_t a, uint64_t b, uint64_t c,
                     uint32_t omod, bool clamp)
{
    uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b, c32 = (uint32_t)c;
    uint32_t x = a32 & 0xffffu, y = b32 & 0xffffu, z = c32 & 0xffffu;
    int32_t ix = (int16_t)x, iy = (int16_t)y, iz = (int16_t)z;
    uint32_t r = 0, i;
    float f;

    if (xop >= RDNA_X_ADD_F16 && xop <= RDNA_X_FMA_F16) {
        unsigned n = xop == RDNA_X_FMA_F16 ? 3u : 2u;
        uint32_t s[3] = { x, y, z };
        double d;

        for (i = 0; i < n; i++) {
            if (f16_nan(s[i])) {
                return clamp ? 0 : s[i] | 0x200u;
            }
        }
        d = f16f(x);
        switch (xop) {
        case RDNA_X_ADD_F16: d += f16f(y); break;
        case RDNA_X_SUB_F16: d -= f16f(y); break;
        case RDNA_X_SUBREV_F16: d = f16f(y) - d; break;
        case RDNA_X_MUL_F16: d *= f16f(y); break;
        default: d = d * f16f(y) + f16f(z); break;     /* exact in f64 */
        }
        return f16_finish(d, omod, clamp);
    }
    if (xop >= RDNA_X_RCP_F16 && xop <= RDNA_X_COS_F16) {
        if (f16_nan(x)) {
            return clamp ? 0 : x | 0x200u;
        }
        return f16_finish(f16_unary(xop, f16f(x)), omod, clamp);
    }
    if (xop >= RDNA_X_CVT_F64_I32 && xop <= RDNA_X_COUNT) {
        switch (xop) {
        case RDNA_X_CVT_F64_I32:
            return f64_finish((int32_t)a32, omod, clamp);
        case RDNA_X_CVT_F64_U32:
            return f64_finish(a32, omod, clamp);
        case RDNA_X_CVT_F32_F64:
            return rdna_apply_omod(as_u32((float)as_f64(a)), omod, clamp);
        case RDNA_X_CVT_F64_F32:
            return f64_finish((double)as_f32(a32), omod, clamp);
        default:
            return eval_f64(xop, a, b, c, omod, clamp);
        }
    }

    switch (xop) {
    case RDNA_X_MAX_F16: return f16_omod(f16_max(x, y), omod, clamp);
    case RDNA_X_MIN_F16: return f16_omod(f16_min(x, y), omod, clamp);
    case RDNA_X_MIN3_F16:
        return f16_omod(f16_min(f16_min(x, y), z), omod, clamp);
    case RDNA_X_MAX3_F16:
        return f16_omod(f16_max(f16_max(x, y), z), omod, clamp);
    case RDNA_X_MED3_F16: return f16_omod(f16_med3(x, y, z), omod, clamp);
    case RDNA_X_CVT_F16_U16: return f16_finish(x, omod, clamp);
    case RDNA_X_CVT_F16_I16: return f16_finish(ix, omod, clamp);
    case RDNA_X_CVT_U16_F16:
        f = f16f(x);
        return f > 0.0f ? (uint32_t)MIN(f, 65535.0f) : 0;
    case RDNA_X_CVT_I16_F16:
        f = f16f(x);
        return isnan(f) ? 0 :
               (uint16_t)(int32_t)MIN(MAX(f, -32768.0f), 32767.0f);
    case RDNA_X_CVT_F16_F32:
        if ((a32 & 0x7fffffffu) > 0x7f800000u) {
            return clamp ? 0 : rdna_f32_to_f16(as_f32(a32), false);
        }
        return f16_finish(as_f32(a32), omod, clamp);
    case RDNA_X_CVT_F32_F16:
        r = as_u32(f16f(x));
        if (f16_nan(x)) {
            r |= 0x400000u;
        }
        return rdna_apply_omod(r, omod, clamp);
    case RDNA_X_ADD_U16: return sat_u16((int64_t)x + y, clamp);
    case RDNA_X_SUB_U16: return sat_u16((int64_t)x - y, clamp);
    case RDNA_X_ADD_I16: return sat_i16((int64_t)ix + iy, clamp);
    case RDNA_X_SUB_I16: return sat_i16((int64_t)ix - iy, clamp);
    case RDNA_X_MUL_LO_U16: return (uint16_t)(x * y);
    case RDNA_X_LSHL_B16: return (uint16_t)(y << (x & 15u));
    case RDNA_X_LSHR_B16: return y >> (x & 15u);
    case RDNA_X_ASHR_I16: return (uint16_t)(iy >> (x & 15u));
    case RDNA_X_MAX_U16: return MAX(x, y);
    case RDNA_X_MIN_U16: return MIN(x, y);
    case RDNA_X_MAX_I16: return (uint16_t)MAX(ix, iy);
    case RDNA_X_MIN_I16: return (uint16_t)MIN(ix, iy);
    case RDNA_X_MAD_U16: return sat_u16((int64_t)x * y + z, clamp);
    case RDNA_X_MAD_I16: return sat_i16((int64_t)ix * iy + iz, clamp);
    case RDNA_X_MIN3_U16: return MIN(MIN(x, y), z);
    case RDNA_X_MAX3_U16: return MAX(MAX(x, y), z);
    case RDNA_X_MED3_U16: return MED3(x, y, z);
    case RDNA_X_MIN3_I16: return (uint16_t)MIN(MIN(ix, iy), iz);
    case RDNA_X_MAX3_I16: return (uint16_t)MAX(MAX(ix, iy), iz);
    case RDNA_X_MED3_I16: return (uint16_t)MED3(ix, iy, iz);
    case RDNA_X_LERP_U8:
        for (i = 0; i < 32u; i += 8u) {
            r |= ((((a32 >> i) & 0xffu) + ((b32 >> i) & 0xffu) +
                   ((c32 >> i) & 1u)) >> 1) << i;
        }
        return r;
    case RDNA_X_SAD_U8:
        return acc_u32((uint64_t)sad_u8x4(a32, b32, false) + c32, clamp);
    case RDNA_X_SAD_HI_U8:
        return acc_u32(((uint64_t)sad_u8x4(a32, b32, false) << 16) + c32,
                       clamp);
    case RDNA_X_SAD_U16:
        return acc_u32((uint64_t)c32 + abs((int)x - (int)y) +
                       abs((int)(a32 >> 16) - (int)(b32 >> 16)), clamp);
    case RDNA_X_QSAD_PK_U16_U8:
    case RDNA_X_MQSAD_PK_U16_U8: {
        uint64_t q = 0;

        for (i = 0; i < 4u; i++) {
            uint32_t v = sad_u8x4((uint32_t)(a >> (i * 8u)), b32,
                                  xop == RDNA_X_MQSAD_PK_U16_U8) +
                         (uint32_t)((c >> (i * 16u)) & 0xffffu);

            q |= (uint64_t)(clamp ? MIN(v, 0xffffu) : v & 0xffffu)
                 << (i * 16u);
        }
        return q;
    }
    case RDNA_X_MQSAD_U32_U8:   /* one of four words: a is already shifted */
        return acc_u32((uint64_t)sad_u8x4(a32, b32, true) + c32, clamp);
    case RDNA_X_DOT2_I32_I16: return dot_int(a32, b32, c32, 16, true, clamp);
    case RDNA_X_DOT2_U32_U16: return dot_int(a32, b32, c32, 16, false, clamp);
    case RDNA_X_DOT4_I32_I8:
    case RDNA_X_DOT4C_I32_I8: return dot_int(a32, b32, c32, 8, true, clamp);
    case RDNA_X_DOT4_U32_U8: return dot_int(a32, b32, c32, 8, false, clamp);
    case RDNA_X_DOT8_I32_I4: return dot_int(a32, b32, c32, 4, true, clamp);
    case RDNA_X_DOT8_U32_U4: return dot_int(a32, b32, c32, 4, false, clamp);
    case RDNA_X_SAT_PK_U8_I16:
        return (uint32_t)MIN(MAX((int16_t)x, 0), 255) |
               (uint32_t)MIN(MAX((int16_t)(a32 >> 16), 0), 255) << 8;
    case RDNA_X_CVT_NORM_I16_F16: return snorm16(as_u32(f16f(x)));
    case RDNA_X_CVT_NORM_U16_F16: return unorm16(as_u32(f16f(x)));
    case RDNA_X_PKNORM_I16_F16:
        return snorm16(as_u32(f16f(x))) | snorm16(as_u32(f16f(y))) << 16;
    case RDNA_X_PKNORM_U16_F16:
        return unorm16(as_u32(f16f(x))) | unorm16(as_u32(f16f(y))) << 16;
    case RDNA_X_MAD_U32_U16:
        return acc_u32((uint64_t)x * y + c32, clamp);
    case RDNA_X_MAD_I32_I16:
        return acc_i32((int64_t)ix * iy + (int32_t)c32, clamp);
    case RDNA_X_LDEXP_F16:
        if (f16_nan(x)) {
            return clamp ? 0 : x | 0x200u;
        }
        return f16_finish(ldexp(f16f(x), iy), omod, clamp);
    case RDNA_X_FREXP_MANT_F16:
    case RDNA_X_FREXP_EXP_I16_F16: {
        int exponent = 0;
        bool finite = (x & 0x7c00u) != 0x7c00u;

        f = finite ? frexpf(f16f(x), &exponent) : 0.0f;
        if (xop == RDNA_X_FREXP_EXP_I16_F16) {
            return (uint16_t)exponent;
        }
        return finite ? f16_finish(f, omod, clamp) : x;
    }
    case RDNA_X_DIV_FIXUP_F16:
        return f16_omod(div_fixup_f16(x, y, z), omod, clamp);
    case RDNA_X_DOT2_F32_F16:
    case RDNA_X_DOT2C_F32: {
        float p = f16f(x) * f16f(y), q = f16f(a32 >> 16) * f16f(b32 >> 16);
        float sum = p + q;

        sum = sum + as_f32(c32);
        return isnan(sum) ? 0x7fc00000u
                          : rdna_apply_omod(as_u32(sum), omod, clamp);
    }
    case RDNA_X_PK_FMAC_F16:
        for (i = 0; i < 32u; i += 16u) {
            r |= (uint32_t)rdna_eval_x(RDNA_X_FMA_F16, (a32 >> i) & 0xffffu,
                                       (b32 >> i) & 0xffffu,
                                       (c32 >> i) & 0xffffu, 0, clamp) << i;
        }
        return r;
    case RDNA_X_CVT_OFF_F32_I4:
        f = (float)((int)((a32 & 0xfu) ^ 8u) - 8) * 0.0625f;
        return rdna_apply_omod(as_u32(f), omod, clamp);
    case RDNA_X_PKNORM_I16_F32: return snorm16(a32) | snorm16(b32) << 16;
    case RDNA_X_PKNORM_U16_F32: return unorm16(a32) | unorm16(b32) << 16;
    case RDNA_X_PK_U16_U32:
        return MIN(a32, 0xffffu) | MIN(b32, 0xffffu) << 16;
    case RDNA_X_PK_I16_I32:
        return sat_i16((int32_t)a32, true) |
               sat_i16((int32_t)b32, true) << 16;
    case RDNA_X_MSAD_U8:
        r = c32;
        for (i = 0; i < 32u; i += 8u) {
            int ref = (b32 >> i) & 0xffu;

            if (ref) {
                r += abs((int)((a32 >> i) & 0xffu) - ref);
            }
        }
        return r;
    default:
        return 0;
    }
}

const RdnaXInfo *rdna_xinfo(uint32_t xop)
{
    static const RdnaXInfo un16 = { 1, { 16 }, 16, 1 };
    static const RdnaXInfo bin16 = { 2, { 16, 16 }, 16, 3 };
    static const RdnaXInfo tern16 = { 3, { 16, 16, 16 }, 16, 7 };
    static const RdnaXInfo int1 = { 1, { 16 }, 16, 0 };
    static const RdnaXInfo int2 = { 2, { 16, 16 }, 16, 0 };
    static const RdnaXInfo int3 = { 3, { 16, 16, 16 }, 16, 0 };
    static const RdnaXInfo f16_f32 = { 1, { 32 }, 16, 1 };
    static const RdnaXInfo f32_f16 = { 1, { 16 }, 32, 1 };
    static const RdnaXInfo acc32 = { 3, { 32, 32, 32 }, 32, 0 };
    static const RdnaXInfo off32 = { 1, { 32 }, 32, 0 };
    static const RdnaXInfo norm32 = { 2, { 32, 32 }, 32, 3 };
    static const RdnaXInfo pack32 = { 2, { 32, 32 }, 32, 0 };
    static const RdnaXInfo d_i32 = { 1, { 32 }, 64, 0 };
    static const RdnaXInfo d_f32 = { 1, { 32 }, 64, 1 };
    static const RdnaXInfo f_d = { 1, { 64 }, 32, 1 };
    static const RdnaXInfo d_un = { 1, { 64 }, 64, 1 };
    static const RdnaXInfo d_bin = { 2, { 64, 64 }, 64, 3 };
    static const RdnaXInfo d_tern = { 3, { 64, 64, 64 }, 64, 7 };
    static const RdnaXInfo qsad = { 3, { 64, 32, 64 }, 64, 0 };
    static const RdnaXInfo mqsad32 = { 3, { 64, 32, 32 }, 32, 0 };
    static const RdnaXInfo satpk = { 1, { 32 }, 16, 0 };
    static const RdnaXInfo pknorm16 = { 2, { 16, 16 }, 32, 3 };
    static const RdnaXInfo mad32 = { 3, { 16, 16, 32 }, 32, 0 };
    static const RdnaXInfo ldexp16 = { 2, { 16, 16 }, 16, 1 };
    static const RdnaXInfo d_i = { 2, { 64, 32 }, 64, 1 };

    switch (xop) {
    case RDNA_X_QSAD_PK_U16_U8: case RDNA_X_MQSAD_PK_U16_U8: return &qsad;
    case RDNA_X_MQSAD_U32_U8: return &mqsad32;
    case RDNA_X_LERP_U8: case RDNA_X_SAD_U8: case RDNA_X_SAD_HI_U8:
    case RDNA_X_SAD_U16: case RDNA_X_DOT2_F32_F16: case RDNA_X_DOT2_I32_I16:
    case RDNA_X_DOT2_U32_U16: case RDNA_X_DOT4_I32_I8:
    case RDNA_X_DOT4_U32_U8: case RDNA_X_DOT8_I32_I4:
    case RDNA_X_DOT8_U32_U4: case RDNA_X_DOT4C_I32_I8:
        return &acc32;
    case RDNA_X_SAT_PK_U8_I16: return &satpk;
    case RDNA_X_CVT_NORM_I16_F16: case RDNA_X_CVT_NORM_U16_F16:
    case RDNA_X_FREXP_MANT_F16: case RDNA_X_FREXP_EXP_I16_F16:
        return &un16;
    case RDNA_X_PKNORM_I16_F16: case RDNA_X_PKNORM_U16_F16: return &pknorm16;
    case RDNA_X_MAD_U32_U16: case RDNA_X_MAD_I32_I16: return &mad32;
    case RDNA_X_LDEXP_F16: return &ldexp16;
    case RDNA_X_DIV_FIXUP_F16: return &tern16;
    case RDNA_X_CVT_I32_F64: case RDNA_X_CVT_U32_F64:
    case RDNA_X_FREXP_EXP_I32_F64: return &f_d;
    case RDNA_X_RNDNE_F64: case RDNA_X_SQRT_F64: case RDNA_X_RSQ_F64:
    case RDNA_X_FREXP_MANT_F64: return &d_un;
    case RDNA_X_LDEXP_F64: case RDNA_X_TRIG_PREOP_F64: return &d_i;
    case RDNA_X_DIV_SCALE_F64: case RDNA_X_DIV_FMAS_F64:
    case RDNA_X_DIV_FIXUP_F64: return &d_tern;
    case RDNA_X_ADD_F16: case RDNA_X_SUB_F16: case RDNA_X_SUBREV_F16:
    case RDNA_X_MUL_F16: case RDNA_X_MAX_F16: case RDNA_X_MIN_F16:
        return &bin16;
    case RDNA_X_FMA_F16: case RDNA_X_MIN3_F16: case RDNA_X_MAX3_F16:
    case RDNA_X_MED3_F16:
        return &tern16;
    case RDNA_X_CVT_F16_U16: case RDNA_X_CVT_F16_I16: return &int1;
    case RDNA_X_CVT_U16_F16: case RDNA_X_CVT_I16_F16: return &un16;
    case RDNA_X_CVT_F16_F32: return &f16_f32;
    case RDNA_X_CVT_F32_F16: return &f32_f16;
    case RDNA_X_MAD_U16: case RDNA_X_MAD_I16: case RDNA_X_MIN3_I16:
    case RDNA_X_MIN3_U16: case RDNA_X_MAX3_I16: case RDNA_X_MAX3_U16:
    case RDNA_X_MED3_I16: case RDNA_X_MED3_U16:
        return &int3;
    case RDNA_X_DOT2C_F32: case RDNA_X_PK_FMAC_F16: case RDNA_X_MSAD_U8:
    case RDNA_X_PERMLANE16: case RDNA_X_PERMLANEX16:
        return &acc32;
    case RDNA_X_CVT_OFF_F32_I4: return &off32;
    case RDNA_X_PKNORM_I16_F32: case RDNA_X_PKNORM_U16_F32: return &norm32;
    case RDNA_X_PK_U16_U32: case RDNA_X_PK_I16_I32: return &pack32;
    case RDNA_X_CVT_F64_I32: case RDNA_X_CVT_F64_U32: return &d_i32;
    case RDNA_X_CVT_F64_F32: return &d_f32;
    case RDNA_X_CVT_F32_F64: return &f_d;
    case RDNA_X_TRUNC_F64: case RDNA_X_CEIL_F64: case RDNA_X_FLOOR_F64:
    case RDNA_X_FRACT_F64: case RDNA_X_RCP_F64:
        return &d_un;
    case RDNA_X_ADD_F64: case RDNA_X_MUL_F64: case RDNA_X_MIN_F64:
    case RDNA_X_MAX_F64:
        return &d_bin;
    case RDNA_X_FMA_F64: return &d_tern;
    default:
        return xop >= RDNA_X_RCP_F16 && xop <= RDNA_X_COS_F16 ? &un16 : &int2;
    }
}

uint32_t rdna_vop3p_xop(uint32_t op)
{
    static const uint8_t xop[0x1a] = {
        RDNA_X_MAD_I16, RDNA_X_MUL_LO_U16, RDNA_X_ADD_I16, RDNA_X_SUB_I16,
        RDNA_X_LSHL_B16, RDNA_X_LSHR_B16, RDNA_X_ASHR_I16, RDNA_X_MAX_I16,
        RDNA_X_MIN_I16, RDNA_X_MAD_U16, RDNA_X_ADD_U16, RDNA_X_SUB_U16,
        RDNA_X_MAX_U16, RDNA_X_MIN_U16, RDNA_X_FMA_F16, RDNA_X_ADD_F16,
        RDNA_X_MUL_F16, RDNA_X_MIN_F16, RDNA_X_MAX_F16,
        RDNA_X_DOT2_F32_F16, RDNA_X_DOT2_I32_I16, RDNA_X_DOT2_U32_U16,
        RDNA_X_DOT4_I32_I8, RDNA_X_DOT4_U32_U8, RDNA_X_DOT8_I32_I4,
        RDNA_X_DOT8_U32_U4,
    };

    return op < ARRAY_SIZE(xop) ? xop[op] : RDNA_X_NONE;
}

uint32_t rdna_valu_xop(const RdnaInsn *in)
{
    if (in->kind != RDNA_K_VALU || in->dpp) {
        return RDNA_X_NONE;
    }
    if (in->alu == RDNA_A_F16_F32) {
        return RDNA_X_CVT_F16_F32;
    }
    return in->alu == RDNA_A_F32_F16 ? RDNA_X_CVT_F32_F16 : RDNA_X_NONE;
}

uint32_t rdna_src16(uint32_t code, uint32_t raw, unsigned half)
{
    static const uint16_t fconst[9] = {
        0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400,
        0x3118,
    };

    if (code >= 240u && code <= 248u) {
        raw = fconst[code - 240u];
    }
    return (raw >> (half * 16u)) & 0xffffu;
}

uint32_t rdna_eval_packed(const RdnaInsn *in, uint32_t xop,
                          const uint32_t raw[3])
{
    const RdnaXInfo *info = rdna_xinfo(xop);
    uint32_t out = 0, half, i;

    if (info->dst_bits == 32u) {                /* dot products */
        return (uint32_t)rdna_eval_x(xop, raw[0], raw[1], raw[2], 0,
                                     in->clamp);
    }
    for (half = 0; half < 2u; half++) {
        uint32_t sel = half ? in->op_sel_hi : in->op_sel;
        uint32_t neg = half ? in->neg_hi : in->neg;
        uint32_t s[3] = { 0, 0, 0 };

        for (i = 0; i < info->nsrc; i++) {
            s[i] = rdna_src16(in->src[i], raw[i], (sel >> i) & 1u);
            if (((info->fmods & neg) >> i) & 1u) {
                s[i] ^= 0x8000u;
            }
        }
        out |= (uint32_t)rdna_eval_x(xop, s[0], s[1], s[2], 0, in->clamp)
               << (half * 16u);
    }
    return out;
}

uint32_t rdna_eval_mix(const uint32_t s[3], bool clamp)
{
    float r;
    uint32_t i;

    for (i = 0; i < 3u; i++) {
        if ((s[i] & 0x7fffffffu) > 0x7f800000u) {
            return clamp ? 0 : f32_nan_of(s, 3);
        }
    }
    r = fmaf(as_f32(s[0]), as_f32(s[1]), as_f32(s[2]));
    if (clamp) {
        r = (r > 0.0f) ? MIN(r, 1.0f) : 0.0f;   /* NaN clamps to 0 */
    }
    return isnan(r) ? 0x7fc00000u : as_u32(r);
}

/* ------------------------------------------------------------ compares */

/* v_cmp_class: bit per class of a value with `mbits` of mantissa. */
static bool fclass_bits(uint64_t v, unsigned mbits, unsigned ebits,
                        uint32_t mask)
{
    uint64_t mant = v & ((1ULL << mbits) - 1u);
    uint32_t top = (1u << ebits) - 1u;
    uint32_t exp = (uint32_t)(v >> mbits) & top;
    bool neg = (v >> (mbits + ebits)) & 1u;
    unsigned bit;

    if (exp == top && mant) {
        bit = (mant >> (mbits - 1u)) ? 1u : 0u;
    } else if (exp == top) {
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
        if (type == RDNA_T_F16) {
            return fclass_bits(a & 0xffffu, 10, 5, (uint32_t)b);
        }
        return type == RDNA_T_F64
               ? fclass_bits(a, 52, 11, (uint32_t)b)
               : fclass_bits((uint32_t)a, 23, 8, (uint32_t)b);
    }
    if (type == RDNA_T_F32 || type == RDNA_T_F16 || type == RDNA_T_F64) {
        double x = type == RDNA_T_F64 ? as_f64(a)
                 : type == RDNA_T_F16 ? f16f(a) : as_f32((uint32_t)a);
        double y = type == RDNA_T_F64 ? as_f64(b)
                 : type == RDNA_T_F16 ? f16f(b) : as_f32((uint32_t)b);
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
    if (type == RDNA_T_I16 || type == RDNA_T_U16) {
        a = (uint16_t)a;
        b = (uint16_t)b;
    } else if (type != RDNA_T_U64 && type != RDNA_T_I64) {
        a = (uint32_t)a;
        b = (uint32_t)b;
    }
    if (type == RDNA_T_I16 || type == RDNA_T_I32 || type == RDNA_T_I64) {
        /* order signed values as unsigned */
        uint64_t sign = 1ULL << (type == RDNA_T_I16 ? 15 :
                                 type == RDNA_T_I32 ? 31 : 63);
        a ^= sign;
        b ^= sign;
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

/* What rdna_format_unpack() makes of each value of a component `n` bits wide.
 * RE3 draws some hundred small vertex buffers a frame, 40 ms one by one. */
static const uint32_t *component_table(unsigned num, unsigned n)
{
    static uint32_t *table[8][17];
    RdnaFormat f = { .bytes = 4, .ncomp = 1, .bits = { n }, .num = num };
    uint32_t i, out[4], *t;

    if (!table[num][n]) {
        t = g_new(uint32_t, 1u << n);
        for (i = 0; i < 1u << n; i++) {
            uint8_t raw[4];

            stl_le_p(raw, i);
            rdna_format_unpack(&f, raw, out);
            t[i] = out[0];
        }
        table[num][n] = t;
    }
    return table[num][n];
}

void rdna_format_rows(RdnaRows *r, const RdnaFormat *f, const uint8_t sel[4])
{
    unsigned i, off = 0;

    *r = (RdnaRows) { .fmt = *f };
    memcpy(r->sel, sel, 4);
    for (i = 0; i < f->ncomp; i++) {
        unsigned n = f->bits[i], num = f->num;

        /* Alpha is linear. */
        if (num == RDNA_NUM_SRGB && i == 3u) {
            num = RDNA_NUM_UNORM;
        }
        if (n == 32u && (num == RDNA_NUM_UINT || num == RDNA_NUM_SINT ||
                         num == RDNA_NUM_FLOAT)) {
            r->mask[i] = UINT32_MAX;
        } else if (n && n <= 16u && num < 8u && off % 32u + n <= 32u) {
            r->mask[i] = (1u << n) - 1u;
            r->table[i] = component_table(num, n);
        } else {
            r->slow = true;
        }
        r->shift[i] = off;
        off += n;
    }
}

void rdna_format_unpack_rows(const RdnaRows *r, const uint8_t *src,
                             size_t stride, uint32_t n, uint8_t *out)
{
    const RdnaFormat *f = &r->fmt;
    bool integer = f->num == RDNA_NUM_UINT || f->num == RDNA_NUM_SINT;
    uint32_t one = integer ? 1u : as_u32(1.0f), row, i;
    /* DST_SEL: 0, 1, two that are reserved, then the components. */
    uint32_t v[8] = { 0, one, 0, 0, 0, 0, 0, one };

    for (row = 0; row < n; row++, src += stride, out += 16) {
        if (r->slow) {
            rdna_format_unpack(f, src, v + 4);
        } else {
            uint32_t w[4] = { 0 };

            switch (f->bytes) {
            case 4: memcpy(w, src, 4); break;
            case 8: memcpy(w, src, 8); break;
            case 12: memcpy(w, src, 12); break;
            case 16: memcpy(w, src, 16); break;
            default: memcpy(w, src, f->bytes); break;
            }
            for (i = 0; i < f->ncomp; i++) {
                uint32_t u = le32_to_cpu(w[r->shift[i] / 32u]) >>
                             (r->shift[i] % 32u) & r->mask[i];

                v[4u + i] = r->table[i] ? r->table[i][u] : u;
            }
        }
        for (i = 0; i < 4u; i++) {
            stl_le_p(out + i * 4u, v[r->sel[i] & 7u]);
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

/* ------------------------------------------------- draws that hide it all */

static bool writes_exec(const RdnaInsn *in)
{
    return in->saveexec || in->cmpx || in->kind == RDNA_K_WREXEC ||
           in->kind == RDNA_K_VCMPX || rdna_writes_sgpr(in, 126) ||
           rdna_writes_sgpr(in, 127);
}

/* Control flow that neither function below follows. */
static bool leaves_the_line(const RdnaInsn *in)
{
    return in->kind == RDNA_K_INVALID || in->kind == RDNA_K_SWAPPC ||
           in->kind == RDNA_K_CALL || in->kind == RDNA_K_SETPC ||
           in->kind == RDNA_K_SUBVLOOP || in->kind == RDNA_K_TRAP ||
           in->kind == RDNA_K_SMOVREL;
}

static bool vertex_position(const RdnaInsn *insns, uint32_t n, uint32_t reg,
                            uint32_t vertex, float pos[4])
{
    uint32_t v[256], i, k;
    bool known[256] = { false }, body = false, have = false;

    v[reg] = vertex;
    known[reg] = true;
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        uint64_t src[3] = { 0, 0, 0 }, val = 0;
        bool ok = true, fin;
        int flag = -1;

        if (in->kind == RDNA_K_ENDPGM) {
            return have;
        }
        /* The first writes of EXEC choose between primitives and vertices. */
        if (leaves_the_line(in) || in->kind == RDNA_K_BRANCH ||
            (writes_exec(in) && body)) {
            return false;
        }
        if (in->kind == RDNA_K_EXP) {
            if (in->target != 12u) {
                continue;
            }
            if (have || in->compr || in->en != 0xfu) {
                return false;
            }
            for (k = 0; k < 4u; k++) {
                if (!known[in->vsrc[k] & 255u]) {
                    return false;
                }
                pos[k] = as_f32(v[in->vsrc[k] & 255u]);
            }
            have = body = true;
            continue;
        }
        if (in->kind == RDNA_K_NOP || in->kind == RDNA_K_SALU ||
            in->kind == RDNA_K_SCMP || in->kind == RDNA_K_SMEM ||
            in->kind == RDNA_K_BARRIER || in->kind == RDNA_K_WREXEC) {
            continue;
        }
        if (in->kind != RDNA_K_VALU) {
            return false;
        }
        body = true;
        fin = rdna_alu_float_in(in->alu);
        ok = !in->dpp && !in->sdwa && !in->dst_wide && !in->src_wide &&
             !in->reads_cin && !in->writes_carry && in->nsrc <= 3u &&
             !in->op_sel && !rdna_valu_xop(in);
        for (k = 0; ok && k < in->nsrc; k++) {
            uint32_t s = in->src[k], c = 0;

            ok = s >= 256u ? s < 512u && known[s - 256u]
                           : rdna_const_operand(s, in->lit, &c);
            if (ok) {
                c = s >= 256u ? v[s - 256u] : c;
                src[k] = fin || in->alu == RDNA_A_MOV
                         ? rdna_apply_fmod(c, (in->abs >> k) & 1u,
                                           (in->neg >> k) & 1u) : c;
            }
        }
        if (ok && in->src2_is_dst) {
            ok = known[in->dst & 255u];
            src[2] = ok ? v[in->dst & 255u] : 0;
        }
        ok = ok && rdna_eval_alu(in->alu, false, src[0], src[1], src[2], 0,
                                 &val, &flag);
        if (ok && rdna_alu_float_out(in->alu)) {
            val = rdna_apply_omod((uint32_t)val, in->omod, in->clamp);
        }
        v[in->dst & 255u] = (uint32_t)val;
        known[in->dst & 255u] = ok;
        if (in->dst_wide) {
            known[(in->dst + 1u) & 255u] = false;
        }
    }
    return false;
}

bool rdna_vertex_covers(const RdnaInsn *insns, uint32_t n, uint32_t reg)
{
    float p[3][4];
    unsigned i, c, plus = 0, minus = 0;

    for (i = 0; i < 3u; i++) {
        if (!vertex_position(insns, n, reg, i, p[i]) || p[i][3] != 1.0f ||
            p[i][2] != p[0][2] || !(p[i][2] >= 0.0f && p[i][2] <= 1.0f)) {
            return false;
        }
    }
    /* No corner of the viewport on the outer side of an edge. */
    for (i = 0; i < 3u; i++) {
        const float *a = p[i], *b = p[(i + 1u) % 3u];

        for (c = 0; c < 4u; c++) {
            float x = c & 1u ? 1.0f : -1.0f, y = c & 2u ? 1.0f : -1.0f;
            float side = (b[0] - a[0]) * (y - a[1]) -
                         (b[1] - a[1]) * (x - a[0]);

            if (!(fabsf(side) < 1e6f)) {
                return false;
            }
            plus += side > 0.0f;
            minus += side < 0.0f;
        }
    }
    return !(plus && minus) && (plus || minus);
}

/* What holds at one place of a pixel program, on every way to it. */
typedef struct PixelState {
    bool reached, exec;         /* EXEC has all the pixels of the start */
    bool done;                  /* an export with DONE had them all */
    uint32_t mrt;               /* targets that got them all */
    uint8_t held[128];          /* the SGPR has that half of such a mask: 1, 2 */
} PixelState;

static void pixel_meet(PixelState *to, const PixelState *from)
{
    unsigned i;

    if (!to->reached) {
        *to = *from;
        to->reached = true;
        return;
    }
    to->exec &= from->exec;
    to->done &= from->done;
    to->mrt &= from->mrt;
    for (i = 0; i < 128u; i++) {
        to->held[i] = to->held[i] == from->held[i] ? to->held[i] : 0;
    }
}

static bool holds_pixels(const PixelState *s, uint32_t reg)
{
    return reg == 126u ? s->exec
                       : reg < 126u && s->held[reg] == 1u &&
                         s->held[reg + 1u] == 2u;
}

uint32_t rdna_pixel_overwrites(const RdnaInsn *insns, uint32_t n)
{
    g_autofree PixelState *at = NULL;   /* where a branch leads */
    PixelState s = { .reached = true, .exec = true }, all = { 0 };
    uint32_t i, k, nbranch = 0;

    for (i = 0; i < n; i++) {
        nbranch += insns[i].kind == RDNA_K_BRANCH;
        if (leaves_the_line(&insns[i])) {
            return 0;
        }
    }
    if (nbranch > 256u || n > 8192u) {
        return 0;
    }
    if (nbranch) {
        at = g_new0(PixelState, n);
    }
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        bool exec_was = s.exec, wide;

        if (at && at[i].reached) {
            if (s.reached) {
                pixel_meet(&at[i], &s);
            }
            s = at[i];
        }
        if (!s.reached) {
            continue;
        }
        exec_was = s.exec;
        if (in->kind == RDNA_K_ENDPGM) {
            pixel_meet(&all, &s);
            s.reached = false;
            continue;
        }
        if (in->kind == RDNA_K_BRANCH) {
            int64_t target = (int64_t)in->pc + 1 + in->simm;

            for (k = i + 1u; k < n && insns[k].pc != target; k++) {
            }
            if (k == n) {
                return 0;               /* backwards */
            }
            /* No pixel left to run is not a pixel dropped. */
            pixel_meet(&at[k], &s);
            if (in->alu == RDNA_BR_ALWAYS) {
                s.reached = false;
            }
            continue;
        }
        if (in->kind == RDNA_K_EXP) {
            if (s.exec) {
                s.mrt |= in->target < 8u && in->en ? 1u << in->target : 0;
                s.done |= in->done;
            }
            continue;
        }
        /* Moves of whole masks; WQM only adds pixels. */
        wide = in->enc == RDNA_ENC_SOP1 && in->dst_wide;
        if (in->kind == RDNA_K_SALU && wide && !in->saveexec &&
            (in->alu == RDNA_A_MOV || in->alu == RDNA_A_WQM)) {
            bool full = holds_pixels(&s, in->src[0]);

            if (in->dst == 126u) {
                s.exec = full;
            } else if (in->dst < 126u) {
                s.held[in->dst] = full ? 1 : 0;
                s.held[in->dst + 1u] = full ? 2 : 0;
            }
            continue;
        }
        if (writes_exec(in)) {
            s.exec = false;
        }
        for (k = 0; k < 126u; k++) {
            if (s.held[k] && rdna_writes_sgpr(in, k)) {
                s.held[k] = 0;
            }
        }
        /* Lane masks, and lanes read into a scalar register */
        if (in->kind != RDNA_K_SALU && in->kind != RDNA_K_SCMP &&
            in->kind != RDNA_K_SMEM && in->kind != RDNA_K_NOP) {
            if (in->writes_carry || in->kind == RDNA_K_VCMP ||
                in->kind == RDNA_K_VCMPX) {
                for (k = 0; k < 2u; k++) {
                    if (in->sdst + k < 128u) {
                        s.held[in->sdst + k] = 0;
                    }
                }
            }
            if (in->kind == RDNA_K_LANE && in->dst < 128u) {
                s.held[in->dst] = 0;
            }
        }
        /* s_*_saveexec_b64: the old mask is kept in dst */
        if (in->saveexec && in->dst_wide && in->dst < 126u) {
            s.held[in->dst] = exec_was ? 1 : 0;
            s.held[in->dst + 1u] = exec_was ? 2 : 0;
        }
    }
    return all.reached && all.done ? all.mrt : 0;
}
