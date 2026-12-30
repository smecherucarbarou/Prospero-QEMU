# SPDX-License-Identifier: MIT
"""A compute program that stores to an image runs on the host GPU.

The compositor copies a 1280x720 image that way while the console is being
switched off. In software one copy took 11 to 58 s and the guest reset the GPU,
which it expects to be idle within 50 ms (runs 305, 308, 309).
"""
import os
import random
import re
import struct
import time
import unittest
from fractions import Fraction
from unittest.mock import patch

from prospero.render_capture import untile_sw27
from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_buffers as base

pkt3 = ib.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'

CODE_COPY, CODE_TWICE, CODE_D16, CODE_D16_YW = 0x10400, 0x10500, 0x10600, 0x10700
A, B = 0x40000, 0x100000
RGBA8, HALF4, FLOAT4, R11G11B10F = 56, 71, 77, 36

# AgcCompositor's copy: local 8x8, s0-s7 destination, s8-s15 source, s16-s17 TGID
COPY = [0xd7460004, 0x04010610,         # v_lshl_add_u32 v4, s16, 3, v0
        0xd7460005, 0x04050611,         # v_lshl_add_u32 v5, s17, 3, v1
        0xf0000f08, 0x00020004,         # image_load v[0:3], v[4:5], s[8:15]
        0xbf8c3f70,                     # s_waitcnt
        0xf0200f08, 0x00000004,         # image_store v[0:3], v[4:5], s[0:7]
        0xbf810000]
# loads again what it stored, and stores that with red and blue swapped
TWICE = COPY[:-1] + [0xbf8c0000, 0xf0000f08, 0x00000004, 0xbf8c3f70,
                     0x7e0c0300, 0x7e000302, 0x7e040306,    # swap v0, v2 through v6
                     0xf0200f08, 0x00000004, 0xbf810000]

# image_store d16: two components a register, low half first
D16 = COPY[:4] + [0xf0200f08, 0x80000004, 0xbf810000]
D16_YW = COPY[:4] + [0xf0200a08, 0x80000004, 0xbf810000]        # DMASK 0b1010


def half_bits(h):
    """A half float widened to the bits of a float, NaN payload kept."""
    if h & 0x7c00 == 0x7c00:
        return (h & 0x8000) << 16 | 0x7f800000 | (h & 0x3ff) << 13
    return struct.unpack('<I', struct.pack('<f', struct.unpack('<e', struct.pack('<H', h))[0]))[0]


