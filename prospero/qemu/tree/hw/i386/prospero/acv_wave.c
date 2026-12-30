/*
 * Prospero ACV wave interpreter (wave32, GFX10 instruction encodings).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Scope: the instructions used by the ACV program the 07.00 kernel loads
 * into every ACV wave (817abbe0, 480 bytes: VGPR/LDS initialisation, a
 * "wave started" host interrupt and a two-queue work poll loop), plus the
 * scalar ALU siblings needed to execute them generically. The 13.20 kernel's
 * program (kernel_1320.bin file 0x180cf30, launched at pc 0) adds a prologue
 * that poisons s6..s105 with s_movreld_b32 before the same VGPR/LDS loops
 * and "wave started" interrupt, hence the SOP1 movrel group. Opcode numbers
 * and semantics follow the public AMD RDNA (GFX10) ISA. Every opcode this
 * file does not implement stops the wave with a recorded reason instead of
 * being guessed. Sony's scalar-memory extensions 0xe0..0xe6 are decoded
 * here: 0xe6 raises a host interrupt (kernel handler 805edc40); 0xe0..0xe5
 * are the ACV block-DMA triple (address, length, go) inbound (even) and
 * outbound (odd), inferred from the kernel's ACM job builder, which emits
 * e0 / e2 / e4 sequences that load the job area into instruction memory
 * before an s_call into it, and from the resident program, which loads a
 * 0x80-byte queue block into v0 (go operand bit 31 = VGPR) and stores
 * completion records from v0 the same way. See acv.c for the evidence.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "acv_wave.h"
#include "acv_fast.h"

#define SMEM_ACV_HOST_INTERRUPT 0xe6u

typedef struct Insn {
    uint32_t w0, w1, lit;
    bool has_w1, has_lit;
} Insn;

static void stop(AcvCore *c, const char *fmt, uint32_t a, uint32_t b)
{
    c->state = ACV_WAVE_STOPPED;
    snprintf(c->reason, sizeof(c->reason), fmt, a, b);
}

const char *acv_core_state_name(AcvWaveState s)
{
    static const char *const names[] = {
        "idle", "running", "halted", "spinning", "stopped",
    };
    return s < ARRAY_SIZE(names) ? names[s] : "?";
}

void acv_core_launch(AcvCore *c, uint32_t pc, const uint32_t init[8])
{
    memset(c->s, 0, sizeof(c->s));
    memcpy(c->s, init, 8 * sizeof(uint32_t));
    c->s[ACV_SRC_EXEC_LO] = 0xffffffffu;       /* wave32: all lanes */
    c->s[ACV_SRC_EXEC_HI] = 0;
    c->scc = false;
    c->pc = pc;
    c->state = ACV_WAVE_RUNNING;
    c->host_halt = false;
    c->side_effect = true;
    c->spin_pc = UINT32_MAX;
    c->reason[0] = 0;
    c->detail[0] = 0;
}

void acv_core_wake(AcvCore *c)
{
    /*
     * HYPOTHESIS (run 158): the 13.20 ACV program parks with s_sethalt after
     * an empty queue poll (0x2a8) and relies on the queue doorbell to resume
     * it; the ACM only halts/resumes explicitly around its register dump.
     * A wave halted by the host (command 1) is not woken here.
     */
    static bool traced;

    if (!traced && c->state == ACV_WAVE_HALTED && !c->host_halt &&
        getenv("PROSPERO_ACV_TRACE")) {
        /* Diagnostics (run 161): log the first self-halted wake's path. */
        traced = true;
        c->trace_left = (uint32_t)strtoul(getenv("PROSPERO_ACV_TRACE"), NULL, 0);
    }
    if (c->state == ACV_WAVE_SPINNING ||
        (c->state == ACV_WAVE_HALTED && !c->host_halt)) {
        c->state = ACV_WAVE_RUNNING;
        c->side_effect = true;
        c->spin_pc = UINT32_MAX;
    }
}

static bool fetch(AcvCore *c, uint32_t pc, uint32_t *w)
{
    if (pc & 3 || pc < c->inst_lo || pc >= c->imem_size ||
        c->imem_size - pc < 4 || pc >= (uint64_t)c->inst_hi + 0x80u) {
        return false;
    }
    *w = ldl_le_p(c->imem + pc);
    return true;
}

