# SPDX-License-Identifier: MIT
"""The host driver's pipeline cache survives the run, in PROSPERO_VK_WARM.

A file that is damaged, of another format or of another device is ignored and
replaced; the run goes on as without one.
"""
import os
import struct
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

from prospero.tests import test_gpu_cs_buffers as base

VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'
NAME = 'host-cache.bin'
HEAD = struct.Struct('<4sIII')          # magic, format version, bytes, crc32
MAGIC, VERSION = b'PVPC', 1


class Dispatch(base.CsBuffers):
    """One compute dispatch: the host has one pipeline to build."""

    def work(self):
        self.fill(base.BUF)
        self.fenced(self.dispatch(1))
        self.healthy()


def packed(blob, magic=MAGIC, version=VERSION):
    return HEAD.pack(magic, version, len(blob), zlib.crc32(blob)) + blob


@unittest.skipUnless(VULKAN, 'the software renderer has no pipelines')
class TestGpuPipelineCache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.file = self.dir / NAME

    def emulate(self, **env):
        with patch.dict(os.environ, PROSPERO_VK_WARM=str(self.dir), **env):
            test = Dispatch('setUp')
            test.setUp()
            try:
                test.work()
                return test.log.read_text(errors='replace')
            finally:
                test.tearDown()
                test.doCleanups()

    def blob(self):
        """The driver's data from a file that must be whole."""
        data = self.file.read_bytes()
        magic, version, size, crc = HEAD.unpack_from(data)
        blob = data[HEAD.size:]
        self.assertEqual((magic, version, size, crc), (MAGIC, VERSION, len(blob), zlib.crc32(blob)))
        # VkPipelineCacheHeaderVersionOne: size, version, vendor, device, UUID
        length, one = struct.unpack_from('<II', blob)
        self.assertEqual((length, one), (32, 1))
        return blob

    def test_written_and_read_back(self):
        log = self.emulate()
        self.assertIn('host pipeline cache saved', log)
        self.assertNotIn('pipeline cache: ', log)
        blob = self.blob()
        log = self.emulate()
        self.assertIn('host pipeline cache: %d bytes from disk' % len(blob), log)
        self.assertNotIn('ignored', log)
        self.blob()
        # the temporary file of the atomic replace does not stay
        self.assertEqual([p.name for p in self.dir.iterdir() if p.name.startswith(NAME)], [NAME])

    def test_bad_files_are_ignored(self):
        self.emulate()
        blob = self.blob()
        other_device = blob[:16] + bytes(b ^ 0xff for b in blob[16:32]) + blob[32:]
        other_vendor = blob[:8] + struct.pack('<I', 0xdead) + blob[12:]
        flipped = bytearray(packed(blob))
        flipped[-1] ^= 1
        cases = {
            'cut short': packed(blob)[:-7],
            'a flipped bit': bytes(flipped),
            'noise': os.urandom(4096),
            'empty': b'',
            'another magic': packed(blob, magic=b'NOPE'),
            'another format version': packed(blob, version=VERSION + 1),
            'another cache UUID': packed(other_device),
            'another vendor': packed(other_vendor),
        }
        for case, data in cases.items():
            with self.subTest(case):
                self.file.write_bytes(data)
                log = self.emulate()
                self.assertIn('host pipeline cache on disk ignored', log, case)
                self.assertNotIn('bytes from disk', log, case)
                self.blob()             # replaced by a good one

    def test_cold_leaves_the_disk_alone(self):
        self.emulate(PROSPERO_VK_COLD='1')
        self.assertFalse(self.file.exists())


def load_tests(_loader, _tests, _pattern):
    suite = unittest.TestSuite()
    for name in ('test_written_and_read_back', 'test_bad_files_are_ignored',
                 'test_cold_leaves_the_disk_alone'):
        suite.addTest(TestGpuPipelineCache(name))
    return suite
