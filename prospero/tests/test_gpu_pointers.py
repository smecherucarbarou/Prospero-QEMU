# SPDX-License-Identifier: MIT
"""Compute programs that find their memory, V# and T# while they run.

The host GPU cannot be told of them beforehand: it runs with the guest pages
and textures that are known, notes what is missing, and starts again.
"""
import random
import struct
import unittest

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests.test_gpu_image_sample import ssharp, tsharp

pkt3 = base.pkt3
CODE, IN, DATA, TABLE, OUT, TEXTURES = 0x18000, 0x40000, 0x50000, 0x90000, 0xa0000, 0xc0000
LANES = 64

ENTER = [0xe0382000, 0x80000400]        # buffer_load_dwordx4 v[4:7], v0, s[0:3], 0 idxen
LEAVE = [0xe0782000, 0x80021000,        # buffer_store_dwordx4 v[16:19], v0, s[8:11], 0 idxen
         0xbf810000]


def load(op, vdst, vaddr, offset=0, saddr=0x7d):
    """global_load_dword (0xc), x2 (0xd), x4 (0xe) or x3 (0xf)"""
    return [0xdc008000 | op << 18 | offset & 0xfff, vdst << 24 | saddr << 16 | vaddr]


def smem(op, sdst, sbase, offset):
    return [0xf4000000 | op << 18 | sdst << 6 | sbase >> 1, 0xfa000000 | offset]


def waterfall(body):
    """Run body once per value of v[4:5], which s[22:23] then holds."""
    words = [0x7e2c0504, 0x7e2e0505,    # v_readfirstlane_b32 s22, v4 / s23, v5
             0x7d840816,                # v_cmp_eq_u32 vcc, s22, v4
             0xbe98246a] + body + [     # s_and_saveexec_b64 s[24:25], vcc
             0x8afe7e18]                # s_andn2_b64 exec, s[24:25], exec
    return [0xbe94047e] + words + [0xbf890000 | -len(words) - 1 & 0xffff,   # s_cbranch_execnz
                                   0xbefe0414]      # s_mov_b64 exec, s[20:21]


def waterfall32(body):
    """The same for a wave32, with the lane found by its bit in s20."""
    words = [0xbe9a1314,                                # s_ff1_i32_b32 s26, s20
             0xd7600016, 26 << 9 | 260, 0xd7600017, 26 << 9 | 261,  # v_readlane_b32 s22 / s23
             0xd4c2001b, 261 << 9 | 23, 0x7d840816,     # v_cmp_eq_u32 s27, s23, v5 / vcc, s22, v4
             0x876a1b6a, 0xbe983c6a] + body + [         # vcc &= s27, s_and_saveexec_b32 s24, vcc
             0x8a147e14, 0xbefe0314]                    # s20 &= ~exec, exec = s20
    return [0xbe94037e, 0xbe95037e] + words + [0xbf890000 | -len(words) - 1 & 0xffff, 0xbefe0315]


