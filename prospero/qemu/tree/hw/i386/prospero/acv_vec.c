/*
 * Prospero ACV wave interpreter: vector instructions (wave32).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Decoding and per-lane ALU/compare semantics come from the shared RDNA
 * decoder (rdna_ir.c), the same tables the GPU shader interpreter and the
 * SPIR-V translator use; the lane loops follow gpu_shader.c's exec_valu,
 * exec_vcmp, exec_lane, exec_vop3p and exec_ds, adapted to the ACV wave
 * state (wave32, 1024 VGPRs, per-wave LDS). v_permlane16/x16 and
 * v_mad_u32_u16, which the ACM's audio program uses, are implemented here
 * from the RDNA ISA description. Anything else is reported unimplemented.
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "acv_wave.h"
#include "rdna_ir.h"
#include "acv_fast.h"

uint32_t acv_rd_scalar(const AcvCore *c, uint32_t code, uint32_t lit)
{
    uint32_t v = 0;

    if (code <= ACV_SRC_VCC_HI || code == ACV_SRC_M0 ||
        code == ACV_SRC_EXEC_LO || code == ACV_SRC_EXEC_HI) {
        return c->s[code];
    }
    switch (code) {
    case 251: return !c->s[ACV_SRC_VCC_LO];
    case 252: return !c->s[ACV_SRC_EXEC_LO];
    case 253: return c->scc;
    default:
        rdna_const_operand(code, lit, &v);
        return v;
    }
}

static uint64_t rd_scalar64(const AcvCore *c, uint32_t code, uint32_t lit)
{
    uint32_t v;

    if (code < ACV_SRC_M0 && code + 1 < ACV_SGPRS) {
        return c->s[code] | ((uint64_t)c->s[code + 1] << 32);
    }
    v = acv_rd_scalar(c, code, lit);
    return (code >= 193u && code <= 208u) ? (uint64_t)(int64_t)(int32_t)v : v;
}

void acv_wr_scalar(AcvCore *c, uint32_t code, uint32_t v)
{
    if (code <= ACV_SRC_VCC_HI || code == ACV_SRC_M0 ||
        code == ACV_SRC_EXEC_LO || code == ACV_SRC_EXEC_HI) {
        c->s[code] = v;
    }
}

static uint32_t rd_lane(const AcvCore *c, uint32_t code, uint32_t lit,
                        unsigned lane)
{
    return code >= 256u ? c->v[code - 256u][lane] : acv_rd_scalar(c, code, lit);
}

static uint64_t rd_lane64(const AcvCore *c, uint32_t code, uint32_t lit,
                          unsigned lane)
{
    if (code >= 256u) {
        uint32_t r = code - 256u;
        return c->v[r][lane] | ((uint64_t)c->v[(r + 1) % ACV_VGPRS][lane] << 32);
    }
    return rd_scalar64(c, code, lit);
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

static uint32_t sdwa_merge(uint32_t old, uint32_t v, uint32_t sel, uint32_t unused)
{
    unsigned width = (sel <= 3u) ? 8u : 16u;
    unsigned shift = (sel <= 3u) ? sel * 8u : (sel - 4u) * 16u;
    uint32_t mask, field;

    if (sel >= 6u) {
        return v;
    }
    mask = ((1u << width) - 1u) << shift;
    field = (v << shift) & mask;
    if (unused == 2u) {
        return (old & ~mask) | field;
    }
    if (unused == 1u && ((v >> (width - 1u)) & 1u) && shift + width < 32u) {
        field |= ~0u << (shift + width);
    }
    return field;
}

static bool exec_valu(AcvCore *c, const RdnaInsn *in)
{
    bool fin = rdna_alu_float_in(in->alu), fout = rdna_alu_float_out(in->alu);
    bool wide = in->dst_wide || (in->src_wide & 1u);
    uint32_t exec = c->s[ACV_SRC_EXEC_LO];
    uint32_t cin = in->reads_cin ? acv_rd_scalar(c, in->src[2], in->lit) : 0;
    uint32_t carry = 0;
    uint32_t src0[ACV_LANES];       /* DPP reads other lanes: before any write */

    if (in->dst + (in->dst_wide ? 1 : 0) >= ACV_VGPRS ||
        (in->dpp && (in->src_wide & 1u))) {
        return false;
    }
    for (unsigned lane = 0; in->dpp && lane < ACV_LANES; lane++) {
        src0[lane] = rd_lane(c, in->src[0], in->lit, lane);
    }
    for (unsigned lane = 0; lane < ACV_LANES; lane++) {
        uint64_t src[3] = { 0, 0, 0 }, val = 0;
        int flag = -1;
        unsigned sl = lane;
        bool zero = false;

        if (!((exec >> lane) & 1u)) {
            continue;
        }
        if (in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
            continue;
        }
        for (unsigned i = 0; i < in->nsrc && i < 3u; i++) {
            if (in->src_wide & (1u << i)) {
                src[i] = rd_lane64(c, in->src[i], in->lit, lane);
                continue;
            }
            src[i] = (i == 0 && in->dpp) ? (zero ? 0 : src0[sl])
                                         : rd_lane(c, in->src[i], in->lit, lane);
            if (in->sdwa && i < 2u) {
                src[i] = sdwa_select((uint32_t)src[i], in->src_sel[i], in->sext[i]);
            }
            if (fin || in->alu == RDNA_A_CNDMASK || in->alu == RDNA_A_MOV) {
                src[i] = rdna_apply_fmod((uint32_t)src[i],
                                         ((in->abs >> i) & 1u) | rdna_dpp_mods(in, i, true),
                                         ((in->neg >> i) & 1u) | rdna_dpp_mods(in, i, false));
            }
        }
        if (in->src2_is_dst) {
            src[2] = c->v[in->dst][lane];
        }
        if (!rdna_eval_alu(in->alu, wide, src[0], src[1], src[2],
                           (cin >> lane) & 1u, &val, &flag)) {
            return false;
        }
        if (fout) {
            val = rdna_apply_omod((uint32_t)val, in->omod, in->clamp);
        }
        if (in->sdwa) {
            val = sdwa_merge(c->v[in->dst][lane], (uint32_t)val, in->dst_sel,
                             in->dst_unused);
        }
        c->v[in->dst][lane] = (uint32_t)val;
        if (in->dst_wide) {
            c->v[in->dst + 1][lane] = (uint32_t)(val >> 32);
        }
        if (flag > 0) {
            carry |= 1u << lane;
        }
    }
    if (in->writes_carry) {
        acv_wr_scalar(c, in->sdst, carry);
    }
    return true;
}

