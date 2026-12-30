# SPDX-License-Identifier: MIT
"""Draws into multisampled depth alone run on the host GPU.

RE3 culls its lights and decals per screen tile: boxes are drawn into a depth
target of 128x64 with four samples and nothing else. In software those few
draws took 0.2 s of every frame (run 468). Both backends must leave the same
depth in guest memory, sample by sample.
"""
import os
import random
import struct
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

pkt3 = ib.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'
DEPTH, VS, COMMANDS, SIZE = 0x200000, 0x3000, 0x1000, 0x80000
WIDTH, HEIGHT = 120, 64
LESS, ALWAYS = 1, 7
# (DB_Z_INFO format, swizzle mode, samples, comparison, depth is written)
CASES = [(3, 24, 4, LESS, True), (3, 24, 4, LESS, False), (3, 8, 4, ALWAYS, True),
         (3, 4, 2, LESS, True), (1, 24, 4, LESS, True), (1, 20, 2, LESS, True)]


class Draws(ib.TestPm4Trace):
    """Two triangles, the second over what the first left."""

    def results(self):
        va, pa = self.map_vmid2()
        self.qt.writeq(0x1002008, (pa + 0x200000) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (va >> 12) + 1023)
        # the trace test's triangle, its z 0.5, but no larger than the viewport
        self.qt.write_mem(pa + VS, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e0602f0, 0x7e0802f2,
            0x7e0a02ff, 0x3f800000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        rng = random.Random(4)
        out = []
        for case, (zfmt, mode, samples, func, write) in enumerate(CASES):
            if zfmt == 3:
                depth = struct.pack('<%df' % 0x10000, *[rng.random() for _ in range(0x10000)])
            else:
                depth = rng.randbytes(0x40000)
            self.qt.write_mem(pa + DEPTH, depth)
            z = (va + DEPTH) >> 8
            b = pkt3(0x76, [0x48, (va + VS) >> 8, 0, 0, 0])
            b += pkt3(0x79, [0x242, 4])
            b += pkt3(0x69, [0x8e, 0, 0])                       # no colour
            b += pkt3(0x69, [0x0c, 0, HEIGHT << 16 | WIDTH])
            b += pkt3(0x69, [0x1b3, 0x300, 0x300])
            b += pkt3(0x69, [0x007, (HEIGHT - 1) << 16 | (WIDTH - 1)])
            b += pkt3(0x69, [0x010, zfmt | (samples // 2) << 2 | mode << 4, 0, z, 0, z, 0])
            b += pkt3(0x69, [0x200, 1 << 1 | func << 4 | (1 << 2 if write else 0)])
            words = b + pkt3(0x69, [0x204, 1 << 19])            # Z clips at 0
            for draw, (sx, sy, x, y) in enumerate(((20.3, 11.7, 31.1, 17.9),
                                                   (17.9, 13.1, 60.7, 21.3))):
                words += pkt3(0x69, [0x10f] + list(struct.unpack('<6I', struct.pack(
                    '<6f', sx, x, sy, y, 0.5 - draw * 0.2, 0.1 * draw))))
                words += pkt3(0x2d, [3, 2])
            words += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, case + 1, 0, 0])
            self.run_ib(va, pa, words, case)
            after = self.qt.read_mem(pa + DEPTH, 0x40000)
            if write:
                self.assertNotEqual(after, depth, case)
            else:
                self.assertEqual(after, depth, case)
            out.append(after)
        cp = self.state()['cp']
        # a draw that writes nothing may be skipped
        self.assertEqual(cp['draw_completed'] + cp['draw_skipped'], 2 * len(CASES), cp)
        self.assertEqual(cp['draw_failed'], 0, cp)
        return out

    def run_ib(self, va, pa, words, case):
        """One IB per case; the ring keeps going."""
        self.qt.write_mem(pa + COMMANDS, eng.pack(words))
        ring = ib.indirect_buffer(va + COMMANDS, (2 << 24) | len(words))
        if case == 0:
            self.gfx_submit(ring)
            self.wp = len(ring)
        else:
            self.qt.write_mem(ib.GFX_RING + self.wp * 4, eng.pack(ring))
            self.wp += len(ring)
            self.reg(ib.HQD_WPTR, self.wp)
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2004, 4) == eng.pack([case + 1]))
        self.assertEqual(self.state()['cp']['blocked_queues'], 0, self.state()['cp'])


@unittest.skipUnless(VULKAN, 'compares the Vulkan backend with the software one')
class TestGpuMsDepth(unittest.TestCase):
    def emulate(self, backend):
        with patch.dict(os.environ, PROSPERO_GPU_BACKEND=backend):
            test = Draws('setUp')
            test.setUp()
            try:
                return test.results(), test.log.read_text(errors='replace')
            finally:
                test.tearDown()
                test.doCleanups()

    def test_samples(self):
        got, log = self.emulate('vulkan')
        self.assertEqual([l for l in log.splitlines() if 'runs in software' in l], [])
        want, _ = self.emulate('software')
        for case, a, b in zip(CASES, got, want):
            form = '<%d%s' % ((0x10000, 'f') if case[0] == 3 else (0x20000, 'H'))
            # The interpolated depth may differ in its last bits, never the samples.
            other = [(i, x, y) for i, (x, y) in enumerate(zip(struct.unpack(form, a),
                                                             struct.unpack(form, b)))
                     if abs(x - y) > (1e-6 if case[0] == 3 else 0)]
            self.assertEqual(other[:8], [], (case, len(other)))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestGpuMsDepth('test_samples')])


if __name__ == '__main__':
    unittest.main()
