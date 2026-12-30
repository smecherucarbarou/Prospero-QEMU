# SPDX-License-Identifier: MIT
"""Tessellated draws the way RE3 sets them up: the LS program jumps to the HS program in s[6:7], which finds
its tables through s[0:1] (SPI_SHADER_USER_DATA_ADDR_HS). VGT_TF_MEMORY_BASE is not written.
"""
import unittest

from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_pm4 as pm4

pkt3, PIXELS = pm4.pkt3, pm4.PIXELS
LS, HS, DS, TABLE, FACTORS = 0x3600, 0x3800, 0x3a00, 0x3c00, 0x70000

LS_CODE = [0x8f6a9003, 0x94fe6ac1,              # exec = the first s3[7:0] lanes
           0x34060682, 0xd8340000, 0x00000203,  # LDS[4 * v3] = v2
           0xbf8cc07f, 0xbe802006,              # s_setpc_b64 s[6:7]
           0, 0x5362724f, 0xffffffff]           # data, as in the game


def hs_code(factor):
    """factor: the operand code of an inline constant"""
    return [0x8f6a8803, 0x94fe6ac1,             # exec = the first s3[15:8] lanes
            0xf4080300, 0xfa000000, 0xbf8cc07f,     # s_load_dwordx4 s[12:15], s[0:1]
            0x161402f9, 0x00860698,             # v10 = 24 * the patch, v1[7:0]
            *(0x7e000200 | v << 17 | factor for v in range(6)),
            0xe0785000, 0x0403000a,             # buffer_store_dword_x4 v[0:3], v10, s[12:15], s4
            0xe0745010, 0x0403040a,             # buffer_store_dword_x2 v[4:5], the inner factors
            0xbf810000]


DS_CODE = [0x06020b05, 0x060202f3, 0x06040d06, 0x060404f3,      # v1, v2 = 2 * (u, v) - 1
           0x7e0602f0, 0x7e0802f2, 0xf80008cf, 0x04030201, 0xbf810000]


class Tess(pm4.Pm4):
    def test_quads(self):
        for n, (factor, patches) in enumerate(((0xf2, 1), (0xf6, 1), (0xf4, 5), (0x80, 3))):    # 1, 4, 2, 0
            with self.subTest(factor=factor, patches=patches):
                va, at = self.va, 0x400 * n         # programs are cached by address
                hs = 0x72000 + at
                self.qt.write_mem(self.pa + LS, eng.pack(LS_CODE))
                self.qt.write_mem(self.pa + hs, eng.pack(hs_code(factor)))
                self.qt.write_mem(self.pa + DS, eng.pack(DS_CODE))
                self.qt.write_mem(self.pa + TABLE, eng.pack([va + FACTORS, 0, 0x1000, 0x30016204]))
                words = self.draw_state() + pkt3(0x76, [0x48, 0, 0])
                words += pkt3(0x76, [0xc8, (va + DS) >> 8, 0])
                words += pkt3(0x76, [0x148, (va + LS) >> 8, 0])
                words += pkt3(0x76, [0x108, (va + hs) >> 8, 0, 0x312c0084, 0x80084])
                words += pkt3(0x76, [0x102, va + TABLE, 0])
                words += pkt3(0x69, [0x2d5, 0x200210d, 0x41e3]) + pkt3(0x69, [0x2db, 0x40042])
                words += pkt3(0x79, [0x242, 9])
                self.run_draws(words + self.zpass(0) + pkt3(0x2d, [patches, 2]) + self.zpass(1))
                drawn = 0 if factor == 0x80 else patches        # an outer factor of 0 drops the patch
                self.assertEqual(self.white(), PIXELS if drawn else 0)
                self.assertEqual(self.samples(1) - self.samples(0), drawn * PIXELS)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([Tess('test_quads')])


if __name__ == '__main__':
    unittest.main()
