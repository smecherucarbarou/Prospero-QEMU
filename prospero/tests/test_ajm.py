# SPDX-License-Identifier: MIT
"""qtest regression suite for the AJM/ACP batch service HLE (ajm_acp.c, ajm_celt.c;
the ATRAC9 decoding itself is tested in test_ajm_at9.py).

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
  6. The jobs runs 310 and 322 refused: codec 17 (Opus SILK encoder) is
     initialized from the recorded words and encodes; codecs 7 (AC-3) and 10
     (DTS) stay refused, no encoder being connected to their jobs.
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


# The settings block of run 310's codec 17 job (76 bytes, the encoder's ctl
# values): VOIP, 16 kHz, mono, 19 kbit/s, constraint 0, CBR, bandwidth and
# maximum bandwidth wideband, 1504-byte packets, complexity 10, no FEC, auto
# channels, no DTX, no loss, SILK-only (1000), auto signal. The trace logged 64
# bytes; the last 12 (0, 0, 320 samples a frame) are what libSceOpusSilkEnc
# writes there.
SILK_SETTINGS = (0x800, 16000, 1, 19000, 0, 0, 1103, 1103, 1504, 10, 0, 0,
                 0, 0, 1000, 0, 0, 0, 320)
SILK_SIDEBAND = 0x70


def silk_settings(**change):
    w = list(SILK_SETTINGS)
    at = {'application': 0, 'fs': 1, 'channels': 2, 'bitrate': 3,
          'bandwidth': 6, 'force_mode': 14, 'frame': 18}
    for name, value in change.items():
        w[at[name]] = value
    return struct.pack('<19I', *w)


def sb(out, start, end, frags):
    w = (2 << 28) | (int(out) << 27) | (start << 17) | ((end - 1) << 7) | ((len(frags) + 1) // 2)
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


# The shell's ATRAC9 config data: 48 kHz, 5.1, superframes of 800 bytes that
# hold four frames of 256 samples.
AT9_CONFIG = bytes.fromhex('fe7618f0')
AT9_SUPERFRAME = 800
# Coefficients of the ten quantization units of the narrowest band.
AT9_UNITS = (2, 2, 2, 2, 2, 2, 2, 2, 4, 4)


def at9_superframe(rng=None):
    """A synthetic, valid superframe of AT9_CONFIG and its four frame sizes.

    The fields are written as libatrac9/unpack.c reads them.  With rng the
    scale factors and spectra are random (noise on all six channels), without
    it the spectra are zero (silence).
    """
    bits = []

    def put(value, width):
        bits.extend((value >> (width - 1 - i)) & 1 for i in range(width))

    def noise(width):
        put(rng.getrandbits(width) if rng else 0, width)

    def scale():
        return rng.randint(24, 25) if rng else 24

    def block(kind, first):
        put(0 if first else 1, 1)           # first frame of the superframe
        put(0, 1)                           # band parameters not reused
        if kind == 'lfe':
            for _ in range(2):
                put(scale(), 5)
            for _ in range(4):
                noise(5)
        else:
            put(0, 4)                       # narrowest band
            if kind == 'stereo':
                put(0, 4)
            put(0, 1)                       # no band extension
            for value, width in ((0, 2), (0, 6), (0, 6), (16, 5), (16, 5), (0, 4)):
                put(value, width)           # flat gradient of 16
            if kind == 'stereo':
                put(0, 2)                   # primary channel 0, no sign bits
            put(0, 1)                       # no extension data
            factors = [scale() for _ in AT9_UNITS]
            put(1, 2)                       # scale factors of fixed width
            put(3, 2)                       # of 5 bits
            for factor in factors:
                put(factor, 5)
            spectra = [(n, factor) for n, factor in zip(AT9_UNITS, factors)]
            for channel in range(2 if kind == 'stereo' else 1):
                if channel:
                    put(1, 2)               # distance to the first channel's
                    put(0, 2)
                    put(0, len(AT9_UNITS))  # 0, one bit each
                for n, factor in spectra:
                    for _ in range(n):
                        noise(factor - 16 + 1)
        while len(bits) % 8:
            put(0, 1)

    sizes = []
    for frame in range(4):
        start = len(bits)
        for kind in ('stereo', 'mono', 'lfe', 'stereo'):
            block(kind, frame == 0)
        sizes.append((len(bits) - start) // 8)
    assert sum(sizes) <= AT9_SUPERFRAME, sizes
    raw = bytes(int(''.join(map(str, bits[i:i + 8])), 2) for i in range(0, len(bits), 8))
    return raw.ljust(AT9_SUPERFRAME, b'\0'), sizes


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
        """The shell's stream: batch 214 of run 318, then two superframes.

        /dev/ajm jobs name their instance by a list of fragments, and a Run
        command ends with one more word. The stream is a silent one
        (test_ajm_at9.py compares decoded samples).
        """
        self.boot()
        self.qt.write_mem(frag(CODEC_FRAG), bytes([1, 1]))
        self.qt.write_mem(frag(SB_FRAG) + 960, bytes.fromhex('fe7618f0') + bytes(8))
        self.qt.write_mem(frag(SB_FRAG) + 896, b'\xee' * 8)
        codec, inst = [0x603e3000, 0x06910006], [0x120e0c38, 0x1210120f]
        init = [0x2781e581, SB_FRAG, 0x30004000, 0x2f01c381, SB_FRAG,
                0x48000800, 0x00080000, 0x6c000000, 0x2e81b781, SB_FRAG]
        self.submit(214, codec + [0x00002014] + inst + init + [0])
        self.assertEqual(self.status(214), 0)
        self.assertEqual(self.qt.read_mem(frag(SB_FRAG) + 896, 8), bytes(8))
        pcm = 2 * 1024 * 6 * 2                  # two superframes, 6 x s16
        self.qt.write_mem(frag(3200), at9_superframe()[0] * 2)
        self.qt.write_mem(frag(3300), b'\x55' * pcm)
        body = (data(False, 0, 1600 - FRAG, [3200, 3201]) +
                [0x48001000, 1 << 20, 0] +
                data(True, 0, FRAG, list(range(3300, 3324))) +
                sb(True, 0, 32, [SB_FRAG]))
        self.submit(215, [2 << 12 | len(body) << 1] + inst + body + [0])
        self.assertEqual(self.status(215), 0)
        self.assertEqual(
            struct.unpack('<iiIIQII', self.qt.read_mem(frag(SB_FRAG), 32)),
            (0, 0, 1600, pcm, 2048, 8, 0))
        self.assertEqual(self.qt.read_mem(frag(3300), pcm), bytes(pcm))

    def test_game_ring_and_fragments(self):
        """A game's batches: ring 1, ids below 0xd0, fragments behind the
        system's 8 MiB (RE3's first was batch 0 with fragment 8197)."""
        self.boot()
        ring, main, words_at, inst, side, given, room = (
            SHM + 0x408, 8197, 8204, 8300, 8400, 8500, 8600)
        self.qt.write_mem(ring + 0x200, struct.pack('<II', 2, 3))
        self.qt.write_mem(frag(CODEC_FRAG), bytes([1, 1]))
        self.qt.write_mem(frag(side) + 960, bytes.fromhex('fe7618f0') + bytes(8))
        self.qt.write_mem(frag(side) + 896, b'\xee' * 8)
        pcm = 1024 * 6 * 2
        self.qt.write_mem(frag(given), at9_superframe()[0])
        self.qt.write_mem(frag(room), b'\x55' * pcm)
        instance = [inst | (inst + 1) << 16, (inst + 2) | (inst + 3) << 16]
        batches = (
            [0x603e3000, 0x06910006, 0x00002014, *instance, 0x2781e581, side, 0x30004000,
             0x2f01c381, side, 0x48000800, 0x00080000, 0x6c000000, 0x2e81b781, side, 0],
            [2 << 12 | 0, *instance] +
            data(False, 0, 800, [given]) + [0x48001000, 1 << 20, 0] +
            data(True, 0, FRAG, list(range(room, room + 12))) + sb(True, 0, 32, [side]) + [0])
        batches[1][0] |= (len(batches[1]) - 4) << 1
        for bid, words in enumerate(batches):
            self.qt.write_mem(frag(words_at), struct.pack('<%dI' % len(words), *words))
            self.qt.write_mem(frag(main), struct.pack('<HH', 1, words_at))
            self.qt.write_mem(SHM + bid * 2, struct.pack('<H', main))
            self.qt.write_mem(ring + 0x208 + bid * 4, struct.pack('<I', 40 << 10 | bid))
            self.wr(0xc00 + 4 * 3, bid + 1)
            self.wr(0x1390, 2)
            self.qt.clock_step(1_000_000)
            self.assertEqual(self.status(bid), 0, bid)
            done = struct.unpack('<Q', self.qt.read_mem(SHM + 0x1340, 8))[0]
            self.assertEqual(done, (2 << bid) - 1)
        self.assertEqual(struct.unpack('<iiIIQII', self.qt.read_mem(frag(side), 32))[:5],
                         (0, 0, 800, pcm, 1024))
        self.assertEqual(self.qt.read_mem(frag(room), pcm), bytes(pcm))

    def test_atrac9_open_reports_the_format(self):
        """All words of batch 214 of run 318: the job has two steps.

        The second, a Run without data, reports in its own sideband. Without
        it the shell gives the decoder up and retries 1500 times a second.
        """
        self.boot()
        self.qt.write_mem(frag(CODEC_FRAG), bytes([1, 1]))
        self.qt.write_mem(frag(SB_FRAG) + 960, bytes.fromhex('fe7618f0') + bytes(8))
        self.qt.write_mem(frag(SB_FRAG) + 0x340, b'\xee' * (896 + 8 - 0x340))
        self.submit(214, [0x603e3000, 0x06910006, 0x00002014, 0x120e0c38, 0x1210120f,
                          0x2781e581, SB_FRAG, 0x30004000, 0x2f01c381, SB_FRAG,
                          0x48000800, 0x00080000, 0x6c000000,
                          0x2e81b781, SB_FRAG, 0])
        self.assertEqual(self.status(214), 0)
        self.assertEqual(self.qt.read_mem(frag(SB_FRAG) + 896, 8), bytes(8))
        self.assertEqual(
            struct.unpack('<ii6I4I', self.qt.read_mem(frag(SB_FRAG) + 0x340, 48)),
            (0, 0, 6, 0x3f, 48000, 0, 300000, 0, 800, 4, 200, 256))

    def test_atrac9_decodes_one_frame(self):
        """The words of batch 216 of run 319: one frame.

        A buffer header counts words of two fragments: 1 is 2 KiB of input, 2
        with an empty half is 3 KiB of output (256 samples, 6 channels).
        """
        self.boot()
        self.qt.write_mem(frag(CODEC_FRAG), bytes([1, 1]))
        self.qt.write_mem(frag(SB_FRAG) + 960, bytes.fromhex('fe7618f0') + bytes(8))
        head = [0x603e3000, 0x06910006, 0x00002014, 0x120e0c38, 0x1210120f]
        self.submit(214, head + [0x2781e581, SB_FRAG, 0x30004000, 0x2f01c381, SB_FRAG,
                                 0x48000800, 0x00080000, 0x6c000000,
                                 0x2e81b781, SB_FRAG, 0])
        self.assertEqual(self.status(214), 0)
        superframe, sizes = at9_superframe()
        self.qt.write_mem(frag(0xc3b), superframe)
        self.qt.write_mem(frag(0xc3d), b'\x55' * 0xc00)
        self.submit(216, head + [0x1001ff81, 0x0c3c0c3b, 0x48000800, 0x00180000,
                                 0x6c000c00, 0x1801ff82, 0x0c3e0c3d, 0x00000c3f,
                                 0x2f81ff81, 0x00000c40, 0], cmd_frag=3300)
        self.assertEqual(self.status(216), 0)
        self.assertEqual(self.qt.read_mem(frag(0xc3d), 0xc00), bytes(0xc00))
        self.assertEqual(
            struct.unpack('<iiIIQ6I4I', self.qt.read_mem(frag(0xc40) + 0x3c0, 64)),
            (0, 0, sizes[0], 0xc00, 256, 6, 0x3f, 48000, 0, 300000, 0, 800, 4,
             200, 256))

    def test_3_invalid_settings_fail_the_job(self):
        self.boot()
        res, _ = self.init_batch(settings(fs=44100))
        self.assertLess(res, 0, 'fatal result for an unsupported sample rate')
        self.assertEqual(self.status(208), 0, 'the batch itself executed')

    def test_completed_phase_and_irq_ack(self):
        self.boot()
        # Two separate submissions reuse one ID before bit 16 is acknowledged.
        for n in (1, 2):
            self.submit(0xf2, [0])
            self.assertEqual(self.rd(0xc00), n)
            self.assertEqual(self.rd(0xc04), n)
            self.assertEqual(self.sys_bit(0xf2), n & 1)
            self.assertEqual(self.status(0xf2), 0)
            self.assertEqual(self.rd(0x138c), 1 << 16)
        self.wr(0x138c, 1 << 17)
        self.assertEqual(self.rd(0x138c), 1 << 16)
        self.wr(0x138c, 1 << 16)
        self.assertEqual(self.rd(0x138c), 0)
        self.submit(0xf2, [0])
        self.assertEqual(self.sys_bit(0xf2), 1)
        self.assertEqual(self.rd(0x138c), 1 << 16)

    def test_4_unknown_command_fails_batch(self):
        self.boot()
        self.submit(0xd2, [0x70000000, 0])
        self.assertNotEqual(self.status(0xd2), 0)
        self.assertEqual(self.rd(0xc00), 1)

    def silk_boot(self):
        self.boot()
        self.qt.write_mem(frag(CODEC_FRAG), bytes([17, 1]))

    def silk_control(self, inst=3128, flags=0x6001, payload=None, bid=215):
        """A settings (or reset) job; returns { result, internal result }."""
        body = []
        if flags != 0x2001:
            self.qt.write_mem(frag(SB_FRAG), payload or silk_settings())
            body += sb(False, 0, 76, [SB_FRAG])
        body += [0x30000000 | flags] + sb(True, 896, 904, [SB_FRAG])
        self.qt.write_mem(frag(SB_FRAG) + 896, b'\xee' * 8)
        self.submit(bid, [0x603e3000, 0x06910006] + job(inst, body) + [0])
        self.assertEqual(self.status(bid), 0)
        return struct.unpack('<ii', self.qt.read_mem(frag(SB_FRAG) + 896, 8))

    def silk_encode(self, inst=3128, samples=320, ctl=None, bid=216):
        """libSceOpusSilkEnc's encode job (flags 0x800000000801), after its
        settings job (flags 0x9) in the same batch when a ctl changed them."""
        pcm = b''.join(struct.pack('<h', int(9000 * ((i % 80) - 40) / 40))
                       for i in range(samples))
        self.qt.write_mem(frag(3200), pcm)
        self.qt.write_mem(frag(3202), bytes(1024))
        self.qt.write_mem(frag(SB_FRAG) + 0x100, b'\xee' * SILK_SIDEBAND)
        words = [0x603e3000, 0x06910006]
        if ctl:
            self.qt.write_mem(frag(SB_FRAG), ctl)
            words += job(inst, sb(False, 0, 76, [SB_FRAG]) + [0x30000009] +
                         sb(True, 896, 904, [SB_FRAG]))
        source = data(False, 0, len(pcm), [3200]) if len(pcm) <= FRAG else \
            data(False, 0, len(pcm) - FRAG, [3200, 3201])
        words += job(inst, source +
                     data(True, 0, 1024, [3202]) + [0x48000801, 1 << 20, 0] +
                     sb(True, 0x100, 0x100 + SILK_SIDEBAND, [SB_FRAG]))
        self.submit(bid, words + [0], cmd_frag=3125)
        self.assertEqual(self.status(bid), 0)
        if ctl:
            self.assertEqual(self.qt.read_mem(frag(SB_FRAG) + 896, 8), bytes(8))
        side = self.qt.read_mem(frag(SB_FRAG) + 0x100, SILK_SIDEBAND)
        head = struct.unpack_from('<iiIIQ', side)
        return head, side, self.qt.read_mem(frag(3202), max(head[3], 1))

    def test_silk_initialize_recorded_job(self):
        """Run 310, batch 215: the job's five words and settings as logged."""
        self.silk_boot()
        self.qt.write_mem(frag(0xc3c), silk_settings())
        self.qt.write_mem(frag(0xc3a) + 960, b'\xee' * 8)
        words = [0x20002581, 0x00000c3c, 0x30006001, 0x2f81e381, 0x00000c3a]
        self.submit(215, [0x603e3000, 0x06910006] + job(3128, words) + [0])
        self.assertEqual(self.status(215), 0)
        self.assertEqual(self.qt.read_mem(frag(0xc3a) + 960, 8), bytes(8))

    def test_silk_encodes_a_silk_only_packet(self):
        self.silk_boot()
        self.assertEqual(self.silk_control(), (0, 0))
        head, side, packet = self.silk_encode()
        result, internal, consumed, written, total = head
        self.assertEqual((result, internal, consumed, total), (0, 0, 640, 320))
        self.assertIn(written, (47, 48), 'CBR 19 kbit/s * 20 ms = 47.5 bytes')
        # TOC: configuration 9 = SILK-only wideband 20 ms; mono, one frame.
        self.assertEqual(packet[0], 9 << 3)
        self.assertNotEqual(struct.unpack_from('<I', side, 0x68)[0], 0,
                            'final range')

    def test_silk_ctl_change_and_reset(self):
        self.silk_boot()
        self.assertEqual(self.silk_control(), (0, 0))
        head, _, packet = self.silk_encode()
        self.assertEqual(head[4], 320)
        # A ctl (32 kbit/s, 40 ms frames) reaches the same encoder.  (A live
        # encoder's bandwidth change is not instant: libopus takes about 5 s of
        # audio from wideband to narrowband, so it is checked at create.)
        head, _, packet = self.silk_encode(
            samples=640, ctl=silk_settings(bitrate=32000, frame=640), bid=217)
        self.assertEqual((head[0], head[2], head[3], head[4]),
                         (0, 1280, 160, 960))
        self.assertEqual(packet[0] >> 3, 10, 'SILK-only wideband 40 ms')
        self.assertEqual(self.silk_control(flags=0x2001, bid=218), (0, 0))
        head, _, _ = self.silk_encode(samples=640, bid=219)
        self.assertEqual((head[0], head[4]), (0, 640), 'reset clears the total')

    def test_silk_instances_are_separate(self):
        self.silk_boot()
        self.assertEqual(self.silk_control(inst=3130), (0, 0))
        self.assertEqual(self.silk_control(inst=3132, bid=214,
                                           payload=silk_settings(
                                               fs=48000, frame=960)), (0, 0))
        self.assertEqual(self.silk_encode(inst=3130)[0][4], 320)
        self.assertEqual(self.silk_encode(inst=3130, bid=217)[0][4], 640)
        head, _, _ = self.silk_encode(inst=3132, samples=960, bid=218)
        self.assertEqual((head[0], head[2], head[4]), (0, 1920, 960))
        self.assertEqual(self.silk_control(inst=3134, bid=213,
                                           payload=silk_settings(
                                               bandwidth=1101)), (0, 0))
        head, _, packet = self.silk_encode(inst=3134, bid=219)
        self.assertEqual((head[0], head[4]), (0, 320))
        self.assertEqual(packet[0] >> 3, 1, 'SILK-only narrowband 20 ms')

    def test_silk_errors_are_not_success(self):
        self.silk_boot()
        head, _, _ = self.silk_encode()
        self.assertEqual(head[0] & 0xffffffff, 0x80000001, 'not initialized')
        self.assertEqual(head[3], 0)
        for bid, bad in enumerate((silk_settings(application=2051),
                                   silk_settings(force_mode=1002),
                                   silk_settings(fs=44100),
                                   silk_settings(channels=3),
                                   silk_settings(frame=80)), 208):
            self.assertLess(self.silk_control(payload=bad, bid=bid)[0], 0)
        self.assertEqual(self.silk_control(), (0, 0))
        head, _, _ = self.silk_encode(samples=100, bid=219)
        self.assertEqual((head[0], head[2], head[3]), (8, 0, 0), 'partial input')

    def test_ac3_and_dts_stay_refused_and_hold_no_state(self):
        """Run 310, batches 212 and 213: audiod's AC-3 and DTS encoders."""
        self.boot()
        for bid, codec, words, settings_frag, payload in (
                (212, 7, [0x2781f181, 0x00000c33, 0x30006001, 0x2f01c381,
                          0x00000c33], 0xc33,
                 (6, 48000, 640000, 2, 0, 1, 1, 0, 0)),
                (213, 10, [0x2781e781, 0x00000c32, 0x30006001, 0x2f01c381,
                           0x00000c32], 0xc32, (6, 48000, 2, 0))):
            self.qt.write_mem(frag(CODEC_FRAG), bytes([codec, 1]))
            self.qt.write_mem(frag(settings_frag) + 960,
                              struct.pack('<%dI' % len(payload), *payload))
            self.qt.write_mem(frag(settings_frag) + 896, b'\xee' * 8)
            self.submit(bid, [0x603e3000, 0x06910006] + job(3127, words) + [0])
            self.assertEqual(self.status(bid), 0, 'the batch itself executed')
            self.assertEqual(
                struct.unpack('<II', self.qt.read_mem(
                    frag(settings_frag) + 896, 8)), (0x80000080, 0))
        self.qmp.cmd('stop')
        with tempfile.TemporaryDirectory() as scratch:
            stream = savestate.save_stream(self.qmp, Path(scratch) / 's.mig', 30)
            self.assertGreater(stream['bytes'], 0)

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
