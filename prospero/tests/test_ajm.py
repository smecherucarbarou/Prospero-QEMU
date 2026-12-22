# SPDX-License-Identifier: MIT
"""qtest regression suite for the AJM/ACP batch service HLE (ajm_acp.c, ajm_celt.c).

Replays the 07.00 kernel's AJM protocol against the AJM PCI function
(20:00.4, 1022:13eb):
  1. The uOS image DMA (BAR0 0x000/0x100 source, 0x700 = 2) fixes the AJM
     area base; shm follows the image (BAR0 0x950 = rounded image size).
  2. Batch 208 exactly as Audiod's libSceOpusCeltEnc submits it (the kernel's
     own crash dump of gen3-ajm-01): codec 15 load, job on instance fragment
     3120 with a 56-byte settings sideband, control 0x6001
     (RESET | INITIALIZE), 8-byte result sideband. The HLE consumes the ring
     slot (advances SCRATCH_00), writes the result {0, 0}, batch status 0,
     toggles the system completion bit and raises 0x138c bit 16.
  3. A settings update (SIDEBAND_CODEC) plus an encode job produces a real
     CBR Opus CELT-only packet with libopus (200 bytes, TOC 0xf4 = config 30
     fullband 10 ms, stereo) and the stream sideband counters.
  4. Invalid settings report a negative (fatal) job result, not success.
  5. An unknown command fails the batch with a nonzero status.
"""
from pathlib import Path
import struct
import tempfile
import unittest

from prospero import savestate
from prospero.tests import test_gpu_dcn as _dcn

AJM_BAR0 = 0xf1000000
BASE = 0x10000000
FW_WINDOW = 0xc000
SHM = BASE + FW_WINDOW
FRAG = 0x400

CODEC_FRAG = 995
INST_FRAG = 3120
SB_FRAG = 3123
CMD_FRAG = 3124


def frag(n):
    return BASE + n * FRAG


def settings(ch=2, fs=48000, bitrate=99000, mode=2, bw=1105, complexity=10,
             signal=0, frame=960):
    return struct.pack('<14I', ch, fs, 0, bitrate, mode, bw, 1504, complexity,
                       0, 0, signal, 0, frame, 0)


def sb(out, start, end, frags):
    w = (2 << 28) | (int(out) << 27) | (start << 17) | ((end - 1) << 7) | len(frags)
    words = [w]
    for i in range(0, len(frags), 2):
        lo = frags[i]
        hi = frags[i + 1] if i + 1 < len(frags) else 0
        words.append(lo | (hi << 16))
    return words


def data(out, start, end, frags):
    words = sb(out, start, end, frags)
    words[0] = (words[0] & 0x0fffffff) | (1 << 28)
    return words


def job(inst, body):
    return [(inst << 12) | (len(body) << 1)] + body


