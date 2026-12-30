# SPDX-License-Identifier: MIT
"""Inputs the Vulkan backend keeps between uses: converted vertex buffers and
the memory of the compositor's delay program. Every result follows memory.
"""
import struct
import unittest

from prospero.tests import test_gpu_delay_sled as sled
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_pm4 as pm4

pkt3 = pm4.pkt3
SIZE, PIXELS = pm4.SIZE, pm4.PIXELS
SLED, FETCH = 0x3700, 0x3800
VERTS, DATA = 0x200000 - 0x10000, 0x40000
RECORDS = 2048                              # enough to be kept
LANES = sled.GROUPS * sled.LANES
FULL = (-1.0, -1.0, 3.0, -1.0, -1.0, 3.0)
AWAY = (9.0, 9.0) * 3
# buffer_load_format_xy v1, v0, s[0:3] idxen; z = 0, w = 1; export
FETCH_VS = [0xe0042000, 0x80000100, 0xbf8c3f70, 0x7e060280, 0x7e0802f2,
            0xf80008cf, 0x04030201, 0xbf810000]

# the same with buffer_load_dwordx2, and from RAW_AT records further on
RAW_AT = 40000
RAW_VS = [0xe0342000, *FETCH_VS[1:]]
RAW_FAR_VS = [0x4a0000ff, RAW_AT, *RAW_VS]          # v_add_nc_u32 v0, RAW_AT, v0
RAW, RAW_RECORDS = 0x100000, 0x80000 // 8           # 128 pages


