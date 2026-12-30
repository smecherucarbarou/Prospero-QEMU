# SPDX-License-Identifier: MIT
"""Live QEMU gfx CP check: INDIRECT_BUFFER address-high decode.

PM4 INDIRECT_BUFFER DW2 carries IB_BASE_HI in bits 15:0 only; bits 31:16 are
reserved and ignored by the CP. 7.00 AgcCompositor's ring submissions set some
of them (seen: 0x14c0000f), and the emulator used to fault the fetch on the
resulting non-canonical address. Packets are independently constructed.
"""
import json
import os
from pathlib import Path
import tempfile
import time
import unittest
from unittest.mock import patch

from prospero import savestate
from prospero.tests import test_gpu_engine as eng

GFX_RING = 0x1800000
IB = 0x1900000
OUT = 0x1a00000

SRBM_GFX_CNTL = 0x2022
HQD_ACTIVE = 0x30e0
HQD_VMID = 0x30e3
HQD_BASE = 0x30e6
HQD_CNTL = 0x30ef
HQD_CSMD_RPTR = 0x30f0
HQD_WPTR = 0x30f1


def pkt3(op, body):
    return [0xc0000000 | ((len(body) - 1) << 16) | (op << 8), *body]


def write_data(addr, value):
    return pkt3(0x37, [5 << 8, addr & 0xffffffff, addr >> 32, value])


# Public AddrLib GFX10 (Navi1x) bit patterns, transcribed independently of the
# emulator: GFX10_SW_PATTERN_NIBBLE01 rows 0-7, NIBBLE2/NIBBLE3 rows 1-5.
_NIBBLE01 = ['X0 X1 X2 X3 Y0 Y1 Y2 Y3', '0 X0 X1 X2 Y0 Y1 Y2 X3',
             '0 0 X0 X1 Y0 Y1 Y2 X2', '0 0 0 X0 Y0 Y1 X1 X2',
             '0 0 0 0 Y0 Y1 X0 X1', 'X0 X1 X2 Y1 Y0 Y2 X3 Y3',
             '0 0 0 X0 Y0 X1 X2 Y1', '0 0 0 0 X0 Y0 X1 Y1']
_NIBBLE2 = ['Y4 X4 Y5 X5', 'Y3 X4 Y4 X5', 'Y3 X3 Y4 X4', 'Y2 X3 Y3 X4', 'Y2 X2 Y3 X3']
_NIBBLE3 = ['Y6 X6 Y7 X7', 'Y5 X6 Y6 X7', 'Y5 X5 Y6 X6', 'Y4 X5 Y5 X6', 'Y4 X4 Y5 X5']


