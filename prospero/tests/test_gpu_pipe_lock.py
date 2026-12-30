# SPDX-License-Identifier: MIT
"""A terminally blocked graphics queue cannot poll or unlock its pipe."""
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng


class PipeLock(ib.TestGpuCpIb):
    def other(self):
        words = ib.write_data(ib.OUT, 0x1234)
        self.qt.write_mem(ib.GFX_RING + 0x4000, eng.pack(words))
        self.reg(ib.SRBM_GFX_CNTL, 0)
        self.reg(ib.HQD_VMID, 0)
        self.reg(ib.HQD_BASE, (ib.GFX_RING + 0x4000) >> 8)
        self.reg(ib.HQD_BASE + 1, 0)
        self.reg(ib.HQD_CNTL, 10)
        self.reg(ib.HQD_CSMD_RPTR, 0)
        self.reg(ib.HQD_ACTIVE, 1)
        self.reg(ib.HQD_WPTR, len(words))

    def test_owner_fault(self):
        ring = ib.pkt3(0x75, [3]) + ib.indirect_buffer(0x1008000000, (3 << 24) | 0xb2)
        self.gfx_submit(ring + ib.write_data(ib.OUT + 4, 9))
        self.assertEqual(self.state()['cp']['blocked_queues'], 1)
        failed = self.reg(ib.HQD_CSMD_RPTR)
        self.other()
        self.assertEqual(self.qt.read_mem(ib.OUT, 8), eng.pack([0x1234, 0]))
        self.reg(ib.SRBM_GFX_CNTL, 1)
        self.assertEqual(self.reg(ib.HQD_CSMD_RPTR), failed)
        self.assertEqual(self.state()['cp']['blocked_queues'], 1)

    def test_wait_keeps_lock(self):
        wait = ib.pkt3(0x3c, [0x13, ib.OUT + 8, 0, 7, 0xffffffff, 1])
        ring = ib.pkt3(0x75, [3]) + wait + ib.pkt3(0x75, [0])
        self.gfx_submit(ring)
        self.assertEqual(self.state()['cp']['waiting_queues'], 1)
        self.other()
        self.assertEqual(self.qt.read_mem(ib.OUT, 4), bytes(4))
        self.qt.write_mem(ib.OUT + 8, eng.pack([7]))
        self.reg(ib.SRBM_GFX_CNTL, 1)
        self.reg(ib.HQD_WPTR, len(ring))
        self.reg(ib.SRBM_GFX_CNTL, 0)
        self.reg(ib.HQD_WPTR, 5)
        self.assertEqual(self.qt.read_mem(ib.OUT, 4), eng.pack([0x1234]))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(PipeLock(name) for name in
                              ('test_owner_fault', 'test_wait_keeps_lock'))
