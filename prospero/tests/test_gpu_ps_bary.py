# SPDX-License-Identifier: MIT
"""Pixel shaders that interpolate by hand, spill SGPRs or store to memory.

RE3's scene shaders read the barycentrics in their VGPRs and the values that
the three vertices exported (FLAT_SHADE with bit 5 of OFFSET), keep SGPRs in
the lanes of a VGPR, and one marks visible objects in a buffer. All of them ran
in software, up to 4 s a draw (run 448). Checked on both backends.
"""
import struct
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_f16 as f
from prospero.tests import test_gpu_image_sample as img
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE, TABLE, CODE, SEEN = vs.SIZE, 0x5000, 0x3400, 0x6000
TEXTURE, STENCIL = 0x50000, 0x80000
EARLY, EXEC_ON_NOOP = 1 << 4, 1 << 10     # of DB_SHADER_CONTROL
PERSPECTIVE, LINEAR = 1 << 1, 1 << 5
MOV_P10, MOV_P20, MOV_P0 = 0, 1, 2
RAW = 1 << 10 | 1 << 5

VS = [0xe00c2000, 0x80000100,           # buffer_load_format_xyzw v1, v0 idxen
      0xe00c2010, 0x80000500,           # ... v5, at 16
      0xbf8c3f70,
      0xf80008cf, 0x04030201,                       # position
      0xf800020f, 0x08070605, 0xf800021f, 0x08070605, 0xbf810000]


def interp(op, dst, src, attr=0, chan=0):
    return 0xc8000000 | dst << 18 | op << 16 | attr << 10 | chan << 8 | src


def fmac(dst, a, b):
    return f.vop2(0x2b, dst, f.V(a), f.V(b))


REFERENCE = [0xbefc0302,                            # s_mov_b32 m0, s2
             interp(0, 2, 0), interp(1, 2, 1),
             *f.vop1(1, 3, f.V(2)), *f.vop1(1, 7, f.V(2)), *f.vop1(1, 10, 242),
             0xf800080f, 0x0a070302, 0xbf810000]
BY_HAND = [0xbefc0302,
           interp(2, 3, MOV_P0, 1), interp(2, 4, MOV_P10, 1), interp(2, 5, MOV_P20, 1),
           *f.vop2(4, 6, 242, f.V(0)), *f.vop2(4, 6, f.V(6), f.V(1)),   # 1 - i - j
           *f.vop2(8, 3, f.V(3), f.V(6)), *fmac(3, 4, 0), *fmac(3, 5, 1),
           interp(2, 7, MOV_P0), interp(2, 8, MOV_P10), interp(2, 9, MOV_P20),
           *fmac(7, 8, 0), *fmac(7, 9, 1),
           interp(0, 2, 0), interp(1, 2, 1), *f.vop1(1, 10, 242),
           0xf800080f, 0x0a070302, 0xbf810000]
# RE3's normals and tangents: a byte of each vertex's dword as red, green and blue
BYTES = [0xbefc0302, interp(2, 3, MOV_P0), interp(2, 4, MOV_P10), interp(2, 5, MOV_P20),
         *[w for i in range(3) for w in (*f.vop1(0x11 + i, 6 + i, f.V(3 + i)),
                                         *f.vop2(8, 6 + i, f.LIT, f.V(6 + i)), 0x3b808081)],
         *f.vop1(1, 9, 242), 0xf800080f, 0x09080706, 0xbf810000]
# s[8:15] = T#; by way of v40; image_load with the pixel's position
SPILL = [0xf40c0200, 0xfa000000,                    # s_load_dwordx8 s[8:15], s[0:1]
         0xbf8c0000,
         *[w for i in range(8) for w in f.vop3(0x361, 40, 8 + i, 128 + 3 * i)],
         *[0xbe800380 | 8 + i << 16 for i in range(8)],
         *f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)),
         *[w for i in range(8) for w in f.vop3(0x360, 8 + i, f.V(40), 128 + 3 * i)],
         0xf0000f08, 0x00020400,                    # image_load v[4:7], v[0:1], s[8:15]
         0xbf8c3f70, 0xf800080f, 0x07060504, 0xbf810000]


