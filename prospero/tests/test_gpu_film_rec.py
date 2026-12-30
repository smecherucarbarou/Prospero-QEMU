# SPDX-License-Identifier: MIT
"""Live QEMU check of gpu_film_rec.c: the file holds what the dispatches read."""
import os
from pathlib import Path
import struct
import tempfile
import time
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_buffers as csb
from prospero.tests import test_gpu_engine as eng

PAGE = 4096


def code_hash(code):
    h = 0xcbf29ce484222325
    for w in struct.unpack('<256I', code.ljust(1024, b'\0')[:1024]):
        h = ((h ^ w) * 0x100000001b3) & (1 << 64) - 1
    return h


def records(path):
    data, at = path.read_bytes(), 0
    while at < len(data):
        tag, n = struct.unpack_from('<4sI', data, at)
        yield tag.decode(), data[at + 8:at + 8 + n]
        at += 8 + n


class TestFilmRecorder(csb.CsBuffers):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        window = bytearray(1024)            # COPY_CODE and what follows it
        code = eng.pack(csb.COPY_SHADER)
        window[:len(code)] = code
        with patch.dict(os.environ, PROSPERO_FILM_RECORD=self.dir.name,
                        PROSPERO_FILM_FIRST='%x' % code_hash(bytes(window))):
            super().setUp()

    def copy(self, first=0, groups=16):
        self.count += 1
        def vsharp(off):
            base = self.va + off
            return [base & 0xffffffff, (base >> 32) | (4 << 16), 65536, 0x14fac]
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + csb.COPY_CODE) >> 8, 0)
        words += self.set_sh(0x2e13, (9 << 1) | (1 << 7))
        words += self.set_sh(0x2e40, *vsharp(csb.BUF), *vsharp(csb.BUF2), first)
        return words + pkt3(0x15, [groups, 1, 1, 0x8005])

    def test_two_pictures(self):
        data = self.fill(csb.BUF, 65536)
        Path(self.dir.name, 'go').write_text('2')
        time.sleep(.3)
        seen = []
        for k in range(3):
            if k:                            # the CPU changes one page of the source
                data[2048] = k
                self.qt.write_mem(self.pa + csb.BUF + 8192, data[2048:2049].tobytes())
            seen.append(data[:].tobytes())
            self.fenced(self.copy() + self.partial_flush() +
                        self.dispatch(7, first=0, groups=16, off=csb.BUF2))
        self.healthy()
        log = self.log.read_text(errors='replace')
        self.assertIn('prospero-film: done, 2 pictures', log)
        self.wait_for(lambda: "prospero-film: the file is written" in
                      self.log.read_text(errors="replace"))
        file, = Path(self.dir.name).glob('*.film')
        memory, picture, sources, dispatches = {}, None, [], []
        src = self.va + csb.BUF
        for tag, body in records(file):
            if tag == 'PIC0':
                picture, = struct.unpack('<I', body)
            elif tag == 'MEM0':
                va, = struct.unpack_from('<Q', body)
                for i in range(8, len(body), PAGE):
                    memory[va + i - 8] = body[i:i + PAGE]
            elif tag == 'DSP0':
                pgm, = struct.unpack_from('<Q', body)
                dispatches.append((picture, pgm - self.va))
                if pgm - self.va == csb.COPY_CODE:
                    sources.append(b''.join(memory[src + i] for i in range(0, 65536 * 4, PAGE)))
        self.assertEqual(dispatches, [(0, csb.COPY_CODE), (0, csb.CODE),
                                      (1, csb.COPY_CODE), (1, csb.CODE)])
        self.assertEqual(sources, seen[:2])
        dst = self.va + csb.BUF2             # what both dispatches of picture 1 left
        want = b''.join(struct.pack('<I', (v + 7) & 0xffffffff)
                        for v in struct.unpack('<1024I', seen[1][:PAGE]))
        self.assertEqual(memory[dst], want)

    def test_listed_programs(self):
        """Of two programs only the one that is asked for, without packets."""
        data = self.fill(csb.BUF, 65536)
        Path(self.dir.name, 'go').write_text('1 0 %x\n' % (self.va + csb.COPY_CODE))
        time.sleep(.3)
        for _ in range(3):
            self.fenced(self.copy() + self.partial_flush() +
                        self.dispatch(7, first=0, groups=16, off=csb.BUF2))
        self.healthy()
        self.wait_for(lambda: "prospero-film: the file is written" in
                      self.log.read_text(errors="replace"))
        file, = Path(self.dir.name).glob('*.film')
        tags, pgms, first = [], [], {}
        for tag, body in records(file):
            tags.append(tag)
            if tag == 'DSP0':
                pgms.append(struct.unpack_from('<Q', body)[0] - self.va)
            elif tag == 'MEM0':
                va, = struct.unpack_from('<Q', body)
                for i in range(8, len(body), PAGE):
                    first.setdefault(va + i - 8, body[i:i + PAGE])
        self.assertEqual(pgms, [csb.COPY_CODE])
        self.assertNotIn('PKT0', tags)
        self.assertEqual(tags[-1], 'END0')
        self.assertEqual(first[self.va + csb.BUF], data[:].tobytes()[:PAGE])
        keep = os.environ.get('FILM_KEEP')
        if keep:
            Path(keep).write_bytes(file.read_bytes())


pkt3 = csb.pkt3


def load_tests(loader, tests, pattern):
    return unittest.TestSuite([TestFilmRecorder("test_two_pictures"),
                               TestFilmRecorder("test_listed_programs")])


if __name__ == '__main__':
    unittest.main()
