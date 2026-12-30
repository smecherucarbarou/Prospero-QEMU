/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_ACV_FAST_H
#define PROSPERO_ACV_FAST_H

#include "qemu/bswap.h"
#include "acv_wave.h"
#include "rdna_ir.h"

/* Scalar operands, shared with acv_vec.c. */
uint32_t acv_rd_scalar(const AcvCore *c, uint32_t code, uint32_t lit);
void acv_wr_scalar(AcvCore *c, uint32_t code, uint32_t v);

/* Where a DPP instruction reads its first source; does not depend on data. */
typedef struct AcvDpp {
    uint32_t from[ACV_LANES];   /* source lane */
    uint32_t keep[ACV_LANES];   /* 0: the lane reads 0 */
    uint32_t enabled;           /* lanes that are written */
    uint8_t abs, neg;           /* modifiers from the DPP dword, by source */
} AcvDpp;

void acv_dpp_init(const RdnaInsn *in, AcvDpp *dpp);

typedef struct AcvOp AcvOp;
typedef void AcvFn(AcvCore *c, const AcvOp *o);

/* An instruction of a wave, decoded. */
struct AcvOp {
    const uint8_t *imem;        /* whose; NULL: empty */
    uint32_t pc, code_gen;      /* checked against memory at this generation */
    uint32_t len;               /* dwords */
    AcvFn *fn;                  /* NULL: acv_slow_vector() */
    /* for acv_fast.c */
    uint8_t plain;              /* bit i: source i is register reg[i] as it is */
    bool post;                  /* output modifiers */
    uint32_t enabled;
    uint32_t reg[3], and[3], xor[3];
    AcvDpp dpp;
    RdnaInsn in;
    uint32_t w[5];
};

/* From o->in and o->dpp; NULL: acv_vec.c must run it, one lane at a time. */
AcvFn *acv_fast_function(AcvOp *o);

/* The decoded vector instruction at pc if it is known to be up to date. */
extern AcvOp acv_ops[];
#define ACV_OPS 8192u

static inline const AcvOp *acv_known_op(const AcvCore *c, uint32_t pc)
{
    const AcvOp *o = &acv_ops[(pc / 4) % ACV_OPS];

    return o->pc == pc && o->imem == c->imem && o->code_gen == c->code_gen &&
           o->fn ? o : NULL;
}

/* One lane at a time (acv_vec.c); false: not implemented. */
bool acv_slow_vector(AcvCore *c, const RdnaInsn *in);

#endif
