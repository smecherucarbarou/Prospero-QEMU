# SPDX-License-Identifier: MIT
"""Compute dispatches that are submitted without waiting for the host GPU.

The command processor runs ahead of the host GPU; what a dispatch has to copy
to guest memory is queued. Nothing may see that memory before it is there: not
a fence or an event, not a CPU that polls the result itself, and not the
passes, copies and draws that follow. The compute buffer and image chain cases
run here again with nothing kept on the host GPU, so that every dispatch has a
write-back to queue.

qtest reads of guest RAM bypass the GPU model: they show what the CPU sees.
"""
from array import array
import os
import time
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cs_buffers as base
from prospero.tests import test_gpu_cs_image_chain as chain

pkt3 = base.pkt3
VULKAN = os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan'

# Nothing stays on the host GPU: each dispatch's results are copied back.
WRITE_BACK = {'PROSPERO_VK_CS_KEEP_BUF': '0', 'PROSPERO_VK_CS_KEEP_IMG': '0'}

HIGH = 0x200000                         # a second 2 MiB leaf, behind the window
ROOT2 = 0x1400000                       # a second page table for VMID 2
TAIL = base.BUF + 12 * 0x20000          # what follows the parts, to the window's end
PARTS = 12                              # buffers of the fence cases
PART = 0x20000                          # bytes each, from base.BUF
GROUPS = PART // 4 // 64
FLAG = base.FENCE + 0x100


