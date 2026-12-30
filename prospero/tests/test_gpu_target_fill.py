# SPDX-License-Identifier: MIT
"""A dispatch that fills all the memory of a render target.

RE3 clears what it is about to draw to that way. The host GPU may then change
the image it keeps instead of storing it first: memory, the bytes no pixel
reaches included, has to come out the same.
"""
import os
import random
import struct
import unittest
from array import array

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_late_signal as late
from prospero.tests import test_gpu_small_target as small

pkt3 = base.pkt3
SIDE = 200                                      # of 256: the last tiles have padding
WORDS = 65536
OFF = [0x100000, 0x140000]
COPIES = [0x180000, 0x1c0000]
KEYS, KEY_WORDS = [0x180000, 0x181000], 1024    # DCC
FILL, POINTERS, VALUES, SHARPS = 0x3a00, 0x12400, 0x12800, 0x12c00
# s[0:1]: a pointer to the pointer to the value; s[2:3]: the V#; s4 TGID_X
FILL_CS = [
    0xbfa00001, 0xd7460002, 0x04011204, 0xf4041a80, 0xfa000000, 0xbf8cc07f,
    0xf4000035, 0xfa000000, 0xbf8cc07f, 0x7e020200, 0xf4080201, 0xfa000000,
    0xbf8cc07f, 0xe0702000, 0x80420102, 0x8f6a8904, 0xd76d0000, 0x0401fe6a,
    0x00000100, 0xe0702000, 0x80420100, 0xbf810000]
# local_size 64, s[0:3] to s[4:7], s8 TGID_X: one dword a thread
COPY, COPY_CS = 0x3b00, [
    0x8f098608, 0x4a020009, 0xe0302000, 0x80000201, 0xe0702000, 0x80010201, 0xbf810000]


