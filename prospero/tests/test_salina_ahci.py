# SPDX-License-Identifier: MIT
"""Fresh-process migration test for the Salina SATA AHCI engines."""

import os
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from prospero.run import Qmp
from prospero.tests import remove_tempdir
from prospero.tests.test_titania_nvme import _QTest, _free_port


SATA0_BAR = 0xf2000000
SATA1_BAR = 0xf2400000
AHCI_OFFSET = 0x2000
CLB, FB, CTBA, DATA = 0x100000, 0x101000, 0x102000, 0x103000


@unittest.skipUnless(os.environ.get('PROSPERO_QEMU'), 'PROSPERO_QEMU not set')
class TestSalinaAhci(unittest.TestCase):
    def _launch(self, temporary, name, *options):
        qemu = Path(os.environ['PROSPERO_QEMU']).resolve()
        image = temporary / (name + '.raw')
        image.write_bytes(bytes(1 << 20))
        qtest_port, qmp_port = _free_port(), _free_port()
        args = [str(qemu), '-L', str(qemu.parent / 'pc-bios'),
                '-machine', 'prospero', '-accel', 'tcg', '-m', '256M',
                '-nodefaults', '-display', 'none', '-S',
                '-drive', f'if=none,id=salina-sata0,format=raw,file={image}',
                '-qtest', f'tcp:127.0.0.1:{qtest_port},server=on',
                '-qtest-log', 'none',
                '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off', *options]
        with (temporary / (name + '.stderr')).open('wb') as stderr:
            proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=stderr)
        self.addCleanup(self._stop, proc)
        qt = _QTest(qtest_port)
        self.addCleanup(qt.close)
        qmp = Qmp(qmp_port)
        self.addCleanup(qmp.sock.close)
        return qt, qmp

    @staticmethod
    def _stop(proc):
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=10)

    @staticmethod
    def _cfgw(qt, bus, slot, function, offset, value):
        qt.outl(0xcf8, 0x80000000 | bus << 16 | slot << 11 | function << 8 | offset)
        qt.outl(0xcfc, value)

    def _identify(self, qt):
        ahci = SATA0_BAR + AHCI_OFFSET
        qt.write_mem(DATA, bytes(512))
        qt.writel(ahci + 0x138, 1)  # PxCI
        deadline = time.monotonic() + 5
        while qt.readl(ahci + 0x138) & 1:
            self.assertLess(time.monotonic(), deadline, 'IDENTIFY did not complete')
            time.sleep(0.01)
        data = qt.read_mem(DATA, 512)
        model = b''.join(data[i:i + 2][::-1] for i in range(54, 94, 2))
        self.assertIn(b'QEMU', model)
        return data

    def test_running_engines_and_identify_survive_migration(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(remove_tempdir, temporary)
        work = Path(temporary.name)
        src, outgoing = self._launch(work, 'source')
        self._cfgw(src, 0, 1, 1, 0x18, 0x00404000)
        self._cfgw(src, 0, 1, 1, 0x20, 0xf270f200)
        self._cfgw(src, 0, 1, 1, 0x04, 0x0007)
        for fn, base in ((3, SATA0_BAR), (4, SATA1_BAR)):
            self._cfgw(src, 0x40, 0, fn, 0x10, base)
            self._cfgw(src, 0x40, 0, fn, 0x14, 0)
            self._cfgw(src, 0x40, 0, fn, 0x04, 0x0007)

        ahci = SATA0_BAR + AHCI_OFFSET
        empty_ahci = SATA1_BAR + AHCI_OFFSET
        src.writel(ahci + 0x100, CLB)
        src.writel(ahci + 0x108, FB)
        src.writel(ahci + 0x114, 1)
        src.writel(empty_ahci + 0x114, 4)
        src.writel(ahci + 0x118, 0x11)  # ST | FRE
        cmd = bytearray(0x90)
        cmd[:4] = b'\x27\x80\xec\x00'  # Register H2D, IDENTIFY DEVICE
        struct.pack_into('<QII', cmd, 0x80, DATA, 0, 511)
        src.write_mem(CTBA, cmd)
        src.write_mem(CLB, struct.pack('<IIQ16x', (1 << 16) | 5, 0, CTBA))
        reference = self._identify(src)
        regs = (0x100, 0x108, 0x110, 0x114, 0x118, 0x124, 0x128)
        expected = [src.readl(ahci + reg) for reg in regs]
        self.assertEqual(expected[4] & 0xc011, 0xc011)

        dest, incoming = self._launch(work, 'destination', '-incoming', 'defer')
        uri = f'tcp:127.0.0.1:{_free_port()}'
        incoming.cmd('migrate-incoming', uri=uri)
        outgoing.cmd('migrate', uri=uri)
        for qmp in (outgoing, incoming):
            deadline = time.monotonic() + 20
            while True:
                result = qmp.cmd('query-migrate')
                if result.get('status') in ('completed', 'failed', 'cancelled'):
                    break
                self.assertLess(time.monotonic(), deadline, result)
                time.sleep(0.02)
            self.assertEqual(result.get('status'), 'completed', result)
        self.assertEqual([dest.readl(ahci + reg) for reg in regs], expected)
        self.assertEqual(dest.readl(empty_ahci + 0x114), 4)
        incoming.cmd('blockdev-set-active', active=True)
        self.assertEqual(self._identify(dest), reference)