static bool exec_vcmp(AcvCore *c, const RdnaInsn *in)
{
    uint32_t exec = c->s[ACV_SRC_EXEC_LO], result = 0;

    for (unsigned lane = 0; lane < ACV_LANES; lane++) {
        uint32_t src[2];

        if (!((exec >> lane) & 1u)) {
            continue;
        }
        for (unsigned i = 0; i < 2u; i++) {
            unsigned sl = lane;
            bool zero = false;

            if (i == 0 && in->dpp && !rdna_dpp_lane(in, lane, &sl, &zero)) {
                zero = true;
            }
            src[i] = (i == 0 && in->dpp) ? (zero ? 0 : rd_lane(c, in->src[0], in->lit, sl))
                                         : rd_lane(c, in->src[i], in->lit, lane);
            if (in->sdwa) {
                src[i] = sdwa_select(src[i], in->src_sel[i], in->sext[i]);
            }
            if (in->cmp_type == RDNA_T_F32 && !(in->alu == RDNA_C_CLASS && i == 1u)) {
                src[i] = rdna_apply_fmod(src[i], (in->abs >> i) & 1u,
                                         (in->neg >> i) & 1u);
            }
        }
        if (rdna_eval_cmp(in->alu, in->cmp_type, src[0], src[1])) {
            result |= 1u << lane;
        }
    }
    if (in->cmpx) {
        c->s[ACV_SRC_EXEC_LO] = result;
    } else {
        acv_wr_scalar(c, in->sdst, result);
    }
    return true;
}

