# SPDX-License-Identifier: MIT
"""qtest suite for the HDMI audio controller (azalia.c, 20:00.1, 1002:13ea).

It does what the 13.20 kernel's azalia driver does: controller reset, CORB and
RIRB with the driver's odd 0x80 pointer writes, codec discovery, then a 48 kHz
24-bit stream of two 2048-byte blocks with four descriptors each.
"""
from pathlib import Path
import os
import struct
import tempfile
import time
import unittest

from prospero.tests import test_gpu_dcn as _dcn

BAR = 0xf1100000
CORB, RIRB, BDL, BUF = 0x10000000, 0x10004000, 0x10008000, 0x10010000
SD = 0x80


class TestProsperoAzalia(unittest.TestCase):
    EXTRA_QEMU_ARGS = []
    RAM_SIZE = '512M'

    def setUp(self):
        fd, self.dump = tempfile.mkstemp(suffix='.raw')
        os.close(fd)
        fd, self.trace = tempfile.mkstemp(suffix='.txt')
        os.close(fd)
        self.addCleanup(self._remove_trace)
        os.environ['PROSPERO_AUDIO_DUMP'] = self.dump
        os.environ['PROSPERO_AUDIO_TRACE'] = self.trace
        try:
            _dcn.TestProsperoGpuDcn.setUp(self)
        finally:
            del os.environ['PROSPERO_AUDIO_DUMP']
            del os.environ['PROSPERO_AUDIO_TRACE']
        self.pos = 0

    _cleanup = _dcn.TestProsperoGpuDcn._cleanup
    _cfgr = _dcn.TestProsperoGpuDcn._cfgr
    _cfgw = _dcn.TestProsperoGpuDcn._cfgw

    def _init_gpu_pci(self):
        _dcn.TestProsperoGpuDcn._init_gpu_pci(self)
        self.assertEqual(self._cfgr(0x20, 0, 1, 0), 0x13ea1002)
        self.assertEqual(self._cfgr(0x20, 0, 1, 8) >> 16, 0x0403)
        self._cfgw(0x20, 0, 1, 0x10, BAR)
        self._cfgw(0x20, 0, 1, 0x04, 0x0006)

    def r8(self, off):
        return int(self.qt.cmd(f'readb 0x{BAR + off:x}').split()[1], 16)

    def r16(self, off):
        return int(self.qt.cmd(f'readw 0x{BAR + off:x}').split()[1], 16)

    def r32(self, off):
        return self.qt.readl(BAR + off)

    def w8(self, off, v):
        self.qt.cmd(f'writeb 0x{BAR + off:x} 0x{v:x}')

    def w16(self, off, v):
        self.qt.cmd(f'writew 0x{BAR + off:x} 0x{v:x}')

    def w32(self, off, v):
        self.qt.writel(BAR + off, v)

    def start(self):
        self.w32(0x08, 0)
        self.assertEqual(self.r32(0x08) & 1, 0)
        self.w32(0x08, 1)
        self.assertEqual(self.r32(0x08) & 1, 1)
        for ptr, ring, base in ((0x48, 0x40, CORB), (0x58, 0x50, RIRB)):
            self.w8(ring + 0xe, 2)
            self.w32(ring, base)
            self.w32(ring + 4, 0)
        self.w16(0x48, 0)
        self.w16(0x4a, 0x80)
        self.w16(0x58, 0x80)
        self.w8(0x4c, self.r8(0x4c) | 2)
        self.w8(0x5c, self.r8(0x5c) | 2)
        self.w32(0x20, 0xc0000000)

    def verb(self, nid, payload):
        self.pos = (self.pos + 1) & 0xff
        self.qt.write_mem(CORB + 4 * self.pos, struct.pack('<I', nid << 20 | payload))
        self.w16(0x48, self.pos)
        self.assertEqual(self.r8(0x58), self.pos)
        value, extra = struct.unpack('<II', self.qt.read_mem(RIRB + 8 * self.pos, 8))
        self.assertEqual(extra, 0)
        return value

    def test_reset_state(self):
        self.start()
        self.assertEqual(self.r16(0x0e), 1)
        self.assertEqual(self.r16(0x00) >> 8, 0x60)     # no input, 6 output

    def test_codec(self):
        self.start()
        self.assertEqual(self.verb(0, 0xf0000) >> 16, 0x1002)
        first, count = divmod(self.verb(0, 0xf0004), 1 << 16)
        self.assertEqual((first, count), (1, 1))
        self.assertEqual(self.verb(1, 0xf0005) & 0xff, 1)
        first, count = divmod(self.verb(1, 0xf0004), 1 << 16)
        assoc = []
        for nid in range(first, first + count):
            kind = self.verb(nid, 0xf0009) >> 20 & 15
            if kind == 4:
                conv = self.verb(nid, 0xf0200)
                self.assertEqual(self.verb(conv, 0xf0009) >> 20 & 15, 0)
                assoc.append(self.verb(nid, 0xf1c00) >> 4 & 15)
        self.assertEqual(assoc, [1, 2])         # /dev/az and /dev/az1
        self.verb(2, 0x24031)
        self.assertEqual(self.verb(2, 0xa0000), 0x4031)
        self.verb(2, 0x70610)
        self.assertEqual(self.verb(2, 0xf0600), 0x10)

    def test_ring_wraps(self):
        self.start()
        for _ in range(600):
            self.assertEqual(self.verb(1, 0xf0005) & 0xff, 1)

    def run_stream(self, fmt=0x31):
        frames = [(i * 40 - 10000, 10000 - i * 40) for i in range(512)]
        self.qt.write_mem(BUF, b''.join(struct.pack('<ii', a << 16, b << 16) for a, b in frames))
        self.qt.write_mem(BDL, b''.join(
            struct.pack('<QII', BUF + i * 0x200, 0x200, 1) for i in range(8)))
        self.w8(SD, 1)
        self.assertEqual(self.r8(SD) & 1, 1)
        self.w8(SD, 0)
        self.assertEqual(self.r8(SD) & 1, 0)
        self.w16(SD + 0x12, fmt)
        self.w8(SD + 2, 0x10)
        self.w32(SD + 0x08, 0x1000)
        self.w16(SD + 0x0c, 7)
        self.w32(SD + 0x18, BDL)
        self.w32(SD + 0x1c, 0)
        self.w32(0x20, self.r32(0x20) | 1)
        self.w8(SD, self.r8(SD) | 0x1e)
        return frames

    def test_stream(self):
        self.start()
        frames = self.run_stream()
        step = 64 * 1_000_000_000 // 48000 + 1000
        for i in range(1, 17):
            self.qt.clock_step(step)
            self.assertEqual(self.r32(SD + 4), i % 8 * 0x200)
            self.assertEqual(self.r32(0x24), 0x80000001)
            self.w8(SD + 3, 4)
            self.assertEqual(self.r32(0x24), 0)
        self.w8(SD, self.r8(SD) & 0xe1)
        at = self.r32(SD + 4)
        self.qt.clock_step(20 * step)
        self.assertEqual(self.r32(SD + 4), at, 'a stopped stream stays')
        self._cleanup()
        got = Path(self.dump).read_bytes()
        self.assertEqual(got, b''.join(struct.pack('<hh', *f) for f in frames * 2))

    DESCRIPTOR_NS = 64 * 1_000_000_000 // 48000

    def played(self):
        """Run a stream up to the end of its first descriptor."""
        self.start()
        self.run_stream()
        self.qt.clock_step(self.DESCRIPTOR_NS + 1000)
        self.assertEqual(self.r32(SD + 4), 0x200)

    def step_to(self, ns, lpib, why):
        self.qt.clock_step(ns)
        self.assertEqual(self.r32(SD + 4), lpib, why)

    def test_next_descriptor_waits_for_the_ack(self):
        self.played()
        self.step_to(3_000_000, 0x200, 'held while the status is set')
        self.w8(SD + 3, 4)
        self.step_to(1000, 0x400, 'the ack lets it through')

    def test_no_ack_holds_only_4_ms(self):
        self.played()
        # the second one is due at 2.67 ms, given up on at 6.67 ms
        self.step_to(4_900_000, 0x200, 'still held at 6.2 ms')
        self.step_to(600_000, 0x400, 'merged into the pending interrupt')

    def test_resync_does_not_restart_ack_timeout(self):
        self.start()
        self.run_stream()
        # Without acks the second completion is at 6.667 ms. Each later
        # one takes 4 ms + 1.25 ms - 0.5 ms of jitter allowance. The
        # seventh hold expires >20 ms behind the nominal schedule.
        seventh = 2 * self.DESCRIPTOR_NS + 4_000_000 + 5 * 4_750_000
        self.step_to(seventh - 1, 0xc00, 'seventh descriptor held')
        self.step_to(1, 0xe00, 'resync must not restart the expired hold')
        self.assertEqual(self.r8(SD + 3), 4)
        self.w8(SD + 3, 4)
        self.step_to(self.DESCRIPTOR_NS - 1, 0xe00, 'no burst after resync')
        self.step_to(1, 0, 'one period after resync')

    def route_msi_to_ram(self):
        # Route the 64-bit MSI to scratch RAM so qtest sees its payload.
        sink = 0x01000000
        self._cfgw(0x20, 0, 1, 0x54, sink)
        self._cfgw(0x20, 0, 1, 0x58, 0)
        self._cfgw(0x20, 0, 1, 0x5c, 0xc8)
        self._cfgw(0x20, 0, 1, 0x50, 1 << 16)
        return sink

    def test_eight_channel_dma_and_completion_msi(self):
        # Run 412, trace.log:42758. Model the 16 KiB ring as eight equal
        # descriptors of 64 frames. Observe the MSI writes and stereo dump.
        self.start()
        sink = self.route_msi_to_ram()
        # Centre adds 181 to both sides, rear left subtracts 181.
        frames = [(i, -i, 256, 0, -256, 0, 0, 0) for i in range(512)]
        self.qt.write_mem(BUF, b''.join(
            struct.pack('<8i', *(v << 16 for v in frame)) for frame in frames))
        self.qt.write_mem(BDL, b''.join(
            struct.pack('<QII', BUF + i * 0x800, 0x800, 1) for i in range(8)))
        self.w16(SD + 0x12, 0x37)
        self.w32(SD + 0x08, 0x4000)
        self.w16(SD + 0x0c, 7)
        self.w32(SD + 0x18, BDL)
        self.w32(0x20, 0x80000001)
        self.w8(SD, 0x1e)
        for i in range(8):
            self.qt.writel(sink, 0)
            self.step_to(self.DESCRIPTOR_NS - 1, i * 0x800, 'before completion')
            self.assertEqual(self.qt.readl(sink), 0)
            self.step_to(1, (i + 1) % 8 * 0x800, 'descriptor boundary')
            self.assertEqual(self.qt.readl(sink), 0xc8)
            self.w8(SD + 3, 4)
            self.assertEqual(self.r32(0x24), 0)
        self.w8(SD, 0)
        self._cleanup()
        expected = b''.join(struct.pack('<hh', i, 181 - i) for i in range(512))
        self.assertEqual(Path(self.dump).read_bytes(), expected)

    def test_masked_completion_remains_pollable(self):
        self.start()
        self.run_stream()
        self.w32(0x20, 0x80000000)  # GIE, no SIE
        self.qt.clock_step(self.DESCRIPTOR_NS + 1000)
        self.assertEqual(self.r32(0x24), 0x80000001)
        self.w8(SD + 3, 4)
        self.assertEqual(self.r32(0x24), 0)

    def test_polling_stream_does_not_wait_for_interrupt_ack(self):
        self.start()
        self.run_stream()
        self.w8(SD, 2)  # RUN without IOCE
        for i in range(1, 5):
            self.step_to(self.DESCRIPTOR_NS + 1000, i * 0x200,
                         'IOC with IOCE clear must not stall DMA')
            self.assertEqual(self.r8(SD + 3), 4)
            self.assertEqual(self.r32(0x24), 0)

    def test_masking_held_stream_resumes_dma(self):
        self.played()
        self.step_to(3_000_000, 0x200, 'waiting for the first ack')
        self.w32(0x20, 1)  # turn off GIE during the hold
        self.step_to(1000, 0x400, 'no more interrupt to wait for')
        self.assertEqual(self.r32(0x24), 0x80000001)
        self.w8(SD, 2)  # local mask removes SIS but preserves BCIS
        self.assertEqual(self.r32(0x24), 0)
        self.assertEqual(self.r8(SD + 3), 4)

    def test_descriptor_error_interrupt(self):
        self.start()
        sink = self.route_msi_to_ram()
        self.qt.write_mem(BDL, bytes(16))
        for ctl, intctl, expected in ((0x06, 0x80000001, 0),   # IOCE only
                                      (0x12, 0x80000000, 0),   # no SIE
                                      (0x12, 0x00000001, 0),   # no GIE
                                      (0x12, 0x80000001, 0xc8)):
            with self.subTest(ctl=ctl, intctl=intctl):
                self.qt.writel(sink, 0)
                self.w8(SD, 1)
                self.w8(SD, 0)
                self.w32(0x20, intctl)
                self.w32(SD + 0x18, BDL)
                self.w8(SD, ctl)
                self.qt.clock_step(1000)
                self.assertEqual(self.r8(SD + 3), 0x10)
                self.assertEqual(self.qt.readl(sink), expected)
                self.assertEqual(self.r32(0x24), 0x80000001 if ctl & 0x10 else 0)
                self.w8(SD + 3, 0x10)
                self.assertEqual(self.r32(0x24), 0)

    def test_lost_time_is_made_up_slowly(self):
        """Two blocks that end back to back make the driver's write() fail."""
        self.played()
        self.step_to(3_000_000, 0x200, 'held')
        self.w8(SD + 3, 4)
        self.step_to(1000, 0x400, 'late')
        self.w8(SD + 3, 4)
        # half a millisecond of lateness is timer jitter and forgiven once
        self.step_to(600_000, 0x400, 'not back to back')
        self.step_to(200_000, 0x600, 'soon after')
        self.w8(SD + 3, 4)
        self.step_to(1_100_000, 0x600, 'a whole descriptor less 1/16')
        self.step_to(200_000, 0x800, 'the block ends')

    def test_lost_time_is_all_made_up(self):
        self.start()
        begin = self.qt.clock_step(1)       # 0 is refused
        self.run_stream()
        count, last = 0, 0
        now = self.qt.clock_step(5_000_000)           # no ack for 3.7 ms
        while now - begin < 60_000_000:
            at = self.r32(SD + 4)
            if at != last:
                count, last = count + 1, at
                self.w8(SD + 3, 4)
            now = self.qt.clock_step(100_000)
        # as many interrupts as 60 ms of sound have: none dropped for good
        self.assertIn((now - begin) // self.DESCRIPTOR_NS - count, (0, 1))

    def _remove_trace(self):
        try:
            os.remove(self.trace)
        except OSError:
            pass                    # still open: the emulator is running

    def test_block_trace(self):
        self.start()
        self.run_stream()
        for _ in range(4):          # one block: four descriptors
            self.qt.clock_step(self.DESCRIPTOR_NS + 1000)
            self.w8(SD + 3, 4)
        deadline = time.monotonic() + 5    # written four times a second
        while True:
            events = [line.split()[1:] for line in
                      Path(self.trace).read_text().splitlines()]
            if len(events) >= 8 or time.monotonic() > deadline:
                break
            time.sleep(0.05)
        self.assertEqual(events, [
            ['i', '512'], ['a', '0'], ['i', '1024'], ['a', '0'],
            ['i', '1536'], ['a', '0'], ['B', '2048'], ['a', '0']])

    def test_no_length_is_an_error(self):
        self.start()
        self.qt.write_mem(BDL, bytes(16))
        self.w16(SD + 0x12, 0x31)
        self.w32(SD + 0x18, BDL)
        self.w8(SD, 2)
        self.assertTrue(self.r8(SD + 3) & 0x10)


if __name__ == '__main__':
    unittest.main()
