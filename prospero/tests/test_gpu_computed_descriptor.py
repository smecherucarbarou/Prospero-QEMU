# SPDX-License-Identifier: MIT
"""Vertex buffers whose descriptor the shader computes, on both backends.

The 4K video player's vertex shader picks its V# from a table with an offset
made by bit field extracts, shifts and a scalar select. The Vulkan backend
rejected that; the software draw took up to 24 s and ShellCore then killed the
shell for missing its heartbeat.
"""
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

VERTS, TABLE, TARGET, FENCE = 0x4000, 0x6000, 0x10000, 0x2000
EMPTY = 0x5000                          # vertices that draw nothing
SIZE = 64
OLD, RED = b'\x11\x22\x33\x44', b'\0\0\xff\xff'
FULL = [0xbf800000, 0xbf800000, 0x40400000, 0xbf800000, 0xbf800000, 0x40400000]

# s[0:1] table, s2 = index << 4 | byte offset << 12, s3 = 0: use the index
VS = [0x9385ff02, 0x00040004,           # s_bfe_u32 s5, s2, 4 bits at 4
      0x8f058405,                       # s_lshl_b32 s5, s5, 4
      0xbf068003,                       # s_cmp_eq_u32 s3, 0
      0x85059005,                       # s_cselect_b32 s5, s5, 16
      0xf4080200, 0x0a000000,           # s_load_dwordx4 s[8:11], s[0:1], s5
      0x9486ff02, 0x0008000c,           # s_bfe_u64 s[6:7], s[2:3], 8 bits at 12
      0xbf8cc07f,                       # s_waitcnt
      0xe0042000, 0x06020100,           # buffer_load_format_xy v1, v0, s[8:11], s6 idxen
      0xbf8c3f70,                       # s_waitcnt
      0x7e060280, 0x7e0802f2,           # z = 0, w = 1
      0xf80008cf, 0x04030201, 0xbf810000]
PS = [0x7e000280, 0x7e0202f2, 0xf800080f, 0x01000001, 0xbf810000]


class Base(sled.DelaySledBase):
    vs_at = 0x3000

    def draw(self, index, soffset=0, fixed=0, full=2):
        """Only table entry `full` holds a triangle, at VERTS + soffset."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + self.vs_at, eng.pack(VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(PS))
        self.qt.write_mem(pa + EMPTY, eng.pack([0x41000000] * 256))
        self.qt.write_mem(pa + VERTS, eng.pack([0x41000000] * 256))
        self.qt.write_mem(pa + VERTS + soffset, eng.pack(FULL))
        for i in range(4):
            base = va + (VERTS if i == full else EMPTY)
            self.qt.write_mem(pa + TABLE + i * 16, eng.pack(
                [base, 8 << 16, 3,
                 4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]))
        self.qt.write_mem(pa + TARGET, OLD * SIZE * SIZE)
        self.qt.write_mem(pa + FENCE, bytes(4))
        words = ib.pkt3(0x76, [0x48, (va + self.vs_at) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, va + TABLE, 0,
                                index << 4 | soffset << 12, fixed, 0])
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

    def check(self):
        red, old = RED * SIZE * SIZE, OLD * SIZE * SIZE
        self.assertEqual(self.draw(2), red)
        self.assertEqual(self.draw(3), old)
        self.assertEqual(self.draw(2, soffset=100), red)
        self.assertEqual(self.draw(2, fixed=1), old)        # entry 1 instead
        self.assertEqual(self.draw(2, fixed=1, full=1), red)


class TestComputedSoftware(Base):
    def test_computed(self):
        self.check()


class TestComputedVulkan(Base):
    backend = 'vulkan'

    def test_computed(self):
        self.check()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestComputedSoftware('test_computed'),
                               TestComputedVulkan('test_computed')])


if __name__ == '__main__':
    unittest.main()
