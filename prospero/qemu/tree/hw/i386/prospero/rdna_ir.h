/*
 * Shared RDNA/GFX10 instruction decoder, normalised intermediate
 * representation, pure ALU/compare semantics and data-format conversion.
 *
 * Both the software interpreter (gpu_shader.c) and the SPIR-V translator
 * (rdna_spirv.c) consume this IR, so there is exactly one copy of the opcode
 * tables. Opcode numbers follow the public AMD RDNA 2 ISA reference.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_RDNA_IR_H
#define PROSPERO_RDNA_IR_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum RdnaEnc {
    RDNA_ENC_INVALID = 0,
    RDNA_ENC_SOPP,
    RDNA_ENC_SOPC,
    RDNA_ENC_SOP1,
    RDNA_ENC_SOPK,
    RDNA_ENC_SOP2,
    RDNA_ENC_SMEM,
    RDNA_ENC_VINTERP,
    RDNA_ENC_VOP1,
    RDNA_ENC_VOPC,
    RDNA_ENC_VOP2,
    RDNA_ENC_VOP3,
    RDNA_ENC_VOP3P,
    RDNA_ENC_EXP,
    RDNA_ENC_MIMG,
    RDNA_ENC_MUBUF,
    RDNA_ENC_MTBUF,
    RDNA_ENC_FLAT,
    RDNA_ENC_DS,
} RdnaEnc;

/* Semantic class of an instruction. RDNA_K_INVALID means "not implemented". */
typedef enum RdnaKind {
    RDNA_K_INVALID = 0,
    RDNA_K_NOP,
    RDNA_K_ENDPGM,
    RDNA_K_BRANCH,      /* alu = RdnaBranch */
    RDNA_K_BARRIER,
    RDNA_K_SALU,        /* alu = RdnaAlu, scalar destination */
    RDNA_K_SCMP,        /* alu = RdnaCmp, writes SCC */
    RDNA_K_VALU,        /* alu = RdnaAlu, per-lane */
    RDNA_K_VCMP,        /* alu = RdnaCmp, writes a lane mask */
    RDNA_K_LANE,        /* alu = RdnaLaneOp */
    RDNA_K_GETPC,       /* s_getpc_b64 */
    RDNA_K_SMEM,
    RDNA_K_BUFFER,      /* MUBUF / MTBUF */
    RDNA_K_IMAGE,       /* MIMG */
    RDNA_K_FLAT,        /* FLAT / GLOBAL / SCRATCH */
    RDNA_K_DS,          /* LDS / GDS */
    RDNA_K_EXP,
    RDNA_K_INTERP,
    RDNA_K_VOP3P,       /* alu = VOP3P opcode; f16 mix and packed float */
    RDNA_K_SWAPPC,      /* s_swappc_b64, indirect branch with link */
    /*
     * Kinds below are apart from VALU and VCMP so that the audio
     * co-processor, which shares this decoder, keeps refusing them.
     */
    RDNA_K_VALUX,       /* alu = RdnaXop; lanes of 16 bits when VOP3P */
    RDNA_K_VCMPX,       /* 16 and 64-bit vector compares */
    RDNA_K_CALL,        /* s_call_b64: relative branch with link */
    RDNA_K_SETPC,       /* s_setpc_b64 */
    RDNA_K_SUBVLOOP,    /* s_subvector_loop_begin (alu 0) / _end (alu 1) */
    RDNA_K_TRAP,        /* s_trap, s_sethalt 1, s_sendmsghalt: the wave stops */
    RDNA_K_SMOVREL,     /* s_movrel*: alu is an RdnaScalarRel */
    RDNA_K_WREXEC,      /* EXEC = alu(src0, EXEC), also written to sdst */
    RDNA_K_VSWAP,       /* v_swap_b32 (alu 0), v_swaprel_b32 (alu 1) */
    RDNA_K_BVH,         /* image_bvh_intersect_ray, _bvh64_ (alu 1) */
} RdnaKind;

typedef enum RdnaBranch {
    RDNA_BR_ALWAYS = 0,
    RDNA_BR_SCC0,
    RDNA_BR_SCC1,
    RDNA_BR_VCCZ,
    RDNA_BR_VCCNZ,
    RDNA_BR_EXECZ,
    RDNA_BR_EXECNZ,
} RdnaBranch;