class CsAsync(base.CsBuffers):
    nparts = PARTS

    def setUp(self):
        with patch.dict(os.environ, dict(WRITE_BACK, PROSPERO_GPU_PROF='1')):
            super().setUp()

    def parts(self, seed):
        return [self.fill(base.BUF + i * PART, PART // 4, seed=seed + i)
                for i in range(self.nparts)]

    def dispatch_parts(self, data, add):
        """One dispatch over each buffer: none waits for another's result."""
        words = []
        for i, part in enumerate(data):
            words += self.dispatch(add + i, first=0, groups=GROUPS,
                                   off=base.BUF + i * PART, records=PART // 4)
            base.added(part, add + i, 0, GROUPS)
        return words + self.partial_flush()

    def poll(self, condition, what):
        """Like wait_for(), for a queue that may be waiting on the test."""
        end = time.monotonic() + 30
        while time.monotonic() < end:
            if condition():
                return
            self.qt.clock_step(10 ** 7)         # the CP polls on virtual time
        self.fail('%s: %r' % (what, self.state()['cp']))

    def signalled_after_results(self, signal, value):
        """Run dispatches and a signal; at the signal, the results are there."""
        for turn in range(6):
            data = self.parts(seed=100 * turn)
            words = self.dispatch_parts(data, 0x01000000 * (turn + 1)) + signal()
            self.submit_ib(words)
            end = time.monotonic() + 30
            while self.dword(base.FENCE) != value():
                self.assertLess(time.monotonic(), end, self.state()['cp'])
            # The newest result first: it is the last to be written.
            last = base.BUF + PARTS * PART - 4
            self.assertEqual(self.dword(last), data[-1][-1], 'signalled before the last result')
            for i, part in enumerate(data):
                self.check(base.BUF + i * PART, part)
            self.wait_idle()
        self.healthy()
        if VULKAN:
            # The case means something only if the dispatches did not wait.
            self.assertIn(' submit=', self.log.read_text(errors='replace'))

    def test_release_mem_after_results(self):
        self.signalled_after_results(self.release, lambda: self.fence_seq)

    def test_event_write_eop_after_results(self):
        def event_write_eop():
            self.fence_seq += 1
            # CACHE_FLUSH_AND_INV_TS_EVENT, 32 bits of data
            return pkt3(0x47, [0x514, self.va + base.FENCE, 1 << 29, self.fence_seq, 0])

        self.signalled_after_results(event_write_eop, lambda: self.fence_seq)

    def test_lod_report_after_results(self):
        def lod_report():
            # before the IB is submitted: the last turn's report is not this one's
            self.qt.write_mem(self.pa + base.FENCE, bytes(4))
            return pkt3(0x8e, [64, self.va + base.FENCE, 0, 0])

        self.signalled_after_results(lod_report, lambda: 1)

    def test_write_data_after_results(self):
        def write_data():
            self.fence_seq += 1
            return base.ib.write_data(self.va + base.FENCE, self.fence_seq)

        self.signalled_after_results(write_data, lambda: self.fence_seq)

    def test_cpu_polls_result(self):
        """No signal: the CPU reads the result, then lets the queue go on."""
        data = self.parts(seed=7)
        self.qt.write_mem(self.pa + FLAG, bytes(4))
        words = self.dispatch_parts(data, 17)
        # WAIT_REG_MEM: until the dword at FLAG is 1
        words += pkt3(0x3c, [0x13, self.va + FLAG, 0, 1, 0xffffffff, 4])
        later = [array('I', part) for part in data]
        words += self.dispatch_parts(later, 1000) + self.release()
        self.submit_ib(words)
        last = base.BUF + PARTS * PART - 4
        self.poll(lambda: self.dword(last) == data[-1][-1], 'the CPU never got the result')
        for i, part in enumerate(data):
            self.check(base.BUF + i * PART, part)
        self.assertNotEqual(self.dword(base.FENCE), self.fence_seq)
        self.qt.write_mem(self.pa + FLAG, (1).to_bytes(4, 'little'))
        self.poll(lambda: self.dword(base.FENCE) == self.fence_seq, 'no fence')
        for i, part in enumerate(later):
            self.check(base.BUF + i * PART, part)
        self.healthy()

    # -- results that cannot be written ----------------------------------

    def map_high(self, root, writable):
        """A table of VMID 2: the window, and a leaf behind it."""
        self.qt.writeq(root, (root + 0x1000) | 5)
        self.qt.writeq(root + 0x1008, (root + 0x2000) | 5)
        self.qt.writeq(root + 0x2000, self.pa | (1 << 54) | 0x77)
        leaf = (self.pa + HIGH) | (1 << 54) | (0x77 if writable else 0x37)
        self.qt.writeq(root + 0x2008, leaf)

    def failed_dispatch(self, words):
        """The queue stops, and no fence says that the dispatch worked."""
        self.submit_ib(words + self.partial_flush() + self.release())
        self.poll(lambda: self.state()['cp']['blocked_queues'] == 1,
                  'the failure went unnoticed')
        time.sleep(.2)
        self.assertNotEqual(self.dword(base.FENCE), self.fence_seq)

    def high_dispatch(self):
        self.pair(0x292b + 4, (self.va >> 12) + 1023)
        data = self.fill(HIGH, PART // 4, seed=13)
        return data, self.dispatch(29, first=0, groups=GROUPS, off=HIGH, records=PART // 4)

    def test_write_back_fault(self):
        """The output is read-only from the start."""
        self.map_high(0x1000000, writable=False)
        data, words = self.high_dispatch()
        self.failed_dispatch(words)
        self.check(HIGH, data)

    @unittest.skipUnless(VULKAN, 'only a queued write-back comes after the dispatch')
    def test_queued_write_back_fault(self):
        """The output turns read-only while its write-back is still queued."""
        self.map_high(0x1000000, writable=True)
        self.map_high(ROOT2, writable=False)
        data, words = self.high_dispatch()
        # SET_CONFIG_REG: VMID 2's page table base, without touching memory
        words += pkt3(0x68, [0x28ef - 0x2000, ROOT2 | 5, 0])
        self.failed_dispatch(words)
        self.check(HIGH, data)
        # The write, not the dispatch's read before it, met the new table.
        self.assertIn('translate fail va=0x40200000 wr=1', self.log.read_text(errors='replace'))

    # -- device reset ----------------------------------------------------

    def reset_mid_run(self):
        """Reset the machine while a run holds results it has not signalled."""
        data = self.parts(seed=21)
        original = [array('I', part) for part in data]
        words = self.dispatch_parts(data, 31)
        self.fill(TAIL, 0x10000, seed=40)
        for _ in range(300):                # slow enough to be running still
            words += self.dispatch(1, first=0, groups=1024, off=TAIL, records=0x10000,
                                   code=base.LOOP_CODE) + self.partial_flush()
        self.submit_ib(words + self.release())
        self.poll(lambda: self.state()['cp']['dispatches'] >= self.nparts + 3, 'did not start')
        self.qmp.cmd('system_reset')
        self.assertNotEqual(self.dword(base.FENCE), self.fence_seq, 'the reset came too late')
        if VULKAN:
            # Nothing was signalled: the reset drops what the host GPU held.
            for i, part in enumerate(original):
                self.check(base.BUF + i * PART, part)
        # Once the reset is done, nothing of the old run may write memory.
        size = TAIL - base.BUF + 0x10000 * 4
        marked = base.pattern(size // 4, seed=77)
        self.qt.write_mem(self.pa + base.BUF, marked.tobytes())
        self.qt.write_mem(self.pa + base.FENCE, bytes(4))
        time.sleep(1)
        self.check(base.BUF, marked)
        self.assertEqual(self.dword(base.FENCE), 0)
        # Nor when the GPU is next used: a new run's fence stores what the
        # host still holds.
        self._init_gpu_pci()
        self.map_vmid2()
        self.wp = None
        self.fenced(base.ib.write_data(self.va + base.LABEL, 1))
        self.check(base.BUF, marked)

    def test_reset_with_queued_results(self):
        self.reset_mid_run()

    def test_queued_over_queued(self):
        """A second round over the same buffers lands after the first."""
        data = self.parts(seed=9)
        words = self.dispatch_parts(data, 5)
        words += self.dispatch_parts(data, 9)
        self.fenced(words)
        for i, part in enumerate(data):
            self.check(base.BUF + i * PART, part)
        self.healthy()

    def test_more_than_the_queue_holds(self):
        data = self.parts(seed=11)
        words = []
        for turn in range(4):               # 48 dispatches before the fence
            words += self.dispatch_parts(data, 100 * turn + 1)
        self.fenced(words)
        for i, part in enumerate(data):
            self.check(base.BUF + i * PART, part)
        self.healthy()


class CsAsyncKept(CsAsync):
    """The reset case with the results in buffers kept on the host GPU."""

    nparts = 6                          # they and the tail fit in the kept slots

    def setUp(self):
        base.CsBuffers.setUp(self)

    def test_reset_with_kept_results(self):
        self.reset_mid_run()


class CsBuffersQueued(base.CsBuffers):
    """test_gpu_cs_buffers, every buffer written back through the queue."""

    def setUp(self):
        with patch.dict(os.environ, WRITE_BACK):
            super().setUp()

    def assert_kept(self):
        """Nothing is kept here."""


class CsImageChainQueued(chain.CsImageChain):
    """test_gpu_cs_image_chain, every image written back through the queue."""

    def setUp(self):
        with patch.dict(os.environ, WRITE_BACK):
            super().setUp()

    def expect_write_backs(self, *sizes):
        """Which passes write back is test_gpu_cs_image_chain's subject."""

    def untouched(self, *images):
        """They are all written back here."""


def load_tests(loader, _tests, _pattern):
    own = [name for name in loader.getTestCaseNames(CsAsync)
           if name in CsAsync.__dict__]
    # The cases that count what was kept on the host GPU do not apply.
    buffers = [name for name in loader.getTestCaseNames(CsBuffersQueued)
               if name.startswith('test_cs_') and '_reuse' not in name]
    images = ('test_chain', 'test_cpu_write', 'test_other_view', 'test_partial_store',
              'test_store_over_target')
    suite = unittest.TestSuite(CsAsync(name) for name in own)
    suite.addTest(CsAsyncKept('test_reset_with_kept_results'))
    suite.addTests(CsBuffersQueued(name) for name in buffers)
    suite.addTests(CsImageChainQueued(name) for name in images)
    return suite


if __name__ == '__main__':
    unittest.main()
