# SPDX-License-Identifier: MIT
"""Compute stores to array layers and to levels of a mip chain run on the host
GPU. RE3's reflection filter writes the faces of a cube as a 2D array; the
software path cannot read its BC6 source, and the queue stopped (run 453).
"""
import unittest

from prospero.tests import test_gpu_cs_image_store as base

A, B, VULKAN = base.A, base.B, base.VULKAN
LAYERS, SLICES, LEVELS = 0x10800, 0x10900, 0x10b00
FMT = base.FLOAT4

# local 8x8, s0-s7 destination, s8-s15 source, s16-s18 TGID: every slice gets
# the source with its own slice number in red
LAYERED = [0xd7460004, 0x04010610,      # v_lshl_add_u32 v4, s16, 3, v0
           0xd7460005, 0x04050611,      # v_lshl_add_u32 v5, s17, 3, v1
           0x7e0c0212,                  # v_mov_b32 v6, s18
           0xf0000f08, 0x00020004,      # image_load v[0:3], v[4:5], s[8:15]
           0xbf8c3f70,                  # s_waitcnt
           0x7e000d06,                  # v_cvt_f32_u32 v0, v6
           0xf0200f28, 0x00000004,      # image_store v[0:3], v[4:6], s[0:7] 2D array
           0xbf810000]

# the same groups copy each slice of an array
SLICED = LAYERED[:4] + [0x7e0c0212, 0xf0000f28, 0x00020004, 0xbf8c3f70,
                        0xf0200f28, 0x00000004, 0xbf810000]


# level s18 of the source goes to slice s18
BY_LEVEL = LAYERED[:4] + [0x7e0c0212, 0xf0040f08, 0x00020004, 0xbf8c3f70,    # image_load_mip
                          0xf0200f28, 0x00000004, 0xbf810000]


