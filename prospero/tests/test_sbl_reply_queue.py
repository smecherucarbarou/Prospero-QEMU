# SPDX-License-Identifier: MIT
"""qtest regression: SBL replies are presented one at a time, in order.

The PSP mailbox has one reply-address register pair (+0x55c/+0x560) and the
guest acknowledges each reply at +0x558.  A reply posted before the previous
one was acknowledged must be queued, not overwrite it: a lost reply leaves the
requesting thread asleep while it holds its locks ("auth sm sx").

Not yet executed.  Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_sbl_reply_queue -v
"""
import struct
import unittest

from prospero.tests.sbl_harness import (
    SBL_A_CMD, SBL_A_PA_HI, SBL_A_PA_LO, SBL_MBOX, SblMachineTestCase)

REPLY_ACK = SBL_MBOX + 0x558
REPLY_LO = SBL_MBOX + 0x55c
REPLY_HI = SBL_MBOX + 0x560

# Distinct message slots, 0x800 apart as in the kernel's pool.
SLOTS = [0x01040000 + i * 0x800 for i in range(4)]


class TestSblReplyQueue(SblMachineTestCase):
    def _spawn_at(self, pa, name):
        msg = bytearray(0x40)
        struct.pack_into('<IHH', msg, 0, 5, 0x28, 8)
        struct.pack_into('<Q', msg, 0x10, 1)
        msg[0x30:0x38] = name
        self.qt.memwrite(pa, msg)
        self.qt.writel(SBL_A_PA_LO, pa)
        self.qt.writel(SBL_A_PA_HI, 0)
        self.qt.writel(SBL_A_CMD, 5 << 8)
        self.assertEqual(self.qt.readl(SBL_A_CMD) & 3, 1)

    def _reply_pa(self):
        return self.qt.readl(REPLY_LO) | self.qt.readl(REPLY_HI) << 32

    def _drain(self):
        # setUp() spawned a service and did not acknowledge its reply.
        for _ in range(8):
            self.qt.writel(REPLY_ACK, 1)

    def test_unacknowledged_reply_is_not_overwritten(self):
        self._drain()
        for pa, name in zip(SLOTS, (b'80021001', b'80021007', b'8002100D')):
            self._spawn_at(pa, name)
        self.assertEqual(self._reply_pa(), SLOTS[0])
        self.assertEqual(self._reply_pa(), SLOTS[0])
        self.qt.writel(REPLY_ACK, 1)
        self.assertEqual(self._reply_pa(), SLOTS[1])
        self.qt.writel(REPLY_ACK, 1)
        self.assertEqual(self._reply_pa(), SLOTS[2])

    def test_acknowledge_with_nothing_outstanding_is_ignored(self):
        self._drain()
        self.qt.writel(REPLY_ACK, 1)
        self._spawn_at(SLOTS[3], b'80021001')
        self.assertEqual(self._reply_pa(), SLOTS[3])


if __name__ == '__main__':
    unittest.main()