static bool exec_lane(AcvCore *c, const RdnaInsn *in)
{
    uint32_t exec = c->s[ACV_SRC_EXEC_LO], lane;

    switch (in->alu) {
    case RDNA_LANE_READFIRST:
        lane = exec ? ctz32(exec) : 0;
        acv_wr_scalar(c, in->dst, rd_lane(c, in->src[0], in->lit, lane));
        return true;
    case RDNA_LANE_READ:
        lane = acv_rd_scalar(c, in->src[1], in->lit) & (ACV_LANES - 1);
        acv_wr_scalar(c, in->dst, rd_lane(c, in->src[0], in->lit, lane));
        return true;
    case RDNA_LANE_WRITE:
        lane = acv_rd_scalar(c, in->src[1], in->lit) & (ACV_LANES - 1);
        c->v[in->dst][lane] = acv_rd_scalar(c, in->src[0], in->lit);
        return true;
    case RDNA_LANE_MBCNT_LO:
    case RDNA_LANE_MBCNT_HI:
        break;
    default:
        return false;
    }
    for (lane = 0; lane < ACV_LANES; lane++) {      /* mbcnt_lo / mbcnt_hi */
        uint32_t m, below;

        if (!((exec >> lane) & 1u)) {
            continue;
        }
        m = rd_lane(c, in->src[0], in->lit, lane);
        below = in->alu == RDNA_LANE_MBCNT_LO ? lane : 0;
        m &= below ? (1u << below) - 1u : 0;
        c->v[in->dst][lane] = ctpop32(m) + rd_lane(c, in->src[1], in->lit, lane);
    }
    return true;
}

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

static bool exec_vop3p(AcvCore *c, const RdnaInsn *in)
{
    uint32_t exec = c->s[ACV_SRC_EXEC_LO];

    for (unsigned lane = 0; lane < ACV_LANES; lane++) {
        uint32_t raw[3], result = 0;

        if (!((exec >> lane) & 1u)) {
            continue;
        }
        for (unsigned i = 0; i < 3u; i++) {
            raw[i] = rd_lane(c, in->src[i], in->lit, lane);
        }
        if (in->alu >= 0x20u) {
            float s[3], r;

            for (unsigned i = 0; i < 3u; i++) {
                s[i] = ((in->op_sel_hi >> i) & 1u)
                       ? rdna_f16_to_f32((uint16_t)(raw[i] >> (((in->op_sel >> i) & 1u) * 16u)))
                       : as_f32(raw[i]);
                if ((in->neg_hi >> i) & 1u) {
                    s[i] = fabsf(s[i]);
                }
                if ((in->neg >> i) & 1u) {
                    s[i] = -s[i];
                }
            }
            r = fmaf(s[0], s[1], s[2]);
            if (in->clamp) {
                r = r > 0.0f ? MIN(r, 1.0f) : 0.0f;
            }
            if (in->alu == 0x20u) {
                c->v[in->dst][lane] = as_u32(r);
            } else {
                uint32_t shift = in->alu == 0x22u ? 16u : 0u;

                c->v[in->dst][lane] = (c->v[in->dst][lane] & ~(0xffffu << shift)) |
                                      ((uint32_t)rdna_f32_to_f16(r, false) << shift);
            }
            continue;
        }
        if (in->alu < 0x0e || in->alu > 0x12) {
            return false;
        }
        for (unsigned half = 0; half < 2u; half++) {
            uint32_t sel = half ? in->op_sel_hi : in->op_sel;
            uint32_t neg = half ? in->neg_hi : in->neg;
            float s[3], r;

            for (unsigned i = 0; i < 3u; i++) {
                s[i] = rdna_f16_to_f32((uint16_t)(raw[i] >> (((sel >> i) & 1u) * 16u)));
                if ((neg >> i) & 1u) {
                    s[i] = -s[i];
                }
            }
            switch (in->alu) {
            case 0x0e: r = fmaf(s[0], s[1], s[2]); break;
            case 0x0f: r = s[0] + s[1]; break;
            case 0x10: r = s[0] * s[1]; break;
            case 0x11: r = fminf(s[0], s[1]); break;
            default:   r = fmaxf(s[0], s[1]); break;
            }
            if (in->clamp) {
                r = r > 0.0f ? MIN(r, 1.0f) : 0.0f;
            }
            result |= (uint32_t)rdna_f32_to_f16(r, false) << (half * 16u);
        }
        c->v[in->dst][lane] = result;
    }
    return true;
}

