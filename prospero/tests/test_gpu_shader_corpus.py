# SPDX-License-Identifier: MIT
"""One small compute shader per instruction family, on both GPU backends.

Every family runs on the software and on the Vulkan backend. What each one
must leave behind is worked out here from the instruction's definition with
Python's own integers and exact fractions, not with the emulator's code, so
software, Vulkan and expectation have to agree. The Vulkan run may not hand
anything to the interpreter, except where a family says that it must.
"""
import math
import struct
import unittest
from fractions import Fraction

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

SHADER, DONE = sled.SHADER, sled.DONE
OUT = sled.DATA                     # one 16-byte record per operation and lane
IN = sled.DATA + 0x40000            # four dwords per lane
MEM = sled.DATA + 0x60000           # the buffer the memory families work on
GLOBAL = 0x1c00000                  # the window of the global pointer
LANES = 16
STRIDE = 128                        # of MEM: 32 dwords a lane
M32, M64 = 0xffffffff, (1 << 64) - 1
LIT, VCC, M0, EXEC, NULL = 255, 106, 124, 126, 125


def V(n):
    return 256 + n


def K(n):                           # inline integer constant -16..64
    return 128 + n if n >= 0 else 192 - n


# ------------------------------------------------------------------ encodings

def sop1(op, dst, src):
    return [0xbe800000 | dst << 16 | op << 8 | src]


def sop2(op, dst, s0, s1):
    return [0x80000000 | op << 23 | dst << 16 | s1 << 8 | s0]


def sopk(op, dst, imm):
    return [0xb0000000 | op << 23 | dst << 16 | imm & 0xffff]


def sopc(op, s0, s1):
    return [0xbf000000 | op << 16 | s1 << 8 | s0]


def sopp(op, imm=0):
    return [0xbf800000 | op << 16 | imm & 0xffff]


def s_mov(dst, value):
    return sop1(3, dst, LIT) + [value & M32]


def vop1(op, dst, src):
    return [0x7e000000 | dst << 17 | op << 9 | src]


def vop2(op, dst, s0, vsrc1):
    return [op << 25 | dst << 17 | (vsrc1 - 256) << 9 | s0]


def vopc(op, s0, vsrc1):
    return [0x7c000000 | op << 17 | (vsrc1 - 256) << 9 | s0]


def vop3(op, dst, s0, s1=0, s2=0, mod_abs=0, neg=0, clamp=0, omod=0):
    return [0xd4000000 | op << 16 | clamp << 15 | mod_abs << 8 | dst,
            s0 | s1 << 9 | s2 << 18 | omod << 27 | neg << 29]


def vop3b(op, dst, sdst, s0, s1, s2):
    return [0xd4000000 | op << 16 | sdst << 8 | dst,
            s0 | s1 << 9 | s2 << 18]


def vop3p(op, dst, s0, s1, s2, clamp=0):
    return [0xcc004000 | op << 16 | clamp << 15 | dst,
            s0 | s1 << 9 | s2 << 18 | 3 << 27]


def mubuf(op, vdata, offset=0, srsrc=12, vaddr=0, idxen=1, glc=0):
    return [0xe0000000 | op << 18 | glc << 14 | idxen << 13 | offset,
            vaddr | vdata << 8 | (srsrc >> 2) << 16 | 0x80 << 24]


def glob(op, vdata=0, vdst=0, offset=0, vaddr=6, saddr=8, glc=0):
    return [0xdc008000 | op << 18 | glc << 16 | offset & 0xfff,
            vaddr | vdata << 8 | saddr << 16 | vdst << 24]


def v_mov(dst, src):
    return vop1(0x01, dst, src)


def lane_bit(dst, mask):            # v_cndmask_b32 dst, 0, 1, mask
    return vop3(0x101, dst, K(0), K(1), mask)


# -------------------------------------------------------------------- numbers

def signed(v, bits=32):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def f32(u):
    return struct.unpack('<f', struct.pack('<I', u & M32))[0]


def u32(x):
    try:
        return struct.unpack('<I', struct.pack('<f', x))[0]
    except OverflowError:
        return 0x7f800000 if x > 0 else 0xff800000


def f16(u):
    return struct.unpack('<e', struct.pack('<H', u & 0xffff))[0]


def u16(x):
    try:
        return struct.unpack('<H', struct.pack('<e', x))[0]
    except OverflowError:
        return 0x7c00 if x > 0 else 0xfc00


def f64(u):
    return struct.unpack('<d', struct.pack('<Q', u & M64))[0]


