# SPDX-License-Identifier: MIT
"""qtest checks of the Salina management interfaces without a guest:
serial flash and EMC messages behind 40:00.5, and the network MDIO register.

The register sequences are the ones the model headers record for the 07.00
drivers; message contents are constructed here.
"""
import os
import struct
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from prospero.tests.test_salina_ahci import TestSalinaAhci

FLASH, EMC, SHARED = 0xf2000000, 0xf2400000, 0xf2800000
DOORBELL, STATUS = EMC + 0x108004, EMC + 0x108014
MDIO = 0xf2c00000
RAM = 0x100000
HOLD_MS = 200                      # power button, instead of the default 7 s


def checksum(message):
    return sum(b for i, b in enumerate(message) if i not in (0xa, 0xb)) & 0xffff


def emc_message(service, kind, sequence, payload=b''):
    raw = bytearray(struct.pack('<BBHHHHHH', 0x42, service, kind, 3, sequence, 0x20 + len(payload), 0, 0))
    raw = raw.ljust(0x20, b'\0') + payload
    struct.pack_into('<H', raw, 0xa, checksum(raw))
    return bytes(raw)


@unittest.skipUnless(os.environ.get('PROSPERO_QEMU'), 'PROSPERO_QEMU not set')
class TestSalinaGlue(unittest.TestCase):
    _launch, _stop, _cfgw = TestSalinaAhci._launch, staticmethod(TestSalinaAhci._stop), staticmethod(TestSalinaAhci._cfgw)

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        work = Path(temporary.name)
        self.content = bytes((i * 7 + 1) & 255 for i in range(1 << 16))
        flash = work / 'flash.raw'
        flash.write_bytes(self.content)
        self.guest_log = work / 'guest.log'
        with mock.patch.dict(os.environ, PROSPERO_POWER_HOLD_MS=str(HOLD_MS)):
            self.qt, self.qmp = self._launch(
                work, 'glue', '-d', 'guest_errors', '-D', str(self.guest_log),
                '-drive', f'if=none,id=salina-sflash,format=raw,readonly=on,file={flash}')
        self.pci_setup()

    def pci_setup(self):
        self._cfgw(self.qt, 0, 1, 1, 0x18, 0x00404000)
        self._cfgw(self.qt, 0, 1, 1, 0x20, 0xf2f0f200)
        self._cfgw(self.qt, 0, 1, 1, 0x04, 0x0007)
        for bar, base in ((0x10, FLASH), (0x18, EMC), (0x20, SHARED)):
            self._cfgw(self.qt, 0x40, 0, 5, bar, base)
            self._cfgw(self.qt, 0x40, 0, 5, bar + 4, 0)
        self._cfgw(self.qt, 0x40, 0, 5, 0x04, 0x0007)

    def flash_command(self, opcode, count, address=0):
        self.qt.writel(FLASH + 0x34, opcode)
        self.qt.writel(FLASH + 0x28, address)
        self.qt.writel(FLASH + 0x04, 8 * count + 8)
        self.qt.writel(FLASH, 4)
        self.assertEqual(self.qt.readl(FLASH) & 4, 0)
        self.assertEqual(self.qt.readl(FLASH + 0xa8), 1)
        self.qt.writel(FLASH + 0xa8, 1)
        self.assertEqual(self.qt.readl(FLASH + 0xa8), 0)
        # The last byte received is in the first word.
        return bytes(self.qt.readl(FLASH + 0x38 + 4 * (count - 1 - k)) for k in range(count))

    def test_flash_identity_status_and_read(self):
        self.assertEqual(self.flash_command(0x9f, 3), b'\xef\x40\x20')
        self.assertEqual(self.flash_command(0x05, 1), b'\0')
        self.assertEqual(self.flash_command(0x03, 16, 0x1234), self.content[0x1234:0x1244])

    def test_flash_command_read_failure_is_logged_and_recovers(self):
        for opcode in (0x03, 0x0b):
            with self.subTest(opcode=opcode):
                self.assertEqual(self.flash_command(opcode, 4, len(self.content)), b'\xff' * 4)
                self.assertEqual(self.flash_command(opcode, 4, 0), self.content[:4])
        errors = [line for line in self.guest_log.read_text().splitlines()
                  if 'prospero-sflash: command read failed' in line]
        self.assertEqual(len(errors), 2)
        for opcode, line in zip((0x03, 0x0b), errors):
            self.assertIn(f'op=0x{opcode:02x} flash=0x00010000 bytes=4 err=-', line)

    def flash_dma(self, source, size):
        self.qt.writel(FLASH + 0x81c, source)
        self.qt.writel(FLASH + 0x820, RAM)
        self.qt.writel(FLASH + 0x824, size)
        self.qt.writel(FLASH + 0x808, 1)
        return self.qt.readl(FLASH + 0x800)

    def test_flash_dma_reports_success_only_for_delivered_data(self):
        self.qt.write_mem(RAM, bytes(4096))
        self.assertEqual(self.flash_dma(0x800, 4096), 1)
        self.assertEqual(self.qt.read_mem(RAM, 4096), self.content[0x800:0x1800])
        self.qt.write_mem(RAM, b'\x5a' * 4096)
        for source, size in ((len(self.content), 4096), (0, 0), (0, 0x2000000)):
            with self.subTest(source=source, size=size):
                self.assertEqual(self.flash_dma(source, size), 0)
                self.assertEqual(self.qt.read_mem(RAM, 4096), b'\x5a' * 4096)

    def emc_send(self, message):
        self.qt.write_mem(SHARED, message)
        self.qt.writel(SHARED + 0x7f4, 0)
        self.qt.writel(SHARED + 0x7f0, 1)
        self.qt.writel(DOORBELL, 1)

    def test_emc_reply_header_checksum_and_acknowledge(self):
        self.assertEqual(self.qt.readl(SHARED + 0x7f4), 1)       # ready after reset
        self.emc_send(emc_message(2, 9, 0x1234, bytes(8)))
        self.assertEqual(self.qt.readl(STATUS), 3)
        self.assertEqual(self.qt.readl(SHARED + 0x7f0), 0)
        self.assertEqual(self.qt.readl(SHARED + 0x7f4), 1)
        reply = self.qt.read_mem(SHARED + 0x800, 0x28)
        self.assertEqual(struct.unpack_from('<BBHHHH', reply), (0x42, 2, 0x4009, 3, 0x1234, 0x28))
        self.assertEqual(struct.unpack_from('<H', reply, 0xa)[0], checksum(reply))
        self.assertEqual(struct.unpack_from('<I', reply, 0xe)[0], 0x20000000)
        self.qt.writel(STATUS, 1)
        self.assertEqual(self.qt.readl(STATUS), 2)
        self.qt.writel(STATUS, 2)
        self.assertEqual(self.qt.readl(STATUS), 0)

    def test_emc_malformed_message_gets_no_reply_and_reset_recovers(self):
        bad = bytearray(emc_message(2, 9, 1))
        struct.pack_into('<H', bad, 8, 0x7f1)                    # longer than the window
        self.emc_send(bytes(bad))
        self.assertEqual(self.qt.readl(STATUS), 2)               # consumed, not answered
        self.assertEqual(self.qt.readl(SHARED + 0xff0), 0)
        self.qmp.cmd('system_reset')
        self.pci_setup()
        self.assertEqual(self.qt.readl(STATUS), 0)
        self.assertEqual(self.qt.readl(SHARED + 0x7f4), 1)

    def emc_take(self):
        """Take the EMC's message the way the kernel's interrupt handler does."""
        self.assertEqual(self.qt.readl(STATUS) & 1, 1)
        self.qt.writel(STATUS, self.qt.readl(STATUS))
        self.assertEqual(self.qt.readl(SHARED + 0xff0), 1)
        message = self.qt.read_mem(SHARED + 0x800, 0x20)
        self.assertEqual(struct.unpack_from('<H', message, 0xa)[0], checksum(message))
        self.qt.writel(SHARED + 0xff0, 0)
        self.qt.writel(SHARED + 0xff4, 1)
        self.qt.writel(DOORBELL, 2)
        return message

    def enable_power_button(self, on):
        message = bytearray(emc_message(8, 1, 7))
        message[0xc:0xe] = bytes((0, on))
        struct.pack_into('<H', message, 0xa, checksum(message))
        self.emc_send(bytes(message))
        self.assertEqual(self.emc_take()[1:4], b'\x08\x01\x40')

    def test_power_button_is_silent_until_enabled(self):
        self.qmp.cmd('system_powerdown')
        self.assertEqual(self.qt.readl(STATUS), 0)
        self.enable_power_button(1)
        self.enable_power_button(0)
        self.qmp.cmd('system_powerdown')
        self.assertEqual(self.qt.readl(STATUS), 0)

    def test_power_button_reports_press_and_held_time(self):
        self.enable_power_button(1)
        self.qmp.cmd('system_powerdown')
        press = self.emc_take()
        self.assertEqual(struct.unpack_from('<BBH', press), (0x42, 8, 0x8011))
        self.assertEqual(struct.unpack_from('<H', press, 0xc)[0], 0)
        self.assertEqual(self.qt.readl(STATUS), 0)
        self.qmp.cmd('system_powerdown')                         # still held: nothing new
        self.assertEqual(self.qt.readl(STATUS), 0)
        self.qmp.cmd('cont')                                     # guest time runs only here
        time.sleep(1)
        self.qmp.cmd('stop')
        self.pci_setup()
        release = self.emc_take()
        self.assertEqual(struct.unpack_from('<BBH', release), (0x42, 8, 0x8010))
        self.assertEqual(struct.unpack_from('<H', release, 0xc)[0], HOLD_MS // 100)

    def test_query_that_crosses_a_notification_is_answered_after_it(self):
        self.enable_power_button(1)
        self.qmp.cmd('system_powerdown')
        self.emc_send(emc_message(2, 9, 0x55))
        self.assertEqual(self.emc_take()[1:4], b'\x08\x11\x80')
        reply = self.emc_take()
        self.assertEqual(struct.unpack_from('<BBHHH', reply), (0x42, 2, 0x4009, 3, 0x55))
        self.assertEqual(self.qt.readl(SHARED + 0x7f0), 0)
        self.assertEqual(self.qt.readl(SHARED + 0x7f4), 1)

    def test_network_management_register_completes_without_a_link(self):
        self._cfgw(self.qt, 0x40, 0, 2, 0x10, MDIO)              # Ethernet, BAR0
        self._cfgw(self.qt, 0x40, 0, 2, 0x04, 0x0007)
        for command in (0x00a21e20, 0x00001ee0):                 # register 1e.a2
            self.qt.writel(MDIO, 0x8000)
            self.qt.writel(MDIO, command)
            self.assertTrue(self.qt.readl(MDIO) & 0x8000)        # done
        self.assertEqual(self.qt.readl(MDIO) >> 16, 0)           # no cable
        self.assertEqual(self.qt.readl(MDIO + 4) & 1, 0)         # no link


if __name__ == '__main__':
    unittest.main()
