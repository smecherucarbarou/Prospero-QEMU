# SPDX-License-Identifier: MIT
"""qtest checks for the Prospero time base the 07.00 kernel assumes.

- Titania HPET (glue 40:00.1 BAR4 + 0x111000): hpet_pci fixes the period at
  80,000,000 fs on this platform, so the counter must run at 12.5 MHz and
  report that period.
- Salina timer ("mtktimer", 40:00.5 BAR4 + 0x20018/0x20028): the TSC
  calibration counts 25,000,000 ticks per second, so it must run at 25 MHz.

Run with:
    PROSPERO_QEMU=<absolute path to qemu exe> \
        python -m unittest prospero.tests.test_timebase -v
"""
import subprocess
import unittest
from pathlib import Path

from prospero.tests.test_titania_uart import QEMU, GLUE_BAR4, QTest, free_port

HPET = GLUE_BAR4 + 0x111000
SALINA_BAR4 = 0xf4000000


class TestTimebase(unittest.TestCase):
    def setUp(self):
        if not QEMU or not Path(QEMU).exists():
            self.skipTest('PROSPERO_QEMU not set or binary missing')
        port = free_port()
        argv = [QEMU, '-L', str(Path(QEMU).parent / 'pc-bios'),
                '-machine', 'prospero,memory-backend=ram',
                '-object', 'memory-backend-ram,id=ram,size=256M',
                '-accel', 'qtest', '-smp', '1', '-nodefaults', '-display', 'none',
                '-no-user-config', '-S',
                '-qtest', f'tcp:127.0.0.1:{port},server=on', '-qtest-log', 'none']
        # clock_step needs the qtest accelerator; the TCG-only CPU
        # experiments are unrelated to the timers under test.
        for prop in ('sony-msr-experiment', 'strict-msr', 'tsc-msr', 'amd-lbr'):
            argv += ['-global', f'EPYC-x86_64-cpu.x-ps5lab-{prop}=off']
        self.proc = subprocess.Popen(argv, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        self.qt = QTest(port)
        # SoC bridge 00:01.1: secondary bus 0x40, window 0xf2000000-0xf4ffffff.
        self._cfgw(0, 1, 1, 0x18, 0x00404000)
        self._cfgw(0, 1, 1, 0x20, 0xf4f0f200)
        self._cfgw(0, 1, 1, 0x04, 0x0007)

    def tearDown(self):
        self.qt.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)

    def _cfgw(self, bus, dev, fn, off, val):
        self.qt.outl(0xcf8, 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | off)
        self.qt.outl(0xcfc, val)

    def _cfgr(self, bus, dev, fn, off):
        self.qt.outl(0xcf8, 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | off)
        return self.qt.inl(0xcfc)

    def _step_ns(self, ns):
        r = self.qt.cmd(f'clock_step {ns}')
        self.assertTrue(r.startswith('OK'), r)

    def test_titania_hpet_runs_at_12_5_mhz(self):
        self.assertEqual(self._cfgr(0x40, 0, 1, 0), 0x90ec104d)
        self._cfgw(0x40, 0, 1, 0x20, GLUE_BAR4)
        self._cfgw(0x40, 0, 1, 0x04, 0x0006)
        self.assertEqual(self.qt.readl(HPET + 0x04), 80_000_000)   # period, fs
        self.qt.writel(HPET + 0x10, 1)                               # ENABLE_CNF
        before = self.qt.readl(HPET + 0xf0)
        self._step_ns(1_000_000)
        self.assertEqual(self.qt.readl(HPET + 0xf0) - before, 12_500)

    def test_salina_timer_runs_at_25_mhz(self):
        self.assertEqual(self._cfgr(0x40, 0, 5, 0) & 0xffff, 0x104d)
        self._cfgw(0x40, 0, 5, 0x20, SALINA_BAR4)
        self._cfgw(0x40, 0, 5, 0x04, 0x0006)
        for off in (0x20018, 0x20028):
            before = self.qt.readl(SALINA_BAR4 + off)
            self._step_ns(1_000_000)
            after = self.qt.readl(SALINA_BAR4 + off)
            self.assertEqual((after - before) & 0xffffffff, 25_000, hex(off))


if __name__ == '__main__':
    unittest.main()
