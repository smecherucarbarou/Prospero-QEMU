# SPDX-License-Identifier: MIT
"""Lane masks of wave64 programs: whole ones, and those of which a lane needs its own bit alone."""
import glob
import os
import random
import struct
import unittest
from unittest import mock

from prospero.tests import test_gpu_f16 as f
from prospero.tests.test_gpu_lds import ds

EXEC = 126
MASKS = [10, 12, 14, 16, f.VCC]
VALUES = [3, 4, 5, 6]
WAIT = [0xbf8cc07f]
# 64 bits: AND, OR, XOR, ANDN2, ORN2, NAND, NOR, XNOR
SOP2 = [0x0f, 0x11, 0x13, 0x15, 0x17, 0x19, 0x1b, 0x1d]
SAVEEXEC = [0x24, 0x25, 0x26, 0x27, 0x28]       # AND, OR, XOR, ANDN2, ORN2
SCC0, SCC1, VCCZ, VCCNZ, EXECZ, EXECNZ = range(4, 10)


def sop1(op, dst, src):
    return [0xbe800000 | dst << 16 | op << 8 | src]


def sop2(op, dst, a, b):
    return [0x80000000 | op << 23 | dst << 16 | b << 8 | a]


def branch(op, over):
    return [0xbf800000 | op << 16 | over & 0xffff]


def mix(value, src):
    """v`value` = v`value` * 5 + src: tells apart which lanes did it, and when."""
    return (f.vop2(0x1a, 7, 130, f.V(value)) + f.vop2(0x25, value, f.V(value), f.V(7)) +
            f.vop2(0x25, value, src, f.V(value)))


