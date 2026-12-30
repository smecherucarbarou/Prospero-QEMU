# SPDX-License-Identifier: MIT
"""The DTS core encoder (dts_enc.c), with FFmpeg as an independent decoder.

The module is compiled on its own with the UCRT64 gcc and driven through
ctypes. What a decoder would hear is measured only when ffmpeg is installed;
`-v` prints the signal-to-noise ratios and the time per frame.
"""
import array
import ctypes
import itertools
import math
import os
from pathlib import Path
import random
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import unittest

SOURCE = (Path(__file__).resolve().parents[1] /
          'qemu/tree/hw/i386/prospero/dts_enc.c')
CC = Path(r'C:\msys64\ucrt64\bin\cc.exe')
FFMPEG = shutil.which('ffmpeg')

SAMPLES, DELAY, MAX_FRAME = 512, 480, 3016
RATES = (48000, 44100, 32000)
BITRATES = (768000, 1509000)
LAYOUTS = (2, 6)                        # L R, and L R C LFE Ls Rs
LFE = 3
SFREQ = {32000: 3, 44100: 8, 48000: 13}
RATE_CODE = {768000: 15, 1509000: 24}
# per input channel: tone frequency and amplitude
TONES = ((440, 12000), (997, 9000), (2503, 7000), (60, 10000), (5009, 5000),
         (9001, 3000))
# white noise in every full channel, the hardest thing to code: SNR floor, dB
NOISE_FLOOR = {(768000, 2): 34, (1509000, 2): 70,
               (768000, 6): 5, (1509000, 6): 23}


def frame_bytes(rate, bitrate):
    nominal = 1509750 if bitrate == 1509000 else bitrate
    return nominal * SAMPLES // 8 // rate & ~3


def pcm_of(channels, frames, value):
    """Interleaved s16; value(channel, t) is clipped."""
    return array.array('h', (max(-32768, min(32767, round(value(c, t))))
                             for t in range(frames * SAMPLES)
                             for c in range(channels)))


def tone(rate, c, t):
    freq, amp = TONES[c]
    return amp * math.sin(2 * math.pi * freq * t / rate)


def fit(pcm, decoded, channels, c, delay, start, end):
    """Gain and SNR (dB) of channel c of the output against the input."""
    ref = [pcm[(t - delay) * channels + c] / 32768 for t in range(start, end)]
    out = decoded[start * channels + c:end * channels:channels]
    power = math.fsum(r * r for r in ref)
    gain = math.fsum(r * o for r, o in zip(ref, out)) / power
    error = math.fsum((o - gain * r) ** 2 for r, o in zip(ref, out))
    return gain, 10 * math.log10(gain * gain * power / (error + 1e-30))


