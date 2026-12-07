# SPDX-License-Identifier: MIT
"""Shared qtest harness for the Prospero SBL mailbox tests.

Drives the PSP PCI function (20:00.2) SBL channel A doorbell of a live
Prospero machine.  Skipped unless PROSPERO_QEMU names a built binary.
"""
import os
import socket
import struct
import subprocess
import time
import unittest
from pathlib import Path
from prospero.run import Qmp

QEMU = os.environ.get('PROSPERO_QEMU')

# PSP PCI (20:00.2) BAR2 base and SBL channel A doorbell offsets
PSP_BAR2 = 0xf0800000
SBL_MBOX = PSP_BAR2 + 0x10000
SBL_A_CMD = SBL_MBOX + 0x564
SBL_A_PA_LO = SBL_MBOX + 0x568
SBL_A_PA_HI = SBL_MBOX + 0x56c

# Guest physical addresses (within 256 MiB RAM)
MSG_PA = 0x01000000
SRC_PA = 0x01020000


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

    def memwrite(self, addr, data):
        hx = data.hex()
        r = self.cmd(f'write 0x{addr:x} 0x{len(data):x} 0x{hx}')
        assert r == 'OK', f'write failed: {r}'

    def memread(self, addr, length):
        r = self.cmd(f'read 0x{addr:x} 0x{length:x}')
        assert r.startswith('OK '), f'read failed: {r}'
        hx = r.split()[1]
        if hx.startswith('0x'):
            hx = hx[2:]
        return bytes.fromhex(hx)

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


class SblMachineTestCase(unittest.TestCase):
    def setUp(self):
        qemu = QEMU
        if not qemu or not Path(qemu).exists():
            self.skipTest('PROSPERO_QEMU not set or binary missing')

        port = free_port()
        qmp_port = free_port()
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
            '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
        ]
        self.proc = subprocess.Popen(
            argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.qt = QTest(port)
        self.qmp = Qmp(qmp_port)
        self._init_psp_pci()
        # A spawned module with no backend, for routing-isolation checks.
        self.service_handle = self._spawn_service(b'80021000')

    def tearDown(self):
        self.qt.close()
        self.qmp.sock.close()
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

    def _init_psp_pci(self):
        # Program 00:08.1 GPU/PSP bridge: pri=0, sec=0x20, sub=0x20, mem=0xf0000000..0xf1ffffff
        self._cfgw(0, 8, 1, 0x18, 0x00202000)
        self._cfgw(0, 8, 1, 0x20, 0xf1f0f000)
        self._cfgw(0, 8, 1, 0x04, 0x0007)
        vid_did = self._cfgr(0x20, 0, 2, 0x00)
        self.assertNotEqual(vid_did, 0xffffffff, 'PSP PCI 20:00.2 not found')

        # Assign BAR2 and enable MEM + BME
        self._cfgw(0x20, 0, 2, 0x18, PSP_BAR2)
        self._cfgw(0x20, 0, 2, 0x04, 0x0006)

    def _sbl_call(self, msg_bytes, frame=True):
        msg = bytearray(msg_bytes.ljust(0x98, b'\0'))
        if frame:
            struct.pack_into('<IHH', msg, 0, 6, 0x80, 0x80)
        self.qt.memwrite(MSG_PA, msg)
        self.qt.writel(SBL_A_PA_LO, MSG_PA & 0xffffffff)
        self.qt.writel(SBL_A_PA_HI, MSG_PA >> 32)
        self.qt.writel(SBL_A_CMD, 0x06 << 8)
        return self.qt.readl(SBL_A_CMD)

    def _spawn_service(self, name):
        msg = bytearray(0x40)
        struct.pack_into('<IHH', msg, 0, 5, 0x28, 8)
        struct.pack_into('<Q', msg, 0x10, 1)
        msg[0x30:0x38] = name
        self.qt.memwrite(MSG_PA, msg)
        self.qt.writel(SBL_A_PA_LO, MSG_PA)
        self.qt.writel(SBL_A_PA_HI, 0)
        self.qt.writel(SBL_A_CMD, 5 << 8)
        self.assertEqual(self.qt.readl(SBL_A_CMD) & 3, 1)
        return struct.unpack('<Q', self.qt.memread(MSG_PA + 0x18, 8))[0]
