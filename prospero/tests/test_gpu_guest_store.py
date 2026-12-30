# SPDX-License-Identifier: MIT
"""Targets the host GPU loads from and puts into guest memory by itself.

Guest RAM is shared with it, so no CPU tiles or copies them. Elements of every
size, images that end inside a tile, memory in scattered pages, and a CPU that
writes and reads in between: the bytes are those the CPU would have stored.
"""
import os
import random
import struct
import time
import unittest
from array import array

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_late_signal as late
from prospero.tests import test_gpu_small_target as small

pkt3 = base.pkt3
TARGET, SPAN = 0x100000, 0x100000
# CB_COLOR0_INFO.FORMAT, NUMBER_TYPE, bytes; SW_64KB_R_X
FORMATS = [(1, 0, 1), (3, 0, 2), (2, 7, 2), (10, 0, 4), (12, 7, 8), (14, 7, 16)]
SIZES = [(200, 170), (256, 256), (129, 65), (37, 255)]
KEYS, KEY_BYTES = 0x180000, 0x1000               # DCC, in the same span
# Typed buffers: format, bytes. The host GPU packs those of the first row.
TYPED = [(f, 1) for f in (1, 5, 6)] + [(f, 2) for f in (7, 11, 12, 13, 14, 18, 19)] + \
        [(f, 4) for f in (20, 21, 22, 23, 27, 28, 29, 44, 48, 49, 50, 54, 55, 56, 60, 61)] + \
        [(f, 8) for f in (62, 63, 64, 65, 69, 70, 71)] + [(f, 16) for f in (75, 76, 77)]
PACKED_BY_CPU = [(2, 1), (24, 4), (57, 4), (43, 4), (72, 12)]
TYPED_CODE, TYPED_FROM, TYPED_TO = 0x10800, 0x20000, 0x100ff0
# local_size 64; s0-s3 source V#, s4-s7 destination V#, s8 TGID_X
TYPED_COPY = [0x8f098608,                       # s_lshl_b32 s9, s8, 6
              0x4a020009,                       # v_add_nc_u32 v1, s9, v0
              0x34020280,                       # v_lshlrev_b32 v1, 0 (or 1), v1
              0xe00c2000, 0x80000201,           # buffer_load_format_xyzw v2, v1, s[0:3] idxen
              0xe01c2000, 0x80010201,           # buffer_store_format_xyzw v2, v1, s[4:7] idxen
              0xbf810000]
DEPTHS = [(3, 4), (1, 2)]                       # DB_Z_INFO.FORMAT, bytes


