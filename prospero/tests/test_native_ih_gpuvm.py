# SPDX-License-Identifier: MIT
"""Independent IH GPUVM fixtures; these are not Sony frame milestones."""
import struct
import unittest

from prospero.tests import test_gpu_dcn as display
from prospero.tests import test_native_dcn_compat as native_dcn

FRAME = native_dcn.FRAME

VA = 0xf800000000
PA = 0x02800000
ROOT, PD1, PD0, PT = 0x1a00000, 0x1a01000, 0x1a02000, 0x1a03000


@unittest.skipUnless(display.QEMU, 'set PROSPERO_QEMU')
class NativeIhGpuVm(unittest.TestCase):
    def setUp(self):
        self.fixture = native_dcn.NativeDcnCompatibility()
        self.addCleanup(self.fixture.doCleanups)
        self.fixture.setUp()
        self.hw = self.fixture.hw
        self.reg = self.fixture.reg

    def qword(self, address, value):
        self.hw.qt.write_mem(address, struct.pack('<Q', value))

    def configure(self, kind='64k', flags=0x3000000000277):
        self.reg(display.OTG_CONTROL_0, 0)
        self.reg(0x4480, 0)
        self.hw.qt.write_mem(ROOT, bytes(0x4000))
        self.hw.qt.write_mem(PA, bytes(0x4000))
        self.qword(ROOT + ((VA >> 39) & 511) * 8, PD1 | 5)
        self.qword(PD1 + ((VA >> 30) & 511) * 8, PD0 | 5)
        directory = PD0 + ((VA >> 21) & 511) * 8
        if kind == '2m':
            self.qword(directory, PA | flags | (1 << 54))
            self.leaf = directory
        else:
            self.qword(directory, PT | 5 | ((1 if kind == '8k' else 4) << 59))
            self.leaf = PT
            if kind == 'tf':
                self.qword(PT, (PT + 0x880) | 5 | (1 << 56))
                self.leaf = PT + 0x880
            self.qword(self.leaf, PA | flags)
        for ctl, base, start, end in [(0xa200, 0xa3ac, 0xa42c, 0xa4ac),
                                      (0x69b00, 0x69cac, 0x69d2c, 0x69dac)]:
            for off, value in [(ctl, 7), (base, ROOT | 5), (base + 4, 0),
                               (start, 0), (start + 4, 0),
                               (end, 0xfbfffff), (end + 4, 0)]:
                self.reg(off, value)
        self.fixture.enable_ih()
        self.reg(0x4480, 0)  # WPTR reset is accepted only with RB_ENABLE=0.
        self.reg(0x4484, ((VA + 0x100) >> 8) & 0xffffffff)
        self.reg(0x4488, (VA + 0x100) >> 40)
        self.reg(0x4494, VA >> 32)
        self.reg(0x4498, VA & 0xffffffff)
        self.reg(0x448c, 0)
        self.reg(0x4490, 0)
        self.reg(0x4480, 0x403203a1)  # Exact original 7.00 ring0 configuration.
        self.reg(display.OTG_V_TOTAL_0, 999)
        self.reg(0x14098, 200)
        self.reg(0x1409c, 0x100100)  # level type: one sticky vector

    def fire(self):
        self.reg(display.OTG_CONTROL_0, 1)
        return self.hw.qt.clock_step((FRAME * 200 + 999) // 1000)

    def assert_no_publication(self):
        self.assertEqual(self.hw.qt.read_mem(PA, 4), bytes(4))
        self.assertEqual(self.hw.qt.read_mem(PA + 0x100, 32), bytes(32))
        self.assertEqual(self.reg(0x4490), 0)
        self.assertEqual(self.fixture.state()['msi_deliveries'], 0)

    def test_native_ring_gpuvm_formats_and_ordered_publication(self):
        for kind in ['64k', 'tf', '8k', '2m']:
            with self.subTest(kind=kind):
                self.configure(kind)
                previous_msi = self.fixture.state()['msi_deliveries']
                clock = self.fire()
                # First observation is RAM, not an MMIO-triggered completion.
                self.assertEqual(self.hw.qt.read_mem(PA, 4), struct.pack('<I', 32))
                iv = struct.unpack('<8I', self.hw.qt.read_mem(PA + 0x100, 32))
                self.assertEqual(iv[0], 4 | (0x1e << 8))
                self.assertEqual(iv[1] | (iv[2] << 32), (clock // 10) & ((1 << 48) - 1))
                self.assertEqual(iv[3:], (0, 8, 0, 0, 0))
                self.assertEqual(self.reg(0x4490), 32)
                self.assertEqual(self.fixture.state()['msi_deliveries'], previous_msi + 1)
                self.hw.qt.clock_step(FRAME)
                self.assertEqual(self.hw.qt.read_mem(PA, 4), struct.pack('<I', 32))
                self.assertEqual(self.fixture.state()['msi_deliveries'], previous_msi + 1)

    def test_gpu_permission_and_protected_entries_do_not_publish(self):
        for flags in [0x276, 0x237, 0x27f, 0x277 | (1 << 51), 0x275,
                      0x277 | (1 << 40), 0x277 | (1 << 63)]:
            with self.subTest(flags=hex(flags)):
                self.configure(flags=flags)
                self.fire()
                self.assert_no_publication()
                self.assertIn('GPUVM', self.fixture.state()['blocker'])

    def test_bad_context_and_nonram_directory_do_not_identity_map(self):
        for off, value in [(0x69b00, 0), (0x69b00, 0xf),
                           (0xa3ac, ROOT + 0x4000 | 5),
                           (0x69d2c, (VA >> 12) + 1),
                           (None, display.GPU_BAR5 | 5)]:
            with self.subTest(off=off, value=hex(value)):
                self.configure()
                if off is None:
                    self.qword(ROOT + ((VA >> 39) & 511) * 8, value)
                else:
                    self.reg(off, value)
                self.fire()
                self.assert_no_publication()

    def test_writeback_permissions_are_checked_before_vector_dma(self):
        self.configure('8k')
        self.qword(self.leaf + 8, (PA + 0x2000) | 0x237)  # Readable, not writable.
        wb = VA + 0x2000
        self.reg(0x4494, wb >> 32)
        self.reg(0x4498, wb & 0xffffffff)
        self.fire()
        self.assert_no_publication()
        self.assertEqual(self.hw.qt.read_mem(PA + 0x2000, 4), bytes(4))

    def test_translated_system_leaf_keeps_pci_ram_and_master_checks(self):
        for mmio in [False, True]:
            with self.subTest(mmio=mmio):
                self.configure()
                if mmio:
                    self.qword(self.leaf, display.GPU_BAR5 | 0x277)
                else:
                    self.hw._cfgw(0x20, 0, 0, 4, 2)  # Disable bus mastering.
                self.fire()
                self.assert_no_publication()
                self.assertIn('PCI/IOMMU', self.fixture.state()['blocker'])
                self.hw._cfgw(0x20, 0, 0, 4, 6)

    def test_gpu_timestamp_high_bits_and_48bit_wrap(self):
        # Stop the unrelated RTC oscillator before advancing by 32 days;
        # replaying millions of calendar-update callbacks is not this test.
        self.hw.qt.cmd('outb 0x70 0x0a')
        self.hw.qt.cmd('outb 0x71 0x60')
        self.hw.qt.cmd('outb 0x43 0x30')  # PIT channel 0, one-shot mode.
        self.hw.qt.cmd('outb 0x40 0')
        self.hw.qt.cmd('outb 0x40 0')
        for ticks in [(1 << 32) + 12345, (1 << 48) + 56789]:
            with self.subTest(ticks=ticks):
                self.configure()
                self.hw.qt.cmd(f'clock_set {ticks * 10}')
                clock = self.fire()
                iv = struct.unpack('<8I', self.hw.qt.read_mem(PA + 0x100, 32))
                self.assertEqual(iv[1] | (iv[2] << 32), (clock // 10) & ((1 << 48) - 1))
                self.assertEqual(iv[2] & 0xffff0000, 0)
