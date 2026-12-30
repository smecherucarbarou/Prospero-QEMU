# SPDX-License-Identifier: MIT
"""Textures that a pixel shader picks itself, a different one for each pixel.

RE3 reads the material index from a buffer, the T# from a table at that index, in
a loop over the values in the wave. The host cannot know the T# before the draw:
a first pass that writes nothing asks the pixels. Before that such draws ran in
software, 16 of them for 25 s (run 462).
"""
import os
import random
import struct
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_f16 as f
from prospero.tests import test_gpu_image_sample as img
from prospero.tests import test_gpu_ps_wave as wave
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE, PICKS, INDEX = vs.SIZE, 0x58000, 0x5c000
SELECTS = [(r, g, b, 7) for r in (4, 5, 6) for g in (4, 5, 6) for b in (4, 5, 6)]   # DST_SEL

START = [0xbefe0a7e, 0xbe94047e,                # s_wqm_b64 exec, exec / s_mov_b64 s20, exec
         *f.vop1(7, 2, f.V(0)), *f.vop1(7, 3, f.V(1)),          # pixel
         *f.vop2(8, 5, f.LIT, f.V(0)), img.f32(1 / 32),         # two texels a pixel: level 1
         *f.vop2(8, 6, f.LIT, f.V(1)), img.f32(1 / 32),
         0x7e2002ff, img.f32(1.0), *f.vop1(1, 17, f.V(5)), *f.vop1(1, 18, f.V(6))]  # bias 1.0, u, v
END = [0xbefe0414, 0xf800080f, 0x0b0a0908, 0xbf810000]
INDEXED = [*f.vop2(0x1a, 3, 128 + 6, f.V(3)), *f.vop2(0x25, 3, f.V(2), f.V(3)),   # x + y * 64
           *f.vop2(0x1a, 3, 130, f.V(3)),
           0xdc308000, 0x04020003]              # global_load_dword v4, v3, s[2:3]


def loop(sample):
    body = [0x7e200504, 0x7d840810, 0xbe96246a,     # s16 = first v4; lanes that have it
            0xf40c0200, 0x20000000,                 # s_load_dwordx8 s[8:15], s[0:1], s16
            *sample, 0x8afe7e16]                    # the others
    return body + [0xbf890000 | -len(body) - 1 & 0xffff]


SAMPLE = [0xf0800f08, 0x00220805]               # image_sample v[8:11], v[5:6], s[8:15], s[4:7]
SAMPLE_B = [0xf0940f08, 0x00220810]             # image_sample_b v[8:11], v[16:18]
LOAD = [*f.vop1(7, 3, f.V(1)), 0xf0000f08, 0x00020802]                 # image_load v[8:11], v[2:3]


# The dword that entry x % 8 + y % 8 * 8 of a table of pointers leads to, as red
POINTERS, PAGES = 0x60000, 0x68000
# Draws in a group: vertex shaders at three depths, index tables, a depth target
ZS = ((0.0, 0x80), (0.5, 0xf0), (1.0, 0xf2))
VS_Z, ZPASS, INDICES, TABLES, DEPTH = 0x2100, 0x2800, 0x2c00, 0x70000, 0x80000


def follow():
    # Once per pointer in the wave, as scalar loads: s[16:17] = the first lane's v[4:5]
    body = [0x7e200504, 0x7e220505, 0x7d840810, 0xbe96246a,
            0xf4000488, 0xfa000000,             # s_load_dword s18, s[16:17], 0
            0xbf8c3f70, *f.vop1(1, 6, 18), 0x8afe7e16]
    return [0xbe94047e, *body, 0xbf890000 | -len(body) - 1 & 0xffff, 0xbefe0414]


FOLLOW = [*f.vop1(7, 2, f.V(0)), *f.vop1(7, 3, f.V(1)),
          *f.vop2(0x1b, 2, 135, f.V(2)), *f.vop2(0x1b, 3, 135, f.V(3)),
          *f.vop2(0x1a, 3, 131, f.V(3)), *f.vop2(0x25, 3, f.V(2), f.V(3)),
          *f.vop2(0x1a, 3, 131, f.V(3)),
          0xdc348000, 0x04000003,               # global_load_dwordx2 v[4:5], v3, s[0:1]
          0xbf8c3f70, *follow(),
          *f.vop1(6, 6, f.V(6)), *f.vop2(8, 6, f.LIT, f.V(6)), 0x3b808081,
          *f.vop1(1, 7, 128), *f.vop1(1, 8, 128), *f.vop1(1, 9, 242),
          0xf800080f, 0x09080706, 0xbf810000]


