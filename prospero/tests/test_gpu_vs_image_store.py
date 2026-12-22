# SPDX-License-Identifier: MIT
"""A vertex shader that stores to an image runs on the host GPU.

Home has one such draw. In software it took 1.3 to 2.4 s, and when it came
while the console was being switched off the guest reset the GPU (run 297).
"""
import unittest
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

IMAGE, OLD = 0x7000, b'\x55' * 0x500
TSHARP = cd.TABLE + 0x100
# texel (vertex, 3) of the image at s[0:1] + 0x100 becomes (1, 0, 1, 1)
STORE = [0xf40c0300, 0xfa000100,        # s_load_dwordx8 s[12:19], s[0:1], 0x100
         0x7e280300, 0x7e2a0283,        # v20 = v0, v21 = 3
         0x7e2c02f2, 0x7e2e0280,        # v22 = 1.0, v23 = 0
         0x7e3002f2, 0x7e3202f2,        # v24 = 1.0, v25 = 1.0
         0xbf8cc07f,                    # s_waitcnt
         0xf0200f08, 0x00031614]        # image_store v[22:25], v[20:21], s[12:19]


class StoreSoftware(cd.Base):
    def store(self, width, height):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        w, h = width - 1, height - 1
        self.qt.write_mem(pa + IMAGE, OLD)
        self.qt.write_mem(pa + TSHARP, eng.pack(
            [(va + IMAGE) >> 8, 56 << 20 | (w & 3) << 30, w >> 2 | h << 14,
             0xfac | 9 << 28, 0, 0, 0, 0]))
        with mock.patch.object(cd, 'VS', STORE + cd.VS):
            self.assertEqual(self.draw(2), cd.RED * cd.SIZE * cd.SIZE)
        return self.qt.read_mem(pa + IMAGE, len(OLD))

    def expect(self, texels):
        row = 0x300                     # linear rows are 256 bytes apart
        return OLD[:row] + b'\xff\0\xff\xff' * texels + OLD[row + texels * 4:]

    def test_store(self):
        self.assertEqual(self.store(8, 4), self.expect(3))
        self.assertEqual(self.store(2, 4), self.expect(2))      # x past the edge
        self.assertEqual(self.store(8, 3), OLD)                 # y past the edge


class StoreVulkan(StoreSoftware):
    backend = 'vulkan'

    def test_store(self):
        super().test_store()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([StoreSoftware('test_store'), StoreVulkan('test_store')])


if __name__ == '__main__':
    unittest.main()