/* Scalar operand (8/9-bit encoding < 256). */
static bool sread(AcvCore *c, uint32_t enc, const Insn *in, uint32_t *out)
{
    static const uint32_t fconst[] = {
        0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000,
        0x40000000, 0xc0000000, 0x40800000, 0xc0800000,
    };

    if (enc <= ACV_SRC_VCC_HI || enc == ACV_SRC_M0 ||
        enc == ACV_SRC_EXEC_LO || enc == ACV_SRC_EXEC_HI) {
        *out = c->s[enc];
    } else if (enc == ACV_SRC_NULL) {
        *out = 0;
    } else if (enc >= 128 && enc <= 192) {
        *out = enc - 128;
    } else if (enc >= 193 && enc <= 208) {
        *out = (uint32_t)(192 - (int32_t)enc);
    } else if (enc >= 240 && enc <= 247) {
        *out = fconst[enc - 240];
    } else if (enc == 253) {
        *out = c->scc;
    } else if (enc == 255 && in->has_lit) {
        *out = in->lit;
    } else {
        return false;
    }
    return true;
}

static bool sread64(AcvCore *c, uint32_t enc, const Insn *in, uint64_t *out)
{
    uint32_t lo, hi;

    if (enc < ACV_SGPRS - 1 && (enc <= ACV_SRC_VCC_LO || enc == ACV_SRC_EXEC_LO)) {
        *out = c->s[enc] | ((uint64_t)c->s[enc + 1] << 32);
        return true;
    }
    if (!sread(c, enc, in, &lo)) {
        return false;
    }
    /* Inline integers and literals are sign-extended (ISA 3.6). */
    hi = (enc >= 193 && enc <= 208) || (enc == 255 && (int32_t)lo < 0) ? ~0u : 0;
    *out = lo | ((uint64_t)hi << 32);
    return true;
}

static bool swrite(AcvCore *c, uint32_t enc, uint32_t v)
{
    if (enc <= ACV_SRC_VCC_HI || enc == ACV_SRC_M0 ||
        enc == ACV_SRC_EXEC_LO || enc == ACV_SRC_EXEC_HI) {
        c->s[enc] = v;
        return true;
    }
    return enc == ACV_SRC_NULL;
}

static bool swrite64(AcvCore *c, uint32_t enc, uint64_t v)
{
    return swrite(c, enc, (uint32_t)v) &&
           (enc == ACV_SRC_NULL || swrite(c, enc + 1, v >> 32));
}

/* Vector source (9-bit encoding: 256.. = VGPR) for one lane. */
static bool vread(AcvCore *c, uint32_t enc, const Insn *in, unsigned lane,
                  uint32_t *out)
{
    if (enc >= 256) {
        *out = c->v[enc - 256][lane];
        return true;
    }
    return sread(c, enc, in, out);
}

static uint64_t scalar_hash(const AcvCore *c)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    for (unsigned i = 0; i < ACV_SGPRS; i++) {
        h = (h ^ c->s[i]) * 0x100000001b3ULL;
    }
    return (h ^ c->scc) * 0x100000001b3ULL;
}

/* Taken branch: detect a loop that provably cannot make progress. */
static void branch(AcvCore *c, uint32_t target)
{
    if (target <= c->insn_pc) {
        uint64_t h = scalar_hash(c);

        if (!c->side_effect && c->spin_pc == target && c->spin_hash == h) {
            c->state = ACV_WAVE_SPINNING;
        }
        c->spin_pc = target;
        c->spin_hash = h;
        c->side_effect = false;
    }
    c->pc = target;
}

