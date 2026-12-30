# SPDX-License-Identifier: MIT
"""Image sample, gather4, get_lod, get_resinfo and load forms, on both backends.

Each case draws a 64x64 target with a hand-assembled pixel shader that builds
the address registers from the pixel position, runs one MIMG instruction and
exports the four results. The software backend's image is the reference; the
Vulkan backend must give the same bytes (within 1, as host filtering has fewer
weight bits), and a form it does not take must say why and still match.
"""
import re
import struct
import unittest

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

SIZE = cd.SIZE                              # 64
PS_CODE, PS_STRIDE = 0x20000, 0x200
MIPPED, ROW, ARRAY, VOLUME, CUBE = 0x40000, 0x60000, 0x70000, 0x90000, 0xb0000
TILED, BLOCKS, STREAMED = 0x100000, 0x180000, 0x1f0000  # the last before the leaf's end
COMMANDS = 0x30000
MATERIAL_TABLE = 0x58000
TARGET_BYTES = SIZE * SIZE * 4
A16, D16 = 1 << 30, 1 << 31


def align(n, to):
    return (n + to - 1) // to * to


def texel(level, x, y, layer=0):
    return ((x * 29 + y * 3 + layer * 90) & 255, (y * 23 + x * 5) & 255,
            (level * 60 + layer * 40 + 20) & 255, 255 - (x & 63))


def chain(width, height, levels, layers=1):
    """A linear mip chain as GFX10 lays it out: smallest level first."""
    out = bytearray()
    for layer in range(layers):
        for level in reversed(range(levels)):
            w, h = max(1, width >> level), max(1, height >> level)
            for y in range(h):
                for x in range(align(w, 64)):
                    out += bytes(texel(level, x, y, layer) if x < w else (0, 0, 0, 0))
    return bytes(out)


# Which coordinate bit each address bit of a SW_64KB_S tile takes, by element size
SWIZZLE = {4: '- - x0 x1 y0 y1 y2 x2 y3 x3 y4 x4 y5 x5 y6 x6'.split(),
           8: '- - - x0 y0 y1 x1 x2 y2 x3 y3 x4 y4 x5 y5 x6'.split()}
# Where AddrLib puts the levels of the mip tail in that tile, in elements
TAIL = {4: [(64, 0), (0, 64), (32, 0), (0, 32)],
        8: [(64, 0), (0, 32), (32, 0), (0, 16), (16, 0), (8, 8), (0, 12), (0, 8)]}


def tiled_chain(size, levels, layers, bpe, full, element):
    """SW_64KB_S: the tail's tile, then the `full` levels of one tile each."""
    out = bytearray()
    for layer in range(layers):
        data = bytearray(0x10000 * (1 + full))
        for level in range(levels):
            n = max(1, size >> level)
            base, (tx, ty) = 0x10000 * (full - level), (0, 0)
            if level >= full:
                base, (tx, ty) = 0, TAIL[bpe][level - full]
            for y in range(n):
                for x in range(n):
                    at = base
                    for bit, source in enumerate(SWIZZLE[bpe]):
                        if source != '-':
                            value = x + tx if source[0] == 'x' else y + ty
                            at |= (value >> int(source[1]) & 1) << bit
                    data[at:at + bpe] = element(level, x, y, layer)
        out += data
    return bytes(out)


def rgb565(level, x, y, layer):
    return (x * 5 + layer * 9) & 31, (y * 7 + x) & 63, (level * 6 + layer * 3 + 1) & 31


def bc1(level, x, y, layer):
    """A block of one colour."""
    r, g, b = rgb565(level, x, y, layer)
    return struct.pack('<HHI', r << 11 | g << 5 | b, r << 11 | g << 5 | b, 0)


def tsharp(at, width, height, kind=9, levels=1, depth=1, sw=0, fmt=56, min_lod=0):
    w, h = width - 1, height - 1
    return [at >> 8 & 0xffffffff,
            at >> 40 | int(min_lod * 256) << 8 | fmt << 20 | (w & 3) << 30, w >> 2 | h << 14,
            0xfac | (levels - 1) << 16 | sw << 20 | kind << 28, depth - 1, (levels - 1) << 4, 0, 0]


