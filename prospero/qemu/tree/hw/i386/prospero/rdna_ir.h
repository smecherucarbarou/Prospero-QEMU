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
    /* VOP3P: per-source half selects and the second negate field */
    uint8_t op_sel, op_sel_hi, neg_hi;
    /* memory instructions */
    uint8_t mem_op;       /* RdnaMemOp */
    uint8_t count;        /* dwords, or components when formatted */
    uint8_t elem_bytes;   /* 1, 2 or 4 */
    bool sign_ext;
    bool formatted;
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
    /* image */
    uint8_t dim, dmask, lod_mode;
    bool img_sample, img_gather, img_compare, img_offset, img_deriv;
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

/*
 * Length in dwords of the program starting at code[0]: an end-of-program
 * instruction only terminates once no earlier branch targets lie beyond it.
 * *complete is false when more code must be fetched (or decoding failed).
 */
uint32_t rdna_program_extent(const uint32_t *code, uint32_t nwords,
                             bool *complete);

int rdna_decode_program(const uint32_t *code, uint32_t nwords,
                        RdnaInsn *out_insns, uint32_t max_insns,
                        char *err, size_t err_len);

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
uint16_t rdna_f32_to_f16(float f, bool round_to_zero);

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
void rdna_format_pack(const RdnaFormat *f, const uint32_t in[4],
                      uint8_t *dst);

#endif
