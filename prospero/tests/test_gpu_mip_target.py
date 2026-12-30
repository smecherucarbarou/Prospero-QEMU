# SPDX-License-Identifier: MIT
"""Draws to every mip level and face of a cube map, on both backends.

RE3 renders its environment maps like this (256x256, five levels, 64K_R_X).
Levels 2 to 4 share a tile, which no colour target could address: the queue
stopped for good (run 451).
"""
import struct
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

WIDTH, LEVELS, FACES = 256, 5, 3
CUBE, SLICE_BYTES = 0x80000, 0x60000
COMMANDS = 0x20000
LEVEL_AT = (0x20000, 0x10000, 0, 0, 0)
ORIGIN = ((0, 0), (0, 0), (64, 0), (0, 64), (32, 0))
# Which bits of x | y << 12 each address bit from 2 on is the XOR of
MASKS = (1, 2, 0x1000, 0x2000, 0x4000, 4, 0x8008, 0x10010, 0x20040, 0x40020, 0x8000, 0x10,
         0x40000, 0x40)
PS = [0x7e000280, 0x7e0202f2, 0x7e040280, 0x7e0602f2, 0xf800080f, 0x03020100, 0xbf810000]
GREEN = 0xff00ff00


def offset(level, face, x, y):
    x, y = x + ORIGIN[level][0], y + ORIGIN[level][1]
    n = (y >> 7) * (max(WIDTH >> level, 128) // 128) + (x >> 7)
    xy, out = x & 127 | (y & 127) << 12, 0
    for bit, mask in enumerate(MASKS):
        out |= (bin(xy & mask).count('1') & 1) << bit + 2
    out ^= int('{:04b}'.format(face)[::-1], 2) << 8
    return face * SLICE_BYTES + LEVEL_AT[level] + (n << 16) + out


class Base(vs.Base):
    def levels(self):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(PS))
        self.qt.write_mem(pa + vs.VERTS, eng.pack(vs.FULL))
        self.qt.write_mem(pa + vs.FENCE, bytes(4))
        size = FACES * SLICE_BYTES
        old = struct.pack('<%dI' % (size // 4), *range(size // 4))
        self.qt.write_mem(pa + CUBE, old)
        want = bytearray(old)
        vsharp = [va + vs.VERTS, 8 << 16, 3, 4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [0x3b0, (LEVELS - 1) << 28 | (WIDTH - 1) << 14 | (WIDTH - 1)])
        words += ib.pkt3(0x69, [0x3b8, 1 << 24 | 27 << 14])
        for level in range(LEVELS):
            for face in range(FACES):
                n = WIDTH >> level
                w, h = n - n // 4, n // 2           # a part, to see both directions
                words += ib.pkt3(0x69, [0x318, (va + CUBE) >> 8, 0, 0,
                                        level << 26 | face << 13 | face, 10 << 2])
                words += ib.pkt3(0x69, [0x0c, 0, h << 16 | w])
                words += ib.pkt3(0x2d, [3, 2])
                for y in range(h):
                    for x in range(w):
                        struct.pack_into('<I', want, offset(level, face, x, y), GREEN)
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa + COMMANDS, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va + COMMANDS, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]), self.state())
        got = self.qt.read_mem(pa + CUBE, size)
        if got != want:
            bad = [i for i in range(0, size, 4) if got[i:i + 4] != want[i:i + 4]]
            self.fail('%d words differ, first at 0x%x' % (len(bad), bad[0]))


class TestMipTargetSoftware(Base):
    def test_levels(self):
        self.levels()


class TestMipTargetVulkan(Base):
    backend = 'vulkan'

    def test_levels(self):
        self.levels()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestMipTargetSoftware('test_levels'),
                               TestMipTargetVulkan('test_levels')])


if __name__ == '__main__':
    unittest.main()
