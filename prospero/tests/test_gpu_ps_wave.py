# SPDX-License-Identifier: MIT
"""Wave reductions, global loads and integer textures in a pixel shader, on both backends.

RE3's lighting pass merges the light masks of a wave and visits every light in
the result. Which pixels share a wave is up to the hardware, so the picture
must not depend on it. The Vulkan backend rejected the program and a
1920x2160 draw took 1 s in software (run 438).
"""
import random
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_f16 as f
from prospero.tests import test_gpu_image_sample as img
from prospero.tests import test_gpu_vertex_soffset as vs

SIZE, TABLE, CODE = vs.SIZE, 0x5000, 0x3400
TEXTURE, UNORM8, UINT8 = 0x50000, 56, 60
SKIP = 5                                # this column of each 8x8 tile is not lit

LOOP = [0xbf068004,                     # s_cmp_eq_u32 s4, 0
        0xbf850000,                     # s_cbranch_scc1 done (patched)
        0xbe861304,                     # s_ff1_i32_b32 s6, s4
        0x8f070681,                     # s_lshl_b32 s7, 1, s6
        0x8a040704,                     # s_andn2_b32 s4, s4, s7
        0xbe96047e,                     # s_mov_b64 s22, exec
        *f.vop2(0x1b, 7, 7, f.V(2)),    # v7 = own mask & bit
        0x7daa0e80,                     # v_cmpx_ne_u32 0, v7
        *f.vop1(1, 8, 6),
        *f.vop2(0x1a, 8, 132, f.V(8)),
        0xdc348000, 0x08000008,         # global_load_dwordx2 v[8:9], v8, s[0:1]
        0xbf8c3f70,
        *f.vop2(0x25, 10, f.V(9), f.V(10)),
        0xbefe0416]                     # s_mov_b64 exec, s22
LOOP.append(0xbf820000 | -(len(LOOP) + 1) & 0xffff)     # s_branch
LOOP[1] |= len(LOOP) - 2


def shader(reduce_op):
    fold = [w for ctrl in (0x111, 0x112, 0x114, 0x118)
            for w in (reduce_op << 25 | 5 << 17 | 5 << 9 | 0xfa, 0xff000005 | ctrl << 8)]
    return [*f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)),   # pixel position
            *f.vop2(0x1b, 0, 135, f.V(0)), *f.vop2(0x1b, 1, 135, f.V(1)),
            *f.vop1(1, 3, 129),
            *f.vop2(0x1a, 2, f.V(0), f.V(3)), *f.vop2(0x1a, 4, f.V(1), f.V(3)),
            *f.vop2(0x1c, 2, f.V(2), f.V(4)),           # v2 = 1 << x % 8 | 1 << y % 8
            *f.vop1(1, 10, 128),
            0xbe94047e,                                 # s_mov_b64 s20, exec
            0x7daa0000 | 128 + SKIP,                    # v_cmpx_ne_u32 SKIP, v0
            0xbeea287e,                                 # s_orn2_saveexec_b64 vcc, exec
            *f.vop2(1, 5, 128, f.V(2)), *fold,
            0xd7780006 | 3 << 11, 0x03058305,           # v_permlanex16_b32 v6, v5, -1, -1
            *f.vop2(reduce_op, 5, f.V(5), f.V(6)),
            0xbefe046a,                                 # s_mov_b64 exec, vcc
            *f.vop3(0x360, 4, f.V(5), 128 + 31), *f.vop3(0x360, 5, f.V(5), 128 + 63),
            0x88040504,                                 # s_or_b32 s4, s4, s5
            *LOOP,
            0xbefe0414,                                 # s_mov_b64 exec, s20
            *f.vop1(6, 10, f.V(10)),
            *f.vop2(8, 10, f.LIT, f.V(10)), 0x3b808081,     # / 255
            *f.vop1(1, 11, 128), *f.vop1(1, 12, 242),
            0xf800080f, 0x0c0b0b0a, 0xbf810000]


def texel_shader(sample):
    """red = texel.r & 255, green = texel.r >> 23, of the texel's 32 bits."""
    if sample:
        at = [*f.vop2(3, 0, f.LIT, f.V(0)), 0x3e99999a, *f.vop2(3, 1, f.LIT, f.V(1)), 0x3e99999a,
              *f.vop2(8, 0, f.LIT, f.V(0)), img.f32(1 / SIZE),
              *f.vop2(8, 1, f.LIT, f.V(1)), img.f32(1 / SIZE),
              0xf09c0108, 0x00400400]           # image_sample_lz v4, v[0:1], s[0:7], s[8:11]
    else:
        at = [*f.vop1(7, 0, f.V(0)), *f.vop1(7, 1, f.V(1)),
              0xf0000108, 0x00000400]           # image_load v4, v[0:1], s[0:7]
    return [*at, *f.vop2(0x1b, 5, f.LIT, f.V(4)), 255, *f.vop2(0x16, 6, 128 + 23, f.V(4)),
            *f.vop1(6, 5, f.V(5)), *f.vop1(6, 6, f.V(6)),
            *f.vop2(8, 5, f.LIT, f.V(5)), 0x3b808081, *f.vop2(8, 6, f.LIT, f.V(6)), 0x3b808081,
            *f.vop1(1, 7, 128), *f.vop1(1, 8, 242),
            0xf800080f, 0x08070605, 0xbf810000]