static bool exec_sop2(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 23) & 0x7f, d = (in->w0 >> 16) & 0x7f;
    uint32_t e0 = in->w0 & 0xff, e1 = (in->w0 >> 8) & 0xff, a, b, r;

    if (op == 0x0b || op == 0x0f || op == 0x11 || op == 0x13 || op == 0x15) {
        uint64_t x, y, z;

        if (!sread64(c, e0, in, &x) || !sread64(c, e1, in, &y)) {
            return false;
        }
        switch (op) {
        case 0x0b: z = c->scc ? x : y; return swrite64(c, d, z);
        case 0x0f: z = x & y; break;
        case 0x11: z = x | y; break;
        case 0x13: z = x ^ y; break;
        default:   z = x & ~y; break;
        }
        c->scc = z != 0;
        return swrite64(c, d, z);
    }
    if (!sread(c, e0, in, &a) || !sread(c, e1, in, &b)) {
        return false;
    }
    switch (op) {
    case 0x00: r = a + b; c->scc = r < a; break;
    case 0x01: r = a - b; c->scc = b > a; break;
    case 0x02: r = a + b; c->scc = ((~(a ^ b) & (a ^ r)) >> 31) & 1; break;
    case 0x03: r = a - b; c->scc = (((a ^ b) & (a ^ r)) >> 31) & 1; break;
    case 0x06: c->scc = (int32_t)a < (int32_t)b; r = c->scc ? a : b; break;
    case 0x07: c->scc = a < b; r = c->scc ? a : b; break;
    case 0x08: c->scc = (int32_t)a > (int32_t)b; r = c->scc ? a : b; break;
    case 0x09: c->scc = a > b; r = c->scc ? a : b; break;
    case 0x0a: r = c->scc ? a : b; return swrite(c, d, r);
    case 0x0e: r = a & b; c->scc = r != 0; break;
    case 0x10: r = a | b; c->scc = r != 0; break;
    case 0x12: r = a ^ b; c->scc = r != 0; break;
    case 0x14: r = a & ~b; c->scc = r != 0; break;
    case 0x16: r = a | ~b; c->scc = r != 0; break;
    case 0x1e: r = a << (b & 31); c->scc = r != 0; break;
    case 0x20: r = a >> (b & 31); c->scc = r != 0; break;
    case 0x22: r = (uint32_t)((int32_t)a >> (b & 31)); c->scc = r != 0; break;
    case 0x24: r = (uint32_t)((1ULL << (a & 31)) - 1) << (b & 31); return swrite(c, d, r);
    case 0x26: r = a * b; return swrite(c, d, r);
    /* s_pack_{ll,lh,hh}_b32_b16: no SCC change (13.20 program, 0x22c). */
    case 0x32: r = (a & 0xffff) | (b << 16); return swrite(c, d, r);
    case 0x33: r = (a & 0xffff) | (b & 0xffff0000u); return swrite(c, d, r);
    case 0x34: r = (a >> 16) | (b & 0xffff0000u); return swrite(c, d, r);
    case 0x27:
    case 0x28: {
        uint32_t off = b & 31, width = (b >> 16) & 0x7f;
        uint64_t m = width >= 32 ? 0xffffffffULL : (1ULL << width) - 1;

        r = (uint32_t)((a >> off) & m);
        if (op == 0x28 && width && width < 32 && (r >> (width - 1)) & 1) {
            r |= ~(uint32_t)m;
        }
        c->scc = r != 0;
        break;
    }
    default:
        return false;
    }
    return swrite(c, d, r);
}

static bool exec_sop1(AcvCore *c, const Insn *in, uint32_t next)
{
    uint32_t op = (in->w0 >> 8) & 0xff, d = (in->w0 >> 16) & 0x7f;
    uint32_t e0 = in->w0 & 0xff, a, dv;
    uint64_t x;

    switch (op) {
    case 0x03: return sread(c, e0, in, &a) && swrite(c, d, a);
    case 0x04: return sread64(c, e0, in, &x) && swrite64(c, d, x);
    case 0x05: return sread(c, e0, in, &a) && (!c->scc || swrite(c, d, a));
    case 0x07:
        if (!sread(c, e0, in, &a)) {
            return false;
        }
        c->scc = ~a != 0;
        return swrite(c, d, ~a);
    case 0x1b:
    case 0x1d:
        if (!sread(c, e0, in, &a) || !sread(c, d, in, &dv)) {
            return false;
        }
        dv = op == 0x1b ? dv & ~(1u << (a & 31)) : dv | (1u << (a & 31));
        return swrite(c, d, dv);
    case 0x1f: return swrite64(c, d, next);
    case 0x20:
        if (!sread64(c, e0, in, &x)) {
            return false;
        }
        branch(c, (uint32_t)x);
        return true;
    case 0x21:
        if (!sread64(c, e0, in, &x) || !swrite64(c, d, next)) {
            return false;
        }
        branch(c, (uint32_t)x);
        return true;
    case 0x2e:                  /* s_movrels_b32: D = SGPR[S0.addr + M0] */
    case 0x2f:                  /* s_movrels_b64 */
    case 0x30:                  /* s_movreld_b32: SGPR[D.addr + M0] = S0 */
    case 0x31: {                /* s_movreld_b64 */
        bool wide = op & 1, dst_rel = op >= 0x30;
        uint32_t base = dst_rel ? d : e0;
        uint64_t idx = (uint64_t)base + c->s[ACV_SRC_M0];

        /*
         * The 13.20 ACV program (run 157) poisons s6..s105 this way. The
         * relative index must stay inside s0..s105; anything else (vcc,
         * M0, exec or past the file) stops the wave instead of guessing.
         */
        if (base >= ACV_SRC_VCC_LO || idx + wide >= ACV_SRC_VCC_LO) {
            return false;
        }
        if (dst_rel) {
            if (wide) {
                return sread64(c, e0, in, &x) && swrite64(c, idx, x);
            }
            return sread(c, e0, in, &a) && swrite(c, idx, a);
        }
        if (wide) {
            x = c->s[idx] | ((uint64_t)c->s[idx + 1] << 32);
            return swrite64(c, d, x);
        }
        return swrite(c, d, c->s[idx]);
    }
    default:
        return false;
    }
}