class TargetFill(small.SmallTarget):
    def target_state(self):
        return super().target_state() + pkt3(0x69, [0x3b0, (SIDE - 1) << 14 | (SIDE - 1)])

    def fill_cs(self, data, off, value, groups=WORDS // 512, first=0, records=WORDS):
        """`value` into groups * 512 dwords of the V# at dword `first`."""
        k = self.fills
        self.fills += 1
        at = self.va + off + first * 4
        self.qt.write_mem(self.pa + VALUES + k * 4, eng.pack([value]))
        self.qt.write_mem(self.pa + POINTERS + k * 8, eng.pack([self.va + VALUES + k * 4, 0]))
        self.qt.write_mem(self.pa + SHARPS + k * 16,
                          eng.pack([at & 0xffffffff, at >> 32 | 4 << 16, records, 0x14fac]))
        words = self.set_sh(0x2e07, 256, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + FILL) >> 8, 0)
        words += self.set_sh(0x2e13, 4 << 1 | 1 << 7)
        words += self.set_sh(0x2e40, self.va + POINTERS + k * 8, 0, self.va + SHARPS + k * 16, 0)
        end = first + min(groups * 512, records)
        data[first:end] = array('I', [value]) * (end - first)
        self.count += 1
        return words + pkt3(0x15, [groups, 1, 1, 0x8005]) + self.partial_flush()

    def paint_box(self, data, which, shader, texel, rng):
        x, y = rng.randrange(100), rng.randrange(100)
        box = x, y, x + rng.randrange(20, 100), y + rng.randrange(20, 100)
        self.paint(data[which], texel, *box)
        return (self.target(OFF[which]) + self.draw(shader, *box) + self.ps_partial_flush())

    def looked_at(self):
        """Where the guest may look: a large target stays on the host GPU until
        something on the GPU reads it, so the CP copies it."""
        if os.environ.get('PROSPERO_VK_LAZY_MIN') != '0':
            return [], OFF
        words = []
        for off, to in zip(OFF, COPIES):
            words += pkt3(0x50, [0, self.va + off, 0, self.va + to, 0, WORDS * 4])
        return words, COPIES

    def fills_(self):
        copy, places = self.looked_at()
        self.fills = 0
        self.qt.write_mem(self.pa + FILL, eng.pack(FILL_CS))
        rng = random.Random(5)
        data = [self.fill(off, WORDS, seed=30 + i) for i, off in enumerate(OFF)]
        red, green = (base.PS_RED, base.RED_TEXEL), (base.PS_GREEN, base.GREEN_TEXEL)
        out = []
        for n, value in enumerate((0, 0x11223344, 0, 0xffffffff, 0x80402010), 1):
            words = self.target_state()
            # drawn, filled, drawn on; the other one filled last
            words += self.paint_box(data, 0, *red, rng) + self.paint_box(data, 1, *red, rng)
            words += self.fill_cs(data[0], OFF[0], value)
            words += self.paint_box(data, 0, *green, rng)
            words += self.fill_cs(data[1], OFF[1], value ^ 0x01010101)
            words += copy + self.signal(late.FIRST_LABEL, n)
            self.submit_ib(words)
            self.seen(late.FIRST_LABEL, n)
            for off, want in zip(places, data):
                self.check(off, want)
            out.append([d.tobytes() for d in data])
            # the CPU's own dword stays when nothing fills it again
            at = rng.randrange(WORDS)
            data[0][at] = 0xcafe0000 + n
            self.qt.write_mem(self.pa + OFF[0] + at * 4, data[0][at].to_bytes(4, 'little'))
            words = self.target_state() + self.paint_box(data, 0, *red, rng)
            # twice, then less than all of it, more than it, and read by a dispatch
            words += self.fill_cs(data[0], OFF[0], n) + self.fill_cs(data[0], OFF[0], value)
            words += self.paint_box(data, 0, *red, rng)
            words += self.fill_cs(data[0], OFF[0], n * 3, groups=100)
            words += self.paint_box(data, 0, *green, rng)
            words += self.fill_cs(data[0], OFF[0], n * 5, records=WORDS - 700)
            words += self.paint_box(data, 1, *green, rng)
            words += self.fill_cs(data[1], OFF[1], n * 7)
            words += self.chain_words(data[1], [n * 0x10203], groups=500, off=OFF[1],
                                      records=WORDS)
            words += self.paint_box(data, 1, *red, rng)
            words += copy + self.signal(late.SECOND_LABEL, n)
            self.submit_ib(words)
            self.seen(late.SECOND_LABEL, n)
            for off, want in zip(places, data):
                self.check(off, want)
            out.append([d.tobytes() for d in data])
            # its image was the same as memory, and nothing is drawn to it
            words = self.fill_cs(data[1], OFF[1], n * 9)
            words += copy + self.signal(late.THIRD_LABEL, n)
            self.submit_ib(words)
            self.seen(late.THIRD_LABEL, n)
            self.check(places[1], data[1])
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def keyed(self, which):
        """A target with DCC keys."""
        return self.target(OFF[which]) + pkt3(0x69, [0x31c, 10 << 2 | 1 << 11 | 1 << 28]) + \
            pkt3(0x69, [0x325, (self.va + KEYS[which]) >> 8])

    def cleared(self):
        """Targets that a dispatch clears by filling their keys."""
        self.fills = 0
        self.qt.write_mem(self.pa + FILL, eng.pack(FILL_CS))
        rng = random.Random(7)
        shadow = array('I', bytes(4 * WORDS))
        for off in OFF:
            self.fill(off, WORDS, seed=off)
        for off in KEYS:
            self.qt.write_mem(self.pa + off, b'\xff' * KEY_WORDS * 4)
        out = []

        def box(shader):
            x, y = rng.randrange(100), rng.randrange(100)
            return self.draw(shader, x, y, x + rng.randrange(20, 100),
                             y + rng.randrange(20, 100)) + self.ps_partial_flush()
        # whole clears, "uncompressed", which leaves the pixels, and half of one
        for n, value in enumerate((0xffffffff, 0, 0x40404040, 0x80808080, 0xc0c0c0c0, 0, 0xc0c0c0c0), 1):
            words = self.target_state()
            for which in (0, 1):
                words += self.keyed(which) + box(base.PS_RED)
            words += self.fill_cs(shadow, KEYS[0], value, groups=2, records=KEY_WORDS)
            if n & 1:
                words += self.keyed(0) + box(base.PS_GREEN)
            words += self.fill_cs(shadow, KEYS[1], value, groups=1, first=64,
                                  records=512)
            words += self.keyed(1) + box(base.PS_GREEN)
            self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
            self.seen(late.FIRST_LABEL, n)
            out.append([self.decoded(self.qt.read_mem(self.pa + off, WORDS * 4),
                                     self.qt.read_mem(self.pa + keys, KEY_WORDS * 4))
                        for off, keys in zip(OFF, KEYS)])
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    @staticmethod
    def decoded(raw, keys):
        """What the console sees: a cleared block is its value, whatever is under it."""
        raw = bytearray(raw)
        for block, key in enumerate(keys[:len(raw) // 256]):
            if key != 0xff:
                texel = (b'\xff' if key & 0x80 else b'\0') * 3 + (b'\xff' if key & 0x40 else b'\0')
                raw[block * 256:block * 256 + 256] = texel * 64
        return bytes(raw)

    def depth_draw(self, zfmt, scale, x, z):
        """A triangle where it is nearer than what is there."""
        base_z = (self.va + OFF[0]) >> 8
        words = pkt3(0x76, [0x48, (self.va + base.VS) >> 8, 0, 0, 0])
        words += pkt3(0x79, [0x242, 4]) + pkt3(0x69, [0x8e, 0, 0])      # no colour
        words += pkt3(0x69, [0x0c, 0, SIDE << 16 | SIDE]) + pkt3(0x69, [0x1b3, 0x300, 0x300])
        words += pkt3(0x69, [0x007, (SIDE - 1) << 16 | (SIDE - 1)])
        words += pkt3(0x69, [0x010, zfmt | 24 << 4, 0, base_z, 0, base_z, 0])
        words += pkt3(0x69, [0x200, 1 << 1 | 1 << 4 | 1 << 2]) + pkt3(0x69, [0x204, 1 << 19])
        words += pkt3(0x69, [0x10f, *struct.unpack('<6I', struct.pack(
            '<6f', scale, x, scale, x, 0, z))])
        return words + pkt3(0x2d, [3, 2]) + pkt3(0x46, [0x410])

    def depths(self):
        self.fills = 0
        self.qt.write_mem(self.pa + FILL, eng.pack(FILL_CS))
        out = []
        n = 0
        for zfmt, dwords, values in ((3, WORDS, (0x3f000000, 0x3f800000, 0x40000000, 0)),
                                     (1, WORDS // 2, (0x80808080, 0xffffffff, 0x3f003e00))):
            raw = (array('I', struct.pack('<f', 1.0) * dwords) if zfmt == 3 else
                   array('I', [0xffffffff] * dwords))
            self.qt.write_mem(self.pa + OFF[0], raw.tobytes())
            for value in values:
                n += 1
                words = self.depth_draw(zfmt, 40.3, 50.1, 0.3)
                words += self.fill_cs(raw, OFF[0], value, groups=dwords // 512)
                self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
                self.seen(late.FIRST_LABEL, n)
                self.check(OFF[0], raw)
                words = self.fill_cs(raw, OFF[0], value, groups=dwords // 512)
                words += self.depth_draw(zfmt, 30.7, 90.1, 0.2)
                self.submit_ib(words + self.signal(late.SECOND_LABEL, n))
                self.seen(late.SECOND_LABEL, n)
                got = self.qt.read_mem(self.pa + OFF[0], dwords * 4)
                if value not in (0, 0x40000000):
                    self.assertNotEqual(got, raw.tobytes(), hex(value))
                out.append(got)
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def copy_cs(self, src, to, dwords):
        user = []
        for off in (src, to):
            at = self.va + off
            user += [at & 0xffffffff, at >> 32 | 4 << 16, dwords, 0x14fac]
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + COPY) >> 8, 0)
        words += self.set_sh(0x2e13, len(user) << 1 | 1 << 7)
        words += self.set_sh(0x2e40, *user)
        self.count += 1
        return words + pkt3(0x15, [dwords // 64, 1, 1, 0x8005]) + self.partial_flush()

    def plain(self):
        """Memory that is no target, filled between dispatches that read it."""
        self.fills = 0
        self.qt.write_mem(self.pa + FILL, eng.pack(FILL_CS))
        self.qt.write_mem(self.pa + COPY, eng.pack(COPY_CS))
        out = []
        for n in range(1, 9):
            size = WORDS if n & 1 else 4096     # 4096: 16 KiB, not kept for its size
            data = [self.fill(off, size, seed=n * 10 + i) for i, off in enumerate(OFF)]
            a, b = 0x01010101 * n, 0xf0000000 + n
            # alone, then under a read, then over what a dispatch left, then half of it
            words = self.fill_cs(data[0], OFF[0], a, groups=size // 512)
            words += self.copy_cs(OFF[0], COPIES[0], size)
            words += self.fill_cs(data[0], OFF[0], b, groups=size // 512)
            words += self.copy_cs(OFF[0], COPIES[1], size)
            words += self.copy_cs(OFF[1], OFF[0], size)
            words += self.fill_cs(data[1], OFF[0], n, groups=size // 1024)
            self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
            self.seen(late.FIRST_LABEL, n)
            self.check(COPIES[0], array('I', [a]) * size)
            self.check(COPIES[1], array('I', [b]) * size)
            self.check(OFF[0], data[1])
            # again: some of it is what is there, and the CPU's own dword goes
            self.qt.write_mem(self.pa + OFF[0] + 4 * n, b'\xa5' * 4)
            words = self.fill_cs(data[1], OFF[0], n, groups=size // 512)
            self.submit_ib(words + self.signal(late.SECOND_LABEL, n))
            self.seen(late.SECOND_LABEL, n)
            self.check(OFF[0], data[1])
            out.append(data[1].tobytes())
        self.healthy()
        return out

    def run_as(self, method, **env):
        case = self

        class Case(TargetFill):
            pass
        keep, late.LateSignal = late.LateSignal, Case
        try:
            return super(small.SmallTarget, case).run_as(method, **env)
        finally:
            late.LateSignal = keep

    @staticmethod
    def stores(marks):
        return marks.get('rt-writeback', 0) + marks.get('guest-store', 0)

    def test_fill(self):
        vulkan = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'
        for least in ('0', None):               # as a large target, and as a small one
            env = {} if least is None else {'PROSPERO_VK_LAZY_MIN': least}
            kept, marks = self.run_as('fills_', **env)
            stored, before = self.run_as('fills_', PROSPERO_VK_RT_FILL='0',
                                         PROSPERO_VK_FILL_NOW='0', **env)
            self.assertEqual(kept, stored)
            by_cpu, _ = self.run_as('fills_', PROSPERO_VK_GUEST='0', **env)
            self.assertEqual(kept, by_cpu)
            if vulkan:
                self.assertNotIn('target-fill', before)
                self.assertGreaterEqual(marks.get('target-fill', 0), 20, marks)
                self.assertLess(self.stores(marks), self.stores(before))

    def test_cleared(self):
        kept, marks = self.run_as('cleared')
        stored, before = self.run_as('cleared', PROSPERO_VK_RT_FILL='0', PROSPERO_VK_FILL_NOW='0')
        # which had the old keys compared while the host GPU wrote the new ones
        by_cpu, _ = self.run_as('cleared', PROSPERO_VK_RT_FILL='0', PROSPERO_VK_GUEST='0',
                                PROSPERO_VK_FILL_NOW='0')
        now, _ = self.run_as('cleared', PROSPERO_VK_RT_FILL='0')
        # and with each draw stored at once: new keys of some blocks, written
        # over a target not yet stored, took the drawing off all the others
        at_once, _ = self.run_as('cleared', PROSPERO_VK_RT_FILL='0', PROSPERO_VK_GUEST='0',
                                 PROSPERO_VK_RT_CACHE='0', PROSPERO_VK_FILL_NOW='0')
        for other in (kept, stored, at_once, now):
            self.assertEqual(len(other), len(by_cpu))
            for n, (a, b) in enumerate(zip(other, by_cpu)):
                for which in (0, 1):
                    self.assertTrue(a[which] == b[which], (n, which, other is kept))
        self.assertGreater(len({a[0] for a in kept}), 4)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('target-cleared', before)
            self.assertGreaterEqual(marks.get('target-cleared', 0), 5, marks)
            # and then it is filled there, not read
            self.assertGreaterEqual(marks.get('guest-clear', 0), 3, marks)
            # and it stores those with cleared blocks, keys and all
            self.assertGreaterEqual(marks.get('guest-keys', 0), 5, marks)

    def test_depth(self):
        kept, marks = self.run_as('depths')
        stored, before = self.run_as('depths', PROSPERO_VK_RT_FILL='0', PROSPERO_VK_FILL_NOW='0')
        self.assertEqual(len(kept), len(stored))
        for n, (a, b) in enumerate(zip(kept, stored)):
            self.assertTrue(a == b, n)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('target-fill', before)
            self.assertGreaterEqual(marks.get('target-fill', 0), 5, marks)

    def test_plain(self):
        now, marks = self.run_as('plain')
        queued, before = self.run_as('plain', PROSPERO_VK_FILL_NOW='0')
        self.assertEqual(now, queued)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('fill-now', before)
            self.assertGreaterEqual(marks.get('fill-now', 0), 16, marks)
            # not under a read, nor over what is still on its way
            self.assertLess(marks['fill-now'], 32, marks)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([TargetFill('test_fill'), TargetFill('test_cleared'),
                               TargetFill('test_depth'), TargetFill('test_plain')])


if __name__ == '__main__':
    unittest.main()