static uint32_t lds_load(const AcvCore *c, uint64_t addr, unsigned len, bool sext)
{
    uint8_t raw[4] = { 0 };

    if (addr + len <= c->lds_size) {
        memcpy(raw, c->lds + addr, len);
    }
    if (len == 4u) {
        return ldl_le_p(raw);
    }
    if (len == 2u) {
        return sext ? (uint32_t)(int32_t)(int16_t)lduw_le_p(raw) : lduw_le_p(raw);
    }
    return sext ? (uint32_t)(int32_t)(int8_t)raw[0] : raw[0];
}

static void lds_store(AcvCore *c, uint64_t addr, unsigned len, uint32_t val)
{
    uint8_t raw[4];

    stl_le_p(raw, val);
    if (addr + len <= c->lds_size) {
        memcpy(c->lds + addr, raw, len);
    }
}

static bool exec_ds(AcvCore *c, const RdnaInsn *in)
{
    uint32_t exec = c->s[ACV_SRC_EXEC_LO];

    if (in->gds || in->add_tid) {
        return false;
    }
    for (unsigned lane = 0; lane < ACV_LANES; lane++) {
        uint32_t base, off[2], nacc;

        if (!((exec >> lane) & 1u)) {
            continue;
        }
        base = c->v[in->vaddr][lane];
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
            uint32_t src = c->v[in->vdata][lane], cmp = 0;
            int flag;

            if (in->alu == RDNA_A_CMPSWAP) {
                cmp = src;
                src = c->v[in->data1][lane];
            }
            if (!rdna_eval_alu(in->alu, false, old, src, cmp, 0, &next, &flag)) {
                return false;
            }
            lds_store(c, addr, 4, (uint32_t)next);
            if (in->glc) {
                c->v[in->vdst][lane] = old;
            }
            continue;
        }
        for (unsigned k = 0; k < nacc; k++) {
            for (unsigned i = 0; i < in->count; i++) {
                uint64_t addr = (uint64_t)base + off[k] + i * 4u;
                uint32_t reg_off = in->ds_two ? k * in->count + i : i;

                if (in->mem_op == RDNA_M_LOAD) {
                    c->v[(in->vdst + reg_off) % ACV_VGPRS][lane] =
                        lds_load(c, addr, in->elem_bytes, in->sign_ext);
                } else {
                    uint32_t r = (k ? in->data1 : in->vdata) + i;

                    lds_store(c, addr, in->elem_bytes, c->v[r % ACV_VGPRS][lane]);
                }
            }
        }
    }
    return true;
}

