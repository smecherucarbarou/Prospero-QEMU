# SPDX-License-Identifier: MIT
"""VCN decode jobs: HEVC clips through the guest's rings, against FFmpeg.

Every clip in data/vcn is submitted the way kernel_1320.bin 0x5e26d0 and
libSceVdecCore do it: a message and buffers in the client's address space, an
IB of register writes in the ring's, and a fence.  The target buffers must hold
what FFmpeg's software decoder made of the same clip.
"""
import hashlib
import json
import os
import struct
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from prospero import savestate
from prospero.tests import hevc_vcn as hevc
from prospero.tests import test_gpu_dcn as dcn
from prospero.tests import test_gpu_vcn as rings

RING_VA, RING_PA, FENCE, IBS = rings.VA, rings.PA, rings.FENCE, 0x10000
VMID, VA, ROOT = 9, 0x240000000, 0x1b00000
LEAF, LEAVES, PA = 0x200000, 16, 0x04000000
JOB, BITS, TARGETS = 0x2000, 0x100000, 0x200000     # offsets from VA
JOB_BYTES = 0x2000
MSGS, MSG_BYTES = 0x40000, 0x1000                   # offsets from RING_VA
FEEDBACK, SCALING = 0x1000, 0x1800                  # in a job
SLOTS = 0x4000 // 64
FILL = 0xa5
CONTEXT_9 = [(0x1a6c0 + VMID, 7), (0x1a72b + 2 * VMID, ROOT | 5),
             (0x1a74b + 2 * VMID, 0), (0x1a76b + 2 * VMID, 0xfbfffff)]


def clip(name):
    """The pictures in decode order, and their hashes in output order."""
    info = json.loads((hevc.DATA / f'{name}.json').read_text())
    pics = list(hevc.pictures((hevc.DATA / f'{name}.hevc').read_bytes()))
    return pics, info['frames']


