# SPDX-License-Identifier: MIT
"""16-bit shader instructions on the software and Vulkan backends.

A compute shader runs each instruction on sixteen lanes of edge values (signed
zeros, denormals, infinities, NaNs) and a pixel shader runs a few of them on
every pixel position.  Both backends must produce the same bits, the Vulkan one
without handing anything to the software one.
"""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

SHADER, DATA, DONE = sled.SHADER, sled.DATA, sled.DONE
INPUT = DATA + 0x40000
LANES = 16
FILL = 0x5a5a5a5a               # a result half nobody writes keeps this

# Halves and f32 values, one of each a lane.
A = [0x3c00, 0xc000, 0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x7bff,
     0x7c00, 0xfc00, 0x7e00, 0x7c01, 0x3555, 0x4400, 0x3800, 0xfbff]
B = [0x4000, 0x3c00, 0x8000, 0x0000, 0x3800, 0x0001, 0x0400, 0x7bff,
     0xfc00, 0x3c00, 0x3c00, 0x7e22, 0x4200, 0xc400, 0xfd55, 0x0010]
C = [0x3c00, 0x0001, 0x8000, 0x8000, 0x0001, 0x3c00, 0x8400, 0xfbff,
     0x3c00, 0x7e11, 0x4000, 0x3c00, 0x3c01, 0x4000, 0x0001, 0xbc00]
F = [0x3f800000, 0xc0000000, 0x80000000, 0x33800000, 0x33000001, 0x477fefff,
     0x477ff000, 0x3f801000, 0x7f800000, 0xff800000, 0x7fabc000, 0x387fc000,
     0x38800000, 0x3f802000, 0x00800001, 0xc7800000]
HI = [B[(i + 5) % LANES] for i in range(LANES)]


def V(n):
    return 256 + n


ONE, HALF, LIT, VCC = 242, 240, 255, 106


def vop1(op, dst, src0):
    return [0x7e000000 | dst << 17 | op << 9 | src0]


def vop2(op, dst, src0, vsrc1):
    return [op << 25 | dst << 17 | (vsrc1 - 256) << 9 | src0]


def vop3(op, dst, s0, s1=0, s2=0, sel=0, mod_abs=0, neg=0, clamp=0, omod=0):
    return [0xd4000000 | op << 16 | clamp << 15 | sel << 11 | mod_abs << 8 | dst,
            s0 | s1 << 9 | s2 << 18 | omod << 27 | neg << 29]


def vop3p(op, dst, s0, s1, s2=0, sel=0, sel_hi=7, neg=0, neg_hi=0, clamp=0):
    return [0xcc000000 | op << 16 | clamp << 15 | (sel_hi >> 2) << 14 |
            sel << 11 | neg_hi << 8 | dst,
            s0 | s1 << 9 | s2 << 18 | (sel_hi & 3) << 27 | neg << 29]


R, X, Y, Z, FL = 8, V(1), V(2), V(3), V(4)


def preset(src):
    return vop1(0x01, R, src)


def compare(op, s0=X, s1=Y, sel=0):
    """v8 = 1 where the compare holds, else 0."""
    return (vop3(op, VCC, s0, s1, sel=sel) +
            vop3(0x101, R, 128, 129, VCC))


