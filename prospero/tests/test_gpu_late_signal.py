# SPDX-License-Identifier: MIT
"""End-of-pipe signals behind work the host GPU has not finished.

The CP goes on after RELEASE_MEM instead of waiting. The guest must not notice:
when it sees a label or an interrupt, everything before it is in memory.
"""
import os
import tempfile
import time
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_buffers as base

pkt3 = base.pkt3
FIRST_LABEL, SECOND_LABEL, THIRD_LABEL = 0x12100, 0x12140, 0x12180
SKIPPED, TAKEN = 0x121c0, 0x121e0
CLOCKS = 0x12200
ROUNDS = 6
COUNTS = 0x28000
WINDOW_CODE = 0x10c00
TABLE = base.BUF - 0x100   # right before what is written, as in RE3's film
LAST_TABLE = 0x1fff00      # nothing is mapped behind it
WINDOW_TURNS = 40
TURNS = 60000              # of the loop in the heavy program


# s0-s3 V#, s4-s5 pointer to a table, s6 first record, s8 TGID_X. The offset in
# the table is not known before it runs: its window is all that may be behind.
WINDOW_SHADER = [
    0x8f0a8608,              # s_lshl_b32 s10, s8, 6
    0x4a02000a,              # v_add_nc_u32 v1, s10, v0
    0x4a020206,              # v_add_nc_u32 v1, s6, v1
    0x87098708,              # s_and_b32 s9, s8, 7
    0x8f098209,              # s_lshl_b32 s9, s9, 2
    0x7e060209,              # v_mov_b32 v3, s9
    0xdc308000, 0x04040003,  # global_load_dword v4, v3, s[4:5]
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0x4a040504,              # v_add_nc_u32 v2, v4, v2
    0xe0702000, 0x80000201,  # buffer_store_dword v2, v1, s[0:3], 0 idxen
    0xbf810000,              # s_endpgm
]


GUARD_CODE = 0x10d00
NOTHING = 0x200000         # not mapped

# s0-s3 V#, s4-s5 pointer, s6 what to do, s7 a value, s8 TGID_X. RE3's room asks
# for a dword that way in each frame: the pointer is only good when s6 says so.
GUARD_SHADER = [
    0x8f0a8608,              # s_lshl_b32 s10, s8, 6
    0x4a02000a,              # v_add_nc_u32 v1, s10, v0
    0xbf070680,              # s_cmp_lg_u32 0, s6
    0xbf84000a,              # s_cbranch_scc0 other
    0xbe8b0380,              # s_mov_b32 s11, 0
    0xbf070681,              # s_cmp_lg_u32 1, s6
    0xbf840003,              # s_cbranch_scc0 first
    0xf40002c2, 0xfa000004,  # s_load_dword s11, s[4:5], 4
    0xbf820002,              # s_branch loaded
    0xf40002c2, 0xfa000000,  # first: s_load_dword s11, s[4:5], 0
    0xbf8cc07f,              # loaded: s_waitcnt lgkmcnt(0)
    0xbf820001,              # s_branch both
    0xbe8b0307,              # other: s_mov_b32 s11, s7
    0x7e08020b,              # both: v_mov_b32 v4, s11
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0x4a040504,              # v_add_nc_u32 v2, v4, v2
    0xe0702000, 0x80000201,  # buffer_store_dword v2, v1, s[0:3], 0 idxen
    0xbf810000,              # s_endpgm
]


