# SPDX-License-Identifier: MIT
"""Live QEMU compute-dispatch checks: guest memory stays right across buffers.

Hand-assembled wave32 shaders add a constant to a structured buffer in VMID 2.
The device may keep written buffers on the host between dispatches; every
check reads guest RAM at a point where the GPU result must be visible there:
a fence, a CP label, an idle ring, another engine or packet reading it.
"""
from array import array
import os
import re
import tempfile
import time
import unittest
from unittest.mock import patch

from prospero.render_capture import untile_sw27

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_engine as eng

pkt3 = ib.pkt3

# VMID 2 window (one 2 MiB leaf), offsets from its base.
CODE = 0x10000
LOOP_CODE = 0x10100
LONG_CODE = 0x10200
COUNT_CODE = 0x10900
COPY_CODE = 0x10a00
LABEL_CODE = 0x10c00
VS, PS_RED, PS_GREEN = 0x3000, 0x3100, 0x3200
TARGET = 0x100000          # 256x256, 4 bytes, SW_64KB_R_X (27)
TARGET_COPY = 0x140000
FENCE = 0x12000
LABEL = 0x12040
PEEK = 0x12080
ARGS = 0x14000
BUF = 0x40000
BUF2 = 0xb0000
MANY = 0x130000            # 12 buffers, 64 KiB apart

RECORDS = 102000           # 408000 bytes
FIRST = 100
GROUPS = 250               # records FIRST .. FIRST + 16000 of RECORDS
PA2 = 0x2200000            # second backing for the remap test
SDMA_RING = 0x3100000      # eng.RING is the page-table root here
SDMA_WB = 0x3200000
SDMA_FENCE = 0x3300000
SDMA_DST = 0x3400000

# local_size 64x1x1; s0-s3 V#, s4 addend, s5 first record, s6 TGID_X, v0 local id
SHADER = [
    0x8f078606,              # s_lshl_b32 s7, s6, 6
    0x4a020007,              # v_add_nc_u32 v1, s7, v0
    0x4a020205,              # v_add_nc_u32 v1, s5, v1
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0x4a040404,              # v_add_nc_u32 v2, s4, v2
    0xe0702000, 0x80000201,  # buffer_store_dword v2, v1, s[0:3], 0 idxen
    0xbf810000,              # s_endpgm
]

# The same, adding s4 three times in a counted loop.
LOOP_SHADER = [
    0x8f078606,              # s_lshl_b32 s7, s6, 6
    0x4a020007,              # v_add_nc_u32 v1, s7, v0
    0x4a020205,              # v_add_nc_u32 v1, s5, v1
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0xbe880383,              # s_mov_b32 s8, 3
    0x4a040404,              # loop: v_add_nc_u32 v2, s4, v2
    0x81888108,              # s_sub_i32 s8, s8, 1
    0xbf078008,              # s_cmp_lg_u32 s8, 0
    0xbf85fffc,              # s_cbranch_scc1 loop (-4)
    0xe0702000, 0x80000201,  # buffer_store_dword v2, v1, s[0:3], 0 idxen
    0xbf810000,              # s_endpgm
]


# Stores first, then counts past the host loop budget (65536 iterations) but
# well inside the interpreter's step limit.
LONG_SHADER = SHADER[:-1] + [
    0xbe8803ff, 100000,      # s_mov_b32 s8, 100000
    0x81888108,              # loop: s_sub_i32 s8, s8, 1
    0xbf078008,              # s_cmp_lg_u32 s8, 0
    0xbf85fffd,              # s_cbranch_scc1 loop (-3)
    0xbf810000,              # s_endpgm
]

# The same with as many turns as it adds.
COUNT_SHADER = SHADER[:-1] + [0xbe880304] + LONG_SHADER[-4:]     # s_mov_b32 s8, s4

# s0-s3 V# read, s4-s7 V# written, s8 first record, s9 TGID_X
COPY_SHADER = [
    0x8f0a8609,              # s_lshl_b32 s10, s9, 6
    0x4a02000a,              # v_add_nc_u32 v1, s10, v0
    0x4a020208,              # v_add_nc_u32 v1, s8, v1
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0xe0702000, 0x80010201,  # buffer_store_dword v2, v1, s[4:7], 0 idxen
    0xbf810000,              # s_endpgm
]

# The draw of test_gpu_scanout_image: a fullscreen triangle chosen by vertex id.
VERTEX_SHADER = [
    0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2, 0x7e0a02ff, 0x40400000,
    0x7d840081, 0x02020b01, 0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201,
    0xbf810000]
PIXEL_SHADERS = [(PS_RED, 0x01000001), (PS_GREEN, 0x01000100)]
RED_TEXEL, GREEN_TEXEL = 0xffff0000, 0xff00ff00
PS_READ = 0x3300
# grey: the low byte of record s4 of the buffer at s[0:3]
READ_SHADER = [
    0x7e020204,              # v_mov_b32 v1, s4
    0xe0302000, 0x80000201,  # buffer_load_dword v2, v1, s[0:3], 0 idxen
    0xbf8c3f70,              # s_waitcnt vmcnt(0)
    0x7e042302,              # v_cvt_f32_ubyte0 v2, v2
    0x100404ff, 0x3b808081,  # v_mul_f32 v2, 1 / 255, v2
    0x7e0602f2,              # v_mov_b32 v3, 1.0
    0xf800080f, 0x03020202,  # exp mrt0 v2, v2, v2, v3 done
    0xbf810000]


def pattern(n, seed=0):
    return array('I', ((i * 2654435761 + seed * 40503 + 12345) & 0xffffffff
                       for i in range(n)))


