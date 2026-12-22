# SPDX-License-Identifier: MIT
"""Dispatches known to change nothing are skipped; image_get_resinfo is native.

The compositor recomputes two half-float colour tables every frame. The device
may skip a dispatch only while everything it reads and writes is as it was.
"""
import os
import re
import struct
import time
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_cs_buffers as base

pkt3 = ib.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'

CODE_COPY, CODE_INFO = 0x10400, 0x10500
SRC, DST, SMALL = 0x20000, 0x24000, 0x28000
ELEMENTS = 1024
HALF4 = 0x47fac             # 16_16_16_16_FLOAT, XYZW

# local_size 64; s0-s3 source V#, s4-s7 destination V#, s8 TGID_X
COPY = [0x8f098608,                     # s_lshl_b32 s9, s8, 6
        0x4a020009,                     # v_add_nc_u32 v1, s9, v0
        0xe00c2000, 0x80000201,         # buffer_load_format_xyzw v2, v1, s[0:3] idxen
        0xe01c2000, 0x80010201,         # buffer_store_format_xyzw v2, v1, s[4:7] idxen
        0xbf810000]
# s0-s7 T#, s8-s11 V#; one record for each level 0..63
INFO = [0x7e020300,                     # v_mov_b32 v1, v0
        0xf0380f08, 0x00000201,         # image_get_resinfo v2, v1, s[0:7] dmask 15 dim 2D
        0xe0782000, 0x80020200,         # buffer_store_dwordx4 v2, v0, s[8:11] idxen
        0xbf810000]


def tsharp(width, height, depth=1, first=0, last=0, mode=27, kind=9, null=False):
    addr = 0 if null else 0x1234500
    w, h = width - 1, height - 1
    return [addr, 56 << 20 | (w & 3) << 30, w >> 2 | h << 14,
            0xfac | first << 12 | last << 16 | mode << 20 | kind << 28,
            depth - 1, 0, 0, 0]


def answer(width, height, depth=1, first=0, last=0, mode=27, kind=9, null=False):
    if kind >= 14:
        first = last = 0
    if mode == 0 and kind == 9 and depth > width:
        depth = 1
    for level in range(64):
        mip = min(first + level, 15)
        yield ((0, 0, 0, 0) if null else
               (max(1, width >> mip), max(1, height >> mip), depth, last - first + 1))


class CsSame(base.CsBuffers):
    def vsharp(self, off, records, stride, word3):
        at = self.va + off
        return [at & 0xffffffff, at >> 32 | stride << 16, records, word3]

    def run_cs(self, code, user, groups, tgid=True):
        self.count += 1
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        words += self.set_sh(0x2e13, len(user) << 1 | tgid << 7)
        words += self.set_sh(0x2e40, *user)
        return words + pkt3(0x15, [groups, 1, 1, 0x8005]) + self.partial_flush()

    def put(self, off, words):
        self.qt.write_mem(self.pa + off, struct.pack('<%dI' % len(words), *words))

    def copy(self):
        self.fenced(self.run_cs(CODE_COPY, self.vsharp(SRC, ELEMENTS, 8, HALF4) +
                                self.vsharp(DST, ELEMENTS, 8, HALF4), ELEMENTS // 64))
        return self.qt.read_mem(self.pa + DST, ELEMENTS * 8)

    def test_same_copy_reuse(self):
        self.put(CODE_COPY, COPY)
        # every finite half, both infinities, both zeros
        values = [v for v in range(0, 0x10000, 13) if v & 0x7c00 != 0x7c00]
        values = (values + [0x7c00, 0xfc00, 0, 0x8000, 1, 0x3ff, 0x400])[-ELEMENTS * 4:]
        values += [0x3c00] * (ELEMENTS * 4 - len(values))
        data = struct.pack('<%dH' % len(values), *values)
        self.qt.write_mem(self.pa + SRC, data)
        self.qt.write_mem(self.pa + DST, bytes(len(data)))
        for _ in range(5):
            self.assertEqual(self.copy(), data)
        # the source changes, then the destination alone
        data = data[8:] + data[:8]
        self.qt.write_mem(self.pa + SRC, data)
        self.assertEqual(self.copy(), data)
        self.assertEqual(self.copy(), data)
        self.assertEqual(self.copy(), data)
        self.qt.write_mem(self.pa + DST + 800, b'\xa5' * 40)
        self.assertEqual(self.copy(), data)
        if VULKAN:
            time.sleep(2.2)             # the profiler reports every 2 s
            self.copy()
            log = self.log.read_text(errors='replace')
            hits = [int(n) for n in re.findall(r' cs-same=(\d+)/', log)]
            self.assertGreaterEqual(sum(hits), 4, log[-800:])
        self.healthy()

    def test_same_counter(self):
        """In place, so no two dispatches see the same memory."""
        data = self.fill(SMALL, 2000)
        for _ in range(6):
            self.fenced(self.chain_words(data, [1], off=SMALL, records=2000, groups=20))
        self.check(SMALL, data)
        # adding zero changes nothing; the next addend does
        for add in (0, 0, 0, 7, 0, 0, 7):
            self.fenced(self.chain_words(data, [add], off=SMALL, records=2000, groups=20))
            self.check(SMALL, data)
        self.healthy()

    def test_resinfo(self):
        self.put(CODE_INFO, INFO)
        for kw in (dict(width=3840, height=2160), dict(width=2048, height=77, first=2, last=9),
                   dict(width=640, height=360, depth=704, mode=0),
                   dict(width=640, height=360, depth=6),
                   dict(width=1920, height=1080, last=2, kind=14),
                   dict(width=16384, height=16384, last=14),
                   dict(width=64, height=64, null=True)):
            self.qt.write_mem(self.pa + SMALL, b'\xee' * 1024)
            self.fenced(self.run_cs(CODE_INFO, tsharp(**kw) + self.vsharp(SMALL, 64, 16, 0x14fac),
                                    1, tgid=False))
            got = list(struct.iter_unpack('<4I', self.qt.read_mem(self.pa + SMALL, 1024)))
            self.assertEqual(got, list(answer(**kw)), kw)
        self.healthy()


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(CsSame(name) for name in
                              ('test_same_copy_reuse', 'test_same_counter', 'test_resinfo'))


if __name__ == '__main__':
    unittest.main()
