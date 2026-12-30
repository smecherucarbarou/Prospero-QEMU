# SPDX-License-Identifier: MIT
"""The AC-3 encoder of hw/i386/prospero/ac3_enc.c, on its own.

The module is compiled here into a DLL. Frame headers, lengths and CRCs are
checked directly; what the frames say is checked by decoding them with the
installed ffmpeg, and those checks are skipped when there is none.
"""
from __future__ import annotations

import ctypes
import math
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from array import array
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "prospero/qemu/tree/hw/i386/prospero/ac3_enc.c"
CC = Path(r"C:\msys64\ucrt64\bin\cc.exe")
FFMPEG = shutil.which("ffmpeg")

RATES = (48000, 44100, 32000)
KBPS = (32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
        192, 224, 256, 320, 384, 448, 512, 576, 640)
FRONT = {1: 1, 2: 2, 3: 3, 4: 2, 5: 3, 6: 2, 7: 3}
FULL = {1: 1, 2: 2, 3: 3, 4: 3, 5: 4, 6: 4, 7: 5}   # full bandwidth channels
SAMPLES = 1536
DELAY = 256
MAX_FRAME = 3840

ERR_SAMPLE_RATE, ERR_BITRATE, ERR_ACMOD, ERR_LFE = -1, -2, -3, -4
ERR_ARGUMENT, ERR_BUFFER = -5, -7


def build(directory: Path) -> ctypes.CDLL:
    library = directory / "ac3_enc.dll"
    environment = dict(os.environ)
    environment["PATH"] = str(CC.parent) + os.pathsep + environment["PATH"]
    subprocess.run(
        [str(CC), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
         "-Wshadow", "-Wmissing-prototypes", "-shared", "-static-libgcc",
         str(SOURCE), "-o", str(library), "-lm"],
        check=True, env=environment)
    lib = ctypes.CDLL(str(library))
    lib.ac3_enc_new.restype = ctypes.c_void_p
    lib.ac3_enc_new.argtypes = ([ctypes.c_int] * 4
                                + [ctypes.POINTER(ctypes.c_int)])
    lib.ac3_enc_frame.restype = ctypes.c_int
    lib.ac3_enc_frame.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_void_p, ctypes.c_size_t]
    lib.ac3_enc_channels.argtypes = [ctypes.c_void_p]
    lib.ac3_enc_free.argtypes = [ctypes.c_void_p]
    lib.ac3_enc_free.restype = None
    return lib


def _crc_of_byte(byte: int) -> int:
    crc = byte << 8
    for _ in range(8):
        crc = ((crc << 1) ^ (0x8005 if crc & 0x8000 else 0)) & 0xFFFF
    return crc


CRC_TABLE = [_crc_of_byte(byte) for byte in range(256)]


def crc16(data: bytes) -> int:
    """A/52 7.10.1: x^16 + x^15 + x^2 + 1."""
    crc = 0
    for byte in data:
        crc = ((crc << 8) & 0xFFFF) ^ CRC_TABLE[(crc >> 8) ^ byte]
    return crc


def silence(channels: int, count: int) -> list[list[float]]:
    return [[0.0] * count for _ in range(channels)]


def tone(frequency: float, level: float, rate: int, count: int) -> list[float]:
    step = 2 * math.pi * frequency / rate
    return [level * math.sin(step * n) for n in range(count)]


def noise(level: float, count: int, seed: int) -> list[float]:
    source = random.Random(seed)
    return [source.uniform(-level, level) for _ in range(count)]


def power(signal) -> float:
    return sum(v * v for v in signal) / max(len(signal), 1)


def decibels(ratio: float) -> float:
    return 10 * math.log10(ratio) if ratio > 0 else -999.0


def snr(source: list[float], decoded: list[float],
        start: int = SAMPLES) -> float:
    """Signal to error ratio, the decoder's 256 sample delay taken out."""
    wanted = source[start:len(source) - DELAY]
    got = decoded[start + DELAY:len(source)]
    error = power([a - b for a, b in zip(wanted, got)])
    return decibels(power(wanted) / error) if error else 999.0


