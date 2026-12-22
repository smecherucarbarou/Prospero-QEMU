# SPDX-License-Identifier: MIT
"""USB view of the DualSense model: composite audio + HID device.

After login the guest binds the controller to the user together with its
microphone, and disconnects it when the audio half is missing.
"""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from prospero.tests import test_xhci_split_control as x

CONFIGURE_ENDPOINT = 12
NORMAL, ISOCH = 1, 5
OUT_RING, IN_RING, AUDIO_BUF = 0x01009000, 0x0100a000, 0x0100b000


class Harness(x.XhciHarness):
    def _init_controller(self):
        super()._init_controller()
        for pa in (OUT_RING, IN_RING, AUDIO_BUF):
            self.qt.write_mem(pa, bytes(4096))

    def control(self, req_type, request, value, index, length, data=None):
        """Returns (completion code, data)."""
        setup = struct.unpack('<Q', struct.pack('<BBHHH', req_type, request,
                                                value, index, length))[0]
        read = bool(req_type & 0x80)
        trt = (3 if read else 2) << 16 if length else 0
        c, shift = x.TRB_C, x.TRB_TYPE_SHIFT
        self.qt.write_mem(x.DATABUF_PA, (data or b'').ljust(512, b'\0'))
        self.ep0_put(setup, 8, x.TR_SETUP << shift | trt | x.TRB_TR_IDT | c)
        if length:
            self.ep0_put(x.DATABUF_PA, length, x.TR_DATA << shift | c |
                         (x.TRB_TR_DIR if read else 0))
        self.ep0_put(0, 0, x.TR_STATUS << shift | x.TRB_TR_IOC | c |
                     (0 if read else x.TRB_TR_DIR))
        self.kick_ep0()
        ev = self.drain_events()[-1]
        return ev['cc'], self.qt.read_mem(x.DATABUF_PA, length) if length else b''

    def configure_audio(self):
        """Endpoints 1 OUT (DCI 2) and 2 IN (DCI 5), isochronous."""
        ctx = bytearray(32 * 7)
        struct.pack_into('<II', ctx, 0, 0, 1 | 1 << 2 | 1 << 5)
        struct.pack_into('<II', ctx, 32, 5 << 27 | self.speed << 20,
                         self.port_id << 16)
        for dci, kind, ring, size in ((2, 1, OUT_RING, 392), (5, 5, IN_RING, 196)):
            struct.pack_into('<IIQI', ctx, 32 * (dci + 1), 3 << 16,
                             kind << 3 | size << 16, ring | 1, size)
        self.qt.write_mem(x.INPCTX_PA, bytes(ctx))
        return self.send_cmd(x.INPCTX_PA, 0, self.slot_id << 24 |
                             CONFIGURE_ENDPOINT << x.TRB_TYPE_SHIFT | x.TRB_C)

    def isoch(self, dci, ring, length):
        self.write_trb(ring, AUDIO_BUF, length,
                       ISOCH << x.TRB_TYPE_SHIFT | x.TRB_TR_IOC | 1 << 31 | x.TRB_C)
        self.qt.writel(self.db + self.slot_id * 4, dci)
        self.qt.cmd('clock_step 5000000')
        # 14 and 15 only say that the ring ran empty afterwards
        return [e for e in self.drain_events() if e['cc'] not in (14, 15)]


def harness(tmp):
    real = subprocess.Popen

    def popen(args, **kw):
        args = list(args)
        i = args.index('-drive')
        args[i:] = ['-device', 'usb-prospero-dualsense,bus=xhci.0']
        return real(args, **kw)
    with mock.patch.object(x.subprocess, 'Popen', popen):
        return Harness(tmp)


@unittest.skipUnless(x.QEMU and Path(x.QEMU).is_file(), 'set PROSPERO_QEMU')
class DualSenseUsbTests(unittest.TestCase):
    env = '1'

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='dualsense-usb-'))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        with mock.patch.dict(os.environ, PROSPERO_PAD_AUDIO=self.env,
                             PROSPERO_PAD_XINPUT='0'):
            self.dev = harness(self.tmp)
        self.addCleanup(self.dev.close)

    def config(self):
        cc, d = self.dev.control(0x80, 6, 0x0200, 0, 512)
        d = d[:struct.unpack_from('<H', d, 2)[0]]
        out, at = [], 0
        while at < len(d):
            out.append(d[at:at + d[at]])
            at += d[at]
        return out

    def test_descriptors(self):
        descs = self.config()
        self.assertEqual(sum(map(len, descs)), 227)
        self.assertEqual(descs[0][4], 4)
        self.assertEqual([tuple(d[2:4]) + tuple(d[5:7]) for d in descs if d[1] == 4],
                         [(0, 0, 1, 1), (1, 0, 1, 2), (1, 1, 1, 2),
                          (2, 0, 1, 2), (2, 1, 1, 2), (3, 0, 3, 0)])
        self.assertEqual([d[2] for d in descs if d[1] == 5], [0x01, 0x82, 0x84, 0x03])
        # the header's total covers all audio control descriptors
        first = next(i for i, d in enumerate(descs) if d[1] == 0x24)
        control = descs[first:first + 7]
        self.assertEqual(sum(map(len, control)), control[0][5])

    def test_volume_and_mute(self):
        for unit, low, high in ((2, -25600, 0), (5, 0, 12288)):
            index = unit << 8
            for request, want in ((0x82, low), (0x83, high), (0x84, 256)):
                cc, d = self.dev.control(0xa1, request, 0x0200, index, 2)
                self.assertEqual((cc, struct.unpack('<h', d)[0]), (1, want))
            self.assertEqual(self.dev.control(0x21, 1, 0x0200, index, 2,
                                              struct.pack('<h', -512))[0], 1)
            self.assertEqual(self.dev.control(0xa1, 0x81, 0x0200, index, 2),
                             (1, struct.pack('<h', -512)))
            self.assertEqual(self.dev.control(0x21, 1, 0x0100, index, 1, b'\1')[0], 1)
            self.assertEqual(self.dev.control(0xa1, 0x81, 0x0100, index, 1), (1, b'\1'))
        self.assertEqual(self.dev.control(0xa1, 0x81, 0x0200, 9 << 8, 2)[0],
                         x.CC_STALL_ERROR)

    def test_hid_reports_still_work(self):
        cc, d = self.dev.control(0xa1, 1, 0x0320, 3, 64)
        self.assertEqual((cc, d[0]), (1, 0x20))

    def test_streams(self):
        self.assertEqual(self.dev.control(0, 9, 1, 0, 0)[0], 1)
        for iface in (1, 2):
            self.assertEqual(self.dev.control(1, 11, 1, iface, 0)[0], 1)
        self.assertEqual(self.dev.configure_audio()['cc'], 1)
        ev = self.dev.isoch(2, OUT_RING, 384)
        self.assertEqual([e['cc'] for e in ev], [1], ev)
        self.dev.qt.write_mem(AUDIO_BUF, b'\xff' * 192)
        ev = self.dev.isoch(5, IN_RING, 192)
        self.assertEqual([e['cc'] for e in ev], [1], ev)
        self.assertEqual(self.dev.qt.read_mem(AUDIO_BUF, 192), bytes(192))


class HidOnlyTests(DualSenseUsbTests):
    env = '0'

    def test_descriptors(self):
        descs = self.config()
        self.assertEqual([d[5] for d in descs if d[1] == 4], [3])
        self.assertEqual(sum(map(len, descs)), 41)

    test_volume_and_mute = test_streams = None


if __name__ == '__main__':
    unittest.main()
