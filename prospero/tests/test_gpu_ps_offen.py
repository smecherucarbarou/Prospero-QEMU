# SPDX-License-Identifier: MIT
"""A pixel shader that loads packed texels at a byte offset (TBUFFER_LOAD_FORMAT
with OFFEN), on both backends. RE3's scene has such a draw; in software it also
fetched every target it read back from the host GPU.
"""
import unittest

from prospero.tests import test_gpu_f16 as f
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_ps_wave as pw

SIZE = pw.SIZE
START = 8                               # first texel, in bytes
# 11 bits: 5 of exponent, 6 of mantissa; 10 bits: 5 and 5
E11, E10 = {0: 0, 64: 0x340, 191: 0x3a0, 255: 0x3c0}, {0: 0, 64: 0x1a0, 191: 0x1d0, 255: 0x1e0}
LEVELS = (0, 64, 191, 255)
TEXELS = [(LEVELS[i & 3], LEVELS[i >> 2 & 3], LEVELS[i >> 4 & 3]) for i in range(64)]


def shader():
    return [*f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)),       # pixel position
            *f.vop2(0x1a, 1, 128 + 3, f.V(1)),                  # v1 = y << 3
            *f.vop2(0x25, 0, f.V(0), f.V(1)),                   # v0 = x + v1
            *f.vop2(0x1b, 0, 128 + 63, f.V(0)),                 # v0 &= 63
            *f.vop2(0x1a, 0, 128 + 2, f.V(0)),                  # v0 <<= 2
            0xe8001000 | 36 << 19 | 2 << 16 | START, 0x80000400,    # v[4:6], v0, s[0:3]
            0xbf8c0000, *f.vop1(1, 7, 242), 0xf800080f, 0x07060504, 0xbf810000]


class Base(pw.Base):
    def loads(self):
        data = eng.pack([E11[r] | E11[g] << 11 | E10[b] << 22 for r, g, b in TEXELS])
        users = lambda va: [va + pw.TEXTURE, 0, START + len(data), 4 | 5 << 3 | 6 << 6 | 7 << 9 | 1 << 24]
        got = self.draw_lights(shader(), users, bytes(START) + data)
        want = b''.join(bytes([*reversed(TEXELS[(x + y * 8) & 63]), 255])
                        for y in range(SIZE) for x in range(SIZE))
        self.assertEqual(got, want)


class TestPsOffenSoftware(Base):
    def test_loads(self):
        self.loads()


class TestPsOffenVulkan(Base):
    backend = 'vulkan'

    def test_loads(self):
        self.loads()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestPsOffenSoftware('test_loads'), TestPsOffenVulkan('test_loads')])


if __name__ == '__main__':
    unittest.main()