def ssharp(linear=0, mip=1, wrap=0, func=0, border=0):
    return [wrap | wrap << 3 | wrap << 6 | func << 12, 0xfff << 12,
            linear << 20 | linear << 22 | mip << 26, border << 30]


def f32(value):
    return struct.unpack('<I', struct.pack('<f', value))[0]


# ------------------------------------------------------------- shader words

def vop1(op, dst, src):
    return [0x7e000000 | dst << 17 | op << 9 | src]


def vop2(op, dst, vsrc1, src0):
    return [op << 25 | dst << 17 | vsrc1 << 9 | src0]


def movk(dst, bits):
    return vop1(1, dst, 255) + [bits]


V = 256
ADD_F, MUL_F, LSHR, AND, ADD_U = 3, 8, 0x16, 0x1b, 0x25
CVT_F_U, CVT_U_F, CVT_HF, CVT_F_H = 6, 7, 0x0a, 0x0b


def component(dst, spec):
    """spec: an int, a float, ('p', a, b, c) = a*px + b*py + c, ('i', axis, add)
    = the pixel column (0) or row (1) plus add, or ('h', lo, hi): two halves."""
    if isinstance(spec, int):
        return movk(dst, spec & 0xffffffff)
    if isinstance(spec, float):
        return movk(dst, f32(spec))
    if spec[0] == 'p':
        _, a, b, c = spec
        words = vop2(MUL_F, dst, 0, 255) + [f32(a)]
        words += vop2(MUL_F, 40, 1, 255) + [f32(b)]
        words += vop2(ADD_F, dst, 40, V + dst)
        return words + vop2(ADD_F, dst, dst, 255) + [f32(c)]
    if spec[0] == 'i':
        _, axis, add = spec
        return vop1(CVT_U_F, dst, V + axis) + vop2(ADD_U, dst, dst, 255) + [add]
    words = []
    for reg, part in zip((41, 42), spec[1:]):
        words += component(reg, part)
        integer = isinstance(part, int) or isinstance(part, tuple) and part[0] == 'i'
        if not integer:                     # a float coordinate becomes f16
            words += vop1(CVT_HF, reg, V + reg) + vop2(AND, reg, reg, 255) + [0xffff]
    # v_lshl_or_b32 dst, v42, 16, v41
    return words + [0xd76f0000 | dst, (V + 42) | (128 + 16) << 9 | (V + 41) << 18]


def program(op, dim, address, dmask, flags, post, pre=()):
    words = [0xbe94047e,                    # s_mov_b64 s[20:21], exec
             0xbefe0a7e, *pre]              # s_wqm_b64 exec, exec
    for i in range(4):
        words += movk(4 + i, 0)
    for i, spec in enumerate(address):
        words += component(8 + i, spec)
    words += [0xf0000000 | (op & 0x7f) << 18 | op >> 7 | dmask << 8 | dim << 3,
              8 | 4 << 8 | 2 << 21 | flags, 0xbf8c3f70]
    if post == 'd16':                       # unpack v4, v5 into v4..v7
        words += vop2(LSHR, 7, 5, 128 + 16) + vop1(1, 6, V + 5)
        words += vop2(LSHR, 5, 4, 128 + 16)
        for r in range(4, 8):
            words += vop1(CVT_F_H, r, V + r)
    elif post == 'uint':
        for r in range(4, 8):
            words += vop1(CVT_F_U, r, V + r) + vop2(MUL_F, r, r, 255) + [f32(1 / 64)]
    elif post == 'lod':
        for r in (4, 5):
            words += vop2(MUL_F, r, r, 255) + [f32(0.125)]
    return words + [0xbefe0414,             # s_mov_b64 exec, s[20:21]
                    0xf800080f, 0x07060504, 0xbf810000]


