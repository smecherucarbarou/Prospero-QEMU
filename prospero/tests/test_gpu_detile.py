# SPDX-License-Identifier: MIT
"""Textures, depth and stencil detiled by the host GPU match the CPU's.

The same guest memory, filled at random, is read under every swizzle mode in
two emulators: one detiles on the host GPU (gpu_vk_detile.c), the other on the
CPU (PROSPERO_VK_DETILE=0). What the guest's programs then see must be the
same, byte for byte.
"""
import hashlib
import os
import random
import struct
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_image_store as store
from prospero.tests import test_gpu_engine as eng

pkt3 = ib.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'

WIDTH, HEIGHT = 152, 136        # no multiple of any tile
R8, R16F, RG8, R11G11B10F = 1, 13, 14, 36
RGBA8, HALF4, FLOAT4, BC1 = 56, 71, 77, 169
RGBA, BGRA, R001 = 0xfac, 0xf2e, 0x204
# every swizzle mode for three element sizes, four modes for the other formats
CASES = [(mode, fmt, RGBA) for mode in range(1, 28) for fmt in (RGBA8, HALF4, R8)]
CASES += [(mode, fmt, sel) for mode in (1, 5, 9, 27)
          for fmt, sel in ((RGBA8, BGRA), (RG8, RGBA), (R16F, RGBA),
                           (R16F, R001), (R11G11B10F, RGBA), (FLOAT4, RGBA), (BC1, RGBA))]


class Copies(store.CsImageStore):
    """A compute program loads each texture and stores what it sees."""

    def results(self):
        # A is the source of every case; only its descriptor differs.
        data = random.Random(1).randbytes(0x90000)
        self.qt.write_mem(self.pa + store.A, data)
        out = []
        for mode, fmt, sel in CASES:
            wide = fmt == FLOAT4
            dst = self.image(store.B, WIDTH, HEIGHT, 0, FLOAT4 if wide else HALF4)
            src = self.image(store.A, WIDTH, HEIGHT, mode, fmt, sel)
            self.run_copy(dst, src, WIDTH, HEIGHT)
            out.append(self.qt.read_mem(self.pa + store.B,
                                        WIDTH * HEIGHT * (16 if wide else 8)))
        self.healthy()
        return out


KEYS = 0xf0000
COMPRESSED = [(mode, fmt) for mode in (24, 25, 26, 27)
              for fmt in (RGBA8, HALF4, R11G11B10F, R16F, R8)]
RGB1 = 0x3ac                    # alpha 1, not the channel the format lacks


