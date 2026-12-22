# SPDX-License-Identifier: MIT
"""Documented DCN register/IRQ behavior, including default-off SDMA mode.

These are hardware fixtures, never native logo or compositor milestones.
"""
import json
import struct
import time
import unittest

from prospero.tests import test_gpu_dcn as display

BAR = display.GPU_BAR5
FRAME = 1000000000 // 60
IH = 0x1900000
WB = 0x1910000
FLIP_IRQ = 0xeb80
OTG_MASTER_UPDATE_LOCK_0 = 0x1412c
OTG_GLOBAL_CONTROL0_0 = 0x14140


@unittest.skipUnless(display.QEMU, 'set PROSPERO_QEMU')
class NativeDcnCompatibility(unittest.TestCase):
    def machine(self, incoming=False):
        hw = display.TestProsperoGpuDcn()
        if incoming:
            hw.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
        self.addCleanup(hw.doCleanups)
        hw.setUp()
        return hw

    def setUp(self):
        self.hw = self.machine()

    def test_dentist_idle_and_applied_divider_are_read_only(self):
        off = 0x490
        done = (1 << 19) | (1 << 20)
        self.assertEqual(self.reg(off), done)
        self.reg(off, 0x005c7f00)  # status/readback writes cannot request a divider
        self.assertEqual(self.reg(off), done)
        for divider, refdivider, change in [(8, 24, 0), (0x45, 0x52, 1), (0x7e, 8, 0)]:
            request = divider | (refdivider << 24) | (change << 17) | (change << 21)
            self.reg(off, request)
            value = self.reg(off)
            self.assertEqual(value & 0x7f00, divider << 8)
            self.assertEqual(value & 0x440000, (change << 18) | (change << 22))
            self.assertEqual(value & done, done)
            self.assertEqual(value & 0x7f00007f, request & 0x7f00007f)
            self.assertEqual(self.reg(display.OTG_CONTROL_0), 0)
        self.hw.qmp.cmd('system_reset')
        self.hw._init_gpu_pci()
        self.assertEqual(self.reg(off), done)

    def test_explicit_clock_enable_status_is_read_only_and_pipe_local(self):
        # Native 7.00 804cd5b0 polls these before programming 0x98 timing.
        # Neither status bit implies PLL lock, OTG activation or a frame.
        for pipe in range(4):
            odm = 0x13e3c + pipe * 0x40
            otg = 0x14118 + pipe * 0x200
            self.reg(odm, 4)  # guest cannot manufacture the ON status
            self.reg(otg, 0x100)
            self.assertEqual(self.reg(odm), 0)
            self.assertEqual(self.reg(otg), 0)
            self.reg(odm, 3)
            self.reg(otg, 3)
            self.assertEqual(self.reg(odm), 7)
            self.assertEqual(self.reg(otg), 0x103)
            other = (pipe + 1) % 4
            self.assertEqual(self.reg(0x13e3c + other * 0x40) & 4, 0)
            self.assertEqual(self.reg(0x14118 + other * 0x200) & 0x100, 0)
            self.reg(odm, 0)
            self.reg(otg, 0)
            self.assertEqual(self.reg(odm), 0)
            self.assertEqual(self.reg(otg), 0)
            self.assertEqual(self.reg(display.OTG_CONTROL_0 + pipe * 0x200), 0)

    def test_opp_pipe_clock_on_follows_enable(self):
        # 13.20 DCE attach enables OPP pipes 0/1 and polls CLOCK_ON (bit 1).
        for pipe in range(4):
            opp = 0x13530 + pipe * 0x168
            self.reg(opp, 2)  # guest cannot manufacture the ON status
            self.assertEqual(self.reg(opp), 0)
            self.reg(opp, 0x11)  # CLOCK_EN with DIGITAL_BYPASS_EN retained
            self.assertEqual(self.reg(opp), 0x13)
            other = 0x13530 + (pipe + 1) % 4 * 0x168
            self.assertEqual(self.reg(other) & 2, 0)
            self.reg(opp, 0)
            self.assertEqual(self.reg(opp), 0)

    def reg(self, off, value=None, hw=None):
        hw = hw or self.hw
        if value is None:
            return hw.qt.readl(BAR + off)
        hw.qt.writel(BAR + off, value)

    def state(self, hw=None):
        return json.loads((hw or self.hw).qmp.cmd('qom-get',
            path='/machine/prospero-gpu', property='command-state'))

    def enable_ih(self):
        self.reg(0x4484, IH >> 8)
        self.reg(0x4488, 0)
        self.reg(0x4494, 0)
        self.reg(0x4498, WB)
        self.reg(0x4480, (1 << 28) | (1 << 17) | (1 << 8) | (8 << 1) | 1)
        hw = self.hw
        cap = hw._find_cap(0x20, 0, 0, 5)
        hdr = hw._cfgr(0x20, 0, 0, cap)
        hw._cfgw(0x20, 0, 0, cap + 4, 0xfee00000)
        hw._cfgw(0x20, 0, 0, cap + 8, 0)
        hw._cfgw(0x20, 0, 0, cap + 12, 0x41)
        hw._cfgw(0x20, 0, 0, cap, hdr | (1 << 16))

    def test_native_vertical_channels_one_and_two_use_distinct_ih_contexts(self):
        # Native 7.00 uses INT1/2 with INT0 disabled. First observe RAM,
        # so an MMIO status read cannot cause the interrupt under test.
        self.enable_ih()
        self.reg(display.OTG_V_TOTAL_0, 1124)
        self.reg(0x14090, 300)
        self.reg(0x14098, 200)
        # Level type (INT_TYPE, bit 24, clear): status is sticky until CLEAR.
        self.reg(0x14094, 0x100100)
        self.reg(0x1409c, 0x100100)
        self.reg(display.OTG_CONTROL_0, 1)
        first = (200 * FRAME + 1124) // 1125
        second = (300 * FRAME + 1124) // 1125
        self.hw.qt.clock_step(first - 1)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.hw.qt.clock_step(1)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x1e << 8), 8))
        self.hw.qt.clock_step(second - first)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 64))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH + 32, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x1e << 8), 7))
        self.assertEqual(self.reg(0x1408c) & (1 << 16), 0)
        self.hw.qt.clock_step(FRAME * 2)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 64))
        # Clear and disable INT2; only the acknowledged INT1 can recur.
        self.reg(0x1409c, 1 << 20)
        self.reg(0x14094, 0x100100)
        self.hw.qt.clock_step(FRAME)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 96))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH + 64, 32))
        self.assertEqual(iv[4], 7)

    def test_native_pulse_type_vertical_interrupt_recurs_every_frame(self):
        # Native 7.00 sets INT_TYPE (bit 24, pulse) on INT1/2 and does not
        # CLEAR each frame; a pulse source is raised at every line match.
        self.enable_ih()
        self.reg(display.OTG_V_TOTAL_0, 1124)
        self.reg(0x14098, 200)
        self.reg(0x1409c, 0x1000100)
        self.reg(display.OTG_CONTROL_0, 1)
        first = (200 * FRAME + 1124) // 1125
        self.hw.qt.clock_step(first)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        self.hw.qt.clock_step(FRAME)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 64))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH + 32, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x1e << 8), 8))
        # Disabling the channel stops it.
        self.reg(0x1409c, 0)
        self.hw.qt.clock_step(FRAME * 2)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 64))

    def test_vready_source_requires_global_sync_enable(self):
        # 7.00 dce-ih event 5 "vready": IH source 0x42 + OTG, context 0xff,
        # enabled by OTG_GLOBAL_SYNC_STATUS bit 18; bit 19 occurred, bit 22
        # clears it. The guest masks it until its OTG-start request.
        gss = 0x14128
        self.enable_ih()
        self.reg(display.OTG_V_TOTAL_0, 1124)
        self.reg(0x13fd8, (41 << 16) | 1080)  # V_BLANK_START/END
        self.reg(display.OTG_CONTROL_0, 1)
        self.hw.qt.clock_step(FRAME * 2)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.assertEqual(self.reg(gss) & (1 << 19), 0)
        self.reg(gss, 1 << 18)
        self.hw.qt.clock_step(FRAME)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x42 << 8), 0xff))
        self.assertEqual(self.reg(gss), (1 << 18) | (1 << 19))
        self.reg(gss, (1 << 18) | (1 << 22))
        self.assertEqual(self.reg(gss), 1 << 18)
        self.reg(gss, 0)
        self.hw.qt.clock_step(FRAME * 2)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))

    def test_migration_restores_pending_vertical_channel_selection(self):
        self.enable_ih()
        self.reg(display.OTG_V_TOTAL_0, 999)
        self.reg(0x14090, 300)
        self.reg(0x14098, 200)
        self.reg(0x14094, 1 << 8)
        self.reg(0x1409c, 1 << 8)
        self.reg(display.OTG_CONTROL_0, 1)
        clock = self.hw.qt.clock_step(1000000)
        target = self.machine(incoming=True)
        uri = f'tcp:127.0.0.1:{display._free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.hw.qmp.cmd('migrate', uri=uri)
        for hw in (self.hw, target):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = hw.qmp.cmd('query-migrate')
                if result.get('status') in ('completed', 'failed'):
                    break
                time.sleep(0.02)
            self.assertEqual(result.get('status'), 'completed', result)
        target.qt.cmd(f'clock_set {clock}')
        target.qt.clock_step((FRAME * 200 + 999) // 1000 - 1000000)
        self.assertEqual(target.qt.read_mem(WB, 4), struct.pack('<I', 32))
        self.assertEqual(struct.unpack('<8I', target.qt.read_mem(IH, 32))[4], 8)
        target.qt.clock_step(FRAME)
        self.assertEqual(target.qt.read_mem(WB, 4), struct.pack('<I', 64))
        self.assertEqual(struct.unpack('<8I', target.qt.read_mem(IH + 32, 32))[4], 7)
        target.qmp.cmd('system_reset')
        target._init_gpu_pci()
        target.qt.clock_step(FRAME)
        self.assertEqual(self.reg(0x14094, hw=target), 0)
        self.assertEqual(self.reg(0x1409c, hw=target), 0)
        self.assertEqual(self.state(target)['msi_deliveries'], 0)

    def surface(self):
        self.hw.qt.write_mem(display.FB_PA, struct.pack('<I', 0xff0000) * 4096)
        self.hw.qt.write_mem(display.FB_PA + 65536, struct.pack('<I', 0xff) * 4096)
        self.hw._program_scanout(64, 64, 8)
        self.reg(display.OTG_V_TOTAL_0, 1124)
        self.reg(display.OTG_V_BLANK_SE_0, 1080)

    def test_flip_timer_delivers_ih_and_msi_without_mmio_poll_or_sdma(self):
        self.surface()
        self.enable_ih()
        self.reg(FLIP_IRQ, 3 | (1 << 8))  # level, enable, clear old occurrence
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM + 65536)
        self.hw.qt.clock_step(16000000 - 1)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.hw.qt.clock_step(1)
        # First observation is RAM, not a DCN MMIO read or screendump.
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH, 32))
        self.assertEqual(iv[0], 4 | (0x4f << 8))
        self.assertEqual(iv[4], 0)
        self.assertEqual(self.reg(display.HUBP_INUSE_0), display.FB_VM + 65536)
        self.assertEqual(self.reg(FLIP_IRQ), 3 | (3 << 16))
        self.assertFalse(self.state()['enabled'])
        self.assertEqual(self.state()['packets'], 0)
        self.assertEqual(self.state()['msi_deliveries'], 1)
        self.assertRegex(self.hw.qmp.hmp('info lapic'), r'IRR\s+65\s')
        self.assertEqual(self.hw._dump('native-compat-flip')[2], b'\0\0\xff' * 4096)

    def test_flip_status_readonly_w1c_mask_and_rearm(self):
        self.surface()
        self.enable_ih()
        self.reg(FLIP_IRQ, 2 | (1 << 8))
        self.assertEqual(self.reg(FLIP_IRQ), 2)
        self.reg(display.HUBP_FLIP_CTL_0, 2)  # Immediate flip.
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM + 65536)
        self.assertEqual(self.reg(FLIP_IRQ), 2 | (1 << 16))
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.reg(FLIP_IRQ, 3)  # Enable a pending level source.
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM)
        self.assertEqual(self.state()['msi_deliveries'], 1)  # Sticky, no duplicate.
        self.reg(FLIP_IRQ, 3 | (1 << 8))
        self.assertEqual(self.reg(FLIP_IRQ), 3)
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM + 65536)
        self.assertEqual(self.state()['msi_deliveries'], 2)
        self.reg(FLIP_IRQ, 3 | (1 << 8) | (15 << 16))
        self.assertEqual(self.reg(FLIP_IRQ), 3)  # Guest cannot forge status/away events.

    def test_otg_master_lock_defers_routed_flip_until_unlock(self):
        self.surface()
        self.enable_ih()
        self.reg(FLIP_IRQ, 3 | (1 << 8))
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM + 65536)
        # Select OTG1 as the master for OTG0, then hold the pending flip.
        self.reg(OTG_GLOBAL_CONTROL0_0, 1 << 25)
        master = OTG_MASTER_UPDATE_LOCK_0 + 0x200
        self.reg(master, 1)
        with self.subTest(stage='lock acknowledged'):
            self.assertEqual(self.reg(master), 0x101)
        self.hw.qt.clock_step(FRAME * 2)
        with self.subTest(stage='no retirement while locked'):
            self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
            self.assertEqual(self.reg(display.HUBP_INUSE_0), display.FB_VM)
            self.assertEqual(self.hw._dump('master-locked')[2], b'\xff\0\0' * 4096)
        self.reg(master, 1 << 8)  # Clear request while writing the RO status.
        self.assertEqual(self.reg(master), 0)
        self.hw.qt.clock_step(16000000 - 1)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.hw.qt.clock_step(1)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        self.assertEqual(self.reg(display.HUBP_INUSE_0), display.FB_VM + 65536)
        self.assertEqual(self.hw._dump('master-released')[2], b'\0\0\xff' * 4096)
        self.hw.qt.clock_step(FRAME)
        self.assertEqual(self.state()['msi_deliveries'], 1)

    def test_vline_interrupts_work_without_sdma_execution(self):
        self.enable_ih()
        self.reg(display.OTG_V_TOTAL_0, 999)
        self.reg(0x14088, 100)
        self.reg(0x1408c, 1 << 8)
        self.reg(display.OTG_CONTROL_0, 1)
        self.hw.qt.clock_step((FRAME * 100 + 999) // 1000)
        self.assertEqual(self.hw.qt.read_mem(WB, 4), struct.pack('<I', 32))
        iv = struct.unpack('<8I', self.hw.qt.read_mem(IH, 32))
        self.assertEqual((iv[0], iv[4]), (4 | (0x1e << 8), 6))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        self.assertEqual(self.state()['packets'], 0)

    def test_bad_ih_configuration_cannot_publish_flip_interrupt(self):
        self.surface()
        self.enable_ih()
        self.reg(0x4480, self.reg(0x4480) | (4 << 28))  # Unsupported space 5.
        self.reg(FLIP_IRQ, 3 | (1 << 8))
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM + 65536)
        self.hw.qt.clock_step(16000000)
        self.assertEqual(self.hw.qt.read_mem(IH, 32), bytes(32))
        self.assertEqual(self.hw.qt.read_mem(WB, 4), bytes(4))
        self.assertEqual(self.state()['msi_deliveries'], 0)
        self.assertIn('unsupported', self.state()['blocker'])
        self.assertEqual(self.reg(display.HUBP_INUSE_0), display.FB_VM + 65536)

    def test_disabling_one_otg_does_not_cancel_other_pipe_flip(self):
        self.surface()
        # HUBP1 -> MPCC1 -> OPP1 -> OTG1, independent of pipe 0.
        self.reg(0x13e6c, 1 << 8)
        self.reg(0x11d30, 1)
        self.reg(0x11d38, 1)
        self.reg(0x141bc, 1124)
        self.reg(0x141d8, 1080)
        self.reg(0x14204, 1)
        self.reg(display.HUBP_PRI_ADDR_0 + 0x370, display.FB_VM + 65536)
        self.reg(display.OTG_CONTROL_0, 0)
        self.hw.qt.clock_step(16000000)
        self.assertEqual(self.reg(display.HUBP_INUSE_0 + 0x370), display.FB_VM + 65536)

    def test_scanout_rejects_mmio_instead_of_reading_gpu_registers_as_pixels(self):
        self.surface()
        self.reg(display.DCN_VM_FB_BASE, 0)
        self.reg(display.DCN_VM_FB_TOP, 0)
        self.reg(display.DCN_VM_FB_OFFSET, 0)
        self.reg(display.HUBP_FLIP_CTL_0, 2)
        self.reg(display.HUBP_PRI_ADDR_0, BAR)
        before = json.loads(self.hw.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='access-log'))['reads']
        self.assertEqual(set(self.hw._dump('mmio-rejected')[2]), {0})
        after = json.loads(self.hw.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='access-log'))['reads']
        self.assertEqual(after, before)
        self.assertIn('RAM', self.hw.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='scanout'))

    def test_migration_rebuilds_pending_flip_timer_once_and_reset_cancels(self):
        self.surface()
        self.hw._map_scanout_vmid(1, 64, 0x00ff00)
        self.hw._map_scanout_vmid(2, 64, 0x0000ff)
        self.reg(display.HUBP_FLIP_CTL_0, 2)
        self.reg(display.HUBP_VMID_0, 1)
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM)
        self.reg(display.HUBP_FLIP_CTL_0, 0)
        self.enable_ih()
        self.reg(FLIP_IRQ, 3 | (1 << 8))
        self.reg(display.HUBP_VMID_0, 2)
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM)
        self.reg(display.HUBP_VMID_0, 0)
        clock = self.hw.qt.clock_step(1000000)
        target = self.machine(incoming=True)
        uri = f'tcp:127.0.0.1:{display._free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.hw.qmp.cmd('migrate', uri=uri)
        for hw in (self.hw, target):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = hw.qmp.cmd('query-migrate')
                if result.get('status') in ('completed', 'failed'):
                    break
                time.sleep(0.02)
            self.assertEqual(result.get('status'), 'completed', result)
        target.qt.cmd(f'clock_set {clock}')
        self.assertEqual(target.qt.read_mem(WB, 4), bytes(4))
        self.assertEqual(target._dump('restored-active')[2], b'\0\xff\0' * 4096)
        target.qt.clock_step(15000000)
        self.assertEqual(target.qt.read_mem(WB, 4), struct.pack('<I', 32))
        self.assertEqual(target._dump('restored-pending')[2], b'\0\0\xff' * 4096)
        self.assertEqual(self.state(target)['msi_deliveries'], 1)
        target.qt.clock_step(FRAME * 2)
        self.assertEqual(self.state(target)['msi_deliveries'], 1)
        self.reg(FLIP_IRQ, 3 | (1 << 8), target)
        self.reg(display.HUBP_PRI_ADDR_0, display.FB_VM, target)
        target.qmp.cmd('system_reset')
        target._init_gpu_pci()
        target.qt.clock_step(FRAME * 2)
        self.assertEqual(self.reg(FLIP_IRQ, hw=target), 0)
        self.assertEqual(self.state(target)['msi_deliveries'], 0)

    def test_vcn_vcpu_report_needs_clock_and_reset_release(self):
        cntl, reset, status = 0x8058 * 4, 0x8060 * 4, 0x806f * 4
        self.assertEqual(self.reg(status), 0)
        self.reg(reset, 8)
        self.reg(reset, 0)                      # no VCPU clock: no report
        self.assertEqual(self.reg(status), 0)
        self.reg(cntl, 0x200)
        self.assertEqual(self.reg(status), 0)   # clock alone: no report
        self.reg(reset, 0)                      # no release edge: no report
        self.assertEqual(self.reg(status), 0)
        self.reg(reset, 8)
        self.assertEqual(self.reg(status), 0)
        self.reg(reset, 0)
        self.assertEqual(self.reg(status), 2)
        self.reg(status, 0)                     # the driver clears it before a restart
        self.assertEqual(self.reg(status), 0)
        self.hw.qmp.cmd('system_reset')
        self.hw._init_gpu_pci()
        self.assertEqual(self.reg(status), 0)

    def test_failed_display_irq_does_not_cancel_unrelated_sdma_poll(self):
        from prospero.tests import test_gpu_engine as engine
        hw = engine.TestGpuEngine()
        self.addCleanup(hw.doCleanups)
        hw.setUp()
        hw.configure()
        hw.submit(engine.poll_packet(engine.SRC, 73) + engine.fence_packet(engine.FENCE, 0x1234))
        self.assertTrue(hw.state()['poll_waiting'])
        # Flip completion with no IH configured is an IRQ-path error, not
        # permission to cancel an already pending SDMA memory poll.
        hw.qt.writel(BAR + FLIP_IRQ, 3)
        hw.qt.writel(BAR + display.HUBP_FLIP_CTL_0, 2)
        hw.qt.writel(BAR + display.HUBP_PRI_ADDR_0, display.FB_VM)
        self.assertTrue(hw.state()['poll_waiting'])
        hw.qt.write_mem(engine.SRC, struct.pack('<I', 73))
        hw.qt.clock_step(4000)
        self.assertEqual(hw.qt.read_mem(engine.FENCE, 4), struct.pack('<I', 0x1234))
