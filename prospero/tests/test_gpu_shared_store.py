# SPDX-License-Identifier: MIT
"""A vertex and a pixel shader that store to the same buffer, on both backends.

RE3 marks the objects its occlusion test finds visible that way: the vertex
shader those around the camera, the pixel shader the others. In software that
one draw took 189 ms of every frame (run 471).
"""
import unittest
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_f16 as f

MARKS, OLD = 0x7000, b'\x55' * 0x100
VSHARP = cd.TABLE + 0x100
VS = [0xf4080300, 0xfa000100,           # s_load_dwordx4 s[12:15], s[0:1], 0x100
      *f.vop2(0x1a, 20, 130, f.V(0)),   # v20 = v0 << 2
      *f.vop2(0x25, 21, 192, f.V(0)),   # v21 = 64 + v0
      0xbf8cc07f,                       # s_waitcnt
      0xe0701000, 0x80031514]           # buffer_store_dword v21, s[12:15], v20 offen
PS = [0xf4080100, 0xfa000100,           # s_load_dwordx4 s[4:7], s[0:1], 0x100
      *f.vop1(1, 4, 160),               # v4 = 32
      *f.vop1(1, 5, 183),               # v5 = 55
      0xbf8cc07f,                       # s_waitcnt
      0xe0701000, 0x80010504]           # buffer_store_dword v5, s[4:7], v4 offen


class Base(cd.Base):
    def marks(self):
        va, pa = ib.TestNestedIb.map_vmid2(self)
        self.qt.write_mem(pa + MARKS, OLD)
        self.qt.write_mem(pa + VSHARP, eng.pack([va + MARKS, 0, len(OLD), 0x14fac]))
        pkt3 = ib.pkt3

        def with_table(op, body, *rest):
            if op == 0x76 and body[0] == 8:         # the PS: two user SGPRs
                body = [*body[:4], 2 << 1, va + cd.TABLE, 0]
            return pkt3(op, body, *rest)
        with (mock.patch.object(cd, 'VS', VS + cd.VS), mock.patch.object(cd, 'PS', PS + cd.PS),
              mock.patch.object(ib, 'pkt3', with_table)):
            self.assertEqual(self.draw(2), cd.RED * cd.SIZE * cd.SIZE)
        want = bytearray(OLD)
        want[:12] = eng.pack([64, 65, 66])
        want[32:36] = eng.pack([55])
        self.assertEqual(self.qt.read_mem(pa + MARKS, len(OLD)), bytes(want))


class SharedSoftware(Base):
    def test_marks(self):
        self.marks()


class SharedVulkan(Base):
    backend = 'vulkan'

    def test_marks(self):
        self.marks()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([SharedSoftware('test_marks'), SharedVulkan('test_marks')])


if __name__ == '__main__':
    unittest.main()
