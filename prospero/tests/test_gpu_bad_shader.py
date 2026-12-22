# SPDX-License-Identifier: MIT
"""Long programs draw; a draw whose shader can't be decoded is skipped.

Home draws with a program of 8450 dwords, over the old limit of 8192. The
queue stopped at it, so the guest reset the GPU and the whole shell was lost
(runs 277-279).
"""
import unittest
import unittest.mock

from prospero.tests import test_gpu_computed_descriptor as cd

NOP = 0xbf800000
UNKNOWN = [0xe5400200, 2]


class BadShaderSoftware(cd.Base):
    def test_bad_shader(self):
        size = cd.SIZE * cd.SIZE
        with unittest.mock.patch.object(cd, 'VS', UNKNOWN * 32):
            self.assertEqual(self.draw(2), cd.OLD * size)   # fence written
        self.assertEqual(self.state()['cp']['blocked_queues'], 0)
        self.assertEqual(self.draw(2), cd.RED * size)


class BadShaderVulkan(BadShaderSoftware):
    backend = 'vulkan'


class LongShaderSoftware(cd.Base):
    vs_at = 0x20000

    def test_long_shader(self):
        with unittest.mock.patch.object(cd, 'VS', [NOP] * 9000 + cd.VS):
            self.assertEqual(self.draw(2), cd.RED * cd.SIZE * cd.SIZE)


class LongShaderVulkan(LongShaderSoftware):
    backend = 'vulkan'

    def test_long_shader(self):
        super().test_long_shader()
        self.assertEqual(self.software_runs(), [])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([BadShaderSoftware('test_bad_shader'),
                               BadShaderVulkan('test_bad_shader'),
                               LongShaderSoftware('test_long_shader'),
                               LongShaderVulkan('test_long_shader')])


if __name__ == '__main__':
    unittest.main()
