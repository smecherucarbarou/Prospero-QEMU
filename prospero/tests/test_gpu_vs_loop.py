# SPDX-License-Identifier: MIT
"""A vertex shader with a loop runs on the host GPU.

Two of the shell's programs loop. In software a 4K draw with one of them took
1.6 s; the guest then reset the GPU when the console was powered off (run 286).
"""
import unittest
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd

# w = -1, then two passes of w += 1: any other count loses the triangle
LOOP = [0x7e2802f3,                     # v_mov_b32 v20, -1.0
        0xbe940382,                     # s_mov_b32 s20, 2
        0x062828f2,                     # loop: v_add_f32 v20, 1.0, v20
        0x80948114,                     # s_sub_u32 s20, s20, 1
        0xbf078014,                     # s_cmp_lg_u32 s20, 0
        0xbf85fffc]                     # s_cbranch_scc1 loop
VS = LOOP + [0x7e080314 if w == 0x7e0802f2 else w for w in cd.VS]


class LoopSoftware(cd.Base):
    def test_loop(self):
        with mock.patch.object(cd, 'VS', VS):
            self.assertEqual(self.draw(2), cd.RED * cd.SIZE * cd.SIZE)
            self.assertEqual(self.draw(3), cd.OLD * cd.SIZE * cd.SIZE)


class LoopVulkan(LoopSoftware):
    backend = 'vulkan'

    def test_loop(self):
        super().test_loop()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([LoopSoftware('test_loop'), LoopVulkan('test_loop')])


if __name__ == '__main__':
    unittest.main()