static bool exec_sopc(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 16) & 0x7f, a, b;

    if (!sread(c, in->w0 & 0xff, in, &a) || !sread(c, (in->w0 >> 8) & 0xff, in, &b)) {
        return false;
    }
    switch (op) {
    case 0x00: c->scc = (int32_t)a == (int32_t)b; break;
    case 0x01: c->scc = (int32_t)a != (int32_t)b; break;
    case 0x02: c->scc = (int32_t)a > (int32_t)b; break;
    case 0x03: c->scc = (int32_t)a >= (int32_t)b; break;
    case 0x04: c->scc = (int32_t)a < (int32_t)b; break;
    case 0x05: c->scc = (int32_t)a <= (int32_t)b; break;
    case 0x06: c->scc = a == b; break;
    case 0x07: c->scc = a != b; break;
    case 0x08: c->scc = a > b; break;
    case 0x09: c->scc = a >= b; break;
    case 0x0a: c->scc = a < b; break;
    case 0x0b: c->scc = a <= b; break;
    case 0x0c: c->scc = !((a >> (b & 31)) & 1); break;
    case 0x0d: c->scc = (a >> (b & 31)) & 1; break;
    default: return false;
    }
    return true;
}

/* Returns false for an unimplemented opcode; may change c->state. */
static bool exec_sopp(AcvCore *c, const Insn *in, uint32_t next)
{
    uint32_t op = (in->w0 >> 16) & 0x7f;
    uint32_t target = next + (uint32_t)((int32_t)(int16_t)(in->w0 & 0xffff) * 4);
    bool take;

    switch (op) {
    case 0x00: case 0x0c: case 0x0e: case 0x0f: case 0x1f: case 0x20:
        return true;       /* nop, waitcnt, sleep, setprio, code_end, inst_prefetch */
    case 0x01:
        c->state = ACV_WAVE_IDLE;
        return true;
    case 0x02: branch(c, target); return true;
    case 0x04: take = !c->scc; break;
    case 0x05: take = c->scc; break;
    case 0x06: take = !(c->s[ACV_SRC_VCC_LO] | c->s[ACV_SRC_VCC_HI]); break;
    case 0x07: take = c->s[ACV_SRC_VCC_LO] | c->s[ACV_SRC_VCC_HI]; break;
    case 0x08: take = !c->s[ACV_SRC_EXEC_LO]; break;
    case 0x09: take = c->s[ACV_SRC_EXEC_LO]; break;
    case 0x0d:
        if (in->w0 & 1) {
            c->state = ACV_WAVE_HALTED;
        }
        return true;
    default:
        return false;
    }
    if (take) {
        branch(c, target);
    }
    return true;
}

