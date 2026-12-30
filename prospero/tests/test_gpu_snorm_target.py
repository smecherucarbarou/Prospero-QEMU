# SPDX-License-Identifier: MIT
"""Colour targets with 16-bit channels, on both backends.

RE3 draws to one (16_16_16_16_SNORM, 1920x2160) on its add-on screen. The
Vulkan backend rejected the format, one draw took 11 s in software and the
guest reset the GPU (run 435).
"""
import struct
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE = vs.SIZE
# -2.0 (clamped), 0.25, -0.25, 1.0
PS = [0x7e0002f5, 0x7e0202ff, 0x3e800000, 0x7e0402ff, 0xbe800000, 0x7e0602f2,
      0xf800080f, 0x03020100, 0xbf810000]
DRAWN = (-0x7fff, 0x2000, -0x2000, 0x7fff)
OLD = (-0x8000, 1, -1, 0x1234)          # -0x8000 is -1.0 too: must stay as it is


class Base(vs.Base):
    def target(self, fmt, ncomp, number=1):
        """Draw the upper rows; the others are loaded and stored back."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        old, drawn = (struct.pack('<%dh' % ncomp, *t[:ncomp]) for t in (OLD, DRAWN))
        if number == 0:                         # unsigned: -2.0 becomes 0
            drawn = struct.pack('<4H', 0, 0x4000, 0, 0xffff)[:2 * ncomp]
        elif number == 7:
            drawn = struct.pack('<4e', -2.0, 0.25, -0.25, 1.0)[:2 * ncomp]
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(PS))
        self.qt.write_mem(pa + vs.VERTS, eng.pack(vs.FULL))
        pitch = max(SIZE, 256 // len(old))      # rows are 256 byte aligned
        self.qt.write_mem(pa + vs.TARGET, old * pitch * SIZE)
        self.qt.write_mem(pa + vs.FENCE, bytes(4))
        vsharp = [va + vs.VERTS, 8 << 16, 3,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0,
                                fmt << 2 | number << 8])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [0x0c, 0, (SIZE // 2) << 16 | SIZE])
        words += ib.pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        row = drawn * SIZE + old * (pitch - SIZE)
        self.assertEqual(self.qt.read_mem(pa + vs.TARGET, pitch * SIZE * len(old)),
                         row * (SIZE // 2) + old * (pitch * SIZE // 2), (fmt, number))

    def targets(self):
        self.target(12, 4)                      # 16_16_16_16
        for number in (0, 1, 7):
            self.target(2, 1, number)           # 16
            self.target(5, 2, number)           # 16_16


class TestSnormTargetSoftware(Base):
    def test_target(self):
        self.targets()


class TestSnormTargetVulkan(Base):
    backend = 'vulkan'

    def test_target(self):
        self.targets()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestSnormTargetSoftware('test_target'),
                               TestSnormTargetVulkan('test_target')])


if __name__ == '__main__':
    unittest.main()
