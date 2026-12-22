# SPDX-License-Identifier: MIT
"""qtest regression for the native SDMA 5.0 queues (gpu_sdma.c).

Drives SDMA0's PAGE queue (register block at dword 0x1260 + 0xe0) with VMID 0
and independently constructed packets.  The synthetic engine subset covered by
test_gpu_engine.py is not enabled.

Run with:
    python scripts/run-tests.py test_gpu_sdma_native
"""
import struct
import unittest

from prospero.tests import test_gpu_dcn as display

RING = 0x1000000
DST = 0x1200000
FENCE = 0x1300000
WB = 0x1400000

QUEUE = 0x1260 + 0xe0       # dword offset, SDMA0 PAGE
RB_CNTL, RB_BASE, RPTR, WPTR = 0x00, 0x01, 0x03, 0x05
RPTR_ADDR_HI, RPTR_ADDR_LO = 0x08, 0x09


def pack(words):
    return struct.pack('<%dI' % len(words), *words)


def write_packet(addr, data):
    return [2, addr & 0xffffffff, addr >> 32, len(data) - 1, *data]


def fence_packet(addr, seq):
    return [5, addr & 0xffffffff, addr >> 32, seq]


def poll_packet(addr, value, retries, interval):
    """Wait for memory == value; interval is in units of 100 ns."""
    return [0xb0000008, addr & 0xffffffff, addr >> 32, value, 0xffffffff, retries << 16 | interval]


class TestNativeSdma(display.TestProsperoGpuDcn):
    def reg(self, offset, value=None):
        addr = display.GPU_BAR5 + (QUEUE + offset) * 4
        if value is None:
            return self.qt.readl(addr)
        self.qt.writel(addr, value)

    def submit(self, words):
        data = pack(words)
        self.qt.write_mem(RING, data)
        self.reg(RB_BASE, RING >> 8)
        self.reg(RB_BASE + 1, 0)
        self.reg(RPTR_ADDR_HI, 0)
        self.reg(RPTR_ADDR_LO, WB)
        self.reg(RB_CNTL, 1 | (10 << 1) | (1 << 12))   # 4 KiB, RPTR write-back
        self.reg(WPTR, len(data))
        return len(data)

    def test_native_write_and_fence_retire_the_ring(self):
        words = write_packet(DST, [0x11223344, 0x55667788])
        words += fence_packet(FENCE, 0xcafef00d)
        end = self.submit(words)
        self.assertEqual(self.qt.read_mem(DST, 8), pack([0x11223344, 0x55667788]))
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0xcafef00d]))
        self.assertEqual(self.reg(RPTR), end)
        self.assertEqual(self.qt.read_mem(WB, 4), pack([end]))

    def test_unsupported_packet_stops_before_later_fence(self):
        self.qt.write_mem(FENCE, bytes(4))
        self.submit([0xff] + fence_packet(FENCE, 0xcafef00d))
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.assertEqual(self.reg(RPTR), 0)

    def test_doorbell_while_waiting_does_not_consume_poll_retries(self):
        self.qt.write_mem(FENCE, bytes(4))
        self.qt.write_mem(DST, bytes(4))
        words = poll_packet(DST, 7, retries=3, interval=1000) + fence_packet(FENCE, 0xcafef00d)
        end = self.submit(words)
        for _ in range(2):                      # no virtual time passes here
            self.reg(WPTR, end)
        self.qt.clock_step(100000)              # first of the three retries
        self.assertEqual(self.reg(RPTR), 0)
        self.qt.write_mem(DST, pack([7]))
        self.qt.clock_step(100000)              # second
        self.assertEqual(self.reg(RPTR), end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0xcafef00d]))

    def test_poll_retry_budget_still_expires(self):
        self.qt.write_mem(FENCE, bytes(4))
        self.qt.write_mem(DST, bytes(4))
        self.submit(poll_packet(DST, 7, retries=3, interval=1000) + fence_packet(FENCE, 0xcafef00d))
        for _ in range(4):
            self.qt.clock_step(100000)
        self.qt.write_mem(DST, pack([7]))
        self.qt.clock_step(1000000)
        self.assertEqual(self.reg(RPTR), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))


if __name__ == '__main__':
    unittest.main()