class LateSignal(base.CsBuffers):
    def signal(self, label, value, irq=0, wide=False):
        """RELEASE_MEM of a 32 or 64 bit value, perhaps with an interrupt."""
        return pkt3(0x49, [0, (2 if wide else 1) << 29 | irq << 24,
                           self.va + label, 0, value, 0x55 if wide else 0, 0])

    def clock(self, label):
        """RELEASE_MEM of the GPU's clock."""
        return pkt3(0x49, [0, 3 << 29, self.va + label, 0, 0, 0, 0])

    def wait_label(self, label, value, func=3):
        return pkt3(0x3c, [0x10 | func, self.va + label, 0, value, 0xffffffff, 4])

    def write(self, label, value):
        return pkt3(0x37, [5 << 8 | 1 << 20, self.va + label, 0, value])

    def heavy(self, data, adds, off=base.BUF):
        """Dispatches that keep the host GPU busy for longer than a look at memory."""
        words = []
        for add in adds:
            words += self.dispatch(TURNS + add, first=0, groups=1500, off=off,
                                   code=base.COUNT_CODE)
            base.added(data, TURNS + add, 0, 1500)
        return words

    def warm(self):
        """The loop program ends well often enough to be no longer waited for."""
        data = self.fill(base.BUF)
        for _ in range(3):
            self.fenced(self.heavy(data, [1, 2]))
        self.check(base.BUF, data)

    def seen(self, label, value):
        """Without a pause: what is behind the label is looked at right after it."""
        end = time.monotonic() + 30
        while self.dword(label) != value:
            self.assertLess(time.monotonic(), end, self.state()['cp'])

    def signals(self):
        """Every way to be told, each checked against memory at once. The results."""
        self.warm()
        one, two = self.fill(base.BUF), self.fill(base.BUF2, records=102000, seed=3)
        out = []
        irqs = self.state()['cp']['eop_irqs']
        for n in range(1, ROUNDS + 1):
            # a label with an interrupt; more work behind it
            words = self.heavy(one, range(n, n + 6)) + self.signal(FIRST_LABEL, n, irq=2)
            first = one[:]
            words += self.heavy(two, range(n, n + 3), off=base.BUF2)
            words += self.signal(SECOND_LABEL, n, wide=True)
            # the CP finds the label there; what it then writes is seen no earlier
            words += self.wait_label(SECOND_LABEL, n)
            words += self.heavy(one, [n * 77])
            words += self.write(THIRD_LABEL, n)
            self.submit_ib(words)
            self.seen(FIRST_LABEL, n)
            # The last dispatch may be on its way to memory by now, dword by
            # dword: each has what the signal stands for, or that. Never less.
            got = base.array('I', self.qt.read_mem(self.pa + base.BUF, len(one) * 4))
            less = [i for i, v in enumerate(got) if v not in (first[i], one[i])]
            self.assertEqual(less[:4], [], (n, len(less)))
            self.seen(SECOND_LABEL, n)
            self.check(base.BUF2, two)
            self.assertEqual(self.dword(SECOND_LABEL + 4), 0x55)
            self.seen(THIRD_LABEL, n)
            self.check(base.BUF, one)
            # the CPU writes in between: its dwords stay
            one[n * 7000] = two[n * 5000] = 0xcafe0000 + n
            for off, at in ((base.BUF, n * 7000), (base.BUF2, n * 5000)):
                self.qt.write_mem(self.pa + off + at * 4, (0xcafe0000 + n).to_bytes(4, 'little'))
            out.append((first.tobytes(), one.tobytes(), two.tobytes()))
        self.healthy()
        self.assertEqual(self.state()['cp']['eop_irqs'] - irqs, ROUNDS)
        return out

    def many(self):
        """More signals than the queue of the host has places."""
        data = self.fill(base.BUF)
        words = []
        for n in range(1, 101):
            words += self.dispatch(n)
            base.added(data, n, base.FIRST, base.GROUPS)
            words += self.signal(FIRST_LABEL, n, irq=2)
        irqs = self.state()['cp']['eop_irqs']
        self.submit_ib(words)
        self.seen(FIRST_LABEL, 100)
        self.check(base.BUF, data)
        self.healthy()
        self.assertEqual(self.state()['cp']['eop_irqs'] - irqs, 100)

    def unsignalled(self):
        """Work that nothing announces still reaches memory by itself."""
        self.warm()
        data = self.fill(base.BUF)
        self.submit_ib(self.heavy(data, [9, 8]) + self.signal(FIRST_LABEL, 1) +
                       self.heavy(data, [7]))
        self.wait_for(lambda: self.qt.read_mem(self.pa + base.BUF, len(data) * 4) ==
                      data.tobytes())
        self.seen(FIRST_LABEL, 1)
        self.healthy()

    def windows(self):
        """Dispatches that read a table which ends where they write."""
        self.qt.write_mem(self.pa + WINDOW_CODE, base.eng.pack(WINDOW_SHADER))
        data = self.fill(base.BUF)
        for table, add in ((TABLE, 5), (LAST_TABLE, 9)):
            self.qt.write_mem(self.pa + table, base.eng.pack(range(add, add + 8)))
            for turns in (6, WINDOW_TURNS):
                words = self.shader_state(0, 0, code=WINDOW_CODE)
                words += self.set_sh(0x2e13, 8 << 1 | 1 << 7)
                words += self.set_sh(0x2e44, self.va + table, 0, 0, 0)
                words += pkt3(0x15, [base.GROUPS, 1, 1, 0x8005]) * turns
                self.count += turns
                for group in range(base.GROUPS):
                    base.added(data, (add + group % 8) * turns, group * 64, 1)
                self.fenced(words)
                self.check(base.BUF, data)
        self.healthy()
        return data.tobytes()

    def guarded(self, what, value, pointer):
        """Runs GUARD_SHADER over the first records of BUF."""
        words = self.shader_state(0, 0, code=GUARD_CODE)
        words += self.set_sh(0x2e13, 8 << 1 | 1 << 7)
        words += self.set_sh(0x2e44, self.va + pointer, 0, what, value)
        self.count += 1
        return words + pkt3(0x15, [base.GROUPS, 1, 1, 0x8005])

    def branches(self, *kinds):
        """Pointers to what the host GPU is still writing, or to nothing."""
        self.qt.write_mem(self.pa + GUARD_CODE, base.eng.pack(GUARD_SHADER))
        self.warm()
        one, two = self.fill(base.BUF), self.fill(base.BUF2, records=102000, seed=3)
        out = []
        for n in range(1, ROUNDS + 1):
            words = []
            for what in kinds:
                words += self.heavy(two, [n, n + 1], off=base.BUF2)
                at = NOTHING if not what and n & 1 else base.BUF2 + 0x40 * n
                words += self.guarded(what, 0x100 + n, at)
                add = two[0x10 * n + what - 1] if what else 0x100 + n
                base.added(one, add, 0, base.GROUPS)
            self.submit_ib(words + self.signal(FIRST_LABEL, n))
            self.seen(FIRST_LABEL, n)
            self.check(base.BUF, one)
            self.check(base.BUF2, two)
            out.append((one.tobytes(), two.tobytes()))
        self.healthy()
        return out

    def not_taken(self):
        return self.branches(0)

    def taken(self):
        return self.branches(1, 0, 2)

    def loaded(self):
        return self.branches(1, 2)

    def put(self, off, values):
        return pkt3(0x37, [2 << 8 | 1 << 20, self.va + off, 0, *values])

    def counts(self):
        """Group counts that the dispatch before has just written, none among them."""
        self.warm()
        data = self.fill(base.BUF)
        groups = [12000, 7, 1, 250, 90, 0, 1500, 33, 200, 1024, 64, 1300, 12, 80]
        for k, count in enumerate(groups):
            # the program adds 1 to each dword
            self.qt.write_mem(self.pa + COUNTS + k * 256,
                              base.eng.pack([(count - 1) & 0xffffffff, 0, 0] + [k] * 61))
        words = []
        for k, count in enumerate(groups):
            args = COUNTS + k * 256
            words += self.heavy(data, [k])
            words += self.dispatch(1, first=0, groups=1, off=args, records=64)
            words += self.shader_state(1000 + k, 0)
            words += [pkt3(0x11, [1, 0, 0])[0] | 2, 1, self.va + args, 0]
            words += pkt3(0x16, [0, 0x8005])
            self.count += 1
            for i in range(min(count * 64, base.RECORDS)):      # the rest is outside
                data[i] = (data[i] + 1000 + k) & 0xffffffff
        self.submit_ib(words + self.signal(FIRST_LABEL, 1))
        self.seen(FIRST_LABEL, 1)
        self.check(base.BUF, data)
        for k, count in enumerate(groups):
            self.check(COUNTS + k * 256, base.array('I', [count, 1, 1] + [k + 1] * 61))
        self.healthy()

    def fill_memory(self, off, value, dwords=1):
        return pkt3(0x50, [0xc0300000, value, 0, self.va + off, 0, dwords * 4])

    def writes(self):
        """Small writes of the CP between dispatches: in order for the GPU and
        for the CPU, wherever they land."""
        self.warm()
        one, two = self.fill(base.BUF), self.fill(base.BUF2, records=102000, seed=3)
        out = []
        for n in range(1, ROUNDS + 1):
            # one that says the first work is done
            words = self.heavy(one, range(n, n + 4)) + self.put(FIRST_LABEL, [n, n + 1])
            # in the results of the dispatches before, and used by the next
            at = 0x200 * n
            words += self.fill_memory(base.BUF + at * 4, 0x1000 + n, 3)
            one[at:at + 3] = base.array('I', [0x1000 + n] * 3)
            words += self.heavy(one, [n + 5])
            words += self.put(base.BUF + at * 4 + 64, range(n, n + 64))
            one[at + 16:at + 80] = base.array('I', range(n, n + 64))
            # beside them, for the CP itself: not taken, then taken
            words += self.heavy(two, [n], off=base.BUF2)
            words += self.fill_memory(THIRD_LABEL, 0)
            words += self.skip_when_zero(THIRD_LABEL, self.put(SKIPPED, [n]))
            words += self.put(THIRD_LABEL + 4, [n])
            words += self.skip_when_zero(THIRD_LABEL + 4, self.put(TAKEN, [n]))
            # the label: reset, given, waited for; then the last word
            words += self.fill_memory(SECOND_LABEL, 0)
            words += self.signal(SECOND_LABEL, n) + self.wait_label(SECOND_LABEL, n)
            words += self.put(THIRD_LABEL + 8, [n, 7]) + self.wait_label(THIRD_LABEL + 12, 7)
            self.submit_ib(words)
            self.seen(THIRD_LABEL + 8, n)
            self.check(base.BUF, one)
            self.check(base.BUF2, two)
            self.assertEqual([self.dword(x) for x in (
                FIRST_LABEL, FIRST_LABEL + 4, SECOND_LABEL, SKIPPED, TAKEN)],
                [n, n + 1, n, 0, n])
            out.append((one.tobytes(), two.tobytes()))
        self.healthy()
        return out

    def clocks(self):
        """The clock after each piece of work, and small writes behind it that the
        next piece uses."""
        self.warm()
        one, out, last = self.fill(base.BUF), [], 0
        for n in range(1, ROUNDS + 1):
            words, at = [], 0x200 * n
            self.qt.cmd('clock_step 1000000')       # it stands still otherwise
            for k in range(4):
                words += self.heavy(one, range(n, n + 3)) + self.clock(CLOCKS + 8 * k)
                words += self.put(base.BUF + at * 4, range(n + k, n + k + 64))
                one[at:at + 64] = base.array('I', range(n + k, n + k + 64))
            words += self.heavy(one, [n + 5]) + self.signal(SECOND_LABEL, n)
            self.submit_ib(words)
            self.seen(SECOND_LABEL, n)
            told = [self.dword(CLOCKS + 8 * k) | self.dword(CLOCKS + 8 * k + 4) << 32
                    for k in range(4)]
            self.assertEqual(sorted([last] + told), [last] + told)
            self.assertGreater(told[0], last)
            last = told[-1]
            self.check(base.BUF, one)
            out.append(one.tobytes())
        self.healthy()
        return out

    def skip_when_zero(self, off, words):
        return pkt3(0x22, [self.va + off, 0, 0, len(words)]) + words

    def early(self):
        """The CPU never sees the write before the results it comes after."""
        self.warm()
        data = self.fill(base.BUF)
        for n in range(1, 5):
            words = self.heavy(data, range(n, n + 6))
            words += self.put(FIRST_LABEL, [n]) if n & 1 else self.fill_memory(FIRST_LABEL, n)
            self.submit_ib(words)
            self.seen(FIRST_LABEL, n)
            self.check(base.BUF, data)
        self.healthy()

    def reset(self):
        """A device reset drops the signals of work that has not finished."""
        self.warm()
        data = self.fill(base.BUF)
        words = []
        for n in range(1, 9):
            words += self.heavy(data, [n] * 5) + self.signal(FIRST_LABEL, n, irq=2)
        self.submit_ib(words)
        # The CP is through with all of it long before the host GPU.
        end = time.monotonic() + 30
        while self.state()['cp']['dispatches'] < self.count:
            self.assertLess(time.monotonic(), end, self.state()['cp'])
        self.qmp.cmd('system_reset')
        reached = self.dword(FIRST_LABEL)
        if os.environ.get('PROSPERO_VK_LABELS') == '0':     # else the host GPU ends its work
            self.assertLess(reached, 8, 'the reset came too late')
        self.qt.write_mem(self.pa + FIRST_LABEL, bytes(4))
        self.fill(base.BUF, seed=8)
        time.sleep(1)
        self.assertEqual(self.dword(FIRST_LABEL), 0)
        self.assertEqual(self.state()['cp']['eop_irqs'], 0)
        self.check(base.BUF, base.pattern(base.RECORDS, 8))
        # The next run starts as if nothing had been.
        cut_off = self.software_lines()     # at most the dispatch the reset hit
        self.assertLess(len(cut_off), 2)
        self._init_gpu_pci()
        self.map_vmid2()
        self.wp = None
        self.count = 0
        data = base.pattern(base.RECORDS, 8)
        self.submit_ib(self.heavy(data, [4]) + self.signal(FIRST_LABEL, 9, irq=2))
        self.seen(FIRST_LABEL, 9)
        self.check(base.BUF, data)
        self.healthy(software_allowed=True)
        self.assertEqual(self.software_lines(), cut_off)

    def run_as(self, method, **env):
        """`method` in a console of its own: (its result, spans and marks in its trace)."""
        trace = tempfile.mktemp('.txt')
        self.addCleanup(lambda: os.path.exists(trace) and os.unlink(trace))
        with patch.dict(os.environ, PROSPERO_GPU_FRAME_TRACE=trace,
                        PROSPERO_GPU_FRAME_FLUSH='1',
                        PROSPERO_VK_CS_TRUST='4', **env):
            other = LateSignal(method)
            other.setUp()
            try:
                got = getattr(other, method)()
            finally:
                other.tearDown()
                other.doCleanups()
        spans = {}
        if os.path.exists(trace):
            with open(trace) as lines:
                for line in lines:
                    p = line.split()
                    if len(p) == 13 and p[4] in ('B', 'M'):
                        spans[p[8]] = spans.get(p[8], 0) + 1
                    if len(p) == 13 and p[8] in ('guest-load', 'guest-buf-load'):
                        for key, at in (('loaded', 10), ('over the bus', 12)):
                            spans[key] = spans.get(key, 0) + int(p[at])
        return got, spans

    def both(self, method):
        late, spans = self.run_as(method)
        now, before = self.run_as(method, PROSPERO_GPU_LATE_SIGNAL='0')
        self.assertEqual(late, now)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertGreater(spans.get('store-later', 0), 0, spans)
            self.assertNotIn('store-later', before)

    def test_signals(self):
        self.both('signals')

    def test_many(self):
        self.both('many')

    def test_unsignalled(self):
        self.both('unsignalled')

    def test_writes(self):
        self.both('writes')

    def test_early(self):
        self.both('early')

    def test_labels(self):
        """The host GPU writes the values itself: same memory, fewer waits."""
        for method in ('signals', 'writes', 'early'):
            got, marks = self.run_as(method)
            want, before = self.run_as(method, PROSPERO_VK_LABELS='0')
            self.assertEqual(got, want)
            self.assertNotIn('guest-label', before)
            if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan' and method == 'writes':
                self.assertGreater(marks.get('guest-label', 0), ROUNDS, marks)
                self.assertLess(marks.get('cs-asked', 0), before['cs-asked'])

    def test_windows(self):
        """How far a pointer's window goes is found without reading what is there."""
        _, marks = self.run_as('windows', PROSPERO_VK_GUEST='wait',
                               PROSPERO_DIRTY_NO_VCPU='1')
        self.assertLess(marks.get('timeline-wait', 0), WINDOW_TURNS // 2, marks)

    def test_branches(self):
        """What only a branch that is not taken loads is not read: half of the
        pointers lead nowhere, and healthy() finds no dispatch run in software."""
        self.run_as('not_taken')
        self.run_as('taken')

    def test_loaded(self):
        """A program loads by itself what only it uses, once the CPU has waited."""
        got, marks = self.run_as('loaded')
        want, before = self.run_as('loaded', PROSPERO_VK_CS_LOADS='0')
        self.assertEqual(got, want)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertNotIn('cs-loads', before)
            self.assertGreater(marks.get('cs-loads', 0), 0, marks)

    def test_counts(self):
        # wait: without guest memory on the host GPU the counts are read
        _, marks = self.run_as('counts', PROSPERO_VK_GUEST='wait')
        _, before = self.run_as('counts', PROSPERO_VK_CS_INDIRECT='0')
        self.assertNotIn('cs-indirect', before)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            # the first four show that the counts are sane
            self.assertGreaterEqual(marks.get('cs-indirect', 0), 8, marks)

    def test_clocks(self):
        """A clock does not keep what comes after it from the host GPU."""
        got, marks = self.run_as('clocks')
        want, _ = self.run_as('clocks', PROSPERO_VK_LABELS='0')
        self.assertEqual(got, want)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertGreaterEqual(marks.get('guest-label', 0), 8 * ROUNDS, marks)
            self.assertNotIn('cs-asked', marks)     # nothing was waited for

    def test_reset(self):
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        self.run_as('reset')
        self.run_as('reset', PROSPERO_VK_LABELS='0')


def load_tests(_loader, _tests, _pattern):
    return unittest.TestSuite(LateSignal(name) for name in
                              ('test_signals', 'test_many', 'test_unsignalled', 'test_labels',
                               'test_writes', 'test_early', 'test_clocks', 'test_counts', 'test_windows',
                               'test_branches', 'test_loaded', 'test_reset'))
