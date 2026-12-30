# SPDX-License-Identifier: MIT
"""Live QEMU SDMA0/IH/GART tests using independently constructed packets.

Every completion is checked through guest RAM and consumer pointers.
Negative cases place a fence AFTER the failing packet and require it to
remain untouched. No proprietary command captures or microcode are used.
"""
import json
import struct
import time
import unittest

from prospero.tests import test_gpu_dcn as display

BAR = display.GPU_BAR5
DB = display.GPU_BAR2
RING = 0x1000000
SRC = 0x1100000
DST = 0x1200000
FENCE = 0x1300000
WB = 0x1400000
IH = 0x1500000
IHW = 0x1600000


def pack(words):
    return struct.pack('<%dI' % len(words), *words)


def write_packet(addr, data):
    return [2, addr & 0xffffffff, addr >> 32, len(data) - 1, *data]


def copy_packet(src, dst, size):
    return [1, size - 1, 0, src & 0xffffffff, src >> 32,
            dst & 0xffffffff, dst >> 32]


def fence_packet(addr, seq):
    return [0x30005, addr & 0xffffffff, addr >> 32, seq]


def fill_packet(addr, value, size):
    return [11, addr & 0xffffffff, addr >> 32, value, size - 1]


def poll_packet(addr, value, retries=8, interval=4):
    return [0xb0000008, addr & 0xffffffff, addr >> 32, value,
            0xffffffff, retries << 16 | interval]


def ib_packet(addr, words):
    return [4, addr & 0xffffffff, addr >> 32, len(words), 0, 0]