# ------------------------------------------------------------------- cases

def scale(k):
    """Normalised coordinates that step k texels of 64 per pixel."""
    return ('p', k / 64, 0.0, 0.0), ('p', 0.0, k / 64, 0.0)


U, W = scale(2)
U5, W5 = scale(2.5)
REF = ('p', 1 / 64, 0.0, 0.0)               # the value compared with red
OFFSET = 0x3e03                             # x + 3, y - 2
GRADIENT = [4 / 64, 0.0, 0.0, 4 / 64]       # four texels per pixel: LOD 2
NEAR = ssharp()
SMOOTH = ssharp(linear=1, mip=2)
SHADOW = ssharp(linear=1, func=3)           # less or equal

TEXTURES = {
    'mipped': (MIPPED, chain(64, 64, 4), 9, 64, 64, 4, 1),
    'row': (ROW, chain(64, 1, 1), 8, 64, 1, 1, 1),
    'array': (ARRAY, chain(16, 16, 1, 4), 13, 16, 16, 1, 4),
    'volume': (VOLUME, chain(16, 16, 1, 4), 10, 16, 16, 1, 4),
    'cube': (CUBE, chain(16, 16, 1, 6), 11, 16, 16, 1, 6),
    'tiled_array': (TILED, tiled_chain(128, 5, 3, 4, 1, lambda *a: bytes(texel(*a))),
                    13, 128, 128, 5, 3, 9),
    # 32x32 blocks: even level 0 is in the tail
    'bc_array': (BLOCKS, tiled_chain(32, 8, 3, 8, 0, bc1), 13, 128, 128, 8, 3, 9, 169),
    # a streamed texture: the memory of level 0 is not mapped
    'streamed': (STREAMED, tiled_chain(128, 5, 1, 4, 1, lambda *a: bytes(texel(*a)))[:0x10000],
                 9, 128, 128, 5, 1, 9, 56, 1.0),
    'streamed_no_lod': (STREAMED, b'', 9, 128, 128, 5, 1, 9),
    'streamed_fading': (STREAMED, b'', 9, 128, 128, 5, 1, 9, 56, 1.5),
}


def case(op, address, sampler=NEAR, dim=1, dmask=0xf, flags=0, post='', texture='mipped',
         software=None, pre=()):
    return dict(op=op, address=address, sampler=sampler, dim=dim, dmask=dmask, flags=flags,
                post=post, texture=texture, software=software, pre=pre)


# RE3 builds the sampler of opcode 0xa0 itself, the last dword from a mask of quads
INLINE = [0x9288ac8c,                       # s_bfm_b64 s[8:9], 12, 44
          0xbe8a03ff, NEAR[2],              # s_mov_b32 s10, filters
          0xbeea2d7e, 0x8f0b8c6a]           # s_quadmask_b64 vcc, exec; s11 = vcc_lo << 12

# The texture's descriptor from a table, by an index another entry holds: how
# RE3's materials pick theirs. s0..s7 come with another texture's.
MATERIALS = 0x40000000 + MATERIAL_TABLE     # map_vmid2's va
FROM_TABLE = [0xbe9803ff, MATERIALS, 0xbe9903ff, 0,                # s[24:27]: 96 bytes
              0xbe9a03ff, 96, 0xbe9b03ff, 0x01040fac,
              0xf420070c, 0xfa000000,       # s_buffer_load_dword s28, s[24:27], 0
              0x8f1c851c,                   # s_lshl_b32 s28, s28, 5
              0xf42c000c, 0x38000000]       # s_buffer_load_dwordx8 s[0:7], s[24:27], s28