def added(data, add, first, groups, offset=0):
    """What one dispatch leaves behind; offset is the V# base in dwords."""
    for i in range(offset + first, offset + first + groups * 64):
        data[i] = (data[i] + add) & 0xffffffff


class CsBuffers(ib.TestNestedIb):
    worker = '1'

    def setUp(self):
        name, env = self._testMethodName, {}
        if '_lazy_' in name:
            env.update(PROSPERO_VK_LAZY_WB='1' if name.endswith('_lazy_on') else 'fence',
                       PROSPERO_VK_LAZY_MIN='0')
        if name.endswith('_no_reads'):
            env['PROSPERO_VK_LABEL_READS'] = '0'
        if '_reuse' in name:
            env['PROSPERO_GPU_PROF'] = '1'
        if '_trust' in name:
            env.update(PROSPERO_VK_CS_TRUST='4', PROSPERO_GPU_PROF='1')
        if '_larger_' in name:
            env.update(PROSPERO_VK_CS_KEEP_MIN='0', PROSPERO_DIRTY_NO_VCPU='1')
        if name.endswith('_keep_off'):
            env['PROSPERO_VK_CS_KEEP_BUF'] = '0'
        with patch.dict(os.environ, env):
            super().setUp()
        self.draws = 0
        self.qt.sock.settimeout(60)        # worker 0 runs a submission inside one write
        self.va, self.pa = self.map_vmid2()
        self.load_shaders(self.pa)
        self.wp = None
        self.fence_seq = 0
        self.count = 0

    # -- guest memory ----------------------------------------------------

    def load_shaders(self, pa):
        self.qt.write_mem(pa + CODE, eng.pack(SHADER))
        self.qt.write_mem(pa + LOOP_CODE, eng.pack(LOOP_SHADER))
        self.qt.write_mem(pa + LONG_CODE, eng.pack(LONG_SHADER))
        self.qt.write_mem(pa + COUNT_CODE, eng.pack(COUNT_SHADER))
        self.qt.write_mem(pa + COPY_CODE, eng.pack(COPY_SHADER))
        self.qt.write_mem(pa + VS, eng.pack(VERTEX_SHADER))
        self.qt.write_mem(pa + PS_READ, eng.pack(READ_SHADER))
        for off, channels in PIXEL_SHADERS:
            self.qt.write_mem(pa + off, eng.pack([
                0x7e000280, 0x7e0202f2, 0xf800080f, channels, 0xbf810000]))

    def fill(self, off, records=RECORDS, seed=0):
        data = pattern(records, seed)
        self.qt.write_mem(self.pa + off, data.tobytes())
        return data

    def check(self, off, expected, pa=None):
        got = array('I', self.qt.read_mem((pa or self.pa) + off, len(expected) * 4))
        if got != expected:
            bad = [i for i in range(len(expected)) if got[i] != expected[i]]
            i = bad[0]
            self.fail('buffer +0x%x: %d wrong dwords, first at [%d] expected 0x%08x '
                      'got 0x%08x, last at [%d]; cp %r' %
                      (off, len(bad), i, expected[i], got[i], bad[-1], self.state()['cp']))

    def dword(self, off):
        return int.from_bytes(self.qt.read_mem(self.pa + off, 4), 'little')

    # -- PM4 -------------------------------------------------------------

    def set_sh(self, reg, *values):
        return pkt3(0x76, [reg - 0x2c00, *values])

    def shader_state(self, add, first, off=BUF, records=RECORDS, code=CODE):
        base = self.va + off
        vsharp = [base & 0xffffffff, (base >> 32) | (4 << 16), records, 0x14fac]
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        words += self.set_sh(0x2e13, (6 << 1) | (1 << 7))      # 6 user SGPRs, TGID_X
        words += self.set_sh(0x2e40, *vsharp, add, first)
        return words

    def dispatch(self, add, first=FIRST, groups=GROUPS, **kw):
        self.count += 1
        # COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN
        return self.shader_state(add, first, **kw) + pkt3(0x15, [groups, 1, 1, 0x8005])

    def indirect(self, add, first=FIRST, **kw):
        self.count += 1
        words = self.shader_state(add, first, **kw)
        args = pkt3(0x11, [1, self.va + ARGS, 0])
        args[0] |= 2  # SET_BASE.SHADER_TYPE = compute
        words += args
        return words + pkt3(0x16, [0, 0x8005])

    def partial_flush(self):
        return pkt3(0x46, [0x407])                             # CS_PARTIAL_FLUSH, index 4

    def release(self):
        self.fence_seq += 1
        return pkt3(0x49, [0, 1 << 29, self.va + FENCE, 0, self.fence_seq, 0, 0])

    def target_state(self):
        words = pkt3(0x76, [0x48, (self.va + VS) >> 8, 0, 0, 0])
        words += pkt3(0x69, [0x318, (self.va + TARGET) >> 8, 0, 0, 0, 0x828])
        words += pkt3(0x69, [0x3b0, 255 << 14 | 255])
        words += pkt3(0x69, [0x3b8, 27 << 14])
        return words + pkt3(0x79, [0x242, 4])

    def scissor(self, shader, x0, y0, x1, y1):
        words = pkt3(0x69, [0x0c, y0 << 16 | x0, y1 << 16 | x1])
        return words + pkt3(0x76, [8, (self.va + shader) >> 8, 0, 0, 0])

    def draw(self, shader, *rect):
        self.draws += 1
        return self.scissor(shader, *rect) + pkt3(0x2d, [3, 2])

    def ps_partial_flush(self):
        return pkt3(0x46, [0x410])                             # PS_PARTIAL_FLUSH

    # -- submission ------------------------------------------------------

    def submit_ib(self, words):
        """Run words as a VMID 2 IB; the NOP after it retires once it returns."""
        self.qt.write_mem(self.pa, eng.pack(words))
        ring = ib.indirect_buffer(self.va, (2 << 24) | len(words)) + pkt3(0x10, [0])
        if self.wp is None:
            self.gfx_submit(ring)
            self.wp = len(ring)
        else:
            self.qt.write_mem(ib.GFX_RING + self.wp * 4, eng.pack(ring))
            self.wp += len(ring)
            self.reg(ib.HQD_WPTR, self.wp)

    def wait_for(self, condition):
        end = time.monotonic() + 30
        while time.monotonic() < end:
            if condition():
                return
            self.assertFalse(self.state()['cp']['blocked_queues'], self.state()['cp'])
            time.sleep(.01)
        self.fail(self.state()['cp'])

    def wait_fence(self):
        self.wait_for(lambda: self.dword(FENCE) == self.fence_seq)

    def wait_idle(self):
        self.wait_for(lambda: self.reg(ib.HQD_CSMD_RPTR) == self.wp)

    def fenced(self, words):
        self.submit_ib(words + self.partial_flush() + self.release())
        self.wait_fence()

    def healthy(self, software_allowed=False):
        self.wait_idle()
        cp = self.state()['cp']
        self.assertEqual(cp['blocked_queues'], 0, cp)
        self.assertEqual(cp['vmid_dispatches'][2], self.count, cp)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
            if not software_allowed:
                self.assertEqual(self.software_lines(), [])

    def software_lines(self):
        return [line for line in self.log.read_text(errors='replace').splitlines()
                if 'runs in software' in line or 'prospero-vk: BUG' in line]

    def assert_kept(self):
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertIn('kept in VRAM', self.log.read_text(errors='replace'))

    def paint(self, raw, colour, x0, y0, x1, y1):
        """What a scissored draw leaves in the tiled dwords of the target."""
        at = array('I', untile_sw27(array('I', range(65536)).tobytes(), 256, 256, 256))
        for y in range(y0, y1):
            for x in range(x0, x1):
                raw[at[y * 256 + x]] = colour

    def finish_target(self, words, expected):
        """Fence, then compare the target where the guest may look at it.

        LAZY_WB=fence stores targets at the fence. With =1 they may stay on
        the host, so a CP copy (a GPU-side reader) is compared instead.
        """
        where = TARGET
        if self._testMethodName.endswith('_lazy_on'):
            where = TARGET_COPY
            words = words + self.ps_partial_flush() + pkt3(
                0x50, [0, self.va + TARGET, 0, self.va + where, 0, 65536 * 4])
        self.fenced(words)
        self.check(where, expected)
        cp = self.state()['cp']
        self.assertEqual((cp['draw_completed'], cp['draw_skipped'], cp['draw_failed']),
                         (self.draws, 0, 0))

    def draw_over_buffer(self):
        """Dispatches and draws alternate over the same 256 KiB."""
        data = self.fill(TARGET, 65536, seed=5)
        kw = dict(off=TARGET, records=65536)
        words = self.target_state()
        words += self.chain_words(data, [0x01010101], groups=500, **kw)
        words += self.draw(PS_RED, 0, 0, 100, 224) + self.draw(PS_GREEN, 100, 0, 256, 224)
        self.paint(data, RED_TEXEL, 0, 0, 100, 224)
        self.paint(data, GREEN_TEXEL, 100, 0, 256, 224)
        words += self.ps_partial_flush()
        words += self.chain_words(data, [0x00020003], groups=500, **kw)
        words += self.draw(PS_GREEN, 40, 30, 90, 240)
        self.paint(data, GREEN_TEXEL, 40, 30, 90, 240)
        words += self.ps_partial_flush()
        words += self.chain_words(data, [0x00000500], groups=500, **kw)
        self.finish_target(words, data)
        self.healthy()
        self.assert_kept()

    def draw_reads(self):
        """Draws read what the dispatch right before them computed.

        A counted draw and that dispatch can be in one submission of the host
        GPU with the draw that reads: what it reads was not there yet when
        something stored the buffer for it.
        """
        data, target = self.fill(BUF), self.fill(TARGET, 65536, seed=6)
        words = self.target_state()
        for n in range(8):
            for add in (3 + n, 0x40 + 5 * n):
                words += self.draw(PS_RED, 0, 200, 8, 208)
                words += self.dispatch(add)
                added(data, add, FIRST, GROUPS)
            at = FIRST + 7 * n
            words += self.scissor(PS_READ, 0, 8 * n, 256, 8 * n + 8)
            words += self.set_sh(0x2c0b, 5 << 1)
            # a part of the buffer, another one each time: found nowhere on the host
            words += self.set_sh(0x2c0c, self.va + BUF + at * 4, 4 << 16,
                                 2000 + n, 0x14fac, 0)
            words += pkt3(0x2d, [3, 2])
            self.draws += 1
            self.paint(target, 0xff000000 | (data[at] & 0xff) * 0x010101,
                       0, 8 * n, 256, 8 * n + 8)
        self.paint(target, RED_TEXEL, 0, 200, 8, 208)
        self.finish_target(words, target)
        self.check(BUF, data)
        self.healthy()
        self.assert_kept()

    def index_buffer(self):
        """The indices of a draw are what two dispatches just computed."""
        data = self.fill(BUF)
        adds = (1000, 2000)
        for k in range(3):
            data[FIRST + k] = (k - sum(adds)) & 0xffffffff
        self.qt.write_mem(self.pa + BUF + FIRST * 4, data[FIRST:FIRST + 3].tobytes())
        target = self.fill(TARGET, 65536, seed=6)
        words = self.target_state() + self.chain_words(data, adds)
        words += self.scissor(PS_RED, 0, 0, 256, 224)
        words += pkt3(0x26, [self.va + BUF + FIRST * 4, 0]) + pkt3(0x2a, [1])
        words += pkt3(0x35, [3, 0, 3, 0])                      # DRAW_INDEX_OFFSET_2
        self.draws += 1
        self.paint(target, RED_TEXEL, 0, 0, 256, 224)
        self.finish_target(words, target)
        self.check(BUF, data)
        self.healthy()
        self.assert_kept()

    def reuse(self):
        """The chain of test_cs_chain, counted by the profiler and the log."""
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        data = self.fill(BUF)
        words = self.chain_words(data, [3, 5, 7, 11, 13, 17, 19, 0x80000001])
        self.submit_ib(words + self.release())
        self.wait_fence()
        self.check(BUF, data)
        loads = self.log.read_text(errors='replace').count('kept in VRAM')
        # The profiler reports on the first event 2 s after the last report,
        # with everything counted since; one more dispatch is that event.
        time.sleep(2.2)
        self.fenced(self.chain_words(data, [23]))
        self.check(BUF, data)
        self.healthy()
        log = self.log.read_text(errors='replace')
        counts = {key: [int(n) for n in re.findall(r'^prospero-prof:.* %s=(\d+)/' % key,
                                                    log, re.M)]
                  for key in ('cs-keep', 'cs-store')}
        self.assertTrue(counts['cs-keep'], 'no profiler report in the log')
        return loads, sum(counts['cs-keep']), sum(counts['cs-store'])

    def test_cs_reuse_many(self):
        """30 buffers in turn, as RE3 uses in a frame: the second round loads none."""
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        at = [0x20000 + i * 0x10000 for i in range(30)]
        data = [self.fill(off, 16384, seed=i) for i, off in enumerate(at)]
        words = []
        for add in 5, 9:
            for off, buf in zip(at, data):
                words += self.chain_words(buf, [add], first=7, groups=200, off=off, records=16384)
        self.submit_ib(words + self.release())
        self.wait_fence()
        for off, buf in zip(at, data):
            self.check(off, buf)
        time.sleep(2.2)
        self.fenced(self.chain_words(data[0], [23], first=7, groups=200, off=at[0], records=16384))
        self.check(at[0], data[0])
        self.healthy()
        log = self.log.read_text(errors='replace')
        self.assertGreaterEqual(sum(map(int, re.findall(r'^prospero-prof:.* cs-keep=(\d+)/', log, re.M))), 30)

    # -- tests -----------------------------------------------------------

    def chain_words(self, data, adds, **kw):
        words = []
        for add in adds:
            words += self.dispatch(add, **kw) + self.partial_flush()
            added(data, add, kw.get('first', FIRST), kw.get('groups', GROUPS))
        return words

    def test_cs_chain(self):
        data = self.fill(BUF)
        words = self.chain_words(data, [3, 5, 7, 11, 13, 17, 19, 0x80000001])
        self.submit_ib(words + self.release())
        self.wait_fence()
        self.check(BUF, data)
        self.healthy()

    def test_cs_no_fence(self):
        data = self.fill(BUF)
        words = []
        for add in (23, 29, 31):
            words += self.dispatch(add)
            words += self.partial_flush() if add != 31 else []
            added(data, add, FIRST, GROUPS)
        self.submit_ib(words)
        self.wait_idle()
        # The read pointer only says that the packets were taken. Without a
        # fence the results have to reach memory by themselves, soon after.
        want = data.tobytes()
        end = time.monotonic() + 1
        while (self.qt.read_mem(self.pa + BUF, len(want)) != want and
               time.monotonic() < end):
            time.sleep(0.002)
        self.check(BUF, data)
        self.healthy()

    def test_cs_cp_read_between(self):
        data = self.fill(BUF)
        k = FIRST + 1234
        words = self.chain_words(data, [0x100])
        middle = data[k]
        words += pkt3(0x40, [1 | (5 << 8), self.va + BUF + k * 4, 0, self.va + PEEK, 0])
        words += self.chain_words(data, [0x2000])
        self.fenced(words)
        self.assertEqual(self.dword(PEEK), middle)
        self.check(BUF, data)
        self.healthy()

    def test_cs_cp_write_between(self):
        data = self.fill(BUF)
        inside, outside = FIRST + 777, RECORDS - 3
        words = self.chain_words(data, [41])
        for k, value in ((inside, 0x11110000), (outside, 0x22220000)):
            words += ib.write_data(self.va + BUF + k * 4, value)
            data[k] = value
        words += self.chain_words(data, [43])
        self.fenced(words)
        self.check(BUF, data)
        self.healthy()

    def test_cs_cp_label(self):
        data = self.fill(BUF)
        other = self.fill(BUF2, seed=1)
        self.qt.write_mem(self.pa + LABEL, bytes(4))
        words = self.chain_words(data, [47, 53])
        words += ib.write_data(self.va + LABEL, 0xcafe)
        # Keep the queue busy elsewhere, so the label is not also the end.
        words += self.chain_words(other, [1, 2, 3, 4], off=BUF2)
        self.submit_ib(words)
        self.wait_for(lambda: self.dword(LABEL) == 0xcafe)
        self.check(BUF, data)
        self.wait_idle()
        self.check(BUF2, other)
        self.healthy()

    def label_descriptor(self, between=False, stores=None):
        """Small CP writes hold the V# of the next dispatch while the work
        before them still runs: each dispatch has to see the newest one.
        `between`: one more dispatch comes first, and reads new memory.
        `stores`: one writes beside the V#, with that offset, index and stride."""
        # s_load_dwordx4 s[0:3], s[0:1], 0x28
        code = [0xf4080000, 0xfa000028] + SHADER
        self.qt.write_mem(self.pa + LABEL_CODE, eng.pack(code))
        self.qt.write_mem(self.pa + LABEL, bytes(56))
        data, other = self.fill(BUF), self.fill(BUF2, seed=1)
        fresh = self.fill(MANY, 15 * 1024, seed=2)
        words, table = [], self.va + LABEL
        for n, at in enumerate((0x100, 0x4100, 0x8200, 0x100, 0x4180) * 3):
            words += self.chain_words(other, [20000 + n] * 4 if between or stores else [n + 1],
                                      off=BUF2,
                                      **({'code': COUNT_CODE} if between or stores else {}))
            base = self.va + BUF + at * 4
            vsharp = [base & 0xffffffff, base >> 32 | 4 << 16, 512, 0x14fac]
            words += pkt3(0x37, [5 << 8, table & 0xffffffff, table >> 32,
                                 *range(0x11110000, 0x1111000a), *vsharp])
            if n & 1:               # a part of it is newer than the rest
                words += ib.write_data(table + 40, (base + 256) & 0xffffffff)
            if stores:
                offset, index, stride = stores
                # v_mov_b32 v1, s4; buffer_store_dword v1, s[0:3], offset [idxen]
                self.qt.write_mem(self.pa + LABEL_CODE + 256, eng.pack([
                    0x7e020204, 0xe0700000 | index << 13 | offset, 0x80000100,
                    0xbf810000, 0xbf9f0000]))
                words += self.set_sh(0x2e07, 1, 1, 1)
                words += self.set_sh(0x2e0c, (self.va + LABEL_CODE + 256) >> 8, 0)
                words += self.set_sh(0x2e13, (6 << 1) | (1 << 7))
                words += self.set_sh(0x2e40, table & 0xffffffff, table >> 32 | stride << 16,
                                     1 if stride else 56, 0x14fac, 0xabc000 + n, 0)
                words += pkt3(0x15, [1, 1, 1, 0x8005]) + self.partial_flush()
                self.count += 1
            if between:
                words += self.dispatch(77, off=MANY + n * 4096, first=0,
                                       groups=2, records=1024) + self.partial_flush()
                added(fresh, 77, n * 1024, 2)
            words += self.set_sh(0x2e07, 64, 1, 1)
            words += self.set_sh(0x2e0c, (self.va + LABEL_CODE) >> 8, 0)
            words += self.set_sh(0x2e13, (6 << 1) | (1 << 7))
            words += self.set_sh(0x2e40, table & 0xffffffff, table >> 32, 0, 0,
                                 200 + n, 0)
            words += pkt3(0x15, [2, 1, 1, 0x8005]) + self.partial_flush()
            self.count += 1
            added(data, 200 + n, 0, 2, offset=at + 64 * (n & 1))
        self.fenced(words)
        if stores:
            left = array('I', [*range(0x11110000, 0x1111000a), *vsharp])
            left[stores[0] // 4] = 0xabc000 + n
            self.check(LABEL, left)
        self.check(BUF, data)
        self.check(BUF2, other)
        self.check(MANY, fresh)
        self.healthy()

    def test_cs_label_descriptor(self):
        """Without a wait, whether the host GPU writes the label or the CPU."""
        for how in ('0', 'wait'):
            with self.subTest(PROSPERO_VK_GUEST=how), tempfile.TemporaryDirectory() as d:
                trace = os.path.join(d, 'trace.txt')
                with patch.dict(os.environ, PROSPERO_VK_GUEST=how, PROSPERO_GPU_FRAME_FLUSH='1',
                                PROSPERO_GPU_FRAME_TRACE=trace):
                    result = CsBuffers('test_cs_label_descriptor_late').run()
                self.assertTrue(result.wasSuccessful(), result.errors + result.failures)
                if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                    with open(trace) as lines:
                        self.assertTrue(any(' label-known ' in line for line in lines))

    def test_cs_store_beside(self):
        """Buffers stored to guest memory on a queue beside the drawing one:
        whoever sees a label finds them, and they are not written to too soon."""
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        marks = set()
        for name in ('test_cs_label_descriptor_late', 'test_cs_overlap_label',
                     'test_cs_cp_label', 'test_cs_draw_reads_lazy_on',
                     'test_cs_index_buffer_lazy_on', 'test_cs_chain'):
            with self.subTest(name), tempfile.TemporaryDirectory() as d:
                trace = os.path.join(d, 'trace.txt')
                with patch.dict(os.environ, PROSPERO_VK_COPY_QUEUE='compute',
                                PROSPERO_VK_GUEST='wait', PROSPERO_GPU_FRAME_FLUSH='1',
                                PROSPERO_GPU_FRAME_TRACE=trace):
                    result = CsBuffers(name).run()
                self.assertTrue(result.wasSuccessful(), result.errors + result.failures)
                with open(trace) as lines:
                    marks |= {p[8] for p in map(str.split, lines) if len(p) == 13}
        self.assertIn('store-beside', marks)

    def test_cs_label_descriptor_late(self):
        self.label_descriptor()

    def test_cs_label_descriptor_lazy_on(self):
        self.label_descriptor()

    def test_cs_label_descriptor_between(self):
        """The V# is known, whatever the host GPU was told to read since."""
        with tempfile.TemporaryDirectory() as d:
            trace = os.path.join(d, 'trace.txt')
            with patch.dict(os.environ, PROSPERO_VK_GUEST='wait', PROSPERO_GPU_FRAME_FLUSH='1',
                            PROSPERO_GPU_FRAME_TRACE=trace):
                result = CsBuffers('test_cs_label_descriptor_after_lazy_on').run()
            self.assertTrue(result.wasSuccessful(), result.errors + result.failures)
            if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
                with open(trace) as lines:
                    marks = [(p[8], int(p[9])) for p in map(str.split, lines) if len(p) == 13]
                table = 0x2000000 + LABEL
                self.assertIn('guest-buf-load', {m for m, _ in marks})
                self.assertIn('label-known', {m for m, _ in marks})
                self.assertEqual([hex(a) for m, a in marks
                                  if m == 'cs-asked' and table <= a < table + 56], [])

    def test_cs_label_descriptor_beside(self):
        """A dispatch writes to the table that has the V#, but not there: known
        from the program, so nobody waits for it."""
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        for name, window in (('offset', '1'), ('index', '1'), ('offset', '0')):
            with self.subTest(name, window=window), tempfile.TemporaryDirectory() as d:
                trace = os.path.join(d, 'trace.txt')
                with patch.dict(os.environ, PROSPERO_VK_GUEST='wait', PROSPERO_GPU_FRAME_FLUSH='1',
                                PROSPERO_VK_STORE_WINDOW=window, PROSPERO_GPU_FRAME_TRACE=trace):
                    result = CsBuffers(f'test_cs_label_beside_{name}_lazy_on').run()
                self.assertTrue(result.wasSuccessful(), result.errors + result.failures)
                with open(trace) as lines:
                    marks = [(p[8], int(p[9])) for p in map(str.split, lines) if len(p) == 13]
                table = 0x2000000 + LABEL
                asked = [hex(a) for m, a in marks if m == 'cs-asked' and table <= a < table + 56]
                if window == '1':
                    self.assertEqual(asked, [])
                self.assertEqual('label-known' in {m for m, _ in marks}, window == '1')

    def test_cs_label_beside_offset_lazy_on(self):
        self.label_descriptor(stores=(8, 0, 0))

    def test_cs_label_beside_index_lazy_on(self):
        self.label_descriptor(stores=(16, 1, 64))

    def test_cs_label_descriptor_after_lazy_on(self):
        self.label_descriptor(between=True)

    def test_cs_label_descriptor_no_reads(self):
        self.label_descriptor()

    def test_cs_large(self):
        """1.5 MiB, which several threads store, copy and compare."""
        off, records = 0x60000, 0x180000 // 4
        data = self.fill(off, records)
        kw = dict(first=FIRST, off=off, records=records)
        # All but both ends, then a part: most pages of the second are unchanged.
        self.fenced(self.chain_words(data, [59, 61], groups=records // 64 - 2, **kw))
        self.check(off, data)
        self.fenced(self.chain_words(data, [71], groups=GROUPS, **kw))
        self.check(off, data)
        # Written by the CPU: before, in and after what the dispatches write.
        for k in (0, FIRST, 0x10000, 0x10000 - 1, records // 2 + 5, records - 1):
            data[k] = 0xabc00000 + k
            self.qt.write_mem(self.pa + off + k * 4, eng.pack([data[k]]))
        self.fenced(self.chain_words(data, [67], groups=records // 64 - 2, **kw))
        self.check(off, data)
        self.healthy()

    def test_cs_cpu_write_between_submissions(self):
        data = self.fill(BUF)
        self.fenced(self.chain_words(data, [59, 61]))
        self.check(BUF, data)
        for k in (0, FIRST, FIRST + 4096, FIRST + GROUPS * 64 - 1,
                  FIRST + GROUPS * 64, RECORDS - 1):
            data[k] = 0xabc00000 + k
            self.qt.write_mem(self.pa + BUF + k * 4, eng.pack([data[k]]))
        self.fenced(self.chain_words(data, [67]))
        self.check(BUF, data)
        # Once more with only a page no dispatch ever wrote.
        data[RECORDS - 2] = 0x5a5a5a5a
        self.qt.write_mem(self.pa + BUF + (RECORDS - 2) * 4, eng.pack([0x5a5a5a5a]))
        self.fenced(self.chain_words(data, [69]))
        self.check(BUF, data)
        self.healthy()

    def test_cs_overlap(self):
        data = self.fill(BUF)
        words = self.chain_words(data, [71])
        words += self.dispatch(73, first=5, groups=200, off=BUF + 4096, records=16384)
        words += self.partial_flush()
        added(data, 73, 5, 200, offset=1024)
        words += self.chain_words(data, [79])
        self.fenced(words)
        self.check(BUF, data)
        self.healthy()

    def test_cs_overlap_label(self):
        data = self.fill(BUF)
        other = self.fill(BUF2, seed=1)
        self.qt.write_mem(self.pa + LABEL, bytes(4))
        words = self.chain_words(data, [111])
        words += self.dispatch(113, first=5, groups=200, off=BUF + 4096, records=16384)
        words += self.partial_flush()
        added(data, 113, 5, 200, offset=1024)
        words += self.chain_words(data, [127])
        words += ib.write_data(self.va + LABEL, 0xbeef)
        # Keep the queue busy elsewhere, so the label is not also the end.
        words += self.chain_words(other, [1, 2, 3, 4], off=BUF2)
        self.submit_ib(words)
        self.wait_for(lambda: self.dword(LABEL) == 0xbeef)
        self.check(BUF, data)
        self.wait_idle()
        self.check(BUF2, other)
        self.healthy()

    def test_cs_bitset_descriptor(self):
        # Rewrite V# base in place. The immediate sets bit 18, s5 clears bit 19.
        # The shader also uses s5 as its first index, so check both endpoints.
        code = [0xbe801d92, 0xbe801b05] + SHADER
        self.qt.write_mem(self.pa + CODE, eng.pack(code))
        data = self.fill(BUF, records=128)
        other = self.fill(0x80000, records=128, seed=2)
        self.fenced(self.dispatch(17, first=19, groups=1, off=0x80000, records=128))
        added(data, 17, 19, 1)
        self.check(BUF, data)
        self.check(0x80000, other)
        self.healthy()

    def test_cs_addc_descriptor(self):
        # s_add_u32 s0,s0,s4 plus s_addc_u32 s1,s1,s5. Reuse one shader
        # with and without carry. The high address and stride must survive.
        code = [0x80000400, 0x82010501] + SHADER
        self.qt.write_mem(self.pa + CODE, eng.pack(code))
        data = self.fill(BUF, records=128)
        for add in (0x80000000, 64):
            base = ((4 << 48) + self.va + BUF - add)
            words = self.shader_state(add, 0, records=128)
            words += self.set_sh(0x2e40, base & 0xffffffff, base >> 32)
            self.count += 1
            self.fenced(words + pkt3(0x15, [1, 1, 1, 0x8005]))
            added(data, add, 0, 1)
            self.check(BUF, data)
        self.healthy()

    def test_cs_two_buffers(self):
        a = self.fill(BUF)
        b = self.fill(BUF2, seed=2)
        words = []
        for n in range(3):
            words += self.chain_words(a, [83 + n])
            words += self.chain_words(b, [97 + n], off=BUF2, first=9, groups=300)
        self.fenced(words)
        self.check(BUF, a)
        self.check(BUF2, b)
        self.healthy()

    def test_cs_many_buffers(self):
        records = 10000
        data = [self.fill(MANY + i * 0x10000, records, seed=i + 3) for i in range(12)]
        words = []
        for turn in range(2):
            for i, buf in enumerate(data):
                words += self.chain_words(buf, [101 + 12 * turn + i], first=7,
                                          groups=100, off=MANY + i * 0x10000,
                                          records=records)
        self.fenced(words)
        for i, buf in enumerate(data):
            with self.subTest(buffer=i):
                self.check(MANY + i * 0x10000, buf)
        self.healthy()

    def copy(self, src, dst, records):
        self.count += 1
        words = self.set_sh(0x2e07, 64, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + COPY_CODE) >> 8, 0)
        words += self.set_sh(0x2e13, (9 << 1) | (1 << 7))      # 9 user SGPRs, TGID_X
        for reg, off in (0x2e40, src), (0x2e44, dst):
            base = self.va + off
            words += self.set_sh(reg, base & 0xffffffff, (base >> 32) | (4 << 16),
                                 records, 0x14fac)
        return words + self.set_sh(0x2e48, 0) + pkt3(0x15, [records // 64, 1, 1, 0x8005])

    def test_cs_read_in_a_larger_ones_place(self):
        """A written buffer that took the place of a much larger one keeps its
        contents when it is only read. RE3 lost them, and then the host GPU:
        the next store went past the end of what the read had left it."""
        records, small, at = 0x8000, 64, 0x100000
        large = self.fill(BUF)
        self.fenced(self.chain_words(large, [3]))
        others = [self.fill(at + i * 4096, small, seed=i) for i in range(127)]
        words = []
        for i, buf in enumerate(others):        # a page each; with it, all the places there are
            words += self.chain_words(buf, [5 + i], first=0, groups=1,
                                      off=at + i * 4096, records=small)
        self.fenced(words)
        data = self.fill(BUF2, records, seed=9)
        for turn in range(3):
            self.fenced(self.chain_words(data, [11 + turn], off=BUF2, records=records))
            for dst in 0xd0000, 0x180000:
                self.fenced(self.copy(BUF2, dst, records))
                self.check(dst, data)
        self.check(BUF2, data)
        self.check(BUF, large)
        for i, buf in enumerate(others):
            self.check(at + i * 4096, buf)
        self.healthy()

    def test_cs_sdma_after(self):
        data = self.fill(BUF)
        self.fenced(self.chain_words(data, [131, 137]))
        self.configure(SDMA_RING, SDMA_WB)
        words = []
        for at in range(0, RECORDS * 4, 65536):        # the engine's copy limit
            words += eng.copy_packet(self.pa + BUF + at, SDMA_DST + at,
                                     min(65536, RECORDS * 4 - at))
        words += eng.fence_packet(SDMA_FENCE, 0x5d3a)
        self.submit(words, base=SDMA_RING)
        self.wait_for(lambda: self.qt.read_mem(SDMA_FENCE, 4) == eng.pack([0x5d3a]))
        self.assertEqual(self.qt.read_mem(SDMA_DST, RECORDS * 4), data.tobytes())
        self.check(BUF, data)
        self.healthy()

    def test_cs_dma_data_between(self):
        data = self.fill(BUF)
        words = self.chain_words(data, [139])
        middle = array('I', data)
        words += pkt3(0x50, [0, self.va + BUF, 0, self.va + BUF2, 0, RECORDS * 4])
        words += self.chain_words(data, [149])
        self.fenced(words)
        self.check(BUF2, middle)
        self.check(BUF, data)
        self.healthy()

    def test_cs_remap(self):
        old = self.fill(BUF)
        self.fenced(self.chain_words(old, [151, 157]))
        self.check(BUF, old)
        first_pa = self.pa
        new = pattern(RECORDS, seed=99)
        self.qt.write_mem(PA2 + BUF, new.tobytes())
        self.load_shaders(PA2)
        self.qt.writeq(0x1000000 + 0x2000, PA2 | (1 << 54) | 0x77)   # the 2 MiB leaf
        self.pa = PA2
        self.fenced(self.chain_words(new, [163, 167]))
        self.check(BUF, new)
        self.check(BUF, old, pa=first_pa)
        self.healthy()

    def test_cs_loop_shader(self):
        data = self.fill(BUF)
        words = []
        for add in (173, 179, 181, 191):
            words += self.dispatch(add, code=LOOP_CODE) + self.partial_flush()
            added(data, 3 * add, FIRST, GROUPS)
        self.fenced(words)
        self.check(BUF, data)
        self.healthy(software_allowed=True)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            lines = [line for line in self.log.read_text(errors='replace').splitlines()
                     if 'runs in software' in line or 'prospero-vk: BUG' in line]
            if lines:
                self.skipTest('loop shader not translatable: ' + lines[0])

    def test_cs_loop_trust(self):
        """After four good runs a loop is no longer waited for. Failing then is
        logged, what it stored stays, and it is waited for again."""
        data = self.fill(BUF)
        good = [3, 5, 7, 11, 13, 17, 19, 23]
        self.fenced(self.chain_words(data, good, code=COUNT_CODE))
        self.check(BUF, data)
        self.fenced(self.chain_words(data, [100000], code=COUNT_CODE))
        self.check(BUF, data)
        self.healthy()
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            return
        log = self.log.read_text(errors='replace')
        queued = len(re.findall(r'prof: cs pgm=.* submit=', log))
        late = log.count('failed after many good runs')
        if self.worker == '1':
            self.assertEqual((queued, late), (len(good) - 4 + 1, 1))
        self.fenced(self.chain_words(data, [29, 31], code=COUNT_CODE))
        self.check(BUF, data)
        log = self.log.read_text(errors='replace')
        self.assertEqual(len(re.findall(r'prof: cs pgm=.* submit=', log)), queued)
        self.healthy()

    def test_cs_indirect(self):
        data = self.fill(BUF)
        self.qt.write_mem(self.pa + ARGS, eng.pack([300, 1, 1]))
        words = self.chain_words(data, [193])
        words += self.indirect(197, first=11)
        added(data, 197, 11, 300)
        self.fenced(words)
        self.check(BUF, data)
        self.healthy()

    def test_cs_loop_budget(self):
        # Two dispatches are still pending when the third runs out of the
        # host loop budget after storing, and is redone by the interpreter.
        data = self.fill(BUF)
        words = self.chain_words(data, [199, 211])
        words += self.dispatch(223, groups=4, code=LONG_CODE) + self.partial_flush()
        added(data, 223, FIRST, 4)
        words += self.chain_words(data, [227])
        self.fenced(words)
        self.check(BUF, data)
        self.healthy(software_allowed=True)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            lines = self.software_lines()
            self.assertEqual(len(lines), 1, lines)
            self.assertIn('loop exceeded the host iteration budget', lines[0])
            self.assert_kept()

    def test_cs_rg16_snorm_lazy_fence(self):
        # Format 5, number 1, swap 0. Signed 0.75 rounds to 24575
        # and -0.75 to -24575. Check untouched texels outside the scissor.
        shader = [0x7e0002ff, 0x3f400000,  # v0 = 0.75
                  0x7e0202ff, 0xbf400000,  # v1 = -0.75
                  0xf800080f, 0x01000100, 0xbf810000]
        self.qt.write_mem(self.pa + PS_RED, eng.pack(shader))
        data = array('I', [0x10002000]) * 65536
        self.qt.write_mem(self.pa + TARGET, data.tobytes())
        words = self.target_state() + pkt3(0x69, [0x31c, (5 << 2) | (1 << 8)])
        words += self.draw(PS_RED, 3, 5, 253, 251)
        self.paint(data, 0xa0015fff, 3, 5, 253, 251)
        self.finish_target(words, data)
        self.healthy()

    def test_cs_draw_over_buffer_lazy_fence(self):
        self.draw_over_buffer()

    def test_cs_draw_over_buffer_lazy_on(self):
        self.draw_over_buffer()

    def test_cs_draw_reads_lazy_fence(self):
        self.draw_reads()

    def test_cs_draw_reads_lazy_on(self):
        self.draw_reads()

    def test_cs_index_buffer_lazy_fence(self):
        self.index_buffer()

    def test_cs_index_buffer_lazy_on(self):
        self.index_buffer()

    def test_cs_reuse(self):
        # Loaded once, found again by 7 dispatches, stored once at the fence.
        loads, keeps, stores = self.reuse()
        self.assertEqual((loads, keeps, stores), (1, 7, 1))

    def test_cs_reuse_keep_off(self):
        self.assertEqual(self.reuse(), (0, 0, 0))


class CsBuffersSync(CsBuffers):
    worker = '0'


def load_tests(loader, standard_tests, pattern):
    suites = (unittest.TestSuite(cls(name) for name in loader.getTestCaseNames(cls)
                                 if name.startswith('test_cs_'))
              for cls in (CsBuffers, CsBuffersSync))
    return unittest.TestSuite(suites)