def shared_spill(peek=()):
    """v40 holds a coordinate before and after the SGPRs, which a loop saves once more."""
    save = [w for i in range(8) for w in f.vop3(0x361, 40, 8 + i, 128 + 3 * i)]
    return [0xf40c0200, 0xfa000000, 0xbf8c0000,
            *f.vop1(7, 40, f.V(0)), *f.vop1(1, 0, f.V(40)), *f.vop1(7, 1, f.V(1)),
            *save, *peek, 0xbe940380,                       # s_mov_b32 s20, 0
            *save, 0x80148114, 0xbf0a8214, 0xbf85ffed,      # while (++s20 < 2)
            *[0xbe800380 | 8 + i << 16 for i in range(8)],
            *[w for i in range(8) for w in f.vop3(0x360, 8 + i, f.V(40), 128 + 3 * i)],
            *f.vop1(1, 40, f.V(0)), *f.vop1(1, 41, f.V(1)),
            0xf0000f08, 0x00020428,                         # image_load v[4:7], v[40:41], s[8:15]
            0xbf8c3f70, 0xf800080f, 0x07060504, 0xbf810000]


BUFFERS = 20                                    # more than the 17 of RE3's largest materials
SUM = [*f.vop1(1, 2, 128),
       *[w for i in range(BUFFERS) for w in (
           0xf4080200, 0xfa000000 | 16 * i, 0xbf8c0000,     # s_load_dwordx4 s[8:11], s[0:1]
           0xe0300000, 0x80020300, 0xbf8c0000,              # buffer_load_dword v3, s[8:11]
           *f.vop2(0x25, 2, f.V(3), f.V(2)))],
       *f.vop1(6, 2, f.V(2)), *f.vop2(8, 2, f.LIT, f.V(2)), 0x3b808081,
       *f.vop1(1, 7, 242), 0xf800080f, 0x07020202, 0xbf810000]
# image_load of a 3D and of a 2D array image, added up
NULLS = [0xf40c0200, 0xfa000000, 0xbf8c0000,
         *f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)), *f.vop1(1, 2, 128),
         0xf0000f10, 0x00020400, 0xf0000f28, 0x00020800, 0xbf8c3f70,
         *[w for i in range(4) for w in f.vop2(3, 4 + i, f.V(4 + i), f.V(8 + i))],
         0xf800080f, 0x07060504, 0xbf810000]
DEPTH = 0x90000
# the shader of RE3 that marks what is visible
SEEN_PS = [0xf8001890, 0, 0xbfa00001, 0xbefc0302, 0xbe82047e, 0xc8020002, 0x7e080500,
           0x7d040004, 0x7e02026a, 0x7e04026b, 0xbf8cff0f, 0x7daa0004, 0xbf89fff9, 0xbefe0402,
           0xd7660002, 0x10102, 0xd7650001, 0x20501, 0x7da40280, 0xbf880008, 0x360000c4,
           0x7e0202ff, 0xffff, 0xf4080100, 0xfa000000, 0xbf8cc07f, 0xe0701000, 0x80010100,
           0xbf810000]


