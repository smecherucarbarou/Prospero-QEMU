# SPDX-License-Identifier: MIT
"""A pass that expands compressed depth from one surface into another.

RE3 draws its scene into one depth surface, then a triangle that neither tests
nor writes depth, with DB_RENDER_CONTROL's compression disabled and the write
address at a second surface. All its lighting reads that second one: without
the copy the scene stayed black (run 496).
"""
import os
import random
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_ms_depth as ms

pkt3 = ib.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'
# in the 2 MiB page at 0x200000: depth, stencil, HTile, what a dispatch would read
Z, Z_COPY, Z_BYTES = 0x200000, 0x280000, 0x80000
S, S_COPY, S_BYTES = 0x300000, 0x320000, 0x20000
HTILE, SEEN = 0x340000, 0x380000
EXPAND_S, EXPAND_Z = 1 << 5, 1 << 6
CLEAR = 0.25
# (width, height, DB_Z_INFO format, samples, bits of DB_RENDER_CONTROL, HTile says cleared)
CASES = [(250, 500, 3, 1, EXPAND_Z | EXPAND_S, False), (250, 500, 3, 1, EXPAND_Z, False),
         (250, 500, 1, 1, EXPAND_Z | EXPAND_S, False), (250, 120, 3, 4, EXPAND_Z, False),
         (250, 500, 3, 1, EXPAND_S, False), (250, 500, 3, 1, EXPAND_Z, True)]