class GuestStore(small.SmallTarget):
    def set_of(self, fmt, number, width, height):
        words = self.target_state()
        words += pkt3(0x69, [0x31c, fmt << 2 | number << 8 | (fmt == 10) << 11])
        words += pkt3(0x69, [0x3b0, (height - 1) << 14 | (width - 1)])
        return words + pkt3(0x69, [0x1b3, 0x300, 0x300])

    def depth_of(self, fmt, width, height, z):
        at = (self.va + TARGET) >> 8
        words = pkt3(0x76, [0x48, (self.va + base.VS) >> 8, 0, 0, 0])
        words += pkt3(0x79, [0x242, 4]) + pkt3(0x69, [0x8e, 0, 0])
        words += pkt3(0x69, [0x0c, 0, height << 16 | width]) + pkt3(0x69, [0x1b3, 0x300, 0x300])
        words += pkt3(0x69, [0x007, (height - 1) << 16 | (width - 1)])
        words += pkt3(0x69, [0x010, fmt | 24 << 4, 0, at, 0, at, 0])
        words += pkt3(0x69, [0x200, 1 << 1 | 7 << 4 | 1 << 2]) + pkt3(0x69, [0x204, 1 << 19])
        words += pkt3(0x69, [0x10f, *struct.unpack('<6I', struct.pack(
            '<6f', 35.5, 40.2, 30.5, 31.7, 0, z))])
        return words + pkt3(0x2d, [3, 2]) + pkt3(0x46, [0x410])

    def box(self, rng, width, height):
        x, y = rng.randrange(width // 2), rng.randrange(height // 2)
        return x, y, rng.randrange(x + 1, width + 1), rng.randrange(y + 1, height + 1)

    def formats(self):
        rng = random.Random(17)
        out = []
        n = 0
        for fmt, number, _ in FORMATS:
            for width, height in SIZES:
                self.qt.write_mem(self.pa + TARGET, rng.randbytes(SPAN))
                for shader in (base.PS_RED, base.PS_GREEN):
                    n += 1
                    words = self.set_of(fmt, number, width, height)
                    words += self.draw(shader, *self.box(rng, width, height))
                    words += self.ps_partial_flush()
                    self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
                    self.seen(late.FIRST_LABEL, n)
                    out.append((fmt, width, height, self.qt.read_mem(self.pa + TARGET, SPAN)))
                    # the CPU's bytes are part of what the next draw starts from
                    self.qt.write_mem(self.pa + TARGET + rng.randrange(0x4000) * 4,
                                      rng.randbytes(4))
        for fmt, size in DEPTHS:
            for width, height in SIZES:
                raw = (array('f', [rng.random() for _ in range(SPAN // 4)]).tobytes()
                       if size == 4 else rng.randbytes(SPAN))
                self.qt.write_mem(self.pa + TARGET, raw)
                n += 1
                words = self.depth_of(fmt, width, height, rng.random())
                self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
                self.seen(late.FIRST_LABEL, n)
                out.append(('z', fmt, width, height, self.qt.read_mem(self.pa + TARGET, SPAN)))
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def compressed(self):
        """Targets with DCC keys: final, with cleared blocks, changed by the guest."""
        rng = random.Random(29)
        out = []
        n = 0
        for fmt, number in ((10, 0), (12, 7), (2, 7)):
            for width, height in SIZES:
                self.qt.write_mem(self.pa + TARGET, rng.randbytes(SPAN))
                self.qt.write_mem(self.pa + KEYS, b'\xff' * KEY_BYTES)
                for turn in range(5):
                    n += 1
                    if turn == 2:       # a CPU writes into the target
                        self.qt.write_mem(self.pa + TARGET + rng.randrange(0x4000) * 4,
                                          rng.randbytes(4))
                    if turn == 3:       # and clears some of it, by its keys alone
                        for _ in range(9):
                            self.qt.write_mem(self.pa + KEYS + rng.randrange(256),
                                              bytes([rng.choice((0x00, 0x40, 0x80, 0xc0))]))
                    words = self.set_of(fmt, number, width, height)
                    words += pkt3(0x69, [0x31c, fmt << 2 | number << 8 | (fmt == 10) << 11 |
                                         1 << 28])
                    words += pkt3(0x69, [0x325, (self.va + KEYS) >> 8])
                    words += self.draw(rng.choice((base.PS_RED, base.PS_GREEN)),
                                       *self.box(rng, width, height))
                    words += self.ps_partial_flush()
                    self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
                    self.seen(late.FIRST_LABEL, n)
                    out.append(('dcc', fmt, width, height, turn,
                                self.qt.read_mem(self.pa + TARGET, SPAN)))
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    @staticmethod
    def decoded(fmt, raw):
        """What the console sees: a cleared block is its value, whatever is under it."""
        one, zero = {10: (b'\xff', b'\0'), 12: (b'\0\x3c', b'\0\0'), 2: (b'\0\x3c', b'\0\0')}[fmt]
        raw = bytearray(raw)
        for block, key in enumerate(raw[KEYS - TARGET:KEYS - TARGET + KEY_BYTES]):
            if key != 0xff:
                colour, alpha = (one if key & 0x80 else zero), (one if key & 0x40 else zero)
                texel = colour if fmt == 2 else colour * 3 + alpha
                raw[block * 256:block * 256 + 256] = texel * (256 // len(texel))
        return bytes(raw[:KEYS - TARGET])

    def run_as(self, method, **env):
        case = self

        class Case(GuestStore):
            pass
        keep, late.LateSignal = late.LateSignal, Case
        try:
            return super(small.SmallTarget, case).run_as(method, **env)
        finally:
            late.LateSignal = keep

    def buffers(self):
        """Dispatches over views of one another, with the guest writing in between."""
        rng = random.Random(23)
        views = [(base.BUF, 60000), (base.BUF + 0x4000, 40000), (base.BUF + 0x101c, 17000),
                 (base.BUF + 0x30000, 30001), (base.BUF + 0x2010, 400), (base.BUF + 0x20ffc, 900)]
        data = self.fill(base.BUF, 90000)
        out = []
        for n in range(1, 41):
            words = []
            for _ in range(rng.randrange(1, 5)):
                off, records = rng.choice(views)
                groups = rng.randrange(1, records // 64 - 2)
                first = rng.randrange(records - groups * 64)
                add = rng.randrange(1, 1 << 32)
                words += self.dispatch(add, first=first, groups=groups, off=off, records=records)
                words += self.partial_flush()
                base.added(data, add, first, groups, offset=(off - base.BUF) // 4)
                if rng.random() < .3:           # the CP writes there
                    at = rng.randrange(90000)
                    words += base.ib.write_data(self.va + base.BUF + at * 4, n)
                    data[at] = n
            self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
            self.seen(late.FIRST_LABEL, n)
            if n % 3:
                self.check(base.BUF, data)
            for _ in range(rng.choice((0, 0, 1, 20))):      # and a CPU, once it is told
                at = rng.randrange(90000)
                data[at] = rng.randrange(1 << 32)
                self.qt.write_mem(self.pa + base.BUF + at * 4, struct.pack('<I', data[at]))
        self.check(base.BUF, data)
        self.healthy()
        return out

    def labelled(self):
        """Labels with a draw behind each, one right after the other, while what
        was drawn before them is on its way to memory."""
        rng = random.Random(31)
        out = []
        n = 0
        for width, height in SIZES:
            self.qt.write_mem(self.pa + TARGET, rng.randbytes(SPAN))
            for _ in range(4):
                words = []
                for turn in range(24):
                    words += self.set_of(10, 0, width, height)
                    words += self.draw(rng.choice((base.PS_RED, base.PS_GREEN)),
                                       *self.box(rng, width, height))
                    words += self.ps_partial_flush()
                    n += 1
                    words += self.signal(late.FIRST_LABEL, n)
                    if turn % 3 == 0:
                        n += 1
                        words += self.signal(late.FIRST_LABEL, n)
                self.submit_ib(words)
                self.seen(late.FIRST_LABEL, n)
                out.append((width, height, self.qt.read_mem(self.pa + TARGET, SPAN)))
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def owed(self):
        """Results nobody asks for a while, then a CPU: it reads or writes a few
        bytes of a page, or a device all of it, and the GPU goes on from there."""
        rng = random.Random(37)
        records = 90000
        data = self.fill(base.BUF, records)
        self.qt.write_mem(self.pa + TARGET, rng.randbytes(SPAN))
        out = []
        n = 0
        for turn in range(12):
            for quiet in range(6):
                words = []
                add, groups = rng.randrange(1, 1 << 32), rng.randrange(1, records // 64 - 2)
                first = rng.randrange(records - groups * 64)
                words += self.dispatch(add, first=first, groups=groups, off=base.BUF,
                                       records=records)
                words += self.partial_flush()
                base.added(data, add, first, groups, offset=0)
                words += self.set_of(10, 0, 256, 256)
                words += self.draw(rng.choice((base.PS_RED, base.PS_GREEN)),
                                   *self.box(rng, 256, 256))
                words += self.ps_partial_flush()
                if turn % 4 == 3 and quiet == 5:        # the CP writes there itself
                    at = rng.randrange(records)
                    words += base.ib.write_data(self.va + base.BUF + at * 4, n)
                    data[at] = n
                n += 1
                self.submit_ib(words + self.signal(late.FIRST_LABEL, n))
                self.seen(late.FIRST_LABEL, n)
                time.sleep(.03)
            for _ in range(turn % 3):                   # parts of pages, unseen before
                at = rng.randrange(records)
                data[at] = rng.randrange(1 << 32)
                self.qt.write_mem(self.pa + base.BUF + at * 4, struct.pack('<I', data[at]))
                self.qt.write_mem(self.pa + TARGET + rng.randrange(0x4000) * 4, rng.randbytes(4))
            if turn % 2:
                at = rng.randrange(records)
                self.assertEqual(self.qt.read_mem(self.pa + base.BUF + at * 4, 4),
                                 struct.pack('<I', data[at]))
            if turn % 3 == 2:
                self.check(base.BUF, data)
                out.append((turn, self.qt.read_mem(self.pa + TARGET, SPAN)))
        self.check(base.BUF, data)
        out.append((n, self.qt.read_mem(self.pa + TARGET, SPAN)))
        self.healthy()
        self.assertEqual(self.state()['cp']['draw_failed'], 0, self.state()['cp'])
        return out

    def test_owed(self):
        """What the host GPU keeps to itself is there for whoever asks."""
        want, before = self.run_as('owed', PROSPERO_VK_GUEST='wait', PROSPERO_VK_OWED='0')
        self.assertNotIn('owed-take', before)
        for mirror in ('1024', '128'):
            for batch in ('1', '0'):
                with self.subTest(mirror=mirror, copy_queue=batch):
                    got, marks = self.run_as('owed', PROSPERO_VK_GUEST='wait',
                                             PROSPERO_OWED_AGAIN_MS='0',
                                             PROSPERO_VK_GUEST_MIRROR=mirror,
                                             PROSPERO_VK_COPY_ROOM='256' if batch == '1' else '0')
                    self.same(got, want)
                    if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                        self.assertGreater(marks.get('owed-take', 0), 4, marks)
                        self.assertGreater(marks.get('owed-back', 0), 4, marks)
                        self.assertGreater(marks.get('owed-kept', 0), 20, marks)

    def typed(self):
        """What a typed store writes, of all elements or every other one."""
        rng = random.Random(29)
        for step in range(2):
            # and the second at an offset in the instruction
            code = [w + {0x34020280: step, 0xe01c2000: step * 8}.get(w, 0) for w in TYPED_COPY]
            self.qt.write_mem(self.pa + TYPED_CODE + step * 256, struct.pack('<8I', *code))
        odd = [0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7f800001, 1,
               0x3f800000, 0xbf800000, 0x33000000, 0x33000001, 0x33800000, 0x38800000,
               0x387fffff, 0x477fe000, 0x477ff000, 0x47800000, 0xffffffff, 0x7fffffff]
        value = (lambda: rng.choice(odd), lambda: rng.randrange(1 << 32),
                 lambda: struct.unpack('<I', struct.pack('<f', rng.uniform(-.1, 1.1)))[0],
                 lambda: struct.unpack('<I', struct.pack('<f', rng.uniform(-9e4, 9e4)))[0],
                 lambda: struct.unpack('<I', struct.pack('<f', (rng.randrange(65536) + .5) /
                                                         rng.choice((255, 1023, 65535))))[0],
                 lambda: rng.randrange(-300, 300) & 0xffffffff)
        out = []
        for n, (fmt, size) in enumerate(TYPED + PACKED_BY_CPU):
            for step in range(2):
                records = rng.randrange(400, 1024)
                self.qt.write_mem(self.pa + TYPED_FROM, struct.pack(
                    '<4096I', *(rng.choice(value)() for _ in range(4096))))
                self.qt.write_mem(self.pa + TYPED_TO - 16, rng.randbytes(20000))
                at = self.va + TYPED_TO + (n % 3) * 4
                user = [self.va + TYPED_FROM, 16 << 16, 1024, 75 << 12 | 0xfac,
                        at, size << 16, records, fmt << 12 | 0xfac]
                self.count += 1
                words = self.set_sh(0x2e07, 64, 1, 1)
                words += self.set_sh(0x2e0c, (self.va + TYPED_CODE + step * 256) >> 8, 0)
                words += self.set_sh(0x2e13, len(user) << 1 | 1 << 7) + self.set_sh(0x2e40, *user)
                # past the end of the buffer, or short of it
                words += pkt3(0x15, [rng.choice((3, 16 >> step)), 1, 1, 0x8005])
                self.fenced(words + self.partial_flush())
                out.append((fmt, step, records,
                            self.qt.read_mem(self.pa + TYPED_TO - 16, 20000)))
        self.healthy()
        return out

    def test_typed(self):
        got, marks = self.run_as('typed', PROSPERO_VK_GUEST='wait')
        later = self.run_as('typed')[0]
        want, before = self.run_as('typed', PROSPERO_VK_TYPED_DIRECT='0')
        self.same(got, want)
        self.same(later, want)
        self.assertGreater(len({a[-1] for a in want}), len(TYPED))
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(before.get('guest-typed-store', 0), 0, before)
            self.assertGreater(marks.get('guest-typed-store', 0), len(TYPED), marks)

    def test_buffers(self):
        for how in ('wait', '1', '0'):
            with self.subTest(PROSPERO_VK_GUEST=how):
                marks = self.run_as('buffers', PROSPERO_VK_GUEST=how)[1]
                if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                    self.assertEqual(bool(marks.get('guest-buf-store')), how != '0', marks)
                    self.assertEqual(bool(marks.get('guest-buf-load')), how != '0', marks)

    def test_mirror(self):
        """Copies of guest memory in VRAM: what is written there meanwhile, by the
        host GPU, the CP or a CPU, is seen, and the rest is loaded but once."""
        bus = {}
        for how in ('0', '128', '1024'):
            with self.subTest(PROSPERO_VK_GUEST_MIRROR=how):
                marks = self.run_as('buffers', PROSPERO_VK_GUEST='wait',
                                    PROSPERO_VK_GUEST_MIRROR=how)[1]
                if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                    self.assertGreater(marks['loaded'], 0)
                    bus[how] = marks['over the bus'] / marks['loaded']
        if bus:
            self.assertEqual(bus['0'], 1)
            self.assertLess(bus['128'], .5, bus)
            self.assertLess(bus['1024'], .5, bus)

    def same(self, got, want):
        self.assertEqual(len(got), len(want))
        for a, b in zip(got, want):
            self.assertEqual(a[:-1], b[:-1])
            if a[-1] != b[-1]:
                bad = [i for i in range(len(a[-1])) if a[-1][i] != b[-1][i]]
                self.fail('%r: %d wrong bytes, first 0x%x' % (a[:-1], len(bad), bad[0]))

    def test_compressed(self):
        got, marks = self.run_as('compressed', PROSPERO_VK_GUEST='wait')
        want, before = self.run_as('compressed', PROSPERO_VK_GUEST='0')
        # a cleared block no draw covers may stay one, or be written out
        got, want = ([(*a[:-1], self.decoded(a[1], a[-1])) for a in run] for run in (got, want))
        self.same(got, want)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('guest-store', before)
            for kind in ('guest-store', 'guest-load'):
                self.assertGreater(marks.get(kind, 0), 3 * len(SIZES), marks)

    def test_formats(self):
        got, marks = self.run_as('formats', PROSPERO_VK_GUEST='wait')
        want, before = self.run_as('formats', PROSPERO_VK_GUEST='0')
        # memory that is shared bit by bit, by a thread
        later, some = self.run_as('formats')
        self.same(got, want)
        self.same(later, want)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('guest-store', before)
            self.assertGreater(some.get('guest-store', 0), 0, some)
            self.assertEqual(marks['guest-store'], marks['rt-load'])
            # all but those the first draw left on the host GPU, unwritten
            self.assertGreaterEqual(marks.get('guest-load', 0),
                                    marks['rt-load'] - len(FORMATS), marks)
            self.assertNotIn('guest-refused', marks)
            self.assertNotIn('guest-load', before)
            self.assertNotIn('guest-unsubmitted', marks)

    def test_copy_queue(self):
        """Stores that go over the bus beside the drawing leave the same memory,
        also where the ring they wait in is full."""
        for method in ('formats', 'compressed', 'labelled'):
            want, before = self.run_as(method, PROSPERO_VK_GUEST='wait',
                                       PROSPERO_VK_COPY_QUEUE='0')
            self.assertNotIn('copy', before)
            for mib, owed in (('256', '0'), ('256', '1'), ('1', '1')):
                with self.subTest(method=method, PROSPERO_VK_COPY_ROOM=mib, owed=owed):
                    got, marks = self.run_as(method, PROSPERO_VK_GUEST='wait',
                                             PROSPERO_VK_COPY_ROOM=mib, PROSPERO_VK_OWED=owed)
                    self.same(got, want)
                    if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                        if method != 'labelled':
                            self.assertEqual(marks['guest-store'], before['guest-store'])
                        if owed == '0':     # else some may not go over the bus at all
                            self.assertEqual(marks.get('copy', 0),
                                             marks['guest-store'], marks)


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite([GuestStore('test_formats'), GuestStore('test_compressed'),
            GuestStore('test_buffers'), GuestStore('test_mirror'),
            GuestStore('test_copy_queue'), GuestStore('test_owed'),
            GuestStore('test_typed')])


if __name__ == '__main__':
    unittest.main()
