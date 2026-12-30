# SPDX-License-Identifier: MIT
import struct
import unittest

from prospero.render_capture import describe, gcvm_context, packets, read_gcvm, untile_sw27


def words(*values):
    return struct.pack(f'<{len(values)}I', *values)


class TestRenderCapture(unittest.TestCase):
    def test_sw27_coverage_padding_and_xor(self):
        indices = words(*range(16384))
        full = untile_sw27(indices, 128, 128, 128)
        self.assertEqual(sorted(struct.unpack('<16384I', full)), list(range(16384)))
        self.assertEqual(full[:20], words(0, 1, 2, 3, 32))
        self.assertEqual(full[512:516], words(4))
        raw = indices + bytes(65536) * 2 + b'\x77' * (3 * 65536)
        image = untile_sw27(raw, 1, 129, 257, pbx=0x5a)
        self.assertEqual(image[:4], words(0x4a << 6))
        self.assertEqual(image[-4:], b'\x77' * 4)
        with self.assertRaises(ValueError):
            untile_sw27(indices[:-4], 128, 128, 128)
        with self.assertRaises(ValueError):
            untile_sw27(indices, 128, 128, 127)

    def test_crosses_discontiguous_pages(self):
        memory = bytearray(0x20000)
        for at, val in [(0x1000, 0x2005), (0x2008, 0x3005),
                        (0x3000, (1 << 59) | 0x4005),
                        (0x4000, 0x8027), (0x4008, 0xc027)]:
            struct.pack_into('<Q', memory, at, val)
        memory[0x9ffc:0xa000] = b'ABCD'
        memory[0xc000:0xc004] = b'EFGH'
        regs = {4 * 0x2882: 7, 4 * 0x28ef: 0x1005,
                4 * 0x290f: 0x40000, 4 * 0x292f: 0x40003}
        ctx = gcvm_context(regs, 2)

        def read(pa, n):
            return memory[pa:pa + n]

        data, extents = read_gcvm(read, ctx, 0x40001ffc, 8)
        self.assertEqual(data, b'ABCDEFGH')
        self.assertEqual(extents, [[0x9ffc, 4], [0xc000, 4]])
        for invalid in [0xc025, 0xc02f, 0xc027 | (1 << 51), 0xc027 | (1 << 43)]:
            struct.pack_into('<Q', memory, 0x4008, invalid)
            with self.assertRaises(ValueError):
                read_gcvm(read, ctx, 0x40001ffc, 8)
        with self.assertRaises(ValueError):
            read_gcvm(read, ctx, 0x40003ffc, 8)
        with self.assertRaises(ValueError):
            gcvm_context(regs, 15)

    def test_ib_draw_and_fence_fields(self):
        stream = words(0x80000000, 0xffff1000, 0xc0023f00, 0x1234,
                       0x14c0000f, 0x0f20000f, 0xc0016900, 0x318, 0xff20000,
                       0xc0012d01, 3, 2, 0xc0064900, 0, 0x42000000,
                       0x6000, 0xf, 1, 2, 0)
        ib, rt, draw, fence = describe(stream)
        self.assertEqual((ib['ib'], ib['dwords']), (0xf00001234, 15))
        self.assertEqual(rt['cb0'], {'0xa318': 0xff20000})
        self.assertEqual((draw['pos'], draw['predicated'], draw['draw']), (9, True, (3, 2)))
        self.assertEqual((fence['fence'], fence['size'], fence['expected']),
                         (0xf00006000, 8, 0x200000001))
        for bad in (stream[:-1], stream[:-4], words(0)):
            with self.assertRaises(ValueError):
                list(packets(bad))
