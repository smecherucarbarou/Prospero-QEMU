# SPDX-License-Identifier: MIT
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

from prospero.render_capture import describe
from prospero.render_trace import Observer, Streams
from prospero.run import gpu_trace_receipt


def packet(pos, words, packet_id=0, size=6):
    raw = ''.join(f'{word:08x}' for word in words)
    return (f'prospero-cp: pm4 gfx0.1.0 vmid=2 depth=1 base=0x4000 dw={size} '
            f'pos={pos} packet={packet_id} rc=1 words={raw}')


class TestTrace(unittest.TestCase):
    def test_receipt_is_opt_in_and_scoped(self):
        self.assertEqual(gpu_trace_receipt('absent', {}), {})
        env = dict(PROSPERO_GPU_TRACE_PM4='1', PROSPERO_GPU_THREAD='1')
        receipt = gpu_trace_receipt(__file__, dict(env, UNRELATED='secret'))
        self.assertEqual(receipt['graphics_environment'], env)
        self.assertEqual(receipt['qemu_sha256'], hashlib.sha256(Path(__file__).read_bytes()).hexdigest())

    def test_reuse_gap_and_fault(self):
        streams = Streams()
        head = packet(0, [0xc0012d00, 3, 2])
        tail = packet(3, [0xc0012d00, 0, 2], 1)
        self.assertIsNone(streams.feed(head))
        self.assertIsNone(streams.feed(tail.replace('pos=3', 'pos=4')))
        self.assertIsNone(streams.feed(tail))
        self.assertIsNone(streams.feed(head))
        self.assertIsNone(streams.feed(tail.replace('rc=1', 'rc=-1')))
        self.assertIsNone(streams.feed(head))
        self.assertIsNone(streams.feed(head.replace('00000003', '00000009')))
        self.assertEqual(streams.feed(tail)['events'][0]['draw'][0], 9)
        self.assertEqual(streams.stats['replaced'], 1)
        self.assertEqual(streams.stats['faults'], 1)

    def test_conditional_holes_keep_original_positions_and_only_fetched_words(self):
        stream = Streams()
        cond = [0xc0032200, 0x8000, 0, 0, 2]
        draw = [0xc0012d00, 3, 2]
        for i in range(2):
            self.assertIsNone(stream.feed(packet(7*i, cond, i, 17)))
        stream.feed('prospero-cp: draw-result packet=2 vmid=2 result=completed cb0=0xa000')
        ib = stream.feed(packet(14, draw, 2, 17))
        self.assertEqual(ib['skipped'], [dict(pos=5, dw=2), dict(pos=12, dw=2)])
        self.assertEqual(ib['data'], struct.pack('<13I', *cond, *cond, *draw))
        self.assertEqual(ib['draws'][0]['pos'], 14)
        self.assertEqual(ib['events'][0]['pos'], 14)

    def test_conditional_skip_requires_cursor_or_contiguous_ring_return(self):
        cond = packet(0, [0xc0032200, 0x8000, 0, 0, 2], 0, 7)
        ring = packet(0, [0x80000000], 1, 1).replace('depth=1', 'depth=0')
        for following in (ring.replace('packet=1', 'packet=2'), ring.replace('gfx0', 'gfx1')):
            stream = Streams()
            stream.feed(cond)
            self.assertIsNone(stream.feed(following))
        stream = Streams()
        self.assertIsNone(stream.feed(cond))
        self.assertEqual(stream.feed(ring)['skipped'], [dict(pos=5, dw=2)])
        stream.feed(cond)
        self.assertNotIn('skipped', stream.feed(packet(5, [0xc0004600, 0], 1, 7)))
        stream.feed(cond)
        self.assertIsNone(stream.feed(packet(6, [0x80000000], 1, 7)))
        self.assertEqual(stream.stats['gap'], 1)

    def test_failed_sample_retries_without_spending_success_limit(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            attempts = []

            def capture(vmid, target, fence):
                attempts.append((vmid, target, fence['expected']))
                if len(attempts) == 1:
                    raise ValueError('fence mismatch')
                return bytes(65536), {}

            obs = Observer(folder, capture, limit=1)
            draw = [0xc0012d00, 3, 2]
            release = [0xc0064900, 0, 1 << 29, 0x8000, 0, 77, 0, 0]
            lo, hi = struct.unpack('<QQ', struct.pack('<4I', *draw, release[0]))
            obs.line(f'hit name=psm-direct n=3 rdi=0x4000 rsi=0xb [rdi]={lo:#x} [rdi+8]={hi:#x}')
            obs.line('hit name=agc-direct-record n=2 [rcx]=0x4000 [rcx+8]=0xcc0000002c '
                     '[r13+0xa0]=0x500000038')
            obs.line('hit name=agc-driver-call n=5 r15=0x4 [r14]=0xf000 [r14+0x8]=0xb000 '
                     '[r14+0x10]=0x2000 [r14+0x18]=0x4000 [r13]=0x400000003 [r13+0x8]=0xb00000008')
            for i in range(3):
                obs.line(f'prospero-cp: draw-result packet={2*i} vmid=2 count=3 result=completed cb0=0xa000')
                obs.line(packet(0, draw, 2*i, 11))
                obs.line(packet(3, release, 2*i+1, 11))
            self.assertEqual(attempts, [(2, 0xa000, 77)] * 2)
            events = list(map(json.loads, (folder / 'events.jsonl').read_text().splitlines()))
            self.assertEqual([e['event'] for e in events], ['draw', 'capture-failed', 'surface'])
            self.assertEqual(events[0]['candidate_records'], [dict(hit=2, pid=56)])
            self.assertEqual(events[0]['candidate_slots'], [dict(hit=5, slot=3)])

    def test_partial_release_overwrite_does_not_consume_pending_draw(self):
        samples = []

        def capture(vmid, target, fence):
            samples.append(fence['expected'])
            return bytes(16), {}

        with tempfile.TemporaryDirectory() as tmp:
            obs = Observer(Path(tmp), capture)
            data = bytes(16)
            obs.signatures[123, 4, data].append(1)
            obs.consume(dict(data=data, queue='gfx', vmid=2, base=123, dw=4, last=6,
                             draws=[dict(pos=0, cb0=1, result='completed')],
                             events=[dict(pos=0, draw=[]),
                                     dict(pos=3, fence=16, size=8, expected=9, predicated=False),
                                     dict(pos=11, fence=20, size=4, expected=3, predicated=False),
                                     dict(pos=19, fence=20, size=4, expected=4, predicated=True)]))
            self.assertEqual(samples, [3])
            self.assertEqual(obs.streams.stats['overwritten-release'], 1)

    def test_dispatch_and_conditional_are_candidates(self):
        words = [0xc00c3f00, 0x302, 0, 0, 0, 0, 0, 0,
                 0x1000, 0, 5, 0x2000, 0, 0xf000004, 0xc0031500, 1, 2, 3, 1]
        branch, dispatch = describe(struct.pack('<19I', *words))
        self.assertEqual((branch['mode'], branch['function']), (2, 3))
        self.assertEqual(branch['arms'][1], dict(ib=0x2000, dwords=4))
        self.assertEqual(dispatch['dispatch'], (1, 2, 3, 1))