/* VOP3 opcodes the shared decoder does not cover. */
static bool exec_vop3_extra(AcvCore *c, const uint32_t *w, uint32_t avail,
                            uint32_t *len)
{
    uint32_t op = (w[0] >> 16) & 0x3ff, vd = w[0] & 0xff, opsel = (w[0] >> 11) & 0xf;
    uint32_t e0, e1, e2, lit = 0, exec = c->s[ACV_SRC_EXEC_LO];

    if (avail < 2 || (op != 0x373 && op != 0x377 && op != 0x378)) {
        return false;
    }
    e0 = w[1] & 0x1ff;
    e1 = (w[1] >> 9) & 0x1ff;
    e2 = (w[1] >> 18) & 0x1ff;
    *len = 2;
    if (e0 == 255 || e1 == 255 || e2 == 255) {
        if (avail < 3) {
            return false;
        }
        lit = w[2];
        *len = 3;
    }
    if (op == 0x373) {                      /* v_mad_u32_u16 */
        for (unsigned l = 0; l < ACV_LANES; l++) {
            uint32_t a, b;

            if (!((exec >> l) & 1u)) {
                continue;
            }
            a = rd_lane(c, e0, lit, l) >> ((opsel & 1) ? 16 : 0);
            b = rd_lane(c, e1, lit, l) >> ((opsel & 2) ? 16 : 0);
            c->v[vd][l] = (a & 0xffff) * (b & 0xffff) + rd_lane(c, e2, lit, l);
        }
        return true;
    }
    if (e0 < 256 || e1 >= 256 || e2 >= 256) {
        return false;
    }
    {                                       /* v_permlane16 / v_permlanex16 */
        uint64_t sel = acv_rd_scalar(c, e1, lit) | ((uint64_t)acv_rd_scalar(c, e2, lit) << 32);
        uint32_t src[ACV_LANES];

        memcpy(src, c->v[e0 - 256], sizeof(src));
        for (unsigned l = 0; l < ACV_LANES; l++) {
            unsigned row = l / 16, pick = (sel >> (4 * (l % 16))) & 0xf;

            if (!((exec >> l) & 1u)) {
                continue;
            }
            if (op == 0x378) {
                row ^= 1;
            }
            c->v[vd][l] = src[row * 16 + pick];
        }
    }
    return true;
}

bool acv_slow_vector(AcvCore *c, const RdnaInsn *in)
{
    switch (in->kind) {
    case RDNA_K_VALU:  return exec_valu(c, in);
    case RDNA_K_VCMP:  return exec_vcmp(c, in);
    case RDNA_K_LANE:  return exec_lane(c, in);
    case RDNA_K_VOP3P: return exec_vop3p(c, in);
    case RDNA_K_DS:    return exec_ds(c, in);
    case RDNA_K_NOP:   return true;
    default:           return false;
    }
}

/*
 * Decoded instructions by address. c->code_gen changes with every write to
 * instruction memory; the first use after that compares the dwords. Only the
 * thread that runs the waves comes here.
 */
AcvOp acv_ops[ACV_OPS];

static void run_vop3_extra(AcvCore *c, const AcvOp *o)
{
    uint32_t len;

    exec_vop3_extra(c, o->w, 5, &len);
}

bool acv_exec_vector(AcvCore *c, uint32_t pc, uint32_t *len, char *err, size_t errlen)
{
    AcvOp *o = &acv_ops[(pc / 4) % ACV_OPS];
    uint32_t avail = (c->imem_size - pc) / 4;
    uint32_t w[5] = { 0 };

    memcpy(w, c->imem + pc, MIN(avail, 5) * 4);
    for (unsigned i = 0; i < 5; i++) {
        w[i] = le32_to_cpu(w[i]);
    }
    if (!o->imem || memcmp(o->w, w, o->len * 4)) {
        o->imem = NULL;
        memcpy(o->w, w, sizeof(w));
        if ((w[0] >> 26) == 0x35 &&
            exec_vop3_extra(c, w, MIN(avail, 5), &o->len)) {
            o->fn = run_vop3_extra;
            goto known;
        }
        if (!rdna_decode_insn(w, MIN(avail, 5), 0, &o->in, err, errlen)) {
            return false;
        }
        o->len = o->in.len;
        acv_dpp_init(&o->in, &o->dpp);
        o->fn = acv_fast_function(o);
    }
    if (o->fn) {
        o->fn(c, o);
    } else if (!acv_slow_vector(c, &o->in)) {
        snprintf(err, errlen, "unimplemented vector op (kind %u alu %u)",
                 o->in.kind, o->in.alu);
        return false;
    }
known:
    if (avail >= 5) {
        o->imem = c->imem;
        o->pc = pc;
        o->code_gen = c->code_gen;
    }
    *len = o->len;
    c->side_effect = true;
    return true;
}