CASES = {
    'sample': case(0x20, [U, W]),
    # an unnamed form of RE3: one bit per quad above the border colour index
    'sample_a0': case(0xa0, [U, W], NEAR[:3] + [0xffff << 12]),
    'sample_table': case(0x20, [U, W], SMOOTH, texture='array', pre=FROM_TABLE),
    'sample_a0_inline': case(0xa0, [U, W], SMOOTH, pre=INLINE),
    'sample_a0_red_alpha': case(0xa0, [U5, W5], SMOOTH, dmask=9),
    'sample_trilinear': case(0x20, [U5, W5], SMOOTH),
    'sample_b': case(0x25, [1.0, U, W]),
    'sample_l': case(0x24, [U, W, 2.0]),
    'sample_l_varying': case(0x24, [U, W, ('p', 3 / 64, 0.0, 0.0)], SMOOTH),
    'sample_lz': case(0x27, [U, W]),
    'sample_cl': case(0x21, [U, W, 2.0]),
    'sample_b_cl': case(0x26, [1.0, U, W, 2.5], SMOOTH),
    'sample_d': case(0x22, GRADIENT + [U, W]),
    'sample_cd': case(0x68, GRADIENT + [U, W]),
    'sample_d_varying': case(0x22, [('p', 0.0, 1 / 640, 0.0), 0.0, 0.0,
                                    ('p', 1 / 640, 0.0, 0.0), U, W], SMOOTH),
    'sample_o': case(0x30, [OFFSET, U, W]),
    'sample_lz_o_linear': case(0x37, [OFFSET, U5, W5], SMOOTH),
    'sample_c': case(0x28, [REF, U, W], SHADOW),
    'sample_c_lz': case(0x2f, [REF, U5, W5], SHADOW),
    'sample_c_b_o': case(0x3d, [OFFSET, 1.0, REF, U, W], SHADOW),
    'sample_c_d_cl_o': case(0x3b, [OFFSET, REF] + GRADIENT + [U5, W5, 1.0], SHADOW),
    'gather4': case(0x40, [U5, W5], dmask=1),
    'gather4_lz_green': case(0x47, [U5, W5], dmask=2),
    'gather4_c_lz': case(0x4f, [REF, U5, W5], SHADOW, dmask=1),
    'gather4_o': case(0x50, [OFFSET, U5, W5], dmask=1),
    'gather4_l': case(0x44, [U5, W5, 1.0], dmask=4),
    'border': case(0x27, [('p', 2 / 64, 0.0, -0.5), W], ssharp(wrap=6, border=2)),
    'mirror': case(0x27, [('p', 3 / 64, 0.0, -1.0), W], ssharp(wrap=1)),
    'mirror_manual': case(0x37, [OFFSET, ('p', 3 / 64, 0.0, -1.0), W], ssharp(linear=1, wrap=1)),
    'get_lod': case(0x60, [U5, W5], SMOOTH, dmask=3, post='lod'),
    'resinfo': case(0x0e, [1], post='uint'),
    'load': case(0x00, [('i', 0, 0), ('i', 1, 0)]),
    'load_outside': case(0x00, [('i', 0, 32), ('i', 1, 0)]),
    'load_mip': case(0x01, [('i', 0, 0), ('i', 1, 0), 2]),
    'a16_sample_l': case(0x24, [('h', U, W), ('h', 2.0, 0.0)], flags=A16),
    'a16_sample_b': case(0x25, [('h', 1.0, 0.0), ('h', U, W)], flags=A16),
    'a16_load_mip': case(0x01, [('h', ('i', 0, 0), ('i', 1, 0)), 1], flags=A16),
    'g16_sample_d': case(0xa2, [('h', 4 / 64, 0.0), ('h', 0.0, 4 / 64), U, W]),
    'd16_sample': case(0x20, [U, W], flags=D16, post='d16'),
    'd16_gather': case(0x47, [U5, W5], dmask=1, flags=D16, post='d16'),
    # what the host does not take yet: the views of other dimensions
    'sample_1d': case(0x20, [U], dim=0, texture='row', software='texture type'),
    'load_1d': case(0x00, [('i', 0, 0)], dim=0, texture='row', software='texture type'),
    'sample_2d_array': case(0x27, [U, W, ('p', 4 / 64, 0.0, 0.0)], dim=5, texture='array'),
    'load_3d': case(0x00, [('i', 0, 0), ('i', 1, 0), 2], dim=2, texture='volume'),
    'sample_3d_linear': case(0x27, [U, W, ('p', 1 / 64, 0.0, 0.0)], ssharp(linear=1), dim=2,
                             texture='volume'),
    'sample_cube': case(0x27, [('p', 1 / 64, 0.0, 1.0), ('p', 0.0, 1 / 64, 1.0),
                               ('p', 5 / 64, 0.0, 0.0)], dim=3, texture='cube'),
    'array_level0': case(0x24, [U, W, 1.0, 0.0], dim=5, texture='tiled_array'),
    'array_level1': case(0x24, [U, W, 2.0, 1.0], dim=5, texture='tiled_array'),
    'array_level3': case(0x24, [U, W, 1.0, 3.0], dim=5, texture='tiled_array'),
    'array_trilinear': case(0x24, [U5, W5, 1.0, ('p', 4 / 64, 0.0, 0.0)], SMOOTH, dim=5,
                            texture='tiled_array'),
    'bc_level0': case(0x24, [U, W, 2.0, 0.0], dim=5, texture='bc_array'),
    'bc_level2': case(0x24, [U, W, 1.0, 2.0], dim=5, texture='bc_array'),
    'bc_level5': case(0x24, [U, W, 1.0, 5.0], dim=5, texture='bc_array'),
    'bc_level6': case(0x24, [U, W, 2.0, 6.0], dim=5, texture='bc_array'),
    'min_lod': case(0x24, [U, W, 0.0], texture='streamed'),
    'min_lod_mip2': case(0x24, [U, W, 2.0], SMOOTH, texture='streamed'),
    'min_lod_fading': case(0x24, [U, W, 0.0], SMOOTH, texture='streamed_fading'),
    'min_lod_no_filter': case(0x24, [U, W, 2.0], ssharp(mip=0), texture='streamed'),
    'unmapped_level': case(0x24, [U, W, 2.0], texture='streamed_no_lod'),
}