/* Which side of s_movrel* M0 indexes. */
typedef enum RdnaScalarRel {
    RDNA_SREL_SOURCE = 0,       /* s_movrels */
    RDNA_SREL_DEST,             /* s_movreld */
    RDNA_SREL_BOTH_2,           /* s_movrelsd_2: separate M0 fields */
} RdnaScalarRel;

typedef enum RdnaLaneOp {
    RDNA_LANE_READFIRST = 0,
    RDNA_LANE_READ,
    RDNA_LANE_WRITE,
    RDNA_LANE_MBCNT_LO,
    RDNA_LANE_MBCNT_HI,
    /* indexed VGPR moves, per lane; see rdna_movrel() */
    RDNA_LANE_MOVRELD,
    RDNA_LANE_MOVRELS,
    RDNA_LANE_MOVRELSD,
    RDNA_LANE_MOVRELSD_2,
} RdnaLaneOp;

/* Typed vector ALU: 16-bit, packed and 64-bit float operations. */
typedef enum RdnaXop {
    RDNA_X_NONE = 0,
    RDNA_X_ADD_F16, RDNA_X_SUB_F16, RDNA_X_SUBREV_F16, RDNA_X_MUL_F16,
    RDNA_X_FMA_F16, RDNA_X_MAX_F16, RDNA_X_MIN_F16, RDNA_X_MIN3_F16,
    RDNA_X_MAX3_F16, RDNA_X_MED3_F16,
    RDNA_X_RCP_F16, RDNA_X_SQRT_F16, RDNA_X_RSQ_F16, RDNA_X_LOG_F16,
    RDNA_X_EXP_F16, RDNA_X_FLOOR_F16, RDNA_X_CEIL_F16, RDNA_X_TRUNC_F16,
    RDNA_X_RNDNE_F16, RDNA_X_FRACT_F16, RDNA_X_SIN_F16, RDNA_X_COS_F16,
    RDNA_X_CVT_F16_U16, RDNA_X_CVT_F16_I16, RDNA_X_CVT_U16_F16,
    RDNA_X_CVT_I16_F16, RDNA_X_CVT_F16_F32, RDNA_X_CVT_F32_F16,
    RDNA_X_ADD_U16, RDNA_X_SUB_U16, RDNA_X_ADD_I16, RDNA_X_SUB_I16,
    RDNA_X_MUL_LO_U16,
    /* shifts take the amount first */
    RDNA_X_LSHL_B16, RDNA_X_LSHR_B16, RDNA_X_ASHR_I16,
    RDNA_X_MAX_U16, RDNA_X_MAX_I16, RDNA_X_MIN_U16, RDNA_X_MIN_I16,
    RDNA_X_MAD_U16, RDNA_X_MAD_I16, RDNA_X_MIN3_I16, RDNA_X_MIN3_U16,
    RDNA_X_MAX3_I16, RDNA_X_MAX3_U16, RDNA_X_MED3_I16, RDNA_X_MED3_U16,
    /* 32-bit results */
    RDNA_X_DOT2C_F32, RDNA_X_PK_FMAC_F16, RDNA_X_CVT_OFF_F32_I4,
    RDNA_X_PKNORM_I16_F32, RDNA_X_PKNORM_U16_F32, RDNA_X_PK_U16_U32,
    RDNA_X_PK_I16_I32, RDNA_X_MSAD_U8,
    RDNA_X_PERMLANE16, RDNA_X_PERMLANEX16,
    RDNA_X_LERP_U8, RDNA_X_SAD_U8, RDNA_X_SAD_HI_U8, RDNA_X_SAD_U16,
    RDNA_X_QSAD_PK_U16_U8, RDNA_X_MQSAD_PK_U16_U8, RDNA_X_MQSAD_U32_U8,
    /* dot products (VOP3P; DOT4C is VOP2's) */
    RDNA_X_DOT2_F32_F16, RDNA_X_DOT2_I32_I16, RDNA_X_DOT2_U32_U16,
    RDNA_X_DOT4_I32_I8, RDNA_X_DOT4_U32_U8, RDNA_X_DOT8_I32_I4,
    RDNA_X_DOT8_U32_U4, RDNA_X_DOT4C_I32_I8,
    RDNA_X_SAT_PK_U8_I16, RDNA_X_CVT_NORM_I16_F16, RDNA_X_CVT_NORM_U16_F16,
    RDNA_X_PKNORM_I16_F16, RDNA_X_PKNORM_U16_F16,
    RDNA_X_MAD_U32_U16, RDNA_X_MAD_I32_I16,
    RDNA_X_LDEXP_F16, RDNA_X_FREXP_MANT_F16, RDNA_X_FREXP_EXP_I16_F16,
    RDNA_X_DIV_FIXUP_F16,
    /* 64-bit float */
    RDNA_X_CVT_F64_I32, RDNA_X_CVT_F64_U32, RDNA_X_CVT_F32_F64,
    RDNA_X_CVT_F64_F32, RDNA_X_TRUNC_F64, RDNA_X_CEIL_F64,
    RDNA_X_FLOOR_F64, RDNA_X_FRACT_F64, RDNA_X_RCP_F64, RDNA_X_ADD_F64,
    RDNA_X_MUL_F64, RDNA_X_MIN_F64, RDNA_X_MAX_F64, RDNA_X_FMA_F64,
    RDNA_X_CVT_I32_F64, RDNA_X_CVT_U32_F64, RDNA_X_RNDNE_F64,
    RDNA_X_SQRT_F64, RDNA_X_RSQ_F64, RDNA_X_FREXP_EXP_I32_F64,
    RDNA_X_FREXP_MANT_F64, RDNA_X_LDEXP_F64, RDNA_X_DIV_SCALE_F64,
    RDNA_X_DIV_FMAS_F64, RDNA_X_DIV_FIXUP_F64, RDNA_X_TRIG_PREOP_F64,
    RDNA_X_COUNT,
} RdnaXop;