static bool exec_smem(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 18) & 0xff, sdata = (in->w0 >> 6) & 0x7f;
    uint32_t soff = in->w1 >> 25, imm = in->w1 & 0x1fffff, base = 0;

    switch (op) {
    case 0x24:
    case 0x25:
        c->side_effect = true;
        return c->realtime && swrite64(c, sdata, c->realtime(c->opaque));
    case 0xe0:
    case 0xe1: {                /* DMA address = s[sbase] + soffset + imm */
        uint32_t sb = (in->w0 & 0x3f) * 2, lo, hi;

        if (sb + 1 >= ACV_SGPRS || !sread(c, sb, in, &lo) ||
            !sread(c, sb + 1, in, &hi) ||
            (soff != ACV_SRC_NULL && !sread(c, soff, in, &base))) {
            return false;
        }
        /*
         * Block DMA addresses are in 128-byte units: the 13.20 ACM packs the
         * imem slot into s4[6:1] (s4 = 0xff000020) and its queue table,
         * status (+0x4000) and results (+0x4080) sit at s[4:5] & ~0x7f
         * (run 161 aperture dumps).
         */
        c->dma_addr[op & 1] = ((lo | ((uint64_t)hi << 32)) + base + imm) &
                              ~(uint64_t)0x7f;
        return true;
    }
    case 0xe2:
    case 0xe3:                  /* DMA length = soffset + imm */
        if (soff != ACV_SRC_NULL && !sread(c, soff, in, &base)) {
            return false;
        }
        c->dma_len[op & 1] = base + imm;
        return true;
    case 0xe4:
    case 0xe5: {                /* go: target = soffset + imm (bit 31: VGPRs) */
        bool out = op & 1;
        uint32_t len = c->dma_len[out], tgt;
        g_autofree uint8_t *buf = NULL;
        static const char *dump_env;
        static bool dump_env_read;

        if ((soff != ACV_SRC_NULL && !sread(c, soff, in, &base)) || !c->mem_rw ||
            !len || len > 0x10000 || (len & 3)) {
            snprintf(c->detail, sizeof(c->detail), "dma go: length 0x%x", len);
            return false;
        }
        tgt = base + imm;
        snprintf(c->detail, sizeof(c->detail),
                 "dma %s target 0x%x len 0x%x va 0x%" PRIx64,
                 out ? "out" : "in", tgt, len, c->dma_addr[out]);
        if (!dump_env_read) {   /* perf-max: getenv once */
            dump_env = getenv("PROSPERO_ACV_DUMP");
            dump_env_read = true;
        }
        if ((tgt >> 30) == 3) {
            /* Bits 31:30 = 3: LDS byte offset (the ACM job loads its input
             * blocks to LDS with target 0xc0000000 + offset, the inline
             * constant -2.0, before the audio program's ds_read_b32s). */
            uint32_t o = tgt & 0x3fffffffu;

            if (o > c->lds_size || len > c->lds_size - o ||
                !c->mem_rw(c->opaque, c->dma_addr[out], c->lds + o, len, out)) {
                return false;
            }
        } else if ((tgt >> 30) == 1) {
            return false;
        } else if (tgt & 0x80000000u) {
            /* Bit 31: the VGPR file as byte-addressed local memory, dword d
             * = VGPR d / 32, lane d % 32 (the resident program loads its
             * 0x80-byte queue block at 0 and reads it back from v0 lanes;
             * the ACM job stores results from 0x4000/0x6000 = v128/v192). */
            uint32_t d0 = (tgt & 0x3fffffffu) / 4;

            if (tgt & 3 || d0 + len / 4 > ACV_VGPRS * ACV_LANES) {
                return false;
            }
            /* perf-max: buffer only needed on this path */
            buf = g_malloc(len);
            if (out) {
                for (uint32_t i = 0; i < len / 4; i++) {
                    uint32_t d = d0 + i;

                    stl_le_p(buf + i * 4, c->v[d / ACV_LANES][d % ACV_LANES]);
                }
                if (!c->mem_rw(c->opaque, c->dma_addr[1], buf, len, true)) {
                    return false;
                }
            } else {
                if (!c->mem_rw(c->opaque, c->dma_addr[0], buf, len, false)) {
                    return false;
                }
                for (uint32_t i = 0; i < len / 4; i++) {
                    uint32_t d = d0 + i;

                    c->v[d / ACV_LANES][d % ACV_LANES] = ldl_le_p(buf + i * 4);
                }
            }
        } else {                        /* instruction/local memory offset */
            if (tgt > c->imem_size || len > c->imem_size - tgt) {
                return false;
            }
            if (out) {
                if (!c->mem_rw(c->opaque, c->dma_addr[1], c->imem + tgt, len, true)) {
                    return false;
                }
            } else if (c->code_gen++,
                       !c->mem_rw(c->opaque, c->dma_addr[0], c->imem + tgt, len, false)) {
                return false;
            } else if (dump_env) {
                /* Diagnostics: keep a copy of code DMA'd into instruction memory. */
                g_autofree char *path = g_strdup_printf("%s/acv-imem-%05x-%" PRIx64 ".bin",
                                                        dump_env, tgt,
                                                        c->dma_addr[0]);
                g_file_set_contents(path, (const char *)c->imem + tgt, len, NULL);
            }
        }
        c->dma_bytes += len;
        c->side_effect = true;
        c->detail[0] = 0;
        return true;
    }
    case SMEM_ACV_HOST_INTERRUPT:
        if (soff != ACV_SRC_NULL && !sread(c, soff, in, &base)) {
            return false;
        }
        c->side_effect = true;
        c->interrupts++;
        if (c->host_interrupt) {
            c->host_interrupt(c->opaque, base + imm);
        }
        return true;
    default:
        return false;
    }
}

