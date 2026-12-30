# SPDX-License-Identifier: MIT
"""Compute shader with a computed delay (S_SWAPPC_B64 into a sleep sled).

AgcCompositor's cs 0x19b45000 loads a value, sleeps for a number of steps
chosen through a jump table, then stores the value. In software it took about
0.54 s per dispatch, longer than the 50 ms gc_open gives the compositor pipe
(kernel_1320.bin 0x7160f0), so the kernel reset the GPU. The shader below is
independently written with the same shape. The software and Vulkan backends
must store the same memory, and only a jump that leaves the sled may use the
interpreter.
"""
import os
import re
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

SHADER = 0x1b00000
DATA = 0x1a00000
DONE = 0x1a80000
GROUPS = 64
LANES = 16
UNTOUCHED = 7                       # records past the dispatch keep their value
TABLE = 32                          # dword index of the jump table

CODE = [
    0xd7460000, 0x04010807,         # v_lshl_add_u32 v0, s7, 4, v0
    0xbeeb0380,                     # s_mov_b32 vcc_hi, 0
    0xe000e000, 0x80400100,         # buffer_load_format_x v1, v0, s[0:3] idxen
    # loop:
    0xbf0a056b,                     # s_cmp_lt_u32 vcc_hi, s5
    0xbf840012,                     # s_cbranch_scc0 end
    0xbe881f00,                     # s_getpc_b64 s[8:9]
    0x800808ff, (TABLE - 8) * 4,    # s_add_u32 s8, table - pc, s8
    0x82090980,                     # s_addc_u32 s9, 0, s9
    0x8f6a8206,                     # s_lshl_b32 vcc_lo, s6, 2
    0xf40001c4, 0xd4000000,         # s_load_dword s7, s[8:9], vcc_lo
    0xbf8cc07f,                     # s_waitcnt
    0x80880708, 0x82898009,         # s[8:9] -= s7
    0xbefd2108,                     # s_swappc_b64 null, s[8:9]
    0xbf8e0002, 0xbf820003,         # [18] s_sleep 2 ; s_branch next
    0xbf8e0001, 0xbf820001,         # [20] s_sleep 1 ; s_branch next
    0xbf800000,                     # [22] s_nop 0
    0x816b816b,                     # [23] next: vcc_hi += 1
    0xbf82ffec,                     # s_branch loop
    0xbf8c3f70,                     # [25] end: s_waitcnt
    0x2c02029f,                     # v_lshrrev_b32 v1, 31, v1
    0x4a020204,                     # v_add_nc_u32 v1, s4, v1
    0xe010e000, 0x80000100,         # buffer_store_format_x v1, v0, s[0:3]
    0xbf810000,                     # s_endpgm
    0xbf9f0000,                     # s_code_end
]
TARGETS = [18, 20, 22, 23, 25]      # the last one skips the loop increment


