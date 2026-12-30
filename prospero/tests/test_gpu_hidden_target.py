# SPDX-License-Identifier: MIT
"""A draw over all of a target does not load it first; any other one does.

RE3 draws its full screen passes with one triangle whose corners come from the
vertex number alone. The emulator read the 4K target, tiled it back and copied
it to the host GPU before each, to draw over all of it (140 ms of a frame).
"""
import os
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

TARGET, FENCE, SIZE = 0x10000, 0x2000, 64
OLD, RED, SUM = b'\x11\x22\x33\x44', b'\0\0\xff\xff', b'\x11\x22\xff\xff'

VS = [0x34040081, 0x36060082,           # v2 = id << 1, v3 = id & 2
      0x7e000280, 0x7e0202f2,           # v0 = 0, v1 = 1.0
      0x36040482, 0x7e060d03, 0x7e040d02,
      0xd5410003, 0x03ca06f5,           # y = v3 * -2 + 1
      0xd5410002, 0x03ce04f4,           # x = v2 * 2 - 1
      0xf80008cf, 0x01000302, 0xbf810000]
SMALL = VS[:9] + [0xd5410002, 0x03ce04f0] + VS[11:]     # x = v2 * 0.5 - 1
RED_PS = [0x7e000280, 0x7e0202f2, 0xf800080f, 0x01000001, 0xbf810000]
DROP = [0xbefe0480] + RED_PS                            # exec = 0
KEEP = [0xbe8a047e, 0xbefe0480, 0xbefe040a] + RED_PS    # and back again
BRANCH = [0xbe8a247e, 0xbf880001, 0x7e000280, 0xbefe040a] + RED_PS
# exports only if a branch on SCC is not taken: s_cmp_eq_u32 0, 0
SKIP = [0xbf068080, 0xbf850004] + RED_PS[:4] + [0xf8001890, 0, 0xbf810000]

HALF = (0x0c, [0, SIZE << 16 | SIZE // 2])
MASK, BLEND = (0x8e, [7]), (0x1e0, [1 << 30 | 1 << 8 | 1])
CASES = {                               # programs, registers, loads nothing
    'plain': (VS, RED_PS, [], True),
    'exec_restored': (VS, KEEP, [], True),
    'saveexec': (VS, BRANCH, [], True),
    'dropped': (VS, DROP, [], False),
    'skipped': (VS, SKIP, [], False),
    'small': (SMALL, RED_PS, [], False),
    'scissor': (VS, RED_PS, [HALF], False),
    'mask': (VS, RED_PS, [MASK], False),
    'blend': (VS, RED_PS, [BLEND], False),
    'cull_front': (VS, RED_PS, [(0x205, [1])], False),
    'cull_back': (VS, RED_PS, [(0x205, [2])], False),
}


class Draw(sled.DelaySledBase):
    def one(self, vs, ps, regs):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(vs))
        self.qt.write_mem(pa + 0x3100, eng.pack(ps))
        self.qt.write_mem(pa + TARGET, OLD * SIZE * SIZE)
        self.qt.write_mem(pa + FENCE, bytes(4))
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        words += ib.pkt3(0x69, [0x318, (va + TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        for reg, values in regs:
            words += ib.pkt3(0x69, [reg, *values])
        words += ib.pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + FENCE, 4), eng.pack([0xfeed]), self.state())
        return self.qt.read_mem(pa + TARGET, SIZE * SIZE * 4)


class TestHiddenTarget(unittest.TestCase):
    def emulate(self, backend, case):
        with tempfile.TemporaryDirectory() as tmp:
            trace = os.path.join(tmp, 'frame.txt')
            test = Draw('setUp')
            test.backend = backend
            with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=trace, PROSPERO_GPU_FRAME_FLUSH='1'):
                test.setUp()
            try:
                got = test.one(*CASES[case][:3])
                software = test.software_runs() if backend == 'vulkan' else []
            finally:
                test.tearDown()
                test.doCleanups()
            with open(trace, encoding='ascii', errors='replace') as f:
                return got, software, sum(' rt-hidden ' in line for line in f)

    def check(self, case):
        want, _, _ = self.emulate('sw', case)
        got, software, hidden = self.emulate('vulkan', case)
        self.assertEqual(software, [], case)
        self.assertEqual(got == want, True, (case, got[:16].hex(), want[:16].hex()))
        self.assertEqual(hidden, int(CASES[case][3]), case)
        return got

    def test_whole(self):
        for case in ('plain', 'exec_restored', 'saveexec'):
            self.assertEqual(self.check(case), RED * SIZE * SIZE, case)

    def test_dropped(self):
        for case in ('dropped', 'skipped'):
            self.assertEqual(self.check(case), OLD * SIZE * SIZE, case)

    def test_part(self):
        for case in ('small', 'scissor'):
            got = self.check(case)
            self.assertIn(OLD, got, case)
            self.assertIn(RED, got, case)

    def test_kept(self):
        self.assertNotIn(self.check('mask')[:4], (OLD, RED))
        self.assertEqual(self.check('blend')[:4], SUM)

    def test_culled(self):
        got = {self.check('cull_front'), self.check('cull_back')}
        self.assertEqual(got, {OLD * SIZE * SIZE, RED * SIZE * SIZE})


def load_tests(loader, _tests, _pattern):
    # Not the tests that Draw inherits.
    return loader.loadTestsFromTestCase(TestHiddenTarget)


if __name__ == '__main__':
    unittest.main()
