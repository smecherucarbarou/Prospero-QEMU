# SPDX-License-Identifier: MIT
"""Wave64 branches and cross-lane LDS exchange without a guest s_barrier."""
import struct
import unittest

from prospero.tests import test_gpu_f16 as f
from prospero.tests.test_gpu_lds import ds

N = 64

# s4 is a live input. Select one lane in either half, then none. Only the
# scalar move is conditional, so its result must agree across the whole wave.
EXEC = (f.vop1(1, 3, 128) +             # v3 = 0
        [0x7da40004] +                  # v_cmpx_eq_u32 s4, v0
        f.vop1(1, 3, 192))              # v3 = 64 in the selected lane
EXECZ = EXEC + [0xbf880001,             # s_cbranch_execz +1
                0xbe880382,             # s_mov_b32 s8, 2
                0xbefe04c1]             # s_mov_b64 exec, -1
EXECNZ = EXEC + [0xbf890001, 0xbe880382, 0xbefe04c1]
VCCZ = ([0x7d840004,                    # v_cmp_eq_u32 vcc, s4, v0
         0xbf860001, 0xbe880382] +      # s_cbranch_vccz +1 / s_mov_b32 s8, 2
        f.vop3(0x101, 3, 128, 192, f.VCC))  # v3 = VCC[lane] ? 64 : 0
SCC0 = (f.vop1(1, 3, 128) +
        [0xbf06bf04,                    # s_cmp_eq_u32 s4, 63
         0xbf840001, 0xbe880382])       # s_cbranch_scc0 +1 / s_mov_b32 s8, 2


def shader(condition):
    # Every reader depends on a writer in the opposite half of the wave.
    # The waits retire LDS operations within this wave. No workgroup barrier.
    return ([0xbe880381] +               # s_mov_b32 s8, 1
            condition +
            f.vop2(0x25, 3, 8, f.V(3)) +    # v3 += s8
            f.vop2(0x25, 3, f.V(0), f.V(3)) +  # v3 += lane
            f.vop2(0x1a, 1, 130, f.V(0)) +  # v1 = 4 * lane
            f.vop2(0x1d, 2, 191, f.V(0)) +  # v2 = lane ^ 63
            f.vop2(0x1a, 2, 130, f.V(2)) +
            ds(13, 1, data=3) + [0xbf8cc07f] +  # ds_write_b32 / s_waitcnt
            ds(54, 2, dst=8) + [0xbf8cc07f] +   # ds_read_b32 / s_waitcnt
            [0xe0702000, 0x80000800,             # buffer_store_dword v8, v0 idxen
             0xbf810000, 0xbf9f0000])