class Writer:
    """A random program of mask operations. s4 is an input, s[20:21] is spare."""

    def __init__(self, seed, loops):
        self.rng = random.Random(seed)
        self.loops = loops
        self.depth = 0

    def compare(self, dst=None):
        r = self.rng
        # v2 = low bits of a lane's value; at times all, none or one of the lanes
        code = f.vop2(0x1b, 2, 128 + r.choice([1, 3, 7, 31, 63]), f.V(r.choice([0, 0] + VALUES)))
        src = r.choice([128, 129, 131, 4, 128 + 63, 193])
        if dst == EXEC:
            return code + [0x7c000000 | 0xd0 + r.randrange(1, 7) << 17 | 2 << 9 | src]
        return code + f.vop3(0xc0 + r.randrange(1, 7), dst or r.choice(MASKS), src, f.V(2))

    def step(self):
        r = self.rng
        mask, other, dst = r.choice(MASKS), r.choice(MASKS + [EXEC]), r.choice(MASKS)
        value = r.choice(VALUES)
        kind = r.randrange(19)
        if kind < 3:
            return self.compare()
        if kind < 5:
            return sop2(r.choice(SOP2), dst, mask, other)
        if kind == 5:                                           # NOT, MOV
            return sop1(r.choice([4, 8]), dst, other)
        if kind < 8:                                            # select by a mask
            return f.vop3(0x101, 2, 129, 128 + r.randrange(2, 60), mask) + mix(value, f.V(2))
        if kind == 8:                                           # how many lanes, all of them
            return sop1(0x10, 20, other) + mix(value, 20)
        if kind == 9:                                           # half a mask, as a number
            return mix(value, other + r.randrange(2))
        if kind == 10:                                          # the first lane's value
            return f.vop1(2, 20, f.V(r.choice([0] + VALUES))) + mix(value, 20)
        if kind == 11:                                          # S_CSELECT_B64
            return (sop2(r.choice(SOP2), 20, mask, other) +
                    sop2(0x0b, dst, r.choice(MASKS), r.choice(MASKS)))
        if kind == 12:                                          # LDS: two loads, then a store
            return (f.vop2(0x1a, 1, 130, f.V(0)) + f.vop2(0x1d, 2, 132 + r.choice([0, 28, 59]), f.V(1)) +
                    f.vop2(0x1b, 2, f.LIT, f.V(2)) + [0x1fc] +
                    ds(13, 1, data=value) + WAIT + ds(54, 2, dst=8) + WAIT +
                    ds(54, 1, dst=9) + WAIT + mix(value, f.V(8)) + mix(value, f.V(9)) +
                    ds(13, 1, data=value) + WAIT)
        if kind == 13:                                          # run on under a mask
            return (sop1(r.choice(SAVEEXEC), 18, mask) + mix(value, f.V(0)) +
                    sop1(4, EXEC, 18))
        if kind == 17:                                          # are two masks the same?
            return ([0xbf120000 | r.randrange(2) << 16 | r.choice([other, 128, 193]) << 8 | mask] +
                    sop2(0x0b, 20, 193, 128) + sop2(r.choice(SOP2), dst, 20, r.choice(MASKS)) +
                    f.vop3(0x101, 2, 129, 128 + r.randrange(2, 60), 20) + mix(value, f.V(2)))
        if kind == 18:                                          # VCC as two numbers
            return (f.vop1(2, f.VCC, f.V(value)) + mix(value, f.VCC) +
                    [0xbe800300 | (f.VCC + 1) << 16 | 4] + mix(value, f.VCC + 1))
        if self.depth > 1:
            return mix(value, 129)
        self.depth += 1
        inner = [w for _ in range(r.randrange(1, 4)) for w in self.step()]
        self.depth -= 1
        save = 22 + 2 * self.depth                              # one for each depth
        if kind == 14:                                          # around it if no lane is left
            enter = (sop1(4, save, EXEC) + self.compare(EXEC) if r.randrange(2)
                     else sop1(r.choice(SAVEEXEC), save, mask))
            return (enter + branch(r.choice([EXECZ, EXECZ, EXECNZ, SCC0]), len(inner)) + inner +
                    sop1(4, EXEC, save))
        if kind == 15 or not self.loops:                        # by a mask
            test = sop2(r.choice(SOP2), dst, mask, other)
            return test + branch(r.choice([SCC0, SCC1, VCCZ, VCCNZ]), len(inner)) + inner
        # Lanes leave one by one, at the latest the fourth time.
        body = inner + self.compare(dst) + sop2(0x0f, EXEC, EXEC, dst)
        count = save + 6
        body += [0x80808100 | count << 16 | count, 0xbf078000 | count]
        return (sop1(4, save, EXEC) + [0xbe800384 | count << 16] + body +
                branch(SCC0, 1) + branch(EXECNZ, -len(body) - 2) + sop1(4, EXEC, save))

    def program(self, steps):
        code = [w for i, m in enumerate(MASKS) for w in f.vop3(0xc1, m, 131 + 9 * i, f.V(0))]
        code += [w for i, v in enumerate(VALUES) for w in f.vop2(0x25, v, 129 + i, f.V(0))]
        code += f.vop2(0x1a, 1, 130, f.V(0)) + ds(13, 1, data=0) + WAIT
        code += [w for _ in range(steps) for w in self.step()]
        code += sop1(4, EXEC, 193)
        code += [w for v in VALUES[1:] for w in mix(VALUES[0], f.V(v))]
        return code + [0xe0702000, 0x80000000 | VALUES[0] << 8]