typedef struct RdnaXInfo {
    uint8_t nsrc;
    uint8_t src_bits[3];    /* 16, 32 or 64 */
    uint8_t dst_bits;
    uint8_t fmods;          /* sources that take abs and neg */
} RdnaXInfo;

typedef enum RdnaAlu {
    RDNA_A_NONE = 0,
    /* integer unary */
    RDNA_A_MOV, RDNA_A_NOT, RDNA_A_BREV, RDNA_A_BCNT0, RDNA_A_BCNT1,
    RDNA_A_FF0, RDNA_A_FF1, RDNA_A_FFBH_U, RDNA_A_FFBH_I, RDNA_A_SEXT8,
    RDNA_A_SEXT16, RDNA_A_ABS_I, RDNA_A_WQM, RDNA_A_BITSET0, RDNA_A_BITSET1,
    RDNA_A_QUADMASK, RDNA_A_BITREPLICATE,
    /* integer binary */
    RDNA_A_ADD, RDNA_A_SUB, RDNA_A_ADD_I, RDNA_A_SUB_I, RDNA_A_ADDC,
    RDNA_A_SUBB, RDNA_A_RSUB, RDNA_A_MIN_I, RDNA_A_MIN_U, RDNA_A_MAX_I,
    RDNA_A_MAX_U, RDNA_A_CSELECT, RDNA_A_CMOV, RDNA_A_CNDMASK,
    RDNA_A_AND, RDNA_A_OR, RDNA_A_XOR, RDNA_A_ANDN2, RDNA_A_ORN2,
    RDNA_A_ANDN1, RDNA_A_ORN1, RDNA_A_NAND, RDNA_A_NOR, RDNA_A_XNOR,
    RDNA_A_LSHL, RDNA_A_LSHR, RDNA_A_ASHR, RDNA_A_BFM, RDNA_A_MUL_LO,
    RDNA_A_MUL_HI_U, RDNA_A_MUL_HI_I, RDNA_A_ABSDIFF, RDNA_A_PACK_LL,
    RDNA_A_PACK_LH, RDNA_A_PACK_HH, RDNA_A_SBFE_U, RDNA_A_SBFE_I,
    RDNA_A_BCNT_ADD,
    /* integer ternary / misc */
    RDNA_A_LSHL_ADD, RDNA_A_ADD_LSHL, RDNA_A_XAD, RDNA_A_ADD3,
    RDNA_A_LSHL_OR, RDNA_A_AND_OR, RDNA_A_OR3, RDNA_A_XOR3,
    RDNA_A_BFE_U, RDNA_A_BFE_I, RDNA_A_BFI, RDNA_A_ALIGNBIT,
    RDNA_A_ALIGNBYTE, RDNA_A_PERM, RDNA_A_SAD_U32,
    RDNA_A_MUL_U24, RDNA_A_MUL_I24, RDNA_A_MULHI_U24, RDNA_A_MULHI_I24,
    RDNA_A_MAD_U24, RDNA_A_MAD_I24, RDNA_A_MIN3_I, RDNA_A_MIN3_U,
    RDNA_A_MAX3_I, RDNA_A_MAX3_U, RDNA_A_MED3_I, RDNA_A_MED3_U,
    RDNA_A_MAD_U64, RDNA_A_MAD_I64,
    /* atomics (a = memory value, b = source, c = compare) */
    RDNA_A_SWAP, RDNA_A_CMPSWAP, RDNA_A_INC, RDNA_A_DEC,
    RDNA_A_CSUB,        /* a - b, or 0 when b is larger */
    RDNA_A_FCMPSWAP, RDNA_A_AFMIN, RDNA_A_AFMAX,   /* on the float values */
    /* float (everything from FADD on takes float inputs) */
    RDNA_A_FADD, RDNA_A_FSUB, RDNA_A_FMUL, RDNA_A_FMUL_LEGACY, RDNA_A_FMIN,
    RDNA_A_FMAX, RDNA_A_FMA, RDNA_A_FMA_LEGACY, RDNA_A_FMIN3, RDNA_A_FMAX3,
    RDNA_A_FMED3, RDNA_A_FRACT, RDNA_A_TRUNC, RDNA_A_CEIL, RDNA_A_RNDNE,
    RDNA_A_FLOOR, RDNA_A_EXP2, RDNA_A_LOG2, RDNA_A_RCP, RDNA_A_RSQ,
    RDNA_A_SQRT, RDNA_A_SIN, RDNA_A_COS, RDNA_A_LDEXP, RDNA_A_DIV_FIXUP,
    RDNA_A_CUBEID, RDNA_A_CUBESC, RDNA_A_CUBETC, RDNA_A_CUBEMA,
    RDNA_A_FREXP_MANT,
    RDNA_A_DIV_SCALE, RDNA_A_DIV_FMAS, RDNA_A_U32_F32, RDNA_A_I32_F32,
    RDNA_A_RPI_I32, RDNA_A_FLR_I32, RDNA_A_FREXP_EXP, RDNA_A_F16_F32, RDNA_A_PKRTZ_F16,
    RDNA_A_PACK_B32_F16, RDNA_A_PACK_U8_F32,
    /* integer inputs, float output */
    RDNA_A_F32_I32, RDNA_A_F32_U32, RDNA_A_F32_F16, RDNA_A_F32_UB0,
    RDNA_A_F32_UB1, RDNA_A_F32_UB2, RDNA_A_F32_UB3,
    RDNA_A_COUNT,
} RdnaAlu;