static bool exec_vop1(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 9) & 0xff, vd = (in->w0 >> 17) & 0xff;
    uint32_t e0 = in->w0 & 0x1ff, exec = c->s[ACV_SRC_EXEC_LO], v;

    switch (op) {
    case 0x00:
        return true;
    case 0x01:
    case 0x42: {
        uint32_t dst = vd + (op == 0x42 ? c->s[ACV_SRC_M0] : 0);

        if (dst >= ACV_VGPRS) {
            return false;
        }
        for (unsigned l = 0; l < ACV_LANES; l++) {
            if ((exec >> l) & 1) {
                if (!vread(c, e0, in, l, &v)) {
                    return false;
                }
                c->v[dst][l] = v;
            }
        }
        c->side_effect = true;
        return true;
    }
    case 0x02: {
        unsigned l = exec ? ctz32(exec) : 0;

        return vread(c, e0, in, l, &v) && swrite(c, vd, v);
    }
    default:
        return false;
    }
}

static bool exec_vop3(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 16) & 0x3ff, vd = in->w0 & 0xff;
    uint32_t e0 = in->w1 & 0x1ff, e1 = (in->w1 >> 9) & 0x1ff, lane, v;

    if (e1 >= 256 || !sread(c, e1, in, &lane)) {
        return false;
    }
    lane &= ACV_LANES - 1;
    switch (op) {
    case 0x360:             /* v_readlane_b32 sdst, vsrc0, ssrc1 */
        return e0 >= 256 && swrite(c, vd, c->v[e0 - 256][lane]);
    case 0x361:             /* v_writelane_b32 vdst, ssrc0, ssrc1 */
        if (e0 >= 256 || !sread(c, e0, in, &v)) {
            return false;
        }
        c->v[vd][lane] = v;
        c->side_effect = true;
        return true;
    default:
        return false;
    }
}

static bool exec_ds(AcvCore *c, const Insn *in)
{
    uint32_t op = (in->w0 >> 18) & 0xff, off = in->w0 & 0xffff;
    uint32_t data0 = (in->w1 >> 8) & 0xff, exec = c->s[ACV_SRC_EXEC_LO];

    if (op != 0xb0 || (in->w0 >> 17) & 1) {     /* ds_write_addtid_b32, no GDS */
        return false;
    }
    for (unsigned l = 0; l < ACV_LANES; l++) {
        uint64_t a = (uint64_t)c->s[ACV_SRC_M0] + off + l * 4u;

        if (!((exec >> l) & 1)) {
            continue;
        }
        if (a + 4 > c->lds_size) {
            return false;
        }
        stl_le_p(c->lds + a, c->v[data0][l]);
    }
    c->side_effect = true;
    return true;
}

static bool needs_literal(uint32_t enc8)
{
    return enc8 == 255;
}

