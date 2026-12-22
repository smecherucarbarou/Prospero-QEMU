# SPDX-License-Identifier: MIT
"""VCN command rings: the 13.20 kernel's own packets are retired in order.

The packets below follow kernel_1320.bin 0x5e26d0 (decode ring) and 0x5e3010
(encode-format queues). Closing a codec instance waits without a time limit
for these fences (0x9aa330), so a lost one leaves the process unkillable.
"""
import struct

import unittest

from prospero.tests import test_gpu_dcn as dcn

VMID = 6
VA = 0x100800000
PA = 0x03000000
ROOT = 0x1a00000
FENCE = 0x100000                    # offset from VA
STATUS, CNTL, RPTR, WPTR = 0x806f, 0x8069, 0x8064, 0x8065
NOP = (0x53f, 0)
QUEUES = [(0x7fdb, 0x7fdc, 0x7fdd, 0x7fdf), (0x83e4, 0x83e5, 0x83e1, 0x83e3),
          (0x83e9, 0x83ea, 0x83e6, 0x83e8)]


@unittest.skipUnless(dcn.QEMU, 'set PROSPERO_QEMU')
class TestGpuVcn(dcn.TestProsperoGpuDcn):
    def reg(self, idx, value=None):
        if value is None:
            return self.qt.readl(dcn.GPU_BAR5 + idx * 4)
        self.qt.writel(dcn.GPU_BAR5 + idx * 4, value)

    def setUp(self):
        super().setUp()
        self.map(PA)
        self.qt.write_mem(PA, bytes(0x200000))
        for idx, value in [(0x8063, VMID), (0x8428, VA >> 32),
                           (0x8429, VA & 0xffffffff), (CNTL, 0x01000810)]:
            self.reg(idx, value)
        self.boot()

    def map(self, target):
        pd1, pd0 = ROOT + 0x1000, ROOT + 0x2000
        self.qt.write_mem(ROOT, bytes(0x3000))
        self.qt.writeq(ROOT + ((VA >> 39) & 511) * 8, pd1 | 5)
        self.qt.writeq(pd1 + ((VA >> 30) & 511) * 8, pd0 | 5)
        self.qt.writeq(pd0 + ((VA >> 21) & 511) * 8,
                       target | (1 << 54) | 0x77)
        for idx, value in [(0x1a6c0 + VMID, 7), (0x1a72b + 2 * VMID, ROOT | 5),
                           (0x1a74b + 2 * VMID, 0),
                           (0x1a76b + 2 * VMID, 0xfbfffff)]:
            self.reg(idx, value)

    def boot(self):
        self.reg(0x8060, 8)
        self.reg(0x8058, 0x200)
        self.reg(0x8060, 0)
        self.assertEqual(self.reg(STATUS) & 2, 2)

    def job(self, seq, fence=VA + FENCE):
        p = [(0x5a7, (VA + 0x10000) & 0xffffffff), (0x5a6, VA >> 32),
             (0x1e2, 0x40), NOP, (0x1fd, seq), (0x504, fence & 0xffffffff),
             (0x505, fence >> 32), (0x503, 0x80000000), (0x1bf, 0)]
        p += [NOP] * (32 - len(p))
        return struct.pack('<64I', *[x for pair in p for x in pair])

    def fence(self, off=FENCE):
        return struct.unpack('<132I', self.qt.read_mem(PA + off, 528))

    def test_decode_ring_retires_each_job_and_wraps(self):
        self.qt.write_mem(PA + FENCE, b'\xff' * 528)
        slots = 0x4000 // 64
        for seq in range(1, slots + 4):
            slot = (seq - 1) % slots
            self.qt.write_mem(PA + slot * 256, self.job(seq))
            wptr = (slot + 1) % slots * 64
            self.reg(WPTR, wptr)
            self.assertEqual(self.reg(RPTR), wptr)
            f = self.fence()
            self.assertEqual(f[0], seq)
            self.assertEqual(f[4 + (seq & 31) * 4], 0)
        self.assertEqual(f[1:4], (0xffffffff,) * 3)

    def test_two_jobs_in_one_doorbell(self):
        self.qt.write_mem(PA, self.job(1) + self.job(2))
        self.reg(WPTR, 128)
        self.assertEqual((self.fence()[0], self.reg(RPTR)), (2, 128))

    def test_bad_work_is_not_retired(self):
        good = self.job(1)
        for name, data in [('packet', struct.pack('<II', 0x1234, 0) + good[8:]),
                           ('command', good.replace(
                               struct.pack('<II', 0x503, 0x80000000),
                               struct.pack('<II', 0x503, 0x80000006))),
                           ('unmapped fence', self.job(1, 0x7000000000)),
                           ('unaligned fence', self.job(1, VA + FENCE + 4))]:
            with self.subTest(name=name):
                self.reg(RPTR, 0)
                self.qt.write_mem(PA, data)
                self.reg(WPTR, 64)
                self.assertEqual(self.fence(), (0,) * 132)
                self.assertNotEqual(self.reg(RPTR), 64)

    def test_memory_that_is_not_ram_or_not_mapped(self):
        self.qt.write_mem(PA, self.job(1))
        self.map(dcn.GPU_BAR5 & ~0x1fffff)
        self.reg(WPTR, 64)
        self.assertEqual(self.reg(RPTR), 0)
        self.map(PA)
        self.reg(0x1a6c0 + VMID, 0)
        self.reg(WPTR, 64)
        self.assertEqual((self.reg(RPTR), self.fence()[0]), (0, 0))
        self.reg(0x1a6c0 + VMID, 7)
        self.reg(WPTR, 64)
        self.assertEqual((self.reg(RPTR), self.fence()[0]), (64, 1))

    def test_nothing_runs_before_the_vcpu_reports(self):
        self.qt.write_mem(PA, self.job(1))
        self.reg(STATUS, 0)
        self.reg(WPTR, 64)
        self.assertEqual((self.reg(RPTR), self.fence()[0]), (0, 0))

    def test_encode_queues(self):
        for i, (rptr, wptr, base, size) in enumerate(QUEUES):
            with self.subTest(queue=i):
                ring, off = 0x20000 + i * 0x200, FENCE + 0x400 * (i + 1)
                va = VA + off
                for idx, value in [(base, (VA + ring) & 0xffffffff),
                                   (base + 1, VA >> 32), (size, 0x80),
                                   (rptr, 0), (wptr, 0)]:
                    self.reg(idx, value)
                for seq in range(1, 20):
                    slot = (seq - 1) % 8
                    self.qt.write_mem(PA + ring + slot * 64, struct.pack(
                        '<16I', 0x1000000a, 5, 0x10000005 if seq & 1 else
                        0x10000002, 0, 0, 0x40, 0x10000003, va & 0xffffffff,
                        va >> 32, seq, 0x10000004, 0x10000001, 0, 0, 0, 0))
                    self.reg(wptr, (slot + 1) % 8 * 16)
                    self.assertEqual(self.reg(rptr), (slot + 1) % 8 * 16)
                    self.assertEqual(self.fence(off)[0], seq)


def load_tests(loader, tests, pattern):
    """The base class is only a fixture here; its own tests run elsewhere."""
    return unittest.TestSuite(
        TestGpuVcn(n) for n in loader.getTestCaseNames(TestGpuVcn)
        if n in TestGpuVcn.__dict__)


if __name__ == '__main__':
    unittest.main()
