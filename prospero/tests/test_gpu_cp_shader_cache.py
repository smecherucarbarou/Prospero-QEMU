# SPDX-License-Identifier: MIT
"""Live QEMU gfx CP checks for changes during a running wave.

VM_INVALIDATE_ENG*_REQ and CP_*_IC_OP_CNTL writes arrive on vCPU threads,
while the threaded CP runs shader waves without the BQL. gen3-acv-11 stopped
AgcCompositor's GFX pipe 1 with "shader ran past its end": the invalidation
freed the cached program under a running wave. Here a compute wave spins in a
scalar loop while the test keeps writing VM_INVALIDATE_ENG0_REQ; the dispatch
must finish and the packet after it must run. Shader and packets are
independently constructed.
"""
import os
import time
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

SHADER = 0x1b00000          # 256-byte aligned
OUT = 0x1a00000
VM_INVALIDATE_ENG0_REQ = 0x28a3
LOOPS = 300000

# s_mov_b32 s0, LOOPS
# loop: s_sub_u32 s0, s0, 1 ; s_cmp_lg_u32 s0, 0 ; s_cbranch_scc1 loop
# s_endpgm
SPIN = [0xbe8003ff, LOOPS, 0x80808100, 0xbf078000, 0xbf85fffd, 0xbf810000]


def set_sh_reg(reg, values):
    return ib.pkt3(0x76, [reg - 0x2c00, *values])


def spin_dispatch(groups):
    ring = set_sh_reg(0x2e07, [1, 1, 1])         # NUM_THREAD_X/Y/Z
    ring += set_sh_reg(0x2e0c, [SHADER >> 8, 0]) # PGM_LO/HI
    ring += set_sh_reg(0x2e12, [0, 0])            # RSRC1/RSRC2
    return ring + ib.pkt3(0x15, [groups, 1, 1, 1 | (1 << 15)])


class TestGpuCpShaderCache(ib.TestGpuCpIb):
    def setUp(self):
        self._env = {k: os.environ.get(k)
                     for k in ('PROSPERO_GPU_THREAD', 'PROSPERO_GPU_BACKEND')}
        os.environ['PROSPERO_GPU_BACKEND'] = 'sw'
        os.environ.pop('PROSPERO_GPU_THREAD', None)   # threaded CP (default)
        eng.TestGpuEngine.setUp(self)

    def tearDown(self):
        eng.TestGpuEngine.tearDown(self)
        for k, v in self._env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_shader_cache_invalidate_during_running_wave(self):
        self.qt.write_mem(SHADER, eng.pack(SPIN))
        ring = spin_dispatch(1) + ib.write_data(OUT, 0x600dcafe)
        self.gfx_submit(ring)
        deadline = time.monotonic() + 60
        writes = 0
        while time.monotonic() < deadline:
            self.reg(VM_INVALIDATE_ENG0_REQ, 1)
            writes += 1
            if self.qt.read_mem(OUT, 4) == eng.pack([0x600dcafe]):
                break
        cp = self.state().get('cp', {})
        self.assertEqual(cp.get('blocker', ''), '', cp)
        self.assertEqual(self.qt.read_mem(OUT, 4), eng.pack([0x600dcafe]))
        self.assertGreater(writes, 1)       # invalidations overlapped the wave

    def test_shader_queue_rebase_drops_old_stream(self):
        rebased_ring = ib.GFX_RING + 0x4000
        old_tail = 0x600dcafe
        new_tail = 0x1234abcd
        new_words = ib.write_data(OUT + 4, new_tail)
        self.qt.write_mem(rebased_ring, eng.pack(new_words))
        self.qt.write_mem(SHADER, eng.pack(SPIN))
        self.gfx_submit(spin_dispatch(32) + ib.write_data(OUT, old_tail))

        deadline = time.monotonic() + 10
        while self.state()['cp']['dispatches'] == 0:
            self.assertLess(time.monotonic(), deadline, 'old dispatch did not start')
        # A dispatch has entered its backend and released the BQL. The old
        # tail and RPTR still belong to the stream being replaced.
        self.assertTrue(self.reg(0x2004) & (1 << 31))
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        self.reg(0x30e1, 1)                          # GFX_HQD_DEQUEUE
        self.reg(ib.HQD_BASE, rebased_ring >> 8)
        self.reg(ib.HQD_CSMD_RPTR, 0)
        self.reg(0x30e9, OUT + 8)                    # GFX_HQD_RPTR_ADDR
        self.reg(ib.HQD_WPTR, len(new_words))
        self.reg(ib.HQD_ACTIVE, 1)

        deadline = time.monotonic() + 10
        while self.qt.read_mem(OUT, 12) == bytes(12):
            self.assertLess(time.monotonic(), deadline, self.state()['cp'])
            time.sleep(0.01)
        while self.reg(0x2004) & (1 << 31):
            self.assertLess(time.monotonic(), deadline, self.state()['cp'])
            time.sleep(0.01)
        for offset, expected, label in [(0, 0, 'retired packet'),
                                        (4, new_tail, 'replacement packet'),
                                        (8, len(new_words), 'replacement RPTR writeback')]:
            with self.subTest(label=label):
                self.assertEqual(self.qt.read_mem(OUT + offset, 4), eng.pack([expected]))
        self.assertEqual(self.reg(ib.HQD_CSMD_RPTR), len(new_words))
        self.assertEqual(self.state()['cp']['blocked_queues'], 0)

    def test_shader_system_reset_drops_old_stream(self):
        self.qt.write_mem(SHADER, eng.pack(SPIN))
        self.gfx_submit(spin_dispatch(16) + ib.write_data(OUT, 0x600dcafe))
        deadline = time.monotonic() + 10
        while self.state()['cp']['dispatches'] == 0:
            self.assertLess(time.monotonic(), deadline, 'dispatch did not start')
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        self.qmp.cmd('system_reset')                 # the wave still runs
        self._init_gpu_pci()
        deadline = time.monotonic() + 10
        while self.reg(0x2004) & (1 << 31):
            self.assertLess(time.monotonic(), deadline, self.state()['cp'])
            time.sleep(0.01)
        time.sleep(0.2)
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        self.reg(ib.SRBM_GFX_CNTL, 1)
        self.assertEqual(self.reg(ib.HQD_CSMD_RPTR), 0)
        # The queue is usable again.
        self.gfx_submit(ib.write_data(OUT, 0x1234abcd))
        deadline = time.monotonic() + 10
        while self.qt.read_mem(OUT, 4) != eng.pack([0x1234abcd]):
            self.assertLess(time.monotonic(), deadline, self.state()['cp'])
            time.sleep(0.01)


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite(TestGpuCpShaderCache(name) for name in
        loader.getTestCaseNames(TestGpuCpShaderCache)
        if name.startswith('test_shader_'))
