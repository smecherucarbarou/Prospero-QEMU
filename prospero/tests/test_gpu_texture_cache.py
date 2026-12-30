# SPDX-License-Identifier: MIT
"""A frame that binds many textures uploads each of them once.

The host copies of textures were kept in 128 slots. A scene of RE3 binds a few
more in turn, so each was dropped just before its next use: 110 uploads of
unchanged textures a frame, each after waiting for the host GPU (run 468).
"""
import os
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_image_store as store

TEXTURES, ROUNDS, STEP = 150, 2, 0x10000     # the ring holds 341
SIZE = int(os.environ.get('PROSPERO_TEXTURE_CACHE_SIZE', 64))


@unittest.skipUnless(store.VULKAN, 'the cache of the Vulkan backend')
class TextureCache(store.CsImageStore):
    def test_many(self):
        for i in range(1, 28):
            self.qt.writeq(0x1002000 + i * 8, self.pa + (i << 21) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (self.va >> 12) + 512 * 28 - 1)
        data = os.urandom(TEXTURES * STEP + 4 * SIZE * SIZE)
        self.qt.write_mem(self.pa + store.B, data)
        dst = self.image(store.A, 64, 64)
        want = []
        for rnd in range(ROUNDS):
            for i in range(TEXTURES):
                self.run_copy(dst, self.image(store.B + i * STEP, SIZE, SIZE), 64, 64)
                if SIZE == 64 and i % 10 == 0:
                    at = i * STEP
                    self.assertEqual(self.qt.read_mem(self.pa + store.A, 0x4000),
                                     data[at:at + 0x4000], (rnd, i))
            if rnd == 0:            # one that changed is read again
                new = os.urandom(64)
                self.qt.write_mem(self.pa + store.B + 20 * STEP, new)
                data = data[:20 * STEP] + new + data[20 * STEP + 64:]
        self.healthy()
        self.uploads = TEXTURES + 1


def load_tests(loader, _tests, _pattern):
    return unittest.TestSuite([Traced('test_uploads'), Traced('test_little_memory'),
                               NoMemoryLeft('test_many')])


@unittest.skipUnless(store.VULKAN, 'the cache of the Vulkan backend')
class Traced(unittest.TestCase):
    def run_traced(self, **env):
        """Run test_many; its uploads and the fields of the trace's lines."""
        with tempfile.TemporaryDirectory() as tmp:
            trace = os.path.join(tmp, 'trace.txt')
            with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=trace,
                            PROSPERO_GPU_FRAME_FLUSH='1', **env):
                test = TextureCache('test_many')
                test.setUp()
                try:
                    test.test_many()
                finally:
                    test.tearDown()
                    test.doCleanups()
            with open(trace) as f:
                return test.uploads, [line.split() for line in f]

    @staticmethod
    def named(lines, name):
        return [p for p in lines if len(p) == 13 and p[4] != 'E' and p[8] == name]

    def test_uploads(self):
        uploads, lines = self.run_traced()
        n = len(self.named(lines, 'tex-upload'))
        self.assertGreaterEqual(n, TEXTURES // 2)
        self.assertLessEqual(n, uploads)
        self.assertFalse(self.named(lines, 'vram-trim'))

    def test_little_memory(self):
        """Textures go before the device's memory is full, not when it is refused."""
        _, lines = self.run_traced(PROSPERO_VK_VRAM_MB='8')
        trims = self.named(lines, 'vram-trim')
        self.assertTrue(trims)
        for p in trims:                 # bytes of the textures before and after
            self.assertLess(int(p[11]), int(p[10]))


@unittest.skipUnless(store.VULKAN, 'the cache of the Vulkan backend')
class NoMemoryLeft(TextureCache):
    """The host refuses memory while textures hold more than 1 MiB: they make room.

    The cache had grown until a 4K target found no memory. That draw then ran
    in software for 48 s and the guest reset its GPU (run 469).
    """

    def setUp(self):
        with patch.dict(os.environ, PROSPERO_VK_TEXTURES_MB='1'):
            super().setUp()

    def test_many(self):
        super().test_many()
        log = self.log.read_text(errors='replace')
        self.assertIn('of cached textures made room', log)
        self.assertNotIn('no host GPU memory', log)
        self.assertNotIn('runs in software', log)


if __name__ == '__main__':
    unittest.main()
