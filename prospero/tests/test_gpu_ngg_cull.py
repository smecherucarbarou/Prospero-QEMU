# SPDX-License-Identifier: MIT
"""NGG programs that cull in LDS, and stencil operations that write a value.

RE3 draws its models so: the program puts the positions of its group in LDS,
drops back faces, compacts what is left and exports it. Here a group is one
vertex without a primitive, which leaves nothing to drop.
"""
import os
import unittest

from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_pm4 as pm4

pkt3 = pm4.pkt3
SIZE, PIXELS = pm4.SIZE, pm4.PIXELS
NGG = 0x3600

CULL = [
    0x7e000305,                             # v0 = v5, the vertex
    # a full screen triangle in v1..v4, its z 0.5
    0x7e0202f3, 0x7e0402f3, 0x7e0602f0, 0x7e0802f2, 0x7e0a02ff, 0x40400000,
    0x7d840081, 0x02020b01, 0x7d840082, 0x02040b02,
    0xd765000a, 0x000100c1,                 # v10 = v_mbcnt_lo_u32_b32(-1, 0)
    0xd766000a, 0x000214c1,                 # v10 = v_mbcnt_hi_u32_b32(-1, v10)
    0x9382ff03, 0x00080008,                 # s2 = the group's primitives
    0x1616148c,                             # v11 = 12 * v10
    0xd8384140, 0x0002010b,                 # ds_write2_b32 v11, v1, v2, 64, 65
    0x7e020280, 0x7e040280,                 # v1 = v2 = 0
    0x7e120280,                             # v9 = 0
    0x7da81402,                             # v_cmpx_gt_u32 s2, v10
    0x7e120281,                             # v9 = 1: the primitive survives
    0xbefe04c1,                             # exec = -1
    0xbe8103ff, 0x0fac03ac,                 # s1 = left over from before
    0x7d8a12f9, 0x06868080,                 # s[0:1] = v9 != 0, as SDWA
    0xbe881000,                             # s8 = s_bcnt1_i32_b64 s[0:1]
    0x8709ff03, 0xff,                       # s9 = the group's vertices
    # nothing was dropped if as many survive: s0 = s8 != s2 ? 0 : s9
    0xbf070208, 0x85000980,
    # reductions over the group; the other lanes are empty
    0x7e180287,                             # v12 = 7
    0x381818fa, 0xff09110c,                 # v12 |= v12 of the lane below
    0xd778100e, 0x0305830c,                 # v14 = v_permlanex16_b32 v12, -1, -1
    0xd7600015, 0x00013f0c,                 # s21 = v_readlane_b32 v12, 31
    0xd8dc4140, 0x0100000b,                 # ds_read2_b32 v[1:2], v11, 64, 65
    0x06020215,                             # v1 += s21, 0.0
    0x7da81400,                             # v_cmpx_gt_u32 s0, v10
    0xf80008cf, 0x04030201,                 # exp pos0 v1, v2, v3, v4 done
    0xbefe04c1, 0xbf810000]

# as RE3's: with no primitive left (s8) there are no parameters to export
PARAMS = CULL[:-2] + [
    0xbf070880, 0xbf840002,                 # if (s8 != 0)
    0xf800020f, 0x04040404,                 #     exp param0 v4, v4, v4, v4
    0xbefe04c1, 0xbf810000]
PARAM_PS = [
    0xbefc0302,                             # m0 = s2
    0xc8080000, 0xc8090001,                 # v2 = attr0.x at the barycentrics v0, v1
    0xf800080f, 0x02020202, 0xbf810000]     # exp mrt0 v2, v2, v2, v2

KEEP, ZERO, ONES, REPLACE_TEST, REPLACE_OP, INC, DEC, INVERT = range(8)
LESS, EQUAL, ALWAYS = 1, 2, 7
OLD = 0x0b
# function, (fail, depth pass, depth fail), reference, compared, written, value
STENCIL = [
    (ALWAYS, (KEEP, REPLACE_OP, KEEP), 0x0c, 0x00, 0xff, 0x0c),     # as RE3's
    (ALWAYS, (KEEP, REPLACE_OP, KEEP), 0x33, 0xff, 0xff, 0x5a),
    (ALWAYS, (KEEP, REPLACE_TEST, KEEP), 0x33, 0xff, 0x0f, 0x5a),
    (ALWAYS, (KEEP, ONES, KEEP), 0x33, 0xff, 0xf0, 0x5a),
    (EQUAL, (KEEP, REPLACE_OP, KEEP), 0x0b, 0x0f, 0xf0, 0xa0),      # bits apart
    (EQUAL, (REPLACE_OP, KEEP, KEEP), 0x04, 0x0f, 0xf0, 0x70),      # where it fails
    (ALWAYS, (KEEP, INC, KEEP), 0, 0xff, 0xff, 1),
    (ALWAYS, (KEEP, ZERO, KEEP), 0, 0xff, 0xff, 1),
    (EQUAL, (KEEP, REPLACE_OP, KEEP), 0x0b, 0xff, 0xff, 0x44),      # not in Vulkan
]
IN_SOFTWARE = 1                             # the last


def stencil_result(func, ops, ref, mask, write, value):
    passed = {ALWAYS: True, EQUAL: (ref & mask) == (OLD & mask)}[func]
    op = ops[1] if passed else ops[0]
    new = {KEEP: OLD, ZERO: 0, ONES: 0xff, REPLACE_TEST: ref, REPLACE_OP: value,
           INC: min(OLD + value, 255)}[op]
    return OLD & ~write | new & write


class NggCull(pm4.Pm4):
    def test_cull(self):
        self.qt.write_mem(self.pa + NGG, eng.pack(CULL))
        words = self.draw_state() + pkt3(0x76, [0x48, 0, 0])
        words += pkt3(0x76, [0xc8, (self.va + NGG) >> 8, 0])        # SPI_SHADER_PGM_LO_ES
        self.run_draws(words + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.software_lines(), [])

    def test_params(self):
        self.qt.write_mem(self.pa + NGG, eng.pack(PARAMS))
        self.qt.write_mem(self.pa + NGG + 0x200, eng.pack(PARAM_PS))
        words = self.draw_state() + pkt3(0x76, [0x48, 0, 0])
        words += pkt3(0x76, [0xc8, (self.va + NGG) >> 8, 0])
        words += pkt3(0x76, [8, (self.va + NGG + 0x200) >> 8, 0])
        words += pkt3(0x69, [0x1b3, 2, 2])                          # perspective barycentrics
        self.run_draws(words + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.software_lines(), [])

    def test_stencil_values(self):
        for n, (func, ops, ref, mask, write, value) in enumerate(STENCIL):
            with self.subTest(case=n):
                self.qt.write_mem(self.pa + pm4.STENCIL, bytes([OLD]) * 0x10000)
                refmask = ref | mask << 8 | write << 16 | value << 24
                words = self.draw_state(stencil=True, htile=False)
                words += pkt3(0x69, [0x200, 1 | func << 8])
                words += pkt3(0x69, [0x10b, ops[0] | ops[1] << 4 | ops[2] << 8, refmask, refmask])
                self.run_draws(words + self.auto_draw())
                want = stencil_result(func, ops, ref, mask, write, value)
                got = self.qt.read_mem(self.pa + pm4.STENCIL, 0x10000)
                self.assertNotEqual(want, OLD)
                self.assertEqual((got.count(want), got.count(OLD)), (PIXELS, 0x10000 - PIXELS))
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(len(self.software_lines()), IN_SOFTWARE)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(map(NggCull, ('test_cull', 'test_params', 'test_stencil_values')))


if __name__ == '__main__':
    unittest.main()