/* Order of the first 16 entries matches the VOPC float predicate field. */
typedef enum RdnaCmp {
    RDNA_C_F = 0, RDNA_C_LT, RDNA_C_EQ, RDNA_C_LE, RDNA_C_GT, RDNA_C_LG,
    RDNA_C_GE, RDNA_C_O, RDNA_C_U, RDNA_C_NGE, RDNA_C_NLG, RDNA_C_NGT,
    RDNA_C_NLE, RDNA_C_NEQ, RDNA_C_NLT, RDNA_C_TRU,
    RDNA_C_BITCMP0, RDNA_C_BITCMP1, RDNA_C_CLASS,
} RdnaCmp;

typedef enum RdnaType {
    RDNA_T_F32 = 0,
    RDNA_T_I32,
    RDNA_T_U32,
    RDNA_T_U64,
    RDNA_T_F16,
    RDNA_T_I16,
    RDNA_T_U16,
    RDNA_T_F64,
    RDNA_T_I64,
} RdnaType;

typedef enum RdnaMemOp {
    RDNA_M_LOAD = 0,
    RDNA_M_STORE,
    RDNA_M_ATOMIC,
    RDNA_M_TIME,        /* s_memtime / s_memrealtime */
    RDNA_M_RESINFO,     /* image_get_resinfo */
    RDNA_M_LOD,         /* image_get_lod */
} RdnaMemOp;