def rng_colour(n):
    return n * 37 + 11 & 255


class Base(wave.Base):
    def pick(self, choose, sample=SAMPLE, state=(), at=lambda x, y: img.texel(1, x % 32, y % 32),
             seen=lambda new: new, check=True):
        """choose(x, y): which T# of the table"""
        def users(va):
            pa = ib.TestNestedIb.map_vmid2(self)[1]
            self.qt.write_mem(pa + img.MIPPED, img.chain(64, 64, 4))
            table = []
            for sel in SELECTS:
                t = img.tsharp(va + img.MIPPED, 64, 64, levels=4)
                t[3] = t[3] & ~0xfff | sel[0] | sel[1] << 3 | sel[2] << 6 | sel[3] << 9
                table += t
            self.qt.write_mem(pa + PICKS, eng.pack(table))
            self.qt.write_mem(pa + INDEX, eng.pack([choose(x, y) * 32 for y in range(64) for x in range(64)]))
            return [va + PICKS, 0, va + INDEX, 0, *img.ssharp()]
        got = self.draw_lights(START + ([*INDEXED, 0xbf8c3f70]) + loop(sample) + END, users, state=state)
        if not check:
            return got
        for y in range(SIZE):
            for x in range(SIZE):
                sel, t = SELECTS[choose(x, y)], at(x, y)
                r, g, b, a = (t[s - 4] for s in sel)
                i = (y * SIZE + x) * 4
                self.assertEqual(tuple(got[i:i + 4]), seen((b, g, r, a)), (x, y, sel))


