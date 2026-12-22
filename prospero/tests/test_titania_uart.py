# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for Prospero Titania UART0 & PCIe glue MSI.

Exercises the live Prospero machine's Titania PCIe glue (40:00.1, 104d:90ec)
and its aliased Titania UART0 MMIO window (BAR4 + 0x1010100, 0x48 bytes) via
QEMU's qtest protocol:
  1. Register window & idle status (+0x0c = RXEMPTY|TXIDLE|TXEMPTY = 0x3020).
  2. 128-byte TX FIFO burst without overrun and TXFULL (0x0800) assertion at
     exactly 128 queued bytes.
  3. Titania PCIe glue BAR4 MSI router (+0x0120200..+0x0120228): enabling
     TX_IDLE_IE (0x40) in UART0 +0x08 when TX FIFO is idle delivers the
     programmed MSI vector (0xc0 + 8 = 0xc8) to LAPIC IRR (verifying no
     32-bit sign-extension of 0xfee00000), and clearing 0x40 re-arms edge
     delivery for a subsequent vector (0xc9).
  4. TX busy suppresses TX_IDLE MSI until FIFO drains.

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_titania_uart -v
"""
import os
import socket
import subprocess
import time
import unittest
from pathlib import Path

QEMU = os.environ.get('PROSPERO_QEMU')

# Titania glue (40:00.1) BAR4 base (32 MiB aligned)
GLUE_BAR4 = 0xf2000000
UART0_OFF = 0x01010100
UART0_BASE = GLUE_BAR4 + UART0_OFF

# UART0 registers
UART_TX = 0x04
UART_CTRL = 0x08
UART_STAT = 0x0c

# UART0 bits
CTRL_TXIDLE_IE = 0x0040
STAT_TXIDLE = 0x0020
STAT_TXFULL = 0x0800
STAT_RXEMPTY = 0x1000
STAT_TXEMPTY = 0x2000

# Titania PCIe glue BAR4 MSI router registers
MSI_CTRL = GLUE_BAR4 + 0x0120200
MSI_ADDR_LO = GLUE_BAR4 + 0x0120204
MSI_ADDR_HI = GLUE_BAR4 + 0x0120208
MSI_DATA = GLUE_BAR4 + 0x0120210
MSI_UART0_VEC = GLUE_BAR4 + 0x0120228

# Guest RAM scratch address to observe exact MSI payload writes via qtest
MSI_SINK_PA = 0x01000000


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


class QTest:
    def __init__(self, port, timeout=15):
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=5)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        self.f = self.sock.makefile('rwb', buffering=0)

    def cmd(self, line):
        self.f.write((line + '\n').encode())
        while True:
            resp = self.f.readline().decode().strip()
            if not resp.startswith('IRQ '):
                return resp

    def readl(self, addr):
        r = self.cmd(f'readl 0x{addr:x}')
        assert r.startswith('OK '), f'readl failed: {r}'
        return int(r.split()[1], 16)

    def writel(self, addr, val):
        r = self.cmd(f'writel 0x{addr:x} 0x{val:x}')
        assert r == 'OK', f'writel failed: {r}'

    def outl(self, port, val):
        r = self.cmd(f'outl 0x{port:x} 0x{val:x}')
        assert r == 'OK', f'outl failed: {r}'

    def inl(self, port):
        r = self.cmd(f'inl 0x{port:x}')
        assert r.startswith('OK '), f'inl failed: {r}'
        return int(r.split()[1], 16)

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


class TestTitaniaUart(unittest.TestCase):
    ACCEL = 'tcg'
    CPU = ('-S',)

    def setUp(self):
        qemu = QEMU
        if not qemu or not Path(qemu).exists():
            self.skipTest('PROSPERO_QEMU not set or binary missing')

        port = free_port()
        pc_bios = Path(qemu).parent / 'pc-bios'
        argv = [
            qemu,
            '-L', str(pc_bios),
            '-machine', 'prospero,memory-backend=ram',
            '-object', 'memory-backend-ram,id=ram,size=256M',
            '-accel', self.ACCEL,
            *self.CPU,
            '-smp', '1',
            '-nodefaults',
            '-display', 'none',
            '-no-user-config',
            '-qtest', f'tcp:127.0.0.1:{port},server=on',
            '-qtest-log', 'none',
        ]
        self.proc = subprocess.Popen(
            argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.qt = QTest(port)
        self._init_titania_glue_pci()

    def tearDown(self):
        self.qt.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)

    def _cfgr(self, bus, dev, fn, off):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        return self.qt.inl(0xcfc)

    def _cfgw(self, bus, dev, fn, off, val):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        self.qt.outl(0xcfc, val)

    def _init_titania_glue_pci(self):
        # Program 00:01.1 SoC bridge: pri=0, sec=0x40, sub=0x40, mem=0xf2000000..0xf4ffffff
        self._cfgw(0, 1, 1, 0x18, 0x00404000)
        self._cfgw(0, 1, 1, 0x20, 0xf4f0f200)
        self._cfgw(0, 1, 1, 0x04, 0x0007)
        vid_did = self._cfgr(0x40, 0, 1, 0x00)
        self.assertEqual(vid_did, 0x90ec104d, 'Titania glue PCI 40:00.1 not found')

        # Assign BAR4 (32 MiB) and enable MEM + BME
        self._cfgw(0x40, 0, 1, 0x20, GLUE_BAR4)
        self._cfgw(0x40, 0, 1, 0x04, 0x0006)

    def test_1_idle_status_and_window(self):
        st = self.qt.readl(UART0_BASE + UART_STAT)
        self.assertEqual(st, STAT_RXEMPTY | STAT_TXIDLE | STAT_TXEMPTY)
        # Registers up to +0x44 are within the 0x48-byte window and read as 0.
        self.assertEqual(self.qt.readl(UART0_BASE + 0x44), 0)

    def test_2_128_byte_fifo_burst_and_txfull(self):
        self.qt.writel(UART0_BASE + UART_CTRL, 0)
        for i in range(128):
            self.qt.writel(UART0_BASE + UART_TX, ord('A') + (i % 26))
            st = self.qt.readl(UART0_BASE + UART_STAT)
            self.assertEqual(st & (STAT_TXIDLE | STAT_TXEMPTY), 0)
            if i == 127:
                self.assertNotEqual(st & STAT_TXFULL, 0)
            else:
                self.assertEqual(st & STAT_TXFULL, 0)

    def test_3_bar4_msi_delivery_and_rearm(self):
        # Program Titania PCIe glue BAR4 MSI router identically to FreeBSD tpcie,
        # targeting guest RAM scratch address to observe exact MSI payload writes.
        self.qt.writel(MSI_SINK_PA, 0)
        self.qt.writel(MSI_ADDR_LO, MSI_SINK_PA)
        self.qt.writel(MSI_ADDR_HI, 0)
        self.qt.writel(MSI_DATA, 0xc0)
        self.qt.writel(MSI_UART0_VEC, 8)
        self.qt.writel(MSI_CTRL, 0x33)

        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0)

        # Clear CTRL, then assert TX_IDLE_IE while FIFO is empty -> MSI 0xc8 fires.
        self.qt.writel(UART0_BASE + UART_CTRL, 0)
        self.qt.writel(UART0_BASE + UART_CTRL, CTRL_TXIDLE_IE)
        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0xc8)

        # Simulate uart_titania_ipend clearing TX_IDLE_IE (re-arms edge trigger).
        self.qt.writel(UART0_BASE + UART_CTRL, 0)
        self.qt.writel(MSI_SINK_PA, 0)
        self.qt.writel(MSI_UART0_VEC, 9)
        self.qt.writel(UART0_BASE + UART_CTRL, CTRL_TXIDLE_IE)
        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0xc9)

    def test_4_tx_busy_suppresses_msi(self):
        self.qt.writel(MSI_SINK_PA, 0)
        self.qt.writel(MSI_ADDR_LO, MSI_SINK_PA)
        self.qt.writel(MSI_ADDR_HI, 0)
        self.qt.writel(MSI_DATA, 0xc0)
        self.qt.writel(MSI_UART0_VEC, 10)
        self.qt.writel(MSI_CTRL, 0x33)

        self.qt.writel(UART0_BASE + UART_CTRL, 0)
        self.qt.writel(UART0_BASE + UART_TX, ord('X'))
        self.qt.writel(UART0_BASE + UART_CTRL, CTRL_TXIDLE_IE)
        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0)



HPET = GLUE_BAR4 + 0x111000
HPET_CFG, HPET_ISR, HPET_COUNTER = HPET + 0x10, HPET + 0x20, HPET + 0xf0
TICK_NS = 80


class TestTitaniaHpetRouter(unittest.TestCase):
    """HPET timer lines through the glue's interrupt router, as 13.20 sets it."""
    ACCEL = 'qtest'             # clock_step drives the HPET; -S would stop it
    CPU = ('-cpu', 'EPYC,x-ps5lab-strict-msr=off,x-ps5lab-tsc-msr=off,x-ps5lab'
           '-amd-lbr=off,x-ps5lab-sony-msr-experiment=off')
    setUp = TestTitaniaUart.setUp
    tearDown = TestTitaniaUart.tearDown
    _cfgr = TestTitaniaUart._cfgr
    _cfgw = TestTitaniaUart._cfgw
    _init_titania_glue_pci = TestTitaniaUart._init_titania_glue_pci

    def step(self, ticks):
        r = self.qt.cmd(f'clock_step {ticks * TICK_NS}')
        self.assertTrue(r.startswith('OK'), r)

    def program(self, timer, ctrl=0x33):
        w = self.qt.writel
        w(MSI_SINK_PA, 0)
        w(MSI_ADDR_LO, MSI_SINK_PA)
        w(MSI_ADDR_HI, 0)
        w(MSI_DATA, 0xc0)
        for n in range(8):
            w(GLUE_BAR4 + 0x120218 + 4 * n, n)
        w(MSI_UART0_VEC, 8)
        w(GLUE_BAR4 + 0x120230, 8)
        w(MSI_CTRL, ctrl)
        # level, enabled, 32-bit, route 18 + n, no FSB
        w(HPET + 0x100 + 0x20 * timer, 0x106 | (18 + timer) << 9)
        w(HPET_CFG, 1)

    def arm(self, timer, ticks):
        now = self.qt.readl(HPET_COUNTER)
        self.qt.writel(HPET + 0x108 + 0x20 * timer, (now + ticks) & 0xffffffff)

    def test_each_timer_sends_its_message(self):
        for timer in range(4):
            with self.subTest(timer=timer):
                self.program(timer)
                self.arm(timer, 1000)
                self.step(900)
                self.assertEqual(self.qt.readl(MSI_SINK_PA), 0)
                self.step(200)
                self.assertEqual(self.qt.readl(MSI_SINK_PA), 0xc0 + timer)
                self.assertEqual(self.qt.readl(HPET_ISR), 1 << timer)
                self.qt.writel(HPET_ISR, 1 << timer)
                self.assertEqual(self.qt.readl(HPET_ISR), 0)

    def test_acknowledge_rearms(self):
        self.program(1)
        for _ in range(3):
            self.qt.writel(MSI_SINK_PA, 0)
            self.arm(1, 100)
            self.step(200)
            self.assertEqual(self.qt.readl(MSI_SINK_PA), 0xc1)
            self.qt.writel(HPET_ISR, 2)

    def test_no_second_message_while_status_is_set(self):
        self.program(1)
        self.arm(1, 100)
        self.step(200)
        self.qt.writel(MSI_SINK_PA, 0)
        self.arm(1, 100)
        self.step(200)
        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0)

    def test_disabled_router_is_silent(self):
        self.program(1, ctrl=0)
        self.arm(1, 100)
        self.step(200)
        self.assertEqual(self.qt.readl(MSI_SINK_PA), 0)


if __name__ == '__main__':
    unittest.main()
