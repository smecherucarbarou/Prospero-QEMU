# SPDX-License-Identifier: MIT
"""Indirect draws that leave the bound targets on the host GPU.

An indirect draw whose arguments lie elsewhere is a draw like any other: the
targets stay bound. When the arguments, or the count of a multi draw, are
pixels of the bound target, the draw must see what was just drawn there.
"""
import os
import pathlib
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE, DRAWS = vs.SIZE, 12
ARGS, COMMANDS = 0x2800, 0x6000
RED, GREEN, BLUE = 0x01000001, 0x01000100, 0x00010000
PIXEL = {RED: b'\0\0\xff\xff', GREEN: b'\0\xff\0\xff', BLUE: b'\xff\0\0\0'}
DRAW, MULTI = 0x24, 0x2c


class Base(vs.Base):
    def scene(self):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        pkt3 = ib.pkt3
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        for n, channels in enumerate(PIXEL):
            self.qt.write_mem(pa + 0x3100 + n * 0x100,
                              eng.pack(vs.PS[:3] + [channels, 0xbf810000]))
        # 512 vertices: a draw of 255 from vertex 255 on is whole triangles
        self.qt.write_mem(pa + vs.VERTS, eng.pack(vs.FULL * 171)[:4096])
        self.qt.write_mem(pa + vs.TARGET, bytes(SIZE * SIZE * 4))
        self.qt.write_mem(pa + ARGS, eng.pack([3, 1, 0, 0] * 2 + [2]))
        vsharp = [va + vs.VERTS, 8 << 16, 512,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        want = [[bytes(4)] * SIZE for _ in range(SIZE)]
        words = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += pkt3(0x76, [0x4c, *vsharp, 0])
        words += pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += pkt3(0x79, [0x242, 4])

        def draw(color, x0, y0, x1, y1, packet):
            nonlocal words
            shader = va + 0x3100 + list(PIXEL).index(color) * 0x100
            words += pkt3(0x69, [0x0c, y0 << 16 | x0, y1 << 16 | x1])
            words += pkt3(0x76, [8, shader >> 8, 0, 0, 0])
            words += packet
            for y in range(y0, y1):
                want[y][x0:x1] = [PIXEL[color]] * (x1 - x0)

        def multi(args, count=0, most=1):
            return (pkt3(0x11, [1, args & ~7, 0]) +
                    pkt3(MULTI, [args & 7, 0, 0, 1 << 30 if count else 0,
                                 most, count, 0, 16, 2]))

        direct = pkt3(0x2d, [3, 2])
        target = va + vs.TARGET
        for n in range(DRAWS):
            draw(RED if n & 1 else GREEN, 0, 0, SIZE, SIZE - 2 * n, direct)
            draw(GREEN if n & 1 else RED, 0, 0, SIZE, SIZE - 2 * n - 1,
                 multi(va + ARGS, va + ARGS + 32, 4) if n % 3 else
                 pkt3(0x11, [1, va + ARGS, 0]) + pkt3(DRAW, [0, 0, 0, 2]))
        # The count is a pixel that was just drawn; memory still says 0.
        draw(RED, 0, 60, 4, SIZE, direct)
        draw(GREEN, 8, 60, 12, SIZE, multi(va + ARGS, target + 60 * SIZE * 4))
        # And the arguments: 255 vertices, 255 instances, both from 255 on.
        draw(BLUE, 16, 60, 20, SIZE, direct)
        draw(RED, 24, 60, 26, 62, multi(target + (60 * SIZE + 16) * 4))
        words += pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa + COMMANDS, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va + COMMANDS, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        got = self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4)
        for y in range(SIZE):
            self.assertEqual(got[y * SIZE * 4:(y + 1) * SIZE * 4],
                             b''.join(want[y]), f'row {y}')


class TestIndirectSoftware(Base):
    def test_scene(self):
        self.scene()


class TestIndirectStored(Base):
    backend, keep = 'vulkan', '0'

    def setUp(self):
        self.frames = tempfile.TemporaryDirectory()
        self.addCleanup(self.frames.cleanup)
        self.frame = pathlib.Path(self.frames.name) / 'frame.txt'
        with patch.dict(os.environ, PROSPERO_VK_CS_KEEP_RT=self.keep,
                        PROSPERO_GPU_FRAME_TRACE=str(self.frame),
                        PROSPERO_GPU_FRAME_FLUSH='1'):
            super().setUp()

    def flushes(self):
        """How often an indirect draw had the targets put aside."""
        lines = [line.split() for line in self.frame.read_text().splitlines()]
        return sum(p[8] == 'flush' and p[9] in (str(DRAW), str(MULTI))
                   for p in lines if len(p) == 13 and p[4] == 'B')

    def test_scene(self):
        self.scene()
        self.assertEqual(self.software_runs(), [])
        self.assertGreaterEqual(self.flushes(), DRAWS)


class TestIndirectKept(TestIndirectStored):
    keep = '1'

    def test_scene(self):
        self.scene()
        self.assertEqual(self.software_runs(), [])
        self.assertEqual(self.flushes(), 2)     # those that read the target


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([c('test_scene') for c in (
        TestIndirectSoftware, TestIndirectStored, TestIndirectKept)])


if __name__ == '__main__':
    unittest.main()