class Compressed(store.CsImageStore):
    """The same through DCC keys: some blocks are cleared, by any code."""

    def results(self):
        rng = random.Random(3)
        data = store.finite(rng.randbytes(0x90000))
        # Halves without NaNs, which a conversion may change
        data = struct.pack('<%dH' % (len(data) // 2),
                           *[h & 0xbfff for h, in struct.iter_unpack('<H', data)])
        self.qt.write_mem(self.pa + store.A, data)
        keys = bytes(rng.choice((0xff, 0xff, 0xff, 0, 0x40, 0x80, 0xc0)) for _ in range(0x2000))
        self.qt.write_mem(self.pa + KEYS, keys)
        out = []
        for mode, fmt in COMPRESSED:
            src = self.image(store.A, WIDTH, HEIGHT, mode, fmt,
                             {R16F: R001, R11G11B10F: RGB1}.get(fmt, RGBA))
            meta = self.va + KEYS >> 8
            src[6], src[7] = 1 << 21 | (meta & 0xff) << 24, meta >> 8
            self.run_copy(self.image(store.B, WIDTH, HEIGHT, 0, HALF4), src, WIDTH, HEIGHT)
            out.append(self.qt.read_mem(self.pa + store.B, WIDTH * HEIGHT * 8))
        self.healthy()
        return out


DEPTH, STENCIL, TARGET, VS, PS, COMMANDS = 0x200000, 0x280000, 0x40000, 0x3000, 0x3300, 0x1000
SIZE = 128
# (DB_Z_INFO format, depth mode, stencil mode or None, depth is written)
ATTACHMENTS = [
    (3, 24, None, False), (3, 8, None, True), (1, 4, None, False),
    (1, 24, 24, False), (1, 8, 9, True), (3, 27, 5, False),
]


class Draws(ib.TestPm4Trace):
    """A triangle at depth 0.5 tested against depth and stencil from memory."""

    def results(self):
        va, pa = self.map_vmid2()
        self.qt.writeq(0x1002008, (pa + 0x200000) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (va >> 12) + 1023)
        # the trace test's full screen triangle, its z 0.5
        self.qt.write_mem(pa + VS, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e0602f0, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        # white
        self.qt.write_mem(pa + PS, eng.pack([0x7e0002f2, 0xf800080f, 0, 0xbf810000]))
        rng = random.Random(2)
        stencil = rng.randbytes(0x10000)
        out = []
        for case, (zfmt, mode, smode, write) in enumerate(ATTACHMENTS):
            if zfmt == 3:
                depth = struct.pack('<%df' % 0x8000, *[rng.random() for _ in range(0x8000)])
            else:
                depth = rng.randbytes(0x20000)
            depth_at, stencil_at = DEPTH + case * 0x20000, STENCIL + case * 0x20000
            target = TARGET + case * 0x10000
            self.qt.write_mem(pa + depth_at, depth)
            self.qt.write_mem(pa + stencil_at, stencil)
            self.qt.write_mem(pa + target, bytes(SIZE * SIZE * 4))
            z, s = (va + depth_at) >> 8, (va + stencil_at) >> 8
            b = pkt3(0x76, [0x48, (va + VS) >> 8, 0, 0, 0])
            b += pkt3(0x69, [0x318, (va + target) >> 8, 0, 0, 0, 0x828])
            b += pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
            b += pkt3(0x69, [0x3b8, 27 << 14])
            b += pkt3(0x79, [0x242, 4])
            b += pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
            b += pkt3(0x69, [0x1b3, 0x300, 0x300])
            b += pkt3(0x69, [0x007, (SIZE - 1) << 16 | (SIZE - 1)])
            b += pkt3(0x69, [0x010, zfmt | mode << 4,
                             0 if smode is None else 1 | smode << 4, z, s, z, s])
            # depth: LESS, written if asked; stencil: (value & 0xc0) == 0x40
            control = 1 << 1 | 1 << 4 | (1 << 2 if write else 0)
            if smode is not None:
                control |= 1 | 2 << 8
            b += pkt3(0x69, [0x200, control])
            b += pkt3(0x69, [0x10b, 0, 0xc040, 0xc040])
            b += pkt3(0x76, [8, (va + PS) >> 8, 0, 0, 0])
            b += pkt3(0x2d, [3, 2])
            b += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, case + 1, 0, 0])
            self.run_ib(va, pa, b, case)
            self.qt.write_mem(pa + COMMANDS, bytes(len(b) * 4))
            colour = self.qt.read_mem(pa + target, 0x10000)
            passed = sum(colour[i:i + 4] == b'\xff' * 4 for i in range(0, len(colour), 4))
            self.assertGreater(passed, SIZE, (case, 'all pixels failed the tests'))
            self.assertLess(passed, SIZE * SIZE - SIZE, (case, 'all pixels passed'))
            out.append(colour + self.qt.read_mem(pa + depth_at, 0x20000))
        cp = self.state()['cp']
        self.assertEqual(cp['draw_completed'], len(ATTACHMENTS), cp)
        return out

    def run_ib(self, va, pa, words, case):
        """One IB per case; the ring keeps going."""
        self.qt.write_mem(pa + COMMANDS, eng.pack(words))
        ring = ib.indirect_buffer(va + COMMANDS, (2 << 24) | len(words))
        if case == 0:
            self.gfx_submit(ring)
            self.wp = len(ring)
        else:
            self.qt.write_mem(ib.GFX_RING + self.wp * 4, eng.pack(ring))
            self.wp += len(ring)
            self.reg(ib.HQD_WPTR, self.wp)
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2004, 4) == eng.pack([case + 1]))
        self.assertEqual(self.state()['cp']['blocked_queues'], 0, self.state()['cp'])


@unittest.skipUnless(VULKAN, 'detiling on the host GPU is the Vulkan backend\'s')
class TestGpuDetile(unittest.TestCase):
    def emulate(self, harness, detile):
        with patch.dict(os.environ, PROSPERO_VK_DETILE=detile):
            test = harness('setUp')
            test.setUp()
            try:
                return test.results(), test.log.read_text(errors='replace')
            finally:
                test.tearDown()
                test.doCleanups()

    def compare(self, harness, cases, expected_log):
        gpu, log = self.emulate(harness, '1')
        for line in expected_log:
            self.assertIn('detiling on the GPU, ' + line, log)
        cpu, log = self.emulate(harness, '0')
        self.assertNotIn('detiling on the GPU', log)
        for case, got, want in zip(cases, gpu, cpu):
            self.assertEqual(hashlib.sha256(got).hexdigest(), hashlib.sha256(want).hexdigest(),
                             case)
        self.assertEqual(len(gpu), len(cases))
        return gpu

    def test_textures(self):
        # mode 0 copies elements; mode 2 picks the bytes of 8-bit formats
        lines = ['%d-byte elements, mode %d' % kind
                 for kind in ((1, 2), (2, 2), (4, 2), (2, 0), (4, 0), (8, 0), (16, 0))]
        results = self.compare(Copies, CASES, lines)
        # the swizzle modes do place the elements differently
        self.assertGreater(len(set(results)), len(CASES) // 3)

    def test_compressed(self):
        lines = ['4-byte elements, mode 0', '8-byte elements, mode 0', '2-byte elements, mode 0']
        images = self.compare(Compressed, COMPRESSED, lines)
        # The interpreter asks for the key of each texel.
        with patch.dict(os.environ, PROSPERO_GPU_BACKEND='software'):
            texels, _ = self.emulate(Compressed, '0')
        for case, got, want in zip(COMPRESSED, images, texels):
            self.assertEqual(got, want, case)
        self.assertGreater(len(set(images)), len(COMPRESSED) // 2)

    def test_depth_and_stencil(self):
        lines = ['1-byte elements, mode 0', '2-byte elements, mode 0',
                 '2-byte elements, mode 1', '4-byte elements, mode 0']
        self.compare(Draws, ATTACHMENTS, lines)


def load_tests(_loader, _tests, _pattern):
    suite = unittest.TestSuite()
    for name in ('test_textures', 'test_compressed', 'test_depth_and_stencil'):
        suite.addTest(TestGpuDetile(name))
    return suite
