# SPDX-License-Identifier: MIT
"""Compute passes that sample what the previous one stored (a blur pyramid).

The "Powering off" screen runs such a chain every frame. The host GPU keeps the
stored images: nothing is written back between the passes, and guest memory
gets an image when something reads it (the CP, or the CPU after a fence) or
when another view of the memory is needed. A guest write is kept.

qtest reads of guest RAM bypass the GPU model, so they show what really was
written; the log counts the write-backs.
"""
from array import array
from collections import Counter
import os
from pathlib import Path
import random
import re
import struct
import tempfile
import time
import unittest
from unittest.mock import patch

from prospero.render_capture import untile_sw27
from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_cs_image_store as store
from prospero.tests import test_gpu_delay_sled as sled

pkt3 = base.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'
RGBA8, R11G11B10F = store.RGBA8, store.R11G11B10F

CODE_DOWN, CODE_COPY, CODE_DELAY, PS_TEXTURE = 0x10400, 0x10500, 0x10800, 0x3300

# texel (x, y) of the source into texel (x, y): test_gpu_cs_image_store's copy
COPY = store.COPY
# texel (2x, 2y) of the source into texel (x, y)
DOWN = COPY[:4] + [0x4a0c0904,          # v_add_nc_u32 v6, v4, v4
                   0x4a0e0b05,          # v_add_nc_u32 v7, v5, v5
                   0xf0000f08, 0x00020006] + COPY[6:]      # image_load at v[6:7]
# the texel under the pixel, from the image in s0-s7
TEXTURE_SHADER = [
    0x7e040f00,                         # v_cvt_u32_f32 v2, v0 (POS_X)
    0x7e060f01,                         # v_cvt_u32_f32 v3, v1 (POS_Y)
    0xf0000f08, 0x00000402,             # image_load v[4:7], v[2:3], s[0:7]
    0xbf8c3f70,                         # s_waitcnt
    0xf800080f, 0x07060504,             # exp mrt0 v4 v5 v6 v7
    0xbf810000]

# Offsets in the VMID 2 window: a 512x256 source and the chain's images.
S, A, B, C, D = 0x40000, 0xc0000, 0xe0000, 0xf0000, 0x180000
A8, B8, D8 = 0x80000, 0xc0000, 0x100000
S8 = 0x100000
TARGET, TARGET_COPY = base.TARGET, base.TARGET_COPY        # 256x256
PEEK, OTHER, SOURCE2 = 0x1a0000, 0x1c0000, 0x1e0000
FILL = 0x55555555
# s[0:3] to s[4:7], s8 TGID_X: one dword for each of 64 threads
CODE_RAW, RAW_COPY = 0x10a00, [
    0x8f098608, 0x4a020009, 0xe0302000, 0x80000201, 0xe0702000, 0x80010201, 0xbf810000]
CODE_SLICES, SLICE_SOURCES, SLICES, SLICE_COPIES = 0x10c00, 0x40000, 0x80000, 0xc0000

WRITE_BACK = re.compile(r'prospero-vk: (?:shader stored \d+ texels of a (\d+x\d+) image|'
                        r'image 0x[0-9a-f]+ (\d+x\d+) format \d+ mode \d+ stored from the host)')


def ufloat(value, mantissa):
    """An unsigned float with 5 exponent bits; `value` must be exact in it."""
    if not value:
        return 0
    exp = 15
    while value < 1:
        value, exp = value * 2, exp - 1
    return exp << mantissa | int((value - 1) * (1 << mantissa))


# 10_11_11_FLOAT texels whose UNORM8 conversion has no rounding tie.
LEVELS = (0.0, 0.0625, 0.125, 0.25, 0.375, 0.75, 1.0)


def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]


def unorm(bits):
    top = (1 << bits) - 1
    return lambda v: int(f32(f32((min(v, 1.0) if v > 0 else 0.0) * top) + 0.5))


def snorm(bits):
    top = (1 << bits - 1) - 1
    return lambda v: 0 if v != v else round(f32(max(-1.0, min(v, 1.0)) * top))


def texels(count, seed):
    rng = random.Random(seed)
    return array('I', (ufloat(rng.choice(LEVELS), 6) | ufloat(rng.choice(LEVELS), 6) << 11 |
                       ufloat(rng.choice(LEVELS), 5) << 22 for _ in range(count)))


def bgra(texel):
    """The render target's dword for a texel of the levels above (alpha 1)."""
    def channel(bits, mantissa):
        exp, mant = bits >> mantissa, bits & ((1 << mantissa) - 1)
        value = (1 + mant / (1 << mantissa)) * 2.0 ** (exp - 15) if bits else 0.0
        return int(value * 255 + 0.5)
    r, g, b = texel & 0x7ff, texel >> 11 & 0x7ff, texel >> 22
    return 0xff000000 | channel(r, 6) << 16 | channel(g, 6) << 8 | channel(b, 5)


def tiled_size(width, height):
    return (width + 127) // 128 * ((height + 127) // 128) * 65536