class Base(vs.Base):
    def draw_lights(self, code, users=None, texels=None, state=()):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + 0x3000, eng.pack(vs.VS))
        self.qt.write_mem(pa + CODE, eng.pack(code))
        self.qt.write_mem(pa + vs.VERTS, eng.pack(vs.FULL))
        self.qt.write_mem(pa + TABLE, eng.pack(
            [w for i in range(32) for w in (0xbad, 1 << i % 8, 0xbad, 0xbad)]))
        if texels:
            self.qt.write_mem(pa + TEXTURE, texels)
        users = users(va) if users else [va + TABLE, 0]
        self.qt.write_mem(pa + vs.TARGET, vs.OLD * SIZE * SIZE)
        self.qt.write_mem(pa + vs.FENCE, bytes(4))
        vsharp = [va + vs.VERTS, 8 << 16, 3,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 5 << 1])
        words += ib.pkt3(0x76, [0x4c, *vsharp, 0])
        words += ib.pkt3(0x69, [0x1b3, 0x300, 0x300])   # POS_X, POS_Y
        words += ib.pkt3(0x69, [0x318, (va + vs.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x79, [0x242, 4])
        words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
        words += ib.pkt3(0x76, [8, (va + CODE) >> 8, 0, 0, len(users) << 1, *users])
        words += list(state)
        words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + vs.FENCE, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.assertEqual(self.qt.read_mem(pa + vs.FENCE, 4), eng.pack([0xfeed]),
                         self.state())
        return self.qt.read_mem(pa + vs.TARGET, SIZE * SIZE * 4)

    def lights(self):
        got = self.draw_lights(shader(0x1c))
        want = b''.join(bytes([0, 0, 0 if x % 8 == SKIP else 1 << x % 8 | 1 << y % 8, 255])
                        for y in range(SIZE) for x in range(SIZE))
        self.assertEqual(got, want)


    def texels(self, sample, fmt):
        """The format is only in the T#: the program and its address do not change."""
        pitch = max(SIZE, 64)
        data = random.Random(7).randbytes(pitch * SIZE * 4)

        def users(va):
            t = img.tsharp(va + TEXTURE, pitch, SIZE)
            t[1] = t[1] & ~(0x1ff << 20) | fmt << 20
            return t + img.ssharp(linear=1, mip=0)
        got = self.draw_lights(texel_shader(sample), users, data)
        red = [data[(y * pitch + x) * 4] for y in range(SIZE) for x in range(SIZE)]
        if fmt == UINT8:
            self.assertEqual(got[2::4], bytes(red))
            self.assertEqual(got[1::4], bytes(SIZE * SIZE))
        elif not sample:
            self.assertEqual(got[1::4], bytes(img.f32(v / 255) >> 23 for v in red))


class TestPsWaveSoftware(Base):
    def test_texels(self):
        self.texels(False, UINT8)

    def test_texels_sampled(self):
        self.texels(True, UINT8)

    def test_lights(self):
        self.lights()


class TestPsWaveVulkan(Base):
    backend = 'vulkan'

    def test_lights(self):
        self.lights()
        self.assertEqual(self.software_runs(), [])

    def test_texels(self):
        for fmt in (UNORM8, UINT8, UNORM8):
            with self.subTest(fmt=fmt):
                self.texels(False, fmt)
        self.assertEqual(self.software_runs(), [])

    def test_texels_sampled(self):
        self.texels(True, UINT8)
        self.assertEqual(self.software_runs(), [])

    def test_sum_stays_in_software(self):
        """A sum over the wave does depend on the wave."""
        self.draw_lights(shader(0x25))
        self.assertIn('DPP', ' '.join(self.software_runs()))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([
        *map(TestPsWaveSoftware, ('test_lights', 'test_texels', 'test_texels_sampled')),
        *map(TestPsWaveVulkan, ('test_lights', 'test_texels', 'test_texels_sampled',
                                'test_sum_stays_in_software'))])


if __name__ == '__main__':
    unittest.main()
