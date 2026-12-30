# SPDX-License-Identifier: MIT
"""Vertex memory of which a part changes between draws.

The host GPU keeps converted vertices. When some pages of the memory are
written again, only the records on them are converted again: each draw has to
see the same as with all of it converted anew, and as in software.
"""
import os
import pathlib
import random
import struct
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_buffers as cs
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE = vs.SIZE
VERTS, INDICES, COMMANDS = 0x40000, 0x2800, 0x6000
COPY, SOURCE = 0x3200, 0x80000                  # for the dispatches that write them
STRIDE, RECORDS, SKEW = 12, 9000, 20            # records lie across pages
ROUNDS = 14


class Base(vs.Base):
    parts = '1'
    by_gpu = False                      # small dispatches write the parts

    def setUp(self):
        self.frames = tempfile.TemporaryDirectory()
        self.addCleanup(self.frames.cleanup)
        self.frame = pathlib.Path(self.frames.name) / 'frame.txt'
        with patch.dict(os.environ, PROSPERO_VK_VTX_PARTS=self.parts,
                        PROSPERO_GPU_FRAME_TRACE=str(self.frame),
                        PROSPERO_GPU_FRAME_FLUSH='1'):
            super().setUp()

    def triangle(self, edge):
        """Three records: a corner of `edge` pixels."""
        far = 2 * edge / SIZE - 1
        at = [(-1, -1), (far, -1), (-1, far)]
        return b''.join(struct.pack('<ff4s', x, y, b'\xa5' * 4) for x, y in at)

    def store(self, va, pa, slot, offset, data):
        """Have it written: at once, or by a dispatch (the packets)."""
        if not self.by_gpu:
            self.qt.write_mem(pa + offset, data)
            return []
        source = SOURCE + slot * 256
        self.qt.write_mem(pa + source, data)
        words = ib.pkt3(0x76, [0x207, 64, 1, 1])
        words += ib.pkt3(0x76, [0x20c, (va + COPY) >> 8, 0])
        words += ib.pkt3(0x76, [0x213, 9 << 1 | 1 << 7])
        words += ib.pkt3(0x76, [0x240, va + source, 4 << 16, 9, 0x14fac,
                                va + offset, 4 << 16, 9, 0x14fac, 0])
        return words + ib.pkt3(0x15, [1, 1, 1, 0x8005])

    def scene(self):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        pkt3, rng, out = ib.pkt3, random.Random(486), []
        base = VERTS + SKEW
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        self.qt.write_mem(pa + 0x3100, eng.pack(vs.PS))
        self.qt.write_mem(pa + COPY, eng.pack(cs.COPY_SHADER))
        self.qt.write_mem(pa + base, self.triangle(8) * (RECORDS // 3))
        vsharp = [va + base, STRIDE << 16, RECORDS,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        # First, last, one across a page, and some others
        across = next(r for r in range(0, RECORDS, 3)
                      if (SKEW + r * STRIDE + 6) % 4096 > 4096 - 12)
        firsts = [0, across, RECORDS - 3] + [rng.randrange(RECORDS // 3) * 3 for _ in range(3)]
        for n in range(ROUNDS):
            if n == ROUNDS // 2:                # once, nearly all of it
                self.qt.write_mem(pa + base, self.triangle(40) * (RECORDS // 3 - 1))
            before = []
            for slot, first in enumerate(rng.sample(firsts, 2) if n else []):
                before += self.store(va, pa, slot, base + first * STRIDE,
                                     self.triangle(rng.randrange(4, 2 * SIZE)))
            if before:
                before += pkt3(0x46, [0x407])           # CS_PARTIAL_FLUSH
            state = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
            state += pkt3(0x76, [0x4c, *vsharp, 0])
            state += pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
            state += pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
            state += pkt3(0x79, [0x242, 4])
            state += pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
            state += pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
            for first in firsts:
                self.qt.write_mem(pa + vs.TARGET, vs.OLD * SIZE * SIZE)
                self.qt.write_mem(pa + INDICES, eng.pack([first, first + 1, first + 2]))
                self.qt.write_mem(pa + vs.FENCE, bytes(4))
                draw = before + state + pkt3(0x2a, [1]) + pkt3(0x27, [3, va + INDICES, 0, 3, 0])
                draw += pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
                self.qt.write_mem(pa + COMMANDS, eng.pack(draw))
                before = []
                self.gfx_submit(ib.indirect_buffer(va + COMMANDS, (2 << 24) | len(draw)))
                self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4),
                                 eng.pack([0xfeed]), self.state())
                got = self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4)
                out.append(sum(got[i:i + 4] == vs.RED for i in range(0, len(got), 4)))
        return out

    def marks(self, name):
        with open(self.frame) as lines:
            return sum(f' {name} ' in line for line in lines)


class TestPartsSoftware(Base):
    result = None

    def test_scene(self):
        got = self.scene()
        self.assertGreater(len(set(got)), 12, got)
        type(self).result = got


class TestPartsAll(Base):
    backend, parts = 'vulkan', '0'

    def check(self):
        got = self.scene()
        self.assertEqual(self.software_runs(), [])
        # the edges of a triangle may fall a little differently in software
        for a, b in zip(got, TestPartsSoftware.result):
            self.assertLessEqual(abs(a - b), 2 * SIZE)
        return got

    def test_scene(self):
        type(self).result = self.check()
        self.assertEqual(self.marks('vtx-part'), 0)


class TestParts(TestPartsAll):
    parts = '1'

    def test_scene(self):
        self.assertEqual(self.check(), TestPartsAll.result)
        self.assertGreaterEqual(self.marks('vtx-part'), ROUNDS - 3)
        self.assertLessEqual(self.marks('vtx-load'), 6)


class TestPartsByGpuSoftware(TestPartsSoftware):
    by_gpu = True


class TestPartsByGpu(TestParts):
    by_gpu = True

    def test_scene(self):
        self.assertEqual(self.check(), TestPartsAll.result)
        self.assertGreaterEqual(self.marks('vtx-part'), ROUNDS - 3)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([c('test_scene') for c in (
        TestPartsSoftware, TestPartsAll, TestParts, TestPartsByGpuSoftware,
        TestPartsByGpu)])


if __name__ == '__main__':
    unittest.main()
