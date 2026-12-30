# SPDX-License-Identifier: MIT
"""VGPRs that a pixel shader keeps in LDS (DS_*_ADDTID_B32), on both backends.

RE3's largest materials do this: M0 = 0 and one 256-byte row per register, so
a lane sees only its own dword. The host has no LDS in a fragment shader.
"""
import unittest

from prospero.tests import test_gpu_f16 as f
from prospero.tests import test_gpu_ps_wave as pw

SIZE = pw.SIZE


def ds(op, row, vdst=0, data=0):
    return [0xd8000000 | op << 18 | row << 8, vdst << 24 | data << 8]


M0_ZERO = 0xb07c0000                    # s_movk_i32 m0, 0


def shader(m0=M0_ZERO):
    return [*f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)),       # pixel position
            0xbe94047e, m0,                                     # s_mov_b64 s20, exec
            *ds(0xb0, 0, data=0), *ds(0xb0, 3, data=1),
            *f.vop2(0x1b, 2, 129, f.V(0)),                      # v2 = x & 1
            0x7daa0480,                                         # v_cmpx_ne_u32 0, v2
            *ds(0xb0, 3, data=0),                               # odd columns only
            0xbefe0414, 0xbf800000,                             # s_mov_b64 exec, s20
            *f.vop1(1, 0, 128), *f.vop1(1, 1, 128), *f.vop1(1, 2, 128),
            *ds(0xb1, 3, vdst=4), *ds(0xb1, 0, vdst=5),
            0xbf8c0000,
            *f.vop1(6, 4, f.V(4)), *f.vop1(6, 5, f.V(5)),
            *f.vop2(8, 4, f.LIT, f.V(4)), 0x3b808081,           # / 255
            *f.vop2(8, 5, f.LIT, f.V(5)), 0x3b808081,
            *f.vop1(1, 6, 128), *f.vop1(1, 7, 242),
            0xf800080f, 0x07060504, 0xbf810000]


class Base(pw.Base):
    def spills(self):
        want = b''.join(bytes([0, x, x if x & 1 else y, 255])
                        for y in range(SIZE) for x in range(SIZE))
        self.assertEqual(self.draw_lights(shader()), want)


class TestPsSpillSoftware(Base):
    def test_spills(self):
        self.spills()


class TestPsSpillVulkan(Base):
    backend = 'vulkan'

    def test_spills(self):
        self.spills()
        self.assertEqual(self.software_runs(), [])

    def test_other_base(self):
        """With an unknown M0, lanes could share a dword."""
        self.draw_lights(shader(0xbefc0304))                    # s_mov_b32 m0, s4
        self.assertIn('unsupported LDS allocation', ' '.join(self.software_runs()))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestPsSpillSoftware('test_spills'),
                               *map(TestPsSpillVulkan, ('test_spills', 'test_other_base'))])


if __name__ == '__main__':
    unittest.main()
