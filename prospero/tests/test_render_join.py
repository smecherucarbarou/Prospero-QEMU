# SPDX-License-Identifier: MIT
import unittest

from prospero.render_join import correlate


def transfer(n, pid=56):
    return [
        f'hit name=psm-draw-auto n={n} [rbx+0x1d8]=0x4000',
        f'hit name=psm-span n={n} [r12+0x788]=0x4000 [r12+0x1d8]=0x4010',
        f'hit name=psm-direct n={n} rdi=0x4000 rsi=4 [rdi]=0x3c0012d00 [rdi+8]=0x8000000000000002',
        f'hit name=composite-direct n={n}',
        f'hit name=agc-direct-record n={n} [rcx]=0x4000 [rcx+8]=0xaa00000010 [r13+0xa0]={pid}',
        f'hit name=agc-driver-call n={n+10} r15=2 [r14]=0x2000 [r14+0x8]=0x4000 [r13]=0x400000003',
    ]


def fetch(i):
    head = 'prospero-cp: pm4 gfx0.0.0 vmid=2 depth=1 base=0x4000 dw=4'
    return [f'prospero-cp: draw-result packet={i} vmid=2 count=3 result=completed cb0=0x8000',
            f'{head} pos=0 packet={i} rc=1 words=c0012d000000000300000002',
            f'{head} pos=3 packet={i+1} rc=1 words=80000000']


class TestJoin(unittest.TestCase):
    def test_reuse_in_order_and_pid_from_consumer(self):
        report = correlate(transfer(1) + transfer(2, 73), fetch(5) + fetch(22))
        self.assertTrue(report['ordered'])
        a, b = report['transfers']
        self.assertTrue(a['span'])
        self.assertEqual(a['slot']['slot'], 1)
        self.assertEqual(b['record']['pid'], 73)
        self.assertEqual(b['fetch']['draws'][0]['packet'], 22)
        self.assertEqual(a['fetch']['sha256'], b['fetch']['sha256'])

    def test_missing_fetch_does_not_shift_later_submissions(self):
        report = correlate(transfer(1) + transfer(2), fetch(22))
        self.assertFalse(report['ordered'])
        self.assertNotIn('fetch', report['transfers'][0])
        self.assertEqual(report['mismatches'][0]['hits'], [1, 2])

    def test_incomplete_or_exhausted_fetch_log(self):
        for extra in (fetch(20)[:2], ['prospero-cp: pm4-budget exhausted']):
            self.assertFalse(correlate(transfer(1), fetch(5) + extra)['ordered'])

    def test_driver_sequence_without_client_probes(self):
        desc = transfer(1)[-1].replace('0x400000003', '0x400000004')
        first = [line.replace('0x4000', '0x2000') for line in fetch(1)]
        side = [line.replace('gfx0.0.0', 'gfx0.0.1') for line in fetch(3)]
        report = correlate([desc], first + side + fetch(5))
        self.assertFalse(report['ordered'])
        self.assertEqual(report['driver_slots'], 2)
        self.assertEqual(report['exact_slot_sequences'], ['gfx0.0.0'])
        for log in (fetch(1) + first, first + fetch(5) + fetch(7)):
            self.assertEqual(correlate([desc], log)['exact_slot_sequences'], [])

    def test_bad_prefix_order_and_partial_descriptor(self):
        monitor = transfer(1)
        monitor[2] = monitor[2].replace('0x3c', '0x4c')
        self.assertFalse(correlate(monitor, fetch(1))['ordered'])
        monitor = transfer(1)
        monitor.reverse()
        self.assertFalse(correlate(monitor, fetch(1))['ordered'])
        monitor = transfer(1)
        monitor[-1] = monitor[-1].replace('r15=2', 'r15=3')
        report = correlate(monitor, fetch(1))
        self.assertEqual(report['missing'], 1)
        self.assertFalse(report['ordered'])
