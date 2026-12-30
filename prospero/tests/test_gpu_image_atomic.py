# SPDX-License-Identifier: MIT
"""Image atomics (MIMG 0x0f..0x1f), returning and not, on both backends.

A compute shader of 64 lanes: four lanes share each of 16 texels, each gives
the value the texel had (GLC) to a buffer, then runs the atomic again without
GLC. The host binds textures read-only, so the Vulkan backend hands the
dispatch to the software backend and says so; both must leave the same memory.
"""
import os
import struct
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_engine as eng

CODE_AT, IMAGE, RESULT = 0x10400, 0x40000, 0x60000
WIDTH, LANES, TEXELS = 64, 64, 16
M = 0xffffffff
R32_UINT, R32_FLOAT = 20, 22


def signed(v):
    return v - (1 << 32) if v >> 31 else v


def real(v):
    return struct.unpack('<f', struct.pack('<I', v))[0]


def bits(v):
    return struct.unpack('<I', struct.pack('<f', v))[0]


OPERATIONS = {
    0x0f: lambda t, d, c: d,                                    # swap
    0x10: lambda t, d, c: d if t == c else t,                   # cmpswap
    0x11: lambda t, d, c: (t + d) & M,                          # add
    0x12: lambda t, d, c: (t - d) & M,                          # sub
    0x14: lambda t, d, c: d if signed(d) < signed(t) else t,    # smin
    0x15: lambda t, d, c: min(t, d),                            # umin
    0x16: lambda t, d, c: d if signed(d) > signed(t) else t,    # smax
    0x17: lambda t, d, c: max(t, d),                            # umax
    0x18: lambda t, d, c: t & d,
    0x19: lambda t, d, c: t | d,
    0x1a: lambda t, d, c: t ^ d,
    0x1b: lambda t, d, c: 0 if t >= d else t + 1,               # inc
    0x1c: lambda t, d, c: d if t == 0 or t > d else t - 1,      # dec
    0x1d: lambda t, d, c: d if real(t) == real(c) else t,       # fcmpswap
    0x1e: lambda t, d, c: d if real(d) < real(t) else t,        # fmin
    0x1f: lambda t, d, c: d if real(d) > real(t) else t,        # fmax
}


def values(op):
    """Initial texels, per lane data and compare values."""
    if op >= 0x1d:
        texels = [bits(float(i % 5 - 2)) for i in range(TEXELS)]
        data = [bits(float((i * 7) % 23 - 11)) for i in range(LANES)]
        compare = [bits(float(i % 3 - 1)) for i in range(LANES)]
    else:
        texels = [(i * 0x9e3779b1) & M if i % 3 else i % 4 for i in range(TEXELS)]
        data = [(i * 0x61c88647 + 5) & M if i % 2 else i % 6 for i in range(LANES)]
        compare = [texels[i // 4] if i % 4 < 2 else i % 4 for i in range(LANES)]
    return texels, data, compare


def mimg(op, glc):
    dmask = 3 if op in (0x10, 0x1d) else 1
    # image_atomic v[4:5], v[1:2], s[0:7] 2D
    return [0xf0000000 | op << 18 | dmask << 8 | 1 << 3 | glc << 13, 0x00000401]


def shader(op):
    """s0-s7 T#, s8-s11 result V#, s12-s15 data (then compare) V#."""
    words = [0x2c020082,                    # v_lshrrev_b32 v1, 2, v0
             0x7e040280,                    # v_mov_b32 v2, 0
             0x4a0600c0,                    # v_add_nc_u32 v3, 64, v0
             0xe0302000, 0x80030400,        # buffer_load_dword v4, v0, s[12:15]
             0xe0302000, 0x80030503,        # buffer_load_dword v5, v3, s[12:15]
             0x7e0c0304,                    # v_mov_b32 v6, v4 (the data again)
             0xbf8c3f70]                    # s_waitcnt
    words += mimg(op, 1) + [0xbf8c3f70]
    words += [0xe0702000, 0x80020400,       # buffer_store_dword v4, v0, s[8:11]
              0x7e080306]                   # v_mov_b32 v4, v6
    words += mimg(op, 0)
    return words + [0xbf810000]


def expected(op):
    """What one lane after the other leaves: texels and returned values."""
    texels, data, compare = values(op)
    returned = [0] * LANES
    for glc in (True, False):
        for lane in range(LANES):
            t = texels[lane // 4]
            if glc:
                returned[lane] = t
            texels[lane // 4] = OPERATIONS[op](t, data[lane], compare[lane])
    return texels, returned


class AtomicSoftware(base.CsBuffers):
    backend = 'sw'

    def setUp(self):
        backend = patch.dict(os.environ, PROSPERO_GPU_BACKEND=self.backend)
        backend.start()
        self.addCleanup(backend.stop)
        super().setUp()

    def vsharp(self, off, records):
        at = self.va + off
        return [at & M, at >> 32 | 4 << 16, records, 0x14fac]

    def run_atomic(self, op):
        texels, data, compare = values(op)
        fmt = R32_FLOAT if op >= 0x1d else R32_UINT
        code = shader(op)
        at = CODE_AT + op * 0x100
        self.qt.write_mem(self.pa + at, eng.pack(code))
        self.qt.write_mem(self.pa + IMAGE, eng.pack(texels + [0xabababab] * (WIDTH - TEXELS)))
        self.qt.write_mem(self.pa + RESULT, bytes(4 * LANES))
        self.qt.write_mem(self.pa + RESULT + 0x1000, eng.pack(data + compare))
        image = self.va + IMAGE
        tsharp = [image >> 8, fmt << 20 | ((WIDTH - 1) & 3) << 30, (WIDTH - 1) >> 2,
                  0xfac | 9 << 28, 0, 0, 0, 0]
        self.count += 1
        words = self.set_sh(0x2e07, LANES, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + at) >> 8, 0)
        words += self.set_sh(0x2e13, 16 << 1)
        words += self.set_sh(0x2e40, *tsharp, *self.vsharp(RESULT, LANES),
                             *self.vsharp(RESULT + 0x1000, 2 * LANES))
        self.fenced(words + ib.pkt3(0x15, [1, 1, 1, 0x8005]))
        read = lambda off, n: list(struct.unpack(f'<{n}I', self.qt.read_mem(self.pa + off, 4 * n)))
        return read(IMAGE, WIDTH), read(RESULT, LANES)

    def check(self):
        for op in OPERATIONS:
            with self.subTest(op=hex(op)):
                texels, returned = self.run_atomic(op)
                want, seen = expected(op)
                self.assertEqual(texels, want + [0xabababab] * (WIDTH - TEXELS))
                self.assertEqual(returned, seen)

    def test_atomics(self):
        self.check()


class AtomicVulkan(AtomicSoftware):
    backend = 'vulkan'

    def test_atomics(self):
        self.check()
        self.healthy(software_allowed=True)
        log = self.log.read_text(errors='replace')
        self.assertRegex(log, r'runs in software: .*image atomic')


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([AtomicSoftware('test_atomics'), AtomicVulkan('test_atomics')])


if __name__ == '__main__':
    unittest.main()
