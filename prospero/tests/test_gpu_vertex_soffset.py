# SPDX-License-Identifier: MIT
"""Formatted vertex fetch with an SOFFSET register, on both backends.

The 4K video player's vertex shader fetches with SOFFSET = VCC_HI. The Vulkan
backend rejected that, and the software draw kept the GPU busy for over 4 s.
SOFFSET is added to the buffer's base address and is not range checked.
"""
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

VERTS, TARGET, FENCE = 0x4000, 0x10000, 0x2000
SIZE = 64
OLD, RED = b'\x11\x22\x33\x44', b'\0\0\xff\xff'
FULL = [0xbf800000, 0xbf800000, 0x40400000, 0xbf800000, 0xbf800000, 0x40400000]
NOWHERE = [0x41000000] * 6              # all three at (8, 8)

VS = [0xbeeb0304,                       # s_mov_b32 vcc_hi, s4
      0xe0042000, 0x6b000100,           # buffer_load_format_xy v1, v0, s[0:3], vcc_hi idxen
      0xbf8c3f70,                       # s_waitcnt
      0x7e060280, 0x7e0802f2,           # z = 0, w = 1
      0xf80008cf, 0x04030201, 0xbf810000]
PS = [0x7e000280, 0x7e0202f2, 0xf800080f, 0x01000001, 0xbf810000]


class Base(sled.DelaySledBase):
    def draw(self, soffset, records=3):
        """A triangle whose vertices start at VERTS + soffset."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(PS))
        self.qt.write_mem(pa + VERTS, eng.pack(NOWHERE * 8))
        self.qt.write_mem(pa + VERTS + soffset, eng.pack(FULL))
        self.qt.write_mem(pa + TARGET, OLD * SIZE * SIZE)
        self.qt.write_mem(pa + FENCE, bytes(4))
        vsharp = [va + VERTS, 8 << 16, records,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, soffset])
        words += ib.pkt3(0x69, [0x318, (va + TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        words += ib.pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        return self.qt.read_mem(pa + TARGET, SIZE * SIZE * 4)

    def offsets(self):
        # 100 is not a multiple of the 8-byte stride
        for soffset in (0, 100):
            self.assertEqual(self.draw(soffset), RED * SIZE * SIZE, soffset)
        # past NUM_RECORDS every vertex reads (0, 0): nothing is drawn
        self.assertEqual(self.draw(100, records=0), OLD * SIZE * SIZE)


class TestSoffsetSoftware(Base):
    def test_soffset(self):
        self.offsets()


class TestSoffsetVulkan(Base):
    backend = 'vulkan'

    def test_soffset(self):
        self.offsets()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestSoffsetSoftware('test_soffset'),
                               TestSoffsetVulkan('test_soffset')])


if __name__ == '__main__':
    unittest.main()