class Base(vs.Base):
    def picture(self, code, addr, cntl=(0, RAW | 1), values=(0.0, 1.0, 0.25), w=(1.0, 4.0, 2.0),
                users=None, target=True, setup=None, state=None):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(VS))
        self.qt.write_mem(pa + CODE, eng.pack(code))
        corners = ((-1, -1), (3, -1), (-1, 3))
        self.qt.write_mem(pa + vs.VERTS, b''.join(
            struct.pack('<4f', x * q, y * q, 0, q) +
            (struct.pack('<4f', v, 0, 0, 0) if isinstance(v, float) else eng.pack([v, 0, 0, 0]))
            for (x, y), q, v in zip(corners, w, values)))
        if setup:
            setup(va, pa)
        users = users(va) if users else [0, 0, 0]
        self.qt.write_mem(pa + vs.TARGET, vs.OLD * SIZE * SIZE)
        self.qt.write_mem(pa + vs.FENCE, bytes(4))
        vsharp = [va + vs.VERTS, 32 << 16, 3,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 77 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x69, [0x1b1, 1 << 1])         # two parameters
        words += ib.pkt3(0x69, [0x191, *cntl])
        words += ib.pkt3(0x69, [0x1b3, addr, addr])
        words += ib.pkt3(0x69, [0x318, (va + vs.TARGET) >> 8 if target else 0, 7,
                                SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [7, SIZE - 1 << 16 | SIZE - 1])  # DB_DEPTH_SIZE_XY
        words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        words += ib.pkt3(0x76, [8, (va + CODE) >> 8, 0, 0, len(users) << 1, *users])
        words += state(va) if state else []
        words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]), self.state())
        self.pa = pa
        return self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4)

    def by_hand(self):
        for addr in (PERSPECTIVE, LINEAR):
            with self.subTest(addr=addr):
                want = self.picture(REFERENCE, addr)[2::4]
                got = self.picture(BY_HAND, addr)
                self.assertGreater(len(set(want)), 100)
                for name, chan in (('v_interp', 2), ('raw', 1), ('differences', 0)):
                    worst = max(abs(a - b) for a, b in zip(want, got[chan::4]))
                    self.assertLessEqual(worst, 1, name)

    def bytes_(self):
        """As numbers these are tiny: nothing may flush them to 0 on the way."""
        for values in ((0x00112233, 0x00445566, 0x00778899), (0x000000ff, 0x00007f01, 0x007f0000),
                       (0x80402010, 0x7fc0a0b0, 0xff8000c0)):
            got = self.picture(BYTES, PERSPECTIVE, cntl=(RAW, RAW | 1), values=values)
            red, green, blue = (values[v] >> 8 * v & 0xff for v in range(3))
            self.assertEqual(got, bytes([blue, green, red, 255]) * SIZE * SIZE)

    def spill(self, code=SPILL):
        data = b''.join(bytes([x * 3, y * 3, x ^ y, 255]) for y in range(SIZE) for x in range(SIZE))

        def setup(va, pa):
            self.qt.write_mem(pa + TEXTURE, data)
            self.qt.write_mem(pa + TABLE, eng.pack(img.tsharp(va + TEXTURE, SIZE, SIZE)))
        got = self.picture(code, 3 << 8, users=lambda va: [va + TABLE, 0], setup=setup)
        self.assertEqual([got[i::4] for i in (2, 1, 0, 3)], [data[i::4] for i in range(4)])

    def buffers(self):
        def setup(va, pa):
            self.qt.write_mem(pa + TABLE, eng.pack([w for i in range(BUFFERS) for w in
                                                    (va + SEEN + 64 * i, 0, 4, 0x20 << 12 | 0xfac)]))
            for i in range(BUFFERS):
                self.qt.write_mem(pa + SEEN + 64 * i, eng.pack([i + 1]))
        got = self.picture(SUM, 3 << 8, users=lambda va: [va + TABLE, 0], setup=setup)
        self.assertEqual(got, bytes([210, 210, 210, 255]) * SIZE * SIZE)

    def null_layers(self):
        """A descriptor of zeros reads as zeros in every channel, whatever its kind."""
        got = self.picture(NULLS, 3 << 8, users=lambda va: [va + TABLE, 0],
                           setup=lambda va, pa: self.qt.write_mem(pa + TABLE, bytes(32)))
        self.assertEqual(got, bytes(4) * SIZE * SIZE)

    def depth_samples(self):
        """RE3's 128x64 shadow map with four samples: two 64 KiB tiles of 64x64 pixels, no more."""
        def state(va):
            at = (va + DEPTH) >> 8
            return (ib.pkt3(0x69, [0x010, 0x18b, 0, at, 0, at, 0]) +
                    ib.pkt3(0x69, [7, 63 << 16 | 127]) + ib.pkt3(0x69, [0x8f, 0]) +
                    ib.pkt3(0x69, [0x200, 2 | 4 | 7 << 4]))         # test, write, ALWAYS
        self.picture([0xbf810000], PERSPECTIVE, target=False, state=state,
                     setup=lambda va, pa: self.qt.write_mem(pa + DEPTH, b'\x11' * 0x40000))
        got = self.qt.read_mem(self.pa + DEPTH, 0x40000)
        self.assertEqual(got[:0x10000].count(0), 0x10000)
        self.assertEqual(got[0x10000:].count(0x11), 0x30000)

    def seen(self):
        def setup(va, pa):
            self.qt.write_mem(pa + TABLE, eng.pack([va + SEEN, 0, 64, 0x20 << 12 | 0xfac]))
            self.qt.write_mem(pa + SEEN, bytes(64))
        for offset in (8, 40):
            self.picture(SEEN_PS, PERSPECTIVE, values=(offset,) * 3, target=False,
                         users=lambda va: [va + TABLE, 0, 0], setup=setup)
            want = [0xffff if i * 4 == offset else 0 for i in range(16)]
            self.assertEqual(self.qt.read_mem(self.pa + SEEN, 64), eng.pack(want), offset)

    def seen_stencil(self, value, control, masks=None):
        """Behind a stencil test for 0x40: does the store happen?"""
        def setup(va, pa):
            self.qt.write_mem(pa + TABLE, eng.pack([va + SEEN, 0, 64, 0x20 << 12 | 0xfac]))
            self.qt.write_mem(pa + SEEN, bytes(64))
            self.qt.write_mem(pa + STENCIL, bytes([value]) * 0x10000)

        def state(va):
            at = (va + STENCIL) >> 8
            return (ib.pkt3(0x69, [0x010, 0, 1 | 24 << 4, 0, at, 0, at]) +
                    ib.pkt3(0x69, [0x200, 1 | 2 << 8]) +            # EQUAL
                    ib.pkt3(0x69, [0x10b, 0, 0xc040, 0xc040]) +
                    ib.pkt3(0x69, [0x203, control]) +               # DB_SHADER_CONTROL
                    (ib.pkt3(0x69, [0x8f, masks]) if masks is not None else []))
        self.picture(SEEN_PS, PERSPECTIVE, values=(8,) * 3, target=False,
                     users=lambda va: [va + TABLE, 0, 0], setup=setup, state=state)
        return struct.unpack('<16I', self.qt.read_mem(self.pa + SEEN, 64))[2]


    def noop(self):
        """No colour, no export: the shader only starts if EXEC_ON_NOOP asks for it."""
        for control, want in ((0, 0), (EARLY, 0), (EARLY | EXEC_ON_NOOP, 0xffff)):
            with self.subTest(control=control):
                self.assertEqual(self.seen_stencil(0x40, control, masks=0), want)


