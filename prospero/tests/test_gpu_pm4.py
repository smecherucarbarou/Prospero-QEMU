# SPDX-License-Identifier: MIT
"""PM4 a game may use: a multi-instance draw, the LOD statistics report, and
depth fast clears that the guest's own compute or DMA writes into HTile.
"""
import os
import random
import struct
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_engine as eng

pkt3 = base.pkt3

SIZE = 128
PIXELS = SIZE * SIZE
# offsets in the VMID 2 window, clear of what CsBuffers uses
VS, PS = 0x3000, 0x3300
INDICES, REPORT, ZPASS = 0x16000, 0x18000, 0x19000
DEPTH, STENCIL, HTILE, COLOR = 0x180000, 0x1a0000, 0x1c0000, 0x1d0000
HTILE_WORDS = (SIZE // 8) ** 2          # one per 8x8 tile
Z_EXPANDED, ZS_EXPANDED = 0xfffc000f, 0xfffff3ff
Z16, Z32 = 1, 3


class Pm4(base.CsBuffers):
    def setUp(self):
        super().setUp()
        # a full screen triangle at depth 0.5, painted white
        self.qt.write_mem(self.pa + VS, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e0602f0, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        self.qt.write_mem(self.pa + PS, eng.pack([0x7e0002f2, 0xf800080f, 0, 0xbf810000]))
        self.qt.write_mem(self.pa + INDICES, struct.pack('<4H', 0, 1, 2, 0))

    def draw_state(self, zfmt=0, stencil=False, clear=1.0, htile=True):
        va = self.va
        words = pkt3(0x76, [0x48, (va + VS) >> 8, 0, 0, 0])
        words += pkt3(0x69, [0x318, (va + COLOR) >> 8, 0, 0, 0, 0x828])
        words += pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += pkt3(0x69, [0x3b8, 27 << 14])
        words += pkt3(0x79, [0x242, 4])
        words += pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        words += pkt3(0x69, [0x1b3, 0x300, 0x300])
        words += pkt3(0x76, [8, (va + PS) >> 8, 0, 0, 0])
        z, s = (va + DEPTH) >> 8, (va + STENCIL) >> 8
        z_info = 0
        if zfmt:
            z_info = zfmt | 24 << 4 | (1 << 29 if htile else 0)      # SW_64KB_Z_X
        words += pkt3(0x69, [0x005, (va + HTILE) >> 8])
        words += pkt3(0x69, [0x007, (SIZE - 1) << 16 | (SIZE - 1)])
        # DB_STENCIL_CLEAR, DB_DEPTH_CLEAR
        words += pkt3(0x69, [0x00a, 0x40, struct.unpack('<I', struct.pack('<f', clear))[0]])
        words += pkt3(0x69, [0x010, z_info, 1 | 24 << 4 if stencil else 0, z, s, z, s])
        # depth: LESS and written; stencil: (value & 0xc0) == 0x40
        control = (1 << 1 | 1 << 2 | 1 << 4) if zfmt else 0
        if stencil:
            control |= 1 | 2 << 8
        words += pkt3(0x69, [0x200, control])
        return words + pkt3(0x69, [0x10b, 0, 0xc040, 0xc040])

    def auto_draw(self):
        return pkt3(0x2d, [3, 2])

    def zpass(self, slot):
        return pkt3(0x46, [1 | 1 << 8, self.va + ZPASS + slot * 16, 0])

    def samples(self, slot):
        value, = struct.unpack('<Q', self.qt.read_mem(self.pa + ZPASS + slot * 16, 8))
        return value & ~(1 << 63)

    def white(self):
        color = self.qt.read_mem(self.pa + COLOR, PIXELS * 4)
        return sum(color[i:i + 4] == b'\xff' * 4 for i in range(0, len(color), 4))

    def run_draws(self, words):
        self.qt.write_mem(self.pa + COLOR, bytes(PIXELS * 4))
        self.fenced(words)
        self.assertEqual(self.state()['cp']['blocked_queues'], 0, self.state()['cp'])

    def test_draw_index_multi_inst(self):
        # instances, two words of an object ID table, max, address, count, initiator
        def multi(instances):
            return pkt3(0x3a, [instances, 0, 0, 3, self.va + INDICES, 0, 3, 0])

        self.run_draws(self.draw_state() + multi(3) + self.zpass(0) +
                       self.auto_draw() + self.zpass(1) + multi(0) + self.zpass(2))
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.samples(0), 3 * PIXELS)
        # the packet's instance count is its own: the next draw has one
        self.assertEqual(self.samples(1), 4 * PIXELS)
        self.assertEqual(self.samples(2), 4 * PIXELS, 'no instances, no draw')

    def test_get_lod_stats(self):
        self.qt.write_mem(self.pa + REPORT, b'\xaa' * 0x200)
        slots = 4
        # the address is 64-byte aligned; a buffer without room for the header
        words = pkt3(0x8e, [64 + 8 * slots, self.va + REPORT + 0x20, 0, 0])
        words += pkt3(0x8e, [32, self.va + REPORT + 0x100, 0, 0])
        self.fenced(words)
        got = self.qt.read_mem(self.pa + REPORT, 0x200)
        report = struct.unpack_from('<%dI' % (16 + 2 * slots), got)
        self.assertEqual(report[:16], (1,) + (0,) * 15)
        self.assertEqual(report[16:], tuple(v for i in range(slots) for v in (i << 24, 0)))
        self.assertEqual(got[64 + 8 * slots:], b'\xaa' * (0x200 - 64 - 8 * slots))

    def surfaces(self, depth, htile_word):
        """Depth holding `depth` everywhere, stencil 0, HTile all `htile_word`."""
        self.qt.write_mem(self.pa + DEPTH, depth * (0x10000 // len(depth)))
        self.qt.write_mem(self.pa + STENCIL, bytes(0x10000))
        self.qt.write_mem(self.pa + HTILE, struct.pack('<I', htile_word) * HTILE_WORDS)

    def htile(self):
        return set(struct.unpack('<%dI' % HTILE_WORDS,
                                 self.qt.read_mem(self.pa + HTILE, HTILE_WORDS * 4)))

    def depth(self, fmt='<f'):
        data = self.qt.read_mem(self.pa + DEPTH, PIXELS * struct.calcsize(fmt))
        return {v for v, in struct.iter_unpack(fmt, data)}

    def dma_clear(self):
        """DMA_DATA from a data word of 0 over the whole HTile."""
        return pkt3(0x50, [2 << 29, 0, 0, self.va + HTILE, 0, HTILE_WORDS * 4])

    def test_htile_clear_by_dma(self):
        self.surfaces(struct.pack('<f', 0.0), Z_EXPANDED)
        state = self.draw_state(Z32)
        self.run_draws(state + self.auto_draw())
        self.assertEqual(self.white(), 0, 'nothing is nearer than 0')
        self.run_draws(state + self.dma_clear() + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.depth(), {0.5})
        self.assertEqual(self.htile(), {Z_EXPANDED})
        # the clear value is DB_DEPTH_CLEAR, and draws after the first keep depth
        state = self.draw_state(Z32, clear=0.25)
        self.run_draws(state + self.dma_clear() + self.auto_draw() + self.auto_draw())
        self.assertEqual(self.white(), 0)
        self.assertEqual(self.depth(), {0.25})

    def test_htile_clear_between_draws(self):
        """The depth drawn before the clear may still be on the host GPU."""
        self.surfaces(struct.pack('<f', 1.0), Z_EXPANDED)
        state = self.draw_state(Z32, clear=1.0)
        # the second draw is equal to the first's depth, not less, until the clear
        self.run_draws(state + self.auto_draw() + self.zpass(0) + self.auto_draw() +
                       self.zpass(1) + self.dma_clear() + self.auto_draw() + self.zpass(2))
        self.assertEqual([self.samples(i) for i in range(3)], [PIXELS, PIXELS, 2 * PIXELS])

    def test_htile_clear_by_compute(self):
        self.surfaces(struct.pack('<f', 0.0), Z_EXPANDED)
        # adding 1 to an expanded word gives ZMask 0: cleared
        clear = self.dispatch(1, first=0, groups=HTILE_WORDS // 64, off=HTILE,
                              records=HTILE_WORDS)
        self.run_draws(self.draw_state(Z32) + clear + self.partial_flush() + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.htile(), {Z_EXPANDED})
        self.healthy()

    def test_htile_clear_z16(self):
        self.surfaces(bytes(2), Z_EXPANDED)
        self.run_draws(self.draw_state(Z16) + self.dma_clear() + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        # A 64 KiB tile is 256x128 here: the draw's 0.5 (rounded either way) in
        # as many elements as it has pixels, the clear value in the others.
        values = struct.unpack('<%dH' % 0x8000, self.qt.read_mem(self.pa + DEPTH, 0x10000))
        drawn = sum(v in (0x7fff, 0x8000) for v in values)
        self.assertEqual((drawn, values.count(0xffff)), (PIXELS, 0x8000 - PIXELS))

    def test_htile_clear_stencil(self):
        self.surfaces(struct.pack('<f', 0.0), ZS_EXPANDED)
        state = self.draw_state(Z32, stencil=True)
        self.run_draws(state + self.auto_draw())
        self.assertEqual(self.white(), 0)
        self.run_draws(state + self.dma_clear() + self.auto_draw())
        self.assertEqual(self.white(), PIXELS)
        self.assertEqual(self.qt.read_mem(self.pa + STENCIL, PIXELS), b'\x40' * PIXELS)
        self.assertEqual(self.htile(), {ZS_EXPANDED})

    def test_htile_clear_on_host(self):
        """The host GPU fills the surfaces, behind what was drawn to them."""
        for name in ('by_dma', 'between_draws', 'by_compute', 'z16', 'stencil'):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                trace = os.path.join(d, 'trace.txt')
                with patch.dict(os.environ, PROSPERO_VK_GUEST='wait', PROSPERO_GPU_FRAME_FLUSH='1',
                                PROSPERO_GPU_FRAME_TRACE=trace):
                    other = Pm4('test_htile_clear_' + name)
                    result = other.run()
                self.assertTrue(result.wasSuccessful(), result.errors + result.failures)
                if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                    with open(trace) as lines:
                        self.assertTrue(any(' guest-fill ' in line for line in lines))

    def test_htile_left_alone(self):
        """Without HTile enabled, or with a part of it written, nothing is cleared."""
        self.surfaces(struct.pack('<f', 0.0), 0)
        self.run_draws(self.draw_state(Z32, htile=False) + self.auto_draw())
        self.assertEqual(self.white(), 0)
        self.assertEqual(self.htile(), {0})
        self.surfaces(struct.pack('<f', 0.0), Z_EXPANDED)
        self.qt.write_mem(self.pa + HTILE, bytes(4))
        self.run_draws(self.draw_state(Z32) + self.auto_draw())
        self.assertEqual(self.white(), 0)
        self.assertEqual(self.depth(), {0.0})
        self.assertEqual(self.htile(), {0, Z_EXPANDED})

    def view(self, slice_=0, level=0, flags=0):
        return pkt3(0x69, [0x002, slice_ | 5 << 13 | flags << 24 | level << 26])

    def planes(self, n):
        """The distinct depths in each of the first n tiles of 64 KiB."""
        data = self.qt.read_mem(self.pa + DEPTH, n * 0x10000)
        return [{v for v, in struct.iter_unpack('<f', data[i * 0x10000:(i + 1) * 0x10000])}
                for i in range(n)]

    def test_depth_view_slice(self):
        """RE3 draws each shadow map into a slice of its own."""
        self.qt.write_mem(self.pa + DEPTH, struct.pack('<f', 1.0) * 0x8000)
        state = self.draw_state(Z32, htile=False)
        self.run_draws(state + self.view(1) + self.auto_draw())
        self.assertEqual(self.planes(2), [{1.0}, {0.5}])
        self.run_draws(state + self.view(1) + self.auto_draw())
        self.assertEqual(self.white(), 0, 'slice 1 holds this depth')
        self.run_draws(state + self.view(0) + self.auto_draw())
        self.assertEqual((self.white(), self.planes(2)), (PIXELS, [{0.5}, {0.5}]))
        self.healthy()

    def test_depth_view_htile(self):
        """The fast clear of a slice, in that slice's own part of HTile."""
        self.qt.write_mem(self.pa + DEPTH, bytes(0x20000))
        self.qt.write_mem(self.pa + HTILE, struct.pack('<I', Z_EXPANDED) * 0x2000)
        self.qt.write_mem(self.pa + HTILE + 0x4000, bytes(HTILE_WORDS * 4))
        self.run_draws(self.draw_state(Z32) + self.view(1) + self.auto_draw())
        self.assertEqual((self.white(), self.planes(2)), (PIXELS, [{0.0}, {0.5}]))
        htile = self.qt.read_mem(self.pa + HTILE, 0x8000)
        self.assertEqual(htile, struct.pack('<I', Z_EXPANDED) * 0x2000)

    def test_depth_view_level(self):
        """256x256 with two levels: the small one is stored first."""
        self.qt.write_mem(self.pa + DEPTH, struct.pack('<f', 1.0) * 0x14000)
        state = self.draw_state(Z32, htile=False) + pkt3(0x69, [0x007, 255 << 16 | 255])
        state += pkt3(0x69, [0x010, Z32 | 24 << 4 | 1 << 16])
        self.run_draws(state + self.view(level=1) + self.auto_draw())
        self.assertEqual(self.planes(5), [{0.5}] + [{1.0}] * 4)
        # the colour target covers a quarter of level 0
        self.run_draws(state + self.view(level=0) + self.auto_draw())
        self.assertEqual(self.planes(5), [{0.5}] * 2 + [{1.0}] * 3)

    def test_depth_view_read_only(self):
        self.surfaces(struct.pack('<f', 1.0), ZS_EXPANDED)
        state = self.draw_state(Z32, htile=False)
        self.run_draws(state + self.view(flags=1) + self.auto_draw())
        self.assertEqual((self.white(), self.depth()), (PIXELS, {1.0}))
        self.run_draws(state + self.view(flags=2) + self.auto_draw())
        self.assertEqual((self.white(), self.depth()), (PIXELS, {0.5}))

    def stencil_on_and_off(self):
        """Draws on one depth surface with the stencil test on, off, on, off. All planes."""
        rng = random.Random(4)
        self.qt.write_mem(self.pa + DEPTH, struct.pack('<16384f', *[rng.random() for _ in range(16384)]))
        self.qt.write_mem(self.pa + STENCIL, rng.randbytes(0x10000))
        less, greater, always, write, test = 1 << 4, 4 << 4, 7 << 4, 1 << 2, 1 << 1

        def draw(control, box, ops=0, ref=0):
            x0, y0, x1, y1 = box
            return (pkt3(0x69, [0x0c, y0 << 16 | x0, y1 << 16 | x1]) + pkt3(0x69, [0x200, control]) +
                    pkt3(0x69, [0x10b, ops, ref, ref]) + self.auto_draw())
        replace, low = 3 << 4, 0x0f0f05         # on pass; write and compare 4 bits, 5
        self.run_draws(
            self.draw_state(Z32, stencil=True, htile=False) +
            draw(1 | always << 4 | test | less, (0, 0, 128, 64), replace, low) +
            draw(test | write | always, (16, 16, 80, 100)) +            # as if there were no stencil
            draw(1 | 2 << 8 | test | write | less, (0, 32, 128, 128), 0, low) +
            draw(test | greater, (64, 0, 128, 128)) + self.zpass(0))
        return [self.qt.read_mem(self.pa + at, size) for at, size in
                ((COLOR, PIXELS * 4), (DEPTH, 0x10000), (STENCIL, 0x10000), (ZPASS, 8))]

    def test_stencil_on_and_off(self):
        """Depth stays on the host GPU when a draw does not use the stencil bound with it."""
        def run(**env):
            trace = tempfile.mktemp('.txt')
            self.addCleanup(lambda: os.path.exists(trace) and os.unlink(trace))
            with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=trace, PROSPERO_GPU_FRAME_FLUSH='1', **env):
                other = Pm4('stencil_on_and_off')
                other.setUp()
                try:
                    got = other.stencil_on_and_off()
                finally:
                    other.tearDown()
                    other.doCleanups()
            sets = 0
            if os.path.exists(trace):
                with open(trace) as lines:
                    sets = sum(' rt-set ' in line for line in lines)
            return got, sets
        want, _ = run(PROSPERO_GPU_BACKEND='software')
        self.assertGreater(want[0].count(b'\xff' * 4), 100)
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            return
        for env, sets in (({}, 1), ({'PROSPERO_VK_RT_STENCIL': '0'}, 4)):
            got, seen = run(**env)
            for name, g, w in zip(('colour', 'depth', 'stencil', 'samples'), got, want):
                self.assertTrue(g == w, (name, env))
            self.assertEqual(seen, sets, env)


def load_tests(loader, _tests, _pattern):
    return unittest.TestSuite(Pm4(name) for name in loader.getTestCaseNames(Pm4)
                              if name in Pm4.__dict__)