def addrlib_offset(x, y, pitch, cpp, sw):
    """Byte offset of element (x, y) for SW_{256B,4KB,64KB}_{S,D} (1,2,5,6,9,10)."""
    b = cpp.bit_length() - 1
    n01 = _NIBBLE01[[5, 1, 2, 6, 7][b] if sw in (2, 6, 10) else b]
    bits = n01.split() + (_NIBBLE2[b].split() if sw >= 5 else []) + \
        (_NIBBLE3[b].split() if sw >= 9 else [])
    used_x = max(int(t[1]) for t in bits if t[0] == 'X') + 1
    used_y = max(int(t[1]) for t in bits if t[0] == 'Y') + 1
    tw, th = 1 << used_x, 1 << used_y
    off = 0
    for i, t in enumerate(bits):
        if t != '0':
            off |= (((x if t[0] == 'X' else y) >> int(t[1])) & 1) << i
    tiles_per_row = (pitch + tw - 1) // tw
    return ((y // th) * tiles_per_row + x // tw) * (1 << len(bits)) + off


def indirect_buffer(addr, dwords, hi_reserved=0):
    return pkt3(0x3f, [addr & 0xfffffffc, (addr >> 32) | (hi_reserved << 16),
                       dwords])


class TestGpuCpIb(eng.TestGpuEngine):
    worker = '0'

    def setUp(self):
        self._thread_env = os.environ.get('PROSPERO_GPU_THREAD')
        os.environ['PROSPERO_GPU_THREAD'] = self.worker
        super().setUp()

    def tearDown(self):
        super().tearDown()
        if self._thread_env is None:
            os.environ.pop('PROSPERO_GPU_THREAD', None)
        else:
            os.environ['PROSPERO_GPU_THREAD'] = self._thread_env

    def gfx_submit(self, words):
        self.qt.write_mem(GFX_RING, eng.pack(words))
        self.reg(SRBM_GFX_CNTL, 1)                  # me0 pipe1 queue0
        self.reg(HQD_VMID, 0)
        self.reg(HQD_BASE, GFX_RING >> 8)
        self.reg(HQD_BASE + 1, 0)
        self.reg(HQD_CNTL, 10)                       # 2048-dword ring
        self.reg(HQD_CSMD_RPTR, 0)
        self.reg(HQD_ACTIVE, 1)
        self.reg(HQD_WPTR, len(words))
        return self.reg(HQD_CSMD_RPTR)

    def gfx_drain(self, words):
        """Submit and wait for the ring to empty, on whichever thread it runs."""
        rptr = self.gfx_submit(words)
        end = time.monotonic() + 10
        while self.worker == '1' and rptr != len(words) and time.monotonic() < end:
            time.sleep(.01)
            rptr = self.reg(HQD_CSMD_RPTR)
        return rptr

    def test_cp_ib_base_hi_reserved_bits_ignored(self):
        ib = write_data(OUT, 0x600dcafe)
        self.qt.write_mem(IB, eng.pack(ib))
        ring = indirect_buffer(IB, len(ib), hi_reserved=0x14c0)
        ring += write_data(OUT + 4, 0x0000f1d0)     # after the IB returns
        rptr = self.gfx_drain(ring)
        self.assertEqual(self.qt.read_mem(OUT, 8),
                         eng.pack([0x600dcafe, 0x0000f1d0]))
        self.assertEqual(rptr, len(ring))

    def test_cp_ib_conditional_branch_and_return(self):
        # AMD PFP/MEC COND_INDIRECT_BUFFER, ordinal 2. Compare the upper
        # dword only. Give each arm a different slot so double execution
        # and a missing return to the parent are both observable.
        compare = OUT + 0x100
        self.qt.write_mem(compare, eng.pack([0xdeadbeef, 7]))
        ring = []
        expected = []
        for i, (mode, func, ref, arm) in enumerate([
                (1, 3, 7, 1), (1, 3, 8, 0), (2, 3, 6, 2),
                (2, 6, 6, 1), (2, 1, 7, 2), (1, 0, 0, 1)]):
            slot = OUT + 12 * i
            a = IB + 0x100 * i
            b = a + 0x40
            then = write_data(slot, 1)
            otherwise = write_data(slot + 4, 2)
            self.qt.write_mem(a, eng.pack(then))
            self.qt.write_mem(b, eng.pack(otherwise))
            ring += pkt3(0x3f, [mode | (func << 8), compare, 0,
                                0, 0xffffffff, 0, ref,
                                a, 0, len(then), b, 0, len(otherwise)])
            ring += write_data(slot + 8, 3)
            expected.extend([int(arm == 1), 2 * int(arm == 2), 3])
        self.gfx_submit(ring)
        if self.worker == '1':
            self.wait_for(lambda: self.reg(HQD_CSMD_RPTR) == len(ring))
        self.assertEqual(self.reg(HQD_CSMD_RPTR), len(ring))
        self.assertEqual(self.qt.read_mem(OUT, len(expected) * 4), eng.pack(expected))

    def test_cp_ib_bad_address_still_faults(self):
        # Only reserved bits are dropped: an IB at an unbacked address in
        # the defined 48-bit range still faults and nothing after it runs.
        ring = indirect_buffer(0xff_0000_0000, 4)
        ring += write_data(OUT + 8, 0xbad)
        self.gfx_submit(ring)
        self.assertEqual(self.qt.read_mem(OUT + 8, 4), bytes(4))


class TestNestedIb(TestGpuCpIb):
    pm4 = '0'

    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.log = Path(scratch.name) / 'nested.log'
        self.EXTRA_QEMU_ARGS = [*self.EXTRA_QEMU_ARGS, '-d', 'unimp', '-D', str(self.log)]
        with patch.dict(os.environ, PROSPERO_GPU_TRACE_NESTED_IB='1',
                        PROSPERO_GPU_TRACE_PM4=self.pm4):
            super().setUp()

    def map_vmid2(self):
        # A VMID 2 parent references a second IB encoded as by the 7.00
        # AgcVsh helper. VMID 15 is deliberately unmapped. Use a distinct
        # physical address so a fallback to identity DMA also fails.
        root, va, pa = 0x1000000, 0x40000000, 0x2000000
        self.qt.writeq(root, (root + 0x1000) | 5)
        self.qt.writeq(root + 0x1008, (root + 0x2000) | 5)
        self.qt.writeq(root + 0x2000, pa | (1 << 54) | 0x77)
        self.pair(0x28eb + 4, root | 5)
        self.pair(0x290b + 4, va >> 12)
        self.pair(0x292b + 4, (va >> 12) + 511)
        self.reg(0x2880 + 2, 7)
        return va, pa

    @staticmethod
    def ib_list_entry(pre, pre_size, body, body_size):
        return ([0] * 4 + [pre, 0, pre_size, 0] + [0] * 4 +
                [body, 0, body_size, 0] + [0, 0, 0xffffffff, 0])

    def test_agc_ib_list_uses_separate_address_spaces(self):
        # Two submissions share a VMID 0 descriptor ring. Only the child
        # buffers and their writes are mapped in the selected VMID.
        va, pa = self.map_vmid2()
        table = [0, 10, 0, 0]
        ring = []
        for i in range(2):
            off = i * 0x200
            pre = write_data(va + 0x1000 + 8 * i, 10 * i + 1)
            body = write_data(va + 0x1004 + 8 * i, 10 * i + 2)
            self.qt.write_mem(pa + off, eng.pack(pre))
            self.qt.write_mem(pa + off + 256, eng.pack(body))
            table += self.ib_list_entry(va + off, len(pre), va + off + 256, len(body))
            ring += indirect_buffer(IB, (2 << 24) | 0xa01fff)
            ring += write_data(OUT + 4 * i, i + 1)
        self.qt.write_mem(IB, eng.pack(table))
        self.assertEqual(self.gfx_drain(ring), len(ring))
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 16), eng.pack([1, 2, 11, 12]))
        self.assertEqual(self.qt.read_mem(IB, 8), eng.pack([10, 10]))
        self.assertEqual(self.qt.read_mem(OUT, 8), eng.pack([1, 2]))

    def test_agc_ib_list_wrap(self):
        va, pa = self.map_vmid2()
        capacity = 0x1fff
        ring = []
        # All four splits, and a record ending exactly at index zero.
        for i in range(5):
            base = IB + i * 0x20000
            start = capacity - i - 1
            offset = i * 512
            self.qt.write_mem(pa + offset, eng.pack(write_data(va + 4096 + i * 8, 1)))
            self.qt.write_mem(pa + offset + 256, eng.pack(write_data(va + 4100 + i * 8, 2)))
            entry = self.ib_list_entry(va + offset, 5, va + offset + 256, 5)
            self.qt.write_mem(base, eng.pack([start, 4 - i, 0, 0]))
            for j in range(5):
                slot = (start + j) % capacity
                self.qt.write_mem(base + 16 * (1 + slot), eng.pack(entry[4*j:4*j+4]))
            ring += indirect_buffer(base, 0x02a01fff)
        ring += write_data(OUT, 1)
        self.assertEqual(self.gfx_drain(ring), len(ring))
        for i in range(5):
            self.assertEqual(self.qt.read_mem(IB + i * 0x20000, 8), eng.pack([4 - i] * 2))
        self.assertEqual(self.qt.read_mem(pa + 4096, 40), eng.pack([1, 2] * 5))

    def test_agc_ib_list_wait_does_not_repeat_preamble_or_publish_early(self):
        va, pa = self.map_vmid2()
        pre = write_data(va + 0x1000, 1)
        body = pkt3(0x3c, [0x13, va + 0x1008, 0, 7, 0xffffffff, 1])
        body += write_data(va + 0x1004, 3)
        self.qt.write_mem(pa, eng.pack(pre))
        self.qt.write_mem(pa + 256, eng.pack(body))
        table = [0, 5, 0, 0] + self.ib_list_entry(va, len(pre), va + 256, len(body))
        self.qt.write_mem(IB, eng.pack(table))
        self.gfx_submit(indirect_buffer(IB, 0x02a01fff) + write_data(OUT, 9))
        if self.worker == '1':
            self.wait_for(lambda: self.state()['cp']['waiting_queues'])
        cp = self.state()['cp']
        self.assertEqual(cp['waiting_queues'], 1)
        self.assertEqual(cp['waits'], [dict(queue='gfx0.1.0', vmid=2, depth=1,
                                            pc=va + 256, value=0, packet=body[:7])])
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 8), eng.pack([1, 0]))
        self.assertEqual(self.qt.read_mem(IB, 4), bytes(4))
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        self.qt.write_mem(pa + 0x1000, eng.pack([2, 0, 7]))
        self.qt.clock_step(1_000_000)
        if self.worker == '1':
            self.wait_for(lambda: self.qt.read_mem(OUT, 4) == eng.pack([9]))
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 8), eng.pack([2, 3]))
        self.assertEqual(self.qt.read_mem(IB, 4), eng.pack([5]))
        self.assertEqual(self.qt.read_mem(OUT, 4), eng.pack([9]))

    def test_agc_ib_list_waits_for_guest_publication(self):
        va, pa = self.map_vmid2()
        self.qt.write_mem(pa, eng.pack(pkt3(0x10, [0])))
        self.qt.write_mem(pa + 256, eng.pack(write_data(va + 0x1000, 7)))
        self.gfx_submit(indirect_buffer(IB, 0x02a01fff) + write_data(OUT, 9))
        if self.worker == '1':
            self.wait_for(lambda: self.state()['cp']['waiting_queues'])
        self.assertEqual(self.state()['cp']['waiting_queues'], 1)
        self.assertEqual(self.reg(HQD_CSMD_RPTR), 0)
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        entry = self.ib_list_entry(va, 2, va + 256, 5)
        self.qt.write_mem(IB + 16, eng.pack(entry))
        self.qt.write_mem(IB + 4, eng.pack([5]))
        self.qt.clock_step(1_000_000)
        if self.worker == '1':
            self.wait_for(lambda: self.qt.read_mem(OUT, 4) == eng.pack([9]))
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 4), eng.pack([7]))
        self.assertEqual(self.qt.read_mem(IB, 4), eng.pack([5]))
        self.assertEqual(self.qt.read_mem(OUT, 4), eng.pack([9]))

    def test_agc_ib_list_rejects_bad_terminator_before_preamble(self):
        va, pa = self.map_vmid2()
        self.qt.write_mem(pa, eng.pack(write_data(va + 0x1000, 7)))
        table = [0, 5, 0, 0] + self.ib_list_entry(va, 5, va, 5)
        table[-2] = 0
        self.qt.write_mem(IB, eng.pack(table))
        self.gfx_submit(indirect_buffer(IB, 0x02a01fff) + write_data(OUT, 9))
        if self.worker == '1':
            self.wait_for(lambda: self.state()['cp']['blocked_queues'])
        self.assertEqual(self.state()['cp']['blocked_queues'], 1)
        self.assertEqual(self.qt.read_mem(pa + 0x1000, 4), bytes(4))
        self.assertEqual(self.qt.read_mem(IB, 4), bytes(4))
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))

    def test_agc_ib_list_unmapped_child_cannot_use_ring_mapping(self):
        va, pa = self.map_vmid2()
        self.qt.write_mem(pa, eng.pack(pkt3(0x10, [0])))
        self.qt.write_mem(IB + 256, eng.pack(write_data(OUT, 1)))
        table = [0, 5, 0, 0] + self.ib_list_entry(va, 2, IB + 256, 5)
        self.qt.write_mem(IB, eng.pack(table))
        self.gfx_submit(indirect_buffer(IB, 0x02a01fff) + write_data(OUT + 4, 9))
        if self.worker == '1':
            self.wait_for(lambda: self.state()['cp']['blocked_queues'])
        self.assertEqual(self.state()['cp']['blocked_queues'], 1)
        self.assertEqual(self.qt.read_mem(IB, 4), bytes(4))
        self.assertEqual(self.qt.read_mem(OUT, 8), bytes(8))

    def test_agc_nested_vmid(self):
        va, pa = self.map_vmid2()
        child = pkt3(0x2d, [0, 2]) + write_data(va + 0x2000, 0xfeed)
        parent = [0xc0023f00, va + 0x1000, 0, 0x0f200000 | len(child)]
        parent += write_data(va + 0x2004, 0xbeef)
        self.qt.write_mem(pa, eng.pack(parent))
        self.qt.write_mem(pa + 0x1000, eng.pack(child))
        self.gfx_drain(indirect_buffer(va, (2 << 24) | len(parent)))
        self.assertEqual(self.qt.read_mem(pa + 0x2000, 8), eng.pack([0xfeed, 0xbeef]))
        cp = self.state()['cp']
        self.assertEqual(cp['vmid_draws'][2], 1)
        self.assertEqual(cp['vmid_draws'][15], 0)
        # Even a zero-vertex draw counts as an attempt in the existing model.
        trace = self.log.read_text(errors='replace')
        self.assertIn('nested-ib gfx0.1.0 vmid=2 base=0x40001000 dw=8', trace)
        self.assertIn('draw-attempt pos=0 value=0', trace)
        if self.pm4 == '0':
            self.assertNotIn('prospero-cp: pm4 ', trace)

    def test_agc_nested_raster_to_scanout(self):
        from prospero.render_capture import describe, gcvm_context, read_gcvm
        from prospero.tests import test_gpu_dcn as display

        va, pa = self.map_vmid2()
        # Independent wave32 programs. POS0 is a fullscreen triangle
        # selected by vertex ID. MRT0 exports red or green.
        vs = [0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
              0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
              0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]
        self.qt.write_mem(pa + 0x3000, eng.pack(vs))
        for offset, channels in [(0x3100, 0x01000001), (0x3200, 0x01000100)]:
            self.qt.write_mem(pa + offset, eng.pack([
                0x7e000280, 0x7e0202f2, 0xf800080f, channels, 0xbf810000]))
        # Skip a leading dummy u16, then draw vertices 0,1,2.
        self.qt.write_mem(pa + 0x4000, eng.pack([0xffff, 0x00020001]))
        target = va + 0x10000
        self._program_scanout(64, 64, 8)
        self.qt.writel(display.GPU_BAR5 + display.OTG_V_TOTAL_0, 1124)
        self.qt.writel(display.GPU_BAR5 + display.OTG_V_BLANK_SE_0, 1080)
        child = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        child += pkt3(0x69, [0x318, target >> 8, 7, 63, 0, 0x828])
        child += pkt3(0x69, [0x3b0, (63 << 14) | 63])
        child += pkt3(0x79, [0x242, 4])
        child += pkt3(0x69, [0x0c, 0, 64 << 16 | 29])
        child += pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        child += pkt3(0x2d, [3, 2])
        child += pkt3(0x69, [0x0c, 29, 64 << 16 | 64])
        child += pkt3(0x76, [8, (va + 0x3200) >> 8, 0, 0, 0])
        child += pkt3(0x26, [va + 0x4000, 0]) + pkt3(0x2a, [0])
        child += pkt3(0x35, [3, 1, 3, 0])
        parent = [0xc0023f00, va + 0x1000, 0, 0x0f200000 | len(child)]
        parent += pkt3(0x49, [0, 1 << 29, va + 0x2000, 0, 0xfeed, 0, 0])
        self.qt.write_mem(pa, eng.pack(parent))
        self.qt.write_mem(pa + 0x1000, eng.pack(child))
        self.gfx_drain(indirect_buffer(va, (2 << 24) | len(parent)))
        self.assertEqual(self.qt.read_mem(pa + 0x2000, 4), eng.pack([0xfeed]), self.state())
        self.assertEqual(self.state()['cp']['vmid_draws'][2], 2)
        # Reconstruct the client IB and inspect the target independently
        # from QOM and physical RAM, as for a running system.
        registers = json.loads(self.qmp.cmd('qom-get', path='/machine/prospero-gpu',
                                            property='register-state'))
        context = gcvm_context({off: v for off, v, *_ in registers}, 2)

        def capture(addr, length):
            return read_gcvm(self.qt.read_mem, context, addr, length)[0]

        ib, release = describe(capture(va, len(parent) * 4))
        captured = capture(ib['ib'], ib['dwords'] * 4)
        self.assertEqual(captured, eng.pack(child))
        self.assertEqual([e['op'] for e in describe(captured) if 'draw' in e], [0x2d, 0x35])
        self.assertEqual(capture(release['fence'], release['size']), eng.pack([release['expected']]))
        self.assertEqual(capture(target, 64 * 64 * 4),
                         (b'\0\0\xff\xff' * 29 + b'\0\xff\0\xff' * 35) * 64)
        self.qt.writel(display.GPU_BAR5 + display.HUBP_VMID_0, 2)
        self.qt.writel(display.GPU_BAR5 + display.HUBP_PRI_ADDR_0, target)
        self.qt.clock_step(16000000)
        expected = (b'\xff\0\0' * 29 + b'\0\xff\0' * 35) * 64
        self.assertEqual(self._dump('nested-raster'), (64, 64, expected))
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(self.state()['cp']['backend'], 'vulkan')
            self.assertNotIn('runs in software', self.log.read_text(errors='replace'))