def operations():
    """(name, instruction words that leave the result in v8)."""
    ops = []

    def add(name, words):
        ops.append((name, words))

    add('add', vop2(0x32, R, X, Y))
    add('add_hi', vop3(0x132, R, X, Y, sel=0xb))
    add('sub', vop2(0x33, R, X, Y))
    add('subrev', vop2(0x34, R, X, Y))
    add('mul', vop2(0x35, R, X, Y))
    add('mul_neg_abs', vop3(0x135, R, X, Y, mod_abs=1, neg=3))
    add('mul_omod', vop3(0x135, R, X, Y, omod=3))
    add('add_clamp', vop3(0x132, R, X, Y, clamp=1))
    add('add_inline', vop2(0x32, R, ONE, Y))
    add('fmac', preset(Z) + vop2(0x36, R, X, Y))
    add('fmac_hi', preset(Z) + vop3(0x136, R, X, Y, sel=0xb))
    add('fmamk', vop2(0x37, R, X, Y) + [0x3555])
    add('fmaak', vop2(0x38, R, X, Y) + [0x0001])
    add('fma', vop3(0x34b, R, X, Y, Z))
    add('fma_hi', vop3(0x34b, R, X, Y, Z, sel=0xf))
    add('fma_omod', vop3(0x34b, R, X, Y, Z, omod=1, clamp=1))
    add('max', vop2(0x39, R, X, Y))
    add('min', vop2(0x3a, R, X, Y))
    add('max_hi', vop3(0x139, R, X, Y, sel=3))
    add('min3', vop3(0x351, R, X, Y, Z))
    add('max3', vop3(0x354, R, X, Y, Z))
    add('med3', vop3(0x357, R, X, Y, Z))
    add('pk_fmac', preset(Z) + vop2(0x3c, R, X, Y))
    add('dot2c', preset(FL) + vop2(0x02, R, X, Y))
    for op, name in ((0x54, 'rcp'), (0x55, 'sqrt'), (0x56, 'rsq'),
                     (0x57, 'log'), (0x58, 'exp'), (0x5b, 'floor'),
                     (0x5c, 'ceil'), (0x5d, 'trunc'), (0x5e, 'rndne'),
                     (0x5f, 'fract'), (0x60, 'sin'), (0x61, 'cos'),
                     (0x52, 'cvt_u16_f16'), (0x53, 'cvt_i16_f16'),
                     (0x50, 'cvt_f16_u16'), (0x51, 'cvt_f16_i16'),
                     (0x0b, 'cvt_f32_f16')):
        add(name, vop1(op, R, X))
    add('cvt_f32_f16_hi_neg', vop3(0x18b, R, X, sel=1, neg=1))
    add('pkrtz', vop2(0x2f, R, ONE, FL))
    add('pkrtz_lo', vop3(0x12f, R, FL, HALF))
    add('cvt_f16_f32', vop1(0x0a, R, FL))
    add('cvt_f16_f32_hi', vop3(0x18a, R, FL, sel=8))
    for op, name in ((0x303, 'add_u16'), (0x304, 'sub_u16'),
                     (0x305, 'mul_u16'), (0x307, 'lshr_b16'),
                     (0x308, 'ashr_i16'), (0x309, 'max_u16'),
                     (0x30a, 'max_i16'), (0x30b, 'min_u16'),
                     (0x30c, 'min_i16'), (0x30d, 'add_i16'),
                     (0x30e, 'sub_i16'), (0x314, 'lshl_b16')):
        add(name, vop3(op, R, X, Y))
        if op not in (0x305, 0x307, 0x308, 0x314):
            add(name + '_clamp_hi', vop3(op, R, X, Y, sel=0xb, clamp=1))
    for op, name in ((0x340, 'mad_u16'), (0x35e, 'mad_i16'),
                     (0x352, 'min3_i16'), (0x353, 'min3_u16'),
                     (0x355, 'max3_i16'), (0x356, 'max3_u16'),
                     (0x358, 'med3_i16'), (0x359, 'med3_u16')):
        add(name, vop3(op, R, X, Y, Z))
        add(name + '_clamp', vop3(op, R, X, Y, Z, clamp=1, sel=9))
    add('pack_b32_f16', vop3(0x311, R, X, Y, sel=1, neg=2))
    for op, name in ((0xc9, 'lt_f16'), (0xca, 'eq_f16'), (0xcf, 'o_f16'),
                     (0xe8, 'u_f16'), (0xee, 'nlt_f16'), (0xeb, 'ngt_f16'),
                     (0x89, 'lt_i16'), (0x8d, 'ne_i16'), (0xac, 'gt_u16'),
                     (0xaa, 'eq_u16')):
        add(name, compare(op))
    add('lt_f16_hi', compare(0xc9, sel=3))
    for mask in (0x001, 0x002, 0x00c, 0x030, 0x0c0, 0x300):
        add('class_f16_%x' % mask,
            vop3(0x8f, VCC, X, LIT) + [mask] + vop3(0x101, R, 128, 129, VCC))
    # packed int16 (0x00-0x0d), packed f16 (0x0e-0x12)
    for op in range(0x13):
        add('pk_%02x' % op, vop3p(op, R, X, Y, Z))
        add('pk_%02x_swapped' % op,
            vop3p(op, R, X, Y, Z, sel=5, sel_hi=2, clamp=1,
                  neg=1 if op >= 0x0e else 0, neg_hi=2 if op >= 0x0e else 0))
    add('pk_add_f16_inline', vop3p(0x0f, R, ONE, Y, sel_hi=2))
    add('pk_add_i16_literal', vop3p(0x02, R, LIT, Y) + [0x7fff0001])
    # fma_mix: f32 and f16 sources, f32 and f16 results
    add('mix_f32', vop3p(0x20, R, FL, FL, FL, sel_hi=0, neg=2, neg_hi=4))
    add('mix_f16src', vop3p(0x20, R, X, Y, FL, sel=2, sel_hi=3))
    add('mix_clamp', vop3p(0x20, R, X, Y, Z, clamp=1))
    add('mixlo', vop3p(0x21, R, X, FL, Z, sel_hi=5))
    add('mixhi', vop3p(0x22, R, X, Y, ONE, sel=1, sel_hi=3))
    for op, name in ((0x368, 'pknorm_i16'), (0x369, 'pknorm_u16'),
                     (0x36a, 'pk_u16_u32'), (0x36b, 'pk_i16_i32'),
                     (0x364, 'bcnt')):
        add(name, vop3(op, R, FL, X))
    add('msad', vop3(0x171, R, X, Y, Z))
    add('cvt_off', vop1(0x0e, R, X))
    add('bcnt_e32', vop2(0x22, R, FL, Y))
    # 64-bit compares read the pairs v1:v2 and v2:v3
    for op, name in ((0xa1, 'lt_i64'), (0xa4, 'gt_i64'), (0xe1, 'lt_u64'),
                     (0xe2, 'eq_u64'), (0x21, 'lt_f64'), (0x24, 'gt_f64'),
                     (0x27, 'o_f64'), (0x2e, 'nlt_f64')):
        add(name, compare(op))
    add('le_i64_inline', compare(0xa3, 193))
    add('gt_f64_inline', compare(0x24, ONE))
    for mask in (0x003, 0x03c, 0x3c0):
        add('class_f64_%x' % mask,
            vop3(0xa8, VCC, X, LIT) + [mask] + vop3(0x101, R, 128, 129, VCC))
    # s10 keeps EXEC while v_cmpx narrows it
    add('cmpx_gt_f16',
        preset(128) + [0xbe8a037e] + vop3(0xdc, 126, X, Y) +
        preset(135) + [0xbefe030a])
    return ops


