# SPDX-License-Identifier: MIT
"""A draw is never lost to a host pipeline that takes long to build.

RE3 makes the smaller levels of its reflection cube once, with a pixel program
of 119k SPIR-V words. Draws with a program of more than 64k words were left out
until their pipeline was built, so those levels stayed zero for good. The game
divides by the smallest one, and the windows of its first room were white.
"""
import os
import random
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from prospero.tests import test_gpu_computed_descriptor as cd
from prospero.tests import test_gpu_engine as eng

LARGE = 0x100000                        # where the large program lies
STEPS = 9000


def program():
    """Red: v2 counts up with a long chain of v2 = v2 * v3 + v3, exported as 1.0.

    v3 is 1.0 and a bit, another one in each test: no cache of the driver has it.
    """
    v3 = 0x3f800000 | random.SystemRandom().randrange(1, 1 << 12)
    return ([0x7e000280, 0x7e0202f2, 0x7e0402f2, 0x7e0602ff, v3] +
            [0x10040702, 0x06040702] * STEPS +
            [0xf800080f, 0x02000002, 0xbf810000])


class LargeProgram(cd.Base):
    backend = 'vulkan'
    warm = ''

    def __init__(self, name):
        super().__init__(name)
        self.ps = program()

    def setUp(self):
        env = mock.patch.dict(os.environ, PROSPERO_VK_WARM=self.warm)
        env.start()
        self.addCleanup(env.stop)
        super().setUp()

    def draw(self, index, **kw):
        write = self.qt.write_mem

        def place(at, data):            # the pixel program of cd.Base.draw()
            if data == eng.pack(cd.PS):
                write(at - 0x3100 + LARGE, eng.pack(self.ps))
                data = b''
            elif len(data) > 64 and at & 0xfff == 0:
                data = data.replace(eng.pack([(self.va + 0x3100) >> 8]),
                                    eng.pack([(self.va + LARGE) >> 8]))
            if data:
                write(at, data)
        self.va = 0x40000000
        with mock.patch.object(self.qt, 'write_mem', place):
            return super().draw(index, **kw)

    def check_once(self):
        self.assertEqual(self.draw(2), cd.RED * cd.SIZE * cd.SIZE)
        self.assertEqual(self.software_runs(), [])

    def test_first_draw_is_there(self):
        self.check_once()
        self.assertEqual(self.draw(3), cd.OLD * cd.SIZE * cd.SIZE)

    def test_next_run_builds_it_at_the_start(self):
        with tempfile.TemporaryDirectory() as self.warm:
            for run in range(2):
                self.tearDown()
                self.setUp()
                self.check_once()
                self.assertEqual(len(list(Path(self.warm).glob('*.pipe'))), 1)
                self.assertEqual('took long in earlier runs' in
                                 self.log.read_text(errors='replace'), run == 1)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([
        LargeProgram('test_first_draw_is_there'),
        LargeProgram('test_next_run_builds_it_at_the_start')])


if __name__ == '__main__':
    unittest.main()
