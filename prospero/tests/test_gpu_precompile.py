# SPDX-License-Identifier: MIT
"""Vulkan warmup must still compare the fetched program and options."""
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_image_store as image


class Precompile(image.CsImageStore):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        opts = bytearray(176)
        x = 4 if self._testMethodName == 'test_wrong_options' else 8
        struct.pack_into('<5I', opts, 0, 0, x, 8, 1, 0x9a0)
        struct.pack_into('<I', opts, 172, 6)
        code = list(image.COPY)
        if self._testMethodName == 'test_wrong_code':
            code.insert(0, 0xbf800000)  # s_nop
        data = opts + struct.pack(f'<{len(code)}I', *code)
        h = 14695981039346656037
        for b in data:
            h = ((h ^ b) * 1099511628211) & 0xffffffffffffffff
        root = Path(temp.name)
        (root / f'{h:016x}.rdna').write_bytes(data)
        (root / '0000000000000000.rdna').write_bytes(data[:-4])
        with patch.dict(os.environ, PROSPERO_GPU_BACKEND='vulkan',
                        PROSPERO_VK_PRECOMPILE=temp.name, PROSPERO_VK_WARM=''):
            super().setUp()

    def check_reuse(self, expected):
        self.test_copy()
        log = self.log.read_text(errors='replace')
        self.assertIn('precompile tried=2 queued=1', log)
        self.assertEqual('precompiled CS hit vmid=2' in log, expected)
        self.assertNotIn('runs in software', log)

    def test_exact(self):
        self.check_reuse(True)

    def test_wrong_options(self):
        self.check_reuse(False)

    def test_wrong_code(self):
        self.check_reuse(False)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(Precompile(name) for name in
                              ('test_exact', 'test_wrong_options', 'test_wrong_code'))