def compute_shader(ops):
    code = [0xe0382000, 0x80010100]         # buffer_load_dword_xyzw v1, v0 idxen
    for k, (_, words) in enumerate(ops):
        code += vop1(0x01, R, LIT) + [FILL]
        code += words
        code += vop2(0x25, 9, LIT, V(0)) + [k * LANES]
        code += [0xe0702000, 0x80000809]    # buffer_store_dword v8, v9 idxen
    return code + [0xbf810000, 0xbf9f0000]


# Pixel position -> halves x + 0.5, y + 0.5 -> f16 maths -> four result bytes.
PS = (vop1(0x0a, 2, V(0)) +                     # v2.lo = f16(x)
      vop3(0x18a, 2, V(1), sel=8) +             # v2.hi = f16(y)
      vop2(0x35, 4, LIT, V(2)) + [0x2400] +     # v4.lo = x / 64
      vop3(0x135, 4, V(2), LIT, sel=9) + [0x2400] +     # v4.hi = y / 64
      vop3(0x34b, 5, V(4), V(4), LIT, sel=2) + [0x0001] +   # x * y + 2^-24
      vop1(0x55, 6, V(4)) +                     # sqrt
      vop3(0x1d6, 6, V(4), sel=9) +             # v6.hi = rsq(y / 64)
      vop3p(0x21, 5, V(4), V(6), V(5)) +                # mixlo
      vop3p(0x20, 14, V(4), V(5), ONE, sel=2, sel_hi=3) +
      vop3p(0x0f, 6, V(6), V(4)) +                      # pk_add_f16
      vop3(0x357, 7, V(5), V(6), V(4), sel=6) +         # med3
      vop3(0x311, 8, V(5), V(7)) +
      vop3(0x305, 9, V(2), V(2), sel=2) +       # integer ops on the bits
      vop3(0x30d, 9, V(6), V(2), sel=0xb, clamp=1) +
      vop3p(0x02, 9, V(9), V(4)) +                      # pk_add_i16
      vop2(0x1d, 8, V(9), V(8)) +               # xor
      vop2(0x1d, 8, V(14), V(8)) +
      vop1(0x11, 10, V(8)) + vop1(0x12, 11, V(8)) +
      vop1(0x13, 12, V(8)) + vop1(0x14, 13, V(8)) +
      sum((vop2(0x08, r, LIT, V(r)) + [0x3b808081]     # / 255
           for r in (10, 11, 12, 13)), []) +
      [0xf800080f, 0x0d0c0b0a, 0xbf810000])


def spirv_val(directory):
    """Validate every module the Vulkan backend translated, when we can."""
    modules = sorted(Path(directory).glob('*.spv'))
    assert modules, 'no SPIR-V was dumped'
    tool = shutil.which('spirv-val')
    for module in modules if tool else ():
        done = subprocess.run([tool, '--target-env', 'vulkan1.2', str(module)],
                              capture_output=True, text=True)
        assert done.returncode == 0, f'{module.name}: {done.stdout}{done.stderr}'