class DelaySledBase(ib.TestGpuCpIb):
    backend = 'sw'

    def setUp(self):
        self._backend_env = os.environ.get('PROSPERO_GPU_BACKEND')
        os.environ['PROSPERO_GPU_BACKEND'] = self.backend
        fd, name = tempfile.mkstemp(suffix='.log')
        os.close(fd)
        self.log = Path(name)
        self.EXTRA_QEMU_ARGS = ['-d', 'unimp,guest_errors', '-D', name]
        super().setUp()

    def tearDown(self):
        super().tearDown()
        self.doCleanups()
        self.log.unlink(missing_ok=True)
        if self._backend_env is None:
            os.environ.pop('PROSPERO_GPU_BACKEND', None)
        else:
            os.environ['PROSPERO_GPU_BACKEND'] = self._backend_env

    def run_sled(self, loops, index, shader=SHADER):
        self.assertEqual(len(CODE), TABLE)
        table = [(TABLE - t) * 4 for t in TARGETS]
        self.qt.write_mem(shader, eng.pack(CODE + table))
        values = [(i * 0x9e3779b1) & 0xffffffff
                  for i in range(GROUPS * LANES + UNTOUCHED)]
        self.qt.write_mem(DATA, eng.pack(values))
        self.qt.write_mem(DONE, bytes(4))
        vsharp = [DATA, 4 << 16, len(values),
                  4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24]
        ring = ib.pkt3(0x76, [0x2e07 - 0x2c00, LANES, 1, 1])
        ring += ib.pkt3(0x76, [0x2e0c - 0x2c00, shader >> 8, 0])
        ring += ib.pkt3(0x76, [0x2e12 - 0x2c00, 0, 7 << 1 | 1 << 7])
        ring += ib.pkt3(0x76, [0x2e40 - 0x2c00, *vsharp, 100, loops, index])
        ring += ib.pkt3(0x15, [GROUPS, 1, 1, 1 | (1 << 15)])
        ring += ib.write_data(DONE, 0x600dcafe)
        self.gfx_submit(ring)
        cp = self.state().get('cp', {})
        self.assertEqual(cp.get('blocker', ''), '', cp)
        self.assertEqual(self.qt.read_mem(DONE, 4), eng.pack([0x600dcafe]))
        got = struct.unpack(f'<{len(values)}I',
                            self.qt.read_mem(DATA, 4 * len(values)))
        self.assertEqual(list(got), [100 + (v >> 31)
                                     for v in values[:-UNTOUCHED]] +
                         values[-UNTOUCHED:])

    def software_runs(self):
        return re.findall(r'runs in software: (.*)',
                          self.log.read_text(errors='replace'))


class TestDelaySledSoftware(DelaySledBase):
    def test_sled(self):
        for index in range(4):
            self.run_sled(3, index)


class TestDelaySledVulkan(DelaySledBase):
    backend = 'vulkan'

    def test_sled(self):
        for index in range(4):
            self.run_sled(3, index)
        self.run_sled(0, 0)
        self.assertEqual(self.software_runs(), [])

    def test_repeated_sled_is_not_run_again(self):
        """After one good run the store alone is left, with the same result."""
        self.tearDown()
        with patch.dict(os.environ, PROSPERO_GPU_PROF='1'):
            self.setUp()
        runs = lambda: self.log.read_text(errors='replace').count('prof: cs pgm=')
        for loops, index, expected in ((3, 0, 1), (3, 0, 1), (2, 0, 1),
                                       (4, 0, 2),       # more rounds
                                       (4, 1, 3), (0, 1, 3),    # another jump
                                       (4, 0, 4)):
            self.run_sled(loops, index)
            self.assertEqual(runs(), expected, (loops, index))
        self.assertEqual(self.software_runs(), [])
        self.run_sled(3, 4)                             # leaves the sled
        self.assertEqual(len(self.software_runs()), 1)

    def test_sled_copies_share_one_host_shader(self):
        # Each copy reads its own address, which must not be part of the host
        # shader: the driver may need seconds to compile one.
        with tempfile.TemporaryDirectory() as dump:
            self.tearDown()
            os.environ['PROSPERO_VK_DUMP_SPV'] = dump
            try:
                self.setUp()
                for i in range(12):
                    self.run_sled(3, i % 4, SHADER + i * 0x1000)
                self.assertEqual(self.software_runs(), [])
                self.assertEqual(len(list(Path(dump).glob('*.spv'))), 1)
            finally:
                os.environ.pop('PROSPERO_VK_DUMP_SPV', None)

    def test_jump_outside_the_sled_uses_the_interpreter(self):
        self.run_sled(3, 4)
        self.assertEqual(len(self.software_runs()), 1)


def load_tests(loader, _tests, _pattern):
    suite = unittest.TestSuite()
    for case in (TestDelaySledSoftware, TestDelaySledVulkan):
        for name in loader.getTestCaseNames(case):
            if 'sled' in name:
                suite.addTest(case(name))
    return suite


if __name__ == '__main__':
    unittest.main()
