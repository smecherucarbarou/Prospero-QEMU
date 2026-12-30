# SPDX-License-Identifier: MIT
"""Software draws split between threads give the picture of one thread.

Overlapping triangles are blended, so the picture depends on the order in which each pixel sees them.
A program that culls in LDS runs once for each distinct vertex, which many triangles may share.
"""
import os
import random
import struct
import unittest
from unittest import mock

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_image_store as store
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_ngg_cull as ngg
from prospero.tests import test_gpu_ps_bary as b

COUNT, AT = 90, 0x60000


class TestSoftwareThreads(b.TestPsBarySoftware):
    def drawn(self, threads):
        if self.proc:
            self.tearDown()
        with mock.patch.dict(os.environ, PROSPERO_SW_PS_THREADS=str(threads)):
            self.setUp()
            rnd = random.Random(1)
            data = b''.join(struct.pack('<8f', rnd.uniform(-1.3, 1.3), rnd.uniform(-1.3, 1.3), 0, 1, rnd.random(), 0, 0, 0)
                            for _ in range(COUNT))

            def state(va):
                vsharp = [va + AT, 32 << 16, COUNT, 4 | 5 << 3 | 6 << 6 | 7 << 9 | 77 << 12 | 1 << 24]
                return (ib.pkt3(0x69, [0x1e0, 2 | 3 << 8 | 1 << 30]) +      # s * s + d * (1 - s)
                        ib.pkt3(0x76, [0x4c, *vsharp, 0]) + ib.pkt3(0x2d, [COUNT, 2]))
            # the last draw of picture() repeats the first three vertices
            return self.picture(b.BY_HAND, 3 << 8, state=state,
                                setup=lambda va, pa: self.qt.write_mem(pa + AT, data))

    def test_threads(self):
        one = self.drawn(1)
        self.assertGreater(len(set(struct.unpack(f'<{len(one) // 4}I', one))), 200)
        for threads in (2, 3, 12):
            self.assertEqual(self.drawn(threads), one, threads)


# The culling program with vertex v0 at column v0 % 16, row v0 / 16 of a grid over the screen
GRID = [0x7e000305,
        0x3602008f, 0x2c040084,                 # v1 = v0 & 15, v2 = v0 >> 4
        0x7e020d01, 0x7e040d02,                 # to float
        0x100202ff, 0x3e000000, 0x100404ff, 0x3e000000,     # * 0.125
        0x060202f3, 0x060404f3,                 # - 1.0
        0x7e0602f0, 0x7e0802f2] + ngg.CULL[11:]
INDICES, TRIANGLES = 0x70000, 60


class TestVertexThreads(unittest.TestCase):
    def drawn(self, **env):
        t = ngg.NggCull('test_cull')
        with mock.patch.dict(os.environ, env):
            try:
                t.setUp()
                rnd = random.Random(2)
                ids = [rnd.randrange(256) for _ in range(3 * TRIANGLES)]
                t.qt.write_mem(t.pa + INDICES, struct.pack(f'<{len(ids)}H', *ids))
                t.qt.write_mem(t.pa + ngg.NGG, eng.pack(GRID))
                words = t.draw_state() + ngg.pkt3(0x76, [0x48, 0, 0])
                words += ngg.pkt3(0x76, [0xc8, (t.va + ngg.NGG) >> 8, 0])
                words += ngg.pkt3(0x27, [len(ids), t.va + INDICES, 0, len(ids), 0])
                t.run_draws(words + t.zpass(0))
                return (t.qt.read_mem(t.pa + ngg.pm4.COLOR, ngg.PIXELS * 4),
                        t.samples(0), len(t.software_lines()))
            finally:
                t.tearDown()
                t.doCleanups()

    def test_vertex_threads(self):
        one = self.drawn(PROSPERO_VK_DRAW='0', PROSPERO_SW_PS_THREADS='1')
        self.assertGreater(one[1], ngg.PIXELS)              # triangles overlap
        for threads in (2, 5, 12):
            self.assertEqual(self.drawn(PROSPERO_VK_DRAW='0', PROSPERO_SW_PS_THREADS=str(threads)), one, threads)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            host = self.drawn()
            self.assertEqual(host[2], 0)
            self.assertEqual(host[:2], one[:2])


class TestDispatchThreads(unittest.TestCase):
    def test_dispatch_threads(self):
        """A dispatch of 131072 invocations loads, stores, loads that and stores again."""
        width, height = 512, 256
        for threads in (1, 12):
            t = store.CsImageStore('test_copy')
            with mock.patch.dict(os.environ, PROSPERO_GPU_BACKEND='', PROSPERO_SW_CS_THREADS=str(threads)):
                try:
                    t.setUp()
                    data = t.fill_random(store.A, width * height * 4)
                    t.run_copy(t.image(store.B, width, height), t.image(store.A, width, height),
                               width, height, store.CODE_TWICE)
                    want = bytearray(data)
                    want[0::4], want[2::4] = data[2::4], data[0::4]
                    self.assertEqual(t.qt.read_mem(t.pa + store.B, len(data)), bytes(want), threads)
                finally:
                    t.tearDown()
                    t.doCleanups()


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestSoftwareThreads('test_threads'),
                               TestVertexThreads('test_vertex_threads'),
                               TestDispatchThreads('test_dispatch_threads')])


if __name__ == '__main__':
    unittest.main()