class Pointers(base.CsBuffers):
    def setUp(self):
        super().setUp()
        self.rng = random.Random(5)
        self.where = CODE

    def program(self, code):
        at, self.where = self.where, self.where + 0x200
        self.qt.write_mem(self.pa + at, struct.pack('<%dI' % len(code), *code))
        return at

    def buffer(self, off, stride, records):
        at = self.va + off
        return [at & 0xffffffff, at >> 32 | stride << 16, records, 0x14fac]

    def run_code(self, at, lanes, wave32=False):
        """lanes: what v[4:7] are"""
        self.count += 1
        self.qt.write_mem(self.pa + IN, b''.join(struct.pack('<4I', *v) for v in lanes))
        self.qt.write_mem(self.pa + OUT, b'\x55' * (LANES * 16))
        words = self.set_sh(0x2e07, LANES, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + at) >> 8, 0)
        words += self.set_sh(0x2e13, 12 << 1 | 1 << 7)
        words += self.set_sh(0x2e40, *self.buffer(IN, 16, LANES), 0, 0, 0, 0,
                             *self.buffer(OUT, 16, LANES))
        self.fenced(words + pkt3(0x15, [1, 1, 1, 0x8005 if wave32 else 5]))
        raw = self.qt.read_mem(self.pa + OUT, LANES * 16)
        return [struct.unpack_from('<4I', raw, i * 16) for i in range(LANES)]

    def pointer(self, off):
        at = self.va + off
        return at & 0xffffffff, at >> 32

    def memory(self, size):
        raw = self.rng.randbytes(size)
        self.qt.write_mem(self.pa + DATA, raw)
        return raw

    def test_loads(self):
        """Any place of 256 KiB, also across the end of a page."""
        raw = self.memory(0x40000)
        at = self.program(ENTER + load(0xe, 16, 4, -8) + LEAVE)
        for _ in range(3):
            off = [self.rng.randrange(2, 0xfffc) * 4 for _ in range(LANES)]
            off[:8] = [0x1000 * i + 0x1000 - 4 * (i % 4) + 8 for i in range(8)]
            got = self.run_code(at, [(*self.pointer(DATA + v), 0, 0) for v in off])
            for v, out in zip(off, got):
                self.assertEqual(out, struct.unpack_from('<4I', raw, v - 8), hex(v))
        self.healthy()

    def test_chain(self):
        """Each load leads to a page that nobody has seen yet."""
        self.memory(0x40000)
        at = self.program(ENTER + load(0xd, 4, 4) * 5 + load(0xf, 16, 4) + load(0xc, 19, 4, 12)
                          + LEAVE)
        pages, starts, want = list(range(64)), [], []
        self.rng.shuffle(pages)
        for lane in range(LANES):
            where = [DATA + p * 0x1000 + lane * 16 for p in pages[lane % 8 * 6:][:6]]
            for here, there in zip(where, where[1:]):
                self.qt.write_mem(self.pa + here, struct.pack('<2I', *self.pointer(there)))
            starts.append((*self.pointer(where[0]), 0, 0))
            want.append(struct.unpack('<4I', self.qt.read_mem(self.pa + where[-1], 16)))
        self.assertEqual(self.run_code(at, starts), want)
        self.healthy()

    def test_changed_memory(self):
        """A page is read anew by every dispatch."""
        at = self.program(ENTER + load(0xe, 16, 4) + LEAVE)
        lanes = [(*self.pointer(DATA + i * 0x400), 0, 0) for i in range(LANES)]
        for _ in range(3):
            raw = self.memory(0x10000)
            self.assertEqual(self.run_code(at, lanes),
                             [struct.unpack_from('<4I', raw, i * 0x400) for i in range(LANES)])
        self.healthy()

    def test_saved(self):
        """A V# kept in lanes of a VGPR meanwhile, which is a vector again later."""
        def lanes(read):
            return [w for i, lane in enumerate((0, 1, 2, 6))
                    for w in ((0xd7600008 + i, 128 + lane << 9 | 256 + 10) if read else
                              (0xd761000a, 128 + lane << 9 | 8 + i))]
        body = lanes(False) + [0xbe880380 + (i << 16) for i in range(4)] + lanes(True)  # s[8:11] = 0
        copy = [0x7e200304 + i * 0x20001 for i in range(4)]             # v[16:19] = v[4:7]
        again = [0xe0382000, 0x80000700, 0x7e26030a]    # v[7:10] = the record, v19 = v10
        at = self.program(ENTER + body + copy + again + LEAVE)
        want = [tuple(self.rng.randrange(1 << 32) for _ in range(4)) for _ in range(LANES)]
        self.assertEqual(self.run_code(at, want), want)
        self.healthy()

    def test_buffers(self):
        """A V# per lane: with a stride, without, too short and null."""
        raw = self.memory(0x10000)
        table = [self.buffer(DATA + 0x100, 24, 50), self.buffer(DATA + 0x5000, 0, 0x100),
                 self.buffer(DATA + 0x2000, 16, 3), [0, 0, 0, 0]]
        self.qt.write_mem(self.pa + TABLE, struct.pack('<16I', *sum(table, [])))
        idxen = waterfall(smem(2, 28, 22, 0) + [0xe0382004, 0x80071006])    # v[16:19], v6 idxen + 4
        offen = waterfall(smem(2, 28, 22, 0) + [0xe0381004, 0x80071006])    # the same, v6 offen
        for body, stride in (idxen, True), (offen, False):
            at = self.program(ENTER + body + LEAVE)
            lanes, want = [], []
            for lane in range(LANES):
                which = lane * 7 % 4
                index = self.rng.choice((lane, 1)) if stride else lane * 4
                lanes.append((*self.pointer(TABLE + which * 16), index, 0))
                start, step, count = ((0x100, 24, 50), (0x5000, 0, 0x100), (0x2000, 16, 3),
                                      (0, 0, 0))[which]
                off = (index * step if stride else index) + 4
                fits = (index if stride else 0) < count if step else \
                    (off if not stride else 4) + 16 <= count
                want.append(struct.unpack_from('<4I', raw, start + off) if fits and which < 3
                            else (0, 0, 0, 0))
            self.assertEqual(self.run_code(at, lanes), want, stride)
        self.healthy()

    def textures(self, colours):
        """Solid 8x8 textures, each with its T# and S# in the table."""
        for i, colour in enumerate(colours):
            self.qt.write_mem(self.pa + TEXTURES + i * 0x800, struct.pack('<I', colour) * 0x200)
            desc = tsharp(self.va + TEXTURES + i * 0x800, 8, 8) + ssharp(linear=i & 1)
            self.qt.write_mem(self.pa + TABLE + i * 64, struct.pack('<12I', *desc))

    def sample(self, at, picks, colours, **kw):
        got = self.run_code(at, [(*self.pointer(TABLE + i * 64), 0x3f000000, 0x3f000000)
                                 for i in picks], **kw)
        for lane, (i, out) in enumerate(zip(picks, got)):
            want = struct.pack('<4B', *(round(v * 255) for v in
                                        struct.unpack('<4f', struct.pack('<4I', *out))))
            self.assertEqual(want, struct.pack('<I', colours[i]), (lane, i))

    # image_sample_lz v[16:19], v[6:7], s[28:35], s[36:39]
    BODY = smem(3, 28, 22, 0) + smem(2, 36, 22, 32) + [0xf09c0f08, 0x01271006]
    SAMPLE, SAMPLE32 = waterfall(BODY), waterfall32(BODY)
    # image_load v[16:19], v[6:7], s[28:35]
    LOAD = waterfall(smem(3, 28, 22, 0) + [0xf0000f08, 0x00071006])

    def test_textures(self):
        """More textures over time than the program has slots."""
        colours = [self.rng.getrandbits(32) for _ in range(40)]
        self.textures(colours)
        at = self.program(ENTER + self.SAMPLE + LEAVE)
        for first in range(0, 40, 10):
            for _ in range(2):
                self.sample(at, [first + self.rng.randrange(10) for _ in range(LANES)], colours)
        self.healthy()

    def test_wave32(self):
        """V_READLANE of the lowest live lane instead of V_READFIRSTLANE."""
        colours = [self.rng.getrandbits(32) for _ in range(12)]
        self.textures(colours)
        at = self.program(ENTER + self.SAMPLE32 + LEAVE)
        for _ in range(2):
            self.sample(at, [self.rng.randrange(12) for _ in range(LANES)], colours, wave32=True)
        self.healthy()

    def test_texture_loads(self):
        colours = [self.rng.getrandbits(32) for _ in range(5)]
        self.textures(colours)
        at = self.program(ENTER + self.LOAD + LEAVE)
        got = self.run_code(at, [(*self.pointer(TABLE + i % 5 * 64), i % 8, 9 if i > 60 else 3)
                                 for i in range(LANES)])
        for i, out in enumerate(got):
            want = colours[i % 5] if i <= 60 else 0             # outside the image
            self.assertEqual([round(v * 255) for v in struct.unpack('<4f', struct.pack('<4I', *out))],
                             list(struct.pack('<I', want)), i)
        self.healthy()

    def test_integer_slots(self):
        """The texels of the loads are integers. Their slots come behind the 16 of the samples."""
        colours = [self.rng.getrandbits(32) for _ in range(8)]
        self.textures(colours)
        for i in 5, 7:
            t = tsharp(self.va + TEXTURES + i * 0x800, 8, 8)
            t[1] = t[1] & ~(0x1ff << 20) | 60 << 20             # R8G8B8A8_UINT
            self.qt.write_mem(self.pa + TABLE + i * 64, struct.pack('<8I', *t))
        # Both loops leave their result in v[16:19]: the first only has to use the slots.
        at = self.program(ENTER + self.SAMPLE + [0x7e0c0280, 0x7e0e0280] + self.LOAD + LEAVE)
        for picks in ((4, 5, 6, 7), (7, 6, 1, 5)):
            got = self.run_code(at, [(*self.pointer(TABLE + picks[i % 4] * 64), 0, 0) for i in range(LANES)])
            for i, out in enumerate(got):
                n = picks[i % 4]
                raw = out if n in (5, 7) else [round(v * 255) for v in struct.unpack('<4f', struct.pack('<4I', *out))]
                self.assertEqual(list(raw), list(struct.pack('<I', colours[n])), i)
        self.healthy()

    def test_null_texture(self):
        colours = [0x11223344, 0, 0x55667788]
        self.textures(colours)
        self.qt.write_mem(self.pa + TABLE + 64, bytes(32))
        self.sample(self.program(ENTER + self.SAMPLE + LEAVE), [i % 3 for i in range(LANES)],
                    colours)
        self.healthy()

    def test_too_many_textures(self):
        """Then the interpreter does it."""
        colours = [self.rng.getrandbits(32) for _ in range(40)]
        self.textures(colours)
        self.sample(self.program(ENTER + self.SAMPLE + LEAVE),
                    [i % 40 for i in range(LANES)], colours)
        self.healthy(software_allowed=True)


def load_tests(loader, _tests, _pattern):
    return unittest.TestSuite(Pointers(name) for name in (
        'test_loads', 'test_chain', 'test_changed_memory', 'test_buffers', 'test_saved', 'test_textures',
        'test_wave32', 'test_texture_loads', 'test_integer_slots', 'test_null_texture', 'test_too_many_textures'))


if __name__ == '__main__':
    unittest.main()