class TestPsBarySoftware(Base):
    def test_by_hand(self):
        self.by_hand()

    def test_bytes(self):
        self.bytes_()

    def test_spill(self):
        self.spill()

    def test_shared_spill(self):
        self.spill(shared_spill())

    def test_buffers(self):
        self.buffers()

    def test_null_layers(self):
        self.null_layers()

    def test_depth_samples(self):
        self.depth_samples()

    def test_seen(self):
        self.seen()

    def test_noop(self):
        self.noop()

    def test_seen_stencil(self):
        self.assertEqual(self.seen_stencil(0x40, EARLY), 0xffff)

    def test_seen_stencil_fails(self):
        self.assertEqual(self.seen_stencil(0x80, EARLY), 0)


class TestPsBaryVulkan(Base):
    backend = 'vulkan'

    def test_by_hand(self):
        self.by_hand()
        self.assertEqual(self.software_runs(), [])

    def test_bytes(self):
        self.bytes_()

    def test_spill(self):
        self.spill()
        self.assertEqual(self.software_runs(), [])

    def test_shared_spill(self):
        self.spill(shared_spill())
        self.assertEqual(self.software_runs(), [])

    def test_mixed_spill(self):
        """A vector instruction sees the saved SGPRs: lanes are pixels after all."""
        self.spill(shared_spill(f.vop1(1, 2, f.V(40))))
        self.assertIn('lane read or write', ' '.join(self.software_runs()))

    def test_buffers(self):
        self.buffers()
        self.assertEqual(self.software_runs(), [])

    def test_null_layers(self):
        self.null_layers()
        self.assertEqual(self.software_runs(), [])

    def test_depth_samples(self):
        self.depth_samples()

    def test_seen(self):
        self.seen()
        self.assertEqual(self.software_runs(), [])

    def test_seen_stencil(self):
        self.assertEqual(self.seen_stencil(0x40, EARLY), 0xffff)
        self.assertEqual(self.software_runs(), [])

    def test_seen_stencil_fails(self):
        self.assertEqual(self.seen_stencil(0x80, EARLY), 0)
        self.assertEqual(self.software_runs(), [])

    def test_noop(self):
        self.noop()
        self.assertEqual(self.software_runs(), [])

    def test_seen_late(self):
        """LATE_Z: the shader runs first, which the host cannot do."""
        self.assertEqual(self.seen_stencil(0x80, 0), 0xffff)
        self.assertEqual(len(self.software_runs()), 1)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([case(name) for case in (TestPsBarySoftware, TestPsBaryVulkan)
                               for name in ('test_by_hand', 'test_bytes', 'test_spill', 'test_shared_spill', 'test_buffers',
                                            'test_null_layers', 'test_depth_samples', 'test_seen', 'test_seen_stencil',
                                            'test_seen_stencil_fails', 'test_noop')] +
                              [TestPsBaryVulkan('test_seen_late'), TestPsBaryVulkan('test_mixed_spill')])


if __name__ == '__main__':
    unittest.main()
