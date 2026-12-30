# SPDX-License-Identifier: MIT
"""DPP16 and READLANE after an LDS barrier in four guest wave64s."""
import struct
import unittest

from prospero.tests import test_gpu_f16 as f
from prospero.tests.test_gpu_lds import BARRIER, ds

N = 256
SHADER_STRIDE = 0x1000
WAIT = [0xbf8cc07f]                       # s_waitcnt lgkmcnt(0)
RESTORE = [0xbefe04c1]                    # s_mov_b64 exec, -1
READ32 = f.vop3(0x360, 12, f.V(8), 128 + 32)  # v_readlane_b32 s12, v8, 32


def shader(body):
    # Each invocation writes its nonzero tag, then reads from the opposite
    # end of the group. Waves 0 and 3 exchange data, as do waves 1 and 2.
    return (f.vop2(0x25, 3, 129, f.V(0)) +            # v3 = tid + 1
            f.vop2(0x1a, 1, 130, f.V(0)) +            # v1 = tid * 4
            f.vop2(0x1d, 2, f.LIT, f.V(0)) + [N - 1] +
            f.vop2(0x1a, 2, 130, f.V(2)) +            # v2 = (255 - tid) * 4
            ds(13, 1, data=3) + WAIT + BARRIER +
            ds(54, 2, dst=8) + WAIT + body +
            [0xe0702000, 0x80000800,                  # store v8 at index v0
             0xbf810000, 0xbf9f0000])


def mask_off(bit):
    # v_cmpx_eq_u32 0, v4 leaves only destinations with this bit clear.
    return f.vop2(0x1b, 4, 128 + bit, f.V(0)) + [0x7da40880]


def dpp(ctrl, *, fi=False, bound=True):
    # v_mov_b32 v8, v8 with all rows and banks enabled.
    # Aliasing requires a snapshot before any destination changes.
    return f.vop1(1, 8, 0xfa) + [0xff000008 | bound << 19 | fi << 18 | ctrl << 8]


def exchange(tid):
    return N - tid


def swaps(ctrl, bit):
    # Every active destination reads an inactive source. Inactive destinations
    # always retain their own tags. FI overrides BOUND_CTRL for these swaps.
    def masked(fi, bound):
        return mask_off(bit) + dpp(ctrl, fi=fi, bound=bound) + RESTORE

    old = [exchange(i) for i in range(N)]
    zero = [exchange(i) if i & bit else 0 for i in range(N)]
    fetch = [exchange(i | bit) for i in range(N)]
    return {
        'full': (dpp(ctrl), [exchange(i ^ bit) for i in range(N)]),
        'masked_zero': (masked(fi=False, bound=True), zero),
        'masked_keep': (masked(fi=False, bound=False), old),
        'masked_fetch': (masked(fi=True, bound=False), fetch),
        'masked_fetch_bound': (masked(fi=True, bound=True), fetch),
    }