class Expand(ms.Draws):
    def triangle(self, width, height, z):
        words = pkt3(0x69, [0x10f] + list(struct.unpack('<6I', struct.pack(
            '<6f', width * 0.3, width * 0.4, height * 0.3, height * 0.45, 0.5, z))))
        return words + pkt3(0x2d, [3, 2])

    def results(self):
        va, pa = self.map_vmid2()
        self.qt.writeq(0x1002008, (pa + 0x200000) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (va >> 12) + 1023)
        self.qt.write_mem(pa + ms.VS, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e0602f0, 0x7e0802f2,
            0x7e0a02ff, 0x3f800000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        rng = random.Random(7)
        out = []
        for case, (width, height, zfmt, samples, bits, cleared) in enumerate(CASES * 2):
            count = Z_BYTES // 4
            depth = [struct.pack('<%df' % count, *[rng.random() for _ in range(count)])
                     for _ in range(2)]
            stencil = [rng.randbytes(S_BYTES) for _ in range(2)]
            for off, data in zip((Z, Z_COPY, S, S_COPY), depth + stencil):
                self.qt.write_mem(pa + off, data)
            self.qt.write_mem(pa + HTILE, struct.pack('<I', 0 if cleared else 0xfffff3ff) * 0x1000)

            def surfaces(z, s):
                return pkt3(0x69, [0x010, zfmt | (samples // 2) << 2 | 24 << 4 |
                                   (1 << 29 if cleared else 0), 1 | 24 << 4 | 1 << 29,
                                   (va + Z) >> 8, (va + S) >> 8, (va + z) >> 8, (va + s) >> 8])

            b = pkt3(0x76, [0x48, (va + ms.VS) >> 8, 0, 0, 0])
            b += pkt3(0x79, [0x242, 4])
            b += pkt3(0x69, [0x8e, 0, 0])                       # no colour
            b += pkt3(0x69, [0x0c, 0, height << 16 | width])
            b += pkt3(0x69, [0x005, (va + HTILE) >> 8])
            b += pkt3(0x69, [0x00b, struct.unpack('<I', struct.pack('<f', CLEAR))[0]])
            b += pkt3(0x69, [0x1b3, 0x300, 0x300])
            b += pkt3(0x69, [0x007, (height - 1) << 16 | (width - 1)])
            b += pkt3(0x69, [0x204, 1 << 19])
            b += surfaces(Z, S)
            if not cleared:
                # depth ALWAYS written; stencil replaced by the reference
                b += pkt3(0x69, [0x200, 1 | 1 << 1 | 1 << 2 | 7 << 4 | 7 << 8])
                b += pkt3(0x69, [0x10b, 3 << 4])                # ZPASS: REPLACE_TEST
                b += pkt3(0x69, [0x10c, 0xffff5a, 0xffff5a])
                b += self.triangle(width, height, 0.125)
            b += surfaces(Z_COPY, S_COPY)
            b += pkt3(0x69, [0x200, 0]) + pkt3(0x69, [0x000, bits])
            b += self.triangle(width, height, 0.75)
            b += pkt3(0x69, [0x000, 0]) + surfaces(Z, S)
            # what follows it on the GPU reads the copy
            b += pkt3(0x50, [0, va + Z_COPY, 0, va + SEEN, 0, Z_BYTES])
            # and the original goes its own way again
            b += pkt3(0x69, [0x200, 1 << 1 | 1 << 2 | 7 << 4])
            b += self.triangle(width, height, 0.0625)
            b += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, case + 1, 0, 0])
            self.run_ib(va, pa, b, case)
            z, s = (self.qt.read_mem(pa + off, n) for off, n in ((Z_COPY, Z_BYTES), (S_COPY, S_BYTES)))
            self.assertEqual(self.qt.read_mem(pa + SEEN, Z_BYTES), z, case)
            if cleared:
                self.assertEqual(set(struct.unpack('<%df' % count, z)), {CLEAR}, case)
            elif bits & EXPAND_Z:
                form = '<%d%s' % ((count, 'f') if zfmt == 3 else (count * 2, 'H'))
                n = Z_BYTES if zfmt == 3 else Z_BYTES // 2
                now, was = struct.unpack(form, z), struct.unpack(form, depth[0])
                drawn = sum(a != b for a, b in zip(now, was)) if n == Z_BYTES else None
                self.assertNotEqual(z[:n], depth[0][:n], case)
                self.assertNotEqual(z[:n], depth[1][:n], case)
                if drawn is not None:           # the rest is the original
                    self.assertLess(drawn, count * 0.7, case)
            else:
                self.assertEqual(z, depth[1], case)
            if bits & EXPAND_S:
                self.assertIn(b'\x5a' * 16, s, case)
                self.assertEqual(sum(a == b for a, b in zip(s, stencil[0])) > S_BYTES // 4, True, case)
            else:
                self.assertEqual(s, stencil[1], case)
            out.append((z, s))
        cp = self.state()['cp']
        self.assertEqual(cp['draw_failed'], 0, cp)
        return out


class TestGpuDepthExpand(unittest.TestCase):
    def emulate(self, backend, trace=None, **env):
        if trace:
            env.update(PROSPERO_GPU_FRAME_TRACE=str(trace), PROSPERO_GPU_FRAME_FLUSH='1')
        with patch.dict(os.environ, PROSPERO_GPU_BACKEND=backend, **env):
            test = Expand('setUp')
            test.setUp()
            try:
                return test.results()
            finally:
                test.tearDown()
                test.doCleanups()

    @unittest.skipIf(VULKAN, 'compared below')
    def test_software(self):
        self.emulate('software')

    @unittest.skipUnless(VULKAN, 'compares the Vulkan backend with the software one')
    def test_both(self):
        want = self.emulate('software')
        with tempfile.TemporaryDirectory() as tmp:
            for how in ('wait', '0'):
                trace = Path(tmp) / how
                got = self.emulate('vulkan', trace, PROSPERO_VK_GUEST=how)
                with self.subTest(PROSPERO_VK_GUEST=how):
                    for case, (a, b) in enumerate(zip(got, want)):
                        self.assertEqual(a[1], b[1], case)
                        if CASES[case % len(CASES)][2] == 3:
                            count = len(a[0]) // 4
                            pairs = zip(*(struct.unpack('<%df' % count, x[0]) for x in (a, b)))
                            self.assertEqual([i for i, (x, y) in enumerate(pairs)
                                              if abs(x - y) > 1e-6][:4], [], case)
                        else:
                            self.assertEqual(a[0], b[0], case)
                    copies = trace.read_text(errors='replace').count('guest-copy')
                    if how == '0':
                        self.assertEqual(copies, 0)
                    else:                       # the first few may find memory not shared yet
                        self.assertGreater(copies, 3)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestGpuDepthExpand('test_both' if VULKAN else 'test_software')])


if __name__ == '__main__':
    unittest.main()