def positions(width, height):
    """For each texel of a swizzle 27 image, row by row, its dword in memory."""
    index = array('I', range(tiled_size(width, height) // 4)).tobytes()
    pitch = (width + 127) // 128 * 128
    return array('I', untile_sw27(index, width, height, pitch))


def down(image, width, height):
    return array('I', (image[2 * y * width + 2 * x]
                       for y in range(height // 2) for x in range(width // 2)))


class CsImageChain(base.CsBuffers):
    def setUp(self):
        env = {'PROSPERO_GPU_PROF': '1', 'PROSPERO_VK_LAZY_WB': '1'}
        if self._testMethodName != 'test_time':
            env['PROSPERO_VK_LAZY_MIN'] = '0'       # small images stay too
        with patch.dict(os.environ, env):
            super().setUp()
        for off, code in ((CODE_DOWN, DOWN), (CODE_COPY, COPY), (PS_TEXTURE, TEXTURE_SHADER)):
            self.qt.write_mem(self.pa + off, struct.pack('<%dI' % len(code), *code))

    # -- images ----------------------------------------------------------

    def image(self, off, width, height, mode=27, fmt=R11G11B10F, sel=0xfac):
        w, h, at = width - 1, height - 1, self.va + off >> 8
        return [at & 0xffffffff, at >> 32 | fmt << 20 | (w & 3) << 30, w >> 2 | h << 14,
                sel | mode << 20 | 9 << 28, 0, 0, 0, 0]

    def pass_words(self, code, dst, src, width, height):
        """One dispatch over width x height texels of `dst`, and its flush."""
        self.count += 1
        words = self.set_sh(0x2e07, 8, 8, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        words += self.set_sh(0x2e13, 16 << 1 | 1 << 7 | 1 << 8 | 1 << 11)
        words += self.set_sh(0x2e40, *dst, *src)
        words += pkt3(0x15, [(width + 7) // 8, (height + 7) // 8, 1, 0x8005])
        return words + self.partial_flush()

    def put(self, off, width, height, data):
        """Write `data`, row by row, into a tiled image."""
        raw = array('I', [FILL]) * (tiled_size(width, height) // 4)
        for at, value in zip(positions(width, height), data):
            raw[at] = value
        raw = raw.tobytes()
        for i in range(0, len(raw), 1 << 20):
            self.qt.write_mem(self.pa + off + i, raw[i:i + (1 << 20)])

    def get(self, off, width, height):
        raw = array('I', self.qt.read_mem(self.pa + off, tiled_size(width, height)))
        return array('I', (raw[at] for at in positions(width, height)))

    def fill(self, off, size):
        self.qt.write_mem(self.pa + off, struct.pack('<I', FILL) * (size // 4))

    def cp_copy(self, src, dst, size):
        """The CP reads guest memory: what is newest on the host goes there."""
        self.fenced(self.ps_partial_flush() + pkt3(0x50, [0, self.va + src, 0, self.va + dst, 0,
                                                          size]))

    def peek(self, off, width, height):
        self.cp_copy(off, PEEK, tiled_size(width, height))
        return self.get(PEEK, width, height)

    def same(self, got, expected, width, what):
        self.assertEqual(len(got), len(expected), what)
        bad = [i for i in range(len(expected)) if got[i] != expected[i]]
        if bad:
            i = bad[0]
            self.fail('%s: %d wrong texels, first at (%d, %d): expected 0x%08x, got 0x%08x' %
                      (what, len(bad), i % width, i // width, expected[i], got[i]))

    def write_backs(self):
        """Sizes of the stored images written to guest memory, in order."""
        return [a or b for a, b in WRITE_BACK.findall(self.log.read_text(errors='replace'))]

    def expect_write_backs(self, *sizes):
        if VULKAN:
            self.assertEqual(self.write_backs(), list(sizes))

    def untouched(self, *images):
        """Vulkan: these never left the host GPU."""
        for off, width, height in images:
            if VULKAN:
                got = self.get(off, width, height)
                self.assertEqual(set(got), {FILL}, hex(off))

    def source(self, width=512, height=256, seed=1):
        data = texels(width * height, seed)
        self.put(S, width, height, data)
        for off, size in ((A, 0x20000), (B, 0x10000), (C, 0x10000), (D, 0x10000),
                          (OTHER, 0x20000), (PEEK, 0x20000)):
            self.fill(off, size)
        return data

    # -- cases -----------------------------------------------------------

    def test_chain(self):
        """Four dispatches, each sampling the last one, then a draw."""
        s = self.source()
        a = down(s, 512, 256)
        b = down(a, 256, 128)
        c = down(b, 128, 64)
        self.fill(TARGET, 256 * 256 * 4)
        words = self.pass_words(CODE_DOWN, self.image(A, 256, 128), self.image(S, 512, 256),
                                256, 128)
        words += self.pass_words(CODE_DOWN, self.image(B, 128, 64), self.image(A, 256, 128),
                                 128, 64)
        words += self.pass_words(CODE_DOWN, self.image(C, 64, 32), self.image(B, 128, 64),
                                 64, 32)
        # The last one is linear: what a CPU reads, so it is there at the fence.
        words += self.pass_words(CODE_COPY, self.image(D, 64, 32, 0), self.image(C, 64, 32),
                                 64, 32)
        words += self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])          # SPI_PS_INPUT: POS_X, POS_Y
        # scissor() writes the pixel shader's RSRC registers: its user data after.
        words += self.scissor(PS_TEXTURE, 0, 0, 64, 32)
        words += self.set_sh(0x2c0c, *self.image(D, 64, 32, 0))
        words += self.set_sh(0x2c0b, 8 << 1)
        words += pkt3(0x2d, [3, 2])                         # DRAW_INDEX_AUTO
        self.draws += 1
        self.fenced(words)
        self.expect_write_backs('64x32')
        self.untouched((A, 256, 128), (B, 128, 64), (C, 64, 32))
        self.same(array('I', self.qt.read_mem(self.pa + D, 64 * 32 * 4)), c, 64, 'D')
        self.cp_copy(TARGET, TARGET_COPY, 256 * 256 * 4)
        got = self.get(TARGET_COPY, 256, 256)
        want = array('I', [FILL]) * (256 * 256)
        for y in range(32):
            want[y * 256:y * 256 + 64] = array('I', map(bgra, c[y * 64:(y + 1) * 64]))
        self.same(got, want, 256, 'target')
        self.expect_write_backs('64x32')
        # Any other reader of an intermediate image finds it, too.
        self.same(self.peek(B, 128, 64), b, 128, 'B')
        self.expect_write_backs('64x32', '128x64')
        cp = self.state()['cp']
        self.assertEqual((cp['draw_completed'], cp['draw_skipped'], cp['draw_failed']),
                         (1, 0, 0), cp)
        self.healthy()

    def test_formats(self):
        """Every other format that stays, bit for bit, around a partial store."""
        width, height, across, down_to = 256, 64, 248, 56
        rng = random.Random(3)
        edge = [0.0, -0.0, 1.0, -1.0, 1.5, -1.5, 0.5, -0.5, 0.25, 1e-30, -1e-30, float('nan'),
                float('inf'), float('-inf')]
        edge += [(k + 0.5) / m for m in (127, 255, 32767, 65535) for k in (0, 1, 2, 63, 100)]
        floats = [f32(rng.choice(edge) if i < 4096 else rng.uniform(-1.25, 1.25))
                  for i in range(width * height * 4)]
        words = [rng.getrandbits(32) for _ in floats]
        for index, (fmt, chans, unit, code, sel, src) in enumerate((
                (1, 1, unorm(8), 'B', 0x204, 77), (57, 4, snorm(8), 'b', 0xfac, 77),
                (65, 4, unorm(16), 'H', 0xfac, 77), (66, 4, snorm(16), 'h', 0xfac, 77),
                (20, 1, None, 'I', 0x204, 75), (62, 2, None, 'I', 0x22c, 75),
                (75, 4, None, 'I', 0xfac, 75))):
            # Another value each time: a guest write of what was there before the
            # GPU's store cannot be told from no write at all.
            blank = 0x11 * (index + 1)
            values = words if unit is None else floats
            self.qt.write_mem(self.pa + S, struct.pack(
                '<%d%s' % (len(values), 'I' if unit is None else 'f'), *values))
            # 256x64 texels are at most 256 KiB
            for off in (A8, B8, D8):
                self.qt.write_mem(self.pa + off, bytes([blank]) * 0x40000)
            before = len(self.write_backs())
            out = self.pass_words(CODE_COPY, self.image(A8, width, height, 27, fmt, sel),
                                  self.image(S, width, height, 0, src), across, down_to)
            out += self.pass_words(CODE_COPY, self.image(B8, width, height, 27, fmt, sel),
                                   self.image(A8, width, height, 27, fmt, sel), width, height)
            out += self.pass_words(CODE_COPY, self.image(D8, width, height, 0, fmt, sel),
                                   self.image(B8, width, height, 27, fmt, sel), width, height)
            self.fenced(out)
            size = width * height * chans * struct.calcsize(code)
            got = self.qt.read_mem(self.pa + D8, size)
            want = bytearray([blank]) * size
            texel = size // (width * height)
            for y in range(down_to):
                at = y * width
                row = [v if unit is None else unit(v) for x in range(across)
                       for v in values[(at + x) * 4:(at + x) * 4 + chans]]
                want[at * texel:(at + across) * texel] = struct.pack('<%d%s' % (len(row), code),
                                                                      *row)
            bad = [i for i in range(size) if got[i] != want[i]]
            self.assertEqual(bad[:4], [], (fmt, len(bad)))
            if VULKAN:
                self.assertEqual(self.write_backs()[before:][-1:], ['256x64'], fmt)
                for off in (A8, B8):
                    self.assertEqual(set(self.qt.read_mem(self.pa + off, 0x40000)), {blank}, fmt)
        self.healthy()

    def test_cpu_write(self):
        """The guest writes into an image between the passes: its texels win."""
        s = self.source()
        a = down(s, 512, 256)
        self.fenced(self.pass_words(CODE_DOWN, self.image(A, 256, 128), self.image(S, 512, 256),
                                    256, 128))
        self.expect_write_backs()
        self.untouched((A, 256, 128))
        # A few dwords in each of the two tiles: parts of pages.
        written = texels(32, 7)
        at = {word: texel for texel, word in enumerate(positions(256, 128))}
        for first, values in ((100, written[:16]), (16384 + 5000, written[16:])):
            self.qt.write_mem(self.pa + A + first * 4, values.tobytes())
            for i, value in enumerate(values):
                a[at[first + i]] = value
        self.fenced(self.pass_words(CODE_DOWN, self.image(B, 128, 64), self.image(A, 256, 128),
                                    128, 64))
        self.expect_write_backs('256x128')
        self.same(self.peek(B, 128, 64), down(a, 256, 128), 128, 'B')
        self.expect_write_backs('256x128', '128x64')
        self.same(self.peek(A, 256, 128), a, 256, 'A')
        self.expect_write_backs('256x128', '128x64')
        self.healthy()

    def test_cpu_write_again(self):
        """As above, into an image that memory once had: its bytes of then count."""
        a = down(self.source(), 512, 256)
        words = self.pass_words(CODE_DOWN, self.image(A, 256, 128), self.image(S, 512, 256),
                                256, 128)
        self.fenced(words)
        self.same(self.peek(A, 256, 128), a, 256, 'A')
        source = texels(512 * 256, 6)
        self.put(S, 512, 256, source)
        a = down(source, 512, 256)
        self.count += 1
        self.fenced(words)
        at = {word: texel for texel, word in enumerate(positions(256, 128))}
        written = texels(16, 8)
        self.qt.write_mem(self.pa + A + 100 * 4, written.tobytes())
        for i, value in enumerate(written):
            a[at[100 + i]] = value
        self.same(self.peek(A, 256, 128), a, 256, 'A')
        self.healthy()

    def test_other_view(self):
        """The same memory read as another format gets the stored bytes."""
        s = self.source()
        a = down(s, 512, 256)
        words = self.pass_words(CODE_DOWN, self.image(A, 256, 128), self.image(S, 512, 256),
                                256, 128)
        words += self.pass_words(CODE_COPY, self.image(OTHER, 256, 128, fmt=RGBA8),
                                 self.image(A, 256, 128, fmt=RGBA8), 256, 128)
        self.fenced(words)
        self.expect_write_backs('256x128')
        self.same(self.peek(OTHER, 256, 128), a, 256, 'the RGBA8 copy')
        self.expect_write_backs('256x128', '256x128')
        self.healthy()

    def test_partial_store(self):
        """A pass that stores to a corner leaves the rest of the image."""
        s = self.source()
        a = down(s, 512, 256)
        corner = texels(256 * 128, 9)
        self.put(SOURCE2, 256, 128, corner)
        words = self.pass_words(CODE_DOWN, self.image(A, 256, 128), self.image(S, 512, 256),
                                256, 128)
        words += self.pass_words(CODE_COPY, self.image(A, 256, 128),
                                 self.image(SOURCE2, 256, 128), 64, 32)
        words += self.pass_words(CODE_DOWN, self.image(B, 128, 64), self.image(A, 256, 128),
                                 128, 64)
        self.fenced(words)
        self.expect_write_backs()
        self.untouched((A, 256, 128), (B, 128, 64))
        for y in range(32):
            a[y * 256:y * 256 + 64] = corner[y * 256:y * 256 + 64]
        self.same(self.peek(B, 128, 64), down(a, 256, 128), 128, 'B')
        self.same(self.peek(A, 256, 128), a, 256, 'A')
        self.expect_write_backs('128x64', '256x128')
        self.healthy()

    @unittest.skipUnless(VULKAN, 'what a pass reads of its own output is ours to define')
    def test_in_place(self):
        """A long chain on one linear image, as a movie decoder's, with a fence each.

        Every pass reads what the last one left, not what it stores itself. The
        image is not stored for every fence, but a CPU finds it soon after.
        """
        width, height = 128, 64
        # 32_UINT, X001: a record is the texel, stored straight into the image
        image = self.image(A, width, height, 0, 20, 0x204)
        rng = random.Random(4)
        data = array('I', (rng.getrandbits(32) for _ in range(width * height)))
        self.qt.write_mem(self.pa + A, data.tobytes())
        # The watch on its memory settles after some passes, then the chain grows.
        for i in range(32):
            small = down(data, width, height)
            for y in range(height // 2):
                data[y * width:y * width + width // 2] = \
                    small[y * width // 2:(y + 1) * width // 2]
            self.fenced(self.pass_words(CODE_DOWN, image, image, width // 2, height // 2))
            if i == 1:
                got = array('I', self.qt.read_mem(self.pa + A, width * height * 4))
                self.same(got, data, width, 'a short chain is stored at its fence')
        self.assertLess(len(self.write_backs()), 28)
        for _ in range(8):
            self.fenced(self.partial_flush())
        got = array('I', self.qt.read_mem(self.pa + A, width * height * 4))
        self.same(got, data, width, 'the end of the chain')
        self.healthy()

    def test_store_over_target(self):
        """A pass stores over a render target; a later draw keeps that.

        The last pass samples the target from its host image: had the second
        draw reused the image parked before the store, the stored texels would
        be missing there.
        """
        first = texels(128 * 64, 5)
        second = texels(128 * 64, 6)
        corner = texels(16 * 16, 11)
        self.put(D, 128, 64, first)
        self.put(C, 128, 64, second)
        self.put(SOURCE2, 16, 16, corner)
        self.fill(TARGET, 256 * 256 * 4)

        def draw(image, x0, x1, y1):
            words = self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(image, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            return words + pkt3(0x2d, [3, 2])

        words = self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])          # SPI_PS_INPUT: POS_X, POS_Y
        words += draw(D, 0, 64, 32)
        words += self.pass_words(CODE_COPY, self.image(TARGET, 256, 256, fmt=RGBA8),
                                 self.image(SOURCE2, 16, 16, fmt=RGBA8), 16, 16)
        words += draw(C, 16, 32, 16)
        words += self.pass_words(CODE_COPY, self.image(OTHER, 32, 16, fmt=RGBA8),
                                 self.image(TARGET, 256, 256, fmt=RGBA8), 32, 16)
        self.fenced(words)
        sampled = self.peek(OTHER, 32, 16)
        # Drawn, stored over, drawn again and sampled, all on the host GPU.
        self.untouched((TARGET, 256, 256))
        self.cp_copy(TARGET, TARGET_COPY, 256 * 256 * 4)
        got = self.get(TARGET_COPY, 256, 256)
        want = array('I', [FILL]) * (256 * 256)
        for y in range(32):
            want[y * 256:y * 256 + 64] = array('I', map(bgra, first[y * 128:y * 128 + 64]))
        for y in range(16):
            want[y * 256:y * 256 + 16] = corner[y * 16:(y + 1) * 16]
            want[y * 256 + 16:y * 256 + 32] = array('I', map(bgra, second[y * 128 + 16:
                                                                       y * 128 + 32]))
        self.same(sampled, array('I', (want[y * 256 + x] for y in range(16) for x in range(32))),
                  32, 'the target, sampled')
        self.same(got, want, 256, 'target')
        self.healthy()

    def test_chain_target(self):
        """Levels of a chain are drawn to, then read one at a time.

        A bloom does this. The levels are targets of their own on the host
        GPU, and are sampled there: one of a tile of its own, one of the tail.
        """
        first, second = texels(128 * 64, 5), texels(128 * 64, 6)
        self.put(D, 128, 64, first)
        self.put(C, 128, 64, second)
        self.fill(TARGET, 0x60000)
        words = self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])          # SPI_PS_INPUT: POS_X, POS_Y
        words += pkt3(0x69, [0x3b0, 3 << 28 | 255 << 14 | 255])         # 4 levels
        for level, image, width, height in (1, D, 64, 32), (2, C, 32, 16):
            words += pkt3(0x69, [0x31b, level << 26])
            words += self.scissor(PS_TEXTURE, 0, 0, width, height)
            words += self.set_sh(0x2c0c, *self.image(image, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1) + pkt3(0x2d, [3, 2])
            self.draws += 1
        for level, to, width, height in (1, OTHER, 64, 32), (2, SOURCE2, 32, 16):
            chain = self.image(TARGET, 256, 256, fmt=RGBA8)
            chain[3] |= level << 12 | level << 16           # BASE_LEVEL, LAST_LEVEL
            chain[5] = 3 << 4
            words += self.pass_words(CODE_COPY, self.image(to, width, height, fmt=RGBA8),
                                     chain, width, height)
        self.fenced(words)
        for source, to, width, height in (first, OTHER, 64, 32), (second, SOURCE2, 32, 16):
            want = array('I', (bgra(source[y * 128 + x]) for y in range(height)
                               for x in range(width)))
            self.same(self.peek(to, width, height), want, width, 'a level, sampled')
        if VULKAN:
            self.assertEqual(self.qt.read_mem(self.pa + TARGET, 0x60000),
                             struct.pack('<I', FILL) * 0x18000, 'left the host GPU')
        self.healthy()

    def test_mips(self):
        """Each level of one image made from the one above it.

        The small ones share a tile. The CPU stored them in a game, as its size
        was none of three known ones, and each pass waited for that (RE3).
        """
        width, height, levels, size = 330, 250, 7, 0xa0000
        s = self.source()
        self.fill(A, size)
        want = array('I', [FILL]) * (size // 4)
        # smallest first; the last four levels are in the first tile
        places = [(0x40000, 0, 0), (0x20000, 0, 0), (0x10000, 0, 0),
                  (0, 64, 0), (0, 0, 64), (0, 32, 0), (0, 0, 32)]
        level = array('I', (s[y * 512 + x] for y in range(height) for x in range(width)))

        def view(n):
            image = self.image(A, width, height)
            image[3] |= n << 12 | n << 16                   # BASE_LEVEL, LAST_LEVEL
            image[5] = (levels - 1) << 4
            return image
        words = self.pass_words(CODE_COPY, view(0), self.image(S, 512, 256), width, height)
        for n, (at, left, top) in enumerate(places):
            w, h = width >> n, height >> n
            if n:
                level = array('I', (level[2 * y * (width >> n - 1) + 2 * x]
                                    for y in range(h) for x in range(w)))
                words += self.pass_words(CODE_DOWN, view(n), view(n - 1), w, h)
            pitch = tiled_size(w, 1) // 512
            where = positions(pitch, tiled_size(1, h) // 512)
            for y in range(h):
                for x in range(w):
                    want[at // 4 + where[(top + y) * pitch + left + x]] = level[y * w + x]
        self.fenced(words)
        self.cp_copy(A, A + size, size)
        got = array('I', self.qt.read_mem(self.pa + A + size, size))
        self.same(got, want, 128, 'the whole image')
        if VULKAN:
            self.assertNotIn('shader stored', self.log.read_text(errors='replace'))
        self.healthy()

    def raw_copy(self, src, dst, size):
        """A dispatch that copies memory, whatever is in it."""
        user = []
        for off in (src, dst):
            at = self.va + off
            user += [at & 0xffffffff, at >> 32 | 4 << 16, size // 4, 0x14fac]
        self.qt.write_mem(self.pa + CODE_RAW, struct.pack('<%dI' % len(RAW_COPY), *RAW_COPY))
        self.count += 1
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + CODE_RAW) >> 8, 0)
        words += self.set_sh(0x2e13, len(user) << 1 | 1 << 7)
        words += self.set_sh(0x2e40, *user)
        return words + pkt3(0x15, [size // 256, 1, 1, 0x8005]) + self.partial_flush()

    def tex_guest(self, method, **env):
        """The marks of `method`, run with a trace of its own."""
        with tempfile.TemporaryDirectory(prefix='prospero-tex-guest-') as tmp:
            trace = Path(tmp) / 'frame.txt'
            result = unittest.TestResult()
            with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=str(trace),
                            PROSPERO_GPU_FRAME_FLUSH='1', **env):
                CsImageChain(method).run(result)
            for _, text in result.failures + result.errors:
                self.fail(text)
            self.assertEqual(result.testsRun, 1)
            if (volume := Path(str(trace) + '.volume')).exists():
                self.volumes = getattr(self, 'volumes', []) + [volume.read_bytes()]
            lines = ([line.split() for line in trace.read_text().splitlines()]
                     if trace.exists() else [])
        return Counter(p[8] for p in lines if len(p) == 13 and p[4] == 'M')

    def plain_keys(self):
        """A dispatch copied to a compressed image; its keys say it is not."""
        width, height, nkeys = 250, 120, 0x1000
        for turn in range(6):
            s = self.source(256, 128, seed=20 + turn)
            key = 0 if turn in (2, 5) else 0xff         # or all of it is zeros
            self.qt.write_mem(self.pa + D, bytes([key]) * nkeys)
            src = self.image(A, width, height)
            meta = self.va + D
            src[6], src[7] = 1 << 21 | (meta >> 8 & 0xff) << 24, meta >> 16
            words = self.raw_copy(S, A, tiled_size(width, height))
            words += self.pass_words(CODE_COPY, self.image(C, width, height), src, width, height)
            self.fenced(words)
            want = array('I', (s[y * 256 + x] if key else 0
                               for y in range(height) for x in range(width)))
            self.same(self.peek(C, width, height), want, width, 'turn %d' % turn)
        self.healthy()

    def slices(self):
        """Slices of an array that dispatches write, a few at a time."""
        width, height, count, size = 120, 100, 4, 0x10000
        have = [None] * count
        for z in range(count):
            code = COPY[:4] + [0x7e0c0280 + z,          # v_mov_b32 v6, z
                               0xf0000f28, 0x00020004] + COPY[6:]
            self.qt.write_mem(self.pa + CODE_SLICES + z * 0x100,
                              struct.pack('<%dI' % len(code), *code))
        layers = self.image(SLICES, width, height)
        layers[3] ^= (9 ^ 13) << 28
        layers[4] = count - 1
        # the host GPU gets at guest memory, piece by piece, some time after its
        # first use; a buffer that it could not store directly stays that way
        trace, done = Path(os.environ['PROSPERO_GPU_FRAME_TRACE']), 0
        for n in range(size // 0x1000 if VULKAN else 0):
            self.fenced([w for z in range(count) for to in (SLICES, SLICE_COPIES)
                         for w in self.raw_copy(SLICE_SOURCES + z * size + n * 0x1000,
                                                to + z * size + n * 0x1000, 0x1000)])
            marks = trace.read_text().count(' guest-buf-store ')
            if marks - done >= 2 * count:
                break
            done = marks
            time.sleep(0.2)
        for turn, new in enumerate(((0, 1, 2, 3), (2,), (0, 3), (), (1, 2), (0,))):
            words = []
            for i, z in enumerate(new):
                have[z] = texels(128 * 128, turn * 10 + z)
                self.put(SLICE_SOURCES + i * size, 128, 128, have[z])
                words += self.raw_copy(SLICE_SOURCES + i * size, SLICES + z * size, size)
            for z in range(count):
                words += self.pass_words(CODE_SLICES + z * 0x100,
                                         self.image(SLICE_COPIES + z * size, width, height),
                                         layers, width, height)
            self.fenced(words)
            for z in range(count):
                want = array('I', (have[z][y * 128 + x] for y in range(height)
                                   for x in range(width)))
                self.same(self.peek(SLICE_COPIES + z * size, width, height), want, width,
                          (turn, z))
        self.healthy()

    def volume(self):
        """A small tiled volume of integers: stored, then read by the next one."""
        width, height, depth, row, uint = 32, 16, 8, 256, 20
        slices = height * row
        for at, load, keep in ((0, 0x28, 0x10), (0x100, 0x10, 0x28)):   # 2D array, 3D
            code = COPY[:2] + [0xd7460005, 0x04050611, 0x7e0c0212,      # y of s17, z of s18
                               0xf0000f00 | load, 0x00020004, 0xbf8c3f70,
                               0xf0200f00 | keep, 0x00000004, 0xbf810000]
            code[1] = 0x04010610
            self.qt.write_mem(self.pa + CODE_SLICES + at, struct.pack('<%dI' % len(code), *code))

        def image(at, mode, kind, last):
            words = self.image(at, width, height, mode, uint, 0x204)
            words[3] = words[3] & 0x0fffffff | kind << 28
            words[4] = last
            return words

        def run(code, dst, src, groups):
            words = self.set_sh(0x2e07, 8, 8, 1)
            words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
            words += self.set_sh(0x2e13, 16 << 1 | 7 << 7 | 1 << 11)
            words += self.set_sh(0x2e40, *dst, *src)
            return words + pkt3(0x15, [width // 8, height // 8, groups, 0x8005]) + self.partial_flush()

        volume = image(S8, 27, 10, depth - 1)
        out, kept = bytearray(b'\x55' * (slices * depth)), []
        self.fill(S8, depth << 16)
        for turn in range(12):
            data = random.Random(turn).randbytes(slices * depth)
            self.count += 2
            groups = depth if turn % 3 else depth - 3       # the last slices stay
            self.qt.write_mem(self.pa + SLICE_SOURCES, data)
            self.qt.write_mem(self.pa + SLICE_COPIES, b'\x55' * (slices * depth))
            self.fenced(run(CODE_SLICES, volume, image(SLICE_SOURCES, 0, 13, depth - 1), groups) +
                        run(CODE_SLICES + 0x100, image(SLICE_COPIES, 0, 13, depth - 1), volume, depth))
            for z in range(groups):
                for y in range(height):
                    at = z * slices + y * row
                    out[at:at + width * 4] = data[at:at + width * 4]
            self.assertEqual(self.qt.read_mem(self.pa + SLICE_COPIES, len(out)), bytes(out), turn)
            kept.append(self.qt.read_mem(self.pa + S8, depth << 16))
            time.sleep(0.1)                 # the host GPU gets at the memory
        Path(os.environ['PROSPERO_GPU_FRAME_TRACE'] + '.volume').write_bytes(b''.join(kept))
        self.healthy()

    def around(self):
        """More in one submission than the host arena holds: it goes around."""
        side, slices, pitch, passes = 128, 4, 512, 40
        size = pitch * side * slices
        source = array('I', random.Random(1).randbytes(size))
        for n in range(16):
            code = COPY[:2] + [0xd7460005, 0x04050611, 0x7e0c0212, 0xf0000f28, 0x00020004,
                               0xbf8c3f70, 0x4a000080 + n, 0xf0200f28, 0x00000004, 0xbf810000]
            code[1] = 0x04010610                    # and v0 += n
            self.qt.write_mem(self.pa + CODE_SLICES + n * 0x100, struct.pack('<%dI' % len(code), *code))

        def image(at):
            words = self.image(at, side, side, 0, 20, 0x204)
            words[3] = words[3] & 0x0fffffff | 13 << 28
            words[4] = slices - 1
            return words

        for turn in range(3):
            self.qt.write_mem(self.pa + SLICE_SOURCES, source.tobytes())
            words = []
            for i in range(passes):
                words += self.set_sh(0x2e07, 8, 8, 1)
                words += self.set_sh(0x2e0c, (self.va + CODE_SLICES + (i + turn) % 16 * 0x100) >> 8, 0)
                words += self.set_sh(0x2e13, 16 << 1 | 7 << 7 | 1 << 11)
                words += self.set_sh(0x2e40, *image(SLICES + i % 4 * size), *image(SLICE_SOURCES))
                words += pkt3(0x15, [side // 8, side // 8, slices, 0x8005])
            self.count += passes
            self.fenced(words)
            for i in range(passes - 4, passes):
                want = array('I', ((v + (i + turn) % 16) & 0xffffffff for v in source))
                got = self.qt.read_mem(self.pa + SLICES + i % 4 * size, size)
                self.assertTrue(got == want.tobytes(), (turn, i))
        self.healthy()

    def test_around(self):
        marks = self.tex_guest('around', PROSPERO_VK_ARENA_SMALL='1')
        before = self.tex_guest('around', PROSPERO_VK_ARENA_SMALL='1', PROSPERO_VK_ARENA_RING='0')
        self.tex_guest('around')
        low = self.tex_guest('around', PROSPERO_VK_ARENA_SMALL='1', PROSPERO_VK_ARENA_GUESS='low')
        if VULKAN:
            self.assertGreaterEqual(low['arena-short'], 6, low)     # and started over
            self.assertGreaterEqual(marks['arena-around'], 6, marks)
            self.assertGreaterEqual(before['arena-full'], 3, before)
            self.assertFalse(before['arena-around'])

    def test_volume(self):
        marks = self.tex_guest('volume')
        before = self.tex_guest('volume', PROSPERO_VK_VOLUMES='0')
        if VULKAN:
            self.assertGreaterEqual(marks['guest-texels'], 3, marks)
            self.assertGreaterEqual(marks['guest-volume'], 3, marks)
            self.assertFalse(before['guest-texels'] + before['guest-volume'])
        self.assertEqual(*self.volumes)     # the same bytes in guest memory

    def test_plain_keys(self):
        marks = self.tex_guest('plain_keys')
        before = self.tex_guest('plain_keys', PROSPERO_VK_TEX_GUEST='0')
        if VULKAN:
            self.assertGreaterEqual(marks['tex-guest'], 3, marks)
            self.assertFalse(before['tex-guest'])

    def test_slices(self):
        marks = self.tex_guest('slices', PROSPERO_VK_PRELOAD_MIN='0')
        before = self.tex_guest('slices', PROSPERO_VK_TEX_GUEST='0')
        if VULKAN:
            self.assertGreaterEqual(marks['tex-slice'], 4, marks)
            self.assertFalse(before['tex-slice'])

    def test_hand_over_written(self):
        """The CPU writes where a target became a stored image, and back."""
        first = texels(128 * 64, 5)
        second = texels(128 * 64, 6)
        corner = texels(16 * 16, 11)
        self.put(D, 128, 64, first)
        self.put(C, 128, 64, second)
        self.put(SOURCE2, 16, 16, corner)
        self.fill(TARGET, 256 * 256 * 4)
        at = positions(256, 256)
        marks = [(100, 200, 0x11111111), (150, 220, 0x22222222), (90, 240, 0x33333333)]

        def draw(image, x0, x1, y1):
            words = self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(image, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            return words + pkt3(0x2d, [3, 2])

        def write(mark):
            x, y, value = mark
            self.qt.write_mem(self.pa + TARGET + at[y * 256 + x] * 4, struct.pack('<I', value))

        setup = self.target_state() + pkt3(0x69, [0x1b3, 0x300, 0x300])
        self.fenced(setup + draw(D, 0, 64, 32))
        write(marks[0])
        self.fenced(self.pass_words(CODE_COPY, self.image(TARGET, 256, 256, fmt=RGBA8),
                                    self.image(SOURCE2, 16, 16, fmt=RGBA8), 16, 16))
        write(marks[1])
        self.fenced(setup + draw(C, 16, 32, 16))
        write(marks[2])
        self.cp_copy(TARGET, TARGET_COPY, 256 * 256 * 4)
        got = self.get(TARGET_COPY, 256, 256)
        want = array('I', [FILL]) * (256 * 256)
        for y in range(32):
            want[y * 256:y * 256 + 64] = array('I', map(bgra, first[y * 128:y * 128 + 64]))
        for y in range(16):
            want[y * 256:y * 256 + 16] = corner[y * 16:(y + 1) * 16]
            want[y * 256 + 16:y * 256 + 32] = array('I', map(bgra, second[y * 128 + 16:
                                                                       y * 128 + 32]))
        for x, y, value in marks:
            want[y * 256 + x] = value
        self.same(got, want, 256, 'target')
        self.healthy()

    def test_depth_sampled(self):
        """A pass reads the depth a draw wrote, without storing the set."""
        depth, out = A8, S
        self.put(D, 128, 64, texels(128 * 64, 5))
        self.fill(TARGET, 256 * 256 * 4)
        self.fill(depth, 256 * 256 * 4)
        self.fill(out, 256 * 256 * 4)
        z = (self.va + depth) >> 8
        words = self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])
        words += pkt3(0x69, [0x007, 255 << 16 | 255])               # DB_DEPTH_SIZE_XY
        words += pkt3(0x69, [0x010, 3 | 27 << 4, 0, z, 0, z, 0])    # Z32, mode 27
        words += pkt3(0x69, [0x200, 1 << 1 | 1 << 2 | 7 << 4])      # written, ALWAYS
        words += self.scissor(PS_TEXTURE, 0, 0, 64, 32)
        words += self.set_sh(0x2c0c, *self.image(D, 128, 64))
        words += self.set_sh(0x2c0b, 8 << 1)
        self.draws += 1
        words += pkt3(0x2d, [3, 2])
        words += self.pass_words(CODE_COPY, self.image(out, 256, 256, fmt=22, sel=0x204),
                                 self.image(depth, 256, 256, fmt=22, sel=0x204), 256, 256)
        self.fenced(words)
        got = self.peek(out, 256, 256)
        self.untouched((depth, 256, 256), (TARGET, 256, 256))
        self.cp_copy(depth, PEEK, 256 * 256 * 4)
        self.same(got, self.get(PEEK, 256, 256), 256, 'depth')
        drawn = got[0]
        self.assertNotEqual(drawn, FILL)
        self.same(got, array('I', (drawn if x < 64 and y < 32 else FILL
                                   for y in range(256) for x in range(256))), 256, 'drawn')
        self.healthy()

    def regrouped(self, marks):
        """Draws to two colour targets and one depth, in changing company.

        `marks`: the CPU writes to every plane between two draws.
        """
        depth, other = A8, S
        size = 256 * 256 * 4
        first, second = texels(128 * 64, 5), texels(128 * 64, 6)
        self.put(D, 128, 64, first)
        self.put(C, 128, 64, second)
        planes = (TARGET, other, depth)
        want = {off: array('I', [FILL]) * (256 * 256) for off in planes}
        for off in planes:
            self.fill(off, size)
        at = positions(256, 256)
        z = (self.va + depth) >> 8
        steps = ((TARGET, True, D, 0, 64, 32), (other, True, C, 48, 96, 16),
                 (TARGET, False, C, 8, 24, 8), (TARGET, True, D, 100, 128, 64),
                 (other, False, D, 0, 16, 16), (other, True, C, 64, 80, 4),
                 (TARGET, True, C, 0, 4, 4))
        drawn = {}
        for n, (off, with_depth, image, x0, x1, y1) in enumerate(steps):
            words = self.target_state()
            words += pkt3(0x69, [0x318, (self.va + off) >> 8])
            words += pkt3(0x69, [0x1b3, 0x300, 0x300])              # POS_X, POS_Y
            words += pkt3(0x69, [0x007, 255 << 16 | 255])           # DB_DEPTH_SIZE_XY
            words += pkt3(0x69, [0x010, 3 | 27 << 4 if with_depth else 0, 0, z, 0, z, 0])
            words += pkt3(0x69, [0x200, 1 << 1 | 1 << 2 | 7 << 4 if with_depth else 0])
            words += self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(image, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            self.fenced(words + pkt3(0x2d, [3, 2]))
            data = array('I', map(bgra, first if image == D else second))
            for y in range(y1):
                want[off][y * 256 + x0:y * 256 + x1] = data[y * 128 + x0:y * 128 + x1]
                if with_depth:
                    want[depth][y * 256 + x0:y * 256 + x1] = array('I', [0]) * (x1 - x0)
            for k, plane in enumerate(planes if marks else ()):
                x, y, value = 130 + 9 * n, 140 + 20 * k, 0x3f000000 | n << 8 | k
                self.qt.write_mem(self.pa + plane + at[y * 256 + x] * 4,
                                  struct.pack('<I', value))
                want[plane][y * 256 + x] = value
        if not marks:
            self.untouched(*((off, 256, 256) for off in planes))
        for off in planes:
            self.cp_copy(off, TARGET_COPY, size)
            drawn[off] = self.get(TARGET_COPY, 256, 256)
        value = drawn[depth][0]                     # the vertex shader's depth
        self.assertNotEqual(value, FILL)
        want[depth] = array('I', (value if v == 0 else v for v in want[depth]))
        for off, what in zip(planes, ('target', 'other target', 'depth')):
            self.same(drawn[off], want[off], 256, what)
        self.healthy()

    def test_targets_regrouped(self):
        """No plane goes through guest memory for a change of its company."""
        self.regrouped(False)

    def test_targets_regrouped_written(self):
        self.regrouped(True)

    def test_hand_over_with_depth(self):
        """A pass stores over the colour of a set with depth, a draw goes on."""
        depth, size = A8, 256 * 256 * 4
        first, second, corner = texels(128 * 64, 5), texels(128 * 64, 6), texels(16 * 16, 11)
        self.put(D, 128, 64, first)
        self.put(C, 128, 64, second)
        self.put(SOURCE2, 16, 16, corner)
        self.fill(TARGET, size)
        self.fill(depth, size)
        z = (self.va + depth) >> 8

        def draw(image, x0, x1, y1):
            words = self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(image, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            return words + pkt3(0x2d, [3, 2])

        words = self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])                  # POS_X, POS_Y
        words += pkt3(0x69, [0x007, 255 << 16 | 255])               # DB_DEPTH_SIZE_XY
        words += pkt3(0x69, [0x010, 3 | 27 << 4, 0, z, 0, z, 0])    # Z32, mode 27
        words += pkt3(0x69, [0x200, 1 << 1 | 1 << 2 | 7 << 4])      # written, ALWAYS
        words += draw(D, 0, 64, 32)
        words += self.pass_words(CODE_COPY, self.image(TARGET, 256, 256, fmt=RGBA8),
                                 self.image(SOURCE2, 16, 16, fmt=RGBA8), 16, 16)
        words += draw(C, 16, 32, 40)
        self.fenced(words)
        self.untouched((TARGET, 256, 256), (depth, 256, 256))
        self.cp_copy(TARGET, TARGET_COPY, size)
        got = self.get(TARGET_COPY, 256, 256)
        self.cp_copy(depth, TARGET_COPY, size)
        got_z = self.get(TARGET_COPY, 256, 256)
        want, want_z = array('I', [FILL]) * (256 * 256), array('I', [FILL]) * (256 * 256)
        first, second = array('I', map(bgra, first)), array('I', map(bgra, second))
        for y in range(40):
            at = y * 256
            if y < 32:
                want[at:at + 64] = first[y * 128:y * 128 + 64]
                want_z[at:at + 64] = array('I', [got_z[0]]) * 64
            if y < 16:
                want[at:at + 16] = corner[y * 16:(y + 1) * 16]
            want[at + 16:at + 32] = second[y * 128 + 16:y * 128 + 32]
            want_z[at + 16:at + 32] = array('I', [got_z[0]]) * 16
        self.same(got, want, 256, 'target')
        self.assertNotEqual(got_z[0], FILL)
        self.same(got_z, want_z, 256, 'depth')
        self.healthy()

    def test_delay_over_target(self):
        """The compositor's delay program stores over what it has just drawn."""
        size = 256 * 256 * 4
        code = sled.CODE + [(sled.TABLE - at) * 4 for at in sled.TARGETS]
        self.qt.write_mem(self.pa + CODE_DELAY, struct.pack('<%dI' % len(code), *code))
        self.put(D, 128, 64, texels(128 * 64, 5))
        self.fill(TARGET, size)
        self.fill(OTHER, size)

        def draw(x0, x1, y1):
            words = self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(D, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            return words + pkt3(0x2d, [3, 2])

        def delay(off, add):
            """Each dword becomes its bit 31 plus `add`."""
            at = self.va + off
            self.count += 1
            words = self.set_sh(0x2e07, 16, 1, 1)
            words += self.set_sh(0x2e0c, (self.va + CODE_DELAY) >> 8, 0)
            words += self.set_sh(0x2e12, 0, 7 << 1 | 1 << 7)
            words += self.set_sh(0x2e40, at & 0xffffffff, at >> 32 | 4 << 16, size // 4,
                                 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24, add, 2, 0)
            words += pkt3(0x15, [size // 64, 1, 1, 0x8001])
            return words + self.partial_flush()

        words = self.target_state()
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])          # SPI_PS_INPUT: POS_X, POS_Y
        words += delay(OTHER, 9)                            # really runs, once
        words += draw(0, 64, 32) + delay(TARGET, 100)
        words += draw(16, 32, 16) + delay(TARGET, 7) + draw(0, 8, 4)
        self.fenced(words)
        self.untouched((TARGET, 256, 256))
        self.cp_copy(TARGET, TARGET_COPY, size)
        got = self.get(TARGET_COPY, 256, 256)
        drawn = array('I', map(bgra, texels(128 * 64, 5)))
        self.same(got, array('I', (drawn[y * 128 + x] if x < 8 and y < 4 else
                                   8 if 16 <= x < 32 and y < 16 else 7
                                   for y in range(256) for x in range(256))), 256, 'target')
        self.healthy()

    def copied_target(self, write=False):
        """RE3 copies a target as a buffer and samples the copy: three frames.

        The copy is made from the host image of the target. Once it is known to
        be sampled, it stays on the host GPU as well.
        """
        size = 256 * 256 * 4
        code = [0x8f088608,                 # s_lshl_b32 s8, s8, 6
                0x4a000008,                 # v_add_nc_u32 v0, s8, v0
                0xe0382000, 0x80000100,     # buffer_load_dwordx4 v[1:4], v0, s[0:3] idxen
                0xbf8c3f70,                 # s_waitcnt
                0xe0782000, 0x80010100,     # buffer_store_dwordx4 v[1:4], v0, s[4:7] idxen
                0xbf810000]
        self.qt.write_mem(self.pa + CODE_DELAY, struct.pack('<%dI' % len(code), *code))
        self.fill(TARGET, size)
        self.fill(S, size)
        want = array('I', [FILL]) * (256 * 256)

        def draw(x0, x1, y1):
            words = self.scissor(PS_TEXTURE, x0, 0, x1, y1)
            words += self.set_sh(0x2c0c, *self.image(D, 128, 64))
            words += self.set_sh(0x2c0b, 8 << 1)
            self.draws += 1
            return words + pkt3(0x2d, [3, 2])

        def copy(dst, src):
            self.count += 1
            words = self.set_sh(0x2e07, 64, 1, 1)
            words += self.set_sh(0x2e0c, (self.va + CODE_DELAY) >> 8, 0)
            words += self.set_sh(0x2e12, 0, 8 << 1 | 1 << 7)
            sharp = []
            for off in (src, dst):
                at = self.va + off
                sharp += [at & 0xffffffff, at >> 32 | 16 << 16, size // 16,
                          4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24]
            words += self.set_sh(0x2e40, *sharp)
            words += pkt3(0x15, [size // 16 // 64, 1, 1, 0x8001])
            return words + self.partial_flush()

        index = positions(256, 256)
        for frame in range(3):
            source = texels(128 * 64, 20 + frame)
            self.put(D, 128, 64, source)
            self.fill(OTHER, 0x20000)
            before = self.qt.read_mem(self.pa + S, size)
            words = self.target_state()
            words += pkt3(0x69, [0x1b3, 0x300, 0x300])      # SPI_PS_INPUT: POS_X, POS_Y
            words += draw(frame * 16, 128, 64) + copy(S, TARGET)
            if write:                                       # what memory has is newer
                self.fenced(words)
                self.qt.write_mem(self.pa + S + index[5] * 4, struct.pack('<I', 0x1000 + frame))
                words = []
            words += self.pass_words(CODE_COPY, self.image(OTHER, 256, 128, fmt=RGBA8),
                                     self.image(S, 256, 256, fmt=RGBA8), 256, 128)
            # The same again: from the texture that was made for it.
            words += self.pass_words(CODE_COPY, self.image(A, 256, 128, fmt=RGBA8),
                                     self.image(S, 256, 256, fmt=RGBA8), 256, 128)
            self.fenced(words)
            for y in range(64):
                want[y * 256 + frame * 16:y * 256 + 128] = array('I', map(
                    bgra, source[y * 128 + frame * 16:y * 128 + 128]))
            seen = array('I', want)
            if write:
                seen[5] = 0x1000 + frame
            for off in (OTHER, A):
                self.same(self.peek(off, 256, 128), seen[:256 * 128], 256, (frame, hex(off)))
            if not write:
                self.untouched((TARGET, 256, 256))
                if VULKAN and frame:
                    self.assertEqual(self.qt.read_mem(self.pa + S, size), before, frame)
            # Read at last, the copy is stored.
            if frame == 1:
                self.cp_copy(S, TARGET_COPY, size)
                self.same(self.get(TARGET_COPY, 256, 256), seen, 256, 'the copy')
        self.cp_copy(TARGET, TARGET_COPY, size)
        self.same(self.get(TARGET_COPY, 256, 256), want, 256, 'target')
        self.healthy()

    def test_copied_target(self):
        self.copied_target()

    def test_copied_target_written(self):
        self.copied_target(write=True)

    @unittest.skipUnless(VULKAN, 'measures the host GPU backend')
    def test_time(self):
        """The pyramid of the "Powering off" screen: what one pass costs."""
        for i in range(1, 17):          # 32 MiB more behind the 2 MiB window
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * 17 - 1)
        self.reg(0x2880 + 2, 7)
        levels = [(0x200000, 2560, 1440), (0x1200000, 1280, 720), (0x1600000, 640, 360),
                  (0x1800000, 320, 180), (0x1900000, 160, 90)]
        data = texels(2560 * 1440 // 64, 3) * 64
        self.put(*levels[0], data)
        for width, height in ((1280, 720), (640, 360), (320, 180), (160, 90)):
            data = down(data, width * 2, height * 2)
        words = []
        for (src, sw, sh), (dst, w, h) in zip(levels, levels[1:]):
            words += self.pass_words(CODE_DOWN, self.image(dst, w, h), self.image(src, sw, sh),
                                     w, h)
        passes, self.count = self.count, 0
        # Each frame brings a new source: texel (0, 0), which every level has.
        frames = [ufloat(level, 6) for level in LEVELS]
        runs = 0

        def run():
            nonlocal runs
            data[0] = frames[runs % len(frames)]
            self.qt.write_mem(self.pa + levels[0][0], struct.pack('<I', data[0]))
            runs += 1
            self.count += passes
            self.fenced(words)

        run()                                   # compiles, and grows the buffers
        time.sleep(2.2)                         # the profiler reports every 2 s
        run()
        skip = len(self.log.read_text(errors='replace'))
        start = time.monotonic()
        for _ in range(8):
            run()
        spent = time.monotonic() - start
        time.sleep(2.2)
        run()
        log = self.log.read_text(errors='replace')[skip:]
        steps = {}
        for name, n, ms in re.findall(r' (cs[\w-]*|tex[\w-]*)=(\d+)/(\d+)ms', log):
            old = steps.get(name, (0, 0))
            steps[name] = old[0] + int(n), old[1] + int(ms)
        count = steps['cs'][0]
        self.assertGreaterEqual(count, 8 * passes, log[-800:])
        print('\n2560x1440 pyramid, ms per pass over %d passes (chain %.1f ms): %s; '
              'write-backs %d' %
              (count, spent / 8 * 1000,
               ', '.join('%s %.2f' % (name, steps.get(name, (0, 0))[1] / count)
                         for name in ('cs', 'cs-bind', 'cs-gpu', 'cs-wb', 'cs-store',
                                      'tex-hash', 'tex-upload')),
               len(WRITE_BACK.findall(log))))
        self.same(self.peek(*levels[-1]), data, 160, 'the last level')
        self.healthy()


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(CsImageChain(name) for name in
                              ('test_chain', 'test_formats', 'test_cpu_write', 'test_cpu_write_again',
                               'test_other_view',
                               'test_partial_store', 'test_in_place', 'test_store_over_target',
                               'test_chain_target', 'test_mips', 'test_plain_keys', 'test_slices', 'test_volume', 'test_around', 'test_hand_over_written', 'test_hand_over_with_depth',
                               'test_depth_sampled',
                               'test_delay_over_target', 'test_targets_regrouped',
                               'test_targets_regrouped_written', 'test_copied_target',
                               'test_copied_target_written', 'test_time'))


if __name__ == '__main__':
    unittest.main()
