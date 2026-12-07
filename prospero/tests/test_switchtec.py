# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for Prospero Switchtec_x28 (40:02.5).

Verifies the PCI identity, BAR0 (Switchtec GAS), BAR4 (NVMe registers), and
MSI-X capability placement on BAR4 for prospero-titania-f15 (11f8:4028):
  1. PCI identity (11f8:4028, class 068000) and non-zero BAR0/BAR4 sizing.
  2. Switchtec GAS BAR0 (+0x10000 ntb_info, +0x14000 part_cfg0, part_op).
  3. NVMe BAR4 registers (CAP, VS) and MSI-X capability targeting BAR4
     (BIR == 4, QSIZE == 15 -> 16 vectors).

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_switchtec -v
"""
import os
import socket
import subprocess
import time
import unittest
from pathlib import Path

QEMU = os.environ.get('PROSPERO_QEMU')

GAS_BAR0 = 0xf2000000
NVME_BAR4 = 0xf2100000


def _free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


class _QTest:
    def __init__(self, port):
        deadline = time.monotonic() + 10.0
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=5.0)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        self.f = self.sock.makefile('r', encoding='ascii')

    def cmd(self, line):
        self.sock.sendall((line + '\n').encode('ascii'))
        resp = self.f.readline()
        if not resp:
            raise EOFError(f'qtest EOF after {line!r}')
        resp = resp.rstrip('\r\n')
        if not resp.startswith('OK'):
            raise RuntimeError(f'qtest {line!r} -> {resp!r}')
        return resp

    def readb(self, addr):
        return int(self.cmd(f'readb 0x{addr:x}').split()[1], 16)

    def readw(self, addr):
        return int(self.cmd(f'readw 0x{addr:x}').split()[1], 16)

    def readl(self, addr):
        return int(self.cmd(f'readl 0x{addr:x}').split()[1], 16)

    def writel(self, addr, val):
        self.cmd(f'writel 0x{addr:x} 0x{val:x}')

    def outl(self, port, val):
        self.cmd(f'outl 0x{port:x} 0x{val:x}')

    def inl(self, port):
        return int(self.cmd(f'inl 0x{port:x}').split()[1], 16)

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


class TestSwitchtec(unittest.TestCase):
    def setUp(self):
        qemu = QEMU
        if not qemu or not Path(qemu).exists():
            self.skipTest('PROSPERO_QEMU not set or binary missing')

        port = _free_port()
        pc_bios = Path(qemu).parent / 'pc-bios'
        argv = [
            qemu,
            '-L', str(pc_bios),
            '-machine', 'prospero,memory-backend=ram',
            '-object', 'memory-backend-ram,id=ram,size=256M',
            '-accel', 'tcg',
            '-smp', '1',
            '-nodefaults',
            '-display', 'none',
            '-no-user-config',
            '-S',
            '-qtest', f'tcp:127.0.0.1:{port},server=on',
            '-qtest-log', 'none',
        ]
        self.proc = subprocess.Popen(
            argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.qt = _QTest(port)
        self._init_switchtec_pci()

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

    def _init_switchtec_pci(self):
        self._cfgw(0, 1, 1, 0x18, 0x00404000)
        self._cfgw(0, 1, 1, 0x20, 0xf4f0f200)
        self._cfgw(0, 1, 1, 0x04, 0x0007)
        # 40:02.5 (devfn 0x15)
        vid_did = self._cfgr(0x40, 2, 5, 0x00)
        self.assertEqual(vid_did, 0x402811f8, 'Switchtec_x28 40:02.5 not found')
        cls_rev = self._cfgr(0x40, 2, 5, 0x08)
        self.assertEqual(cls_rev >> 8, 0x068000)

        # Assign BAR0 (Switchtec GAS) and BAR4 (NVMe + MSI-X)
        self._cfgw(0x40, 2, 5, 0x10, GAS_BAR0)
        self._cfgw(0x40, 2, 5, 0x14, 0)
        self._cfgw(0x40, 2, 5, 0x20, NVME_BAR4)
        self._cfgw(0x40, 2, 5, 0x24, 0)
        self._cfgw(0x40, 2, 5, 0x04, 0x0006)

    def test_1_gas_bar0_and_part_op(self):
        self.assertEqual(self.qt.readb(GAS_BAR0 + 0x10000), 2)
        self.assertEqual(self.qt.readb(GAS_BAR0 + 0x10001), 0)
        self.assertEqual(self.qt.readw(GAS_BAR0 + 0x1000c), 0x4015)
        self.assertEqual(self.qt.readl(GAS_BAR0 + 0x14000), 2)
        self.assertEqual(self.qt.readl(GAS_BAR0 + 0x1401c), 2)
        self.qt.writel(GAS_BAR0 + 0x14004, 1)
        self.assertEqual(self.qt.readl(GAS_BAR0 + 0x14000), 2)

    def test_2_nvme_bar4_and_msix_bir4(self):
        cap_lo = self.qt.readl(NVME_BAR4 + 0x00)
        cap_hi = self.qt.readl(NVME_BAR4 + 0x04)
        self.assertNotEqual(cap_lo | cap_hi, 0, 'NVMe CAP on BAR4 must be non-zero')
        vs = self.qt.readl(NVME_BAR4 + 0x08)
        self.assertGreaterEqual(vs, 0x00010000)

        # Walk PCI capability list to find MSI-X (cap ID 0x11)
        ptr = self._cfgr(0x40, 2, 5, 0x34) & 0xff
        msix_cap = None
        for _ in range(16):
            if ptr == 0:
                break
            hdr = self._cfgr(0x40, 2, 5, ptr)
            if (hdr & 0xff) == 0x11:
                msix_cap = ptr
                break
            ptr = (hdr >> 8) & 0xff
        self.assertIsNotNone(msix_cap, 'MSI-X capability missing')
        msg_ctrl = (self._cfgr(0x40, 2, 5, msix_cap) >> 16) & 0xffff
        self.assertEqual(msg_ctrl & 0x7ff, 15, 'Expected 16 MSI-X vectors (QSIZE=15)')
        tbl_off = self._cfgr(0x40, 2, 5, msix_cap + 4)
        pba_off = self._cfgr(0x40, 2, 5, msix_cap + 8)
        self.assertEqual(tbl_off & 0x7, 4, 'MSI-X table BIR must be BAR4')
        self.assertEqual(pba_off & 0x7, 4, 'MSI-X PBA BIR must be BAR4')

    def test_3_nvme_bar4_ctrl_enable_disable(self):
        self.assertEqual(self.qt.readl(NVME_BAR4 + 0x1c) & 1, 0)
        self.qt.writel(NVME_BAR4 + 0x24, 0x000f000f)
        self.qt.writel(NVME_BAR4 + 0x28, 0x01000000)
        self.qt.writel(NVME_BAR4 + 0x2c, 0)
        self.qt.writel(NVME_BAR4 + 0x30, 0x01010000)
        self.qt.writel(NVME_BAR4 + 0x34, 0)
        self.qt.writel(NVME_BAR4 + 0x14, 0x00460001)
        for _ in range(50):
            if self.qt.readl(NVME_BAR4 + 0x1c) & 1:
                break
            time.sleep(0.01)
        self.assertEqual(self.qt.readl(NVME_BAR4 + 0x1c) & 1, 1)
        self.qt.writel(NVME_BAR4 + 0x14, 0)
        for _ in range(50):
            if (self.qt.readl(NVME_BAR4 + 0x1c) & 1) == 0:
                break
            time.sleep(0.01)
        self.assertEqual(self.qt.readl(NVME_BAR4 + 0x1c) & 1, 0)


if __name__ == '__main__':
    unittest.main()
