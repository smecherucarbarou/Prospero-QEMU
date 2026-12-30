# SPDX-License-Identifier: MIT
"""Cross-check looping wave64 groups and MTBUF OFFEN loads on both backends."""
import os
import random
import struct
import unittest
from unittest import mock

from prospero.tests import test_gpu_f16 as f


class TestWaveSplit(f.Base):
    def test_float_class(self):
        values = [0x7f800001, 0x7fc00000, 0xff800000, 0xbf800000, 0x80000001,
                  0x80000000, 0, 1, 0x3f800000, 0x7f800000]
        values += values[:6]
        ops = [(i, f.vop3(0x88, f.VCC, f.FL, f.LIT) + [1 << i] +
                f.vop3(0x101, f.R, 128, 129, f.VCC)) for i in range(10)]
        with mock.patch.object(f, 'F', values):
            sw, vk = self.on_both_backends(lambda: self.compute(f.compute_shader(ops), ops))
        for i in range(10):
            self.assertEqual(sw[i], [int(k % 10 == i) for k in range(16)])
            self.assertEqual(vk[i], sw[i])

    def run_program(self, program, groups, components, source, selector, stride=1):
        size = 256 * groups * components
        self.qt.write_mem(f.INPUT, source)
        self.qt.write_mem(f.SHADER, f.eng.pack(program + [0xbf810000, 0xbf9f0000]))
        self.qt.write_mem(f.DATA, f.eng.pack([0xdeadbeef] * size))
        self.qt.write_mem(f.DONE, bytes(4))
        ring = f.ib.pkt3(0x76, [0x207, 256, 1, 1])
        ring += f.ib.pkt3(0x76, [0x20c, f.SHADER >> 8, 0])
        ring += f.ib.pkt3(0x76, [0x212, 0, (8 << 1) | (1 << 7)])
        ring += f.ib.pkt3(0x76, [0x240, f.DATA, components * 4 << 16,
                                 256 * groups, 0x1014fac,
                                 f.INPUT, stride << 16, len(source), selector])
        ring += f.ib.pkt3(0x15, [groups, 1, 1, 1])
        ring += f.ib.write_data(f.DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.state()['cp']['blocker'], '')
        self.assertEqual(self.qt.read_mem(f.DONE, 4), f.eng.pack([0x600dcafe]))
        return list(struct.unpack(f'<{size}I', self.qt.read_mem(f.DATA, size * 4)))

    def test_wave_loops(self):
        # s8 = guest group X. Waves take 1, 2, 3 and 4 iterations.
        code = (f.vop1(1, 3, 8) + f.vop2(0x1a, 3, 136, f.V(3)) +
                f.vop2(0x25, 3, f.V(3), f.V(0)) +
                f.vop2(0x16, 2, 134, f.V(0)) +
                f.vop1(2, 12, f.V(2)) + [0x800c810c, 0xbe8d0380] +
                f.vop1(1, 8, 128))
        loop = f.vop2(0x25, 8, 129, f.V(8)) + [0x800d810d, 0xbf0a0c0d]
        code += loop + [0xbf850000 | ((-len(loop) - 1) & 0xffff)]
        code += f.vop2(0x25, 8, f.V(0), f.V(8))
        for delta in (1, 2, 4, 8):
            code += f.vop2(0x1c, 8, 250, f.V(8)) + [0xff011008 | (delta << 8)]
        code += [0xe0702000, 0x80000803]
        expected = []
        for i in range(256):
            if i % 16 == 0:
                acc = 0
            acc |= i + 1 + i // 64
            expected.append(acc)
        with mock.patch.dict(os.environ, PROSPERO_EXPERIMENTAL_SPLIT_WAVES='1'):
            sw, vk = self.on_both_backends(
                lambda: self.run_program(code, 2, 1, bytes(16), 0x30005004))
        self.assertEqual(sw, expected * 2)
        self.assertEqual(vk, sw)

    def test_wave_loop_masks(self):
        """Lane masks and V_READLANE in a loop that each wave runs its own number of times."""
        # v3 = where the lane stores; s12 = 1 + the wave's number; v5 += v0 each time
        code = (f.vop1(1, 3, 8) + f.vop2(0x1a, 3, 136, f.V(3)) +
                f.vop2(0x25, 3, f.V(3), f.V(0)) +
                f.vop2(0x16, 2, 134, f.V(0)) + f.vop1(2, 12, f.V(2)) +
                [0x800c810c, 0xbe8d0380] + f.vop1(1, 5, 128) +
                f.vop1(1, 8, 128) + f.vop1(1, 9, 128))
        loop = (f.vop2(0x25, 5, f.V(0), f.V(5)) + f.vop2(0x1b, 6, 143, f.V(5)) +
                f.vop3(0xc1, 14, f.V(6), 135) +         # V_CMP_LT_U32 s[14:15]
                f.vop3(0x360, 16, f.V(5), 128 + 37) +   # V_READLANE_B32 s16
                f.vop2(0x25, 8, 14, f.V(8)) + f.vop2(0x1d, 9, 15, f.V(9)) +
                f.vop2(0x25, 9, 16, f.V(9)) + [0x800d810d, 0xbf0a0c0d])
        code += loop + [0xbf850000 | ((-len(loop) - 1) & 0xffff)]
        for ch in range(2):
            code += [0xe0702000 + ch * 4, 0x80000003 | (8 + ch) << 8]
        expected = []
        for wave in range(4):
            low = high = 0
            for k in range(1, wave + 2):
                mask = sum(1 << i for i in range(64) if (k * (wave * 64 + i) & 15) < 7)
                low = low + (mask & 0xffffffff) & 0xffffffff
                high = (high ^ mask >> 32) + k * (wave * 64 + 37) & 0xffffffff
            expected += [low, high] * 64
        with mock.patch.dict(os.environ, PROSPERO_EXPERIMENTAL_SPLIT_WAVES='1'):
            sw, vk = self.on_both_backends(
                lambda: self.run_program(code, 2, 2, bytes(16), 0x30005004))
        self.assertEqual(sw, expected * 2)
        self.assertEqual(vk, sw)

    def test_mtbuf_unorm8(self):
        source = bytes(range(256))
        code = [0xe8081000, 0x80010800, 0xbf8c3f70, 0xe0702000, 0x80000800]
        sw, vk = self.on_both_backends(
            lambda: self.run_program(code, 1, 1, source, 0x30005fac))
        expected = list(struct.unpack('<256I', struct.pack('<256f', *(i / 255 for i in source))))
        self.assertEqual(sw, expected)
        self.assertEqual(vk, sw)

    def test_mtbuf_offen(self):
        # v9 is both a byte offset and a load destination. Exercise each
        # alignment, packed RGB, subnormals, infinities and NaNs.
        source = bytes(range(248)) + bytes.fromhex('c0073ef8ffffffff0000803f')
        code = f.vop1(1, 9, f.V(0)) + [0xe9221000, 0x80010809, 0xbf8c3f70]
        for ch in range(3):
            code += [0xe0702000 + ch * 4, 0x80000000 | ((8 + ch) << 8)]

        def unpack(bits, shift):
            half = bits << shift
            if half > 0x7c00:
                return 0x7fc00000
            value, = struct.unpack('<e', struct.pack('<H', half))
            return struct.unpack('<I', struct.pack('<f', value))[0]

        expected = []
        for i in range(256):
            w, = struct.unpack_from('<I', source, i)
            expected.extend([unpack(w & 2047, 4), unpack((w >> 11) & 2047, 4),
                             unpack(w >> 22, 5)])
        # XYZW, and X000: a V# for single dwords does not say what the others are
        for word3 in (0x30005fac, 0x30005004):
            sw, vk = self.on_both_backends(
                lambda: self.run_program(code, 1, 3, source, word3))
            self.assertEqual(sw, expected)
            self.assertEqual(vk, sw)

    def test_mtbuf_offen_floats(self):
        """Formats of one to four 32-bit floats, at every byte offset; past the end 0."""
        rng = random.Random(3)
        source = rng.randbytes(256)
        one = 0x3f800000
        for fmt, words, count in ((22, 1, 1), (64, 2, 2), (64, 2, 4), (74, 3, 3), (77, 4, 4)):
            for sel in (0xfac, 0x7ee, 0x004 | 1 << 3):      # of the V#: ignored
                code = f.vop1(1, 9, f.V(0))
                code += [0xe8001000 | fmt << 19 | count - 1 << 16, 0x80010809, 0xbf8c3f70]
                for ch in range(count):
                    code += [0xe0702000 + ch * 4, 0x80000000 | ((8 + ch) << 8)]
                expected = []
                for i in range(256):
                    texel = [0, 0, 0, one]
                    fits = i + words * 4 <= 256
                    if fits:
                        texel[:words] = struct.unpack_from('<%dI' % words, source, i)
                    expected += texel[:count] if fits else [0] * count
                sw, vk = self.on_both_backends(
                    lambda: self.run_program(code, 1, count, source, 0x30005000 | sel, stride=0))
                self.assertEqual(sw, expected, (fmt, count, hex(sel)))
                self.assertEqual(vk, sw, (fmt, count, hex(sel)))

    def test_mtbuf_records(self):
        """Loads and stores by record: the V# has no say in the order either."""
        rng = random.Random(5)
        source = [rng.getrandbits(32) & 0xfbdfffff & ~(1 << 10) for _ in range(256)]
        load = [0xe8002000 | 36 << 19 | 2 << 16, 0x80010800, 0xbf8c3f70]
        for ch in range(3):
            load += [0xe0702000 + ch * 4, 0x80000000 | (8 + ch) << 8]
        loaded = []
        for word in source:
            for half in (word << 4 & 0x7ff0, word >> 7 & 0x7ff0, word >> 17 & 0x7fe0):
                if half & 0x7fff > 0x7c00:      # a NaN: Python versions differ
                    loaded.append(0x7fc00000)
                    continue
                loaded += struct.unpack('<I', struct.pack('<f', *struct.unpack(
                    '<e', struct.pack('<H', half))))
        # x = index, y = 1, z = index
        store = f.vop1(6, 8, f.V(0)) + f.vop1(1, 9, 242) + f.vop1(6, 10, f.V(0))
        store += [0xe8002000 | 36 << 19 | 6 << 16, 0x80010800, 0xe0702000, 0x80000800]
        for word3 in (0x30005fac, 0x30005004, 0x30005f2e):
            sw, vk = self.on_both_backends(lambda: self.run_program(
                load, 1, 3, struct.pack('<256I', *source), word3, stride=4))
            self.assertEqual(sw, loaded, hex(word3))
            self.assertEqual(vk, sw, hex(word3))

            def stored():
                self.run_program(store, 1, 1, bytes(1024), word3, stride=4)
                return list(struct.unpack('<256I', self.qt.read_mem(f.INPUT, 1024)))
            sw, vk = self.on_both_backends(stored)
            for n in (1, 2, 32, 128):       # exact in 5 and 6 bits
                x = struct.unpack('<H', struct.pack('<e', n))[0]
                self.assertEqual(sw[n], x >> 4 | 0x3c0 << 11 | x >> 5 << 22, hex(word3))
            self.assertEqual(vk, sw, hex(word3))


def load_tests(loader, tests, pattern):
    return unittest.TestSuite(TestWaveSplit(n) for n in vars(TestWaveSplit)
                              if n.startswith('test_'))
