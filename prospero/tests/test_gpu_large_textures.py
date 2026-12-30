# SPDX-License-Identifier: MIT
"""A draw with six 4096x4096 BC1 textures, on both backends.

RE3's materials bind this many. The host must neither count a compressed texel
as 16 bytes nor stage all of them at once: when it could not, one such draw ran
in software for four seconds and the console gave up on the GPU. The guest
memory of the large levels is not mapped; the shader reads a small one.
"""
import re
import unittest
from unittest import mock

from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_image_sample as ims

TABLE = 0x5a000
SELECTS = (4, 5, 6, 0, 1, 7)                # what each texture's X returns
LEVEL = 5                                   # 32x32 blocks: the tail's second


def descriptors():
    out = []
    for select in SELECTS:
        t = ims.tsharp(0x40000000 + ims.BLOCKS, 4096, 4096, 9, 13, 1, 9, 169)
        out += t[:3] + [(t[3] & ~7) | select] + t[4:]
    return out


def shader(*_):
    words = [0xbe94047e, 0xbefe0a7e,        # s[20:21] = exec; whole quads
             0xbe9803ff, 0x40000000 + TABLE, 0xbe9903ff, 0,
             0xbe9a03ff, 32 * len(SELECTS), 0xbe9b03ff, 0x01040fac]
    for i in range(len(SELECTS)):           # s_buffer_load_dwordx8 s[32 + 8i], s[24:27]
        words += [0xf42c000c | (32 + 8 * i) << 6, 0xfa000000 | 32 * i]
    for i, spec in enumerate((ims.U, ims.W, float(LEVEL))):
        words += ims.component(8 + i, spec)
    for i, reg in enumerate((4, 5, 6, 20, 7, 21)):      # image_sample_l, X only
        words += [0xf0000000 | 0x24 << 18 | 1 << 8 | 1 << 3,
                  8 | reg << 8 | (8 + 2 * i) << 16 | 2 << 21]
    return words + [0xbf8c3f70, 0xbefe0414, 0xf800080f, 0x07060504, 0xbf810000]


class LargeSoftware(ims.SampleSoftware):
    def test_forms(self):
        cases = {'large': ims.case(0x24, [])}
        # Levels 4 (64x64 blocks) to 11, all in the tail
        tail = ims.tiled_chain(64, 8, 1, 8, 0, ims.bc1)
        table = {'table': (TABLE, eng.pack(descriptors()), 9, 1, 1, 1, 1),
                 'tail': (ims.BLOCKS, tail, 9, 1, 1, 1, 1)}
        with mock.patch.object(ims, 'program', shader), \
                mock.patch.object(ims, 'CASES', cases), mock.patch.dict(ims.TEXTURES, table):
            images = self.run_cases()

        got = images['large']
        for y in range(ims.SIZE):
            for x in range(ims.SIZE):
                r, g, b = ims.rgb565(LEVEL - 4, (4 * x + 2) % 128 // 4, (4 * y + 2) % 128 // 4, 0)
                want = b * 255 / 31, g * 255 / 63, r * 255 / 31, 255
                pixel = got[(y * ims.SIZE + x) * 4:][:4]
                # Decoders round a 5-bit channel differently
                self.assertLess(max(abs(a - b) for a, b in zip(pixel, want)), 1, (x, y, pixel, want))
        self.assertEqual(re.findall(r'runs in software: (.*)',
                                    self.log.read_text(errors='replace')), [])


class LargeVulkan(LargeSoftware):
    backend = 'vulkan'

    def test_forms(self):
        super().test_forms()
        self.assertEqual(self.state()['cp']['backend'], 'vulkan')


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([LargeSoftware('test_forms'), LargeVulkan('test_forms')])


if __name__ == '__main__':
    unittest.main()
