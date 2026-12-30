# SPDX-License-Identifier: MIT
"""Draws submitted to the host GPU without waiting for each one.

More draws than there are submission slots, then ZPASS_DONE: the counter must
hold the samples of every draw, and the target the last draw's pixels. The
software backend and PROSPERO_VK_DRAW_ASYNC=0 are the references.
"""
import os
import struct
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

DRAWS, ZPASS = 40, 0x2100
SIZE = vs.SIZE


class Base(vs.Base):
    asynchronous = '1'

    def setUp(self):
        with patch.dict(os.environ, PROSPERO_VK_DRAW_ASYNC=self.asynchronous):
            super().setUp()

    def many(self, times=1):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        for at, channels in ((0x3100, 0x01000001), (0x3200, 0x01000100)):
            self.qt.write_mem(pa + at, eng.pack(vs.PS[:3] + [channels, 0xbf810000]))
        self.qt.write_mem(pa + vs.VERTS, eng.pack(vs.FULL))
        self.qt.write_mem(pa + vs.TARGET, vs.OLD * SIZE * SIZE)
        vsharp = [va + vs.VERTS, 8 << 16, 3,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        samples = 0
        for n in [*range(DRAWS)] * times:   # each one is a row shorter
            words += ib.pkt3(0x69, [0x0c, 0, (SIZE - n) << 16 | SIZE])
            words += ib.pkt3(0x76, [8, (va + (0x3200 if n & 1 else 0x3100)) >> 8, 0, 0, 0])
            words += ib.pkt3(0x2d, [3, 2])
            samples += SIZE * (SIZE - n)
        words += ib.pkt3(0x46, [1 | 1 << 8, va + ZPASS, 0])
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa + 0x5000, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va + 0x5000, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        count, = struct.unpack('<Q', self.qt.read_mem(pa + ZPASS, 8))
        self.assertEqual(count & ~(1 << 63), samples)
        color = lambda y: (b'\0\xff\0\xff' if min(SIZE - 1 - y, DRAWS - 1) & 1
                           else vs.RED)
        self.assertEqual(self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4),
                         b''.join(color(y) * SIZE for y in range(SIZE)))


class TestDrawsSoftware(Base):
    def test_many(self):
        self.many()


class TestDrawsWaited(Base):
    backend, asynchronous = 'vulkan', '0'

    def test_many(self):
        self.many()
        self.assertEqual(self.software_runs(), [])


class TestDrawsAsync(TestDrawsWaited):
    asynchronous = '1'

    def test_batches(self):
        """Many draws of one submission count their samples, each its own."""
        trace = tempfile.mktemp('.txt')
        self.tearDown()
        self.doCleanups()
        self.addCleanup(lambda: os.path.exists(trace) and os.unlink(trace))
        with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=trace,
                        PROSPERO_GPU_FRAME_FLUSH='1'):
            self.setUp()
            self.many(times=4)
        self.assertEqual(self.software_runs(), [])
        kinds = []
        with open(trace) as lines:
            for p in map(str.split, lines):
                if len(p) == 13 and p[4] == 'B':
                    kinds.append(p[8])
        self.assertEqual(kinds.count('draw'), 4 * DRAWS)
        self.assertLess(kinds.count('submit'), DRAWS)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([c('test_many') for c in (
        TestDrawsSoftware, TestDrawsWaited, TestDrawsAsync)] +
        [TestDrawsAsync('test_batches')])


if __name__ == '__main__':
    unittest.main()