class TestWaveLds(f.Base):
    def dispatch(self, code, selector, slot=0, local=(N, 1, 1)):
        # The interpreter caches decoded programs by address.
        address = f.SHADER + slot * 0x1000
        self.qt.write_mem(address, f.eng.pack(code))
        self.qt.write_mem(f.DATA, f.eng.pack([0xdeadbeef] * N))
        self.qt.write_mem(f.DONE, bytes(4))
        sel = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24
        ring = f.ib.pkt3(0x76, [0x207, *local])
        ring += f.ib.pkt3(0x76, [0x20c, address >> 8, 0])
        ring += f.ib.pkt3(0x76, [0x212, 0, 5 << 1 | 1 << 15])
        ring += f.ib.pkt3(0x76, [0x240, f.DATA, 4 << 16, N, sel, selector])
        ring += f.ib.pkt3(0x15, [1, 1, 1, 1])  # initiator bit 15 clear: wave64
        ring += f.ib.write_data(f.DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.state().get('cp', {}).get('blocker', ''), '')
        self.assertEqual(self.qt.read_mem(f.DONE, 4), f.eng.pack([0x600dcafe]))
        return list(struct.unpack(f'<{N}I', self.qt.read_mem(f.DATA, 4 * N)))

    def check_wave(self, condition, biases, masked=True):
        code = shader(condition)

        def run():
            return {s: self.dispatch(code, s) for s in biases}

        # Also requires a SPIR-V dump and rejects logged software fallback.
        sw, vk = self.on_both_backends(run)
        for selector, bias in biases.items():
            with self.subTest(selector=selector):
                expected = [lane + bias + (64 if masked and lane == selector else 0)
                            for lane in reversed(range(N))]
                self.assertEqual(sw[selector], expected)
                self.assertEqual(vk[selector], sw[selector])

    def test_exchange(self):
        # Isolate a missing LDS dependency from any branch translation issue.
        self.check_wave(f.vop1(1, 3, 128), {0: 1}, masked=False)

    def test_partial_wave(self):
        """A group of fewer than 64 lanes is one wave too, which keeps step."""
        def code(last):
            return (f.vop2(0x25, 3, f.LIT, f.V(0)) + [1000] +       # v3 = lane + 1000
                    f.vop2(0x1a, 1, 130, f.V(0)) +                  # v1 = 4 * lane
                    f.vop2(0x26, 2, 128 + last, f.V(0)) +           # v2 = last - lane
                    f.vop2(0x1a, 2, 130, f.V(2)) +
                    ds(13, 1, data=3) + [0xbf8cc07f] +
                    ds(54, 2, dst=8) + [0xbf8cc07f] +
                    # Again the other way round, over what was read first.
                    f.vop2(0x25, 8, f.V(8), f.V(0)) +               # v8 += lane
                    ds(13, 1, data=8) + [0xbf8cc07f] +
                    ds(54, 2, dst=8) + [0xbf8cc07f] +
                    [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000])
        for slot, lanes in enumerate((63, 60, 33, 32, 5)):
            with self.subTest(lanes=lanes):
                sw, vk = self.on_both_backends(
                    lambda: self.dispatch(code(lanes - 1), 0, slot, (lanes, 1, 1)))
                # lane L gets what its partner M = last - L had: 1000 + L + M
                self.assertEqual(sw, [1000 + lanes - 1] * lanes + [0xdeadbeef] * (N - lanes))
                self.assertEqual(vk, sw)

    def test_by_lane(self):
        """DS_*_ADDTID_B32: M0[15:0] + offset + 4 * lane, against DS_*_B32."""
        code = (f.vop2(0x25, 3, f.LIT, f.V(0)) + [1000] +       # v3 = lane + 1000
                f.vop2(0x1d, 2, 191, f.V(0)) +                  # v2 = 4 * (lane ^ 63)
                f.vop2(0x1a, 2, 130, f.V(2)) +
                [0xbefc0388] +                                  # s_mov_b32 m0, 8
                ds(176, 0, data=3, offset=0x80) + [0xbf8cc07f] +
                ds(54, 2, dst=8, offset=0x88) + [0xbf8cc07f] +
                [0xbefc03ff, 0x10004] +                         # only the low half counts
                ds(177, 0, dst=9, offset=0x84) + [0xbf8cc07f] +
                f.vop2(0x1a, 9, 144, f.V(9)) +                  # v8 += v9 << 16
                f.vop2(0x25, 8, f.V(8), f.V(9)) +
                [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000])
        sw, vk = self.on_both_backends(lambda: self.dispatch(code, 0))
        self.assertEqual(sw, [1000 + 63 - lane | 1000 + lane << 16 for lane in range(N)])
        self.assertEqual(vk, sw)

    def test_scan(self):
        """The steps of RE3's prefix sum: row shifts, then a lane of rows 0 and
        2 added to rows 1 and 3, and other masks and edges."""
        def dpp(op, dst, src0, src1, ctrl, masks=0xff, policy=0):
            return [op << 25 | dst << 17 | src1 << 9 | 0xfa,
                    masks << 24 | policy << 18 | ctrl << 8 | src0]

        def mov(dst, src0, ctrl, masks=0xff, policy=0):
            return f.vop1(1, dst, 0xfa) + [masks << 24 | policy << 18 | ctrl << 8 | src0]

        end = [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000]
        init = f.vop2(0x25, 8, 129, f.V(0))             # v8 = lane + 1
        shifts = [w for n in (1, 2, 4, 8) for w in dpp(0x25, 8, 8, 8, 0x110 + n)]
        scan = (init + f.vop1(1, 9, f.V(8)) +
                [w for n in (1, 2, 3) for w in dpp(0x25, 8, 9, 8, 0x110 + n)] +
                dpp(0x25, 8, 8, 8, 0x114) + dpp(0x25, 8, 8, 8, 0x118))
        cases = {
            'shifts': (init + shifts, None),
            'scan': (scan, [sum(range(i // 16 * 16 + 1, i + 2)) for i in range(N)]),
            'rows': (init + f.vop1(1, 9, 128) + dpp(0x25, 8, 8, 9, 0xff, 0xaf),
                     [(i | 3) + 1 if i & 16 else i + 1 for i in range(N)]),
            'banks': (init + mov(8, 8, 0x1b, 0x35),
                      [(i ^ 3) + 1 if i < 32 and not i & 4 else i + 1 for i in range(N)]),
            'edge_zero': (init + mov(8, 8, 0x103, 0xff, 2),
                          [i + 4 if i % 16 < 13 else 0 for i in range(N)]),
            'min': (init + dpp(0x13, 8, 8, 8, 0x11f),
                    [i - 14 if i % 16 == 15 else i + 1 for i in range(N)]),
            'add_zero': (init + dpp(0x25, 8, 8, 8, 0x101, 0xff, 2),
                         [2 * i + 3 if i % 16 < 15 else i + 1 for i in range(N)]),
        }

        def run():
            return {name: self.dispatch(code + end, 0, slot)
                    for slot, (name, (code, _)) in enumerate(cases.items())}

        sw, vk = self.on_both_backends(run)
        for name, (_, expected) in cases.items():
            with self.subTest(case=name):
                if expected:
                    self.assertEqual(sw[name], expected)
                self.assertEqual(vk[name], sw[name])

    def test_execz(self):
        self.check_wave(EXECZ, {0: 2, 63: 2, 64: 1})

    def test_execnz(self):
        self.check_wave(EXECNZ, {0: 1, 63: 1, 64: 2})

    def test_vccz(self):
        self.check_wave(VCCZ, {0: 2, 31: 2, 32: 2, 63: 2, 64: 1})

    def test_scc_from_mask(self):
        # s_and_b64 vcc, exec, vcc sets SCC from both halves. Check that
        # reading VCC as a per-lane select still sees the same bit afterwards.
        code = VCCZ[:1] + [0x87ea6a7e, 0xbf840001] + VCCZ[2:]
        self.check_wave(code, {0: 2, 31: 2, 32: 2, 63: 2, 64: 1})

    def test_scc0(self):
        self.check_wave(SCC0, {0: 1, 63: 2}, masked=False)

    def test_saveexec_alias(self):
        # s_and_saveexec_b64 vcc, vcc must use the previous VCC, then
        # restore both halves of EXEC from the overwritten VCC.
        code = (f.vop1(1, 3, 128) +
                [0x7d840004, 0xbeea246a, 0xbf840001, 0xbe880382] +
                f.vop1(1, 3, 192) + [0xbefe046a])
        self.check_wave(code, {0: 2, 31: 2, 32: 2, 63: 2, 64: 1})


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(TestWaveLds(name) for name in vars(TestWaveLds)
                              if name.startswith('test_'))


if __name__ == '__main__':
    unittest.main()
