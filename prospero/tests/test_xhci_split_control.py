# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for split xHCI control-stage TDs.

Exercises QEMU's hcd-xhci (with 0016-xhci-split-control-td.patch) directly via
the qtest protocol against a live qemu-xhci + usb-storage device:
  1. Ordinary 3-stage bundled control transfer (Setup + Data + Status, all C=1)
  2. Split 3-stage control transfer with delayed Status stage (Setup + Data C=1,
     Status C=0, then Status activated C=1)
  3. Delayed Data stage (Setup wLength>0 C=1 with Data C=0 must NOT execute
     until Data C=1 is written)
  4. Zero-length 2-stage split control transfer (Setup wLength=0 C=1 with
     Status C=0, then Status activated C=1)
  5. Error completion (unsupported GET_DESCRIPTOR -> CC_STALL_ERROR)

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_xhci_split_control -v
"""
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QEMU = os.environ.get('PROSPERO_QEMU')

# xHCI TRB types & flags
TR_SETUP = 2
TR_DATA = 3
TR_STATUS = 4
TR_LINK = 6
CR_ENABLE_SLOT = 9
CR_ADDRESS_DEVICE = 11
ER_TRANSFER = 32
ER_COMMAND_COMPLETE = 33

TRB_C = 1 << 0
TRB_TR_IOC = 1 << 5
TRB_TR_IDT = 1 << 6
TRB_TR_DIR = 1 << 16
TRB_TR_TRT_IN = 3 << 16
TRB_TYPE_SHIFT = 10

CC_SUCCESS = 1
CC_STALL_ERROR = 6

# Fixed guest physical addresses (well within 64 MiB RAM)
XHCI_BAR = 0xfe000000
DCBAA_PA = 0x01000000
CMDRING_PA = 0x01001000
EVRING_PA = 0x01002000
ERST_PA = 0x01003000
DEVCTX_PA = 0x01004000
INPCTX_PA = 0x01005000
EP0RING_PA = 0x01006000
DATABUF_PA = 0x01008000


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
        self.buf = b''

    def cmd(self, line):
        self.sock.sendall((line + '\n').encode('ascii'))
        while b'\n' not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError('qtest closed')
            self.buf += chunk
        resp, self.buf = self.buf.split(b'\n', 1)
        text = resp.decode('ascii').strip()
        if not text.startswith('OK'):
            raise RuntimeError(f'qtest error for {line!r}: {text!r}')
        return text

    def readl(self, addr):
        return int(self.cmd(f'readl {addr:#x}').split()[1], 16)

    def writel(self, addr, val):
        self.cmd(f'writel {addr:#x} {val:#x}')

    def outl(self, port, val):
        self.cmd(f'outl {port:#x} {val:#x}')

    def inl(self, port):
        return int(self.cmd(f'inl {port:#x}').split()[1], 16)

    def write_mem(self, addr, data: bytes):
        self.cmd(f'write {addr:#x} {len(data):#x} 0x{data.hex()}')

    def read_mem(self, addr, length: int) -> bytes:
        hx = self.cmd(f'read {addr:#x} {length:#x}').split()[1]
        if hx.startswith('0x'):
            hx = hx[2:]
        return bytes.fromhex(hx)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class XhciHarness:
    def __init__(self, tmp: Path):
        self.tmp = tmp
        self.img = tmp / 'disk.img'
        self.img.write_bytes(b'\x00' * (1 << 20))
        port = free_port()
        self.proc = subprocess.Popen(
            [
                QEMU, '-M', 'pc', '-m', '64M', '-accel', 'qtest',
                '-display', 'none', '-nodefaults', '-no-user-config',
                '-qtest', f'tcp:127.0.0.1:{port},server=on,wait=on',
                '-device', 'qemu-xhci,id=xhci,addr=04.0',
                '-drive', f'if=none,id=d0,format=raw,file={self.img}',
                '-device', 'usb-storage,bus=xhci.0,drive=d0',
            ],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.qt = QTest(port)
        self.cmd_idx = 0
        self.ev_idx = 0
        self.ep0_idx = 0
        self._init_controller()

    def close(self):
        self.qt.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()

    def _pci_cfg_w32(self, bus, dev, fn, off, val):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        self.qt.outl(0xcfc, val)

    def _pci_cfg_r32(self, bus, dev, fn, off):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        return self.qt.inl(0xcfc)

    def _init_controller(self):
        # Program PCI BAR0 and enable Memory Space + Bus Master on 00:04.0
        self._pci_cfg_w32(0, 4, 0, 0x10, XHCI_BAR)
        self._pci_cfg_w32(0, 4, 0, 0x14, 0)
        self._pci_cfg_w32(0, 4, 0, 0x04, 0x0006)

        caplen = self.qt.readl(XHCI_BAR + 0x00) & 0xff
        self.op = XHCI_BAR + caplen
        self.db = XHCI_BAR + (self.qt.readl(XHCI_BAR + 0x14) & ~0x3)
        self.rt = XHCI_BAR + (self.qt.readl(XHCI_BAR + 0x18) & ~0x1f)

        # Reset controller
        self.qt.writel(self.op + 0x00, 0x2)
        for _ in range(50):
            if (self.qt.readl(self.op + 0x00) & 0x2) == 0:
                break
        # MaxSlotsEn = 16
        self.qt.writel(self.op + 0x38, 16)
        # Zero rings & contexts
        for pa in (DCBAA_PA, CMDRING_PA, EVRING_PA, ERST_PA, DEVCTX_PA, INPCTX_PA, EP0RING_PA, DATABUF_PA):
            self.qt.write_mem(pa, b'\x00' * 4096)

        # DCBAA & Command Ring
        self.qt.writel(self.op + 0x30, DCBAA_PA)
        self.qt.writel(self.op + 0x34, 0)
        self.qt.writel(self.op + 0x18, CMDRING_PA | 1)
        self.qt.writel(self.op + 0x1c, 0)

        # Event Ring Segment Table (1 segment, 64 TRBs)
        self.qt.write_mem(ERST_PA, struct.pack('<QII', EVRING_PA, 64, 0))
        self.qt.writel(self.rt + 0x28, 1)           # ERSTSZ
        self.qt.writel(self.rt + 0x38, EVRING_PA)   # ERDP lo
        self.qt.writel(self.rt + 0x3c, 0)
        self.qt.writel(self.rt + 0x30, ERST_PA)     # ERSTBA lo
        self.qt.writel(self.rt + 0x34, 0)
        self.qt.writel(self.rt + 0x20, 0x2)         # IMAN IE

        # Run controller (USBCMD.RS | INTE)
        self.qt.writel(self.op + 0x00, 0x5)

        # Find connected root port
        self.port_id = None
        for p in range(1, 9):
            sc = self.qt.readl(self.op + 0x400 + (p - 1) * 0x10)
            if sc & 1:
                self.port_id = p
                self.speed = (sc >> 10) & 0xf
                break
        assert self.port_id is not None, 'no usb-storage device attached to xHCI root port'

        # Reset port if not enabled (USB2 ports need PR=1; USB3 ports are already enabled)
        sc = self.qt.readl(self.op + 0x400 + (self.port_id - 1) * 0x10)
        if not (sc & 2):
            self.qt.writel(self.op + 0x400 + (self.port_id - 1) * 0x10, (sc & 0x0e00c3e0) | (1 << 4))

        # Drain any port-status-change events
        self.drain_events()

        # Enable Slot
        ev = self.send_cmd(0, 0, (CR_ENABLE_SLOT << TRB_TYPE_SHIFT) | TRB_C)
        assert ev['cc'] == CC_SUCCESS, ev
        self.slot_id = ev['slot']

        # Point DCBAA[slot_id] to DEVCTX_PA
        self.qt.write_mem(DCBAA_PA + self.slot_id * 8, struct.pack('<Q', DEVCTX_PA))

        # Build Input Context (32-byte contexts): ICC + SlotCtx + EP0Ctx
        max_pkt = 512 if self.speed >= 4 else 64
        icc = struct.pack('<II', 0, 0x3) + b'\x00' * 24
        slot_ctx = struct.pack('<IIII', (1 << 27) | (self.speed << 20), (self.port_id << 16), 0, 0) + b'\x00' * 16
        ep0_ctx = struct.pack('<IIQII', 0, (3 << 1) | (4 << 3) | (max_pkt << 16), EP0RING_PA | 1, 8, 0) + b'\x00' * 12
        self.qt.write_mem(INPCTX_PA, icc + slot_ctx + ep0_ctx)

        # Address Device (BSR=0)
        ev = self.send_cmd(INPCTX_PA, 0, (self.slot_id << 24) | (CR_ADDRESS_DEVICE << TRB_TYPE_SHIFT) | TRB_C)
        assert ev['cc'] == CC_SUCCESS, ev

    def write_trb(self, pa, param, status, ctrl):
        self.qt.write_mem(pa, struct.pack('<QII', param, status, ctrl))

    def read_next_event(self):
        pa = EVRING_PA + self.ev_idx * 16
        param, status, ctrl = struct.unpack('<QII', self.qt.read_mem(pa, 16))
        if (ctrl & TRB_C) == 0:
            return None
        self.ev_idx += 1
        self.qt.writel(self.rt + 0x38, (EVRING_PA + self.ev_idx * 16) | (1 << 3))
        return {
            'param': param,
            'resid': status & 0xffffff,
            'cc': (status >> 24) & 0xff,
            'type': (ctrl >> 10) & 0x3f,
            'slot': (ctrl >> 24) & 0xff,
            'ctrl': ctrl,
        }

    def drain_events(self):
        evs = []
        while True:
            ev = self.read_next_event()
            if ev is None:
                return evs
            evs.append(ev)

    def send_cmd(self, param, status, ctrl):
        pa = CMDRING_PA + self.cmd_idx * 16
        self.cmd_idx += 1
        self.write_trb(pa, param, status, ctrl)
        self.qt.writel(self.db + 0, 0)
        evs = self.drain_events()
        for ev in reversed(evs):
            if ev['type'] == ER_COMMAND_COMPLETE:
                return ev
        raise AssertionError(f'no ER_COMMAND_COMPLETE in {evs}')

    def ep0_put(self, param, status, ctrl):
        pa = EP0RING_PA + self.ep0_idx * 16
        self.ep0_idx += 1
        self.write_trb(pa, param, status, ctrl)
        return pa

    def kick_ep0(self):
        self.qt.writel(self.db + self.slot_id * 4, 1)


@unittest.skipUnless(QEMU and Path(QEMU).is_file(), 'set PROSPERO_QEMU')
class XhciSplitControlTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='xhci-split-test-'))
        self.xhci = XhciHarness(self.tmp)

    def tearDown(self):
        self.xhci.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_ordinary_three_stage_bundled_control_transfer(self):
        # GET_DESCRIPTOR(DEVICE, len=18) with Setup + Data + Status all C=1
        setup_pkt = struct.pack('<BBHHH', 0x80, 0x06, 0x0100, 0, 18)
        setup_u64 = struct.unpack('<Q', setup_pkt)[0]
        self.xhci.qt.write_mem(DATABUF_PA, b'\x00' * 32)
        self.xhci.ep0_put(setup_u64, 8, (TR_SETUP << TRB_TYPE_SHIFT) | TRB_TR_TRT_IN | TRB_TR_IDT | TRB_C)
        self.xhci.ep0_put(DATABUF_PA, 18, (TR_DATA << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_C)
        self.xhci.ep0_put(0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_IOC | TRB_C)
        self.xhci.kick_ep0()

        evs = self.xhci.drain_events()
        self.assertEqual(len(evs), 1, evs)
        self.assertEqual(evs[0]['type'], ER_TRANSFER)
        self.assertEqual(evs[0]['cc'], CC_SUCCESS)
        desc = self.xhci.qt.read_mem(DATABUF_PA, 18)
        self.assertEqual(desc[0], 18)   # bLength
        self.assertEqual(desc[1], 1)    # DT_DEVICE

    def test_split_control_transfer_with_delayed_status_stage(self):
        # FreeBSD xhci pattern: Setup + Data active (C=1), Status inactive (C=0)
        setup_pkt = struct.pack('<BBHHH', 0x80, 0x06, 0x0100, 0, 18)
        setup_u64 = struct.unpack('<Q', setup_pkt)[0]
        self.xhci.qt.write_mem(DATABUF_PA, b'\x00' * 32)
        self.xhci.ep0_put(setup_u64, 8, (TR_SETUP << TRB_TYPE_SHIFT) | TRB_TR_TRT_IN | TRB_TR_IDT | TRB_C)
        self.xhci.ep0_put(DATABUF_PA, 18, (TR_DATA << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC | TRB_C)
        status_pa = self.xhci.ep0_put(0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_IOC)  # C=0
        self.xhci.kick_ep0()

        evs = self.xhci.drain_events()
        self.assertEqual(len(evs), 1, evs)
        self.assertEqual(evs[0]['cc'], CC_SUCCESS)
        desc = self.xhci.qt.read_mem(DATABUF_PA, 18)
        self.assertEqual(desc[0], 18)
        self.assertEqual(desc[1], 1)

        # Now activate Status TRB (C=1) and kick EP0 again
        self.xhci.write_trb(status_pa, 0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_IOC | TRB_C)
        self.xhci.kick_ep0()
        evs2 = self.xhci.drain_events()
        self.assertEqual(len(evs2), 1, evs2)
        self.assertEqual(evs2[0]['type'], ER_TRANSFER)
        self.assertEqual(evs2[0]['cc'], CC_SUCCESS)

    def test_delayed_data_stage_waits_for_data_trb(self):
        # Setup has wLength=18 (C=1) while Data is still C=0: must NOT execute prematurely
        setup_pkt = struct.pack('<BBHHH', 0x80, 0x06, 0x0100, 0, 18)
        setup_u64 = struct.unpack('<Q', setup_pkt)[0]
        self.xhci.qt.write_mem(DATABUF_PA, b'\x00' * 32)
        self.xhci.ep0_put(setup_u64, 8, (TR_SETUP << TRB_TYPE_SHIFT) | TRB_TR_TRT_IN | TRB_TR_IDT | TRB_TR_IOC | TRB_C)
        data_pa = self.xhci.ep0_put(DATABUF_PA, 18, (TR_DATA << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC)  # C=0
        self.xhci.kick_ep0()

        self.assertEqual(self.xhci.drain_events(), [])
        self.assertEqual(self.xhci.qt.read_mem(DATABUF_PA, 2), b'\x00\x00')

        # Activate Data TRB (C=1) and kick EP0: now Setup + Data executes and fills buffer
        self.xhci.write_trb(data_pa, DATABUF_PA, 18, (TR_DATA << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC | TRB_C)
        self.xhci.kick_ep0()
        evs = self.xhci.drain_events()
        self.assertGreaterEqual(len(evs), 1)
        self.assertTrue(all(e['cc'] == CC_SUCCESS for e in evs), evs)
        desc = self.xhci.qt.read_mem(DATABUF_PA, 18)
        self.assertEqual(desc[0], 18)
        self.assertEqual(desc[1], 1)

    def test_zero_length_two_stage_split_control_transfer(self):
        # SET_CONFIGURATION(1) with wLength=0: Setup C=1, Status C=0, then Status C=1
        setup_pkt = struct.pack('<BBHHH', 0x00, 0x09, 1, 0, 0)
        setup_u64 = struct.unpack('<Q', setup_pkt)[0]
        self.xhci.ep0_put(setup_u64, 8, (TR_SETUP << TRB_TYPE_SHIFT) | TRB_TR_IDT | TRB_TR_IOC | TRB_C)
        status_pa = self.xhci.ep0_put(0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC)  # C=0
        self.xhci.kick_ep0()

        evs = self.xhci.drain_events()
        self.assertEqual(len(evs), 1, evs)
        self.assertEqual(evs[0]['cc'], CC_SUCCESS)

        self.xhci.write_trb(status_pa, 0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC | TRB_C)
        self.xhci.kick_ep0()
        evs2 = self.xhci.drain_events()
        self.assertEqual(len(evs2), 1, evs2)
        self.assertEqual(evs2[0]['cc'], CC_SUCCESS)

    def test_split_control_transfer_error_completion_stall(self):
        # Unsupported descriptor type 0xff -> device stalls -> CC_STALL_ERROR
        setup_pkt = struct.pack('<BBHHH', 0x80, 0x06, 0xff00, 0, 18)
        setup_u64 = struct.unpack('<Q', setup_pkt)[0]
        self.xhci.ep0_put(setup_u64, 8, (TR_SETUP << TRB_TYPE_SHIFT) | TRB_TR_TRT_IN | TRB_TR_IDT | TRB_C)
        self.xhci.ep0_put(DATABUF_PA, 18, (TR_DATA << TRB_TYPE_SHIFT) | TRB_TR_DIR | TRB_TR_IOC | TRB_C)
        self.xhci.ep0_put(0, 0, (TR_STATUS << TRB_TYPE_SHIFT) | TRB_TR_IOC)  # C=0
        self.xhci.kick_ep0()

        evs = self.xhci.drain_events()
        self.assertEqual(len(evs), 1, evs)
        self.assertEqual(evs[0]['type'], ER_TRANSFER)
        self.assertEqual(evs[0]['cc'], CC_STALL_ERROR)


if __name__ == '__main__':
    unittest.main()