class CsLayers(base.CsImageStore):
    def setUp(self):
        super().setUp()
        self.qt.write_mem(self.pa + SLICES, base.struct.pack('<%dI' % len(SLICED), *SLICED))
        self.qt.write_mem(self.pa + LEVELS, base.struct.pack('<%dI' % len(BY_LEVEL), *BY_LEVEL))
        self.qt.write_mem(self.pa + LAYERS, base.struct.pack('<%dI' % len(LAYERED), *LAYERED))

    def layered(self, dst, src, width, height, slices, code=LAYERS):
        self.count += 1
        words = self.set_sh(0x2e07, 8, 8, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        words += self.set_sh(0x2e13, 16 << 1 | 7 << 7 | 1 << 11)
        words += self.set_sh(0x2e40, *dst, *src)
        self.fenced(words + base.pkt3(0x15, [(width + 7) // 8, (height + 7) // 8, slices, 0x8005]))

    def on_host(self):
        if VULKAN:
            self.assertNotIn('runs in software', self.log.read_text(errors='replace'))

    def source(self, off, width, height):
        """RGBA8, rows of 256 bytes."""
        return self.fill_random(off, 256 * height)

    def test_layers(self):
        """Layers 1 to 3 of four are stored; layer 0 and the padding stay."""
        width, height, pitch = 24, 16, 256
        data = self.source(A, width, height)
        self.qt.write_mem(self.pa + B, b'\x55' * (pitch * height * 5))
        dst = self.image(B, width, height, 0, base.RGBA8)
        dst[3] = dst[3] & 0x0fffffff | 13 << 28
        dst[4] = 3 | 1 << 16            # last layer 3, first layer 1
        # one slice of groups too many: dropped
        self.layered(dst, self.image(A, width, height), width, height, 4)
        got = self.qt.read_mem(self.pa + B, pitch * height * 5)
        want = bytearray(b'\x55' * len(got))
        for z in range(3):
            for y in range(height):
                at, src = (z + 1) * pitch * height + y * pitch, y * pitch
                row = bytearray(data[src:src + width * 4])
                row[::4] = bytes([min(z, 1) * 255]) * width
                want[at:at + width * 4] = row
        self.assertEqual(got, bytes(want))
        self.on_host()
        self.healthy()

    def test_array_slices(self):
        """RE3's shadow array: a few slices are drawn between two reads. Only
        those are read again, and every slice shows what memory holds."""
        size, slices, pages, r32f = 1024, 6, 14, 22
        for i in range(1, pages):
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * pages - 1)
        self.reg(0x2880 + 2, 7)
        for mode in 24, 27:
            tiles = [base.finite32(base.random.Random(mode * 8 + z).randbytes(0x10000))
                     for z in range(slices)]
            src = self.image(B, size, size, mode, r32f, 0x204)
            src[3] = src[3] & 0x0fffffff | 13 << 28
            src[4] = slices - 1
            dst = self.image(A, 128, 128, 0, r32f, 0x204)
            dst[3] = dst[3] & 0x0fffffff | 13 << 28
            dst[4] = slices - 1
            seen = []
            for step, new in enumerate((range(slices), (), (2, 5), (0,), ())):
                for z in new:
                    if step:
                        tiles[z] = tiles[z][4:] + tiles[z][:4]
                    self.qt.write_mem(self.pa + B + z * size * size * 4, tiles[z])
                self.qt.write_mem(self.pa + A, bytes(0x10000 * slices))
                self.layered(dst, src, 128, 128, slices, SLICES)
                got = self.qt.read_mem(self.pa + A, 0x10000 * slices)
                for z in range(slices):
                    tile = got[z << 16:(z + 1) << 16]
                    self.assertEqual(sorted(base.struct.iter_unpack('<I', tile)),
                                     sorted(base.struct.iter_unpack('<I', tiles[z])),
                                     (mode, step, z))
                    if mode == 27:
                        self.assertEqual(tile, bytes(base.untile_sw27(tiles[z], 128, 128, 128)),
                                         (step, z))
                if VULKAN and mode == 24:
                    log = self.log.read_text(errors='replace')
                    seen.append('detiling on the GPU' in log)
            if seen:            # a whole array is decoded on the CPU
                self.assertEqual(seen, [False, False, True, True, True])
        self.on_host()
        self.healthy()

    def test_one_slice(self):
        """RE3's shadow maps: a store to one slice of an array, by a program
        for 2D images and by one for arrays. The other slices stay."""
        size, slices, r32f = 128, 4, 22
        for mode in 24, 27:
            for code in base.CODE_COPY, LAYERS:
                self.qt.write_mem(self.pa + B, b'\x55' * (slices << 16))
                fmt, sel = (r32f, 0x204) if code == base.CODE_COPY else (base.RGBA8, 0xfac)
                raw = base.finite32(base.random.Random(mode).randbytes(size * size * 4))
                rows = b''.join(raw[y * size * 4:(y + 1) * size * 4] for y in range(size))
                self.qt.write_mem(self.pa + A, rows)
                dst = self.image(B, size, size, mode, fmt, sel)
                dst[3] = dst[3] & 0x0fffffff | 13 << 28
                dst[4] = 2 | 2 << 16
                src = self.image(A, size, size, 0, fmt, sel)
                if code == LAYERS:
                    self.layered(dst, src, size, size, 2)       # the second: dropped
                    rows = bytearray(rows)
                    rows[::4] = bytes(size * size)              # its slice number in red
                else:
                    self.run_copy(dst, src, size, size)
                got = self.qt.read_mem(self.pa + B, slices << 16)
                for z in 0, 1, 3:
                    self.assertEqual(got[z << 16:(z + 1) << 16], b'\x55' * 0x10000, (mode, code, z))
                tile = got[2 << 16:3 << 16]
                self.assertEqual(sorted(base.struct.iter_unpack('<I', tile)),
                                 sorted(base.struct.iter_unpack('<I', bytes(rows))), (mode, code))
        if VULKAN:              # kept on the host GPU, not stored texel by texel
            self.assertIn('stored from the host', self.log.read_text(errors='replace'))
        self.on_host()
        self.healthy()

    def test_sampled_chain(self):
        """RE3's depth pyramid: each level is stored by itself, then all of
        them are one texture. The host GPU loads it from what it wrote."""
        size, count, r32f, side = 256, 9, 22, 128
        out = B + 0x60000
        self.qt.write_mem(self.pa + B, bytes(0x60000))
        for turn in range(3):
            data = base.finite32(base.random.Random(turn).randbytes(size * size * 4))
            self.qt.write_mem(self.pa + A, data)
            self.qt.write_mem(self.pa + out, b'\xaa' * (side * side * 4 * count))
            words = []                  # all in one submission: nobody waits
            self.fenced = lambda w: words.extend(w + self.partial_flush())
            self.run_copy(self.levels(size, size, count, 0, r32f, 0x204),
                          self.image(A, size, size, 0, r32f, 0x204), size, size)
            for level in range(1, count):
                self.run_copy(self.levels(size, size, count, level, r32f, 0x204),
                              self.levels(size, size, count, level - 1, r32f, 0x204),
                              size >> level, size >> level)
            dst = self.image(out, side, side, 0, r32f, 0x204)
            dst[3] = dst[3] & 0x0fffffff | 13 << 28
            dst[4] = count - 1
            src = self.levels(size, size, count, 0, r32f, 0x204)
            src[3] |= (count - 1) << 16
            self.layered(dst, src, side, side, count, code=LEVELS)
            del self.fenced
            self.fenced(words)
            got = self.qt.read_mem(self.pa + out, side * side * 4 * count)
            for level in range(count):
                n = min(side, size >> level)
                for y in range(n):
                    at = level * side * side * 4 + y * side * 4
                    self.assertEqual(got[at:at + n * 4], data[y * size * 4:y * size * 4 + n * 4],
                                     (turn, level, y))
        if VULKAN:
            self.assertIn('256x256: 9 of 9 levels from guest memory',
                          self.log.read_text(errors='replace'))
        self.on_host()
        self.healthy()

    def levels(self, width, height, count, base_level, fmt=base.RGBA8, sel=0xfac):
        t = self.image(B, width, height, 27, fmt, sel)
        t[3] |= base_level << 12 | base_level << 16
        t[5] = (count - 1) << 4
        return t

    def test_mip_chain(self):
        """Read one level, store the next, down into the tail of the image."""
        size, count = 256, 9
        data = self.fill_random(A, size * size * 4)
        self.qt.write_mem(self.pa + B, bytes(0x80000))
        self.run_copy(self.levels(size, size, count, 0), self.image(A, size, size), size, size)
        for level in range(1, count):
            side = size >> level
            self.run_copy(self.levels(size, size, count, level),
                          self.levels(size, size, count, level - 1), side, side)
        # each level is the corner of the one above: read them all back
        for level in range(count):
            side = size >> level
            self.qt.write_mem(self.pa + A, b'\xaa' * (size * size * 4))
            self.run_copy(self.image(A, side, side), self.levels(size, size, count, level), side, side)
            pitch = max(256, side * 4)
            back = self.qt.read_mem(self.pa + A, pitch * side)
            for y in range(side):
                self.assertEqual(back[y * pitch:y * pitch + side * 4],
                                 data[y * size * 4:y * size * 4 + side * 4], (level, y))
        self.on_host()
        self.healthy()


    def test_layered_chain(self):
        """RE3 filters its reflections into each level of each slice of an array.

        The slice is folded into the address at every level, not only in a view
        that begins with the first one.
        """
        at, size, count, slices = 0x90000, 256, 5, 3
        span = 0x60000                          # of one slice, as AddrLib has it
        # Offsets of the first texel, as in test_array_mip_tail
        origins = (0x20000, 0x10000, 0x8400, 0x4800, 0x0800)

        def view(z, first, last):
            t = self.image(at, size, size, 27)
            t[3] = 13 << 28 | 27 << 20 | last << 16 | first << 12 | 0xfac
            t[4], t[5] = z | z << 16, (count - 1) << 4
            return t

        def code(n, words):
            where = LEVELS + 0x100 * (n + 1)
            self.qt.write_mem(self.pa + where, base.struct.pack('<%dI' % len(words), *words))
            return where
        store = code(0, base.COPY[:4] + [0x7e0c0280, 0xf0000f08, 0x00020004, 0xbf8c3f70,
                                         0xf0200f28, 0x00000004, 0xbf810000])
        self.qt.write_mem(self.pa + at, bytes(span * slices))
        data = {}
        for z in range(slices):
            for level in range(count):
                side = size >> level
                data[z, level] = base.random.Random(z * 8 + level).randbytes(side * side * 4)
                pitch = max(256, side * 4)
                rows = b''.join(data[z, level][y * side * 4:][:side * 4].ljust(pitch, b'\0')
                                for y in range(side))
                self.qt.write_mem(self.pa + A, rows)
                self.run_copy(view(z, level, level), self.image(A, side, side), side, side, store)
        for z in range(slices):
            for level, origin in enumerate(origins):
                # slice 1 turns bit 11 over, slice 2 bit 10
                where = self.pa + at + z * span + (origin ^ (z & 1) << 11 ^ (z & 2) << 9)
                self.assertEqual(self.qt.read_mem(where, 4), data[z, level][:4], (z, level))
        for z in range(slices):
            for level in range(count):
                side = size >> level
                pitch = max(256, side * 4)
                for first in {0, level}:
                    load = code(1 + z * count + level + (32 if first else 0),
                                base.COPY[:4] + [0x7e0c0280, 0x7e0e0280 + level - first,
                                                 0xf0040f28, 0x00020004] + base.COPY[6:])
                    self.qt.write_mem(self.pa + A, bytes(pitch * side))
                    self.run_copy(self.image(A, side, side), view(z, first, count - 1), side, side, load)
                    back = self.qt.read_mem(self.pa + A, pitch * side)
                    self.assertEqual(b''.join(back[y * pitch:][:side * 4] for y in range(side)),
                                     data[z, level], (z, level, first))
        self.on_host()
        self.healthy()


def load_tests(loader, tests, pattern):
    return unittest.TestSuite(CsLayers(n) for n in ('test_layers', 'test_array_slices', 'test_one_slice',
                                                  'test_mip_chain', 'test_sampled_chain',
                                                  'test_layered_chain'))


if __name__ == '__main__':
    unittest.main()