class TestDtsEncoder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        library = Path(cls.scratch.name) / 'dts_enc.dll'
        env = dict(os.environ,
                   PATH=f'{CC.parent}{os.pathsep}{os.environ["PATH"]}')
        built = subprocess.run(
            [str(CC), '-shared', '-static-libgcc', '-std=gnu11', '-O2',
             '-Wall', '-Wextra', '-Werror', '-Wshadow', '-Wvla', '-Wundef',
             '-Wmissing-prototypes', '-Wstrict-prototypes',
             '-Wredundant-decls', '-Wwrite-strings',
             '-o', str(library), str(SOURCE), '-lm'],
            env=env, capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stderr)
        lib = cls.lib = ctypes.CDLL(str(library))
        settings = [ctypes.c_int] * 4
        lib.dts_enc_check.argtypes = settings
        lib.dts_enc_new.argtypes = settings
        lib.dts_enc_new.restype = ctypes.c_void_p
        lib.dts_enc_frame.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                      ctypes.c_void_p, ctypes.c_size_t]
        lib.dts_enc_free.argtypes = [ctypes.c_void_p]
        lib.dts_enc_free.restype = None

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def new(self, rate, bitrate, channels):
        enc = self.lib.dts_enc_new(rate, bitrate, channels, int(channels == 6))
        self.assertTrue(enc)
        self.addCleanup(self.lib.dts_enc_free, enc)
        return enc

    def frame(self, enc, pcm, channels, n, size):
        """One frame into exactly `size` bytes, with a guard after them."""
        out = ctypes.create_string_buffer(size + 64)
        block = pcm[n * SAMPLES * channels:(n + 1) * SAMPLES * channels]
        got = self.lib.dts_enc_frame(enc, block.tobytes(), out, size)
        self.assertEqual(got, size)
        self.assertEqual(out.raw[size:], bytes(64), 'wrote past the frame')
        return out.raw[:size]

    def encode(self, rate, bitrate, channels, pcm):
        enc = self.new(rate, bitrate, channels)
        size = frame_bytes(rate, bitrate)
        return b''.join(
            self.frame(enc, pcm, channels, n, size)
            for n in range(len(pcm) // SAMPLES // channels))

    def decode(self, data, channels, frames):
        run = subprocess.run(
            [FFMPEG, '-v', 'error', '-err_detect', 'crccheck+bitstream',
             '-xerror', '-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1'],
            input=data, capture_output=True, timeout=60)
        self.assertEqual((run.returncode, run.stderr), (0, b''))
        out = array.array('f', run.stdout)
        self.assertEqual(len(out), frames * SAMPLES * channels,
                         'the decoder dropped frames or changed the layout')
        return out

    def test_unsupported_settings_are_refused(self):
        ok = (48000, 768000, 6, 1)
        self.assertEqual(self.lib.dts_enc_check(*ok), 0)
        for bitrate in (1509000, 1509750, 1536000):
            self.assertEqual(self.lib.dts_enc_check(48000, bitrate, 2, 0), 0)
        for bad, error in (((96000, 768000, 6, 1), -1),
                           ((0, 768000, 6, 1), -1),
                           ((48000, 640000, 6, 1), -2),
                           ((48000, 0, 6, 1), -2),
                           ((48000, 768000, 1, 0), -3),
                           ((48000, 768000, 8, 1), -3),
                           ((48000, 768000, 6, 0), -4),
                           ((48000, 768000, 2, 1), -4)):
            with self.subTest(settings=bad):
                self.assertEqual(self.lib.dts_enc_check(*bad), error)
                self.assertFalse(self.lib.dts_enc_new(*bad))
        enc = self.new(48000, 768000, 2)
        pcm, out = bytes(SAMPLES * 4), ctypes.create_string_buffer(MAX_FRAME)
        self.assertEqual(self.lib.dts_enc_frame(enc, pcm, out, 1023), -6)
        self.assertEqual(self.lib.dts_enc_frame(enc, None, out, 1024), -5)
        self.assertEqual(self.lib.dts_enc_frame(enc, pcm, None, 1024), -5)
        self.assertEqual(self.lib.dts_enc_frame(None, pcm, out, 1024), -5)

    def test_frame_header(self):
        for rate, bitrate, channels in itertools.product(RATES, BITRATES,
                                                         LAYOUTS):
            with self.subTest(rate=rate, bitrate=bitrate, channels=channels):
                data = self.encode(rate, bitrate, channels,
                                   pcm_of(channels, 1,
                                          lambda c, t: tone(rate, c, t)))
                size = frame_bytes(rate, bitrate)
                self.assertEqual(len(data), size)
                self.assertLessEqual(size, MAX_FRAME)
                bits = f'{int.from_bytes(data[:16], "big"):0128b}'

                def field(at, n):
                    return int(bits[at:at + n], 2)

                self.assertEqual(field(0, 32), 0x7ffe8001)
                self.assertEqual(field(39, 7), 15, 'NBLKS')
                self.assertEqual(field(46, 14), size - 1, 'FSIZE')
                self.assertEqual(field(60, 6), 9 if channels == 6 else 2)
                self.assertEqual(field(66, 4), SFREQ[rate])
                self.assertEqual(field(70, 5), RATE_CODE[bitrate])
                self.assertEqual(field(85, 2), 2 if channels == 6 else 0)

    def test_encoders_share_no_state(self):
        rng = random.Random(5)
        pcm = pcm_of(6, 4, lambda c, t: rng.uniform(-9000, 9000))
        other = pcm_of(2, 4, lambda c, t: tone(32000, c, t))
        alone = self.encode(48000, 768000, 6, pcm)
        a, b = self.new(48000, 768000, 6), self.new(32000, 1509000, 2)
        together = b''
        for n in range(4):
            together += self.frame(a, pcm, 6, n, 1024)
            self.frame(b, other, 2, n, 3016)
        self.assertEqual(together, alone)

    @unittest.skipUnless(FFMPEG, 'ffmpeg is not installed')
    def test_tones_come_back_at_level_delay_and_channel(self):
        frames, onset = 24, 1500
        for rate, bitrate, channels in itertools.product(RATES, BITRATES,
                                                         LAYOUTS):
            with self.subTest(rate=rate, bitrate=bitrate, channels=channels):
                pcm = pcm_of(channels, frames, lambda c, t:
                             tone(rate, c, t) if t >= onset else 0)
                out = self.decode(self.encode(rate, bitrate, channels, pcm),
                                  channels, frames)
                steady = (onset + 2000, frames * SAMPLES)
                report = []
                for c in range(channels):
                    lfe = channels == 6 and c == LFE
                    gain, snr = fit(pcm, out, channels, c, DELAY, *steady)
                    report.append(f'{TONES[c][0]} Hz {snr:.0f} dB '
                                  f'x{gain:.3f}')
                    # within 0.1 dB; the LFE filters are level within 1 dB
                    self.assertAlmostEqual(20 * math.log10(gain), 0,
                                           delta=1.0 if lfe else 0.1,
                                           msg=f'channel {c} level')
                    floor = 48 if lfe else 50 if bitrate == 768000 else 70
                    self.assertGreater(snr, floor, f'channel {c}')
                    # one sample off would cost any tone its floor
                    for off in (DELAY - 1, DELAY + 1):
                        self.assertGreater(
                            snr, fit(pcm, out, channels, c, off, *steady)[1],
                            f'channel {c} delay')
                    # nothing but the filter's pre-echo before the onset
                    early = out[c:(onset + DELAY - 600) * channels:channels]
                    self.assertLess(max(map(abs, early)), 1e-4)
                if sys.flags.verbose or '-v' in sys.argv:
                    print(f'\n  {rate} Hz {bitrate} {channels} ch: ' +
                          ', '.join(report), end='', file=sys.stderr)

    @unittest.skipUnless(FFMPEG, 'ffmpeg is not installed')
    def test_noise_keeps_its_snr_floor(self):
        frames = 16
        for bitrate, channels in itertools.product(BITRATES, LAYOUTS):
            with self.subTest(bitrate=bitrate, channels=channels):
                rng = random.Random(3)
                pcm = pcm_of(channels, frames,
                             lambda c, t: rng.uniform(-8000, 8000))
                out = self.decode(self.encode(48000, bitrate, channels, pcm),
                                  channels, frames)
                worst = min(
                    fit(pcm, out, channels, c, DELAY, 1024,
                        frames * SAMPLES)[1]
                    for c in range(channels) if channels == 2 or c != LFE)
                if sys.flags.verbose or '-v' in sys.argv:
                    print(f'\n  noise {bitrate} {channels} ch: {worst:.1f} dB',
                          end='', file=sys.stderr)
                self.assertGreater(worst, NOISE_FLOOR[bitrate, channels])

    def test_extremes_never_overflow_a_frame(self):
        frames = 6
        rng = random.Random(11)
        signals = {
            'silence': lambda c, t: 0,
            'full-scale DC': lambda c, t: -32768,
            'full-scale square': lambda c, t: 32767 if t // 37 & 1 else -32768,
            'full-scale Nyquist': lambda c, t: 32767 if t & 1 else -32768,
            'full-scale noise': lambda c, t: rng.choice((-32768, 32767)),
            'white noise': lambda c, t: rng.uniform(-32768, 32767),
            'impulse': lambda c, t: 32767 if t == 700 else 0,
            'one step': lambda c, t: rng.choice((-1, 0, 1)),
        }
        # the smallest and the largest frames, and the usual ones
        settings = ((48000, 768000), (32000, 1509000), (48000, 1509000))
        for name, value in signals.items():
            for (rate, bitrate), channels in itertools.product(settings,
                                                               LAYOUTS):
                with self.subTest(signal=name, rate=rate, bitrate=bitrate,
                                  channels=channels):
                    pcm = pcm_of(channels, frames, value)
                    data = self.encode(rate, bitrate, channels, pcm)
                    if not FFMPEG:
                        continue
                    out = self.decode(data, channels, frames)
                    if name == 'silence':
                        self.assertEqual(max(map(abs, out)), 0)

    def test_time_per_frame(self):
        frames = 200
        rng = random.Random(7)
        pcm = pcm_of(6, frames, lambda c, t: rng.uniform(-20000, 20000))
        for bitrate in BITRATES:
            enc = self.new(48000, bitrate, 6)
            size = frame_bytes(48000, bitrate)
            took = []
            for n in range(frames):
                start = time.perf_counter()
                self.frame(enc, pcm, 6, n, size)
                took.append(time.perf_counter() - start)
            took.sort()
            print(f'\n  5.1 noise at {bitrate}: median '
                  f'{1000 * statistics.median(took):.3f} ms a frame '
                  f'(of 10.7)', end='', file=sys.stderr)
            # the fastest tenth: a busy machine does not slow those
            self.assertLess(took[frames // 10], 0.001)


if __name__ == '__main__':
    unittest.main()
