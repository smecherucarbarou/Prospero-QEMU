# SPDX-License-Identifier: MIT
"""Check real workgroup communication across two guest waves."""
import struct
import unittest

from prospero.tests import test_gpu_f16 as f

N = 128
BARRIER = [0xbf8a0000]


def ds(op, addr, data=0, second=0, dst=0, offset=0):
    return [0xd8000000 | op << 18 | offset,
            addr | data << 8 | second << 16 | dst << 24]


def addresses(shift):
    # v1 = byte address of self, v2 = byte address of mirrored invocation
    return (f.vop2(0x1a, 1, 128 + shift, f.V(0)) +
            f.vop2(0x1d, 2, f.LIT, f.V(0)) + [N - 1] +
            f.vop2(0x1a, 2, 128 + shift, f.V(2)))


class TestLds(f.Base):
    def dispatch(self, code):
        code = code + [0xe0702000, 0x80000800, 0xbf810000, 0xbf9f0000]
        self.qt.write_mem(f.SHADER, f.eng.pack(code))
        self.qt.write_mem(f.DATA, f.eng.pack([0xdeadbeef] * N))
        self.qt.write_mem(f.DONE, bytes(4))
        sel = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24
        ring = f.ib.pkt3(0x76, [0x207, N, 1, 1])
        ring += f.ib.pkt3(0x76, [0x20c, f.SHADER >> 8, 0])
        ring += f.ib.pkt3(0x76, [0x212, 0, 4 << 1 | 4 << 15])
        ring += f.ib.pkt3(0x76, [0x240, f.DATA, 4 << 16, N, sel])
        ring += f.ib.pkt3(0x15, [1, 1, 1, 1 | 1 << 15])
        ring += f.ib.write_data(f.DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.qt.read_mem(f.DONE, 4), f.eng.pack([0x600dcafe]))
        return list(struct.unpack(f'<{N}I', self.qt.read_mem(f.DATA, N * 4)))

    def test_exchange(self):
        cases = [
            addresses(2) + ds(13, 1) + BARRIER + ds(54, 2, dst=8),
            addresses(3) + ds(14, 1, 1, 0, offset=256) + BARRIER +
            ds(55, 2, dst=7, offset=256),
            addresses(4) + f.vop1(1, 7, f.V(0)) + ds(0xdf, 1, 4) +
            BARRIER + ds(0xff, 2, dst=5),
        ]
        sw, vk = self.on_both_backends(lambda: [self.dispatch(c) for c in cases])
        self.assertEqual(sw, [list(reversed(range(N)))] * len(cases))
        self.assertEqual(vk, sw)

    def test_packed_bytes(self):
        # Four lanes modify different bytes of one word. Each must preserve
        # its three neighbours, including across the guest wave boundary.
        code = (addresses(0) + ds(30, 1, 0) + BARRIER + ds(58, 2, dst=8))
        sw, vk = self.on_both_backends(lambda: self.dispatch(code))
        self.assertEqual(sw, list(reversed(range(N))))
        self.assertEqual(vk, sw)

    def test_compare_store_alias(self):
        # DATA1 aliases the returning destination. All words are distinct.
        code = (addresses(2) + ds(13, 1, 0) + BARRIER +
                f.vop2(0x25, 4, 129, f.V(0)) + ds(48, 1, 0, 4, dst=4) +
                BARRIER + ds(54, 2, dst=8) +
                f.vop2(0x25, 8, f.V(4), f.V(8)))
        sw, vk = self.on_both_backends(lambda: self.dispatch(code))
        self.assertEqual(sw, [N] * N)
        self.assertEqual(vk, sw)

    def test_atomic(self):
        # Returning ADD aliases data and destination. Atomic order may vary,
        # so check the final sum after the barrier, never the old values.
        init = f.vop1(1, 3, 128) + f.vop1(1, 4, f.V(0))
        code = (init + ds(32, 3, 4, dst=4) + BARRIER + ds(54, 3, dst=8) +
                ds(8, 3, 0, offset=4) + BARRIER + ds(54, 3, dst=5, offset=4) +
                BARRIER + ds(7, 3, 0, offset=4) + BARRIER +
                ds(54, 3, dst=6, offset=4) +
                f.vop2(0x25, 8, f.V(5), f.V(8)) +
                f.vop2(0x25, 8, f.V(6), f.V(8)))
        sw, vk = self.on_both_backends(lambda: self.dispatch(code))
        self.assertEqual(sw, [sum(range(N)) + N - 1] * N)
        self.assertEqual(vk, sw)


    @staticmethod
    def loop(inside=()):
        """Lane i reads lane ^ 127 and its neighbour in turn, i % 8 + 1 times,
        each time three times over in a scalar loop, as RE3's cs 0x2070890000."""
        inner = (ds(54, 2, dst=4) + [0xbf8cc07f] +
                 f.vop2(0x25, 8, f.V(4), f.V(8)) +
                 [0x800c810c,                    # s_add_u32 s12, s12, 1
                  0xbf0a830c])                   # s_cmp_lt_u32 s12, 3
        body = [0xbe8c0380] + inner              # s_mov_b32 s12, 0
        body += [0xbf850000 | -(len(inner) + 1) & 0xffff]       # s_cbranch_scc1
        body += list(inside)
        body += (f.vop2(0x1d, 2, 132, f.V(2)) +  # the neighbour's address
                 [0x7d8a0680] +                  # v_cmp_ne_u32 vcc, 0, v3
                 f.vop2(0x25, 3, 193, f.V(3)) +  # v3 -= 1
                 [0x87fe6a7e])                   # s_and_b64 exec, exec, vcc
        body += [0xbf880001]                     # s_cbranch_execz out
        body += [0xbf820000 | -(len(body) + 1) & 0xffff]        # s_branch
        return (addresses(2) + ds(13, 1, 0) + BARRIER +
                f.vop2(0x1b, 3, 135, f.V(0)) + f.vop1(1, 8, 128) +
                [0xbe8a047e] + body + [0xbefe040a])     # EXEC saved, restored

    def host_only(self, code, want):
        """Both backends agree and the host GPU did it, not the interpreter."""
        ran = []

        def run():
            got = self.dispatch(code)
            ran.append(self.software_runs())
            return got

        sw, vk = self.on_both_backends(run)
        self.assertEqual(sw, want)
        self.assertEqual(vk, sw)
        self.assertEqual(ran[1], [])

    def test_uniform_loop(self):
        """RE3's radix sort: scalar loops around stores, then around loads,
        with an s_cbranch_vccnz on a constant, and nothing in between."""
        def loop(body, more=()):
            body = body + [0x810c810c] + [0xbf0a840c] + list(more)
            return [0xbe8c0380] + body + [
                (0xbf870000 if more else 0xbf850000) |
                -(len(body) + 1) & 0xffff]

        step = f.vop2(0x25, 3, f.LIT, f.V(3)) + [N * 4]
        # The mirrored lane is one of the own wave: nothing orders the waves.
        code = (addresses(2) + f.vop1(1, 3, f.V(1)) +
                f.vop2(0x1d, 6, f.LIT, f.V(1)) + [31 * 4] +
                f.vop1(1, 8, 128) +
                loop(ds(13, 3, 0) + step) +
                loop(ds(54, 6, dst=4) + [0xbf8cc07f] +
                     f.vop2(0x25, 8, f.V(4), f.V(8)) +
                     f.vop2(0x25, 6, f.LIT, f.V(6)) + [N * 4],
                     [0x85ea80c1]))         # s_cselect_b64 vcc, -1, 0
        self.host_only(code, [4 * (i ^ 31) for i in range(N)])

    def test_lane_loop_still_agrees(self):
        """A loop left when no lane of the wave is around any more."""
        body = (ds(0, 3, 9) +                   # ds_add_u32
                f.vop2(0x25, 5, 193, f.V(5)) +
                [0x7d8a0a80] +                  # v_cmp_ne_u32 vcc, 0, v5
                [0x87fe6a7e])                   # s_and_b64 exec, exec, vcc
        body += [0xbf890000 | -(len(body) + 1) & 0xffff]    # s_cbranch_execnz
        code = (f.vop1(1, 3, 128) + f.vop1(1, 9, 129) + ds(13, 3, 3) +
                BARRIER + f.vop2(0x1b, 5, 131, f.V(0)) +
                f.vop2(0x25, 5, 129, f.V(5)) + [0xbe8a047e] + body +
                [0xbefe040a] + BARRIER + ds(54, 3, dst=8) + [0xbf8cc07f])
        self.host_only(code, [N // 4 * 10] * N)

    def test_jump_over_barriers(self):
        """A constant that skips every barrier, as RE3's cs 0x802824000."""
        for scc, want in ((0, list(reversed(range(N)))), (1, [7] * N)):
            work = (addresses(2) + ds(13, 1) + BARRIER + ds(54, 2, dst=8) +
                    [0xbf8cc07f])
            code = (f.vop1(1, 8, 135) + [0xbf068180 | scc] +    # s_cmp_eq
                    [0xbf850000 | len(work)] + work)
            with self.subTest(scc=scc):
                self.host_only(code, want)

    def test_float_min_max(self):
        fl = lambda x: struct.unpack('<I', struct.pack('<f', x))[0]
        code = (f.vop1(1, 3, 128) +
                f.vop1(6, 4, f.V(0)) +          # v_cvt_f32_u32
                f.vop1(1, 5, f.LIT) + [fl(50.0)] +
                ds(14, 3, 5, 5, offset=1 << 8) + BARRIER +
                ds(18, 3, 4) + ds(19, 3, 4, offset=4) + BARRIER +
                ds(55, 3, dst=6, offset=1 << 8) + [0xbf8cc07f] +
                f.vop2(4, 8, f.V(7), f.V(6)))   # max - min
        self.host_only(code, [fl(N - 1.0)] * N)

    def test_barrier_without_lds(self):
        """Buffer stores on one side, loads of another lane's on the other."""
        code = (f.vop2(0x25, 8, 133, f.V(0)) +
                f.vop2(0x1d, 10, f.LIT, f.V(0)) + [N - 1] +
                [0xe0702000, 0x80000800] + BARRIER +        # by lane
                [0xe0302000, 0x8000090a, 0xbf8c3fff] + BARRIER +
                f.vop1(1, 8, f.V(9)))
        self.host_only(code, [N - 1 - i + 5 for i in range(N)])

    def test_loop_after_last_barrier(self):
        want = []
        for lane in range(N):
            other = lane ^ 127
            want.append(3 * sum(other ^ (k & 1) for k in range(lane % 8 + 1)))
        sw, vk = self.on_both_backends(lambda: self.dispatch(self.loop()))
        self.assertEqual(sw, want)
        self.assertEqual(vk, sw)

    def test_loop_between_barriers(self):
        """RE3's light lists (cs 0x20708fbc00): LDS read, a loop of ORs that
        each lane leaves by itself, a barrier, the result read."""
        # Each wave has its own words: the order of the waves is free.
        def word(count):                                # v4 = 4 * (count + wave * 32)
            return (f.vop2(0x1b, 4, 135, f.V(count)) + f.vop2(0x1b, 9, f.LIT, f.V(0)) + [96] +
                    f.vop2(0x25, 4, f.V(9), f.V(4)) + f.vop2(0x1a, 4, 130, f.V(4)))

        body = (word(3) +
                f.vop2(0x1a, 5, f.V(0), f.V(6)) +
                ds(10, 4, 5) +                          # ds_or_b32
                [0x7d8a0680] +                          # v_cmp_ne_u32 vcc, 0, v3
                f.vop2(0x25, 3, 193, f.V(3)) +
                [0x87fe6a7e, 0xbf880001])
        body += [0xbf820000 | -(len(body) + 1) & 0xffff]
        code = (addresses(2) + ds(13, 1, 0) + BARRIER +
                f.vop2(0x1d, 2, f.LIT, f.V(2)) + [384] +    # a lane of its own wave
                ds(54, 2, dst=7) + [0xbf8cc07f] +       # before anything is ORed
                f.vop2(0x1b, 3, 135, f.V(0)) +          # v3 = lane & 7
                f.vop1(1, 6, f.LIT) + [0x100] +         # v5 = 0x100 << lane % 32
                [0xbe8a047e] + body + [0xbefe040a] + BARRIER +
                word(0) + ds(54, 4, dst=8) + [0xbf8cc07f] +
                f.vop2(0x1d, 8, f.V(7), f.V(8)))
        sw, vk = self.on_both_backends(lambda: self.dispatch(code))
        words = list(range(N))
        for lane in range(N):
            for k in range(lane % 8 + 1):
                words[lane // 32 * 32 + k] |= 0x100 << lane % 32 & 0xffffffff
        self.assertEqual(sw, [(lane ^ 31) ^ words[lane // 32 * 32 + lane % 8]
                              for lane in range(N)])
        self.assertEqual(vk, sw)

    def test_loop_that_writes(self):
        """With a write behind the barrier the lanes may still meet."""
        self.tearDown()
        self.backend = 'vulkan'
        self.setUp()
        self.dispatch(self.loop(ds(13, 1, 0)))
        self.assertTrue(any('SPIR-V' in line for line in self.software_runs()))


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(TestLds(n) for n in vars(TestLds)
                              if n.startswith('test_'))