class KeepInputs(pm4.Pm4):
    def vertices(self, *xy):
        return struct.pack(f'<{len(xy)}f', *xy)

    def write(self, off, data):
        """The same write from the command stream (WRITE_DATA, confirmed)."""
        words = struct.unpack(f'<{len(data) // 4}I', data)
        return pkt3(0x37, [5 << 8 | 1 << 20, self.va + off, 0, *words])

    def test_vertex_buffer(self):
        self.qt.write_mem(self.pa + FETCH, eng.pack(FETCH_VS))
        self.qt.write_mem(self.pa + VERTS, self.vertices(*AWAY) * (RECORDS // 3))
        state = self.draw_state() + pkt3(0x76, [0x48, (self.va + FETCH) >> 8, 0, 0, 4 << 1])
        state += pkt3(0x76, [0x4c, self.va + VERTS, 8 << 16, RECORDS,
                             4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24])

        def half(right):
            x = SIZE // 2 if right else 0
            return pkt3(0x69, [0x0c, x, SIZE << 16 | (x + SIZE // 2)]) + self.auto_draw()

        def expect(words, pixels):
            self.run_draws(state + words)
            self.assertEqual(self.white(), pixels)

        expect(half(0) + half(1), 0)
        self.qt.write_mem(self.pa + VERTS, self.vertices(*FULL))    # by the CPU
        expect(half(0) + half(1), PIXELS)
        expect(half(0) + half(1), PIXELS)
        # between two draws of one submission
        away, full = self.vertices(*AWAY), self.vertices(*FULL)
        expect(half(0) + self.write(VERTS, away) + half(1), PIXELS // 2)
        expect(half(0) + self.write(VERTS, full) + half(1), PIXELS // 2)
        # only the last vertex: no area is left
        expect(half(0) + self.write(VERTS + 16, full[8:16]) + half(1), PIXELS // 2)
        self.qt.write_mem(self.pa + VERTS, full)
        # the same memory with another layout: x twice
        state += pkt3(0x76, [0x4f, 4 | 4 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24])
        expect(half(0) + half(1), 0)
        self.assertEqual(self.software_lines(), [])

    def test_raw_buffer_parts(self):
        """Only the pages that were written go up again."""
        far = FETCH + 0x100
        self.qt.write_mem(self.pa + FETCH, eng.pack(RAW_VS))
        self.qt.write_mem(self.pa + far, eng.pack(RAW_FAR_VS))
        away, full = self.vertices(*AWAY), self.vertices(*FULL)
        self.qt.write_mem(self.pa + RAW, bytes(RAW_RECORDS * 8))
        state = self.draw_state()
        state += pkt3(0x76, [0x4c, self.va + RAW, 8 << 16, RAW_RECORDS,
                             4 | 5 << 3 | 6 << 6 | 7 << 9 | 64 << 12 | 1 << 24])

        def half(right):
            x = SIZE // 2 if right else 0
            at = far if right else FETCH
            return (pkt3(0x76, [0x48, (self.va + at) >> 8, 0, 0, 4 << 1]) +
                    pkt3(0x69, [0x0c, x, SIZE << 16 | (x + SIZE // 2)]) + self.auto_draw())

        def expect(words, pixels):
            self.run_draws(state + words)
            self.assertEqual(self.white(), pixels)

        there = RAW + RAW_AT * 8
        expect(half(0) + half(1), 0)
        self.qt.write_mem(self.pa + there, full)
        expect(half(0) + half(1), PIXELS // 2)
        self.qt.write_mem(self.pa + RAW, full)
        expect(half(0) + half(1), PIXELS)
        expect(half(0) + self.write(there, away) + half(1), PIXELS // 2)
        # between draws of one submission, twice, one page and then another
        expect(half(0) + half(1) + self.write(there, full) + half(1), PIXELS)
        expect(self.write(RAW, away) + half(0) + self.write(there, away) + half(1), 0)
        # so many pages that the host GPU takes all from guest memory itself
        self.qt.write_mem(self.pa + RAW, full * (RAW_RECORDS // 3))
        expect(half(0) + half(1), PIXELS)
        self.qt.write_mem(self.pa + RAW, away * (RAW_RECORDS // 3))
        expect(half(0) + half(1), 0)
        self.assertEqual(self.software_lines(), [])

    def test_delay_memory(self):
        table = [(sled.TABLE - t) * 4 for t in sled.TARGETS]
        self.qt.write_mem(self.pa + SLED, eng.pack(sled.CODE + table))
        memory = [(i * 0x9e3779b1) & 0xffffffff for i in range(LANES + 7)]
        self.qt.write_mem(self.pa + DATA, eng.pack(memory))
        vsharp = [self.va + DATA, 4 << 16, len(memory),
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24]

        def run(*adds, poke=None):
            words = []
            for n, add in enumerate(adds):
                words += self.set_sh(0x2e07, sled.LANES, 1, 1)
                words += self.set_sh(0x2e0c, (self.va + SLED) >> 8, 0)
                words += self.set_sh(0x2e12, 0, 7 << 1 | 1 << 7)
                words += self.set_sh(0x2e40, *vsharp, add, 2, 0)
                words += pkt3(0x15, [sled.GROUPS, 1, 1, 0x8001])
                self.count += 1
                for i in range(LANES):
                    memory[i] = (memory[i] >> 31) + add
                if poke and not n:
                    at, value = poke
                    words += self.partial_flush()
                    words += self.write(DATA + at * 4, struct.pack('<I', value))
                    memory[at] = value
            self.fenced(words)
            got = struct.unpack(f'<{len(memory)}I', self.qt.read_mem(self.pa + DATA,
                                                                    len(memory) * 4))
            self.assertEqual(list(got), memory)

        run(100)                                # leaves 100 and 101
        run(100)
        run(100, 100)
        run(7)
        run(7, 9)
        run(9, 9, poke=(33, 0x80000005))        # its bit 31 counts again
        run(9)
        memory[70] = 0xffffffff
        self.qt.write_mem(self.pa + DATA + 70 * 4, eng.pack([0xffffffff]))
        run(9)
        run(0x80000001)
        run(0x80000001)                         # 0x80000002: not a fill
        run(3)
        run(3)
        self.assertEqual(self.software_lines(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(map(KeepInputs, ('test_vertex_buffer', 'test_raw_buffer_parts',
                                              'test_delay_memory')))


if __name__ == '__main__':
    unittest.main()