class SampleSoftware(cd.Base):
    def run_cases(self, guards=None):
        """Draw every case; return name -> the target's bytes."""
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + self.vs_at, eng.pack(cd.VS))
        self.qt.write_mem(pa + cd.EMPTY, eng.pack([0x41000000] * 256))
        self.qt.write_mem(pa + cd.VERTS, eng.pack(cd.FULL))
        self.qt.write_mem(pa + cd.TABLE + 32, eng.pack(
            [va + cd.VERTS, 8 << 16, 3, 4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24]))
        self.qt.write_mem(pa + MATERIAL_TABLE, eng.pack([2] * 16 + tsharp(va + MIPPED, 64, 64, 9, 4)))
        for at, data, *_ in TEXTURES.values():
            self.qt.write_mem(pa + at, data)
        images, wp = {}, 0
        cases = CASES if guards is None else guards
        for n, (name, c) in enumerate(cases.items()):
            at = PS_CODE + n * PS_STRIDE
            if guards is None:
                code = program(c['op'], c['dim'], c['address'], c['dmask'], c['flags'], c['post'],
                               c['pre'])
                tex, _, kind, width, height, levels, depth, *more = TEXTURES[c['texture']]
                user = tsharp(va + tex, width, height, kind, levels, depth, *more) + c['sampler']
            else:
                # Identical shader, address and descriptor. Change only the last
                # texel so that a cached variant must check its guard again.
                at = PS_CODE
                user = tsharp(va + ROW, SIZE, SIZE)
                user[1] = (user[1] & ~(0x1ff << 20)) | (22 << 20)
                user[3] = 9 << 28 | 0x204
                self.qt.write_mem(pa + ROW, eng.pack([f32(-1.0)] * (SIZE * SIZE - 1) + [c]))
                code = [0xbe94047e] + vop1(CVT_U_F, 8, V) + vop1(CVT_U_F, 9, V + 1)
                for reg, value in enumerate((0., 1., 0., 1.), 4):
                    code += movk(reg, f32(value))
                code += [0xf0000108, 0x1d08, 0xbf8c3f70,  # image_load v29
                         0x7c223a80, 0xbf880004,          # cmpx 0 < v29, execz
                         0xd761001e, 0x00000080,          # writelane v30, 0, s0
                         *movk(4, f32(1.0)), 0xbefe0414,  # restore EXEC
                         0xf800080f, 0x07060504, 0xbf810000]
            self.assertLessEqual(len(code) * 4, PS_STRIDE, name)
            self.qt.write_mem(pa + at, eng.pack(code))
            self.qt.write_mem(pa + cd.TARGET, cd.OLD * SIZE * SIZE)
            self.qt.write_mem(pa + cd.FENCE, bytes(4))
            words = ib.pkt3(0x76, [0x48, (va + self.vs_at) >> 8, 0, 0, 5 << 1])
            words += ib.pkt3(0x76, [0x4c, va + cd.TABLE, 0, 2 << 4, 0, 0])
            words += ib.pkt3(0x69, [0x318, (va + cd.TARGET) >> 8, 7, SIZE - 1, 0, 0x828])
            words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
            words += ib.pkt3(0x79, [0x242, 4])
            words += ib.pkt3(0x69, [0x0c, 0, SIZE << 16 | SIZE])
            words += ib.pkt3(0x69, [0x1b3, 0x300, 0x300])      # POS_X, POS_Y
            words += ib.pkt3(0x76, [8, (va + at) >> 8, 0, 0, len(user) << 1])
            words += ib.pkt3(0x76, [0x0c, *user])
            words += ib.pkt3(0x2d, [3, 2])
            words += ib.pkt3(0x49, [0, 1 << 29, va + cd.FENCE, 0, 0xfeed, 0, 0])
            self.qt.write_mem(pa + COMMANDS + n * 0x100, eng.pack(words))
            ring = ib.indirect_buffer(va + COMMANDS + n * 0x100, (2 << 24) | len(words))
            if not wp:
                self.gfx_submit(ring)
            else:
                self.qt.write_mem(ib.GFX_RING + wp * 4, eng.pack(ring))
                self.reg(ib.HQD_WPTR, wp + len(ring))
            wp += len(ring)
            self.assertEqual(self.qt.read_mem(pa + cd.FENCE, 4), eng.pack([0xfeed]),
                             (name, self.state()))
            images[name] = self.qt.read_mem(pa + cd.TARGET, TARGET_BYTES)
        return images

    def expect(self, images, name, at):
        """at(x, y) -> the RGBA bytes of the pixel; the target is BGRA."""
        got = images[name]
        for y in range(SIZE):
            for x in range(SIZE):
                r, g, b, a = at(x, y)
                i = (y * SIZE + x) * 4
                self.assertEqual(tuple(got[i:i + 4]), (b, g, r, a), (name, x, y))

    def check_reference(self, images):
        for name, image in images.items():
            self.assertNotEqual(image, cd.OLD * SIZE * SIZE, name)
        # U and W step two texels of level 0 per pixel and repeat
        self.expect(images, 'sample_lz', lambda x, y: texel(0, (2 * x + 1) % 64, (2 * y + 1) % 64))
        self.expect(images, 'sample', lambda x, y: texel(1, x % 32, y % 32))
        self.assertEqual(images['sample_a0'], images['sample'])
        self.assertEqual(images['sample_a0_inline'], images['sample'])
        self.assertEqual(images['sample_table'], images['sample'])
        self.expect(images, 'sample_l', lambda x, y: texel(2, x // 2 % 16, y // 2 % 16))
        self.expect(images, 'sample_cl', lambda x, y: texel(2, x // 2 % 16, y // 2 % 16))
        self.expect(images, 'sample_b', lambda x, y: texel(2, x // 2 % 16, y // 2 % 16))
        self.expect(images, 'sample_d', lambda x, y: texel(2, x // 2 % 16, y // 2 % 16))
        self.expect(images, 'load', lambda x, y: texel(0, x, y))
        self.expect(images, 'load_outside',
                    lambda x, y: texel(0, x + 32, y) if x < 32 else (0, 0, 0, 0))
        self.expect(images, 'load_mip',
                    lambda x, y: texel(2, x, y) if x < 16 and y < 16 else (0, 0, 0, 0))
        self.expect(images, 'load_1d', lambda x, y: texel(0, x, 0))
        self.expect(images, 'load_3d',
                    lambda x, y: texel(0, x, y, 2) if x < 16 and y < 16 else (0, 0, 0, 0))

        def at_level(x, y, level, size=128):
            n = max(1, size >> level)
            return tuple((2 * c + 1) * n // 64 % n for c in (x, y))

        for name, level, layer in (('array_level0', 0, 1), ('array_level1', 1, 2),
                                   ('array_level3', 3, 1), ('min_lod', 1, 0), ('min_lod_mip2', 2, 0),
                                   ('min_lod_no_filter', 1, 0), ('unmapped_level', 2, 0)):
            self.expect(images, name, lambda x, y: texel(level, *at_level(x, y, level), layer))
        self.assertNotIn(images['min_lod_fading'], (images['min_lod'], images['min_lod_mip2']))

        def block(x, y, level, layer):
            tx, ty = at_level(x, y, level)
            r, g, b = rgb565(level, tx // 4, ty // 4, layer)
            return round(r * 255 / 31), round(g * 255 / 63), round(b * 255 / 31), 255

        for name, level, layer in (('bc_level0', 0, 2), ('bc_level2', 2, 1), ('bc_level5', 5, 1),
                                   ('bc_level6', 6, 2)):
            self.expect(images, name, lambda x, y: block(x, y, level, layer))

    def test_forms(self):
        self.check_reference(self.run_cases())


class SampleVulkan(SampleSoftware):
    backend = 'vulkan'

    def test_guard_rechecked(self):
        guards = {'zero': 0, 'positive': f32(1.), 'negative': f32(-1.)}
        images = self.run_cases(guards)
        self.assertEqual(self.state()['cp']['backend'], 'vulkan')
        green = bytes((0, 255, 0, 255))
        self.assertEqual(images['zero'], green * (SIZE * SIZE))
        self.assertEqual(images['positive'], images['zero'][:-4] + bytes((0, 255, 255, 255)))
        self.assertEqual(images['negative'], images['zero'])
        reasons = re.findall(r'ps=0x40020000 runs in software: (.*)',
                             self.log.read_text(errors='replace'))
        self.assertEqual(reasons, ['PS guard found a possible positive texel'])

    def test_forms(self):
        self.backend = 'sw'
        self.tearDown()
        self.setUp()
        reference = self.run_cases()
        self.tearDown()
        self.backend = 'vulkan'
        self.setUp()
        images = self.run_cases()
        self.assertEqual(self.state()['cp']['backend'], 'vulkan')
        reasons = {int(ps, 16): why for ps, why in re.findall(
            r'ps=0x([0-9a-f]+) runs in software: (.*)', self.log.read_text(errors='replace'))}
        base = 0x40000000                   # map_vmid2's va
        for n, (name, c) in enumerate(CASES.items()):
            with self.subTest(case=name):
                why = reasons.get(base + PS_CODE + n * PS_STRIDE)
                if c['software'] is None:
                    self.assertIsNone(why)
                else:
                    self.assertIn(c['software'], why or '')
                worst = max(abs(a - b) for a, b in zip(images[name], reference[name]))
                # Hardware 3D trilinear uses 8-bit fixed-point weights (<= 2 ULP).
                self.assertLessEqual(worst, 2 if name == 'sample_3d_linear' else 1)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([SampleSoftware('test_forms'), SampleVulkan('test_forms'),
                               SampleVulkan('test_guard_rechecked')])


if __name__ == '__main__':
    unittest.main()
