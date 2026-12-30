# SPDX-License-Identifier: MIT
"""Salina gigabit Ethernet (40:00.2): PHY, rings, offloads, filters, interrupts.

Frames travel over QEMU's dgram backend to a UDP socket of the test. The clock
moves only when a test steps it.
"""

import os
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from prospero.run import Qmp
from prospero.tests.test_titania_nvme import _QTest, _free_port

GBE = 0xf2000000
GLUE4 = 0xf2800000
TXRING, RXRING, MSI = 0x100000, 0x101000, 0x102000
TXBUF, RXBUF = 0x110000, 0x140000
MAC = bytes.fromhex('525400123456')
PEER = bytes.fromhex('020000000001')
CPU, EOR, FS, LS = 1 << 31, 1 << 30, 1 << 29, 1 << 28
LINK, RXFULL, RX, TX, TIMER = 0x4, 0x20, 0x40, 0x80, 0x40000
MASKED = 0x1418                     # the 13.20 driver's normal interrupt mask


def ones(data):
    data += b'\0' * (len(data) & 1)
    total = sum(struct.unpack('>%dH' % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return total


def ip4(proto, l4, ident=7):
    return struct.pack('>BBHHHBBH4s4s', 0x45, 0, 20 + len(l4), ident, 0x4000, 64,
                       proto, 0xdead, b'\x0a\0\x4d\x0f', b'\x0a\0\x4d\x01') + l4


def tcp(payload, flags=0x18, seq=0xfffffff0):
    return struct.pack('>HHIIBBHHH', 1000, 80, seq, 5, 0x50, flags, 512, 0xbeef, 0) + payload


@unittest.skipUnless(os.environ.get('PROSPERO_QEMU'), 'PROSPERO_QEMU not set')
class TestSalinaGbe(unittest.TestCase):
    def launch(self, *options, net=True):
        qemu = Path(os.environ['PROSPERO_QEMU']).resolve()
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        qtest_port, qmp_port, port = _free_port(), _free_port(), _free_port()
        wire = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(wire.close)
        wire.bind(('127.0.0.1', 0))
        wire.settimeout(5)
        args = [str(qemu), '-L', str(qemu.parent / 'pc-bios'), '-machine', 'prospero',
                '-accel', 'qtest', '-cpu', 'EPYC,x-ps5lab-strict-msr=off,'
                'x-ps5lab-tsc-msr=off,x-ps5lab-amd-lbr=off,'
                'x-ps5lab-sony-msr-experiment=off',
                '-m', '256M', '-nodefaults', '-display', 'none',
                '-qtest', f'tcp:127.0.0.1:{qtest_port},server=on', '-qtest-log', 'none',
                '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off', *options]
        if net:
            args += ['-netdev', 'dgram,id=lan,local.type=inet,local.host=127.0.0.1,'
                     f'local.port={port},remote.type=inet,remote.host=127.0.0.1,'
                     f'remote.port={wire.getsockname()[1]}',
                     '-net', f'nic,model=prospero-gbe,netdev=lan,macaddr={MAC.hex(":")}']
        with (Path(temporary.name) / 'stderr').open('wb') as stderr:
            proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=stderr)
        self.addCleanup(self.stop, proc)
        qt = _QTest(qtest_port)
        self.addCleanup(qt.close)
        qmp = Qmp(qmp_port)
        self.addCleanup(qmp.sock.close)
        return qt, qmp, wire, ('127.0.0.1', port)

    @staticmethod
    def stop(proc):
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)

    def pci(self, qt):
        def w(bus, slot, fn, off, val):
            qt.outl(0xcf8, 0x80000000 | bus << 16 | slot << 11 | fn << 8 | off)
            qt.outl(0xcfc, val)

        def r(bus, slot, fn, off):
            qt.outl(0xcf8, 0x80000000 | bus << 16 | slot << 11 | fn << 8 | off)
            return qt.inl(0xcfc)
        w(0, 1, 1, 0x18, 0x00404000)
        w(0, 1, 1, 0x20, 0xf2f0f200)
        w(0, 1, 1, 0x04, 7)
        self.assertEqual(r(0x40, 0, 2, 0), 0x9104104d)
        w(0x40, 0, 2, 0x10, GBE)
        w(0x40, 0, 5, 0x20, GLUE4)
        for off, val in ((0x54, MSI), (0x58, 0), (0x5c, 0x4321)):   # MSI goes to RAM
            w(0x40, 0, 2, off, val)
        w(0x40, 0, 2, 0x50, r(0x40, 0, 2, 0x50) | 1 << 16)
        w(0x40, 0, 2, 0x04, 7)
        w(0x40, 0, 5, 0x04, 7)

    def start(self, rx=4, **kw):
        """Bring the controller up the way the driver does."""
        self.qt, self.qmp, self.wire, self.port = self.launch(**kw)
        qt = self.qt
        self.pci(qt)
        qt.write_mem(TXRING, struct.pack('<4I', CPU, 0, 0xffff0000, 0) * 256)
        self.rxn, self.txn = rx, 0
        for i in range(rx):
            self.arm(i)
        for reg, val in ((0x14, 0x5254), (0x18, 0x00123456), (0x1c, 1 << 31),
                         (0x44, TXRING), (0x3c, TXRING), (0x48, RXRING), (0x40, RXRING),
                         (0x34, 1), (0x38, 1)):
            qt.writel(GBE + reg, val)
        qt.clock_step(150_000_000)
        qt.writel(GBE + 0x50, 0xffffffff)
        qt.writel(GBE + 0x54, MASKED)
        self.assertFalse(self.msi())

    def arm(self, i):
        self.qt.write_mem(RXRING + 16 * i, struct.pack(
            '<4I', 0x600 | (EOR if i == self.rxn - 1 else 0), RXBUF + 0x600 * i, 0, 0))

    def msi(self):
        hit = self.qt.readl(MSI) == 0x4321
        self.qt.writel(MSI, 0)
        return hit

    def reg(self, off):
        return self.qt.readl(GBE + off)

    def phy(self, r):
        self.qt.writel(GBE, 0x8000)
        self.qt.writel(GBE, 0x4000 | r << 8)
        v = self.reg(0)
        self.assertTrue(v & 0x8000)
        return v >> 16

    def phy_write(self, r, v):
        self.qt.writel(GBE, 0x8000)
        self.qt.writel(GBE, 0x2000 | r << 8 | v << 16)

    def c45(self, dev, addr, data=None):
        self.qt.writel(GBE, 0x8000)
        self.qt.writel(GBE, addr << 16 | dev << 8 | 0x20)
        self.assertTrue(self.reg(0) & 0x8000)
        self.qt.writel(GBE, 0x8000)
        self.qt.writel(GBE, dev << 8 | 0xe0 if data is None else data << 16 | dev << 8 | 0x60)
        return self.reg(0) >> 16

    def send(self, frame, ctl=0, w2=0, w3=0, cuts=(), kick=4):
        """Queue one frame, cut into several descriptors; the first goes last."""
        parts = [frame[a:b] for a, b in zip((0, *cuts), (*cuts, len(frame)))]
        at, descs = TXBUF, []
        for i, part in enumerate(parts):
            self.qt.write_mem(at, part)
            word = ctl | len(part) | (0 if i else FS) | (LS if i == len(parts) - 1 else 0)
            slot = (self.txn + i) % 256
            descs.append((TXRING + 16 * slot, struct.pack(
                '<4I', word | (EOR if slot == 255 else 0), at, w2 if not i else 0, w3)))
            at += len(part)
        self.txn = (self.txn + len(parts)) % 256
        for pa, desc in reversed(descs):
            self.qt.write_mem(pa, desc)
        self.qt.writel(GBE + 0x34, self.reg(0x34) | kick)
        for pa, _ in descs:
            self.assertTrue(self.qt.readl(pa) & CPU, 'descriptor not returned')
        return descs

    def rx(self, i, wait=True):
        deadline = time.monotonic() + 5
        while True:
            ctl = self.qt.readl(RXRING + 16 * i)
            if ctl & CPU:
                return ctl, self.qt.read_mem(RXBUF + 0x600 * i, ctl & 0x7ff)
            if not wait or time.monotonic() > deadline:
                self.assertFalse(wait, 'no frame received')
                return None
            time.sleep(0.005)

    def test_no_backend_means_no_cable(self):
        self.qt, self.qmp, self.wire, self.port = self.launch(net=False)
        self.pci(self.qt)
        self.qt.clock_step(1_000_000_000)
        self.assertEqual(self.reg(4) & 1, 0)
        self.assertEqual(self.phy(1) & 0x24, 0)
        self.assertEqual(self.c45(0x1e, 0xa2), 0)
        self.assertEqual(self.qt.read_mem(GLUE4 + 0x3000, 6), bytes(6))

    def test_link_phy_and_mac_address(self):
        self.start()
        self.assertEqual(self.qt.read_mem(GLUE4 + 0x3000, 6), MAC)
        self.assertEqual(self.reg(4), 0x119)            # up, 1000, full, autoneg
        self.assertEqual(self.phy(1) & 0x24, 0x24)
        self.assertEqual(self.c45(0x1e, 0xa2), 0x8000)
        self.c45(0x1e, 0x174, 0x1234)
        self.c45(0x1f, 0x174, 0x5678)
        self.assertEqual((self.c45(0x1e, 0x174), self.c45(0x1f, 0x174)), (0x1234, 0x5678))
        # A vendor page hides the standard registers.
        self.phy_write(31, 0x52b5)
        self.phy_write(0, 0xffff)
        self.phy_write(31, 0)
        self.assertEqual(self.phy(0), 0x1140)
        self.qt.writel(GBE + 4, 0)                      # status bits are read only
        self.assertEqual(self.reg(4), 0x19)
        # Restarting autonegotiation drops the link and brings it back.
        self.phy_write(0, 0x1340)
        self.assertEqual((self.reg(4) & 1, self.reg(0x50)), (0, LINK))
        self.assertTrue(self.msi())
        self.qt.writel(GBE + 0x50, LINK)
        self.qt.clock_step(100_000_000)
        self.assertEqual((self.reg(4) & 1, self.reg(0x50)), (1, LINK))
        self.assertTrue(self.msi())
        self.qt.writel(GBE + 0x50, LINK)
        self.qmp.cmd('human-monitor-command', **{'command-line': 'set_link gbe off'})
        self.assertEqual((self.reg(4) & 1, self.reg(0x50)), (0, LINK))

    def test_transmit_chain_wraps_and_interrupts(self):
        self.start()
        self.txn = 254
        self.qt.writel(GBE + 0x3c, TXRING + 16 * 254)
        frame = PEER + MAC + b'\x88\xb5' + bytes(range(256)) * 4
        descs = self.send(frame, cuts=(100, 101, 700))
        self.assertEqual([pa for pa, _ in descs],
                         [TXRING + 16 * i for i in (254, 255, 0, 1)])
        self.assertEqual(self.wire.recv(65535), frame)
        self.assertEqual(self.reg(0x3c), TXRING + 32)
        self.assertEqual(self.reg(0x34), 1)             # RESUME clears itself
        self.assertEqual(self.reg(0x50), TX)
        self.assertTrue(self.msi())
        self.qt.writel(GBE + 0x34, 2)                   # STOP
        self.assertEqual(self.reg(0x34), 0)

    def test_vlan_and_checksums(self):
        self.start()
        head = PEER + MAC + b'\x08\0'
        udp = struct.pack('>HHHH', 68, 67, 13, 0xffff) + b'hello'
        for proto, l4, bit in ((17, udp, 1 << 24), (6, tcp(b'odd'), 1 << 23)):
            self.send(head + ip4(proto, l4), ctl=1 << 25 | bit)
            ip = self.wire.recv(65535)[14:]
            self.assertEqual(ones(ip[:20]), 0xffff)
            self.assertEqual(ones(ip[12:20] + struct.pack('>HH', proto, len(l4)) + ip[20:]),
                             0xffff)
        # Without the control bits the frame is sent as it is.
        self.send(head + ip4(17, udp))
        self.assertEqual(self.wire.recv(65535), head + ip4(17, udp))
        v6 = struct.pack('>IHBB', 6 << 28, len(udp), 17, 64) + bytes(15) + b'\1' + bytes(15) + b'\2'
        self.send(PEER + MAC + b'\x86\xdd' + v6 + udp, ctl=1 << 24)
        got = self.wire.recv(65535)[14:]
        self.assertEqual(ones(got[8:40] + struct.pack('>II', len(udp), 17) + got[40:]), 0xffff)
        self.send(PEER + MAC + b'\x88\xb5' + b'x' * 60, ctl=1 << 26, w2=0x81000123)
        self.assertEqual(self.wire.recv(65535),
                         PEER + MAC + b'\x81\0\x01\x23\x88\xb5' + b'x' * 60)

    def test_tcp_segmentation(self):
        self.start()
        payload = bytes(i * 7 & 0xff for i in range(5000))
        l4 = tcp(payload, flags=0x19)
        frame = PEER + MAC + b'\x08\0' + ip4(6, l4)
        self.send(frame, ctl=1 << 25 | 1 << 23 | 1 << 18, w3=1460 << 21 | len(frame),
                  cuts=(66, 3000))
        out, seq = b'', 0xfffffff0
        for i in range(4):
            ip = self.wire.recv(65535)[14:]
            seg = ip[20:]
            self.assertEqual(struct.unpack_from('>HH', ip, 2), (len(ip), 7 + i))
            self.assertEqual(ones(ip[:20]), 0xffff)
            self.assertEqual(ones(ip[12:20] + struct.pack('>HH', 6, len(seg)) + seg), 0xffff)
            self.assertEqual(struct.unpack_from('>I', seg, 4)[0], (seq + len(out)) % 2**32)
            self.assertEqual(seg[13], 0x19 if i == 3 else 0x10)
            out += seg[20:]
        self.assertEqual(out, payload)

    def test_receive_filter_and_padding(self):
        self.start(rx=8)
        put = lambda dst, body: self.wire.sendto(dst + PEER + b'\x88\xb5' + body, self.port)
        group = bytes.fromhex('01005e0000fb')
        put(bytes.fromhex('525400123457'), b'other host')
        put(group, b'not joined')
        put(MAC, b'mine')
        ctl, data = self.rx(0)
        self.assertEqual(ctl, CPU | FS | LS | 3 << 18 | 60)
        self.assertEqual(data, (MAC + PEER + b'\x88\xb5mine').ljust(60, b'\0'))
        self.assertEqual(self.reg(0x50), RX)
        self.assertTrue(self.msi())
        put(b'\xff' * 6, b'all' * 400)
        self.assertEqual(self.rx(1)[1][14:], b'all' * 400)
        # The driver's hash: CRC-32 of the bit-reversed bytes, top 5 and low 3 bits.
        crc = 0xffffffff
        for byte in group:
            for bit in range(8):
                top = crc >> 31 ^ byte >> bit & 1
                crc = (crc << 1 ^ (0x04c11db7 if top else 0)) & 0xffffffff
        self.qt.writel(GBE + 0x1c, 0x7000 | crc >> 27 << 3 | crc & 7)
        self.assertEqual(self.reg(0x1c) & 0x24000, 0x20000)
        put(group, b'joined')
        self.assertIn(b'joined', self.rx(2)[1])
        self.qt.writel(GBE + 0x10, 0x10)                # promiscuous
        put(bytes.fromhex('525400123457'), b'other host')
        self.assertIn(b'other host', self.rx(3)[1])
        self.assertIsNone(self.rx(4, wait=False))

    def test_full_receive_ring_keeps_the_frame(self):
        self.start(rx=2)
        for i in range(3):
            self.wire.sendto(MAC + PEER + b'\x88\xb5' + bytes([i]) * 50, self.port)
        self.rx(0)
        self.rx(1)
        deadline = time.monotonic() + 5
        while not self.reg(0x50) & RXFULL:
            self.assertLess(time.monotonic(), deadline)
        self.arm(0)
        self.assertIsNone(self.rx(0, wait=False))
        self.qt.writel(GBE + 0x38, self.reg(0x38) | 4)
        self.assertEqual(self.rx(0)[1][14:], bytes([2]) * 50)
        self.assertEqual(self.reg(0x40), RXRING + 16)

    def test_moderation_timer(self):
        self.start()
        self.qt.writel(GBE + 0x54, 0x7bfffe)            # as in the interrupt handler
        self.qt.writel(GBE + 0x204, 0x10001388)
        self.send(PEER + MAC + b'\x88\xb5' + b'x' * 60)
        self.assertEqual((self.reg(0x50), self.msi()), (TX, False))
        self.qt.clock_step(200_000)
        self.assertEqual((self.reg(0x50), self.msi()), (TX | TIMER, True))
        self.qt.writel(GBE + 0x50, TX | TIMER)
        self.qt.clock_step(200_000)                     # it repeats
        self.assertEqual((self.reg(0x50), self.msi()), (TIMER, True))
        self.qt.writel(GBE + 0x50, TIMER)
        self.qt.writel(GBE + 0x204, 0)
        self.qt.clock_step(1_000_000)
        self.assertEqual(self.reg(0x50), 0)

    def test_state_survives_migration(self):
        self.start()
        self.phy_write(4, 0x5e1)
        self.c45(0x1e, 0x12, 0x4242)
        self.qt.writel(GBE + 0x1c, 0x7025)
        regs = (0x04, 0x14, 0x18, 0x34, 0x38, 0x3c, 0x40, 0x54)
        expected = [self.reg(r) for r in regs]
        dest = self.launch('-incoming', 'defer')
        uri = f'tcp:127.0.0.1:{_free_port()}'
        dest[1].cmd('migrate-incoming', uri=uri)
        self.qmp.cmd('migrate', uri=uri)
        for qmp in (self.qmp, dest[1]):
            deadline = time.monotonic() + 20
            while qmp.cmd('query-migrate').get('status') != 'completed':
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.02)
        self.qt, self.qmp, self.wire, self.port = dest
        self.assertEqual([self.reg(r) for r in regs], expected)
        self.assertEqual((self.phy(4), self.c45(0x1e, 0x12)), (0x5e1, 0x4242))
        self.qt.writel(GBE + 0x1c, 0x4025)              # read hash bit 0x25
        self.assertTrue(self.reg(0x1c) & 0x1000)


if __name__ == '__main__':
    unittest.main()
