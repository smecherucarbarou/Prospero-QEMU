# SPDX-License-Identifier: MIT
"""DCN scanout straight from a pending host Vulkan render target.

With PROSPERO_VK_LAZY_WB=1 a finished target stays in its host image and the
live-mode display (PROSPERO_DCN_LIVE=1) blits that image instead of storing it
to guest RAM first. qtest reads of guest RAM bypass the GPU model, so RAM that
still holds the old surface after a refresh proves which path ran.

Run with:
    PROSPERO_GPU_BACKEND=vulkan PROSPERO_QEMU=... \
        python -m unittest prospero.tests.test_gpu_scanout_image -v
"""
import os
import time
import unittest
from unittest.mock import patch

from prospero.tests import test_gpu_cp_ib as ib
from prospero.tests import test_gpu_dcn as display
from prospero.tests import test_gpu_engine as eng

SIZE = 256                      # 2x2 tiles of 64 KiB (sw 27, 4 bytes/pixel)
TILE = 128
TARGET = 0x80000                # surface offset in the VMID 2 leaf
FENCE = 0x2000
EDGE = 100                      # colour edge of the draw
DRAWN = 224                     # rows below keep the old contents
RED, GREEN, BLUE, WHITE = (b'\xff\0\0', b'\0\xff\0', b'\0\0\xff',
                           b'\xff\xff\xff')
OLD = b'\xff\0\0\xff'           # BGRA blue


def picture(width, height, pixel):
    return b''.join(pixel(x, y) for y in range(height) for x in range(width))


def drawn(x, y, left=RED, right=GREEN):
    return BLUE if y >= DRAWN else left if x < EDGE else right


