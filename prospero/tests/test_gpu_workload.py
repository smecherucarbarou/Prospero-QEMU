# SPDX-License-Identifier: MIT
"""SDMA-generated presentation: host writes commands/PTEs, never framebuffer RAM.

GART -> IB -> constant fill on scattered pages -> memory fence/poll ->
SDMA copy into a pitched presentation buffer -> fence/TRAP -> IH/MSI -> DCN.
No source image, host framebuffer upload, graphics backend or shader is used.
"""
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

from prospero.tests import test_gpu_engine as eng
from prospero.tests import test_gpu_dcn as display


class TestGpuWorkload(eng.TestGpuEngine):
    def test_workload_generated_720p(self):
        self.generated_frame(1280, 720)

    def test_workload_generated_1080p(self):
        self.generated_frame(1920, 1080)

    def generated_frame(self, w, h):
        va, table, ib_pa = 0x90000000, 0x1800000, 0x1700000
        v_ib, v_fence, v_wb = va + 0x10000, va + 0x40000, va + 0x41000
        v_stage, v_frame = va + 0x100000, va + 0x1000000
        pitch, frame_pa, stage_pa = w + 64, display.FB_PA, 0x4000000
        frame_bytes, stage_bytes = pitch * h * 4, w * h * 4
        original_write = self.qt.write_mem
        original_writel, original_writeq = self.qt.writel, self.qt.writeq
        uploads = []

        def check_pixel_range(addr, size):
            # Fail the test on ANY host upload into output or source pixels,
            # including initialization/clears. qtest writes are commands and
            # page tables only. The SDMA engine generates all framebuffer data.
            for low, high in ((frame_pa, frame_pa + frame_bytes),
                              (stage_pa, stage_pa + 2 * stage_bytes + 8192)):
                self.assertFalse(addr < high and addr + size > low,
                                 'host-side pixel injection forbidden')

        def guarded_write(addr, data):
            check_pixel_range(addr, len(data))
            uploads.append((addr, len(data)))
            original_write(addr, data)

        self.qt.write_mem = guarded_write
        def guarded_writel(addr, value):
            check_pixel_range(addr, 4)
            original_writel(addr, value)
        def guarded_writeq(addr, value):
            check_pixel_range(addr, 8)
            original_writeq(addr, value)
        self.qt.writel, self.qt.writeq = guarded_writel, guarded_writeq
        commands = []
        # A GPU fill initializes all presentation pixels AND stride padding.
        for offset in range(0, frame_bytes, 65536):
            commands += eng.fill_packet(v_frame + offset, 0x12345678,
                                         min(65536, frame_bytes - offset))
        for y in range(h):
            left, right = ((0xff0000, 0x00ff00) if y < h // 2 else
                           (0x0000ff, 0xffffff))
            commands += eng.fill_packet(v_stage + y * w * 4, left, w * 2)
            commands += eng.fill_packet(v_stage + (y * w + w // 2) * 4, right, w * 2)
        commands += eng.fence_packet(v_fence, 1) + eng.poll_packet(v_fence, 1)
        for y in range(h):
            commands += eng.copy_packet(v_stage + y * w * 4, v_frame + y * pitch * 4, w * 4)
        commands += eng.fence_packet(v_fence, 2) + [6, 0x51]

        end_page = ((v_frame - va) + frame_bytes + 4095) // 4096
        entries = bytearray(end_page * 8)

        def map_region(vaddr, physical, size, flags, step=4096):
            for page in range((size + 4095) // 4096):
                index = ((vaddr - va) >> 12) + page
                struct.pack_into('<Q', entries, index * 8, physical + page * step | flags)

        map_region(va, eng.RING, 4096, 0x23)  # read-only command ring
        map_region(v_ib, ib_pa, len(commands) * 4, 0x23)  # read-only IB
        map_region(v_fence, eng.FENCE, 4096, 0x63)
        map_region(v_wb, eng.WB, 4096, 0x43)
        map_region(v_stage, stage_pa, stage_bytes, 0x63, step=8192)  # noncontiguous source
        map_region(v_frame, frame_pa, frame_bytes, 0x43)  # GPU write-only target
        self.qt.write_mem(table, entries)
        self.qt.write_mem(ib_pa, eng.pack(commands))
        self.pair(0x368b, table)
        self.pair(0x36ab, va >> 12)
        self.pair(0x36cb, (va >> 12) + end_page - 1)
        self.reg(0x3620, 1)
        self.configure(va, v_wb, doorbell=True)
        self.ih_enable()
        end = self.submit([0, 0] + eng.ib_packet(v_ib, commands))
        self.assertEqual(self.qt.read_mem(eng.FENCE, 4), bytes(4))
        self.qt.writeq(eng.DB + 0x200, end)
        self.assertEqual(self.state()['blocker'], '')
        self.assertEqual(self.reg(0x2083), end)
        self.assertEqual(self.qt.read_mem(eng.FENCE, 4), eng.pack([2]))
        self.assertEqual(self.qt.read_mem(eng.WB, 8), struct.pack('<Q', end))
        self.assertEqual(self.state()['msi_deliveries'], 1)
        self.assertRegex(self.qmp.hmp('info lapic'), r'IRR\s+65\s')
        vector = struct.unpack('<8I', self.qt.read_mem(eng.IH, 32))
        self.assertEqual((vector[0], vector[4]), (8 | 224 << 8, 0x51))
        self.assertFalse(self.state()['ib_active'])

        # Now program scanout of exactly the memory generated above. DCN's
        # physical FB-window remap is independent of the SDMA GART aperture.
        self._program_scanout(w, h, 8)
        self.qt.writel(eng.BAR + display.HUBP_PITCH_0, pitch - 1)
        self.qt.writel(eng.BAR + display.OTG_V_TOTAL_0, (750 if h == 720 else 1125) - 1)
        self.qt.writel(eng.BAR + display.OTG_V_BLANK_SE_0, h)
        shot = Path(self.tmpdir.name) / f'sdma-{w}x{h}.ppm'
        self.qmp.cmd('screendump', filename=str(shot), format='ppm')
        width, height, rgb = display._parse_ppm(shot)
        expected = ((b'\xff\0\0' * (w // 2) + b'\0\xff\0' * (w // 2)) * (h // 2) +
                    (b'\0\0\xff' * (w // 2) + b'\xff\xff\xff' * (w // 2)) * (h // 2))
        self.assertEqual((width, height), (w, h))
        self.assertEqual(rgb, expected)  # ALL pixels, every row/edge
        for y in (0, h // 2, h - 1):
            self.assertEqual(self.qt.read_mem(frame_pa + (y * pitch + w) * 4, 64 * 4),
                             eng.pack([0x12345678]) * 64)
        record = dict(width=w, height=h, pitch=pitch, framebuffer_injected=False,
            generator='SDMA CONSTANT_FILL -> GART scatter -> COPY -> DCN',
            rgb_sha256=hashlib.sha256(rgb).hexdigest(),
            commands_dwords=len(commands), command_state=self.state(),
            host_uploads=uploads, ih_vector=list(vector), fence=2)
        capture = os.environ.get('PROSPERO_GPU_WORKLOAD_CAPTURE')
        if capture:
            target = Path(capture)
            target.mkdir(parents=True, exist_ok=True)
            (target / (shot.name + '.gz')).write_bytes(gzip.compress(shot.read_bytes(), mtime=0))
            (target / f'sdma-{w}x{h}.json').write_text(json.dumps(record, indent=2))


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite(TestGpuWorkload(name) for name in
        loader.getTestCaseNames(TestGpuWorkload) if name.startswith('test_workload_'))
