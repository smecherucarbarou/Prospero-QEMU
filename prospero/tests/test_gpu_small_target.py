# SPDX-License-Identifier: MIT
"""Small render targets that stay on the host GPU until the next signal.

A chain of them, each drawn from the one before, as the bloom of RE3. What the
guest CPU finds in memory once it has seen a label is as if each had been
stored at once.
"""
import os
import random
import unittest
from array import array

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_image_sample as img
from prospero.tests import test_gpu_late_signal as late

pkt3 = base.pkt3
SIZE, WORDS = 256, 65536                        # 4 bytes, SW_64KB_R_X
CHAIN = [0x100000, 0x140000, 0x180000, 0x1c0000]
COPY = 0x3800
ROUNDS = 4
# the pixel of the image at s[0:7], with its bytes 1 and 2 exchanged
COPY_PS = [0x7e000f00, 0x7e020f01, 0xf0000f08, 0x00000400,
           0xf800080f, 0x07040605, 0xbf810000]


class SmallTarget(late.LateSignal):
    def target(self, off):
        return pkt3(0x69, [0x318, (self.va + off) >> 8])

    def texel_places(self):
        order = base.untile_sw27(array('I', range(WORDS)).tobytes(), SIZE, SIZE, SIZE)
        return array('I', order)

    def copy(self, data, dst, src, box):
        """Target `dst` from `src` within the box."""
        x0, y0, x1, y1 = box
        t = img.tsharp(self.va + CHAIN[src], SIZE, SIZE)
        t[3] = t[3] & ~(0x1f << 20) | 27 << 20
        words = self.target(CHAIN[dst])
        words += pkt3(0x69, [0x0c, y0 << 16 | x0, y1 << 16 | x1])
        words += pkt3(0x76, [8, (self.va + COPY) >> 8, 0, 0, 8 << 1, *t])
        for y in range(y0, y1):
            for x in range(x0, x1):
                at = self.places[y * SIZE + x]
                v = data[src][at]
                data[dst][at] = v & 0xff0000ff | (v & 0xff00) << 8 | (v & 0xff0000) >> 8
        self.draws += 1
        return words + pkt3(0x2d, [3, 2]) + self.ps_partial_flush()

    def plain(self, data, dst, shader, texel, box):
        self.paint(data[dst], texel, *box)
        return self.target(CHAIN[dst]) + self.draw(shader, *box) + self.ps_partial_flush()

    def chain(self):
        self.warm()
        rng = random.Random(11)
        self.places = self.texel_places()
        self.qt.write_mem(self.pa + COPY, eng.pack(COPY_PS))
        data = [self.fill(off, WORDS, seed=20 + i) for i, off in enumerate(CHAIN)]
        heavy = self.fill(base.BUF)
        out = []

        def box():
            x, y = rng.randrange(100), rng.randrange(100)
            return x, y, x + rng.randrange(40, 150), y + rng.randrange(40, 120)
        for n in range(1, ROUNDS + 1):
            words = self.target_state() + pkt3(0x69, [0x1b3, 0x300, 0x300])
            words += self.heavy(heavy, range(n, n + 4))
            words += self.plain(data, 0, base.PS_RED, base.RED_TEXEL, box())
            for k in (1, 2, 3):
                words += self.copy(data, k, k - 1, box())
            words += self.signal(late.FIRST_LABEL, n, irq=2)
            first = [d[:] for d in data]
            # read again, and drawn to again, while its copy is on its way
            words += self.copy(data, 1, 3, box())
            words += self.plain(data, 3, base.PS_GREEN, base.GREEN_TEXEL, box())
            words += self.heavy(heavy, [n + 9])
            # a dispatch over one of them, then a draw over that
            words += self.chain_words(data[2], [n * 0x10203], groups=500, off=CHAIN[2],
                                      records=WORDS)
            words += self.copy(data, 0, 2, box())
            words += self.plain(data, 2, base.PS_RED, base.RED_TEXEL, box())
            words += self.signal(late.SECOND_LABEL, n)
            self.submit_ib(words)
            self.seen(late.FIRST_LABEL, n)
            for i, off in enumerate(CHAIN):
                # later draws may have been stored too, never less than the label says
                got = array('I', self.qt.read_mem(self.pa + off, WORDS * 4))
                known = [first[i], data[i]] + ([self.between] if i == 2 else [])
                less = [at for at, v in enumerate(got) if all(v != k[at] for k in known)]
                self.assertEqual(less[:4], [], (n, i, len(less)))
            self.seen(late.SECOND_LABEL, n)
            for off, want in zip(CHAIN, data):
                self.check(off, want)
            # what the CPU writes into them stays
            for i, off in enumerate(CHAIN):
                at = rng.randrange(WORDS)
                data[i][at] = 0xcafe0000 + n
                self.qt.write_mem(self.pa + off + at * 4, data[i][at].to_bytes(4, 'little'))
            out.append([d.tobytes() for d in data])
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def chain_words(self, data, *args, **kw):
        words = super().chain_words(data, *args, **kw)
        self.between = data[:]
        return words

    def run_as(self, method, **env):
        case = self

        class Case(SmallTarget):
            pass
        keep, late.LateSignal = late.LateSignal, Case
        try:
            return super(SmallTarget, case).run_as(method, **env)
        finally:
            late.LateSignal = keep

    def test_chain(self):
        small, _ = self.run_as('chain')
        at_once, _ = self.run_as('chain', PROSPERO_VK_RT_SMALL='0')
        self.assertEqual(small, at_once)
        waited, _ = self.run_as('chain', PROSPERO_GPU_LATE_SIGNAL='0')
        self.assertEqual(small, waited)
        by_cpu, spans = self.run_as('chain', PROSPERO_VK_GUEST='0')
        self.assertEqual(small, by_cpu)
        _, before = self.run_as('chain', PROSPERO_VK_RT_SMALL='0', PROSPERO_VK_GUEST='0')
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertLess(spans.get('rt-writeback', 0) * 3, before['rt-writeback'])


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([SmallTarget('test_chain')])


if __name__ == '__main__':
    unittest.main()