typedef enum RdnaLodMode {
    RDNA_LOD_NONE = 0,  /* implicit */
    RDNA_LOD_BIAS,
    RDNA_LOD_EXPLICIT,
    RDNA_LOD_ZERO,
} RdnaLodMode;

typedef struct RdnaInsn {
    RdnaEnc enc;
    RdnaKind kind;
    uint32_t op;          /* raw hardware opcode within the encoding */
    uint32_t alu;         /* RdnaAlu / RdnaCmp / RdnaBranch / RdnaLaneOp */
    uint32_t pc;          /* dword index from shader base */
    uint32_t len;         /* instruction length in dwords */
    uint32_t w[5];        /* raw instruction dwords */
    uint32_t dst;         /* SGPR operand code or VGPR number */
    uint32_t sdst;        /* lane-mask destination (carry / compare) */
    uint32_t src[3];      /* 9-bit source operand codes (256+ = VGPR) */
    uint32_t nsrc;
    uint32_t lit;
    bool has_lit;
    int32_t simm;
    /* ALU properties */
    uint8_t abs, neg, omod;
    bool clamp;
    bool dst_wide;        /* 64-bit destination */
    uint8_t src_wide;     /* bit n: source n is 64-bit */
    bool writes_scc;
    bool writes_carry;    /* VALU: writes a lane mask to sdst */
    bool reads_cin;       /* consumes SCC or the lane mask in src[2] */
    bool src2_is_dst;     /* MAC/FMAC/CMOV/BITSET: third input is old dst */
    bool saveexec;
    bool cmpx;
    uint8_t cmp_type;     /* RdnaType */
    /* SDWA sub-dword selects */
    bool sdwa;
    uint8_t dst_sel, dst_unused, src_sel[2];
    bool sext[2];
    bool dpp;
    /*
     * VOP3P: per-source half selects and the second negate field.  VOP3:
     * op_sel bits 0..2 select source halves, bit 3 the destination half.
     */
    uint8_t op_sel, op_sel_hi, neg_hi;
    /* memory instructions */
    uint8_t mem_op;       /* RdnaMemOp */
    uint8_t count;        /* dwords, or components when formatted */
    uint8_t elem_bytes;   /* 1, 2 or 4 */
    bool sign_ext;
    bool formatted;
    bool d16;             /* 16-bit data, two components per VGPR */
    bool d16_hi;          /* D16 sub-dword access of the high register half */
    bool add_tid;         /* global_*, ds_*_addtid: lane * 4 joins the address */
    bool a16;             /* MIMG: 16-bit address components, two per VGPR */
    bool offen, idxen, glc, gds;
    bool buffer_rsrc;     /* SMEM: s_buffer_load */
    uint32_t vaddr, vdata, vdst, data1;
    uint32_t srsrc, ssamp, sbase, saddr;
    uint32_t soffset;     /* operand code */
    int32_t offset;
    uint32_t offset1;     /* DS second offset */
    bool ds_two, ds_st64;
    uint32_t format;      /* MTBUF unified format */
    uint32_t seg;         /* FLAT segment */
    /*
     * image.  Atomics have RDNA_M_ATOMIC and `alu`; 0x1d (fcmpswap) is
     * RDNA_A_CMPSWAP and compares as float.
     */
    uint8_t dim, dmask, lod_mode;
    bool img_sample, img_gather, img_compare, img_offset, img_deriv;
    bool img_clamp;       /* _cl: the last address is a minimum LOD */
    bool img_g16;         /* 16-bit derivatives (opcodes 0x80 above _d) */
    bool img_unrm;        /* coordinates in texels */
    uint8_t addr_reg[13];
    uint32_t naddr;
    /* export / interpolation */
    uint32_t target;
    uint8_t en;
    bool compr, done, vm;
    uint32_t vsrc[4];
    uint32_t attr, chan;
} RdnaInsn;

/*
 * The largest program of the 13.20 firmware has 33011 dwords; Home draws with
 * one of 8450 (libScePsm).
 */
#define PROSPERO_MAX_SHADER_DWORDS 65536u

bool rdna_decode_insn(const uint32_t *code, uint32_t nwords, uint32_t pc,
                      RdnaInsn *out, char *err, size_t err_len);

