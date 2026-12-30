# SPDX-License-Identifier: MIT
"""Restart indices end a strip or a list, on both backends.

Neither backend knew GE_MULTI_PRIM_IB_RESET_EN: the index was fetched as a
vertex and joined separate strips with smeared triangles.
"""
import struct
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE = vs.SIZE
INDICES = 0x4800
BANDS = [(-1.0, -0.5), (0.5, 1.0)]      # left and right quarter of the target
VERTS = [v for l, r in BANDS for v in ((l, -1.0), (r, -1.0), (l, 1.0), (r, 1.0))]
STRIP, LIST = 6, 4


class Base(vs.Base):
    def bands(self, prim, indices, wide=False, enable=1, cull=0, reset=None):
        """Which columns are drawn; every row must be the same."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        end = 0xffffffff if wide else 0xffff
        data = struct.pack('<%d%s' % (len(indices), 'I' if wide else 'H'),
                           *(end if i is None else i for i in indices))
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(vs.PS))
        self.qt.write_mem(pa + vs.VERTS, struct.pack('<16f', *(c for v in VERTS for c in v)))
        self.qt.write_mem(pa + INDICES, data)
        self.qt.write_mem(pa + vs.TARGET, vs.OLD * SIZE * SIZE)
        self.qt.write_mem(pa + vs.FENCE, bytes(4))
        vsharp = [va + vs.VERTS, 8 << 16, len(VERTS),
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x69, [0x205, cull])
        words += ib.pkt3(0x69, [0x103, end if reset is None else reset])
        words += ib.pkt3(0x79, [0x242, prim])
        words += ib.pkt3(0x79, [0x24b, enable])
        words += ib.pkt3(0x2a, [1 if wide else 0])
        words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        words += ib.pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        words += ib.pkt3(0x27, [len(indices), va + INDICES, 0, len(indices), 0])
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        got = self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4)
        rows = [got[y * SIZE * 4:(y + 1) * SIZE * 4] for y in range(SIZE)]
        if len(set(rows)) != 1:
            return None
        cells = [rows[0][x * 4:x * 4 + 4] for x in range(SIZE)]
        self.assertLessEqual(set(cells), {vs.RED, vs.OLD})
        return [x for x in range(SIZE) if cells[x] == vs.RED]

    def restarts(self):
        q = SIZE // 4
        both = list(range(q)) + list(range(3 * q, SIZE))
        strips = [0, 1, 2, 3, None, 4, 5, 6, 7]
        odd = [None, 0, 1, 2, 3, 3, None, None, 0, 1, None, 4, 5, 6, 7, None]
        for wide in False, True:
            for ids in strips, odd:
                self.assertEqual(self.bands(STRIP, ids, wide), both, (wide, ids))
                # a strip keeps its winding, whatever came before it
                faces = [self.bands(STRIP, ids, wide, cull=c) for c in (1, 2)]
                self.assertCountEqual(faces, [both, []], (wide, ids))
            self.assertEqual(self.bands(LIST, [0, 1, 2, 1, 3, 2, 5, None,
                                               4, 5, 6, 5, 7, 6], wide), both)
        # off, or comparing 32 bits with a 16-bit index: the strips are joined
        self.assertNotEqual(self.bands(STRIP, strips, enable=0), both)
        self.assertNotEqual(self.bands(STRIP, strips, enable=3, reset=0xffffffff), both)
        self.assertEqual(self.bands(STRIP, strips, enable=1, reset=0xffffffff), both)


class TestRestartSoftware(Base):
    def test_restart(self):
        self.restarts()


class TestRestartVulkan(Base):
    backend = 'vulkan'

    def test_restart(self):
        self.restarts()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestRestartSoftware('test_restart'),
                               TestRestartVulkan('test_restart')])


if __name__ == '__main__':
    unittest.main()