class Base(cd.Base):
    ps_inputs = 0

    def gfx_submit(self, words):
        if self.ps_inputs:              # SPI_PS_INPUT_ENA and _ADDR
            words = ib.pkt3(0x69, [0x1b3, self.ps_inputs, self.ps_inputs]) + words
        return super().gfx_submit(words)

    def on_both_backends(self, run):
        """run() in software, then in a new machine with Vulkan."""
        software = run()
        self.tearDown()
        self.backend = 'vulkan'
        with tempfile.TemporaryDirectory() as dumps:
            with mock.patch.dict(os.environ, PROSPERO_VK_DUMP_SPV=dumps):
                self.setUp()
            vulkan = run()
            self.assertEqual(self.software_runs(), [])
            spirv_val(dumps)
        return software, vulkan

    def compute(self, code, ops):
        inputs = []
        for i in range(LANES):
            inputs += [A[i] | HI[i] << 16, B[i] | A[(i + 3) % LANES] << 16,
                       C[i] | C[(i + 7) % LANES] << 16, F[i]]
        count = len(ops) * LANES
        self.qt.write_mem(SHADER, eng.pack(code))
        self.qt.write_mem(INPUT, eng.pack(inputs))
        self.qt.write_mem(DATA, eng.pack([0xdeadbeef] * count))
        self.qt.write_mem(DONE, bytes(4))
        sel = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24
        ring = ib.pkt3(0x76, [0x2e07 - 0x2c00, LANES, 1, 1])
        ring += ib.pkt3(0x76, [0x2e0c - 0x2c00, SHADER >> 8, 0])
        ring += ib.pkt3(0x76, [0x2e12 - 0x2c00, 0, 8 << 1])
        ring += ib.pkt3(0x76, [0x2e40 - 0x2c00,
                               DATA, 4 << 16, count, sel,
                               INPUT, 16 << 16, LANES, sel])
        ring += ib.pkt3(0x15, [1, 1, 1, 1 | (1 << 15)])
        ring += ib.write_data(DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.state().get('cp', {}).get('blocker', ''), '')
        self.assertEqual(self.qt.read_mem(DONE, 4), eng.pack([0x600dcafe]))
        got = struct.unpack(f'<{count}I', self.qt.read_mem(DATA, 4 * count))
        return {name: list(got[k * LANES:(k + 1) * LANES])
                for k, (name, _) in enumerate(ops)}


class TestF16Compute(Base):
    def test_compute(self):
        ops = operations()
        code = compute_shader(ops)
        software, vulkan = self.on_both_backends(
            lambda: self.compute(code, ops))
        for name, _ in ops:
            a, b = software[name], vulkan[name]
            if name == 'dot2c':         # an f32 NaN has no portable payload
                a, b = ([0x7fc00000 if v & 0x7fffffff > 0x7f800000 else v
                         for v in r] for r in (a, b))
            self.assertEqual([hex(v) for v in b], [hex(v) for v in a], name)
        # a few values the ISA fixes, so that both cannot be wrong together
        # RTZ rounds the midpoint down and saturates finite overflow.
        self.assertEqual(software['pkrtz'][6], 0x7bff3c00)
        self.assertEqual(software['pkrtz'][15], 0xfbff3c00)
        self.assertEqual(software['pkrtz_lo'][2], 0x38008000)
        self.assertEqual(software['pkrtz_lo'][3], 0x38000001)
        self.assertEqual(software['pkrtz_lo'][8], 0x38007c00)
        self.assertEqual(software['pkrtz_lo'][10], 0x38007f5e)
        hi = FILL & 0xffff0000
        self.assertEqual(software['add'][0], hi | 0x4200)       # 1 + 2
        self.assertEqual(software['add'][11], hi | 0x7e01)      # NaN quietened
        self.assertEqual(software['mul'][4], hi | 0x0000)       # 2^-25, to even
        self.assertEqual(software['min'][2], hi | 0x8000)       # -0 < +0
        self.assertEqual(software['cvt_f16_f32'][10], hi | 0x7f5e)
        self.assertEqual(software['cvt_f16_f32_hi'][0], 0x3c00 << 16 | FILL & 0xffff)
        self.assertEqual(software['cmpx_gt_f16'][1], 0)         # -2 > 1
        self.assertEqual(software['cmpx_gt_f16'][13], 7)        # 4 > -4


class TestF16Draw(Base):
    ps_inputs = 0x300                   # POS_X_FLOAT, POS_Y_FLOAT

    def test_draw(self):
        with mock.patch.object(cd, 'PS', PS):
            software, vulkan = self.on_both_backends(lambda: self.draw(2))
        pixels = struct.unpack(f'<{cd.SIZE * cd.SIZE}I', software)
        self.assertGreater(len(set(pixels)), 1000)
        self.assertEqual(software, vulkan)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestF16Compute('test_compute'),
                               TestF16Draw('test_draw')])


if __name__ == '__main__':
    unittest.main()