class TestPm4Trace(TestNestedIb):
    pm4 = '1'
    worker = '1'

    def test_trace_tiled_copy_overlay_and_flip(self):
        self.tiled_overlay()

    def tiled_overlay(self):
        import gzip
        import struct
        from prospero.render_capture import untile_sw27
        from prospero.render_trace import Observer, sample
        from prospero.tests import test_gpu_dcn as d

        va, pa = self.map_vmid2()
        self.assertEqual(pa, d.FB_PA)
        # A red source plane, a GPU copy, then a smaller green overlay.
        # A second VMID-2 IB inherits the first IB's shader and tile state.
        src, dst = 0x40000, 0x80000
        self._program_scanout(256, 256, 8)
        self.qt.writel(d.GPU_BAR5 + d.HUBP_TILING_0, 27)
        self.qt.writel(d.GPU_BAR5 + d.OTG_V_TOTAL_0, 1124)
        self.qt.writel(d.GPU_BAR5 + d.OTG_V_BLANK_SE_0, 1080)
        self.qt.write_mem(pa + 0x3000, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        for offset, channels in [(0x3100, 0x01000001), (0x3200, 0x01000100)]:
            self.qt.write_mem(pa + offset, eng.pack([
                0x7e000280, 0x7e0202f2, 0xf800080f, channels, 0xbf810000]))
        a = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        a += pkt3(0x69, [0x318, (va + src) >> 8, 0, 0, 0, 0x828])
        a += pkt3(0x69, [0x3b0, 255 << 14 | 255])
        a += pkt3(0x69, [0x3b8, 27 << 14])
        a += pkt3(0x79, [0x242, 4])
        a += pkt3(0x76, [8, (va + 0x3100) >> 8, 0, 0, 0])
        a += pkt3(0x2d, [3, 2])
        a += pkt3(0x49, [0, 1 << 29, va + 0x2000, 0, 1, 0, 0])
        b = pkt3(0x50, [0, va + src, 0, va + dst, 0, 256 * 256 * 4])
        b += pkt3(0x69, [0x318, (va + dst) >> 8])
        b += pkt3(0x69, [0x0c, 23 << 16 | 31, 175 << 16 | 209])
        b += pkt3(0x76, [8, (va + 0x3200) >> 8, 0, 0, 0])
        b += pkt3(0x2d, [3, 2])
        b += pkt3(0x49, [0, 1 << 29, va + 0x2004, 0, 2, 0, 0])
        self.qt.write_mem(pa, eng.pack(a))
        self.qt.write_mem(pa + 0x1000, eng.pack(b))
        self.gfx_submit(indirect_buffer(va, (2 << 24) | len(a)) +
                        indirect_buffer(va + 0x1000, (2 << 24) | len(b)))
        self.wait_for(lambda: self.qt.read_mem(pa + 0x2004, 4) == eng.pack([2]))
        self.assertEqual(self.qt.read_mem(pa + 0x2000, 8), eng.pack([1, 2]), self.state())
        self.assertEqual(self.qt.read_mem(pa + src, 256 * 256 * 4),
                         b'\0\0\xff\xff' * (256 * 256))
        red, green = b'\xff\0\0', b'\0\xff\0'
        row = red * 31 + green * 178 + red * 47
        for plane, name, rgb in [(src, 'source', red * 65536),
                                 (dst, 'overlay', red * (23 * 256) + row * 152 +
                                  red * (81 * 256))]:
            self.qt.writel(d.GPU_BAR5 + d.HUBP_PRI_ADDR_0, d.FB_VM + plane)
            # First blank starts at 16 ms. Subsequent edges are a frame apart.
            self.qt.clock_step(16000000 if plane == src else 16666667)
            self.assertEqual(self.qt.readl(d.GPU_BAR5 + d.HUBP_INUSE_0), d.FB_VM + plane)
            tiled = self.qt.read_mem(pa + plane, 256 * 256 * 4)
            bgra = untile_sw27(tiled, 256, 256, 256)
            for channel in range(3):
                self.assertEqual(bgra[2 - channel::4], rgb[channel::3])
            self.assertEqual(self._dump(name), (256, 256, rgb))
        trace = self.log.read_text(errors='replace')
        self.assertNotIn('runs in software', trace)
        cp = self.state()['cp']
        self.assertEqual((cp['draw_completed'], cp['draw_skipped'], cp['draw_failed']),
                         (2, 0, 0))
        self.assertEqual(cp['nested_left'], 8192)
        self.assertTrue(cp['trace_unimp'])
        self.assertEqual(cp['pm4_left'], 131072 - cp['packets'])
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
        # Replay the real log with a project-owned descriptor. Read the
        # source via QMP only after both fences and flips have completed.
        folder = self.log.parent
        observer = Observer(folder, lambda *args: sample(self.qmp, folder, *args))
        lo, hi = struct.unpack('<QQ', eng.pack(a[:4]))
        observer.line(f'hit name=psm-direct n=1 rdi={va:#x} rsi={len(a):#x} '
                      f'[rdi]={lo:#x} [rdi+8]={hi:#x}')
        for line in trace.splitlines():
            observer.line(line)
        events = [json.loads(line) for line in (folder / 'events.jsonl').read_text().splitlines()]
        self.assertEqual([e['event'] for e in events], ['draw', 'surface'], events)
        self.assertEqual(gzip.decompress((folder / events[0]['file']).read_bytes()), eng.pack(a))
        self.assertEqual(events[0]['draws'][0]['cb0'], va + src)
        self.assertEqual(events[1]['extents'], [[pa + src, 65536]])
        self.assertEqual(gzip.decompress((folder / events[1]['file']).read_bytes()),
                         b'\0\0\xff\xff' * 16384)
        return src, dst, rgb

    def test_trace_tiled_checkpoint_with_flip_pending(self):
        """A new process must see the completed overlay until the next blank."""
        from prospero.tests import test_gpu_dcn as d

        src, dst, overlay = self.tiled_overlay()
        address = d.GPU_BAR5 + d.HUBP_INUSE_0
        self.qt.writel(d.GPU_BAR5 + d.HUBP_PRI_ADDR_0, d.FB_VM + src)
        self.assertEqual(self.qt.readl(address), d.FB_VM + dst)
        clock = self.qt.clock_step(1)
        pixels = self.qt.read_mem(d.FB_PA + dst, 256 * 256 * 4)
        backend = self.state()['cp']['backend']
        self.qmp.cmd('stop')
        with tempfile.TemporaryDirectory() as scratch:
            bundle = Path(scratch)
            stream = savestate.save_stream(self.qmp, bundle / savestate.STREAM, 30)
            self._cleanup()
            target = TestGpuCpIb()
            target.worker = self.worker
            target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
            try:
                target.setUp()
                savestate.restore_stream(target.qmp, bundle, stream, 30)
                target.qt.cmd(f'clock_set {clock}')
                cp = target.state()['cp']
                self.assertEqual(cp['backend'], backend)
                self.assertEqual((cp['draws'], cp['draw_completed']), (2, 0))
                self.assertEqual(target.qt.read_mem(d.FB_PA + 0x2000, 8), eng.pack([1, 2]))
                self.assertEqual(target.qt.read_mem(d.FB_PA + dst, len(pixels)), pixels)
                self.assertEqual(target.qt.readl(address), d.FB_VM + dst)
                self.assertEqual(target._dump('restored-overlay'), (256, 256, overlay))
                target.qmp.cmd('cont')
                target.qt.clock_step(16666667)
                self.assertEqual(target.qt.readl(address), d.FB_VM + src)
                self.assertEqual(target._dump('restored-source'),
                                 (256, 256, b'\xff\0\0' * 65536))
            finally:
                target.tearDown()
                target.doCleanups()

    def textured_draw(self, readonly=False, switch=False):
        """Render and read a real tiled color target through a pixel T#."""
        va, pa = self.map_vmid2()
        src, dst = 0x200000, 0x40000
        # A separate 2 MiB VMID 2 leaf. Only this plane loses write access.
        self.qt.writeq(0x1002008, (pa + src) | (1 << 54) | (0x37 if readonly else 0x77))
        self.pair(0x292b + 4, (va >> 12) + 1023)
        vs = [0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
              0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
              0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]
        self.qt.write_mem(pa + 0x3000, eng.pack(vs))
        for offset, channels in [(0x3100, 0x01000001), (0x3200, 0x01000100)]:
            self.qt.write_mem(pa + offset, eng.pack([
                0x7e000280, 0x7e0202f2, 0xf800080f, channels, 0xbf810000]))
        # v_cvt_u32_f32 from pixel X/Y, image_load v[2:5], v[0:1], s[0:7],
        # wait for the texture, then export MRT0.
        self.qt.write_mem(pa + 0x3300, eng.pack([
            0x7e000f00, 0x7e020f01, 0xf0000f08, 0x200, 0xbf8c0f70,
            0xf800080f, 0x05040302, 0xbf810000]))
        a = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        a += pkt3(0x69, [0x318, (va + src) >> 8, 0, 0, 0, 0x828])
        a += pkt3(0x69, [0x3b0, 127 << 14 | 127])
        a += pkt3(0x69, [0x3b8, 27 << 14])
        a += pkt3(0x79, [0x242, 4])
        for left, right, shader in [(0, 57, 0x3100), (57, 128, 0x3200)]:
            a += pkt3(0x69, [0x0c, left, 128 << 16 | right])
            a += pkt3(0x76, [8, (va + shader) >> 8, 0, 0, 0])
            a += pkt3(0x2d, [3, 2])
        # Exercise both explicit release and implicit target-switch writeback.
        if not switch:
            a += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2000, 0, 1, 0, 0])
        b = pkt3(0x69, [0x318, (va + dst) >> 8])
        b += pkt3(0x69, [0x0c, 0, 128 << 16 | 128])
        b += pkt3(0x69, [0x1b3, 0x300, 0x300])
        # BGRA source, 128x128, format 56 (RGBA8 UNORM), 2D swizzle 27.
        texture = [(va + src) >> 8, (56 << 20) | (3 << 30), (127 << 14) | 31,
                   (9 << 28) | (27 << 20) | 0xf2e, 0, 0, 0, 0]
        b += pkt3(0x76, [8, (va + 0x3300) >> 8, 0, 0, 8 << 1, *texture])
        b += pkt3(0x2d, [3, 2])
        b += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, 2, 0, 0])
        self.qt.write_mem(pa, eng.pack(a))
        self.qt.write_mem(pa + 0x1000, eng.pack(b))
        self.gfx_submit(indirect_buffer(va, (2 << 24) | len(a)) +
                        indirect_buffer(va + 0x1000, (2 << 24) | len(b)))
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2004, 4) == eng.pack([2]))
        cp = self.state()['cp']
        fences = self.qt.read_mem(pa + 0x2000, 8)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
            self.assertNotIn('runs in software', self.log.read_text(errors='replace'))
        if readonly:
            self.assertEqual(fences, bytes(8), cp)
            self.assertEqual(cp['blocked_queues'], 1)
            self.assertEqual(cp['eop_irqs'], 0)
            if cp['backend'] == 'vulkan':
                self.assertIn('render target write-back failed', cp['blocker'])
            self.assertEqual(self.qt.read_mem(pa + src, 65536), bytes(65536))
            self.assertEqual(self.qt.read_mem(pa + dst, 65536), bytes(65536))
            return
        self.assertEqual(fences, eng.pack([0 if switch else 1, 2]), cp)
        self.assertEqual(cp['draw_completed'], 3)
        self.assertEqual(cp['eop_irqs'], 1 if switch else 2)
        from prospero.render_capture import untile_sw27
        expected = (b'\0\0\xff\xff' * 57 + b'\0\xff\0\xff' * 71) * 128
        for plane in (src, dst):
            tiled = self.qt.read_mem(pa + plane, 65536)
            self.assertEqual(untile_sw27(tiled, 128, 128, 128), expected, plane)

    def test_trace_conditional_clear_and_reused_release(self):
        """A nonblack clear using indexed state, scalar constants and packed MRT0."""
        from prospero.render_capture import untile_sw27
        from prospero.render_trace import Observer

        va, pa = self.map_vmid2()
        self.qt.write_mem(pa + 0x3000, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        # s_buffer_load_dwordx4 s[8:11] through s[0:3], pack to v2 and v3.
        self.qt.write_mem(pa + 0x3100, eng.pack([
            0xf4280200, 0xfa000000, 0xbf8cc07f, 0xd52f0002, 8 | (9 << 9),
            0xd52f0003, 10 | (11 << 9), 0xf8001c0f, 0x0302, 0xbf810000]))
        self.qt.write_mem(pa + 0x3200, eng.pack([0x3f800000, 0x3e800000, 0, 0x3f800000]))
        context = [0x318, (va + 0x40000) >> 8, 0x31c, 0x828, 0x1c5, 4,
                   0x3b0, 127 << 14 | 127, 0x3b8, 27 << 14]
        shaders = [0x48, (va + 0x3000) >> 8, 8, (va + 0x3100) >> 8, 11, 4 << 1]
        self.qt.write_mem(pa + 0x3300, eng.pack(context))
        self.qt.write_mem(pa + 0x3400, eng.pack(shaders))
        skipped = write_data(va + 0x2010, 0xbad)
        head = pkt3(0x22, [va + 0x2008, 0, 0, len(skipped)])
        body = pkt3(0x9f, [va + 0x3300, 0, 1 << 31, len(context) // 2])
        body += pkt3(0x63, [va + 0x3400, 0, 1 << 31, len(shaders) // 2])
        body += pkt3(0x76, [12, va + 0x3200, 16 << 16, 1, 0x4dfac])
        body += pkt3(0x79, [0x242, 4])
        body += pkt3(0x2d, [3, 2])
        for value in (11, 33):
            body += pkt3(0x49, [0, 2 << 29, va + 0x2000, 0, value, 0, 0])
        words = head + skipped + body
        self.qt.write_mem(pa, eng.pack(words))
        self.gfx_submit(indirect_buffer(va, (2 << 24) | len(words)))
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2000, 8) == eng.pack([33, 0]))
        cp = self.state()['cp']
        self.assertEqual(cp['blocked_queues'], 0, cp)
        self.assertEqual(cp['draw_completed'], 1)
        self.assertEqual(self.qt.read_mem(pa + 0x2010, 4), bytes(4))
        log = self.log.read_text(errors='replace')
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
            self.assertNotIn('runs in software', log)
        raw = self.qt.read_mem(pa + 0x40000, 65536)
        self.assertEqual(untile_sw27(raw, 128, 128, 128), b'\0\x40\xff\xff' * 16384)

        sampled = []

        def capture(vmid, address, fence):
            sampled.append((vmid, address, fence['expected']))
            if self.qt.read_mem(pa + 0x2000, 8) != eng.pack([fence['expected'], 0]):
                raise ValueError('release overwritten')
            return raw, {}

        observer = Observer(self.log.parent, capture)
        observer.signatures[va, len(words), eng.pack(head[:4])].append(1)
        for line in log.splitlines():
            observer.line(line)
        self.assertEqual(observer.streams.stats['skipped-dw'], len(skipped))
        self.assertEqual(sampled, [(2, va + 0x40000, 33)])
        self.assertEqual(observer.counts['surface'], 1)

    def sample_textures(self, fmt, cpp, texel, layouts):
        """Copy 128x128 textures laid out per AddrLib mode to sw27 targets."""
        from prospero.render_capture import untile_sw27
        va, pa = self.map_vmid2()
        self.qt.writeq(0x1002008, (pa + 0x200000) | (1 << 54) | 0x77)
        self.pair(0x292b + 4, (va >> 12) + 1023)
        self.qt.write_mem(pa + 0x3000, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        # v_cvt_u32_f32 pixel X/Y, image_load v[2:5], v[0:1], s[0:7], export.
        self.qt.write_mem(pa + 0x3300, eng.pack([
            0x7e000f00, 0x7e020f01, 0xf0000f08, 0x200, 0xbf8c0f70,
            0xf800080f, 0x05040302, 0xbf810000]))
        b = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        b += pkt3(0x69, [0x3b0, 127 << 14 | 127])
        b += pkt3(0x69, [0x3b8, 27 << 14])
        b += pkt3(0x79, [0x242, 4])
        b += pkt3(0x69, [0x0c, 0, 128 << 16 | 128])
        b += pkt3(0x69, [0x1b3, 0x300, 0x300])
        targets = []
        for i, sw in enumerate(layouts):
            src, dst = 0x200000 + i * 0x10000, 0x40000 + i * 0x10000
            pitch = 128 if sw else max(128, 256 // cpp)
            data = bytearray(1 << 16)
            for y in range(128):
                for x in range(128):
                    at = (y * pitch + x) * cpp if sw == 0 else addrlib_offset(x, y, pitch, cpp, sw)
                    data[at:at + cpp] = texel(x, y)
            self.qt.write_mem(pa + src, bytes(data))
            texture = [(va + src) >> 8, (fmt << 20) | (3 << 30), (127 << 14) | 31,
                       (9 << 28) | (sw << 20) | 0xfac, 0, 0, 0, 0]
            b += pkt3(0x69, [0x318, (va + dst) >> 8, 0, 0, 0, 0x828])
            b += pkt3(0x76, [8, (va + 0x3300) >> 8, 0, 0, 8 << 1, *texture])
            b += pkt3(0x2d, [3, 2])
            targets.append(dst)
        b += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, 2, 0, 0])
        self.qt.write_mem(pa + 0x1000, eng.pack(b))
        self.gfx_submit(indirect_buffer(va + 0x1000, (2 << 24) | len(b)))
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2004, 4) == eng.pack([2]))
        cp = self.state()['cp']
        self.assertEqual(cp['blocked_queues'], 0, cp)
        self.assertEqual(cp['draw_completed'], len(layouts), cp)
        if os.environ.get('PROSPERO_GPU_BACKEND') == 'vulkan':
            self.assertEqual(cp['backend'], 'vulkan')
        return [untile_sw27(self.qt.read_mem(pa + dst, 65536), 128, 128, 128) for dst in targets]

    def check_swizzle(self, sw, fmt, cpp):
        if cpp == 1:
            texel = lambda x, y: bytes([(x * 7 + y * 29 + (x * y >> 3)) & 0xff])
        else:
            texel = lambda x, y: bytes([x * 2, y * 2, (x ^ y) & 0xff, 0xff])
        tiled, linear = self.sample_textures(fmt, cpp, texel, [sw, 0])
        self.assertGreater(len(set(linear[i:i + 4] for i in range(0, len(linear), 4))), 200)
        self.assertEqual(tiled, linear, f'sw {sw} fmt {fmt}')

    def test_trace_texture_sw_256b_s_r8_glyph_layout(self):
        """ShellUI glyph atlases are R8 SW_256B_S textures written by the CPU."""
        self.check_swizzle(1, 1, 1)

    def test_trace_texture_sw_4kb_s_rgba8(self):
        self.check_swizzle(5, 56, 4)

    def test_trace_texture_sw_64kb_d_rgba8(self):
        self.check_swizzle(10, 56, 4)

    def test_trace_texture_sw_4kb_d_r8(self):
        self.check_swizzle(6, 1, 1)

    def test_trace_pixel_quads_feed_dpp_derivatives(self):
        """Pixel waves are 2x2 quads with helper lanes: DPP quad_perm sees
        the pixel below for ddy, also next to an odd scissor edge."""
        from prospero.render_capture import untile_sw27
        va, pa = self.map_vmid2()
        dst = 0x40000
        self.qt.write_mem(pa + 0x3000, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        self.qt.write_mem(pa + 0x3300, eng.pack([
            0xbefe0a7e,                         # s_wqm_b32 exec_lo, exec_lo
            0x7e0402fa, 0xff00ee01,             # v2 = quad_perm[2,3,2,3] v1 (POS_Y)
            0x7e0602fa, 0xff004401,             # v3 = quad_perm[0,1,0,1] v1
            0x08040702,                         # v2 = v2 - v3 (ddy)
            0x7e0802fa, 0xff00f500,             # v4 = quad_perm[1,1,3,3] v0 (POS_X)
            0x7e0a02fa, 0xff00a000,             # v5 = quad_perm[0,0,2,2] v0
            0x08080b04,                         # v4 = v4 - v5 (ddx)
            0x7e0c0280, 0x7e0e02f2,             # v6 = 0, v7 = 1.0
            0xf800080f, 0x07060204,             # export (ddx, ddy, 0, 1)
            0xbf810000]))
        b = pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        b += pkt3(0x69, [0x318, (va + dst) >> 8, 0, 0, 0, 0x828])
        b += pkt3(0x69, [0x3b0, 127 << 14 | 127])
        b += pkt3(0x69, [0x3b8, 27 << 14])
        b += pkt3(0x79, [0x242, 4])
        b += pkt3(0x69, [0x0c, 1 << 16 | 1, 128 << 16 | 128])
        b += pkt3(0x69, [0x1b3, 0x300, 0x300])
        b += pkt3(0x76, [8, (va + 0x3300) >> 8, 0, 0, 0])
        b += pkt3(0x2d, [3, 2])
        b += pkt3(0x49, [0, (1 << 29) | (2 << 24), va + 0x2004, 0, 2, 0, 0])
        self.qt.write_mem(pa + 0x1000, eng.pack(b))
        self.gfx_submit(indirect_buffer(va + 0x1000, (2 << 24) | len(b)))
        self.wait_for(lambda: self.state()['cp']['blocked_queues'] or
                      self.qt.read_mem(pa + 0x2004, 4) == eng.pack([2]))
        cp = self.state()['cp']
        self.assertEqual(cp['blocked_queues'], 0, cp)
        self.assertEqual(cp['draw_completed'], 1, cp)
        px = untile_sw27(self.qt.read_mem(pa + dst, 65536), 128, 128, 128)
        at = lambda x, y: px[(y * 128 + x) * 4:(y * 128 + x) * 4 + 4]
        self.assertEqual(at(0, 0), bytes(4))
        self.assertEqual(at(5, 0), bytes(4))
        self.assertEqual(at(0, 5), bytes(4))
        wrong = [(x, y, at(x, y).hex()) for y in range(1, 128) for x in range(1, 128)
                 if at(x, y) != b'\x00\xff\xff\xff']     # B, G=ddy, R=ddx, A
        self.assertEqual(wrong[:8], [])

    def test_trace_texture_read_after_release(self):
        self.textured_draw()

    def test_trace_texture_read_after_target_switch(self):
        self.textured_draw(switch=True)

    def test_trace_writeback_failure_blocks_release(self):
        self.textured_draw(readonly=True)

    def test_trace_writeback_failure_blocks_target_switch(self):
        self.textured_draw(readonly=True, switch=True)

    def test_trace_direct_chain_and_nested(self):
        va, pa = self.map_vmid2()
        leaf = pkt3(0x2d, [0, 2]) + write_data(va + 0x3000, 0xfeed)
        chained = indirect_buffer(va + 0x2000, (15 << 24) | len(leaf))
        chained += write_data(va + 0x3004, 0xbeef)
        direct = pkt3(0x2d, [3, 2])
        direct += indirect_buffer(va + 0x1000, (1 << 20) | len(chained))
        for i, words in enumerate([direct, chained, leaf]):
            self.qt.write_mem(pa + i * 4096, eng.pack(words))
        ring = indirect_buffer(va, (2 << 24) | len(direct), hi_reserved=0x14c0)
        self.gfx_submit(ring)
        self.wait_for(lambda: self.qt.read_mem(pa + 0x3004, 4) == eng.pack([0xbeef]))
        self.assertEqual(self.qt.read_mem(pa + 0x3000, 8), eng.pack([0xfeed, 0xbeef]))
        cp = self.state()['cp']
        trace = self.log.read_text(errors='replace')
        # Legacy trace only sees the leaf, despite both draws executing.
        self.assertIn('nested-ib gfx0.1.0 vmid=2 base=0x40002000', trace)
        self.assertNotIn('nested-ib gfx0.1.0 vmid=2 base=0x40000000', trace)
        self.assertIn('pm4 gfx0.1.0 vmid=2 depth=1 base=0x40000000', trace)
        self.assertIn('pm4 gfx0.1.0 vmid=2 depth=1 base=0x40001000', trace)
        self.assertIn('pm4 gfx0.1.0 vmid=2 depth=2 base=0x40002000', trace)
        self.assertEqual(cp['draws'], 2)
        self.assertEqual(cp['draw_skipped'], 2)
        self.assertEqual(cp['draw_completed'], 0)
        self.assertEqual(cp['draw_failed'], 0)
        from prospero.render_trace import Streams
        streams = Streams()
        complete = [ib for line in trace.splitlines() if (ib := streams.feed(line))]
        self.assertEqual([ib['data'] for ib in complete], list(map(eng.pack, [direct, leaf, chained])))
        self.assertEqual(complete[0]['draws'][0]['result'], 'unsupported-primitive')
        self.assertEqual(complete[1]['draws'][0]['result'], 'zero-count')

    def test_trace_fault_stops_fence(self):
        ring = pkt3(0x2d, [0xffffffff, 2]) + write_data(OUT, 1)
        self.gfx_submit(ring)
        self.wait_for(lambda: self.state()['cp']['blocked_queues'])
        cp = self.state()['cp']
        self.assertEqual(cp['blocked_queues'], 1)
        self.assertEqual(self.qt.read_mem(OUT, 4), bytes(4))
        self.assertIn('pm4 gfx0.1.0 vmid=0 depth=0', self.log.read_text(errors='replace'))
        self.assertEqual(cp['draw_failed'], 1)
        self.assertEqual(cp['draw_completed'], 0)

    def test_trace_mask_preserves_budgets(self):
        self.qmp.hmp('log guest_errors')
        self.assertFalse(self.state()['cp']['trace_unimp'])
        self.qt.write_mem(IB, eng.pack(indirect_buffer(IB + 256, 5)))
        self.qt.write_mem(IB + 256, eng.pack(write_data(OUT, 1)))
        self.gfx_submit(indirect_buffer(IB, 4))
        self.wait_for(lambda: self.qt.read_mem(OUT, 4) == eng.pack([1]))
        self.assertEqual(self.state()['cp']['pm4_left'], 131072)
        self.assertEqual(self.state()['cp']['nested_left'], 8192)
        self.assertNotIn('prospero-cp: pm4 ', self.log.read_text(errors='replace'))

    def wait_for(self, condition):
        end = time.monotonic() + 10
        while time.monotonic() < end:
            if condition():
                return
            time.sleep(.01)
        self.fail(self.state()['cp'])


class TestGpuCpVulkanMigration(TestGpuCpIb):
    def setUp(self):
        if not os.environ.get('PROSPERO_VULKAN_TEST'):
            self.skipTest('set PROSPERO_VULKAN_TEST=1 for a host Vulkan checkpoint')
        backend = patch.dict(os.environ, {'PROSPERO_GPU_BACKEND': 'vulkan'})
        backend.start()
        self.addCleanup(backend.stop)
        super().setUp()
        self.assertEqual(self.state()['cp']['backend'], 'vulkan')

    def wait_for(self, condition):
        deadline = time.monotonic() + 5
        while not condition():
            self.assertLess(time.monotonic(), deadline, 'GPU queue did not reach expected state')
            time.sleep(0.01)

    def test_vulkan_checkpoint_preserves_native_ib_wait(self):
        semaphore = OUT + 8
        words = write_data(OUT, 1)
        words += pkt3(0x3c, [0x13, semaphore, 0, 7, 0xffffffff, 1])
        words += write_data(OUT + 4, 9)
        self.qt.write_mem(IB, eng.pack(words))
        ring = indirect_buffer(IB, len(words))
        self.gfx_submit(ring)
        self.wait_for(lambda: self.state()['cp']['waiting_queues'] == 1)
        self.assertEqual(self.reg(HQD_CSMD_RPTR), len(ring))
        self.assertEqual(self.qt.read_mem(OUT, 8), eng.pack([1, 0]))
        self.qt.write_mem(OUT, eng.pack([2]))
        source_clock = self.qt.clock_step(1)
        if self.worker == '1':
            with tempfile.TemporaryDirectory() as refused:
                # The VM is running under qtest. Refusal must leave the
                # source usable so it can be paused and saved immediately.
                self.assertTrue(self.qmp.cmd('query-status')['running'])
                with self.assertRaisesRegex(RuntimeError, 'checkpoint requires a paused VM'):
                    savestate.save_stream(self.qmp, Path(refused) / savestate.STREAM, 30)
        self.qmp.cmd('stop')
        source_pid = self.proc.pid
        with tempfile.TemporaryDirectory() as scratch:
            bundle = Path(scratch)
            stream = savestate.save_stream(self.qmp, bundle / savestate.STREAM, 30)
            self._cleanup()
            targets = [('vulkan', self.worker), ('sw', self.worker)]
            if self.worker == '1':
                targets.append(('vulkan', '0'))
            for backend, worker in targets:
                with self.subTest(backend=backend, worker=worker):
                    target = TestGpuCpIb()
                    target.worker = worker
                    target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
                    try:
                        with patch.dict(os.environ, {'PROSPERO_GPU_BACKEND': backend}):
                            target.setUp()
                        self.assertNotEqual(target.proc.pid, source_pid)
                        self.assertEqual(target.state()['cp']['backend'],
                                         'sw-rdna-wave32' if backend == 'sw' else backend)
                        if backend != 'vulkan' or worker != self.worker:
                            with self.assertRaisesRegex(RuntimeError, 'migration failed'):
                                savestate.restore_stream(target.qmp, bundle, stream, 30)
                            continue
                        savestate.restore_stream(target.qmp, bundle, stream, 30)
                        target.qt.cmd(f'clock_set {source_clock}')
                        self.assertEqual(target.qt.read_mem(OUT, 8), eng.pack([2, 0]))
                        target.qmp.cmd('cont')
                        target.qt.write_mem(semaphore, eng.pack([7]))
                        target.qt.clock_step(1_000_000)
                        self.wait_for(lambda: target.qt.read_mem(OUT + 4, 4) == eng.pack([9]))
                        self.assertEqual(target.qt.read_mem(OUT, 8), eng.pack([2, 9]))
                        self.assertEqual(target.reg(HQD_CSMD_RPTR), len(ring))
                    finally:
                        target.doCleanups()


class TestGpuCpThreadedVulkanMigration(TestGpuCpVulkanMigration):
    worker = '1'

    def freeze_with_pending_wake(self):
        self.gfx_submit(write_data(OUT, 1))
        self.wait_for(lambda: self.qt.read_mem(OUT, 4) == eng.pack([1]))
        self.qmp.cmd('stop')
        target = TestGpuCpIb()
        target.worker = self.worker
        target.EXTRA_QEMU_ARGS = ['-incoming', 'defer']
        self.addCleanup(target.doCleanups)
        target.setUp()
        uri = f'tcp:127.0.0.1:{eng.display._free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri, **{'exit-on-error': False})
        self.qmp.cmd('migrate-set-capabilities', capabilities=[
            {'capability': 'pause-before-switchover', 'state': True}])
        self.qmp.cmd('migrate', uri=uri)
        self.wait_for(lambda: self.qmp.cmd('query-migrate')['status'] == 'pre-switchover')

        # Publish a packet while the worker is frozen, with no poll timer
        # from the previous completed packet to wake a restored worker.
        self.qt.write_mem(OUT, eng.pack([2]))
        words = write_data(OUT + 4, 9)
        rptr = self.reg(HQD_CSMD_RPTR)
        self.qt.write_mem(GFX_RING + rptr * 4, eng.pack(words))
        self.reg(HQD_WPTR, rptr + len(words))
        self.assertEqual(self.qt.read_mem(OUT, 8), eng.pack([2, 0]))
        return target, rptr + len(words)

    def test_vulkan_cancel_releases_frozen_worker_wake(self):
        _, end = self.freeze_with_pending_wake()
        self.qmp.cmd('migrate_cancel')
        self.wait_for(lambda: self.qmp.cmd('query-migrate')['status'] == 'cancelled')
        self.assertFalse(self.qmp.cmd('query-status')['running'])
        self.qmp.cmd('cont')
        self.wait_for(lambda: self.qt.read_mem(OUT, 8) == eng.pack([2, 9]))
        self.assertEqual(self.reg(HQD_CSMD_RPTR), end)

    def test_vulkan_frozen_worker_wake_reaches_destination(self):
        target, end = self.freeze_with_pending_wake()
        self.qmp.cmd('migrate-continue', state='pre-switchover')
        self.wait_for(lambda: target.qmp.cmd('query-migrate')['status'] == 'completed')
        self.assertFalse(target.qmp.cmd('query-status')['running'])
        self.assertEqual(target.qt.read_mem(OUT, 8), eng.pack([2, 0]))
        target.qmp.cmd('cont')
        target.qt.clock_step(1_000_000)
        self.wait_for(lambda: target.qt.read_mem(OUT, 8) == eng.pack([2, 9]))
        self.assertEqual(target.reg(HQD_CSMD_RPTR), end)


def load_tests(loader, standard_tests, pattern):
    suites = (unittest.TestSuite(cls(name) for name in loader.getTestCaseNames(cls)
                                if name.startswith(prefix))
              for cls, prefix in ((TestGpuCpIb, 'test_cp_ib_'),
                                  (TestNestedIb, 'test_agc_'),
                                  (TestPm4Trace, ('test_trace_', 'test_agc_')),
                                  (TestGpuCpVulkanMigration, 'test_vulkan_'),
                                  (TestGpuCpThreadedVulkanMigration, 'test_vulkan_')))
    return unittest.TestSuite(suites)