AcvWaveState acv_core_run(AcvCore *c, uint64_t budget)
{
    while (c->state == ACV_WAVE_RUNNING && budget--) {
        uint32_t pc = c->pc, next;
        const AcvOp *known = acv_known_op(c, pc);

        if (known && !c->trace_left) {
            c->insn_pc = pc;
            known->fn(c, known);
            c->side_effect = true;
            c->pc = pc + known->len * 4;
            c->retired++;
            continue;
        }
        Insn in = { 0 };
        bool ok;

        if (!fetch(c, pc, &in.w0)) {
            stop(c, "instruction fetch outside [inst_base, inst_limit] at 0x%x%.0u", pc, 0);
            break;
        }
        next = pc + 4;
        c->insn_pc = pc;
        if (c->trace_left) {
            c->trace_left--;
            qemu_log_mask(LOG_UNIMP, "prospero-acv: trace pc=0x%03x w0=%08x scc=%u m0=%08x"
                          " s0-11=%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                          pc, in.w0, c->scc, c->s[ACV_SRC_M0], c->s[0], c->s[1], c->s[2],
                          c->s[3], c->s[4], c->s[5], c->s[6], c->s[7], c->s[8], c->s[9],
                          c->s[10], c->s[11]);
        }
        if (in.w0 >> 23 == 0x17f) {                       /* SOPP */
            c->pc = next;
            ok = exec_sopp(c, &in, next);
        } else if (in.w0 >> 23 == 0x17d || in.w0 >> 23 == 0x17e ||
                   (in.w0 >> 30 == 2 && in.w0 >> 28 != 0xb)) { /* SOP1/SOPC/SOP2 */
            bool lit = needs_literal(in.w0 & 0xff) ||
                       (in.w0 >> 23 != 0x17d && needs_literal((in.w0 >> 8) & 0xff));

            if (lit) {
                in.has_lit = fetch(c, next, &in.lit);
                next += 4;
            }
            c->pc = next;
            ok = in.w0 >> 23 == 0x17d ? exec_sop1(c, &in, next)
               : in.w0 >> 23 == 0x17e ? exec_sopc(c, &in)
               : exec_sop2(c, &in);
        } else if (in.w0 >> 28 == 0xb) {                   /* SOPK */
            uint32_t op = (in.w0 >> 23) & 0x1f;

            c->pc = next;
            if (op == 0x16) {                              /* s_call_b64 */
                ok = swrite64(c, (in.w0 >> 16) & 0x7f, next);
                if (ok) {
                    branch(c, next + (uint32_t)((int32_t)(int16_t)in.w0 * 4));
                }
            } else {
                ok = op == 0x00 ? swrite(c, (in.w0 >> 16) & 0x7f,
                                         (uint32_t)(int32_t)(int16_t)in.w0)
                   : op >= 0x17 && op <= 0x1a;             /* waitcnt_* */
            }
        } else if (((in.w0 >> 26 == 0x35 || in.w0 >> 26 == 0x33 ||
                     in.w0 >> 25 == 0x3e || (in.w0 >> 31 == 0 && in.w0 >> 25 != 0x3f) ||
                     (in.w0 >> 25 == 0x3f && ((in.w0 >> 9) & 0xff) != 0x42)) ||
                    (in.w0 >> 26 == 0x36 && ((in.w0 >> 18) & 0xff) != 0xb0))) {
            uint32_t len = 0;                    /* generic vector path */
            char err[96];

            ok = acv_exec_vector(c, pc, &len, err, sizeof(err));
            if (!ok) {
                c->pc = pc;
                stop(c, "%.0u%.0u", 0, 0);
                snprintf(c->reason, sizeof(c->reason), "%s: 0x%08x at 0x%x", err,
                         in.w0, pc);
                break;
            }
            c->pc = pc + len * 4;
        } else if (in.w0 >> 26 == 0x3d || in.w0 >> 26 == 0x35 ||
                   in.w0 >> 26 == 0x36) {                   /* SMEM/VOP3/DS */
            in.has_w1 = fetch(c, next, &in.w1);
            next += 4;
            if (in.w0 >> 26 == 0x35 && in.has_w1 &&
                ((in.w1 & 0x1ff) == 255 || ((in.w1 >> 9) & 0x1ff) == 255)) {
                in.has_lit = fetch(c, next, &in.lit);
                next += 4;
            }
            c->pc = next;
            ok = in.has_w1 && (in.w0 >> 26 == 0x3d ? exec_smem(c, &in)
                             : in.w0 >> 26 == 0x35 ? exec_vop3(c, &in)
                             : exec_ds(c, &in));
        } else if (in.w0 >> 25 == 0x3f) {                  /* VOP1 */
            if ((in.w0 & 0x1ff) == 255) {
                in.has_lit = fetch(c, next, &in.lit);
                next += 4;
            }
            c->pc = next;
            ok = exec_vop1(c, &in);
        } else {
            ok = false;
        }
        if (!ok) {
            c->pc = pc;
            stop(c, "unimplemented ACV instruction 0x%08x at 0x%x", in.w0, pc);
            if (c->detail[0]) {
                size_t n = strlen(c->reason);

                snprintf(c->reason + n, sizeof(c->reason) - n, " (%s)", c->detail);
            }
            break;
        }
        c->retired++;
    }
    return c->state;
}