def u64(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


QNAN = 0x7ff8000000000000
INF = 0x7ff0000000000000
SIGN = 1 << 63


def isnan(u):
    return u & ~SIGN > INF


def isinf(u):
    return u & ~SIGN == INF


def exact(fraction):
    """The double nearest to an exact value, ties to even."""
    try:
        return u64(fraction.numerator / fraction.denominator)
    except OverflowError:
        return INF | (SIGN if fraction < 0 else 0)


def nan_in(*values):
    for v in values:
        if isnan(v):
            return v | 1 << 51
    return None


def fma(a, b, c):
    if (n := nan_in(a, b, c)) is not None:
        return n
    product_sign = (a ^ b) & SIGN
    if isinf(a) or isinf(b):
        if not a & ~SIGN or not b & ~SIGN:
            return QNAN
        if isinf(c) and c & SIGN != product_sign:
            return QNAN
        return INF | product_sign
    if isinf(c):
        return c
    p = Fraction(f64(a)) * Fraction(f64(b))
    total = p + Fraction(f64(c))
    if total:
        return exact(total)
    # zeros that agree keep their sign, anything else cancels to +0
    return SIGN if not p and product_sign and c == SIGN else 0


def add(a, b):
    return fma(a, u64(1.0), b)


def mul(a, b):
    return fma(a, b, SIGN)


def div(a, b):
    if (n := nan_in(a, b)) is not None:
        return n
    sign = (a ^ b) & SIGN
    za, zb = not a & ~SIGN, not b & ~SIGN
    if (za and zb) or (isinf(a) and isinf(b)):
        return QNAN
    if zb or isinf(a):
        return INF | sign
    if za or isinf(b):
        return sign
    return exact(Fraction(f64(a)) / Fraction(f64(b))) | sign


def minmax64(a, b, larger):
    if isnan(a):
        return b | 1 << 51 if isnan(b) else b
    if isnan(b):
        return a
    x, y = f64(a), f64(b)
    if x == y:                      # -0 is below +0
        return a if bool(a & SIGN) != larger else b
    return a if (x < y) != larger else b


def rounded(a, how):
    if (n := nan_in(a)) is not None:
        return n
    x = f64(a)
    if math.isinf(x):
        return a
    return u64(math.copysign(float(how(x)), x))


def fract(a):
    if (n := nan_in(a)) is not None:
        return n
    if isinf(a):
        return QNAN
    x = f64(a)
    r = x - math.floor(x)
    return u64(min(r, f64(0x3fefffffffffffff)) + 0.0)


def sqrt(a):
    if (n := nan_in(a)) is not None:
        return n
    x = f64(a)
    if x == 0:
        return a
    return QNAN if x < 0 else u64(math.sqrt(x))


def rsq(a):
    r = sqrt(a)
    return r if isnan(r) else div(u64(1.0), r)


def clamp64(u):
    if isnan(u) or u & SIGN or not u:
        return 0
    return min(u, u64(1.0))


def div_fixup(q, den, num):
    if isnan(num):
        return num
    if isnan(den):
        return den
    sign = (den ^ num) & SIGN
    zd, zn = not den & ~SIGN, not num & ~SIGN
    if (zd and zn) or (isinf(den) and isinf(num)):
        return QNAN
    if zd or isinf(num):
        return INF | sign
    if isinf(den) or zn:
        return sign
    return sign | q & ~SIGN


def ldexp64(a, n):
    if (nan := nan_in(a)) is not None:
        return nan
    if isinf(a) or not a & ~SIGN:
        return a
    n = max(-3000, min(3000, n))
    return exact(Fraction(f64(a)) * Fraction(2) ** n) | a & SIGN


def two_over_pi(bits):
    """floor(2/pi * 2**bits), from Machin's formula on integers."""
    one = 1 << bits + 40

    def arctan(x):
        total = term = one // x
        k = 1
        while term:
            term //= -x * x
            k += 2
            total += term // k
        return total

    pi = 16 * arctan(5) - 4 * arctan(239)
    return (2 << 2 * bits + 40) // pi


# v_trig_preop reads a 1201-bit 2/pi; what lies beyond it is zero.
TWO_OVER_PI = two_over_pi(1201) << 2000


def trig_preop(a, segment):
    exponent = a >> 52 & 0x7ff
    shift = (segment & 31) * 53 + max(0, exponent - 1077)
    chunk = TWO_OVER_PI >> (1201 + 2000 - shift - 53) & (1 << 53) - 1
    scale = -53 - shift + (128 if exponent >= 1968 else 0)
    if scale < -1074:                               # rounds towards zero
        chunk >>= min(-1074 - scale, 64)
        scale = -1074
    return exact(Fraction(chunk) * Fraction(2) ** scale)


def to_int(x, low, high):
    if math.isnan(x):
        return 0
    if x >= high:
        return high
    if x <= low:
        return low
    return math.trunc(x)


def narrow(a):
    """v_cvt_f32_f64."""
    if isnan(a):
        return (a >> 32 & 0x80000000) | 0x7fc00000 | a >> 29 & 0x7fffff
    return u32(f64(a))


def widen(u):
    """v_cvt_f64_f32."""
    if u & 0x7fffffff > 0x7f800000:
        return (u & 0x80000000) << 32 | QNAN | (u & 0x7fffff) << 29
    return u64(f32(u))


# --------------------------------------------------------------------- inputs

# Pairs of doubles, one a lane: signed zeros, denormals, infinities, NaNs,
# halfway cases and values a rounding slip would change.
D_A = [u64(1.0), u64(-1.5), 0, SIGN, u64(2.5), u64(-2.5), INF, INF | SIGN,
       0x7ff4000000000123, 1, u64(1e308), u64(math.pi), u64(1 / 3),
       u64(-1e-300), 0x000fffffffffffff, u64(4503599627370497.0)]
D_B = [u64(3.0), u64(0.5), SIGN, 0, u64(-0.5), u64(1e16), u64(1.0), INF,
       u64(2.0), 0x8000000000000001, u64(10.0), u64(-math.e), u64(3.0),
       u64(1e300), u64(4.0), 0xfff8000000000456]
E_A = [u64(0.5), u64(-0.75), u64(1.4999999999999998), u64(-0.0000001),
       u64(4294967295.5), u64(-2147483648.5), u64(2147483646.9), u64(123.456),
       u64(1 + 2 ** -52), u64(2 - 2 ** -52), u64(6.022e23), u64(-1.0),
       u64(1e-310), u64(2.0 ** 1023), u64(7.0), u64(1e22)]
E_B = [u64(3.5), u64(-7.25), u64(1e-7), u64(12345.678), u64(-1 / 7),
       u64(2.0 ** -537), u64(2.0 ** 512), u64(-65536.0), u64(1 - 2 ** -53),
       u64(1.0000000000000002), u64(5e-324), u64(-4.0), u64(9.0),
       u64(1.5), u64(1 / 49), u64(1e-22)]
WORDS = [0x00000000, 0x00000001, 0xffffffff, 0x80000000, 0x7fffffff,
         0x12345678, 0xfedcba98, 0x00ff00ff, 0x0f0f0f0f, 0x80808080,
         0x01020304, 0xaaaaaaaa, 0x55555555, 0x7fff8000, 0x00010000,
         0xdeadbeef]
FLOATS = [0x3f800000, 0xc0000000, 0x00000000, 0x80000000, 0x40490fdb,
          0xc2f70000, 0x00000001, 0x807fffff, 0x7f800000, 0xff800000,
          0x7fc00000, 0x4f800000, 0x3f000000, 0xbf7fffff, 0x477fe000,
          0x33800000]


def words(a, b):
    return [[a[i] & M32, a[i] >> 32, b[i] & M32, b[i] >> 32]
            for i in range(LANES)]


DOUBLES = [words(D_A, D_B), words(E_A, E_B)]
# v_div_scale never rescales (see the coverage document), so a divisor whose
# reciprocal overflows is left out: 3 stands in for the denormal one.
QUOTIENTS = words(E_A, [u64(3.0) if b == u64(5e-324) else b for b in E_B])
INTS = [[WORDS[i], WORDS[(i + 5) % LANES], WORDS[(i + 11) % LANES],
         WORDS[(3 * i + 2) % LANES]] for i in range(LANES)]
REALS = [[FLOATS[i], FLOATS[(i + 3) % LANES], FLOATS[(i + 7) % LANES],
          FLOATS[(5 * i + 1) % LANES]] for i in range(LANES)]

A, B = V(1), V(3)                   # the double pairs v1:v2 and v3:v4
X, Y, Z, W = V(1), V(2), V(3), V(4)


class Op:
    """Instructions whose results are read from v8.., and what they must be.

    `want` gets a lane's four input dwords and its number and returns the
    dwords from v8 on; a None entry is not checked.
    """

    def __init__(self, name, code, want):
        self.name, self.code, self.want = name, code, want


class MemOp(Op):
    """`want` also gets the model of the memory, and updates it."""


def d_op(name, code, fn):
    """A 64-bit result from the double operands a, b of the lane."""
    def want(i, _lane):
        r = fn(i[0] | i[1] << 32, i[2] | i[3] << 32)
        return [r & M32, r >> 32]
    return Op(name, code, want)


def w_op(name, code, fn):
    """A 32-bit result from the lane's input dwords."""
    return Op(name, code, lambda i, _lane: [fn(*i) & M32])


def q_op(name, code, fn):
    """A 64-bit result from the lane's input dwords."""
    def want(i, _lane):
        r = fn(*i) & M64
        return [r & M32, r >> 32]
    return Op(name, code, want)


# ----------------------------------------------------------------- f64 families

def f64_arithmetic():
    return [
        d_op('add', vop3(0x164, 8, A, B), add),
        d_op('mul', vop3(0x165, 8, A, B), mul),
        d_op('fma', vop3(0x14c, 8, A, B, A), lambda a, b: fma(a, b, a)),
        d_op('fma_sub', vop3(0x14c, 8, A, B, A, neg=4),
             lambda a, b: fma(a, b, a ^ SIGN)),
        d_op('min', vop3(0x166, 8, A, B), lambda a, b: minmax64(a, b, False)),
        d_op('max', vop3(0x167, 8, A, B), lambda a, b: minmax64(a, b, True)),
        d_op('add_inline', vop3(0x164, 8, A, 242),
             lambda a, b: add(a, u64(1.0))),
        d_op('add_modifiers', vop3(0x164, 8, A, B, mod_abs=1, neg=3),
             lambda a, b: add(a & ~SIGN ^ SIGN, b ^ SIGN)),
        d_op('mul_omod', vop3(0x165, 8, A, B, omod=2),
             lambda a, b: mul_omod(a, b, 4.0)),
        d_op('mul_clamp', vop3(0x165, 8, A, B, clamp=1),
             lambda a, b: clamp64(mul(a, b))),
    ]


def mul_omod(a, b, factor):
    r = mul(a, b)
    return r if isnan(r) else mul(r, u64(factor))


def f64_rounding():
    return [
        d_op('trunc', vop1(0x17, 8, A), lambda a, b: rounded(a, math.trunc)),
        d_op('ceil', vop1(0x18, 8, A), lambda a, b: rounded(a, math.ceil)),
        d_op('floor', vop1(0x1a, 8, A), lambda a, b: rounded(a, math.floor)),
        d_op('rndne', vop1(0x19, 8, A), lambda a, b: rounded(a, round)),
        d_op('fract', vop1(0x3e, 8, A), lambda a, b: fract(a)),
        d_op('floor_b', vop1(0x1a, 8, B), lambda a, b: rounded(b, math.floor)),
        d_op('rndne_b', vop1(0x19, 8, B), lambda a, b: rounded(b, round)),
    ]


def f64_roots():
    return [
        d_op('rcp', vop1(0x2f, 8, A), lambda a, b: div(u64(1.0), a)),
        d_op('sqrt', vop1(0x34, 8, A), lambda a, b: sqrt(a)),
        d_op('rsq', vop1(0x31, 8, A), lambda a, b: rsq(a)),
        d_op('rcp_b', vop1(0x2f, 8, B), lambda a, b: div(u64(1.0), b)),
        d_op('sqrt_b', vop1(0x34, 8, B), lambda a, b: sqrt(b)),
    ]


def f64_parts():
    def frexp_exp(a):
        x = f64(a)
        return math.frexp(x)[1] if math.isfinite(x) else 0

    def frexp_mant(a):
        x = f64(a)
        return u64(math.frexp(x)[0]) if math.isfinite(x) else a

    ops = [
        d_op('frexp_mant', vop1(0x3d, 8, A), lambda a, b: frexp_mant(a)),
        Op('frexp_exp', vop1(0x3c, 8, A),
           lambda i, _: [frexp_exp(i[0] | i[1] << 32) & M32]),
        Op('ldexp', vop3(0x168, 8, A, V(3)),
           lambda i, _: split(ldexp64(i[0] | i[1] << 32, signed(i[2])))),
        d_op('fixup', vop3(0x160, 8, A, B, A),
             lambda a, b: div_fixup(a, b, a)),
        d_op('fixup_swapped', vop3(0x160, 8, B, A, B),
             lambda a, b: div_fixup(b, a, b)),
    ]
    for n in (0, -3, 1100, -1100):
        ops.append(d_op('ldexp_%d' % n, s_mov(20, n) + vop3(0x168, 8, B, 20),
                        lambda a, b, n=n: ldexp64(b, n)))
    for segment in (0, 1, 7, 20):
        ops.append(d_op('trig_%d' % segment,
                        vop3(0x174, 8, A, K(segment)),
                        lambda a, b, s=segment: trig_preop(a, s)))
    return ops


def split(v):
    return [v & M32, v >> 32]


def f64_division():
    """The sequence a compiler emits for a / b."""
    den, num = B, A
    code = (vop3b(0x16e, 10, VCC, den, den, num) +      # s0 = div_scale(den)
            vop3b(0x16e, 12, VCC, num, den, num) +      # s1 = div_scale(num)
            vop1(0x2f, 14, V(10)))                      # r = rcp(s0)
    for _ in range(2):
        code += (vop3(0x14c, 16, V(10), V(14), 242, neg=1) +    # e = 1 - s0 r
                 vop3(0x14c, 14, V(14), V(16), V(14)))          # r += r e
    code += (vop3(0x165, 18, V(12), V(14)) +            # q = s1 r
             vop3(0x14c, 16, V(10), V(18), V(12), neg=1) +      # rem
             vop3(0x170, 18, V(16), V(14), V(18)) +     # div_fmas
             vop3(0x160, 8, V(18), den, num))           # div_fixup
    return [d_op('a_over_b', code, div)]


def conversions():
    return [
        Op('i32', vop1(0x03, 8, A), lambda i, _: [
            to_int(f64(i[0] | i[1] << 32), -2 ** 31, 2 ** 31 - 1) & M32]),
        Op('u32', vop1(0x15, 8, A), lambda i, _: [
            to_int(f64(i[0] | i[1] << 32), 0, M32)]),
        Op('f32', vop1(0x0f, 8, A), lambda i, _: [narrow(i[0] | i[1] << 32)]),
        Op('f32_b', vop1(0x0f, 8, B), lambda i, _: [narrow(i[2] | i[3] << 32)]),
        q_op('from_i32', vop1(0x04, 8, X), lambda x, *_: u64(float(signed(x)))),
        q_op('from_u32', vop1(0x16, 8, Z), lambda x, y, z, w: u64(float(z))),
        q_op('from_f32', vop1(0x10, 8, Y), lambda x, y, *_: widen(y)),
    ]


# ------------------------------------------------------------- integer families

def scalar_64():
    """SOP1/SOP2 on register pairs; every lane sees the same constants."""
    ops = []
    values = (0, 1, M64, 0x8000000000000000, 0x0123456789abcdef,
              0x00000000f0000000, 0x7fffffff00000000)

    def flbit(v):
        return 64 - v.bit_length() if v else M32

    def ffs(v):
        return (v & -v).bit_length() - 1 if v else M32

    def quadmask(v, bits):
        return sum(1 << n for n in range(bits // 4) if v >> 4 * n & 15)

    for n, v in enumerate(values):
        load = s_mov(12, v & M32) + s_mov(13, v >> 32)

        def emit(name, op, wide, fn, scc=None, load=load, v=v):
            code = load + s_mov(14, 0x11111111) + s_mov(15, 0x22222222)
            code += sopc(6, K(0), K(0))             # SCC = 1
            code += sop1(op, 14, 12)
            code += v_mov(8, 14) + v_mov(9, 15) if wide else v_mov(8, 14)
            code += sop2(10, 16, K(1), K(0)) + v_mov(10, 16)    # cselect
            flag = 1 if scc is None else scc

            def want(_i, _lane, fn=fn, v=v, wide=wide, flag=flag):
                r = fn(v)
                return ([r & M32, r >> 32 & M32 if wide else 0,
                         flag(r) if callable(flag) else flag])
            ops.append(Op('%s_%d' % (name, n), code, want))

        nonzero = lambda r: int(r != 0)
        emit('brev', 12, True,
             lambda v: int(format(v, '064b')[::-1], 2))
        emit('bcnt0', 14, False, lambda v: 64 - bin(v).count('1'), nonzero)
        emit('bcnt1', 16, False, lambda v: bin(v).count('1'), nonzero)
        emit('ff0', 18, False, lambda v: ffs(v ^ M64))
        emit('ff1', 20, False, ffs)
        emit('flbit_u', 22, False, flbit)
        emit('flbit_i', 24, False,
             lambda v: flbit(v ^ M64 if v >> 63 else v))
        emit('flbit_i32', 23, False,
             lambda v: (32 - ((v ^ M32) & M32 if v >> 31 & 1 else v & M32)
                        .bit_length()) if v & M32 not in (0, M32) else M32)
        emit('quadmask32', 44, False, lambda v: quadmask(v & M32, 32), nonzero)
        emit('quadmask64', 45, True, lambda v: quadmask(v, 64), nonzero)
        emit('bitreplicate', 59, True,
             lambda v: sum(3 << 2 * i for i in range(32) if v >> i & 1))
        emit('cmov_taken', 6, True, lambda v: v)

        # S_CMOV_B64 with SCC clear keeps the destination
        ops.append(Op('cmov_kept_%d' % n,
                      load + s_mov(14, 0x11111111) + s_mov(15, 0x22222222) +
                      sopc(6, K(0), K(1)) + sop1(6, 14, 12) +
                      v_mov(8, 14) + v_mov(9, 15),
                      lambda _i, _l: [0x11111111, 0x22222222]))
        for name, op, bit_op in (('bitset0', 28, lambda old, m: old & ~m),
                                 ('bitset1', 30, lambda old, m: old | m)):
            index = (13 * n + 5) % 64
            ops.append(Op('%s_%d' % (name, n),
                          load + s_mov(14, v & M32 ^ 0x5a5a5a5a) +
                          s_mov(15, v >> 32 ^ 0xa5a5a5a5) +
                          s_mov(16, index + 128) + sop1(op, 14, 16) +
                          v_mov(8, 14) + v_mov(9, 15),
                          lambda _i, _l, f=bit_op, v=v, at=index: split(
                              f(v ^ 0xa5a5a5a55a5a5a5a, 1 << at) & M64)))
        shift = (11 * n + 1) % 64
        ops.append(Op('ashr_%d' % n,
                      load + sop2(35, 14, 12, K(shift)) + v_mov(8, 14) +
                      v_mov(9, 15) + sop2(10, 16, K(1), K(0)) + v_mov(10, 16),
                      lambda _i, _l, v=v, s=shift: split(
                          signed(v, 64) >> s & M64) +
                      [int(signed(v, 64) >> s != 0)]))
        width, at = (9 * n + 3) % 64, (7 * n + 2) % 64
        ops.append(Op('bfm_%d' % n,
                      s_mov(12, width) + s_mov(13, at) +
                      sop2(37, 14, 12, 13) + v_mov(8, 14) + v_mov(9, 15),
                      lambda _i, _l, w=width, at=at: split(
                          ((1 << w) - 1) << at & M64)))
    return ops


def vector_64():
    value = lambda x, y: x | y << 32
    return [
        q_op('lshl', vop3(0x2ff, 8, Z, A),
             lambda x, y, z, w: value(x, y) << (z & 63)),
        q_op('lshr', vop3(0x300, 8, Z, A),
             lambda x, y, z, w: value(x, y) >> (z & 63)),
        q_op('ashr', vop3(0x301, 8, Z, A),
             lambda x, y, z, w: signed(value(x, y), 64) >> (z & 63)),
        q_op('lshl_inline', vop3(0x2ff, 8, K(36), A),
             lambda x, y, z, w: value(x, y) << 36),
        Op('mad_u64', vop3b(0x176, 8, 20, Z, W, A) + lane_bit(10, 20),
           lambda i, _: split(i[2] * i[3] + value(i[0], i[1]) & M64) +
           [(i[2] * i[3] + value(i[0], i[1])) >> 64]),
        q_op('mad_i64', vop3b(0x177, 8, NULL, Z, W, A),
             lambda x, y, z, w: signed(z) * signed(w) + value(x, y)),
    ]


def cube(x, y, z):
    """Major axis, face, and the face's S and T, as OpenGL lays a cube out."""
    ax, ay, az = abs(x), abs(y), abs(z)
    if az >= ax and az >= ay:
        face = 5 if z < 0 else 4
        ma, sc, tc = z, -x if face == 5 else x, -y
    elif ay >= ax:
        face = 3 if y < 0 else 2
        ma, sc, tc = y, x, -z if face == 3 else z
    else:
        face = 1 if x < 0 else 0
        ma, sc, tc = x, z if face == 1 else -z, -y
    return face, sc, tc, 2.0 * ma


CUBE = [(1.0, 0.5, 0.25), (-1.0, 0.5, 0.25), (0.5, 1.0, -0.25),
        (0.5, -1.0, 0.25), (0.25, 0.5, 1.0), (0.25, 0.5, -1.0),
        (2.0, -2.0, 1.0), (1.0, 1.0, 1.0), (-3.0, 0.0, 3.0), (0.0, 0.0, 0.0),
        (-0.0, 5.0, -5.0), (7.5, -7.25, 7.0), (-8.0, 8.0, -8.0),
        (1e-3, 1e3, -1.0), (4.0, 4.0, -2.0), (-6.0, -5.0, -4.0)]


DIRECTIONS = [[u32(c) for c in point] + [0] for point in CUBE]


def perm(s0, s1, sel):
    pair = s0 << 32 | s1
    out = 0
    for n in range(4):
        pick = sel >> 8 * n & 255
        if pick < 8:
            byte = pair >> 8 * pick & 255
        elif pick < 12:
            byte = 255 if pair >> (16 * (pick - 8) + 15) & 1 else 0
        else:
            byte = 0 if pick == 12 else 255
        out |= byte << 8 * n
    return out


def integer_leftovers():
    def flbit_i(x, *_):
        v = x ^ M32 if x >> 31 else x
        return 32 - v.bit_length() if v else M32

    ops = [w_op('ffbh_i32', vop1(0x3b, 8, X), flbit_i)]
    for name, sel in (('perm_low', 0x03020100), ('perm_high', 0x07060504),
                      ('perm_sign', 0x0b0a0908), ('perm_const', 0xff0d0c0c),
                      ('perm_mixed', 0x00050e02)):
        ops.append(w_op(name, s_mov(20, sel) + vop3(0x344, 8, X, Y, 20),
                        lambda x, y, z, w, sel=sel: perm(x, y, sel)))

    def pack_u8(x, byte, z, *_):
        sh = (byte & 3) * 8
        value = to_int(f32(x), 0, M32)
        return z & ~(0xff << sh) | min(value, 255) << sh

    ops.append(w_op('pack_u8', s_mov(20, 0x43430000) +      # 195.0
                    vop3(0x15e, 8, 20, Y, Z),
                    lambda x, y, z, w: pack_u8(0x43430000, y, z)))
    return ops


def cube_faces():
    ops = []
    for n, (name, op) in enumerate((('cubeid', 0x144), ('cubesc', 0x145),
                                    ('cubetc', 0x146), ('cubema', 0x147))):
        ops.append(w_op(name, vop3(op, 8, X, Y, Z),
                        lambda x, y, z, w, n=n:
                        u32(cube(f32(x), f32(y), f32(z))[n])))
    return ops


def float_leftovers():
    def fixup32(q, den, num):
        a, b, c = f32(q), f32(den), f32(num)
        sign = (den ^ num) & 0x80000000
        if math.isnan(c):
            return num
        if math.isnan(b):
            return den
        if (b == 0 and c == 0) or (math.isinf(b) and math.isinf(c)):
            return 0x7fc00000
        if b == 0 or math.isinf(c):
            return sign | 0x7f800000
        if math.isinf(b) or c == 0:
            return sign
        return sign | q & 0x7fffffff

    def frexp(x, part):
        v = f32(x)
        if not math.isfinite(v) or v == 0:
            return x if part == 0 else 0
        m, e = math.frexp(v)
        return u32(m) if part == 0 else e

    return [
        w_op('div_fixup', vop3(0x15f, 8, X, Y, Z),
             lambda x, y, z, w: fixup32(x, y, z)),
        w_op('frexp_mant', vop1(0x40, 8, X), lambda x, *_: frexp(x, 0)),
        w_op('frexp_exp', vop1(0x3f, 8, X), lambda x, *_: frexp(x, 1)),
    ]


# ---------------------------------------------------- byte sums and dot products

def bytes_of(v):
    return [v >> 8 * i & 255 for i in range(4)]


def sad(a, b, masked=False):
    return sum(abs(x - y) for x, y in zip(bytes_of(a), bytes_of(b))
               if y or not masked)


def sat(v, low, high, clamp):
    return max(low, min(high, v)) if clamp else v


def sums():
    ops = [w_op('lerp', vop3(0x14d, 8, X, Y, Z), lambda x, y, z, w: sum(
        (a + b + (c & 1)) >> 1 << 8 * n for n, (a, b, c) in
        enumerate(zip(bytes_of(x), bytes_of(y), bytes_of(z)))))]
    for clamp in (0, 1):
        def both(name, op, fn, clamp=clamp):
            ops.append(w_op('%s_%d' % (name, clamp),
                            vop3(op, 8, X, Y, Z, clamp=clamp),
                            lambda x, y, z, w, fn=fn, clamp=clamp:
                            sat(fn(x, y) + z, 0, M32, clamp)))

        both('sad_u8', 0x15a, sad)
        both('sad_hi', 0x15b, lambda x, y: sad(x, y) << 16)
        both('sad_u16', 0x15c, lambda x, y: abs((x & 0xffff) - (y & 0xffff)) +
             abs((x >> 16) - (y >> 16)))
    ops.append(w_op('msad', vop3(0x171, 8, X, Y, Z),
                    lambda x, y, z, w: z + sad(x, y, True)))

    def slide(x, y, ref, acc, masked, clamp):
        out = 0
        for n in range(4):
            v = sad((x | y << 32) >> 8 * n & M32, ref, masked)
            v = sat(v + (acc >> 16 * n & 0xffff), 0, 0xffff, clamp)
            out |= (v & 0xffff) << 16 * n
        return out

    for clamp in (0, 1):
        for name, op, masked in (('qsad', 0x172, False),
                                 ('mqsad', 0x173, True)):
            ops.append(q_op('%s_%d' % (name, clamp),
                            vop3(op, 8, A, Z, B, clamp=clamp),
                            lambda x, y, z, w, m=masked, c=clamp:
                            slide(x, y, z, z | w << 32, m, c)))
        regs = (0xfffffff0, 7, 0x80000000, M32)
        ops.append(Op('mqsad_u32_%d' % clamp,
                      sum((s_mov(20 + n, v) for n, v in enumerate(regs)), []) +
                      vop3(0x175, 8, A, Z, 20, clamp=clamp),
                      lambda i, _, c=clamp, regs=regs: [
                          sat(sad((i[0] | i[1] << 32) >> 8 * n & M32, i[2],
                                  True) + regs[n], 0, M32, c) & M32
                          for n in range(4)]))
    return ops


def dot(x, y, acc, bits, sign, clamp):
    def field(v, n):
        v = v >> n & (1 << bits) - 1
        return signed(v, bits) if sign else v

    total = (signed(acc) if sign else acc) + sum(
        field(x, n) * field(y, n) for n in range(0, 32, bits))
    low, high = (-2 ** 31, 2 ** 31 - 1) if sign else (0, M32)
    return sat(total, low, high, clamp) & M32


def dots():
    ops = []
    for op, bits, sign in ((0x14, 16, True), (0x15, 16, False),
                           (0x16, 8, True), (0x17, 8, False),
                           (0x18, 4, True), (0x19, 4, False)):
        for clamp in (0, 1):
            ops.append(w_op('dot%d_%d_%d' % (32 // bits, sign, clamp),
                            vop3p(op, 8, X, Y, Z, clamp=clamp),
                            lambda x, y, z, w, b=bits, s=sign, c=clamp:
                            dot(x, y, z, b, s, c)))
    ops.append(w_op('dot4c', v_mov(8, Z) + vop2(0x0d, 8, X, Y),
                    lambda x, y, z, w: dot(x, y, z, 8, True, 0)))

    return ops


def dot2_float():
    def dot2(x, y, z):
        def narrow32(v):
            return f32(u32(v))

        p = narrow32(f16(x) * f16(y))
        q = narrow32(f16(x >> 16) * f16(y >> 16))
        r = narrow32(narrow32(p + q) + f32(z))
        return 0x7fc00000 if math.isnan(r) else u32(r)

    return [w_op('dot2_f32_f16', vop3p(0x13, 8, X, Y, Z),
                 lambda x, y, z, w: dot2(x, y, z))]


# -------------------------------------------------------------- 16-bit leftovers

def half_nan(h):
    return h & 0x7fff > 0x7c00


def norm(x, sign):
    if math.isnan(x):
        return 0
    low, scale = (-1.0, 32767) if sign else (0.0, 65535)
    return round(f32(u32(max(low, min(1.0, x)) * scale))) & 0xffff


def fixup16(q, den, num):
    if half_nan(num):
        return num
    if half_nan(den):
        return den
    b, c = f16(den), f16(num)
    sign = (den ^ num) & 0x8000
    if (b == 0 and c == 0) or (math.isinf(b) and math.isinf(c)):
        return 0x7e00
    if b == 0 or math.isinf(c):
        return sign | 0x7c00
    if math.isinf(b) or c == 0:
        return sign
    return sign | q & 0x7fff


def ldexp16(h, n):
    if half_nan(h):
        return h | 0x200
    return u16(math.ldexp(f16(h), max(-100, min(100, n))))


def frexp16(h, part):
    if h & 0x7c00 == 0x7c00:
        return h if part == 0 else 0
    m, e = math.frexp(f16(h))
    return u16(m) if part == 0 else e & 0xffff


H = [0x3c00, 0xc000, 0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x7bff,
     0x7c00, 0xfc00, 0x7e00, 0x7c01, 0x3555, 0x4400, 0x3800, 0xfbff]
# two f16 (or int16) values in every dword of a lane, then a 32-bit number
HALVES = [[H[i] | H[(i + 9) % LANES] << 16,
           H[(i + 3) % LANES] | (i * 4099 + 40000 & 0xffff) << 16,
           H[(i + 6) % LANES] | (0xfff6 + i & 0xffff) << 16,
           (0x7ffffff0 + i * 5) & M32] for i in range(LANES)]


# f16 pairs and a normal f32 to add them to: the host GPU may flush f32
# denormals, as it does for every f32 instruction
ACCUMULATED = [[HALVES[i][0], HALVES[i][1],
                FLOATS[i] if FLOATS[i] & 0x7f800000 or
                not FLOATS[i] & 0x7fffffff else 0x3f800000, 0]
               for i in range(LANES)]


def halves():
    def keep(v):                    # the high half stays as preset
        return 0x5a5a0000 | v & 0xffff

    preset = v_mov(8, LIT) + [0x5a5a5a5a]
    ops = [
        w_op('ldexp', preset + vop2(0x3b, 8, X, Y),
             lambda x, y, *_: keep(ldexp16(x & 0xffff, signed(y, 16)))),
        w_op('frexp_mant', preset + vop1(0x59, 8, X),
             lambda x, *_: keep(frexp16(x & 0xffff, 0))),
        w_op('frexp_exp', preset + vop1(0x5a, 8, X),
             lambda x, *_: keep(frexp16(x & 0xffff, 1))),
        w_op('sat_pk', preset + vop1(0x62, 8, Y),
             lambda x, y, *_: keep(
                 max(0, min(255, signed(y, 16))) |
                 max(0, min(255, signed(y >> 16, 16))) << 8)),
        w_op('cvt_norm_i16', preset + vop1(0x63, 8, X),
             lambda x, *_: keep(norm(f16(x), True))),
        w_op('cvt_norm_u16', preset + vop1(0x64, 8, X),
             lambda x, *_: keep(norm(f16(x), False))),
        w_op('pknorm_i16', vop3(0x312, 8, X, Y),
             lambda x, y, *_: norm(f16(x), True) | norm(f16(y), True) << 16),
        w_op('pknorm_u16', vop3(0x313, 8, X, Y),
             lambda x, y, *_: norm(f16(x), False) | norm(f16(y), False) << 16),
        w_op('div_fixup', preset + vop3(0x35f, 8, X, Y, Z),
             lambda x, y, z, w: keep(fixup16(x & 0xffff, y & 0xffff,
                                             z & 0xffff))),
    ]
    for clamp in (0, 1):
        ops.append(w_op('mad_u32_u16_%d' % clamp,
                        vop3(0x373, 8, Z, Z, W, clamp=clamp),
                        lambda x, y, z, w, c=clamp:
                        sat((z & 0xffff) ** 2 + w, 0, M32, c)))
        ops.append(w_op('mad_i32_i16_%d' % clamp,
                        vop3(0x375, 8, Z, Y, W, clamp=clamp),
                        lambda x, y, z, w, c=clamp:
                        sat(signed(z, 16) * signed(y, 16) + signed(w),
                            -2 ** 31, 2 ** 31 - 1, c)))
    return ops


# -------------------------------------------------------------- memory families

def mem_byte(at):
    return (at * 73 + 29 ^ at >> 3) & 255


def initial_memory(size):
    return bytearray(mem_byte(i) for i in range(size))


def le(mem, at, n):
    return int.from_bytes(mem[at:at + n], 'little')


def put(mem, at, n, value):
    mem[at:at + n] = (value & (1 << 8 * n) - 1).to_bytes(n, 'little')


PRESET = 0xc3a55a3c                 # v8 before a partial load


def sub_dword(access, base):
    """Byte and short accesses; `access` encodes MUBUF or GLOBAL."""
    ops = []
    preset = v_mov(8, LIT) + [PRESET]

    def load(name, op, offset, size, sign, half=None):
        def want(i, lane, mem):
            v = le(mem, base + lane * STRIDE + offset, size)
            if sign:
                v = signed(v, 8 * size)
            if half is None:
                return [v & M32]
            return [PRESET & ~(0xffff << half) | (v & 0xffff) << half]
        ops.append(MemOp(name, preset + access(op, 8, offset, False), want))

    def store(name, op, offset, size, shift):
        def want(i, lane, mem):
            put(mem, base + lane * STRIDE + offset, size, i[0] >> shift)
            return []
        ops.append(MemOp(name, access(op, 1, offset, True), want))

    load('ubyte', 8, 1, 1, False)
    load('sbyte', 9, 3, 1, True)
    load('ushort', 10, 2, 2, False)
    load('sshort', 11, 6, 2, True)
    load('ushort_odd', 10, 7, 2, False)
    load('ubyte_d16', 32, 4, 1, False, 0)
    load('ubyte_d16_hi', 33, 5, 1, False, 16)
    load('sbyte_d16', 34, 9, 1, True, 0)
    load('sbyte_d16_hi', 35, 11, 1, True, 16)
    load('short_d16', 36, 12, 2, False, 0)
    load('short_d16_hi', 37, 14, 2, False, 16)
    store('store_byte', 24, 17, 1, 0)
    store('store_short', 26, 18, 2, 0)
    store('store_byte_hi', 25, 21, 1, 16)
    store('store_short_hi', 27, 23, 2, 16)
    load('readback', 12, 16, 4, False)
    load('readback_2', 12, 20, 4, False)
    return ops


def float_bits_less(a, b):
    x, y = f32(a), f32(b)
    return not math.isnan(x) and not math.isnan(y) and x < y


ATOMICS = (
    # name, opcode, new value from (old, data, compare)
    ('swap', 48, lambda o, d, c: d),
    ('cmpswap_hit', 49, lambda o, d, c: d if o == c else o),
    ('cmpswap_miss', 49, lambda o, d, c: d if o == c else o),
    ('add', 50, lambda o, d, c: o + d),
    ('sub', 51, lambda o, d, c: o - d),
    ('csub', 52, lambda o, d, c: o - d if o >= d else 0),
    ('smin', 53, lambda o, d, c: min(o, d, key=signed)),
    ('umin', 54, lambda o, d, c: min(o, d)),
    ('smax', 55, lambda o, d, c: max(o, d, key=signed)),
    ('umax', 56, lambda o, d, c: max(o, d)),
    ('and', 57, lambda o, d, c: o & d),
    ('or', 58, lambda o, d, c: o | d),
    ('xor', 59, lambda o, d, c: o ^ d),
    ('inc', 60, lambda o, d, c: 0 if o >= d else o + 1),
    ('dec', 61, lambda o, d, c: d if not o or o > d else o - 1),
    ('fcmpswap', 62, lambda o, d, c: d if f32(o) == f32(c) else o),
    ('fmin', 63, lambda o, d, c: d if float_bits_less(d, o) else o),
    ('fmax', 64, lambda o, d, c: d if float_bits_less(o, d) else o),
)


def atomics(access, base):
    """Each lane works on its own dword, then every lane on the same one."""
    ops = []
    for k, (name, op, new) in enumerate(ATOMICS):
        offset = 4 * k
        # compare with the old value (hit) or with something else (miss)
        compare = (access(12, 9, offset, False) if name != 'cmpswap_miss'
                   else v_mov(9, K(5)))

        def want(i, lane, mem, offset=offset, new=new, name=name):
            at = base + lane * STRIDE + offset
            old = le(mem, at, 4)
            data = i[0]
            comp = 5 if name == 'cmpswap_miss' else old
            put(mem, at, 4, new(old, data, comp))
            return [old]

        ops.append(MemOp(name, v_mov(8, X) + compare +
                         access(op, 8, offset, True, glc=1), want))

        def quiet(i, lane, mem, offset=offset, new=new, name=name):
            at = base + lane * STRIDE + offset
            old = le(mem, at, 4)
            comp = 5 if name == 'cmpswap_miss' else old
            put(mem, at, 4, new(old, i[1], comp))
            return [i[1]]           # without GLC the data register stays

        ops.append(MemOp(name + '_quiet', v_mov(8, Y) + compare +
                         access(op, 8, offset, True), quiet))
    return ops


def contended():
    """All sixteen lanes hit one dword: nothing may get lost."""
    ops = []
    for name, op, offset, step in (('add', 50, 96, 1), ('csub', 52, 100, -1),
                                   ('inc', 60, 104, 1)):
        data = K(1) if name != 'inc' else LIT
        code = v_mov(8, data) + ([M32] if data == LIT else [])
        code += mubuf(op, 8, offset, idxen=0)

        def want(i, lane, mem, offset=offset, step=step, op=op):
            old = le(mem, offset, 4)
            if op == 52:
                put(mem, offset, 4, old - 1 if old >= 1 else 0)
            else:
                put(mem, offset, 4, old + step)
            return []

        ops.append(MemOp(name, code, want))
    return ops


def buffer_access(op, vdata, offset, _store, glc=0):
    return mubuf(op, vdata, offset, glc=glc)


def global_access(op, vdata, offset, store, glc=0):
    # v6 = lane * STRIDE
    address = vop2(0x1a, 6, K(7), V(0))
    atomic = op >= 48
    if store and not atomic:
        return address + glob(op, vdata=vdata, offset=offset)
    if atomic:
        return address + glob(op, vdata=vdata, vdst=vdata, offset=offset,
                              glc=glc)
    return address + glob(op, vdst=vdata, offset=offset)


def buffer_sub_dword():
    ops = sub_dword(buffer_access, 0)
    ops.append(Op('out_of_range', v_mov(8, LIT) + [PRESET] + v_mov(7, K(64)) +
                  mubuf(8, 8, vaddr=7), lambda i, lane: [0]))
    return ops


# ------------------------------------------------------------------ control flow

def jumps():
    """Calls, computed jumps, subvector loops, indexed SGPRs, EXEC and swaps."""
    ops = []

    def fixed(name, code, values):
        ops.append(Op(name, code, lambda i, lane, v=values: v(lane)
                      if callable(v) else v))

    # s_call_b64 s14, sub ; v9 = v8 + 10 ; skip ; sub: v8 = 7 ; return
    fixed('call', sopk(22, 14, 2) + vop2(0x25, 9, K(10), V(8)) +
          sopp(2, 2) + v_mov(8, K(7)) + sop1(32, 0, 14), [7, 17])
    # the same through s_getpc_b64, s_add_u32 and s_swappc_b64
    fixed('swappc', sop1(31, 12, 0) + sop2(0, 12, 12, LIT) + [6 * 4] +
          sop2(4, 13, 13, K(0)) + sop1(33, 14, 12) +
          vop2(0x25, 9, K(10), V(8)) + sopp(2, 2) + v_mov(8, K(9)) +
          sop1(32, 0, 14), [9, 19])
    # s_setpc_b64 jumps over a write and a branch
    fixed('setpc', v_mov(8, K(1)) + sop1(31, 12, 0) +
          sop2(0, 12, 12, LIT) + [6 * 4] + sop2(4, 13, 13, K(0)) +
          sop1(32, 0, 12) + v_mov(8, K(2)) + sopp(2, 0) + v_mov(9, K(3)),
          [1, 3])
    # a subvector loop of a wave32 runs its body once and stores 0
    fixed('subvector', s_mov(14, 77) + sopk(27, 14, 2) +
          vop2(0x25, 8, K(5), V(8)) + sopk(28, 14, -2) + v_mov(9, 14), [5, 0])
    # with EXEC 0 the begin jumps past the loop
    fixed('subvector_idle', s_mov(12, 3) + s_mov(EXEC, 0) + sopk(27, 14, 3) +
          s_mov(12, 4) + sopk(28, 14, -3) + s_mov(EXEC, M32) + v_mov(8, 12),
          [3])
    setup = sum((s_mov(20 + n, 100 + n) for n in range(6)), [])
    fixed('movrels', setup + s_mov(M0, 2) + sop1(46, 26, 20) + v_mov(8, 26),
          [102])
    fixed('movreld', setup + s_mov(M0, 3) + sop1(48, 20, 21) + v_mov(8, 23) +
          v_mov(9, 20), [101, 100])
    fixed('movrels_b64', setup + s_mov(M0, 2) + sop1(47, 26, 20) +
          v_mov(8, 26) + v_mov(9, 27), [102, 103])
    fixed('movreld_b64', setup + s_mov(M0, 2) + sop1(49, 20, 24) +
          v_mov(8, 22) + v_mov(9, 23), [104, 105])
    # s23 = s21: source index 1, destination index 3
    fixed('movrelsd_2', setup + s_mov(M0, 1 | 3 << 16) + sop1(73, 20, 20) +
          v_mov(8, 23), [101])
    # exec & ~0 stays; exec & ~exec is empty; SCC says which
    fixed('andn1_wrexec', s_mov(12, 0) + sop1(70, 14, 12) +
          lane_bit(8, 14) + sop2(10, 16, K(1), K(0)) + v_mov(9, 16),
          [1, 1])
    fixed('andn2_wrexec', sop1(71, 14, EXEC) + sop2(10, 16, K(1), K(0)) +
          s_mov(EXEC, M32) + lane_bit(8, 14) + v_mov(9, 16), [0, 0])
    swap = v_mov(8, K(1)) + v_mov(9, K(2)) + v_mov(10, K(3))
    fixed('swap', swap + vop1(0x65, 8, V(9)), [2, 1, 3])
    half = lambda lane: [2, 1, 3] if lane < 8 else [1, 2, 3]
    fixed('swap_masked', swap + vopc(0xd4, K(8), V(0)) +
          vop1(0x65, 8, V(9)) + s_mov(EXEC, M32), half)
    # m0 = 1 moves both operands up one register
    fixed('swaprel', swap + s_mov(M0, 1 | 1 << 16) + vop1(0x68, 8, V(9)),
          [1, 3, 2])
    return ops


# ----------------------------------------------------------------------- harness

def shader(ops):
    code = mubuf(14, 1, srsrc=4)    # buffer_load_dword_xyzw v1, v0
    for k, op in enumerate(ops):
        code += sum((v_mov(8 + n, K(0)) for n in range(4)), [])
        code += op.code
        code += vop2(0x25, 5, LIT, V(0)) + [k * LANES]
        code += mubuf(30, 8, srsrc=0, vaddr=5)  # buffer_store_dword_xyzw
    return code + [0xbf810000, 0xbf9f0000]


def vsharp(base, stride, records):
    return [base, stride << 16, records,
            4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24]


class Base(sled.DelaySledBase):
    shaders = 0
    pointer = GLOBAL                    # in s[8:9]

    def dispatch(self, code, inputs):
        # Programs are cached by address until the guest invalidates the
        # instruction cache, so every shader gets its own.
        address = SHADER + 0x4000 * self.shaders
        self.shaders += 1
        self.assertLess(address, GLOBAL)
        self.qt.write_mem(address, eng.pack(code))
        self.qt.write_mem(IN, eng.pack(sum(inputs, [])))
        self.qt.write_mem(DONE, bytes(4))
        ring = ib.pkt3(0x76, [0x2e07 - 0x2c00, LANES, 1, 1])
        ring += ib.pkt3(0x76, [0x2e0c - 0x2c00, address >> 8, 0])
        ring += ib.pkt3(0x76, [0x2e12 - 0x2c00, 0, 16 << 1])
        ring += ib.pkt3(0x76, [0x2e40 - 0x2c00,
                               *vsharp(OUT, 16, self.records),
                               *vsharp(IN, 16, LANES),
                               self.pointer, 0, 0, 0,
                               *vsharp(MEM, STRIDE, LANES)])
        ring += ib.pkt3(0x15, [1, 1, 1, 1 | (1 << 15)])
        ring += ib.write_data(DONE, 0x600dcafe)
        self.gfx_submit(ring)
        return self.state().get('cp', {}).get('blocker', '')

    def run_family(self, ops, inputs):
        """One dispatch of the family's shader; checks every lane of every op."""
        self.records = len(ops) * LANES
        memory = {MEM: initial_memory(LANES * STRIDE),
                  GLOBAL: initial_memory(LANES * STRIDE)}
        for address, data in memory.items():
            self.qt.write_mem(address, bytes(data))
        self.qt.write_mem(OUT, eng.pack([0xdeadbeef] * 4 * self.records))
        self.assertEqual(self.dispatch(shader(ops), inputs), '')
        self.assertEqual(self.qt.read_mem(DONE, 4), eng.pack([0x600dcafe]))
        got = struct.unpack(f'<{4 * self.records}I',
                            self.qt.read_mem(OUT, 16 * self.records))
        wrong = []
        for k, op in enumerate(ops):
            for lane in range(LANES):
                want = self.expect(op, inputs[lane], lane, memory)
                have = got[4 * (k * LANES + lane):][:len(want)]
                if any(w is not None and w != h for w, h in zip(want, have)):
                    wrong.append('%s lane %d in %s: got %s want %s' % (
                        op.name, lane, [hex(v) for v in inputs[lane]],
                        [hex(v) for v in have], [hex(v) for v in want]))
        self.assertEqual(wrong[:12], [], '%d lanes differ' % len(wrong))
        for address, data in memory.items():
            self.assertEqual(self.qt.read_mem(address, len(data)).hex(),
                             bytes(data).hex(), hex(address))

    def expect(self, op, inputs, lane, memory):
        if isinstance(op, MemOp):
            return op.want(inputs, lane, memory[self.memory_of])
        return op.want(inputs, lane)

    def unknown(self):
        """An opcode nobody knows stops the dispatch; it is never skipped."""
        self.records = LANES
        self.qt.write_mem(OUT, eng.pack([0xdeadbeef] * 4 * LANES))
        ops = [Op('unknown', vop1(0x7f, 8, X), lambda i, lane: [])]
        blocker = self.dispatch(shader(ops), INTS)
        self.assertRegex(blocker, 'VOP1.*0x7f')
        self.assertEqual(self.qt.read_mem(OUT, 16 * LANES),
                         eng.pack([0xdeadbeef] * 4 * LANES))


    def outside_window(self):
        """
        A global access past the 64 KiB from the pointer cannot be served by the
        Vulkan window: the whole dispatch must move to the interpreter, with the
        same result, rather than drop the access.
        """
        self.records = LANES
        far = 0x30000
        self.qt.write_mem(GLOBAL + far, eng.pack(range(1000, 1000 + LANES)))
        self.qt.write_mem(OUT, eng.pack([0xdeadbeef] * 4 * LANES))
        ops = [Op('far', s_mov(20, far) + vop2(0x1a, 6, K(2), V(0)) +
                  vop2(0x25, 6, 20, V(6)) + glob(12, vdst=8),
                  lambda i, lane: [1000 + lane])]
        self.assertEqual(self.dispatch(shader(ops), INTS), '')
        got = struct.unpack(f'<{4 * LANES}I', self.qt.read_mem(OUT, 16 * LANES))
        self.assertEqual(list(got[::4]), list(range(1000, 1000 + LANES)))

    def lost_pointers(self):
        """
        Loads through pointers that lead nowhere find 0 and the program goes on:
        text taken for an address, a page that is not mapped, and between them
        lanes with a good pointer (RE3's reflections, run 470).
        """
        self.records = LANES
        self.qt.write_mem(GLOBAL, eng.pack(range(500, 500 + LANES)))
        self.qt.write_mem(OUT, eng.pack([0xdeadbeef] * 4 * LANES))
        bad = [(0x5f525348, 0x4c485643), (0x10000, 0x7e), (0x40, 0)]
        inputs = [list(bad[lane % 4]) if lane % 4 < 3 else
                  [GLOBAL + 4 * lane & 0xffffffff, GLOBAL >> 32]
                  for lane in range(LANES)]
        inputs = [row + [0] * (len(INTS[0]) - 2) for row in inputs]
        ops = [Op('lost', glob(12, vdst=8, vaddr=1, saddr=0x7d), None)]
        self.assertEqual(self.dispatch(shader(ops), inputs), '')
        self.assertEqual(self.qt.read_mem(DONE, 4), eng.pack([0x600dcafe]))
        got = struct.unpack(f'<{4 * LANES}I', self.qt.read_mem(OUT, 16 * LANES))
        self.assertEqual(list(got[::4]), [500 + lane if lane % 4 == 3 else 0
                                          for lane in range(LANES)])

    def table_before_output(self, offset):
        """
        A table right before the memory the shader writes: within 64 KiB of the
        pointer, but only a load that really gets there may involve it.
        """
        self.records = LANES
        self.pointer = OUT - 0x2000
        self.qt.write_mem(self.pointer, eng.pack(range(0x800)))
        self.qt.write_mem(OUT, eng.pack([0xdeadbeef] * 4 * LANES))
        ops = [Op('table', s_mov(20, offset) + vop2(0x1a, 6, K(2), V(0)) +
                  vop2(0x25, 6, 20, V(6)) + glob(12, vdst=8), None)]
        self.assertEqual(self.dispatch(shader(ops), INTS), '')
        got = struct.unpack(f'<{4 * LANES}I', self.qt.read_mem(OUT, 16 * LANES))
        self.assertEqual(list(got[::4]),
                         [at if at < 0x800 else 0xdeadbeef
                          for at in range(offset // 4, offset // 4 + LANES)])

    def family(self, name):
        build, inputs = FAMILIES[name]
        self.memory_of = GLOBAL if name.startswith('global') else MEM
        for n, batch in enumerate(inputs):
            with self.subTest(family=name, inputs=n):
                self.run_family(build(), batch)


FAMILIES = {
    'f64_arithmetic': (f64_arithmetic, DOUBLES),
    'f64_rounding': (f64_rounding, DOUBLES),
    'f64_roots': (f64_roots, DOUBLES),
    'f64_parts': (f64_parts, DOUBLES),
    'f64_division': (f64_division, [QUOTIENTS]),
    'conversions': (conversions, DOUBLES),
    'scalar_64': (scalar_64, [INTS]),
    'vector_64': (vector_64, [INTS, DOUBLES[0]]),
    'integer_leftovers': (integer_leftovers, [INTS]),
    'float_leftovers': (float_leftovers, [REALS]),
    'cube_faces': (cube_faces, [DIRECTIONS]),
    'sums': (sums, [INTS]),
    'dots': (dots, [INTS, HALVES]),
    'dot2_float': (dot2_float, [ACCUMULATED]),
    'halves': (halves, [HALVES]),
    'buffer_sub_dword': (buffer_sub_dword, [INTS]),
    'buffer_atomics': (lambda: atomics(buffer_access, 0), [INTS, REALS]),
    'buffer_contended': (contended, [INTS]),
    'global_sub_dword': (lambda: sub_dword(global_access, 0), [INTS]),
    'global_atomics': (lambda: atomics(global_access, 0), [INTS]),
    'jumps': (jumps, [INTS]),
}


class TestCorpusSoftware(Base):
    def test_families(self):
        for name in FAMILIES:
            self.family(name)

    def test_unknown_instruction(self):
        self.unknown()

    def test_global_outside_window(self):
        self.outside_window()

    def test_lost_pointers(self):
        self.lost_pointers()

    def test_table_before_output(self):
        self.table_before_output(0x100)
        self.table_before_output(0x2000 - 32)


class TestCorpusVulkan(Base):
    backend = 'vulkan'

    def test_families(self):
        for name in FAMILIES:
            with self.subTest(family=name):
                self.family(name)
                self.assertEqual(self.software_runs(), [], name)

    def test_unknown_instruction(self):
        self.unknown()
        self.assertRegex('\n'.join(self.software_runs()),
                         'unknown instruction VOP1 op 0x7f')

    def test_global_outside_window(self):
        self.outside_window()
        self.assertEqual(len(self.software_runs()), 1)

    def test_lost_pointers(self):
        self.lost_pointers()
        self.assertEqual(self.software_runs(), [])

    def test_table_before_output(self):
        self.table_before_output(0x100)
        self.assertEqual(self.software_runs(), [])
        self.table_before_output(0x2000 - 32)           # reaches the output
        self.assertEqual(len(self.software_runs()), 1)


def load_tests(_loader, _tests, _pattern):
    names = ('test_families', 'test_unknown_instruction',
             'test_global_outside_window', 'test_lost_pointers',
             'test_table_before_output')
    return unittest.TestSuite(
        [case(name) for case in (TestCorpusSoftware, TestCorpusVulkan)
         for name in names])


if __name__ == '__main__':
    unittest.main()
