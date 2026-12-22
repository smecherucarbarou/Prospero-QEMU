# SPDX-License-Identifier: MIT
"""S_BFE_U64 / S_BFE_I64 on the software and Vulkan backends.

The 4K video player draws with a shader that uses S_BFE_U64. In software the
draw took over 5 s, and the kernel resets a GPU pipe that stays busy for 50 ms.
"""
import struct
import unittest

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng

SHADER, DATA, DONE = sled.SHADER, sled.DATA, sled.DONE
RESULTS = 6                         # u64 lo, hi, scc, i64 lo, hi, scc


def code():
    out = []
    for n, op in enumerate((0x94800000, 0x95000000)):
        out += [op | 8 << 16 | 6 << 8 | 4,      # s_bfe_x64 s[8:9], s[4:5], s6
                0x850a8081]                     # s_cselect_b32 s10, 1, 0
        for k in range(3):
            out += [0x7e000200 | 128 + 3 * n + k,       # v_mov_b32 v0, index
                    0x7e000200 | 1 << 17 | 8 + k,       # v_mov_b32 v1, s[8+k]
                    0xe0702000, 0x80000100]     # buffer_store_dword idxen
    return out + [0xbf810000, 0xbf9f0000]


def expected(value, ctl):
    offset, width = ctl & 63, ctl >> 16 & 127
    width = min(width, 64 - offset)
    u = value >> offset & (1 << width) - 1
    i = u - (1 << width) if width and u >> (width - 1) else u
    i &= (1 << 64) - 1
    return [u & 0xffffffff, u >> 32, int(u != 0),
            i & 0xffffffff, i >> 32, int(i != 0)]


class Base(sled.DelaySledBase):
    def run_bfe(self, value, ctl):
        self.qt.write_mem(SHADER, eng.pack(code()))
        self.qt.write_mem(DATA, eng.pack([0xdeadbeef] * RESULTS))
        self.qt.write_mem(DONE, bytes(4))
        vsharp = [DATA, 4 << 16, RESULTS,
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24]
        ring = ib.pkt3(0x76, [0x2e07 - 0x2c00, 1, 1, 1])
        ring += ib.pkt3(0x76, [0x2e0c - 0x2c00, SHADER >> 8, 0])
        ring += ib.pkt3(0x76, [0x2e12 - 0x2c00, 0, 7 << 1 | 1 << 7])
        ring += ib.pkt3(0x76, [0x2e40 - 0x2c00, *vsharp, value & 0xffffffff,
                               value >> 32, ctl])
        ring += ib.pkt3(0x15, [1, 1, 1, 1 | (1 << 15)])
        ring += ib.write_data(DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.state().get('cp', {}).get('blocker', ''), '')
        self.assertEqual(self.qt.read_mem(DONE, 4), eng.pack([0x600dcafe]))
        got = struct.unpack(f'<{RESULTS}I', self.qt.read_mem(DATA, 4 * RESULTS))
        self.assertEqual([hex(v) for v in got],
                         [hex(v) for v in expected(value, ctl)],
                         f'value={value:#x} ctl={ctl:#x}')

    def bit_fields(self):
        for value in (0x8123456789abcdef, 0x7edcba9876543210, 0):
            for offset in (0, 1, 31, 32, 33, 63):
                for width in (0, 1, 31, 32, 33, 63, 64, 127):
                    # bits outside both fields must be ignored
                    self.run_bfe(value, 0xff80ffc0 | width << 16 | offset)


class TestSbfe64Software(Base):
    def test_sbfe64(self):
        self.bit_fields()


class TestSbfe64Vulkan(Base):
    backend = 'vulkan'

    def test_sbfe64(self):
        self.bit_fields()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TestSbfe64Software('test_sbfe64'),
                               TestSbfe64Vulkan('test_sbfe64')])


if __name__ == '__main__':
    unittest.main()