/* The encoding family's name ("VOP1", "MIMG", ...), for messages. */
const char *rdna_enc_name(uint32_t enc);

/* ----------------------------------------------------- image addresses */

#define RDNA_IMG_ABSENT 0xffu

/* One component of a MIMG address: addr_reg[slot], whole or one half. */
typedef struct RdnaImagePart {
    uint8_t slot;       /* RDNA_IMG_ABSENT when the instruction has none */
    uint8_t half;       /* 0: the dword; 1: bits 15:0; 2: bits 31:16 */
} RdnaImagePart;

/*
 * The address of a MIMG instruction in the order of the RDNA2 ISA manual
 * (8.2.5): offset, bias, depth compare, derivatives (all d/dh, then all d/dv),
 * coordinates, and the LOD, LOD clamp, mip level or fragment index.
 *
 * A16 packs two components to a VGPR; offset and compare value stay 32-bit and
 * the bias is a half in the low bits of its own VGPR.  With A16 or a G16
 * opcode each derivative direction is packed on its own, so 1D has a dword per
 * direction and 3D two.  (Sources differ: LLVM packs derivatives only for G16
 * opcodes; the ISA manual and KytyPS5 ImageOps.cpp pack them under A16 too.)
 */
typedef struct RdnaImageAddr {
    RdnaImagePart offset, bias, zcompare, dh[3], dv[3], coord[3], last;
    uint8_t ncoord;     /* coordinates, the slice or cube face included */
    uint8_t ngrad;      /* axes with derivatives */
    uint8_t ndwords;
} RdnaImageAddr;

void rdna_image_address(const RdnaInsn *in, RdnaImageAddr *out);

/*
 * Length in dwords of the program starting at code[0]: an end-of-program
 * instruction only terminates once no earlier branch targets lie beyond it.
 * *complete is false when more code must be fetched (or decoding failed).
 */
uint32_t rdna_program_extent(const uint32_t *code, uint32_t nwords,
                             bool *complete);

/* A scalar ALU or memory instruction that writes SGPR `reg` (or may do so). */
bool rdna_writes_sgpr(const RdnaInsn *in, uint32_t reg);

int rdna_decode_program(const uint32_t *code, uint32_t nwords,
                        RdnaInsn *out_insns, uint32_t max_insns,
                        char *err, size_t err_len);

/*
 * Whether vertices 0, 1 and 2, whose number is in VGPR `reg`, make a triangle
 * that covers the whole viewport, with W 1 and one Z in [0,1], whatever the
 * registers and memory hold. False when the program does not show it.
 */
bool rdna_vertex_covers(const RdnaInsn *insns, uint32_t n, uint32_t reg);

/*
 * The colour targets that a pixel program writes for every pixel it starts
 * with, on every way through it; 0 if it may drop a pixel or has a loop.
 */
uint32_t rdna_pixel_overwrites(const RdnaInsn *insns, uint32_t n);

/* Value of an inline constant or literal operand code; false if not one. */
bool rdna_const_operand(uint32_t code, uint32_t lit, uint32_t *val);

/*
 * Pure semantics. `wide` is the operation width: true when the destination or
 * the first source is 64-bit. *flag receives the carry/SCC result where it is
 * not simply "result != 0", else -1. Returns false if unimplemented.
 */
bool rdna_eval_alu(uint32_t alu, bool wide, uint64_t a, uint64_t b,
                   uint64_t c, uint32_t cin, uint64_t *val, int *flag);
bool rdna_eval_cmp(uint32_t cmp, uint32_t type, uint64_t a, uint64_t b);
bool rdna_alu_float_in(uint32_t alu);
bool rdna_alu_float_out(uint32_t alu);
uint32_t rdna_apply_fmod(uint32_t v, bool abs, bool neg);
uint32_t rdna_apply_omod(uint32_t v, uint32_t omod, bool clamp);
/* DPP16/DPP8 (src0 0xfa/0xe9/0xea; control dword in w[1]): the source
 * lane for `lane`, or false when the lane is not written; *zero for an
 * out-of-row source with bound_ctrl. rdna_dpp_mods: DPP16 src abs/neg. */
bool rdna_dpp_lane(const RdnaInsn *in, unsigned lane, unsigned *src, bool *zero);
uint32_t rdna_dpp_mods(const RdnaInsn *in, unsigned i, bool abs_not_neg);