def barriers(folder):
    n = []
    for path in glob.glob(os.path.join(folder, '*.spv')):
        with open(path, 'rb') as h:
            words = struct.unpack('<%dI' % (os.path.getsize(path) // 4), h.read())
        i, count, compute = 5, 0, False
        while i < len(words):
            count += words[i] & 0xffff == 224
            compute |= words[i] & 0xffff == 15 and words[i + 1] == 5
            i += words[i] >> 16
        if compute:
            n.append(count)
    return n


class TestWaveMasks(f.Base):
    def dispatch(self, slot, code, lanes, selector=5):
        address = f.SHADER + slot * 0x1000
        self.qt.write_mem(address, f.eng.pack(code + [0xbf810000, 0xbf9f0000]))
        self.qt.write_mem(f.DATA, f.eng.pack([0xdeadbeef] * lanes))
        self.qt.write_mem(f.DONE, bytes(4))
        sel = 4 | 5 << 3 | 6 << 6 | 7 << 9 | 20 << 12 | 1 << 24
        ring = f.ib.pkt3(0x76, [0x207, lanes, 1, 1])
        ring += f.ib.pkt3(0x76, [0x20c, address >> 8, 0])
        ring += f.ib.pkt3(0x76, [0x212, 0, 5 << 1 | (lanes // 64) << 15])
        ring += f.ib.pkt3(0x76, [0x240, f.DATA, 4 << 16, lanes, sel, selector])
        ring += f.ib.pkt3(0x15, [1, 1, 1, 1])
        ring += f.ib.write_data(f.DONE, 0x600dcafe)
        self.gfx_submit(ring)
        self.assertEqual(self.state().get('cp', {}).get('blocker', ''), '')
        self.assertEqual(self.qt.read_mem(f.DONE, 4), f.eng.pack([0x600dcafe]))
        return list(struct.unpack(f'<{lanes}I', self.qt.read_mem(f.DATA, 4 * lanes)))

    def check(self, seeds, lanes, loops):
        codes = {s: Writer(s, loops).program(4 + s % 12) for s in seeds}
        sw, vk = self.on_both_backends(
            lambda: {s: self.dispatch(i, c, lanes, s % 64) for i, (s, c) in enumerate(codes.items())})
        for s, code in codes.items():
            with self.subTest(seed=s):
                self.assertEqual(vk[s], sw[s], ' '.join('%08x' % w for w in code))

    def test_one_wave(self):
        self.check(range(60), 64, True)

    def test_one_wave_more(self):
        self.check(range(1000, 1060), 64, True)

    def test_two_waves(self):
        self.check(range(2000, 2040), 128, False)

    def test_barriers(self):
        """What it is for: no exchange where each lane only needs its own bit."""
        software = self.backend
        select = f.vop3(0xc1, 10, 140, f.V(0)) + f.vop3(0xc4, 12, 170, f.V(0))
        select += sop2(0x11, 14, 10, 12) + f.vop3(0x101, 3, 129, 130, 14)
        count = select + sop1(0x10, 20, 14) + f.vop2(0x25, 3, 20, f.V(3))
        same = select + [0xbf130000 | 12 << 8 | 14] + sop2(0x0b, 16, 193, 128)
        same += f.vop3(0x101, 3, 129, 130, 16)
        number = select + f.vop1(2, f.VCC, f.V(0)) + f.vop2(0x25, 3, f.VCC, f.V(3))
        number = f.vop3(0xc1, f.VCC, 140, f.V(0)) + f.vop3(0x101, 5, 129, 130, f.VCC) + number
        skip = select + sop1(0x24, 18, 14) + branch(EXECZ, 1) + f.vop1(1, 3, 135) + sop1(4, EXEC, 18)
        loads = f.vop2(0x1a, 1, 130, f.V(0)) + ds(13, 1, data=0) + WAIT
        loads += [w for i in range(4) for w in ds(54, 1, dst=8 + i) + WAIT]
        loads += f.vop1(1, 3, f.V(8))
        for name, body, want in (('select', select, 0), ('count', count, 2),
                                 ('same', same, 1), ('number', number, 1),
                                 ('skip', skip, 1), ('loads', loads, 2)):
            # A store to LDS first, so that the program runs as whole waves.
            code = f.vop2(0x1a, 1, 130, f.V(0)) + ds(13, 1, data=0) + WAIT + f.vop1(1, 3, 128)
            code += body + [0xe0702000, 0x80000300]
            found, validate = [], f.spirv_val
            with self.subTest(name=name), mock.patch.object(
                    f, 'spirv_val', lambda d: (found.extend(barriers(d)), validate(d))):
                self.tearDown()
                self.backend = software
                self.setUp()
                sw, vk = self.on_both_backends(lambda: self.dispatch(0, code, 64))
                self.assertEqual(vk, sw)
                self.assertEqual(found, [1 + want])     # one after LDS is cleared


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(TestWaveMasks(n) for n in vars(TestWaveMasks)
                              if n.startswith('test_'))
