# SPDX-License-Identifier: MIT
"""Compute DPP quad swaps, as the shell's reduction filters use them.

They ran in software, about 3 s a dispatch, so the guest reset the GPU
whenever the shutdown screen opened (run 280).
"""
import os
import unittest
from unittest import mock

from prospero.tests import test_gpu_cs_buffers as cs
from prospero.tests import test_gpu_engine as eng


def shader(ctrl):
    # v_mov_b32 v2, v2 quad_perm bound_ctrl:1, then add s4 and store
    return cs.SHADER[:5] + [0x7e0402fa, 0xff080002 | ctrl << 8] + cs.SHADER[5:]


class CsDpp(cs.CsBuffers):
    gpu = 'software'

    def setUp(self):
        env = mock.patch.dict(os.environ, PROSPERO_GPU_BACKEND=self.gpu)
        env.start()
        self.addCleanup(env.stop)
        super().setUp()

    def check_swap(self, ctrl, flip):
        self.qt.write_mem(self.pa + cs.LONG_CODE, eng.pack(shader(ctrl)))
        data = self.fill(cs.BUF)
        want = data[:]
        for lane in range(cs.GROUPS * 64):
            want[cs.FIRST + lane] = (data[cs.FIRST + (lane ^ flip)] + 7) & 0xffffffff
        self.fenced(self.dispatch(7, code=cs.LONG_CODE))
        self.check(cs.BUF, want)
        self.healthy()                      # and nothing ran in software

    def test_horizontal(self):
        self.check_swap(0xb1, 1)

    def test_vertical(self):
        self.check_swap(0x4e, 2)

    def test_diagonal(self):
        self.check_swap(0x1b, 3)


class CsDppVulkan(CsDpp):
    gpu = 'vulkan'


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([cls(n) for cls in (CsDpp, CsDppVulkan) for n in (
        'test_horizontal', 'test_vertical', 'test_diagonal')])


if __name__ == '__main__':
    unittest.main()