float rdna_f16_to_f32(uint16_t h);
/* A NaN stays a NaN: quietened, with the payload bits that fit. */
uint16_t rdna_f32_to_f16(float f, bool round_to_zero);

/* -------------------------------------------- 16-bit and packed semantics */

const RdnaXInfo *rdna_xinfo(uint32_t xop);
/* The lane operation of a VOP3P packed opcode (0x00..0x12), or NONE. */
uint32_t rdna_vop3p_xop(uint32_t op);
/*
 * The VALUX operation of a f16/f32 conversion that needs half selects or
 * source modifiers, or NONE when the plain VALU form covers it.
 */
uint32_t rdna_valu_xop(const RdnaInsn *in);
/*
 * One half of a 16-bit source: `raw` is the register or constant that
 * operand `code` reads.  Float inline constants are f16 in the low half.
 */
uint32_t rdna_src16(uint32_t code, uint32_t raw, unsigned half);
/* Word `i` (most significant first) of 2/pi, as v_trig_preop_f64 reads it. */
uint32_t rdna_two_over_pi_word(unsigned i);
/* Sources are already selected and have abs and neg applied. */
uint64_t rdna_eval_x(uint32_t xop, uint64_t a, uint64_t b, uint64_t c,
                     uint32_t omod, bool clamp);
/* A VOP3P packed instruction: both halves of the destination. */
uint32_t rdna_eval_packed(const RdnaInsn *in, uint32_t xop,
                          const uint32_t raw[3]);
/* v_fma_mix*: f32 sources after selection and modifiers, f32 result. */
uint32_t rdna_eval_mix(const uint32_t s[3], bool clamp);

/* ------------------------------------------------------------- formats */

typedef enum RdnaNumType {
    RDNA_NUM_UNORM = 0,
    RDNA_NUM_SNORM,
    RDNA_NUM_USCALED,
    RDNA_NUM_SSCALED,
    RDNA_NUM_UINT,
    RDNA_NUM_SINT,
    RDNA_NUM_FLOAT,
    RDNA_NUM_SRGB,
} RdnaNumType;

typedef struct RdnaFormat {
    uint8_t bytes;      /* element size */
    uint8_t ncomp;
    uint8_t bits[4];    /* component widths, least significant first */
    uint8_t num;        /* RdnaNumType */
} RdnaFormat;

/* GFX10 unified BUF/IMG format number (V# / T# / MTBUF). */
bool rdna_format_from_unified(uint32_t fmt, RdnaFormat *out);
/* CB_COLOR_INFO.FORMAT + NUMBER_TYPE. */
bool rdna_format_from_cb(uint32_t cb_format, uint32_t number_type,
                         RdnaFormat *out);
/* Memory element <-> four 32-bit register values (0,0,0,1 for absent). */
void rdna_format_unpack(const RdnaFormat *f, const uint8_t *src,
                        uint32_t out[4]);
/*
 * The same for `n` elements, `stride` bytes apart, each to four dwords in
 * destination order (DST_SEL_X to _W, 0 to 7). rdna_format_rows() must have
 * been called for the format first, by one thread; then any may unpack.
 */
typedef struct RdnaRows {
    RdnaFormat fmt;
    uint8_t sel[4];
    bool slow;
    const uint32_t *table[4];   /* of each component, NULL: as it is */
    uint8_t shift[4];
    uint32_t mask[4];
} RdnaRows;
void rdna_format_rows(RdnaRows *r, const RdnaFormat *f, const uint8_t sel[4]);
void rdna_format_unpack_rows(const RdnaRows *r, const uint8_t *src,
                             size_t stride, uint32_t n, uint8_t *out);
void rdna_format_pack(const RdnaFormat *f, const uint32_t in[4],
                      uint8_t *dst);

/*
 * SPI_PS_INPUT_CNTL with FLAT_SHADE and bit 5 of OFFSET: the parameter is not
 * interpolated, and V_INTERP_MOV_F32 reads what the three vertices exported
 * (selector 2 is the first, 0 the second and 1 the third).
 */
static inline bool rdna_param_per_vertex(uint32_t cntl)
{
    return (cntl & 0x420u) == 0x420u;
}

#endif