class TestGpuEngine(display.TestProsperoGpuDcn):
    EXTRA_QEMU_ARGS = ['-global', 'prospero-gpu.synthetic-engines=on']

    def reg(self, dw, value=None):
        if value is None:
            return self.qt.readl(BAR + dw * 4)
        self.qt.writel(BAR + dw * 4, value)

    def pair(self, dw, value):
        self.reg(dw + 1, value >> 32)
        self.reg(dw, value & 0xffffffff)

    def configure(self, base=RING, wb=WB, doorbell=False):
        self.pair(0x2081, base >> 8)
        self.reg(0x2088, wb >> 32)
        self.reg(0x2089, wb & 0xffffffff)
        self.reg(0x2092, (1 << 28) if doorbell else 0)
        self.reg(0x20ab, 0x200)
        self.reg(0x208a, 1)  # IB_ENABLE, native-endian, VMID0
        self.reg(0x2080, 1 | (10 << 1) | (1 << 12))  # 4 KiB ring

    def ih_enable(self):
        self.pair(0x1121, IH >> 8)
        self.reg(0x1125, 0)
        self.reg(0x1126, IHW)
        self.reg(0x1120, (1 << 28) | (1 << 17) | (1 << 8) | (8 << 1) | 1)
        cap = self._find_cap(0x20, 0, 0, 5)
        hdr = self._cfgr(0x20, 0, 0, cap)
        self._cfgw(0x20, 0, 0, cap + 4, 0xfee00000)
        self._cfgw(0x20, 0, 0, cap + 8, 0)
        self._cfgw(0x20, 0, 0, cap + 12, 0x41)
        self._cfgw(0x20, 0, 0, cap, hdr | (1 << 16))
        self.reg(0x201c, 1)  # SDMA trap enable

    def submit(self, words, base=RING, start=0):
        data = pack(words)
        for i in range(0, len(data), 4):
            self.qt.write_mem(base + ((start + i) & 4095), data[i:i + 4])
        self.reg(0x2085, start + len(data))
        return start + len(data)

    def state(self):
        return json.loads(self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='command-state'))

    def test_engine_physical_write_copy_fence_trap_and_writeback(self):
        self.configure()
        self.ih_enable()
        self.qt.write_mem(SRC, bytes((i * 17 + 3) & 255 for i in range(65536)))
        words = write_packet(DST, [0xdeadbeef, 0x12345678])
        words += copy_packet(SRC, DST + 4093, 65536)
        words += fence_packet(FENCE, 0xfedcba98) + [6, 0x1234]
        end = self.submit(words)
        self.assertEqual(self.qt.read_mem(DST, 8), pack([0xdeadbeef, 0x12345678]))
        self.assertEqual(self.qt.read_mem(DST + 4093, 65536), self.qt.read_mem(SRC, 65536))
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0xfedcba98]))
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(WB, 8), struct.pack('<Q', end))
        iv = struct.unpack('<8I', self.qt.read_mem(IH, 32))
        self.assertEqual(iv[0], 8 | (224 << 8))
        self.assertEqual(iv[4], 0x1234)
        self.assertEqual(self.qt.read_mem(IHW, 4), pack([32]))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        # Actual PCI MSI reached the modeled LAPIC IRR. qtest has no CPU
        # executing an ISR, so this proves queueing, not handler execution.
        self.assertRegex(self.qmp.hmp('info lapic'), r'IRR\s+65\s')
        self.assertEqual(self.state()['packets'], 4)
        self.assertEqual(self.state()['blocker'], '')

    def test_engine_doorbell_selection_width_and_ring_disable(self):
        self.configure(doorbell=True)
        words = fence_packet(FENCE, 42)
        self.qt.write_mem(RING, pack(words))
        self.reg(0x2085, len(words) * 4)  # doorbell mode ignores MMIO submit
        self.qt.writeq(DB + 0x208, len(words) * 4)  # wrong queue
        self.qt.writel(DB + 0x200, len(words) * 4)  # needs 64-bit write
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0]))
        self.qt.writeq(DB + 0x200, len(words) * 4)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([42]))
        self.reg(0x2080, 20)  # disabled ring
        self.qt.write_mem(RING + 16, pack(fence_packet(FENCE, 99)))
        self.qt.writeq(DB + 0x200, 32)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([42]))

    def test_engine_unsupported_and_incomplete_never_signal_later_fence(self):
        self.configure()
        self.submit([0xffffffff] + fence_packet(FENCE, 123))
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0]))
        self.assertIn('unsupported', self.state()['blocker'])
        self.qt.write_mem(RING, pack(write_packet(DST, [1, 2, 3])))
        self.reg(0x2085, 4)
        self.assertEqual(self.reg(0x2083), 0)
        self.assertIn('incomplete', self.state()['blocker'])
        self.assertEqual(self.qt.read_mem(DST, 12), bytes(12))

    def gart(self):
        va, table = 0x80000000, 0x1800000
        pages = [RING, SRC, SRC + 4096, SRC + 8192, DST, DST + 0x10000,
                 FENCE, WB]
        self.qt.write_mem(table, b''.join(struct.pack('<Q', pa | 0x63) for pa in pages))
        self.pair(0x368b, table)
        self.pair(0x36ab, va >> 12)
        self.pair(0x36cb, (va >> 12) + len(pages) - 1)
        self.reg(0x3620, 1)
        self.configure(va, va + 7 * 4096)
        return va, table

    def test_engine_gart_noncontiguous_pages_and_permission_recovery(self):
        va, table = self.gart()
        data = bytes((i * 7) & 255 for i in range(8192))
        self.qt.write_mem(SRC, data)
        words = copy_packet(va + 4096, va + 4 * 4096, 8192)
        words += fence_packet(va + 6 * 4096, 0x12345678)
        # Second destination PTE lacks write permission. Preflight must
        # leave even the first destination page unchanged.
        self.qt.write_mem(table + 5 * 8, struct.pack('<Q', (DST + 0x10000) | 0x23))
        end = self.submit(words)
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(DST, 4096), bytes(4096))
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.qt.write_mem(table + 5 * 8, struct.pack('<Q', (DST + 0x10000) | 0x63))
        self.reg(0x28a3, 1)
        self.assertEqual(self.reg(0x28b5) & 1, 1)
        self.reg(0x2085, end)
        self.assertEqual(self.qt.read_mem(DST, 4096) + self.qt.read_mem(DST + 0x10000, 4096), data)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0x12345678]))
        self.assertEqual(self.reg(0x2083), end)

    def test_engine_wraparound_and_dma_fault_no_completion(self):
        self.configure()
        start = 4096 - 8
        self.pair(0x2083, start)
        end = self.submit(fence_packet(FENCE, 0x76543210), start=start)
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0x76543210]))
        # Unmapped source after a valid prefix; subsequent fence must stay old.
        self.submit(copy_packet(0x40000000, DST, 32) + fence_packet(FENCE, 9), start=end)
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0x76543210]))
        self.assertIn('fault', self.state()['blocker'])

    def test_engine_ih_disabled_blocks_trap_after_real_fence(self):
        self.configure()
        self.reg(0x201c, 1)
        self.submit(fence_packet(FENCE, 71) + [6, 3] + fence_packet(FENCE + 4, 99))
        self.assertEqual(self.qt.read_mem(FENCE, 8), pack([71, 0]))
        self.assertEqual(self.reg(0x2083), 16)
        self.assertEqual(self.state()['msi_deliveries'], 0)
        self.assertIn('IH disabled', self.state()['blocker'])

    def test_engine_gart_protected_invalid_and_unreadable_pages_stop(self):
        va, table = self.gart()
        words = copy_packet(va + 4096, va + 4 * 4096, 32)
        words += fence_packet(va + 6 * 4096, 99)
        for flags in (0x6b, 0x62, 0x43):  # TMZ, invalid, not readable
            with self.subTest(pte_flags=flags):
                self.qt.write_mem(table + 8, struct.pack('<Q', SRC | flags))
                self.submit(words)
                self.assertEqual(self.reg(0x2083), 0)
                self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
                self.assertEqual(self.qt.read_mem(DST, 32), bytes(32))
        # A multi-level context is unsupported and must not identity-map it.
        self.qt.write_mem(table + 8, struct.pack('<Q', SRC | 0x63))
        self.reg(0x3620, 3)
        self.submit(words)
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))

    def test_engine_dcn_vertical_interrupt_status_clear_disable_reset(self):
        self.ih_enable()
        self.qt.writel(BAR + display.OTG_V_TOTAL_0, 749)
        self.qt.writel(BAR + display.OTG_V_BLANK_SE_0, 720)
        self.qt.writel(BAR + 0x14088, 721 << 16 | 720)
        self.qt.writel(BAR + 0x1408c, 1 << 8)
        self.qt.writel(BAR + display.OTG_CONTROL_0, 1)
        self.qt.clock_step(16000000 - 1)
        self.assertEqual(self.reg(0x1124), 0)
        self.qt.clock_step(1)
        self.assertEqual(self.reg(0x1124), 32)
        self.assertEqual(self.qt.readl(BAR + 0x1408c) & 0x11000, 0x11000)
        iv = struct.unpack('<8I', self.qt.read_mem(IH, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x1e << 8), 6))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        # Sticky pending status suppresses duplicate vectors until acknowledged.
        self.qt.clock_step(1000000000 // 60)
        self.assertEqual(self.reg(0x1124), 32)
        self.qt.writel(BAR + 0x1408c, (1 << 8) | (1 << 20))
        self.assertEqual(self.qt.readl(BAR + 0x1408c) & (1 << 16), 0)
        self.qt.clock_step(1000000000 // 60)
        self.assertEqual(self.reg(0x1124), 64)
        self.qt.writel(BAR + display.OTG_CONTROL_0, 0)
        self.qt.clock_step(100000000)
        self.assertEqual(self.reg(0x1124), 64)
        self.qmp.cmd('system_reset')
        self._init_gpu_pci()
        self.qt.clock_step(100000000)
        self.assertEqual(self.reg(0x1124), 0)
        self.assertEqual(self.state()['msi_deliveries'], 0)

    def test_engine_fill_ib_poll_and_deferred_completion(self):
        self.configure()
        self.ih_enable()
        ib_addr = 0x1700000
        words = fill_packet(DST + 4092, 0x12ab34cd, 8192)
        words += poll_packet(SRC, 73) + fence_packet(FENCE, 0xcafe) + [6, 9]
        self.qt.write_mem(ib_addr, pack(words))
        end = self.submit([0, 0] + ib_packet(ib_addr, words))
        self.assertEqual(self.qt.read_mem(DST + 4092, 8192), pack([0x12ab34cd]) * 2048)
        self.assertEqual(self.reg(0x2083), 8)  # IB parent not retired while waiting
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.assertEqual(self.state()['msi_deliveries'], 0)
        self.assertTrue(self.state()['poll_waiting'])
        self.qt.write_mem(SRC, pack([73]))  # synchronization word, no framebuffer data
        self.qt.clock_step(4000)
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([0xcafe]))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        self.assertFalse(self.state()['ib_active'])
        self.assertFalse(self.state()['poll_waiting'])

    def test_engine_early_doorbell_preserves_poll_budget_and_deadline(self):
        self.configure(doorbell=True)
        words = poll_packet(SRC, 5, retries=2, interval=4) + fence_packet(FENCE, 77)
        self.qt.write_mem(RING, pack(words))
        end = len(words) * 4
        self.qt.writeq(DB + 0x200, end)
        for remaining in (1, 0):
            self.qt.clock_step(3999)
            for _ in range(3):
                self.qt.writeq(DB + 0x200, end)
                state = self.state()
                self.assertTrue(state['poll_waiting'])
                self.assertEqual(state['poll_retries_left'], remaining)
                self.assertEqual(state['blocker'], '')
            self.qt.clock_step(1)
            if remaining:
                self.assertEqual(self.state()['poll_retries_left'], 0)
        self.assertIn('retry limit', self.state()['blocker'])
        self.assertFalse(self.state()['poll_waiting'])
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))

    def test_engine_early_wptr_can_satisfy_poll_before_last_retry(self):
        self.configure()
        end = self.submit(poll_packet(SRC, 5, retries=1) + fence_packet(FENCE, 77))
        self.qt.clock_step(1000)
        self.reg(0x2085, end)
        self.assertTrue(self.state()['poll_waiting'])
        self.assertEqual(self.state()['poll_retries_left'], 0)
        self.qt.write_mem(SRC, pack([5]))
        self.reg(0x2085, end)
        self.assertFalse(self.state()['poll_waiting'])
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([77]))
        self.qt.clock_step(4000)
        self.assertEqual(self.state()['packets'], 2)
        self.assertEqual(self.state()['blocker'], '')

    def test_engine_poll_timeout_disable_and_reset_cancel_execution(self):
        self.configure()
        end = self.submit(poll_packet(SRC, 5, retries=2) + fence_packet(FENCE, 77))
        self.qt.clock_step(12000)
        self.assertEqual(self.reg(0x2083), 0)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.assertIn('retry limit', self.state()['blocker'])
        self.reg(0x2085, end)
        self.reg(0x2080, 20)  # stop timer without retiring the pending command
        self.qt.write_mem(SRC, pack([5]))
        self.qt.clock_step(100000)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.reg(0x2080, 1 | (10 << 1) | (1 << 12))
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([77]))
        self.submit(poll_packet(SRC, 8) + fence_packet(FENCE, 99), start=end)
        self.assertTrue(self.state()['poll_waiting'])
        self.qmp.cmd('system_reset')
        self._init_gpu_pci()
        self.qt.write_mem(SRC, pack([8]))
        self.qt.clock_step(100000)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([77]))
        self.assertEqual(self.state()['packets'], 0)
        self.assertFalse(self.state()['poll_waiting'])

    def test_engine_v4_migration_preserves_pending_ib_poll_and_reset(self):
        from prospero.tests import test_switchtec as switchtec
        switchtec.TestSwitchtec._init_switchtec_pci(self)
        gas, nvme = switchtec.GAS_BAR0, switchtec.NVME_BAR4
        self.qt.writel(gas + 0x14004, 0xabc123)
        self.qt.writel(nvme + 0x24, 0x000f000f)
        self.qt.writel(nvme + 0x28, 0x1900000)
        self.qt.writel(nvme + 0x30, 0x1910000)
        self.qt.writel(nvme + 0x14, 0x00460001)
        self.qt.clock_step(10000000)
        self.assertEqual(self.qt.readl(nvme + 0x1c) & 1, 1)
        self.configure()
        self.ih_enable()
        ib_addr = 0x1700000
        words = write_packet(DST, [123]) + poll_packet(SRC, 73)
        words += fence_packet(FENCE, 0xcafe) + [6, 9]
        self.qt.write_mem(ib_addr, pack(words))
        end = self.submit([0, 0] + ib_packet(ib_addr, words))
        self.assertTrue(self.state()['ib_active'])
        self.assertTrue(self.state()['poll_waiting'])
        # A distinct marker detects replay of the already executed prefix.
        self.qt.write_mem(DST, pack([456]))
        source_clock = self.qt.clock_step(1)
        # TCP avoids Windows QIOChannelFile's unsupported nonblocking mode.
        # Both endpoints are full Prospero machines, with actual v4 state.
        target = type(self)(self._testMethodName)
        target.EXTRA_QEMU_ARGS = [*type(self).EXTRA_QEMU_ARGS, '-incoming', 'defer']
        target.setUp()
        self.addCleanup(target.doCleanups)
        port = display._free_port()
        uri = 'tcp:127.0.0.1:%d' % port
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.qmp.cmd('migrate', uri=uri)
        for endpoint in (self, target):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                status = endpoint.qmp.cmd('query-migrate')
                if status.get('status') in ('completed', 'failed'):
                    break
                time.sleep(0.02)
            self.assertEqual(status['status'], 'completed', status)
        self.assertTrue(target.state()['ib_active'])
        self.assertEqual(target.qt.readl(gas + 0x14004), 0xabc123)
        self.assertEqual(target.qt.readl(gas + 0x14000), 2)
        self.assertEqual(target.qt.readl(nvme + 0x14), 0x00460001)
        self.assertEqual(target.qt.readl(nvme + 0x1c) & 1, 1)
        self.assertTrue(target.state()['poll_waiting'])
        self.assertEqual(target.qt.read_mem(FENCE, 4), bytes(4))
        self.assertEqual(target.reg(0x2083), 8)
        # qtest's test-controlled clock is external to VM migration. Align
        # it with the source before advancing the migrated absolute timer.
        target.qt.cmd('clock_set %d' % source_clock)
        target.qt.write_mem(SRC, pack([73]))
        target.qt.clock_step(4000)
        self.assertEqual(target.qt.read_mem(DST, 4), pack([456]))
        self.assertEqual(target.qt.read_mem(FENCE, 4), pack([0xcafe]))
        self.assertEqual(target.reg(0x2083), end)
        self.assertEqual(target.state()['msi_deliveries'], 1)
        target.qmp.cmd('system_reset')
        target._init_gpu_pci()
        target.qt.clock_step(100000)
        self.assertFalse(target.state()['ib_active'])
        self.assertFalse(target.state()['poll_waiting'])
        self.assertEqual(target.state()['packets'], 0)
        self.assertEqual(target.state()['msi_deliveries'], 0)
        self.assertEqual(target.reg(0x2080), 0)
        self.assertEqual(target.reg(0x3620), 0)
        self.assertEqual(target.reg(0x1120), 0)
        switchtec.TestSwitchtec._init_switchtec_pci(target)
        self.assertEqual(target.qt.readl(gas + 0x14004), 0)
        self.assertEqual(target.qt.readl(nvme + 0x1c) & 1, 0)

    def test_engine_packet_and_address_validation_stops_before_fence(self):
        self.configure()
        cases = [
            [0x40000000],  # reserved NOP count bits
            fill_packet(DST + 1, 7, 4),
            fill_packet(DST, 7, 3),
            fill_packet(1 << 48, 7, 4),
            [0x4000000b, DST, 0, 7, 3],  # unsupported fill size
            [6, 0xf0000000],  # reserved context, even with trap disabled
            [0xb0000008, SRC, 0, 0, 0, 0],  # unsupported poll mask
            [4, 0x1700001, 0, 4, 0, 0],
        ]
        for words in cases:
            with self.subTest(packet=words):
                self.submit(words + fence_packet(FENCE, 99))
                self.assertEqual(self.reg(0x2083), 0)
                self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        # Encoded bases must not wrap on <<8 and alias a low RAM ring.
        self.pair(0x2081, (RING >> 8) | (1 << 56))
        self.submit(fence_packet(FENCE, 88))
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))

    def test_engine_ib_fault_repair_preserves_prefix_and_rejects_nesting(self):
        self.configure()
        ib_addr = 0x1700000
        prefix = write_packet(DST, [123])
        words = prefix + [0xffffffff] + fence_packet(FENCE, 42)
        self.qt.write_mem(ib_addr, pack(words))
        end = self.submit([0, 0] + ib_packet(ib_addr, words))
        self.assertEqual(self.qt.read_mem(DST, 4), pack([123]))
        self.assertEqual(self.reg(0x2083), 8)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.qt.write_mem(DST, pack([456]))
        self.qt.write_mem(ib_addr + len(prefix) * 4, pack([0]))
        self.reg(0x2085, end)
        self.assertEqual(self.qt.read_mem(DST, 4), pack([456]))  # prefix not replayed
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([42]))
        nested = ib_packet(ib_addr, [0])
        self.qt.write_mem(ib_addr, pack(nested))
        self.submit([0, 0] + ib_packet(ib_addr, nested) + fence_packet(FENCE, 99), start=end)
        self.assertEqual(self.reg(0x2083), end + 8)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([42]))

    def test_engine_ih_overflow_clear_and_pointer_ownership(self):
        self.configure()
        self.ih_enable()
        ctl = (1 << 28) | (1 << 17) | (1 << 16) | (1 << 8) | (4 << 1) | 1
        self.reg(0x1120, ctl)  # 64-byte IH ring, capacity one outstanding vector
        end = self.submit([6, 1, 6, 2] + fence_packet(FENCE, 7))
        self.assertEqual(self.reg(0x2083), 8)
        self.assertEqual(self.reg(0x1124), 33)  # offset32 | overflow bit0
        self.assertEqual(self.qt.read_mem(IHW, 4), pack([33]))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.reg(0x1124, 0)  # no software completion fabrication while enabled
        self.assertEqual(self.reg(0x1124), 33)
        self.reg(0x1120, ctl | (1 << 31))
        self.assertEqual(self.reg(0x1120) & (1 << 31), 1 << 31)
        self.assertEqual(self.reg(0x1124), 32)
        self.reg(0x1120, ctl)  # driver deasserts clear to detect future overflows
        self.reg(0x1123, 32)  # guest acknowledges the first vector
        self.reg(0x2085, end)
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.reg(0x1124), 0)
        self.assertEqual(struct.unpack('<8I', self.qt.read_mem(IH + 32, 32))[4], 2)
        self.assertEqual(self.state()['msi_deliveries'], 2)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([7]))

    def test_engine_vm_root_range_and_bus_master_checks(self):
        self.configure()
        self._cfgw(0x20, 0, 0, 4, 2)  # memory BARs enabled, DMA forbidden
        end = self.submit(fence_packet(FENCE, 42))
        self.assertEqual(self.qt.read_mem(FENCE, 4), bytes(4))
        self.assertEqual(self.reg(0x2083), 0)
        self._cfgw(0x20, 0, 0, 4, 6)
        self.reg(0x2085, end)
        self.assertEqual(self.qt.read_mem(FENCE, 4), pack([42]))
        va, table = self.gart()
        self.pair(0x2083, 0)
        words = fence_packet(va + 6 * 4096 + 8, 77)
        cases = [(table + 1, va >> 12, (va >> 12) + 7),
                 (1 << 48, va >> 12, (va >> 12) + 7),
                 (table, va >> 12, (va >> 12) - 1),
                 (table, va >> 12, 1 << 36)]
        for root, start, stop in cases:
            with self.subTest(root=root, start=start, end=stop):
                self.pair(0x368b, root)
                self.pair(0x36ab, start)
                self.pair(0x36cb, stop)
                self.submit(words)
                self.assertEqual(self.reg(0x2083), 0)
                self.assertEqual(self.qt.read_mem(FENCE + 8, 4), bytes(4))


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite(TestGpuEngine(name) for name in
        loader.getTestCaseNames(TestGpuEngine) if name.startswith('test_engine_'))