class TestScanoutImage(ib.TestPm4Trace):
    def setUp(self):
        if os.environ.get('PROSPERO_GPU_BACKEND') != 'vulkan':
            self.skipTest('needs PROSPERO_GPU_BACKEND=vulkan')
        lazy = '0' if 'lazy_off' in self._testMethodName else '1'
        with patch.dict(os.environ, PROSPERO_VK_LAZY_WB=lazy,
                        PROSPERO_VK_LAZY_MIN='0', PROSPERO_VK_RT_CACHE='1',
                        PROSPERO_DIRTY_TRACK='1', PROSPERO_DCN_LIVE='1',
                        PROSPERO_DCN_SCALE='1', PROSPERO_DCN_FPS='0'):
            super().setUp()
        self.assertEqual(self.state()['cp']['backend'], 'vulkan')
        self.seq = 0

    # -- helpers

    def prepare(self, width=SIZE, height=SIZE, pitch=SIZE, vmid=0):
        """Shaders, an all-blue surface and a display already showing it."""
        d = display
        self.va, self.pa = self.map_vmid2()
        self.assertEqual(self.pa, d.FB_PA)
        self.qt.write_mem(self.pa + 0x3000, eng.pack([
            0x7e0202f3, 0x7e0402f3, 0x7e060280, 0x7e0802f2,
            0x7e0a02ff, 0x40400000, 0x7d840081, 0x02020b01,
            0x7d840082, 0x02040b02, 0xf80008cf, 0x04030201, 0xbf810000]))
        for offset, channels in [(0x3100, 0x01000001), (0x3200, 0x01000100)]:
            self.qt.write_mem(self.pa + offset, eng.pack([
                0x7e000280, 0x7e0202f2, 0xf800080f, channels, 0xbf810000]))
        # Six tiles, so a wider pitch still reads known memory.
        self.qt.write_mem(self.pa + TARGET, OLD * (6 * TILE * TILE))

        self._program_scanout(width, height, 8)
        self.qt.writel(d.GPU_BAR5 + d.HUBP_TILING_0, 27)
        self.qt.writel(d.GPU_BAR5 + d.HUBP_PITCH_0, pitch - 1)
        self.qt.writel(d.GPU_BAR5 + d.OTG_V_TOTAL_0, 1124)
        self.qt.writel(d.GPU_BAR5 + d.OTG_V_BLANK_SE_0, 1080)
        self.qt.writel(d.GPU_BAR5 + d.HUBP_VMID_0, vmid)
        base = self.va if vmid else d.FB_VM
        self.qt.writel(d.GPU_BAR5 + d.HUBP_PRI_ADDR_0, base + TARGET)
        self.qt.clock_step(16000000)
        self.assertEqual(self.qt.readl(d.GPU_BAR5 + d.HUBP_INUSE_0),
                         base + TARGET)
        # The first refresh resizes the panel, which always reads RAM.
        self.assert_picture('prime', width, height,
                            picture(width, height, lambda x, y: BLUE))

    def draw(self, swap=False):
        """Two scissored triangles into the tiled target, then a fence."""
        va = self.va
        self.seq += 1
        first, second = (0x3200, 0x3100) if swap else (0x3100, 0x3200)
        words = ib.pkt3(0x76, [0x48, (va + 0x3000) >> 8, 0, 0, 0])
        words += ib.pkt3(0x69, [0x318, (va + TARGET) >> 8, 0, 0, 0, 0x828])
        words += ib.pkt3(0x69, [0x3b0, (SIZE - 1) << 14 | (SIZE - 1)])
        words += ib.pkt3(0x69, [0x3b8, 27 << 14])
        words += ib.pkt3(0x79, [0x242, 4])
        for left, right, shader in [(0, EDGE, first), (EDGE, SIZE, second)]:
            words += ib.pkt3(0x69, [0x0c, left, DRAWN << 16 | right])
            words += ib.pkt3(0x76, [8, (va + shader) >> 8, 0, 0, 0])
            words += ib.pkt3(0x2d, [3, 2])
        words += ib.pkt3(0x49, [0, 1 << 29, va + FENCE, 0, self.seq, 0, 0])
        self.qt.write_mem(self.pa, eng.pack(words))
        self.gfx_submit(ib.indirect_buffer(va, (2 << 24) | len(words)))
        self.wait_for(lambda: self.qt.read_mem(self.pa + FENCE, 4) ==
                      eng.pack([self.seq]))
        cp = self.state()['cp']
        self.assertEqual((cp['draw_completed'], cp['draw_skipped'],
                          cp['draw_failed']), (2 * self.seq, 0, 0))

    def ram_reads(self):
        """Refreshes that gathered pixels from guest RAM."""
        return self.log.read_text(errors='replace').count('prospero-dcn-px:')

    def assert_picture(self, name, width, height, expected):
        # Live mode drops refreshes closer than 250 ms (host time).
        time.sleep(0.3)
        w, h, got = self._dump(name)
        self.assertEqual((w, h), (width, height))
        if got != expected:
            bad = [i // 3 for i in range(0, len(got), 3)
                   if got[i:i + 3] != expected[i:i + 3]]
            i = bad[0] * 3
            self.fail(f'{name}: {len(bad)} wrong pixels, first at '
                      f'({bad[0] % w}, {bad[0] // w}): expected '
                      f'{tuple(expected[i:i + 3])}, got {tuple(got[i:i + 3])}')

    def assert_from_image(self, name, width, height, expected):
        before = self.ram_reads()
        self.assert_old_ram()
        self.assert_picture(name, width, height, expected)
        self.assertEqual(self.ram_reads(), before, f'{name}: RAM was scanned')
        self.assert_old_ram()

    def assert_old_ram(self):
        ram = self.qt.read_mem(self.pa + TARGET, SIZE * SIZE * 4)
        self.assertTrue(ram == OLD * (SIZE * SIZE),
                        'the pending target was stored to guest RAM')

    def assert_stored_ram(self):
        ram = self.qt.read_mem(self.pa + TARGET, SIZE * SIZE * 4)
        self.assertTrue(ram != OLD * (SIZE * SIZE),
                        'the target is still not in guest RAM')

    # -- cases

    def test_scanout_pending_target_from_image(self):
        self.prepare()
        self.draw()
        self.assert_from_image('image', SIZE, SIZE, picture(SIZE, SIZE, drawn))

    def test_scanout_vmid2_surface_from_image(self):
        self.prepare(vmid=2)
        self.draw()
        self.assert_from_image('vmid2', SIZE, SIZE, picture(SIZE, SIZE, drawn))

    def test_scanout_same_frame_next_refresh(self):
        self.prepare()
        self.draw()
        expected = picture(SIZE, SIZE, drawn)
        self.assert_from_image('first', SIZE, SIZE, expected)
        self.qt.clock_step(16666667)
        self.assert_from_image('again', SIZE, SIZE, expected)

    def test_scanout_cpu_write_falls_back_to_ram(self):
        self.prepare()
        self.draw()
        self.assert_from_image('before-write', SIZE, SIZE,
                               picture(SIZE, SIZE, drawn))
        # A whole tile is the same pixels in any swizzle: bottom right.
        self.qt.write_mem(self.pa + TARGET + 3 * 65536,
                          b'\xff' * 65536)
        before = self.ram_reads()
        self.assert_picture('cpu-write', SIZE, SIZE, picture(
            SIZE, SIZE, lambda x, y: WHITE if x >= TILE and y >= TILE
            else drawn(x, y)))
        self.assertGreater(self.ram_reads(), before)
        self.assert_stored_ram()

    def test_scanout_second_draw_shows_new_contents(self):
        self.prepare()
        self.draw()
        self.assert_from_image('draw-1', SIZE, SIZE,
                               picture(SIZE, SIZE, drawn))
        self.draw(swap=True)
        self.assert_from_image('draw-2', SIZE, SIZE, picture(
            SIZE, SIZE, lambda x, y: drawn(x, y, GREEN, RED)))

    def test_scanout_narrower_surface_falls_back(self):
        self.prepare(width=TILE)
        self.draw()
        self.assert_old_ram()
        before = self.ram_reads()
        self.assert_picture('narrow', TILE, SIZE, picture(TILE, SIZE, drawn))
        self.assertGreater(self.ram_reads(), before)
        self.assert_stored_ram()

    def test_scanout_other_pitch_falls_back(self):
        self.prepare(pitch=SIZE + TILE)
        self.draw()
        self.assert_old_ram()

        def pixel(x, y):
            # Three tiles a row: the second screen row starts at tile 3.
            tile = (y // TILE) * 3 + x // TILE
            if tile >= 4:
                return BLUE
            return drawn(tile % 2 * TILE + x % TILE,
                         tile // 2 * TILE + y % TILE)

        before = self.ram_reads()
        self.assert_picture('pitch', SIZE, SIZE, picture(SIZE, SIZE, pixel))
        self.assertGreater(self.ram_reads(), before)
        self.assert_stored_ram()

    def test_scanout_shorter_surface_from_image(self):
        self.prepare(height=DRAWN - 8)
        self.draw()
        self.assert_from_image('short', SIZE, DRAWN - 8,
                               picture(SIZE, DRAWN - 8, drawn))

    def test_scanout_lazy_off_same_picture(self):
        self.prepare()
        self.draw()
        self.assert_stored_ram()
        before = self.ram_reads()
        self.assert_picture('eager', SIZE, SIZE, picture(SIZE, SIZE, drawn))
        self.assertGreater(self.ram_reads(), before)


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite(
        TestScanoutImage(name)
        for name in loader.getTestCaseNames(TestScanoutImage)
        if name.startswith('test_scanout_'))