def finite32(data):
    """Floats without the NaNs, which the host may change."""
    return struct.pack('<%dI' % (len(data) // 4),
                       *[w & 0xbf7fffff for w, in struct.iter_unpack('<I', data)])


class CsImageStore(base.CsBuffers):
    def setUp(self):
        with patch.dict(os.environ, PROSPERO_GPU_PROF='1'):
            super().setUp()
        for off, code in ((CODE_COPY, COPY), (CODE_TWICE, TWICE),
                          (CODE_D16, D16), (CODE_D16_YW, D16_YW)):
            self.qt.write_mem(self.pa + off, struct.pack('<%dI' % len(code), *code))

    def image(self, off, width, height, mode=0, fmt=RGBA8, sel=0xfac):
        w, h, at = width - 1, height - 1, self.va + off >> 8
        return [at & 0xffffffff, at >> 32 | fmt << 20 | (w & 3) << 30, w >> 2 | h << 14,
                sel | mode << 20 | 9 << 28, 0, 0, 0, 0]

    def run_copy(self, dst, src, width, height, code=CODE_COPY):
        self.count += 1
        words = self.set_sh(0x2e07, 8, 8, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        # 16 user SGPRs, TGID_X, TGID_Y, two local ids
        words += self.set_sh(0x2e13, 16 << 1 | 1 << 7 | 1 << 8 | 1 << 11)
        words += self.set_sh(0x2e40, *dst, *src)
        # one row of groups too many, as the compositor has it
        self.fenced(words + pkt3(0x15, [(width + 7) // 8, height // 8 + 1, 1, 0x8005]))

    def fill_random(self, off, size):
        data = random.Random(size).randbytes(size)
        self.qt.write_mem(self.pa + off, data)
        return data

    def test_copy(self):
        """Linear to tiled and back; bytes outside the image stay."""
        width, height, row = 200, 120, 1024
        data = self.fill_random(A, row * (height + 1))
        self.qt.write_mem(self.pa + B, b'\x55' * 0x20000)
        self.run_copy(self.image(B, width, height, 27), self.image(A, width, height), width, height)
        tiled = self.qt.read_mem(self.pa + B, 0x20000)
        got = bytes(untile_sw27(tiled, 256, 128, 256))
        for y in range(128):
            want = data[y * row:y * row + width * 4] if y < height else b''
            self.assertEqual(got[y * row:(y + 1) * row], want.ljust(row, b'\x55'), y)
        self.qt.write_mem(self.pa + A, b'\xaa' * len(data))
        self.run_copy(self.image(A, width, height), self.image(B, width, height, 27), width, height)
        back = self.qt.read_mem(self.pa + A, len(data))
        for y in range(height + 1):
            want = data[y * row:y * row + width * 4] if y < height else b''
            self.assertEqual(back[y * row:(y + 1) * row], want.ljust(row, b'\xaa'), y)
        self.healthy()

    def test_convert(self):
        """Another format, with red and blue swapped by DST_SEL."""
        width, height = 64, 16
        data = self.fill_random(A, width * height * 4)
        self.run_copy(self.image(B, width, height, 0, HALF4, 0xf2e), self.image(A, width, height),
                      width, height)
        got = struct.unpack('<%de' % (width * height * 4),
                            self.qt.read_mem(self.pa + B, width * height * 8))
        for i in range(0, len(got), 4):
            want = [data[i + 2], data[i + 1], data[i], data[i + 3]]
            self.assertEqual([round(v * 255) for v in got[i:i + 4]], want, i // 4)
        self.healthy()

    def test_red_store(self):
        """A single-channel store retains just red and a per-texel marker."""
        data = self.fill_random(A, 64 * 8 * 4)
        # Linear levels have a 256-byte pitch even for a 64-byte row.
        self.qt.write_mem(self.pa + B, b'\xaa' * 4096)
        self.run_copy(self.image(B, 64, 16, 0, 1, 0x204),
                      self.image(A, 64, 8), 64, 7)
        expected = bytearray(b'\xaa' * 4096)
        for y in range(8):
            expected[y * 256:y * 256 + 64] = data[y * 256:(y + 1) * 256:4]
        self.assertEqual(self.qt.read_mem(self.pa + B, 4096), expected)
        self.healthy()

    @unittest.skipUnless(VULKAN, 'checks the Vulkan image store record limit')
    def test_red_store_4k(self):
        # A small dispatch into a full 4K view exercises allocation and
        # writeback without requiring a second full-size source texture.
        for i in range(1, 5):
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * 5 - 1)
        self.reg(0x2880 + 2, 7)
        data = self.fill_random(A, 64 * 8 * 4)
        end = self.pa + B + 3840 * 2160 - 64
        self.qt.write_mem(end, b'\xab' * 64)
        self.run_copy(self.image(B, 3840, 2160, 0, 1, 0x204),
                      self.image(A, 64, 8), 64, 7)
        for y in range(8):
            self.assertEqual(self.qt.read_mem(self.pa + B + 3840 * y, 64),
                             data[y * 256:(y + 1) * 256:4])
        self.assertEqual(self.qt.read_mem(end, 64), b'\xab' * 64)
        self.healthy()

    def snorm_copy(self, width, height, mode):
        # Per-channel signed endpoints, nearest-even ties, clamp and NaN.
        vals = (-1.5, -1.0, -0.5, -0.0, 0.0, 0.5, 1.0, 1.5,
                float('nan'), float('inf'), -float('inf'), 0.25)
        converted = (129, 129, 192, 0, 0, 64, 127, 127, 0, 127, 129, 32)
        src = [vals[i % len(vals)] for i in range(64 * 8 * 4)]
        want = bytes(converted[i % len(vals)] for i in range(len(src)))
        self.qt.write_mem(self.pa + A, struct.pack('<2048f', *src))
        self.qt.write_mem(self.pa + B, b'\x55' * 65536)
        dst = self.image(B, width, height, mode, 57)
        self.run_copy(dst, self.image(A, 64, 8, 0, FLOAT4), 64, 7)
        self.healthy()
        if mode:
            # A large image stays on the host GPU: the CP's read stores it.
            peek = A + 0x10000
            self.fenced(self.ps_partial_flush() +
                        pkt3(0x50, [0, self.va + B, 0, self.va + peek, 0, 65536]))
            data = self.qt.read_mem(self.pa + peek, 65536)
            got = bytes(untile_sw27(data, 128, 128, 128))
            for y in range(128):
                row = want[y * 256:(y + 1) * 256]
                self.assertEqual(got[y * 512:(y + 1) * 512],
                                 row.ljust(512, b'\x55'), y)
        else:
            self.assertEqual(self.qt.read_mem(self.pa + B, 4096),
                             want.ljust(4096, b'\x55'))

    def test_snorm_store(self):
        self.snorm_copy(64, 16, 0)

    @unittest.skipUnless(VULKAN, 'checks the Vulkan image store record limit')
    def test_snorm_store_4k(self):
        for i in range(1, 18):
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * 18 - 1)
        self.reg(0x2880 + 2, 7)
        end = self.pa + B + 3840 * 2176 * 4 - 64
        self.qt.write_mem(end, b'\xab' * 64)
        self.snorm_copy(3840, 2160, 27)
        self.assertEqual(self.qt.read_mem(end, 64), b'\xab' * 64)

    def test_packed(self):
        """10_11_11_FLOAT, for which records hold the packed texel."""
        width, height = 64, 32
        rng = random.Random(36)
        edge = [0, 0x80000000, 1, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001, 0x7f800001,
                0x3f800000, 0xbf800000, 0x477fe000, 0x477fffff, 0x47800000, 0x7f7fffff]
        edge += [e << 23 | m for e in range(93, 145) for m in (0, 1, 0x1ffff, 0x20000, 0x7fffff)]
        words = [rng.choice(edge) if i < 4096 else rng.getrandbits(32) & 0xc7ffffff
                 for i in range(width * height * 4)]
        self.qt.write_mem(self.pa + A, struct.pack('<%dI' % len(words), *words))
        self.qt.write_mem(self.pa + B, b'\x55' * (width * height * 4 + 64))
        self.run_copy(self.image(B, width, height, 0, R11G11B10F),
                      self.image(A, width, height, 0, FLOAT4), width, height)
        got = struct.unpack('<%dI' % (width * height + 16),
                            self.qt.read_mem(self.pa + B, width * height * 4 + 64))
        for i in range(width * height):
            r, g, b = words[i * 4:i * 4 + 3]
            want = ufloat(r, 6) | ufloat(g, 6) << 11 | ufloat(b, 5) << 22
            self.assertEqual(hex(got[i]), hex(want), (i, hex(r), hex(g), hex(b)))
        self.assertEqual(set(got[width * height:]), {0x55555555})
        self.healthy()

    def test_dcc(self):
        """The keys of the blocks that were stored become uncompressed."""
        keys = 0x180000
        for fmt in RGBA8, R11G11B10F:
            data = self.fill_random(A, 64 * 32 * 4)
            data = finite(data) if fmt == R11G11B10F else data
            self.qt.write_mem(self.pa + A, data)
            self.qt.write_mem(self.pa + keys, bytes(range(1, 65)) * 8)
            dst = self.image(B, 64, 32, 27, fmt)
            meta = self.va + keys >> 8
            dst[6], dst[7] = 1 << 21 | (meta & 0xff) << 24, meta >> 8
            self.run_copy(dst, self.image(A, 64, 32, 0, fmt), 64, 32)
            tiled = self.qt.read_mem(self.pa + B, 0x10000)
            got = bytes(untile_sw27(tiled, 128, 128, 128))
            for y in range(32):
                self.assertEqual(got[y * 512:y * 512 + 256], data[y * 256:(y + 1) * 256], (fmt, y))
            after = self.qt.read_mem(self.pa + keys, 512)
            before = bytes(range(1, 65)) * 8
            # 64x32 texels are 32 blocks of 8x8
            changed = [i for i in range(256) if after[i] != before[i]]
            self.assertEqual({after[i] for i in changed}, {0xff})
            self.assertEqual(len(changed), 32)
            self.assertEqual(after[256:], before[256:])
        self.healthy()

    def test_dcc_source_cleared(self):
        """A fast clear writes only the keys: the next read must see it."""
        keys = 0x180000
        for fmt in RGBA8, R11G11B10F:
            data = self.fill_random(A, 0x10000)
            data = finite(data) if fmt == R11G11B10F else data
            self.qt.write_mem(self.pa + A, data)
            src = self.image(A, 128, 128, 27, fmt)
            meta = self.va + keys >> 8
            src[6], src[7] = 1 << 21 | (meta & 0xff) << 24, meta >> 8
            texels = bytes(untile_sw27(data, 128, 128, 128))
            # None: nothing is written, the texture may be kept
            for key, want in ((0xff, texels), (None, texels), (0, bytes(0x10000)),
                              (None, bytes(0x10000)), (0xff, texels)):
                if key is not None:
                    self.qt.write_mem(self.pa + keys, bytes([key]) * 0x1000)
                self.qt.write_mem(self.pa + B, b'\x55' * 0x10000)
                self.run_copy(self.image(B, 128, 128, 0, fmt), src, 128, 128)
                got = self.qt.read_mem(self.pa + B, 0x10000)
                self.assertTrue(got == want, (fmt, key, got[:32].hex(), want[:32].hex()))
            # and new texels under the same keys
            data = finite(bytes(x ^ 5 for x in data)) if fmt == R11G11B10F else data[::-1]
            self.qt.write_mem(self.pa + A, data)
            self.run_copy(self.image(B, 128, 128, 0, fmt), src, 128, 128)
            self.assertEqual(self.qt.read_mem(self.pa + B, 0x10000), bytes(untile_sw27(data, 128, 128, 128)))
        self.healthy()

    def test_uint_fetch(self):
        """Switch one shader between float and UINT descriptors, preserving bits."""
        width, height = 64, 16
        data = struct.pack('<4I', 0, 1, 0x7f800123, 0xffffffff) * (width * height // 4)
        self.qt.write_mem(self.pa + A, data)
        for fmt in (20, RGBA8, 20):
            self.qt.write_mem(self.pa + B, b'\x55' * len(data))
            sel = 0x204 if fmt == 20 else 0xfac
            self.run_copy(self.image(B, width, height, 0, fmt, sel),
                          self.image(A, width, height, 0, fmt, sel), width, height)
            self.assertEqual(self.qt.read_mem(self.pa + B, len(data)), data)
        self.healthy()

    def test_uint_formats(self):
        """Unsigned texels of every size, bit for bit."""
        width, height = 64, 16
        for fmt, bpe, sel in ((5, 1, 0x204), (11, 2, 0x204), (18, 2, 0x22c), (27, 4, 0x22c),
                              (60, 4, 0xfac), (62, 8, 0x22c), (69, 8, 0xfac), (75, 16, 0xfac)):
            row, pitch = width * bpe, max(256, width * bpe)
            data = self.fill_random(A, pitch * height)
            self.qt.write_mem(self.pa + B, b'\x55' * len(data))
            self.run_copy(self.image(B, width, height, 0, fmt, sel),
                          self.image(A, width, height, 0, fmt, sel), width, height)
            got = self.qt.read_mem(self.pa + B, len(data))
            for y in range(height):
                at = y * pitch
                self.assertEqual(got[at:at + row], data[at:at + row], (fmt, y))
                self.assertEqual(got[at + row:at + pitch], b'\x55' * (pitch - row), (fmt, y))
        self.healthy()

    def test_sint_formats(self):
        """Signed texels: 32 bits with the sign in registers, and stored back bit for bit."""
        width, height = 64, 16
        for fmt, bits, n, sel in ((6, 8, 1, 0x204), (12, 16, 1, 0x204), (19, 8, 2, 0x22c), (28, 16, 2, 0x22c),
                                  (61, 8, 4, 0xfac), (70, 16, 4, 0xfac), (76, 32, 4, 0xfac)):
            row = width * bits * n // 8
            pitch = max(256, row)
            data = self.fill_random(A, pitch * height)
            kind = f"<{width * n}{ {8: 'b', 16: 'h', 32: 'i'}[bits]}"
            self.run_copy(self.image(B, width, height, 0, 75), self.image(A, width, height, 0, fmt, sel),
                          width, height)
            got = self.qt.read_mem(self.pa + B, width * height * 16)
            for y in range(height):
                texels = struct.unpack_from(kind, data, y * pitch)
                want = [v for x in range(width) for v in (*texels[x * n:x * n + n], *[0, 0, 0, 1][n:])]
                self.assertEqual(list(struct.unpack_from(f'<{width * 4}i', got, y * width * 16)), want, (fmt, y))
            self.run_copy(self.image(B, width, height, 0, fmt, sel), self.image(A, width, height, 0, fmt, sel),
                          width, height)
            got = self.qt.read_mem(self.pa + B, pitch * height)
            for y in range(height):
                self.assertEqual(got[y * pitch:y * pitch + row], data[y * pitch:y * pitch + row], (fmt, y))
        self.healthy()

    def test_d16_store(self):
        """16-bit data: half floats, or integers when the format is one."""
        width, height = 64, 16
        rng = random.Random(16)
        edge = [0, 0x8000, 1, 0x8001, 0x3ff, 0x400, 0x3c00, 0xbc00, 0x7bff, 0x7c00, 0xfc00,
                0x7e00, 0x7d55, 0x7fff, 0xffff]
        halves = [rng.choice(edge) if i < 2048 else rng.getrandbits(16)
                  for i in range(width * height * 8)]
        self.qt.write_mem(self.pa + A, struct.pack('<%dH' % len(halves), *halves))
        signed = lambda h: ((h ^ 0x8000) - 0x8000) & 0xffffffff
        for fmt, wide in (75, lambda h: h), (76, signed), (FLOAT4, half_bits):
            for code, where in ((CODE_D16, (0, 1, 2, 3)), (CODE_D16_YW, (1, 3))):
                self.qt.write_mem(self.pa + B, b'\x55' * (width * height * 16))
                self.run_copy(self.image(B, width, height, 0, fmt),
                              self.image(A, width, height, 0, 75), width, height, code)
                got = struct.unpack('<%dI' % (width * height * 4),
                                    self.qt.read_mem(self.pa + B, width * height * 16))
                for i in range(width * height):
                    want = [0] * 4
                    for n, channel in enumerate(where):
                        want[channel] = wide(halves[i * 8 + n])
                    self.assertEqual(list(got[i * 4:i * 4 + 4]), want, (fmt, code, i))
        self.healthy()

    def test_array_mip_tail(self):
        """SW27 2D-array loads select separate packed mips and Z pipe XOR."""
        src = self.image(A, 256, 256, 27)
        src[3] = 13 << 28 | 27 << 20 | 4 << 16 | 0xfac
        src[4], src[5] = 1, 4 << 4
        # Byte offsets from the GFX10 S3-independent 64K_R_X equation.
        # Full levels descend in address. The last three share block zero.
        for z in range(2):
            for m, origin in enumerate((0x20000, 0x10000, 0x8400, 0x4800, 0x0800)):
                off = z * 0x60000 + (origin ^ (z << 11))
                self.qt.write_mem(self.pa + A + off, bytes((50 + z, 90 + m, 128, 255)))
        for n, (z, level) in enumerate(((1, 1), (0, 2), (1, 2), (1, 3), (1, 4))):
            code = CODE_TWICE + 0x1000 * (n + 1)
            words = COPY[:4] + [0x7e0c0280 + z, 0x7e0e0280 + level,
                                0xf0040f28, 0x00020004] + COPY[6:]
            self.qt.write_mem(self.pa + code, struct.pack('<%dI' % len(words), *words))
            self.run_copy(self.image(B, 16, 16), src, 16, 16, code)
            self.assertEqual(self.qt.read_mem(self.pa + B, 4),
                             bytes((50 + z, 90 + level, 128, 255)))
        self.healthy()

    def test_sw9_volume(self):
        """A 32-cubed S3 volume fills two 64K blocks, with Z interleaved."""
        src = self.image(A, 32, 32, 9)
        src[3] = 10 << 28 | 9 << 20 | 0xfac
        src[4] = 31
        tile = bytearray(0x20000)
        for i in range(0, len(tile), 4):
            x = sum(((i >> bit) & 1) << j for j, bit in enumerate((2, 6, 9, 12, 15)))
            y = sum(((i >> bit) & 1) << j for j, bit in enumerate((3, 5, 8, 11, 14)))
            z = sum(((i >> bit) & 1) << j for j, bit in enumerate((4, 7, 10, 13, 16)))
            tile[i:i+4] = bytes((x, y, z, 255))
        self.qt.write_mem(self.pa + A, bytes(tile))
        for n, z in enumerate((2, 15, 16, 31)):
            code = CODE_TWICE + 0x1000 * (n + 1)
            words = COPY[:4] + [0x7e0c0280 + z, 0xf0000f10, 0x00020004] + COPY[6:]
            self.qt.write_mem(self.pa + code, struct.pack('<%dI' % len(words), *words))
            self.run_copy(self.image(B, 32, 32), src, 32, 32, code)
            expected = b''.join(bytes((x, y, z, 255)) for y in range(32) for x in range(32))
            self.assertEqual(self.qt.read_mem(self.pa + B, 8192),
                             b''.join(expected[i:i+128].ljust(256, b'\0')
                                      for i in range(0, 4096, 128)))
        self.healthy()

    def test_bc1_volume(self):
        """RE3's noise: 64 cubed in BC1, 32x16x16 blocks in every 64K."""
        src = self.image(A, 64, 64, 9, 169)
        src[3] = 10 << 28 | 9 << 20 | 0xfac
        src[4] = 63
        rng = random.Random(41)
        # a block has one colour, each channel of which is none or all
        block = [[[rng.randrange(8) for _ in range(16)] for _ in range(16)] for _ in range(64)]
        data = bytearray(0x40000)
        order = [(c, int(i)) for c, i in re.findall(r'([XYZ])(\d)', 'X0Z0Y0X1Z1Y1X2Z2Y2X3Z3Y3X4')]
        for z in range(64):
            for y in range(16):
                for x in range(16):
                    at = {'X': x, 'Y': y, 'Z': z}
                    off = sum((at[c] >> i & 1) << n for n, (c, i) in enumerate(order))
                    c = block[z][y][x]
                    c = (c & 1) * 0xf800 | (c >> 1 & 1) * 0x7e0 | (c >> 2) * 0x1f
                    struct.pack_into('<HHI', data, z // 16 * 0x10000 + off * 8, c, 0, 0)
        self.qt.write_mem(self.pa + A, bytes(data))
        for n, z in enumerate((0, 15, 16, 37, 63)):
            code = CODE_TWICE + 0x1000 * (n + 1)
            words = COPY[:4] + [0x7e0c0280 + z, 0xf0000f10, 0x00020004] + COPY[6:]
            self.qt.write_mem(self.pa + code, struct.pack('<%dI' % len(words), *words))
            self.run_copy(self.image(B, 64, 64), src, 64, 64, code)
            want = b''.join(bytes(255 * (block[z][y // 4][x // 4] >> k & 1) for k in range(3)) +
                            b'\xff' for y in range(64) for x in range(64))
            self.assertEqual(self.qt.read_mem(self.pa + B, len(want)), want, z)
        if VULKAN:
            self.assertNotIn('runs in software', self.log.read_text(errors='replace'))
        self.healthy()

    def test_uint_volume(self):
        """3D image_load fetches slice 2 as raw UINT and bounds-checks Z."""
        w, h = 64, 16
        data = struct.pack('<4I', 0x7f800123, 1, 0xffffffff, 0x80000000) * (w * h // 4)
        self.qt.write_mem(self.pa + A, bytes(len(data) * 2) + data)
        code = CODE_TWICE + 0x100
        # v6 = 2, dim=3D, dmask=R. The result is stored as R32_UINT.
        words = COPY[:4] + [0x7e0c0282, 0xf0000110, 0x00020004] + COPY[6:]
        self.qt.write_mem(self.pa + code, struct.pack('<%dI' % len(words), *words))
        for depth in (3, 2):
            src = self.image(A, w, h, 0, 20, 0x204)
            src[3] = 10 << 28 | 0x204
            src[4] = depth - 1
            self.qt.write_mem(self.pa + B, b'\x55' * len(data))
            self.run_copy(self.image(B, w, h, 0, 20, 0x204), src, w, h, code)
            self.assertEqual(self.qt.read_mem(self.pa + B, len(data)),
                             data if depth == 3 else bytes(len(data)))
        self.healthy()

    def test_uint_layers(self):
        """Integer texels of one slice of an array, bit for bit (RE3 0x802825e00: R8 and RG8 arrays)."""
        w, h, pitch = 64, 16, 256
        for n, (fmt, bpe, sel) in enumerate(((5, 1, 0x204), (18, 2, 0x22c), (20, 4, 0x204), (6, 1, 0x204))):
            size = pitch * h
            data = self.fill_random(A, size * 4)
            for z, first in ((0, 0), (2, 0), (1, 2), (3, 0)):
                code = CODE_TWICE + 0x1000 * (n * 4 + z + 1)
                words = COPY[:4] + [0x7e0c0280 + z, 0xf0000f28, 0x00020004] + COPY[6:]      # v6 = z, 2D array
                self.qt.write_mem(self.pa + code, struct.pack('<%dI' % len(words), *words))
                src = self.image(A, w, h, 0, fmt, sel)
                src[3] = src[3] & 0x0fffffff | 13 << 28
                src[4] = 3 | first << 16
                self.qt.write_mem(self.pa + B, b'\x55' * size)
                self.run_copy(self.image(B, w, h, 0, fmt, sel), src, w, h, code)
                got = self.qt.read_mem(self.pa + B, size)
                for y in range(h):
                    at = y * pitch
                    want = data[(z + first) * size + at:][:w * bpe]
                    self.assertEqual(got[at:at + w * bpe], want, (fmt, z, first, y))
        if VULKAN:
            self.assertNotIn('runs in software', self.log.read_text(errors='replace'))
        self.healthy()

    def test_volume_rewrite(self):
        """A kept 3D texture is read again after a write to its last slice only."""
        w, h = 64, 16
        size = w * h * 4
        self.fill_random(A, size * 3)
        words = COPY[:4] + [0x7e0c0282, 0xf0000f10, 0x00020004] + COPY[6:]     # v6 = 2, 3D
        self.qt.write_mem(self.pa + CODE_TWICE + 0x100, struct.pack('<%dI' % len(words), *words))
        src = self.image(A, w, h)
        src[3] = 10 << 28 | src[3] & 0xfff
        src[4] = 2
        for i in range(4):
            data = bytes([i // 2 * 16 + 1, 2, 3, 4]) * (w * h)     # every second one is a repeat
            if i % 2 == 0:
                self.qt.write_mem(self.pa + A + 2 * size, data)
            self.qt.write_mem(self.pa + B, b'\x55' * size)
            self.run_copy(self.image(B, w, h), src, w, h, CODE_TWICE + 0x100)
            self.assertEqual(self.qt.read_mem(self.pa + B, size), data, i)
        self.healthy()

    def test_uint_gather_offset(self):
        """Gather red at (0.5, 0.5) plus (+1, -1), preserving all 32 bits."""
        w, h = 64, 16
        data = bytearray(w * h * 4)
        expected = (0x7f800123, 0xffffffff, 0x80000000, 0x12345678)
        for value, (x, y) in zip(expected, [(32, 7), (33, 7), (33, 6), (32, 6)]):
            struct.pack_into('<I', data, (y * w + x) * 4, value)
        self.qt.write_mem(self.pa + A, bytes(data))
        code = (COPY[:4] + [0xbe940380, 0xbe950380, 0xbe960380, 0xbe970380,
                            0x7e0c02ff, 0x3f01, 0x7e0e02f0, 0x7e1002f0,
                            0xf15c0108, 0x00a20006] + COPY[6:])
        self.qt.write_mem(self.pa + CODE_COPY, struct.pack(f'<{len(code)}I', *code))
        self.run_copy(self.image(B, w, h, 0, 75), self.image(A, w, h, 0, 20, 0x204), w, h)
        self.assertEqual(self.qt.read_mem(self.pa + B, w * h * 16),
                         struct.pack('<4I', *expected) * (w * h))
        self.healthy()

    def test_uint_sample(self):
        """image_sample_lz of integers takes the nearest texel, whatever the S# filter."""
        w, h = 64, 16
        data = self.fill_random(A, w * h * 16)
        # (x + 0.3) / 64, (y + 0.3) / 16: a filter would blend four texels here
        code = (COPY[:4] + [0xbe940380, 0xbe950380, 0xbe9603ff, 0x500000, 0xbe970380,
                            0x7e0c0d04, 0x7e0e0d05,
                            0x060c0cff, 0x3e99999a, 0x060e0eff, 0x3e99999a,
                            0x100c0cff, 0x3c800000, 0x100e0eff, 0x3d800000,
                            0xf09c0f08, 0x00a20006] + COPY[6:])
        self.qt.write_mem(self.pa + CODE_COPY, struct.pack(f'<{len(code)}I', *code))
        self.run_copy(self.image(B, w, h, 0, 75), self.image(A, w, h, 0, 75), w, h)
        self.assertEqual(self.qt.read_mem(self.pa + B, len(data)), data)
        self.healthy()

    def test_store_mip(self):
        """Store level 1 in a three-level chain. Preserve levels 2 and 0."""
        w, h = 64, 16
        data = self.fill_random(A, w * h * 4)
        dst = self.image(B, w * 2, h * 2)
        dst[3] |= 1 << 12 | 1 << 16
        dst[5] |= 2 << 4
        prefix, suffix = b'\x55' * (256 * 8), b'\xaa' * (512 * 32)
        before = prefix + bytes(len(data)) + suffix
        self.qt.write_mem(self.pa + B, before)
        self.run_copy(dst, self.image(A, w, h), w, h)
        self.assertEqual(self.qt.read_mem(self.pa + B, len(before)), prefix + data + suffix)
        self.healthy()

    def test_in_place(self):
        width, height = 128, 64
        data = self.fill_random(A, width * height * 4)
        image = self.image(A, width, height)
        self.run_copy(image, image, width, height)
        self.assertEqual(self.qt.read_mem(self.pa + A, len(data)), data)
        self.healthy()

    def test_loads_what_it_stored(self):
        width, height = 64, 16
        data = self.fill_random(A, width * height * 4)
        self.run_copy(self.image(B, width, height), self.image(A, width, height),
                      width, height, CODE_TWICE)
        want = bytearray(data)
        want[0::4], want[2::4] = data[2::4], data[0::4]
        self.assertEqual(self.qt.read_mem(self.pa + B, len(data)), bytes(want))
        self.healthy(software_allowed=True)

    def test_two_in_place(self):
        """Two images rewritten in turn, neither loaded again after its own store."""
        width, height = 64, 16
        swap = [0x7e0c0300, 0x7e000302, 0x7e040306]
        load_dst, store_src = [0xf0000f08, 0x00000004], [0xf0200f08, 0x00020004]
        code = (COPY[:6] + [0xbf8c3f70] + swap + store_src +
                load_dst + [0xbf8c3f70] + swap + [0xf0200f08, 0x00000004, 0xbf810000])
        self.qt.write_mem(self.pa + CODE_TWICE + 0x1000, struct.pack(f'<{len(code)}I', *code))
        data = [self.fill_random(A, width * height * 4), None]
        data[1] = bytes(reversed(data[0]))
        self.qt.write_mem(self.pa + B, data[1])
        self.run_copy(self.image(B, width, height), self.image(A, width, height),
                      width, height, CODE_TWICE + 0x1000)
        for at, old in zip((A, B), data):
            want = bytearray(old)
            want[0::4], want[2::4] = old[2::4], old[0::4]
            self.assertEqual(self.qt.read_mem(self.pa + at, len(old)), bytes(want))
        self.healthy()

    def test_in_place_loop(self):
        """The second turn of a loop loads what the first one stored."""
        width, height = 64, 16
        data = self.fill_random(A, width * height * 4)
        body = [0xf0000f08, 0x00000004, 0xbf8c3f70, 0x7e0c0300, 0x7e000302, 0x7e040306,
                0xf0200f08, 0x00000004, 0xbf8c0000,
                0x80948114, 0xbf078014]             # s20 -= 1, s20 != 0
        for turns in (1, 2, 3):
            code = (COPY[:4] + [0xbe940380 + turns] + body +
                    [0xbf850000 | (-len(body) - 1) & 0xffff, 0xbf810000])
            at = CODE_TWICE + 0x1000 * (turns + 1)
            self.qt.write_mem(self.pa + at, struct.pack(f'<{len(code)}I', *code))
            self.qt.write_mem(self.pa + A, data)
            image = self.image(A, width, height)
            self.run_copy(image, image, width, height, at)
            want = bytearray(data)
            if turns & 1:
                want[0::4], want[2::4] = data[2::4], data[0::4]
            self.assertEqual(self.qt.read_mem(self.pa + A, len(data)), bytes(want), turns)
        self.healthy(software_allowed=True)

    @unittest.skipUnless(VULKAN, 'measures the host GPU backend')
    def test_time(self):
        """The compositor's largest copy fits in the 50 ms the kernel gives a GPU."""
        width, height = 2560, 1440
        size = width * height * 4
        for i in range(1, 17):          # 32 MiB more behind the 2 MiB window
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * 17 - 1)
        self.reg(0x2880 + 2, 7)
        src, dst = 0x200000, 0x1200000
        row = random.Random(1).randbytes(width * 4 + 1440 * 4)
        row = finite(row)
        data = b''.join(row[y * 4:y * 4 + width * 4] for y in range(height))
        for at in range(0, size, 1 << 20):
            self.qt.write_mem(self.pa + src + at, data[at:at + (1 << 20)])
        args = (self.image(dst, width, height, 0, R11G11B10F),
                self.image(src, width, height, 0, R11G11B10F), width, height)
        self.run_copy(*args)            # compiles, and grows the buffers
        time.sleep(2.2)                 # the profiler reports every 2 s
        self.run_copy(*args)
        skip = len(self.log.read_text(errors='replace'))
        for _ in range(8):
            self.run_copy(*args)
        time.sleep(2.2)
        self.run_copy(*args)
        for at in range(0, size, 1 << 20):
            self.assertEqual(self.qt.read_mem(self.pa + dst + at, min(1 << 20, size - at)),
                             data[at:at + (1 << 20)], hex(at))
        log = self.log.read_text(errors='replace')[skip:]
        steps = {}
        for name, n, ms in re.findall(r' (cs[\w-]*|tex[\w-]*)=(\d+)/(\d+)ms', log):
            old = steps.get(name, (0, 0))
            steps[name] = old[0] + int(n), old[1] + int(ms)
        count, spent = steps['cs']
        print('%dx%d: %.1f ms each; %s' % (width, height, spent / count, steps))
        self.assertGreaterEqual(count, 8, log[-800:])
        self.assertLess(spent / count, 50)
        self.healthy()


def finite(data):
    """10_11_11_FLOAT texels without infinities and NaNs, which a copy may change."""
    return bytes(b & (0xff, 0xfb, 0xdf, 0x7f)[i & 3] for i, b in enumerate(data))


def ufloat(bits, mantissa):
    """f32 bits as an unsigned float with 5 exponent bits, rounded to zero."""
    if bits & 0x7fffffff > 0x7f800000:
        return 31 << mantissa | 1
    if bits & 0x80000000:
        return 0
    if bits == 0x7f800000:
        return 31 << mantissa
    value = Fraction(struct.unpack('<f', struct.pack('<I', bits))[0])
    exp = 1
    while value >= Fraction(2) ** (exp - 14) and exp < 31:
        exp += 1
    if exp == 31:
        return (31 << mantissa) - 1
    step = Fraction(2) ** (exp - 15 - mantissa)
    got = int(value / step)
    return got if exp == 1 else (exp - 1 << mantissa) + got


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(CsImageStore(name) for name in
                              ('test_copy', 'test_convert', 'test_packed', 'test_dcc', 'test_dcc_source_cleared', 'test_in_place', 'test_uint_fetch', 'test_sint_formats',
                               'test_uint_gather_offset', 'test_uint_sample', 'test_uint_volume', 'test_uint_layers', 'test_volume_rewrite', 'test_sw9_volume', 'test_bc1_volume',
                               'test_array_mip_tail', 'test_store_mip',
                               'test_red_store', 'test_red_store_4k',
                               'test_snorm_store', 'test_snorm_store_4k',
                               'test_loads_what_it_stored', 'test_two_in_place',
                               'test_in_place_loop', 'test_time'))


if __name__ == '__main__':
    unittest.main()