def broadcast(prefix, flip=0):
    # READLANE ignores EXEC. Restore it before broadcasting s12 to v8.
    expected = [exchange((i // 64) * 64 + (32 ^ flip)) for i in range(N)]
    return prefix + READ32 + RESTORE + f.vop1(1, 8, 12), expected


def divergent():
    # Waves 0 and 2 have only VCC[63] set. They skip both the first swap
    # and a compare, retaining that bit for the next branch. The compare
    # sets only VCC[32] in wave 1 and clears all of VCC in wave 3.
    odd = dpp(0xb1) + [0x7d8400ff, 96]     # v_cmp_eq_u32 vcc, 96, v0
    body = (f.vop2(0x1b, 4, f.LIT, f.V(0)) + [127] +
            [0x7d8408bf,                    # v_cmp_eq_u32 vcc, 63, v4
             0xbf870000 | len(odd)] +       # s_cbranch_vccnz
            odd +
            [0xbf860002] + dpp(0x128) +     # s_cbranch_vccz: wave 3 skips
            [0x7d8400a0,                    # v_cmp_eq_u32 vcc, 32, v0
             0xbf860002] + dpp(0x164))      # only wave 0 does this swap

    # Every wave rejoins before reusing LDS. Retire all first-round reads
    # before overwriting, then make the second exchange visible to peers.
    body += (BARRIER + ds(13, 1, data=8) + WAIT + BARRIER +
             ds(54, 2, dst=8) + WAIT)
    # Each output sees the opposite wave's swaps between two reflections.
    flips = (8 ^ 4, 1 ^ 8, 8, 1)
    return body, [(i ^ flips[3 - i // 64]) + 1 for i in range(N)]


class TestWavePermute(f.Base):
    def dispatch(self, slot, code, *, wave32=False):
        # The interpreter caches decoded programs by address. Keep each
        # shader in its own page for the lifetime of this QEMU instance.
        address = f.SHADER + slot * SHADER_STRIDE
        self.assertEqual(address & 0xff, 0)
        self.assertLessEqual(len(code) * 4, SHADER_STRIDE)
        self.qt.write_mem(address, f.eng.pack(code))
        self.qt.write_mem(f.DATA, f.eng.pack([0xdeadbeef] * N))
        self.qt.write_mem(f.DONE, bytes(4))
        sel = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24
        ring = f.ib.pkt3(0x76, [0x207, N, 1, 1])
        ring += f.ib.pkt3(0x76, [0x20c, address >> 8, 0])
        ring += f.ib.pkt3(0x76, [0x212, 0, 4 << 1 | 2 << 15])  # 1024 B LDS
        ring += f.ib.pkt3(0x76, [0x240, f.DATA, 4 << 16, N, sel])
        ring += f.ib.pkt3(0x15, [1, 1, 1, 1 | (wave32 << 15)])
        ring += f.ib.write_data(f.DONE, 0x600dcafe)
        self.gfx_submit(ring)
        cp = self.state()['cp']
        self.assertEqual(cp.get('blocker', ''), '')
        if self.backend == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
        self.assertEqual(self.qt.read_mem(f.DONE, 4), f.eng.pack([0x600dcafe]))
        return list(struct.unpack(f'<{N}I', self.qt.read_mem(f.DATA, N * 4)))

    def check_cases(self, cases):
        def run():
            return {name: self.dispatch(slot, shader(body))
                    for slot, (name, (body, _)) in enumerate(cases.items())}

        # Requires a SPIR-V dump and rejects logged software fallback.
        sw, vk = self.on_both_backends(run)
        for name, (_, expected) in cases.items():
            with self.subTest(case=name):
                self.assertEqual(sw[name], expected)
                self.assertEqual(vk[name], sw[name])

    def test_exchange(self):
        self.check_cases({'lds': ([], [exchange(i) for i in range(N)])})

    def test_wave_masks_and_lds_order(self):
        # No S_BARRIER or explicit lane op to trigger a wave lowering.
        # Each wave independently writes one word from its upper half.
        init = f.vop1(1, 8, 128)
        addr = f.vop2(0x1b, 1, f.LIT, f.V(0)) + [192]  # 0,64,128,192
        lane = f.vop2(0x1b, 2, 191, f.V(0))
        read = ds(54, 1, dst=9) + WAIT
        tag = f.vop1(1, 8, 170)  # 42
        end = [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000]
        cases = [
            (lane + [0x7d840480, 0xbf860001] + tag, [42] * N),
            (addr + lane + [0x7da404aa] + ds(13, 1, data=0) + WAIT +
             RESTORE + ds(54, 1, dst=8) + WAIT,
             [42 + (i & 192) for i in range(N)]),
            (addr + read + [0xbe840482, 0xbefe0404] + tag + RESTORE,
             [42 if i % 64 == 1 else 0 for i in range(N)]),
            (addr + read + [0xbefe0380, 0xbeff0382, 0xbefe0a7e] +
             tag + RESTORE,
             [42 if 32 <= i % 64 < 36 else 0 for i in range(N)]),
        ]

        def run():
            return [self.dispatch(i, init + body + end)
                    for i, (body, _) in enumerate(cases)]

        sw, vk = self.on_both_backends(run)
        for i, (_, expected) in enumerate(cases):
            with self.subTest(case=i):
                self.assertEqual(sw[i], expected)
                self.assertEqual(vk[i], expected)

    def test_wave32_inactive_quad(self):
        # Only even lanes are active. A masked neighbor supplies either
        # the previous destination, zero, or its actual value with FI.
        init = f.vop2(0x25, 8, 129, f.V(0)) + mask_off(1)
        end = RESTORE + [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000]
        modes = [(False, False), (False, True), (True, False)]

        def run():
            return [self.dispatch(i, init + dpp(0xb1, fi=fi, bound=bound) + end,
                                  wave32=True)
                    for i, (fi, bound) in enumerate(modes)]

        sw, vk = self.on_both_backends(run)
        for i, (fi, bound) in enumerate(modes):
            expected = [j + 1 if j & 1 else
                        j + 2 if fi else 0 if bound else j + 1 for j in range(N)]
            with self.subTest(fi=fi, bound=bound):
                self.assertEqual(sw[i], expected)
                self.assertEqual(vk[i], expected)

    def test_divergent_vcc(self):
        self.check_cases({'forward': divergent()})

    def test_quad_horizontal(self):
        self.check_cases(swaps(0xb1, 1))

    def test_quad_vertical(self):
        self.check_cases(swaps(0x4e, 2))

    def test_row_rotate_8(self):
        self.check_cases(swaps(0x128, 8))

    def test_row_xmask_4(self):
        self.check_cases(swaps(0x164, 4))

    def test_row_sum(self):
        """v_add_nc_u32 v8, v8, v8 row_shr:3 in each of the four waves."""
        add = [0x25 << 25 | 8 << 17 | 8 << 9 | 0xfa, 0xff011308]
        self.check_cases({'sum': (add, [exchange(i) + (exchange(i - 3) if i % 16 > 2 else 0)
                                        for i in range(N)])})

    def test_readlane_32(self):
        self.check_cases({'full': broadcast([]),
                          'upper_half_inactive': broadcast(mask_off(32))})

    def test_chain(self):
        # Order in 16c820591e550387. The four moves reverse each row,
        # so the inactive lane 32 must still supply the tag from lane 47.
        moves = dpp(0xb1) + dpp(0x4e) + dpp(0x128) + dpp(0x164)
        self.check_cases({'chain': broadcast(moves + mask_off(32), 15)})


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(TestWavePermute(name) for name in vars(TestWavePermute)
                              if name.startswith('test_'))


if __name__ == '__main__':
    unittest.main()