class TestProsperoAjm(unittest.TestCase):
    EXTRA_QEMU_ARGS = []
    RAM_SIZE = '512M'

    def setUp(self):
        _dcn.TestProsperoGpuDcn.setUp(self)

    _cleanup = _dcn.TestProsperoGpuDcn._cleanup
    _cfgr = _dcn.TestProsperoGpuDcn._cfgr
    _cfgw = _dcn.TestProsperoGpuDcn._cfgw

    def _init_gpu_pci(self):
        _dcn.TestProsperoGpuDcn._init_gpu_pci(self)
        self.assertEqual(self._cfgr(0x20, 0, 4, 0), 0x13eb1022, 'AJM 20:00.4')
        self._cfgw(0x20, 0, 4, 0x10, AJM_BAR0)
        self._cfgw(0x20, 0, 4, 0x04, 0x0006)

    def wr(self, off, v):
        self.qt.writel(AJM_BAR0 + off, v)

    def rd(self, off):
        return self.qt.readl(AJM_BAR0 + off)

    def mem32(self, addr):
        return struct.unpack('<I', self.qt.read_mem(addr, 4))[0]

    def boot(self):
        """uOS boot as 80637190 programs it (source, window, DMA go)."""
        self.qt.write_mem(BASE, bytes(0x2000))
        self.qt.write_mem(SHM, bytes(0x6000))
        self.wr(0x950, FW_WINDOW)
        self.wr(0x000, BASE)
        self.wr(0x100, 0)
        self.wr(0x700, 2)
        # Ring 0: read pointer in SCRATCH_00, write pointer in SCRATCH_01.
        self.qt.write_mem(SHM + 0x200, struct.pack('<II', 0, 1))
        self.qt.write_mem(frag(CODEC_FRAG), bytes([15, 1]))
        self.wp = 0

    def submit(self, bid, words, cmd_frag=CMD_FRAG, *, advance_clock=True):
        """Main fragment = { u16 count; u16 fragments[] } (gen3-ajm-02: batch
        208's main fragment began 0x0c310001 = 1 fragment, 3121)."""
        words_frag = cmd_frag + 100
        self.qt.write_mem(frag(words_frag), struct.pack('<%dI' % len(words), *words))
        self.qt.write_mem(frag(cmd_frag), struct.pack('<HH', 1, words_frag))
        self.qt.write_mem(SHM + bid * 2, struct.pack('<H', cmd_frag))
        self.qt.write_mem(SHM + 0x208 + self.wp * 4,
                          struct.pack('<I', (cmd_frag << 10) | bid))
        self.wp = (self.wp + 1) & 0xff
        self.wr(0xc04, self.wp)
        self.wr(0x1390, 1)
        if advance_clock:
            self.qt.clock_step(1_000_000)

    def status(self, bid):
        return self.mem32(SHM + 0x1fdc + bid * 0x40)

    def sys_bit(self, bid):
        bit = (bid + 0x30) & 0xff
        word = struct.unpack('<Q', self.qt.read_mem(SHM + 0x1380 + (bit >> 6) * 8, 8))[0]
        return (word >> (bit & 63)) & 1

    def init_batch(self, payload=None):
        self.qt.write_mem(frag(SB_FRAG) + 960, payload or settings())
        self.qt.write_mem(frag(SB_FRAG) + 896, b'\xee' * 8)
        # Words of Batch 208 from the kernel's crash dump (gen3-ajm-01).
        words = [0x603e3000, 0x06910006, 0x00c3000a, 0x2781fb81, 0x00000c33,
                 0x30006001, 0x2f01c381, 0x00000c33, 0x00000000]
        self.assertEqual(words[2:8], job(INST_FRAG, sb(False, 960, 1016, [SB_FRAG]) +
                                         [0x30006001] + sb(True, 896, 904, [SB_FRAG])))
        self.submit(208, words)
        return struct.unpack('<ii', self.qt.read_mem(frag(SB_FRAG) + 896, 8))

    def test_1_batch_208_initialize(self):
        self.boot()
        self.assertEqual(self.sys_bit(208), 0)
        result = self.init_batch()
        self.assertEqual(result, (0, 0))
        self.assertEqual(self.status(208), 0)
        self.assertEqual(self.sys_bit(208), 1, 'completion bit toggled to phase 1')
        self.assertEqual(self.rd(0xc00), 1, 'ring slot consumed (SCRATCH_00)')
        self.assertTrue(self.rd(0x138c) & (1 << 16), 'DSP->host batch interrupt')
        self.wr(0x138c, 1 << 16)
        self.assertFalse(self.rd(0x138c) & (1 << 16), 'write-1-to-clear')

    def test_2_encode_produces_cbr_celt_packet(self):
        self.boot()
        self.assertEqual(self.init_batch(), (0, 0))
        # Audiod's Ctl settings: CBR 160 kbit/s, complexity 0, music, 10 ms.
        self.qt.write_mem(frag(SB_FRAG) + 0, settings(bitrate=160000, mode=1,
                                                      complexity=0, signal=3002,
                                                      frame=480))
        pcm = b''.join(struct.pack('<hh', int(8000 * ((i % 48) - 24) / 24),
                                   int(-6000 * ((i % 96) - 48) / 48))
                       for i in range(480))
        self.assertEqual(len(pcm), 1920)
        self.qt.write_mem(frag(3200), pcm)
        self.qt.write_mem(frag(3202), b'\x00' * 256)
        body = (sb(False, 0, 56, [SB_FRAG]) + [0x30000009] +
                data(False, 0, 1920 - FRAG, [3200, 3201]) +
                data(True, 0, 200, [3202]) + [0x40000801, 0] +
                sb(True, 0x100, 0x158, [SB_FRAG]))
        self.submit(209, job(INST_FRAG, body) + [0], cmd_frag=3125)
        self.assertEqual(self.status(209), 0)
        res, internal, consumed, written, total = struct.unpack(
            '<iiIIQ', self.qt.read_mem(frag(SB_FRAG) + 0x100, 0x18))
        self.assertEqual((res, internal), (0, 0))
        self.assertEqual(consumed, 1920)
        self.assertEqual(written, 200, 'CBR 160 kbit/s * 10 ms = 200 bytes')
        self.assertEqual(total, 480)
        pkt = self.qt.read_mem(frag(3202), 200)
        self.assertEqual(pkt[0], 0xf4, 'TOC: CELT-only FB 10 ms, stereo, 1 frame')
        self.assertNotEqual(struct.unpack('<I', self.qt.read_mem(
            frag(SB_FRAG) + 0x100 + 0x50, 4))[0], 0, 'final range')

    def test_atrac9_stream(self):
        """The shell's stream: batch 214 of run 286, then two superframes.

        /dev/ajm jobs name their instance by a list of fragments, and a Run
        command ends with one more word. The samples are silence.
        """
        self.boot()
        self.qt.write_mem(frag(CODEC_FRAG), bytes([1, 1]))
        self.qt.write_mem(frag(SB_FRAG) + 960, bytes.fromhex('fe7618f0') + bytes(8))
        self.qt.write_mem(frag(SB_FRAG) + 896, b'\xee' * 8)
        codec, inst = [0x603e3000, 0x06910006], [0x120e0c38, 0x1210120f]
        init = [0x2781e581, SB_FRAG, 0x30004000, 0x2f01c381, SB_FRAG,
                0x48000800, 0x00080000, 0x6c000000]
        self.submit(214, codec + [0x00002014] + inst + init + [0])
        self.assertEqual(self.status(214), 0)
        self.assertEqual(self.qt.read_mem(frag(SB_FRAG) + 896, 8), bytes(8))
        pcm = 2 * 1024 * 6 * 2                  # two superframes, 6 x s16
        self.qt.write_mem(frag(3300), b'\x55' * pcm)
        body = (data(False, 0, 1600 - FRAG, [3200, 3201]) +
                data(True, 0, FRAG, list(range(3300, 3324))) +
                sb(True, 0, 32, [SB_FRAG]) + [0x48001000, 1 << 20, 0])
        self.submit(215, [2 << 12 | (len(body) + 2) << 1] + inst + body + [0])
        self.assertEqual(self.status(215), 0)
        self.assertEqual(
            struct.unpack('<iiIIQII', self.qt.read_mem(frag(SB_FRAG), 32)),
            (0, 0, 1600, pcm, 2048, 8, 0))
        self.assertEqual(self.qt.read_mem(frag(3300), pcm), bytes(pcm))

    def test_3_invalid_settings_fail_the_job(self):
        self.boot()
        res, _ = self.init_batch(settings(fs=44100))
        self.assertLess(res, 0, 'fatal result for an unsupported sample rate')
        self.assertEqual(self.status(208), 0, 'the batch itself executed')

    def test_4_unknown_command_fails_batch(self):
        self.boot()
        self.submit(0xd2, [0x70000000, 0])
        self.assertNotEqual(self.status(0xd2), 0)
        self.assertEqual(self.rd(0xc00), 1)

    def test_pending_batch_resumes_once(self):
        bid = 0xd2
        self.boot()
        self.submit(bid, [0x70000000, 0], advance_clock=False)
        source_clock = self.qt.clock_step(1)
        self.assertEqual(self.rd(0xc00), 0)
        self.assertEqual(self.sys_bit(bid), 0)
        self.qmp.cmd('stop')
        with tempfile.TemporaryDirectory() as scratch:
            bundle = Path(scratch)
            stream = savestate.save_stream(self.qmp, bundle / savestate.STREAM, 30)
            self._cleanup()
            target = type(self)()
            target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
            try:
                target.setUp()
                savestate.restore_stream(target.qmp, bundle, stream, 30)
                target.qt.cmd(f'clock_set {source_clock}')
                self.assertEqual(target.rd(0xc00), 0)
                target.qmp.cmd('cont')
                target.qt.clock_step(1_000_000)
                self.assertNotEqual(target.status(bid), 0)
                self.assertTrue(target.rd(0x138c) & (1 << 16))
                self.assertEqual(target.rd(0xc00), 1)
                self.assertEqual(target.sys_bit(bid), 1)
                target.wr(0x138c, 1 << 16)
                target.qt.clock_step(1_000_000)
                self.assertFalse(target.rd(0x138c) & (1 << 16))
                self.assertEqual(target.rd(0xc00), 1)
                self.assertEqual(target.sys_bit(bid), 1)
            finally:
                target.doCleanups()

    def test_live_codec_rejects_migration_and_reset_allows_retry(self):
        self.boot()
        self.assertEqual(self.init_batch(), (0, 0))
        self.qmp.cmd('stop')
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            with self.assertRaisesRegex(RuntimeError, 'prospero-ajm: codec instances are live'):
                savestate.save_stream(self.qmp, folder / 'refused.mig', 30)
            self.assertIsNone(self.proc.poll())
            self.assertFalse(self.qmp.cmd('query-status')['running'])
            self.qmp.cmd('system_reset')
            stream = savestate.save_stream(self.qmp, folder / 'reset.mig', 30)
            self.assertGreater(stream['bytes'], 0)


if __name__ == '__main__':
    unittest.main()