def planes(data, width, height, pitch, sample):
    """(visible rows as I420, everything that is not visible)"""
    rows = [data[y * pitch:(y + 1) * pitch] for y in range(height * 3 // 2)]
    row = width * sample
    luma = b''.join(r[:row] for r in rows[:height])
    uv = b''.join(r[:row] for r in rows[height:])
    pairs = memoryview(uv).cast('H' if sample == 2 else 'B')
    return (luma + bytes(pairs[::2]) + bytes(pairs[1::2]),
            b''.join(r[row:] for r in rows) + data[len(rows) * pitch:])


def shift_right(data, n):
    return struct.pack(f'<{len(data) // 2}H', *(
        v >> n for v in struct.unpack(f'<{len(data) // 2}H', data)))


@unittest.skipUnless(dcn.QEMU, 'set PROSPERO_QEMU')
class TestGpuVcnDecode(rings.TestGpuVcn):
    def start(self, **env):
        """Start the machine with PROSPERO_VCN_* set."""
        clean = {k: v for k, v in os.environ.items()
                 if not k.startswith('PROSPERO_VCN_')}
        clean.update({f'PROSPERO_VCN_{k}': str(v) for k, v in env.items()})
        with mock.patch.dict(os.environ, clean, clear=True):
            super().setUp()
        self.log = Path(self.tmpdir.name) / 'vcn.log'
        self.qmp.cmd('human-monitor-command',
                     **{'command-line': f'logfile {self.log.as_posix()}'})
        self.qmp.cmd('human-monitor-command',
                     **{'command-line': 'log unimp'})
        self.tables()
        self.seq = self.wptr = 0
        self.bits_at = BITS

    def setUp(self):
        pass                            # each test calls start()

    def tables(self):
        """The client's VMID; its leaves are in reverse order in memory."""
        pd1, pd0 = ROOT + 0x1000, ROOT + 0x2000
        self.qt.write_mem(ROOT, bytes(0x3000))
        self.qt.writeq(ROOT + ((VA >> 39) & 511) * 8, pd1 | 5)
        self.qt.writeq(pd1 + ((VA >> 30) & 511) * 8, pd0 | 5)
        for i in range(LEAVES):
            self.qt.writeq(pd0 + (((VA >> 21) & 511) + i) * 8,
                           self.pa(i * LEAF) | (1 << 54) | 0x77)
        for idx, value in CONTEXT_9:
            self.reg(idx, value)

    @staticmethod
    def pa(off):
        return PA + (LEAVES - 1 - off // LEAF) * LEAF + off % LEAF

    def put(self, off, data):
        while data:
            n = min(len(data), LEAF - off % LEAF)
            self.qt.write_mem(self.pa(off), data[:n])
            off, data = off + n, data[n:]

    def get(self, off, size):
        out = b''
        while size:
            n = min(size, LEAF - off % LEAF)
            out += self.qt.read_mem(self.pa(off), n)
            off, size = off + n, size - n
        return out

    def queue(self, buffers, vmid=VMID):
        """Write one job; buffers is [(IB command, offset from VA)].

        The message (command 0) is the driver's: its offset is from RING_VA.
        """
        self.seq += 1
        ib = [(0x1fd, vmid)]
        for cmd, off in buffers:
            at = (VA if cmd else RING_VA) + off
            ib += [(0x504, at & 0xffffffff), (0x505, at >> 32), (0x503, cmd)]
        ib += [rings.NOP] * (32 - len(ib))
        ib_off = IBS + self.wptr * 4
        fence = RING_VA + FENCE
        ring = [(0x5a7, (RING_VA + ib_off) & 0xffffffff),
                (0x5a6, RING_VA >> 32), (0x1e2, 0x40), rings.NOP,
                (0x1fd, self.seq), (0x504, fence & 0xffffffff),
                (0x505, fence >> 32), (0x503, 0x80000000), (0x1bf, 0)]
        ring += [rings.NOP] * (32 - len(ring))
        for off, pairs in ((ib_off, ib), (self.wptr * 4, ring)):
            self.qt.write_mem(RING_PA + off, struct.pack(
                '<64I', *[x for pair in pairs for x in pair]))
        self.wptr = (self.wptr + 64) % (SLOTS * 64)
        return self.seq

    def ring(self):
        self.reg(rings.WPTR, self.wptr)
        self.assertEqual(self.reg(rings.RPTR), self.wptr)

    def last(self):
        return self.fence()[0]

    def wait(self, seq, limit=20):
        end = time.monotonic() + limit
        while self.last() < seq:
            self.assertLess(time.monotonic(), end, 'no fence')
            time.sleep(0.002)

    def message(self, msg, slot=None):
        off = MSGS + (self.seq % 100 if slot is None else slot) * MSG_BYTES
        self.qt.write_mem(RING_PA + off, msg)
        return off

    def control(self, msg):
        self.queue([(0, self.message(msg))])
        self.ring()

    def layout(self, pic, to8=False):
        """pitch in bytes, bytes per sample, size of a target buffer"""
        sample = 2 if pic.bit_depth > 8 and not to8 else 1
        pitch = (pic.width * sample + 255) & ~255
        return pitch, sample, pitch * pic.height * 3 // 2 + 256

    def submit(self, pic, target, handle=0x51, patch=(), lead=b'', tail=b'',
               stale=0, drop=(), bits=None, slot=None, **kw):
        """Queue one picture.  patch: [(offset in the message, bytes)]."""
        pitch, sample, size = self.layout(pic)
        job = JOB + self.seq % 100 * JOB_BYTES
        data = lead + (pic.bitstream if bits is None else bits) + tail
        data += bytes(-len(data) % 64)
        msg = bytearray(pic.message(
            handle=handle, feedback_number=self.seq, dt_pitch=pitch // sample,
            dt_chroma=pitch * pic.height, stale_codes=stale, **kw))
        struct.pack_into('<I', msg, 0x58, len(data))
        for off, value in patch:
            msg[off:off + len(value)] = value
        self.put(job + FEEDBACK, struct.pack('<I', 0x800) + bytes(0x7fc))
        self.put(job + SCALING, pic.scaling)
        self.put(self.bits_at, data)
        self.put(target, bytes([FILL]) * size)
        buffers = [(0, self.message(bytes(msg), slot)), (0x200, self.bits_at), (4, target),
                   (6, job + FEEDBACK), (0x408, job + SCALING)]
        self.bits_at += len(data)
        self.assertLess(self.bits_at, TARGETS)
        return self.queue([b for b in buffers if b[0] not in drop])

    def picture(self, pic, target, msb=True):
        """The picture as FFmpeg writes it (yuv420p or yuv420p10le)."""
        pitch, sample, size = self.layout(pic)
        shown, rest = planes(self.get(target, size), pic.width, pic.height,
                             pitch, sample)
        self.assertEqual(rest, bytes([FILL]) * len(rest), 'outside the picture')
        return shift_right(shown, 6) if sample == 2 and msb else shown

    def check(self, pic, target, frames, **kw):
        self.assertIsNotNone(pic.output_index)
        got = hashlib.sha256(self.picture(pic, target, **kw)).hexdigest()
        self.assertEqual(got, frames[pic.output_index],
                         f'POC {pic.poc}, output {pic.output_index}')

    def untouched(self, pic, target):
        size = self.layout(pic)[2]
        self.assertEqual(self.get(target, size), bytes([FILL]) * size)

    def logged(self):
        return self.log.read_text(errors='replace')

    def test_clips(self):
        self.start()
        for n, name in enumerate(hevc.CLIPS):
            with self.subTest(clip=name):
                pics, frames = clip(name)
                handle = 0x100 + n
                self.control(hevc.create_message(handle, pics[0].width,
                                                 pics[0].height))
                if name in ('main_b', 'main10_b', 'main_tools'):
                    order = [p.output_index for p in pics]
                    self.assertNotEqual(order, sorted(order))
                for pic in pics:
                    # The chroma or luma plane crosses a leaf.
                    target = TARGETS + LEAF - 0x8000
                    seq = self.submit(pic, target, handle)
                    self.ring()
                    self.assertEqual(self.last(), seq)
                    self.check(pic, target, frames)
                self.control(hevc.destroy_message(handle))
                self.assertIn(f'stream 0x{handle:x} closed: {len(pics)} '
                              'pictures, 0 skipped', self.logged())

    def test_main10_output_formats(self):
        self.start()
        pics, frames = clip('main10_b')
        target = TARGETS
        for pic in pics:
            self.submit(pic, target, msb_mode=0)
            self.ring()
            self.check(pic, target, frames, msb=False)
        ten = [self.submit(p, target) and (self.ring(), self.picture(p, target))
               for p in pics[:3]]
        for pic, (_, want) in zip(pics, ten):
            pitch, _, size = self.layout(pic, to8=True)
            self.submit(pic, target, 0x52, patch=[
                (0xe4 + 0xf0, b'\5\5'), (0x70, struct.pack('<I', pitch)),
                (0x88, struct.pack('<I', pitch * pic.height))])
            self.ring()
            got, _ = planes(self.get(target, size), pic.width, pic.height,
                            pitch, 1)
            self.assertEqual(got, bytes(
                min((v + 2) >> 2, 255)
                for v in struct.unpack(f'<{len(want) // 2}H', want)))

    def test_thread_publishes_a_fence_only_after_the_picture(self):
        self.start(THREAD=1)
        pics, frames = clip('main_b')
        size = (self.layout(pics[0])[2] + 0xfff) & ~0xfff
        targets = [TARGETS + i * size for i in range(len(pics))]
        for pic, target in zip(pics, targets):
            self.submit(pic, target)
        self.ring()                     # all in one doorbell
        done, end = 0, time.monotonic() + 30
        while done < len(pics):
            self.assertLess(time.monotonic(), end, 'no fence')
            now = self.last()
            for i in range(done, now):
                self.check(pics[i], targets[i], frames)
            done = now

    def test_reset_stop_and_restart_with_jobs_in_the_queue(self):
        self.start(THREAD=1)
        pics, frames = clip('main_b')

        def fill():
            for pic in pics:
                self.submit(pic, TARGETS)
            self.ring()
            return self.seq

        # The driver waits for these fences without a time limit.
        seq = fill()
        self.reg(0x8060, 8)
        self.assertEqual(self.last(), seq)
        self.boot()
        seq = fill()
        self.qmp.cmd('stop')
        self.assertEqual(self.last(), seq)
        self.check(pics[-1], TARGETS, frames)
        self.qmp.cmd('cont')
        fill()
        self.qmp.cmd('system_reset')
        self.qmp.cmd('query-status')
        self._init_gpu_pci()
        before = self.last()
        time.sleep(0.2)
        self.assertEqual(self.last(), before)
        self.map(RING_PA)
        for idx, value in [(0x8063, rings.VMID), (0x8428, RING_VA >> 32),
                           (0x8429, RING_VA & 0xffffffff),
                           (rings.CNTL, 0x01000810), *CONTEXT_9]:
            self.reg(idx, value)
        self.boot()
        self.wptr = 0
        self.wait(fill())
        self.check(pics[-1], TARGETS, frames)

    def test_bitstream_between_old_data(self):
        self.start()
        pics, frames = clip('main_tools')
        for i, pic in enumerate(pics[:8]):
            old = pics[i - 1].bitstream if i else b'\0\0\1\x26\1\xff\xff'
            lead = (b'\x80\0\0\1\x02\1\xd0\0\0\1' + old)[:7 + 9 * (i & 3)]
            stale = lead.count(b'\0\0\1')
            # AUD, SEI and an older slice follow or precede the picture.
            self.submit(pic, TARGETS, lead=lead, stale=stale,
                        tail=b'\0\0\1\x46\1\x50' + old[:40])
            self.ring()
            self.check(pic, TARGETS, frames)

    def test_every_message_at_one_address(self):
        """As the driver does; the last one is overwritten while it waits."""
        self.start()
        pics, frames = clip('main_b')
        for pic in pics:
            seq = self.submit(pic, TARGETS, slot=0)
            self.reg(rings.WPTR, self.wptr)
            self.message(bytes(MSG_BYTES), 0)
            self.wait(seq)
            self.check(pic, TARGETS, frames)

    def test_two_streams_at_once(self):
        self.start()
        a, b = clip('main_b'), clip('main10_b')
        for one, two in zip(a[0], b[0]):
            self.submit(one, TARGETS, 0x61)
            self.submit(two, TARGETS + LEAF, 0x62)
            self.ring()
            self.check(one, TARGETS, a[1])
            self.check(two, TARGETS + LEAF, b[1])

    def test_jobs_without_a_picture_are_retired(self):
        self.start()
        pics, frames = clip('main_b')
        key = pics[0]
        u32 = struct.Struct('<I').pack
        cases = {
            'tiled target': dict(tiling=2, array=2),
            'not HEVC': dict(patch=[(0x10, u32(7))]),
            'no HEVC slice': dict(bits=os.urandom(4096).replace(b'\0', b'\1')),
            'target or bitstream missing': dict(drop=(4,)),
            'message out of range': dict(patch=[(0xe4 + 0xd, b'\x40')]),
            'target pitch': dict(patch=[(0x70, u32(64))]),
            'message type': dict(patch=[(4, u32(9))]),
            'format not supported': dict(patch=[(0xe4 + 8, b'\2')]),
            'huge size': dict(patch=[(0x18, u32(0xfffffff8))]),
            'bitstream size': dict(patch=[(0x58, u32(0xffffffff))]),
            'no message': dict(drop=(0,)),
        }
        for name, args in cases.items():
            with self.subTest(name=name):
                seq = self.submit(key, TARGETS, 0x71, **args)
                self.ring()
                self.assertEqual(self.last(), seq)
                self.untouched(key, TARGETS)
                if name not in ('no message', 'huge size', 'bitstream size'):
                    self.assertIn(f'no picture: {name}', self.logged())
        # Buffers outside the client's address space, and another VMID.
        seq = self.queue([(0, 0x3f000000), (4, TARGETS)])
        self.queue([(0, MSGS), (4, TARGETS)], vmid=3)
        self.ring()
        self.assertEqual(self.last(), seq + 1)
        self.untouched(key, TARGETS)
        for pic in pics:
            self.submit(pic, TARGETS, 0x71)
            self.ring()
            self.check(pic, TARGETS, frames)

    def test_no_picture_without_its_references(self):
        self.start()
        pics, frames = clip('main_b')
        second = next(i for i, p in enumerate(pics) if i and not p.refs)
        for i, pic in enumerate(pics):
            if i == 0:
                continue
            seq = self.submit(pic, TARGETS)
            self.ring()
            self.assertEqual(self.last(), seq)
            if i < second:
                self.untouched(pic, TARGETS)
            else:
                self.check(pic, TARGETS, frames)

    def test_decoder_off(self):
        self.start(DECODE=0)
        pics, _ = clip('main_b')
        for pic in pics[:3]:
            seq = self.submit(pic, TARGETS)
            self.ring()
            self.assertEqual(self.last(), seq)
            self.untouched(pic, TARGETS)

    def test_trace(self):
        pics, frames = clip('main_b')
        for decode in (1, 0):
            with self.subTest(decode=decode), \
                    tempfile.TemporaryDirectory() as out:
                self.start(TRACE=out, TRACE_JOBS=2, TRACE_PIC=1, DECODE=decode)
                self.control(hevc.create_message(0x51, 416, 240))
                for pic in pics[:3]:
                    self.submit(pic, TARGETS)
                    self.ring()
                names = {'ib', 'msg', 'feedback', 'scaling', 'bits'}
                want = {'job-0000-ib.bin', 'job-0000-msg.bin'}
                want |= {f'job-000{i}-{n}.bin' for i in (1, 2) for n in names}
                if decode:
                    want |= {f'job-000{i + 1}-poc{pics[i].poc}.yuv'
                             for i in (0, 1)}
                self.assertEqual({p.name for p in Path(out).iterdir()}, want)
                bits = Path(out, 'job-0001-bits.bin').read_bytes()
                self.assertEqual(bits[:len(pics[0].bitstream)],
                                 pics[0].bitstream)
                if decode:
                    nv12 = Path(out, f'job-0001-poc{pics[0].poc}.yuv')
                    shown, _ = planes(nv12.read_bytes(), 416, 240, 416, 1)
                    self.assertEqual(hashlib.sha256(shown).hexdigest(),
                                     frames[pics[0].output_index])
                self.assertIn('trace 1: seq=2 vmid=9 type=1 stream=0x10 '
                              '416x240 pitch=512 tiling=0 array=0 field=0 '
                              'luma=0x0 chroma=0x1e000', self.logged())
                self._cleanup()

    def test_saved_state(self):
        self.start(THREAD=1)
        pics, frames = clip('main_b')
        second = next(i for i, p in enumerate(pics) if i and not p.refs)
        for pic in pics[:4]:
            self.submit(pic, TARGETS)
        self.ring()
        self.qmp.cmd('stop')
        self.check(pics[3], TARGETS, frames)
        with tempfile.TemporaryDirectory() as scratch:
            bundle = Path(scratch)
            stream = savestate.save_stream(self.qmp, bundle / savestate.STREAM,
                                           60)
            self._cleanup()
            target = TestGpuVcnDecode()
            target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
            try:
                with mock.patch.dict(os.environ, PROSPERO_VCN_THREAD='1'):
                    dcn.TestProsperoGpuDcn.setUp(target)
                savestate.restore_stream(target.qmp, bundle, stream, 60)
                target.seq, target.wptr = self.seq, self.wptr
                target.bits_at = self.bits_at
                target.check(pics[3], TARGETS, frames)
                target.qmp.cmd('cont')
                for i, pic in enumerate(pics[4:], 4):
                    seq = target.submit(pic, TARGETS)
                    target.ring()
                    target.wait(seq)
                    if i < second:      # the references were not saved
                        target.untouched(pic, TARGETS)
                    else:
                        target.check(pic, TARGETS, frames)
            finally:
                target.doCleanups()


def load_tests(loader, tests, pattern):
    """The base classes are only fixtures here; their tests run elsewhere."""
    return unittest.TestSuite(
        TestGpuVcnDecode(n) for n in loader.getTestCaseNames(TestGpuVcnDecode)
        if n in TestGpuVcnDecode.__dict__)


if __name__ == '__main__':
    unittest.main()
