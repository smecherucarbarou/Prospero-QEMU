# SPDX-License-Identifier: MIT
"""v_movrel*_b32: vector registers picked by M0, on both backends.

Home draws with a pixel shader that reads v[64 + M0]. The queue stopped at
it, the guest reset the GPU and no frame was drawn again (run 283).
"""
import unittest
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_cp_ib as ib

ONE, ZERO, V = 242, 128, 256
MOV, MOVRELD, MOVRELS, MOVRELSD, MOVRELSD_2 = 1, 0x42, 0x43, 0x44, 0x48


def vop1(op, dst, src):
    return 0x7e000000 | dst << 17 | op << 9 | src


def program(m0, op, dst, src):
    """Red only if the indexed move puts v8, the one 1.0, in v1."""
    return ([0xbefc03ff, m0] +                              # s_mov_b32 m0
            [vop1(MOV, r, ZERO) for r in range(8)] + [vop1(MOV, 8, ONE)] +
            [vop1(op, dst, src), 0xf800080f, 0x01000001, 0xbf810000])


class MovrelSoftware(cd.Base):
    size = cd.SIZE * cd.SIZE

    def gfx_submit(self, words):            # acquire_mem: new shader code
        return super().gfx_submit(ib.pkt3(0x58, [0] * 7) + words)

    def color(self, ps):
        with mock.patch.object(cd, 'PS', ps):
            return self.draw(2)

    def test_movrel(self):
        red = cd.RED * self.size
        for args in ((3, MOVRELS, 1, V + 5), (1, MOVRELD, 0, ONE),
                     (1, MOVRELSD, 0, V + 7), (1 << 16 | 3, MOVRELSD_2, 0, V + 5)):
            with self.subTest(args=args):
                self.assertEqual(self.color(program(*args)), red)
        self.assertEqual(self.color(program(2, MOVRELS, 1, V + 5)), bytes(4 * self.size))

    def test_unknown_instruction(self):
        """The draw is skipped, the queue goes on."""
        self.assertEqual(self.color(program(0, 0x7f, 1, V)), cd.OLD * self.size)
        self.assertEqual(self.state()['cp']['blocked_queues'], 0)
        self.assertEqual(self.color(cd.PS), cd.RED * self.size)


class MovrelVulkan(MovrelSoftware):
    backend = 'vulkan'

    def test_movrel(self):
        super().test_movrel()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([cls(n) for cls in (MovrelSoftware, MovrelVulkan)
                               for n in ('test_movrel', 'test_unknown_instruction')])


if __name__ == '__main__':
    unittest.main()