class TestPsPickSoftware(Base):
    def test_sample(self):
        self.pick(lambda x, y: (x + y) % 4)

    def test_bias(self):
        self.pick(lambda x, y: (x + y) % 4, SAMPLE_B, at=lambda x, y: img.texel(2, x // 2 % 16, y // 2 % 16))


class TestPsPickVulkan(Base):
    backend = 'vulkan'

    def setUp(self):
        env = {}
        if '_trusted' in self._testMethodName or '_kept' in self._testMethodName:
            env['PROSPERO_VK_LEARN_TRUST'] = '3'
            env['PROSPERO_GPU_FRAME_TRACE'] = self.trace = tempfile.mktemp('.txt')
            env['PROSPERO_GPU_FRAME_FLUSH'] = '1'
            self.addCleanup(lambda: os.path.exists(self.trace) and os.unlink(self.trace))
        with patch.dict(os.environ, env):
            super().setUp()

    def test_sample(self):
        """Neighbours at other textures: the level still follows from the coordinates."""
        for n in 1, 4, 16:
            self.pick(lambda x, y: (x + y) % n)
        self.assertEqual(self.software_runs(), [])

    def test_bias(self):
        self.pick(lambda x, y: (x + y) % 4, SAMPLE_B, at=lambda x, y: img.texel(2, x // 2 % 16, y // 2 % 16))
        self.assertEqual(self.software_runs(), [])

    def test_load(self):
        self.pick(lambda x, y: x // 8 % 6, LOAD, at=lambda x, y: img.texel(0, x, y))
        self.assertEqual(self.software_runs(), [])

    def test_blend(self):
        """The pass that asks must leave the target alone: ONE, ONE adds only once."""
        self.pick(lambda x, y: x % 3 * 5, state=ib.pkt3(0x69, [0x1e0, 1 << 30 | 1 << 8 | 1]),
                  seen=lambda new: tuple(min(255, a + b) for a, b in zip(new, vs.OLD)))
        self.assertEqual(self.software_runs(), [])

    def test_changing(self):
        """Other textures in every draw, more in all than there is room for."""
        rng = random.Random(5)
        for _ in range(8):
            some = rng.sample(range(len(SELECTS)), 7)
            self.pick(lambda x, y: some[(x * 3 + y) % 7])
        self.assertEqual(self.software_runs(), [])

    def test_trusted(self):
        """After three draws that had it all the pixels are no longer asked first, and still
        see memory as it is now. A new texture is missed, and the draw repeated."""
        def late():
            return self.log.read_text(errors='replace').count('needed new pages or textures')
        for n in range(8):
            self.pick(lambda x, y: (x + y * (n + 1)) % 4)
        self.assertEqual(late(), 0)
        self.pick(lambda x, y: 4 + (x + y) % 4)
        self.assertEqual(late(), 1)
        for n in range(6):
            self.pick(lambda x, y: (x * n + y) % 8)
        self.assertEqual(late(), 1)
        self.assertEqual(self.software_runs(), [])

    def marks(self, name):
        with open(self.trace) as trace:
            return sum(f' {name} ' in line for line in trace)

    def group(self, draws, func=None, state=(), meshes=False):
        """Draws of (choose, z, box) in the same targets; the last covers all. Returns how many
        samples passed. With func: depth test (LESS 1, LESS_OR_EQUAL 3) and write. meshes: each has
        indices of its own."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        for n, z in enumerate(ZS):
            code = list(vs.VS)
            code[4] = 0x7e060200 | z[1]
            self.qt.write_mem(pa + VS_Z + n * 0x100, eng.pack(code))
        words = list(state)
        if func is not None:
            at = (va + DEPTH) >> 8
            self.qt.write_mem(pa + DEPTH, struct.pack('<f', 1.0) * 0x4000)
            words += ib.pkt3(0x69, [0x010, 3 | 24 << 4, 0, at, 0, at, 0])           # Z_32_FLOAT
            words += ib.pkt3(0x69, [7, (SIZE - 1) << 16 | (SIZE - 1)])
            words += ib.pkt3(0x69, [0x200, 2 | 4 | func << 4])
        want, depth, passed = [None] * SIZE ** 2, [1.0] * SIZE ** 2, 0
        for n, (choose, z, box) in enumerate(draws):
            x0, y0, x1, y1 = box
            words += ib.pkt3(0x69, [0x0c, y0 << 16 | x0, y1 << 16 | x1])
            program = [i for i, known in enumerate(ZS) if known[0] == z][0]
            words += ib.pkt3(0x76, [0x48, (va + VS_Z + program * 0x100) >> 8])
            if n < len(draws) - 1:
                at = TABLES + n * 0x4000
                self.qt.write_mem(pa + at, eng.pack([choose(x, y) * 32 for y in range(64) for x in range(64)]))
                words += ib.pkt3(0x76, [8, (va + wave.CODE) >> 8, 0, 0, 8 << 1,
                                        va + PICKS, 0, va + at, 0, *img.ssharp()])
                if meshes:
                    self.qt.write_mem(pa + INDICES + n * 8, struct.pack('<4H', 0, 1, 2, 0))
                    words += ib.pkt3(0x2a, [0]) + ib.pkt3(0x27, [3, va + INDICES + n * 8, 0, 3, 0])
                else:
                    words += ib.pkt3(0x2d, [3, 2])
            for y in range(y0, y1):
                for x in range(x0, x1):
                    i = y * SIZE + x
                    if func is None or z < depth[i] or func == 3 and z == depth[i]:
                        want[i], depth[i] = choose(x, y), z
                        passed += 1
        # the program's user data as they are for the last draw
        words += ib.pkt3(0x76, [0x0c, va + PICKS, 0, va + INDEX, 0, *img.ssharp()])
        last = draws[-1][0]
        got = self.pick(last, state=words, check=False)
        for y in range(SIZE):
            for x in range(SIZE):
                i = y * SIZE + x
                texel = img.texel(1, x % 32, y % 32)
                r, g, b, a = (texel[s - 4] for s in SELECTS[want[i]])
                self.assertEqual(tuple(got[i * 4:i * 4 + 4]), (b, g, r, a), (x, y, want[i]))
        return passed

    def test_group_trusted(self):
        """Draws after each other in the same targets, not asked first. One in the middle needs
        new textures: all are repeated, and the picture is as if they had been known."""
        known = lambda x, y: (x + y) % 4
        for _ in range(4):
            self.pick(known)
        full, half, corner = (0, 0, SIZE, SIZE), (0, 0, SIZE // 2, SIZE), (8, 8, 40, 24)
        self.assertEqual(self.marks('draw-again'), 0)
        self.group([(known, 0.5, full), (lambda x, y: (x * 3 + y) % 4, 0.5, corner), (known, 0.5, half),
                    (lambda x, y: x % 4, 0.5, full)])
        self.assertEqual(self.marks('draw-again'), 0)
        for first, func in ((4, None), (8, 3), (12, 1)):
            again = self.marks('draw-again')
            new = lambda x, y: first + (x + y * 3) % 4
            tail = [(lambda x, y: y % 4, 1.0 if func == 1 else 0.5, (0, 0, SIZE, SIZE // 4))]
            if func is None:                    # nothing covers all of the target afterwards
                tail = [(lambda x, y: y % 4, 0.5, corner)]
            before = self.samples()
            passed = self.group([(known, 1.0, full), (new, 0.5, full), (known, 1.0, half),
                                 (lambda x, y: x % 4, 0.5, corner), *tail], func)
            self.assertEqual(self.samples() - before, passed + SIZE * SIZE, func)   # and one full draw
            # LESS: another order may show between equal depths, so the pixels are asked first
            self.assertEqual(self.marks('draw-again') - again, 0 if func == 1 else 1, func)
            for _ in range(4):
                self.pick(known)
        self.assertEqual(self.software_runs(), [])

    def test_meshes_kept(self):
        """Meshes drawn with one program, more textures in all than it has slots for. Each is
        asked for its own, and not again in the pictures that follow."""
        def mesh(n):
            return lambda x, y: n * 4 + (x + y) % 4
        draws = [(mesh(n), 0.5, (0, n * 10, SIZE, SIZE)) for n in range(6)] + [(mesh(0), 0.5, (0, 0, 8, 8))]
        asked, waits = [], []
        for _ in range(5):
            asked.append(-self.marks('learned'))
            waits.append(-self.marks('fence-wait'))
            self.group(draws, meshes=True)
            asked[-1] += self.marks('learned')
            waits[-1] += self.marks('fence-wait')
        self.assertGreaterEqual(asked[0], 6)
        self.assertEqual(asked[1:], [0] * 4, waits)
        self.assertGreaterEqual(waits[0], 12)       # asked twice each, at least
        self.assertLessEqual(waits[-1], 4, waits)
        self.assertEqual(self.marks('draw-again'), 0)
        # a mesh gets new textures: the draws are repeated, and the others keep theirs
        draws[3] = (lambda x, y: 20 + x % 4, 0.5, (0, 30, SIZE, SIZE))
        self.group(draws, meshes=True)
        self.assertEqual(self.marks('draw-again'), 1)
        before = self.marks('learned')
        self.group(draws, meshes=True)
        self.assertEqual(self.marks('learned'), before)
        self.assertEqual(self.software_runs(), [])

    def samples(self):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.pick(lambda x, y: 0, check=False, state=ib.pkt3(0x46, [1 | 1 << 8, va + ZPASS, 0]) +
                  ib.pkt3(0x69, [0x200, 0]))        # and no depth test from here on
        return struct.unpack('<Q', self.qt.read_mem(pa + ZPASS, 8))[0] & ~(1 << 63)

    def test_kept(self):
        """Pages found through pointers in memory stay on the host GPU, and only those
        that changed go up again. Pixels are asked no more after three good draws."""
        rng, colours = random.Random(9), [rng_colour(n) for n in range(64)]
        where = list(range(8))

        def draw(check=True):
            def users(va):
                pa = ib.TestNestedIb.map_vmid2(self)[1]
                self.qt.write_mem(pa + POINTERS, b''.join(
                    struct.pack('<Q', va + PAGES + where[i // 8] * 0x1000 + i % 8 * 4) for i in range(64)))
                return [va + POINTERS, 0]
            for n in changed:
                self.qt.write_mem(0x2000000 + PAGES + n * 0x1000, eng.pack(colours[n * 8:][:8]))
            got = struct.unpack('<%dI' % (SIZE * SIZE), self.draw_lights(FOLLOW, users))
            if check:
                for y in range(SIZE):
                    for x in range(SIZE):
                        want = colours[where[y % 8] * 8 + x % 8]
                        self.assertEqual(got[y * SIZE + x] >> 16 & 0xff, want, (x, y))

        changed = range(8)
        for _ in range(4):
            draw()
        for n in range(6):                      # one page has other contents each time
            changed = [n]
            colours[n * 8:n * 8 + 8] = [rng.randrange(256) for _ in range(8)]
            draw()
        with open(self.trace) as trace:
            loads = [list(map(int, line.split()[9:13])) for line in trace if ' pages-load ' in line]
        self.assertEqual(self.software_runs(), [])
        known = max(load[0] for load in loads)
        self.assertGreaterEqual(known, 8)
        self.assertEqual([load[1] for load in loads if load[0] == known and not load[3]][-6:], [1] * 6, loads)

    def test_too_many(self):
        self.pick(lambda x, y: (x + y * 5) % len(SELECTS))
        self.assertIn('too many textures', ' '.join(self.software_runs()))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([
        *map(TestPsPickSoftware, ('test_sample', 'test_bias')),
        *map(TestPsPickVulkan, ('test_sample', 'test_bias', 'test_load', 'test_blend', 'test_changing',
                                'test_trusted', 'test_group_trusted', 'test_kept',
                                'test_meshes_kept', 'test_too_many'))])


if __name__ == '__main__':
    unittest.main()