class Ac3EncoderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        cls.lib = build(Path(cls.directory.name))

    @classmethod
    def tearDownClass(cls):
        handle = cls.lib._handle
        del cls.lib
        import _ctypes
        _ctypes.FreeLibrary(handle)
        cls.directory.cleanup()

    def new(self, rate, bitrate, acmod, lfe):
        error = ctypes.c_int(99)
        encoder = self.lib.ac3_enc_new(rate, bitrate, acmod, lfe,
                                       ctypes.byref(error))
        return encoder, error.value

    def encode(self, rate, kbps, acmod, lfe, planes) -> list[bytes]:
        """planes: one list per channel in WAV order, whole frames long."""
        encoder, error = self.new(rate, kbps * 1000, acmod, lfe)
        self.assertEqual(error, 0)
        self.addCleanup(self.lib.ac3_enc_free, encoder)
        channels = self.lib.ac3_enc_channels(encoder)
        self.assertEqual(channels, FULL[acmod] + lfe)
        self.assertEqual(len(planes), channels)
        pcm = array("f", [0.0]) * (len(planes[0]) * channels)
        for ch, plane in enumerate(planes):
            pcm[ch::channels] = array("f", plane)
        address, _ = pcm.buffer_info()
        buffer = ctypes.create_string_buffer(b"\xa5" * (MAX_FRAME + 16))
        frames = []
        for start in range(0, len(planes[0]), SAMPLES):
            size = self.lib.ac3_enc_frame(
                encoder, address + start * channels * 4, buffer, MAX_FRAME)
            self.assertGreater(size, 0)
            self.assertEqual(buffer.raw[MAX_FRAME:MAX_FRAME + 16], b"\xa5" * 16)
            frames.append(buffer.raw[:size])
        return frames

    def check_frames(self, frames, rate, kbps):
        code = KBPS.index(kbps)
        for frame in frames:
            words = len(frame) // 2
            self.assertEqual(frame[:2], b"\x0b\x77")
            self.assertEqual(frame[4] >> 6, RATES.index(rate))
            self.assertEqual((frame[4] & 63) >> 1, code)
            self.assertEqual(words, kbps * 96000 // rate + (frame[4] & 1))
            five_eighths = ((words >> 1) + (words >> 3)) * 2
            self.assertEqual(crc16(frame[2:five_eighths]), 0, "crc1")
            self.assertEqual(crc16(frame[2:]), 0, "crc2")
        # 44.1 kHz pads so that the mean rate is the nominal one.
        total = sum(len(frame) // 2 for frame in frames)
        self.assertLess(abs(total - len(frames) * kbps * 96000 / rate), 1)

    def decode(self, frames, channels) -> list[list[float]]:
        result = subprocess.run(
            [FFMPEG, "-v", "error", "-xerror",
             "-err_detect", "crccheck+bitstream+buffer+explode",
             "-f", "ac3", "-i", "pipe:0",
             "-f", "f32le", "-c:a", "pcm_f32le", "pipe:1"],
            input=b"".join(frames), capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stderr.decode(), "")
        pcm = array("f", result.stdout)
        self.assertEqual(len(pcm), len(frames) * SAMPLES * channels)
        return [list(pcm[ch::channels]) for ch in range(channels)]

    def need_ffmpeg(self):
        if not FFMPEG:
            self.skipTest("no ffmpeg to decode with")

    def test_rejects_unsupported_settings(self):
        good = (48000, 192000, 2, 0)
        for position, values, reason in (
                (0, (0, 22050, 24000, 96000, -48000), ERR_SAMPLE_RATE),
                (1, (0, 31999, 33000, 100000, 768000, -32000), ERR_BITRATE),
                (2, (0, 8, -1), ERR_ACMOD),
                (3, (2, -1), ERR_LFE)):
            for value in values:
                setting = list(good)
                setting[position] = value
                with self.subTest(setting=setting):
                    self.assertEqual(self.new(*setting), (None, reason))
        self.assertIsNone(self.lib.ac3_enc_new(0, 0, 0, 0, None))

    def test_refused_frame_consumes_nothing(self):
        pcm = array("f", noise(0.5, SAMPLES * 2, 1))
        address, _ = pcm.buffer_info()
        buffer = ctypes.create_string_buffer(MAX_FRAME)
        output = []
        for refuse in (False, True):
            encoder, _ = self.new(44100, 32000, 2, 0)
            self.addCleanup(self.lib.ac3_enc_free, encoder)
            frames = []
            for _ in range(4):
                if refuse:
                    for size in (0, 137):
                        self.assertEqual(self.lib.ac3_enc_frame(
                            encoder, address, buffer, size), ERR_BUFFER)
                    self.assertEqual(self.lib.ac3_enc_frame(
                        encoder, None, buffer, MAX_FRAME), ERR_ARGUMENT)
                size = self.lib.ac3_enc_frame(encoder, address, buffer,
                                              MAX_FRAME)
                frames.append(buffer.raw[:size])
            output.append(frames)
        self.assertEqual(output[0], output[1])
        self.assertEqual(self.lib.ac3_enc_frame(None, address, buffer,
                                                MAX_FRAME), ERR_ARGUMENT)

    def hard_signal(self, channels: int) -> list[list[float]]:
        """Silence, full scale noise, impulses, full scale squares, DC."""
        planes = []
        for ch in range(channels):
            plane = [0.0] * SAMPLES
            plane += noise(1.0, SAMPLES, ch)
            impulses = [0.0] * SAMPLES
            impulses[ch * 97 % SAMPLES] = 1.0
            impulses[700 + ch] = -1.0
            plane += impulses
            period = 2 + 3 * ch
            plane += [1.0 if n // period % 2 else -1.0 for n in range(SAMPLES)]
            plane += [1.0 if ch % 2 else -1.0] * SAMPLES
            # Out of range and not a number: clipped, not overflowed.
            plane += [1e30, -1e30, float("nan"), float("inf")] * (SAMPLES // 4)
            planes.append(plane)
        return planes

    def test_every_setting_makes_legal_frames(self):
        streams = []
        signals = {n: self.hard_signal(n) for n in range(1, 7)}
        for rate in RATES:
            for kbps in KBPS:
                for acmod in FRONT:
                    for lfe in (0, 1):
                        channels = FULL[acmod] + lfe
                        frames = self.encode(rate, kbps, acmod, lfe,
                                             signals[channels])
                        streams.append(((rate, kbps, acmod, lfe), frames))
        for (rate, kbps, _, _), frames in streams:
            self.check_frames(frames, rate, kbps)
        if not FFMPEG:
            return

        def decoded(item):
            setting, frames = item
            with self.subTest(setting=setting):
                self.decode(frames, FULL[setting[2]] + setting[3])

        with ThreadPoolExecutor(os.cpu_count()) as pool:
            list(pool.map(decoded, streams))

    def test_hard_signals_stay_in_bounds(self):
        self.need_ffmpeg()
        planes = self.hard_signal(6)
        for kbps in (192, 448, 640):
            with self.subTest(kbps=kbps):
                out = self.decode(self.encode(48000, kbps, 7, 1, planes), 6)
                for plane in out:
                    # The first frame was silence, up to the decoder's delay.
                    self.assertLess(max(map(abs, plane[:SAMPLES])), 1e-4)
                    self.assertLess(max(map(abs, plane)), 2.0)

    def test_each_channel_comes_back_in_its_place(self):
        """A 1 kHz tone (60 Hz for LFE) in one channel at a time."""
        self.need_ffmpeg()
        count = 8 * SAMPLES
        for rate in RATES:
            for acmod in FRONT:
                channels = FULL[acmod] + 1
                for active in range(channels):
                    frequency = 60 if active == FRONT[acmod] else 1000
                    planes = silence(channels, count)
                    planes[active] = tone(frequency, 0.5, rate, count)
                    with self.subTest(rate=rate, acmod=acmod, channel=active):
                        out = self.decode(self.encode(
                            rate, 448, acmod, 1, planes), channels)
                        for ch, plane in enumerate(out):
                            level = decibels(power(plane[SAMPLES * 2:]) / 0.125)
                            if ch == active:
                                self.assertAlmostEqual(level, 0, delta=0.3)
                            else:
                                self.assertLess(level, -80)

    def test_mixed_tones_keep_their_levels(self):
        self.need_ffmpeg()
        count = 16 * SAMPLES
        rate = 48000
        parts = [((440, 0.3), (3000, 0.2), (9000, 0.1)),
                 ((550, 0.3), (2500, 0.2), (11000, 0.1)),
                 ((700, 0.4), (5000, 0.2), (13000, 0.05)),
                 ((40, 0.5), (90, 0.2)),
                 ((330, 0.2), (4200, 0.2), (7000, 0.2)),
                 ((1200, 0.5), (6000, 0.1), (15000, 0.05))]
        planes = []
        for part in parts:
            waves = [tone(f, a, rate, count) for f, a in part]
            planes.append([sum(v) for v in zip(*waves)])
        out = self.decode(self.encode(rate, 640, 7, 1, planes), 6)
        for ch, part in enumerate(parts):
            got = out[ch][SAMPLES + DELAY:count]
            for frequency, amplitude in part:
                # Correlate against the tone the input had at that instant.
                sine = tone(frequency, 1.0, rate, count)[SAMPLES:count - DELAY]
                found = 2 * sum(a * b for a, b in zip(got, sine)) / len(got)
                with self.subTest(channel=ch, frequency=frequency):
                    self.assertAlmostEqual(
                        20 * math.log10(found / amplitude), 0, delta=0.3)
            with self.subTest(channel=ch):
                self.assertGreater(snr(planes[ch], out[ch]), 30)

    def test_tone_signal_to_noise(self):
        self.need_ffmpeg()
        count = 32 * SAMPLES
        rate = 48000
        # The tones measure 75 (LFE, with 7 coefficients) to 90 dB.
        floor = 70
        for name, kbps, acmod, lfe in (
                ("5.1 at 448 kbit/s", 448, 7, 1),
                ("stereo at 192 kbit/s", 192, 2, 0),
                ("5.1 at 640 kbit/s", 640, 7, 1)):
            channels = FULL[acmod] + lfe
            planes = [tone(60 if lfe and ch == 3 else 1000, 0.5, rate, count)
                      for ch in range(channels)]
            out = self.decode(self.encode(rate, kbps, acmod, lfe, planes),
                              channels)
            ratios = [snr(planes[ch], out[ch]) for ch in range(channels)]
            sys.stderr.write("\n  SNR of a tone, %s: %s dB" % (
                name, " ".join("%.1f" % r for r in ratios)))
            with self.subTest(name):
                self.assertGreater(min(ratios), floor)

    def test_attacks_switch_to_short_blocks(self):
        """A burst that starts in silence: blksw set, and the sound right."""
        count = 8 * SAMPLES
        rate = 48000
        burst = [0.0] * count
        # One burst at the start of block 0 of every other frame.
        for start in range(SAMPLES, count, 2 * SAMPLES):
            burst[start:start + 900] = tone(11000, 0.6, rate, 900)
        for acmod, nfchans, blksw_at in ((1, 1, 40 + 5 + 3 + 3 + 14),
                                         (2, 2, 40 + 5 + 3 + 3 + 2 + 14)):
            frames = self.encode(rate, 384, acmod, 0, [burst] * nfchans)
            self.check_frames(frames, rate, 384)
            for number, frame in enumerate(frames):
                bits = int.from_bytes(frame, "big")
                shift = len(frame) * 8 - blksw_at - nfchans
                flags = (bits >> shift) & ((1 << nfchans) - 1)
                self.assertEqual(flags, (1 << nfchans) - 1 if number % 2 else 0,
                                 "block 0 of frame %d" % number)
            if FFMPEG:
                out = self.decode(frames, nfchans)
                for plane in out:
                    # A wrong short transform or window would not survive this.
                    self.assertGreater(snr(burst, plane), 30)

    def test_stereo_rematrixing_keeps_both_channels(self):
        self.need_ffmpeg()
        count = 16 * SAMPLES
        rate = 48000
        low = tone(1800, 0.3, rate, count)
        high = tone(8000, 0.2, rate, count)
        both = [a + b for a, b in zip(low, high)]
        side = tone(2900, 0.05, rate, count)
        for name, left, right in (
                ("same", both, both),
                ("opposed", both, [-v for v in both]),
                ("near", [a + b for a, b in zip(both, side)],
                 [a - b for a, b in zip(both, side)])):
            out = self.decode(self.encode(rate, 192, 2, 0, [left, right]), 2)
            with self.subTest(name):
                self.assertGreater(snr(left, out[0]), 35)
                self.assertGreater(snr(right, out[1]), 35)

    def test_time_per_frame(self):
        rate, count = 48000, 64
        planes = [[0.3 * math.sin(n * 0.01 * (ch + 1)) + v for n, v in
                   enumerate(noise(0.2, count * SAMPLES, ch))]
                  for ch in range(6)]
        encoder, _ = self.new(rate, 640000, 7, 1)
        self.addCleanup(self.lib.ac3_enc_free, encoder)
        pcm = array("f", [0.0]) * (count * SAMPLES * 6)
        for ch, plane in enumerate(planes):
            pcm[ch::6] = array("f", plane)
        address, _ = pcm.buffer_info()
        buffer = ctypes.create_string_buffer(MAX_FRAME)
        best = math.inf
        for _ in range(3):
            began = time.perf_counter()
            for frame in range(count):
                self.lib.ac3_enc_frame(encoder, address + frame * SAMPLES * 24,
                                       buffer, MAX_FRAME)
            best = min(best, (time.perf_counter() - began) / count)
        sys.stderr.write("\n  time per 5.1 frame: %.3f ms of the 32 ms it "
                         "lasts" % (best * 1000))
        # The aim is below 1 ms; the bound leaves room for a loaded host.
        self.assertLess(best, 0.008)


if __name__ == "__main__":
    unittest.main()
