# SPDX-License-Identifier: MIT
"""Focused qtest + QMP regression suite for Prospero GPU & DCN scanout.

Exercises the live Prospero machine's GPU (20:00.0, 1002:13fc) and DCN 2.0
display controller through qtest MMIO/DMA and QMP screendump:
  1. PCI identity, BAR2/BAR5 mapping, MSI capability, VM invalidation,
     CP icache handshake, and BAR2 doorbell counters.
  2. DCN OTG state transitions, blanking state, 60 Hz virtual-clock frame/line
     counters, V_ACTIVE_DISP/V_BLANK status, and HUBP flip latch.
  3. Synthetic 64x64 8:8:8:8 RGBW test pattern scanout through
     DCN_VM_FB_BASE/TOP/OFFSET remapping, HUBPRET R/B crossbar swap, and
     QEMU screendump pixel verification.
  4. DPG pattern-mode reporting and OTG disable returning to black panel.

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_gpu_dcn -v
"""
import json
import hashlib
import os
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from prospero.run import Qmp
from prospero.tests import remove_tempdir

QEMU = os.environ.get('PROSPERO_QEMU')

GPU_BAR5 = 0xf0000000
GPU_BAR2 = 0xf0200000
FB_PA = 0x02000000
FB_VM = 0x80000000

# DCN register byte offsets in BAR5
OTG_V_TOTAL_0 = 0x13fbc
OTG_V_BLANK_SE_0 = 0x13fd8
OTG_CONTROL_0 = 0x14004
OTG_BLANK_CTL_0 = 0x14008
OTG_STATUS_0 = 0x14024
OTG_STATUS_POS_0 = 0x14028
OTG_FRAME_COUNT_0 = 0x14030
OPTC_DATA_SRC_0 = 0x13e2c
DPG_CONTROL_0 = 0x13450
MPCC_TOP_SEL_0 = 0x11cc4
MPCC_OPP_ID_0 = 0x11ccc
HUBP_SURF_CONFIG_0 = 0xea94
HUBP_TILING_0 = 0xea9c
HUBP_VP_START_0 = 0xeaa4
HUBP_VP_DIM_0 = 0xeaa8
HUBP_CNTL_0 = 0xeacc
HUBP_PITCH_0 = 0xeb1c
HUBP_VMID_0 = 0xeb24
HUBP_PRI_ADDR_0 = 0xeb28
HUBP_PRI_ADDR_HI_0 = 0xeb2c
HUBP_FLIP_CTL_0 = 0xeb6c
HUBP_INUSE_0 = 0xeb94
HUBP_INUSE_HI_0 = 0xeb98
HUBPRET_CONTROL_0 = 0xecb0
DCN_VM_FB_BASE = 0xe54c
DCN_VM_FB_TOP = 0xe550
DCN_VM_FB_OFFSET = 0xe554


def _free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


class _QTest:
    def __init__(self, port):
        deadline = time.monotonic() + 10.0
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=5.0)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        self.f = self.sock.makefile('r', encoding='ascii')

    def cmd(self, line):
        self.sock.sendall((line + '\n').encode('ascii'))
        resp = self.f.readline()
        if not resp:
            raise EOFError(f'qtest EOF after {line!r}')
        resp = resp.rstrip('\r\n')
        if not resp.startswith('OK'):
            raise RuntimeError(f'qtest {line!r} -> {resp!r}')
        return resp

    def readl(self, addr):
        return int(self.cmd(f'readl 0x{addr:x}').split()[1], 16)

    def writel(self, addr, val):
        self.cmd(f'writel 0x{addr:x} 0x{val:x}')

    def writeq(self, addr, val):
        self.cmd(f'writeq 0x{addr:x} 0x{val:x}')

    def outl(self, port, val):
        self.cmd(f'outl 0x{port:x} 0x{val:x}')

    def inl(self, port):
        return int(self.cmd(f'inl 0x{port:x}').split()[1], 16)

    def write_mem(self, addr, data: bytes):
        for off in range(0, len(data), 32768):
            chunk = data[off:off + 32768]
            self.cmd(f'write 0x{addr + off:x} 0x{len(chunk):x} 0x{chunk.hex()}')

    def read_mem(self, addr, size):
        return bytes.fromhex(self.cmd(f'read 0x{addr:x} 0x{size:x}').split()[1][2:])

    def clock_step(self, ns):
        return int(self.cmd(f'clock_step {ns}').split()[1])

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


def _parse_ppm(path: Path):
    raw = path.read_bytes()
    idx = 0
    tokens = []
    while len(tokens) < 4:
        while idx < len(raw) and raw[idx] in b' \t\r\n':
            idx += 1
        if raw[idx:idx + 1] == b'#':
            while idx < len(raw) and raw[idx] != ord('\n'):
                idx += 1
            continue
        start = idx
        while idx < len(raw) and raw[idx] not in b' \t\r\n':
            idx += 1
        tokens.append(raw[start:idx].decode('ascii'))
    if tokens[0] != 'P6' or tokens[3] != '255':
        raise AssertionError(f'unexpected PPM header: {tokens}')
    w, h = int(tokens[1]), int(tokens[2])
    pixels = raw[idx + 1:]
    if len(pixels) != w * h * 3:
        raise AssertionError(f'PPM payload {len(pixels)} != {w * h * 3}')
    return w, h, pixels


class TestProsperoGpuDcn(unittest.TestCase):
    def setUp(self):
        qemu = QEMU
        if not qemu or not Path(qemu).is_file():
            self.skipTest('PROSPERO_QEMU not set or binary missing')

        self.tmpdir = tempfile.TemporaryDirectory()
        qtest_port = _free_port()
        qmp_port = _free_port()
        pc_bios = Path(qemu).parent / 'pc-bios'
        argv = [
            qemu,
            '-L', str(pc_bios),
            '-machine', 'prospero,memory-backend=ram',
            '-object', 'memory-backend-ram,id=ram,size=' + getattr(self, 'RAM_SIZE', '256M'),
            '-accel', 'qtest',
            '-cpu', 'EPYC,x-ps5lab-strict-msr=off,x-ps5lab-tsc-msr=off,'
                    'x-ps5lab-amd-lbr=off,x-ps5lab-sony-msr-experiment=off',
            '-smp', '1',
            '-nodefaults',
            '-display', 'none',
            '-no-user-config',
            '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
            '-qtest', f'tcp:127.0.0.1:{qtest_port},server=on',
            '-qtest-log', 'none',
            *getattr(self, 'EXTRA_QEMU_ARGS', []),
        ]
        self.proc = subprocess.Popen(
            argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.addCleanup(self._cleanup)
        self.qt = _QTest(qtest_port)
        self.qmp = Qmp(qmp_port)
        self._init_gpu_pci()

    def _cleanup(self):
        if getattr(self, 'qt', None) is not None:
            self.qt.close()
            self.qt = None
        if getattr(self, 'qmp', None) is not None:
            try:
                self.qmp.cmd('quit')
            except Exception:
                pass
            self.qmp.sock.close()
            self.qmp = None
        if getattr(self, 'proc', None) is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
            self.proc = None
        if getattr(self, 'tmpdir', None) is not None:
            remove_tempdir(self.tmpdir)
            self.tmpdir = None

    def _cfgr(self, bus, dev, fn, off):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        return self.qt.inl(0xcfc)

    def _cfgw(self, bus, dev, fn, off, val):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        self.qt.outl(0xcfc, val)

    def _init_gpu_pci(self):
        # Root port 00:08.1 -> bus 0x20, memory window 0xf0000000..0xf1f00000
        self._cfgw(0, 8, 1, 0x18, 0x00202000)
        self._cfgw(0, 8, 1, 0x20, 0xf1f0f000)
        self._cfgw(0, 8, 1, 0x04, 0x0007)

        vid_did = self._cfgr(0x20, 0, 0, 0x00)
        self.assertEqual(vid_did, 0x13fc1002, 'Prospero GPU 20:00.0 not found')
        cls_rev = self._cfgr(0x20, 0, 0, 0x08)
        self.assertEqual(cls_rev >> 8, 0x038000)

        # BAR2 (doorbell 64-bit) and BAR5 (registers)
        self._cfgw(0x20, 0, 0, 0x18, GPU_BAR2)
        self._cfgw(0x20, 0, 0, 0x1c, 0)
        self._cfgw(0x20, 0, 0, 0x24, GPU_BAR5)
        self._cfgw(0x20, 0, 0, 0x04, 0x0006)

    def _find_cap(self, bus, dev, fn, cap_id):
        ptr = self._cfgr(bus, dev, fn, 0x34) & 0xfc
        while ptr:
            hdr = self._cfgr(bus, dev, fn, ptr)
            if (hdr & 0xff) == cap_id:
                return ptr
            ptr = (hdr >> 8) & 0xfc
        return None

    def test_1_pci_identity_msi_and_gpu_registers(self):
        msi_cap = self._find_cap(0x20, 0, 0, 0x05)
        self.assertIsNotNone(msi_cap, 'GPU MSI capability missing')
        mc_reg = self._cfgr(0x20, 0, 0, msi_cap)
        mc = (mc_reg >> 16) & 0xffff
        self.assertEqual((mc >> 1) & 0x7, 0)  # 1 MSI vector requested (2^0)
        self._cfgw(0x20, 0, 0, msi_cap + 4, 0xfee00000)
        self._cfgw(0x20, 0, 0, msi_cap + 8, 0)
        self._cfgw(0x20, 0, 0, msi_cap + 12, 0x41)
        self._cfgw(0x20, 0, 0, msi_cap, (mc_reg & 0xffff) | ((mc | 1) << 16))
        self.assertTrue((self._cfgr(0x20, 0, 0, msi_cap) >> 16) & 1)

        # VM invalidation engines: GC hub (0x28a3 -> 0x28b5) and MM hub (0x1a6e3 -> 0x1a6f5)
        self.qt.writel(GPU_BAR5 + 0x28a3 * 4, 0x00010005)
        self.assertEqual(self.qt.readl(GPU_BAR5 + 0x28b5 * 4) & 0xffff, 0x0005)
        self.qt.writel(GPU_BAR5 + 0x1a6e3 * 4, 0x0002000a)
        self.assertEqual(self.qt.readl(GPU_BAR5 + 0x1a6f5 * 4) & 0xffff, 0x000a)

        # CP instruction-cache invalidate & prime
        for dw in (0xf843, 0xf847, 0xf84b, 0xf84f):
            self.qt.writel(GPU_BAR5 + dw * 4, (1 << 0) | (1 << 4))
            val = self.qt.readl(GPU_BAR5 + dw * 4)
            self.assertEqual(val & ((1 << 1) | (1 << 5)), (1 << 1) | (1 << 5))

        # BAR2 doorbell write
        self.qt.writeq(GPU_BAR2 + 0x100, 0x12345678)

        log = json.loads(self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='access-log'))
        self.assertEqual(log['vm_invalidations'], 2)
        self.assertEqual(log['doorbells'], 1)
        self.assertGreaterEqual(log['writes'], 6)

    def test_2_dcn_otg_state_timing_and_flip_latch(self):
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_CONTROL_0) & (1 << 16), 0)
        ppm0 = Path(self.tmpdir.name) / 'init.ppm'
        self.qmp.cmd('screendump', filename=str(ppm0), format='ppm')
        self.assertIn('no OTG running', self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='scanout'))

        # Program 1080p timing: V_TOTAL = 1125 (1124 stored), V_BLANK_SE = [0, 1080)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 1)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_CONTROL_0) & (1 << 16), 1 << 16)

        self.qt.writel(GPU_BAR5 + OTG_BLANK_CTL_0, 0x100)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_BLANK_CTL_0) & 1, 1)
        self.qt.writel(GPU_BAR5 + OTG_BLANK_CTL_0, 0x0)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_BLANK_CTL_0) & 1, 0)

        # Frame/line/status registers are readable and deterministic when OTG0 is enabled
        f0 = self.qt.readl(GPU_BAR5 + OTG_FRAME_COUNT_0)
        pos0 = self.qt.readl(GPU_BAR5 + OTG_STATUS_POS_0)
        st0 = self.qt.readl(GPU_BAR5 + OTG_STATUS_0)
        self.assertEqual(f0, 0)
        self.assertEqual(pos0, 0)
        self.assertEqual(st0, 2)  # V_ACTIVE_DISP at line 0 (vb_start=1080, vb_end=0)

        # HUBP flip latches immediately
        # SURFACE_FLIP_TYPE=1 requests immediate; pending bit is read-only.
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, (1 << 1) | (1 << 8))
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_HI_0, 0x12)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, 0x34560000)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_HI_0), 0x12)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), 0x34560000)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_FLIP_CTL_0) & (1 << 8), 0)

    def _program_scanout(self, w, h, fmt, swap_rb=False):
        self.qt.writel(GPU_BAR5 + DCN_VM_FB_BASE, (FB_VM >> 24) & 0xffffff)
        self.qt.writel(GPU_BAR5 + DCN_VM_FB_TOP, ((FB_VM + 0x01ffffff) >> 24) & 0xffffff)
        self.qt.writel(GPU_BAR5 + DCN_VM_FB_OFFSET, (FB_PA >> 24) & 0xffffff)

        self.qt.writel(GPU_BAR5 + OPTC_DATA_SRC_0, 0 << 8)   # OTG0 <- OPP0
        self.qt.writel(GPU_BAR5 + DPG_CONTROL_0, 0)
        self.qt.writel(GPU_BAR5 + MPCC_OPP_ID_0, 0)         # MPCC0 -> OPP0
        self.qt.writel(GPU_BAR5 + MPCC_TOP_SEL_0, 0)        # HUBP0 -> MPCC0

        self.qt.writel(GPU_BAR5 + HUBP_SURF_CONFIG_0, fmt)
        self.qt.writel(GPU_BAR5 + HUBP_TILING_0, 0)         # linear
        self.qt.writel(GPU_BAR5 + HUBP_VP_START_0, 0)
        self.qt.writel(GPU_BAR5 + HUBP_VP_DIM_0, (h << 16) | w)
        self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, w - 1)
        self.qt.writel(GPU_BAR5 + HUBP_CNTL_0, 0)           # unblanked, enabled
        self.qt.writel(GPU_BAR5 + HUBPRET_CONTROL_0, (2 << 22) if swap_rb else 0)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_HI_0, FB_VM >> 32)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM & 0xffffffff)

        self.qt.writel(GPU_BAR5 + OTG_BLANK_CTL_0, 0)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 1)

    def test_3_synthetic_scanout_8888_and_vm_fb_remap_screendump(self):
        w, h = 64, 64
        # 4 quadrants in 8:8:8:8 (little-endian BGRX):
        # top-left=red, top-right=green, bottom-left=blue, bottom-right=white
        buf = bytearray(w * h * 4)
        for y in range(h):
            for x in range(w):
                if y < 32 and x < 32:
                    px = 0x00FF0000
                elif y < 32 and x >= 32:
                    px = 0x0000FF00
                elif y >= 32 and x < 32:
                    px = 0x000000FF
                else:
                    px = 0x00FFFFFF
                struct.pack_into('<I', buf, (y * w + x) * 4, px)
        self.qt.write_mem(FB_PA, bytes(buf))

        self._program_scanout(w, h, fmt=8, swap_rb=False)
        ppm1 = Path(self.tmpdir.name) / 'frame1.ppm'
        self.qmp.cmd('screendump', filename=str(ppm1), format='ppm')
        sw, sh, pix = _parse_ppm(ppm1)
        self.assertEqual((sw, sh), (w, h))

        def rgb_at(px_x, px_y):
            off = (px_y * sw + px_x) * 3
            return tuple(pix[off:off + 3])

        self.assertEqual(rgb_at(8, 8), (255, 0, 0))
        self.assertEqual(rgb_at(48, 8), (0, 255, 0))
        self.assertEqual(rgb_at(8, 48), (0, 0, 255))
        self.assertEqual(rgb_at(48, 48), (255, 255, 255))

        scanout_str = self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='scanout')
        self.assertIn('OTG0 <- OPP0 <- HUBP0 64x64 fmt 8 pitch 64', scanout_str)

        # Verify HUBPRET R/B crossbar swap flips red <-> blue
        self._program_scanout(w, h, fmt=8, swap_rb=True)
        ppm2 = Path(self.tmpdir.name) / 'frame2.ppm'
        self.qmp.cmd('screendump', filename=str(ppm2), format='ppm')
        sw2, sh2, pix2 = _parse_ppm(ppm2)
        self.assertEqual((sw2, sh2), (w, h))
        self.assertEqual(tuple(pix2[(8 * sw2 + 8) * 3:(8 * sw2 + 8) * 3 + 3]), (0, 0, 255))
        self.assertEqual(tuple(pix2[(48 * sw2 + 8) * 3:(48 * sw2 + 8) * 3 + 3]), (255, 0, 0))

    def test_3b_lower_planes_show_through_the_top_one(self):
        """As in run 377: the menus on HUBP0 over a hidden plane over the application's,
        which is smaller and stretched to the screen."""
        def mpcc(m, top, bottom, control):
            for at, value in ((0, top), (4, bottom), (8, 0), (12, control)):
                self.qt.writel(GPU_BAR5 + MPCC_TOP_SEL_0 + m * 0x6c + at, value)

        def plane(n, w, h, at, pixels):
            self.qt.write_mem(FB_PA + at, struct.pack(f'<{w * h}I', *pixels))
            base = GPU_BAR5 + n * 0x370
            for reg, value in ((HUBP_SURF_CONFIG_0, 8), (HUBP_TILING_0, 0),
                               (HUBP_VP_START_0, 0), (HUBP_VP_DIM_0, h << 16 | w),
                               (HUBP_PITCH_0, w - 1), (HUBP_CNTL_0, 0), (HUBPRET_CONTROL_0, 0),
                               (HUBP_PRI_ADDR_HI_0, FB_VM + at >> 32),
                               (HUBP_PRI_ADDR_0, FB_VM + at & 0xffffffff)):
                self.qt.writel(base + reg, value)

        def picture(name):
            w, _, pixels = self._dump(name)
            return [tuple(pixels[(y * w + x) * 3:(y * w + x) * 3 + 3])
                    for x, y in ((8, 8), (24, 8), (40, 8), (56, 8), (8, 56))]

        self._program_scanout(64, 64, fmt=8)
        # columns: clear, half clear, solid, clear but with a colour of its own
        columns = (0x00000000, 0x80ff0000, 0xff00ff00, 0x00ffffff)
        plane(0, 64, 64, 0, [columns[x // 16] for y in range(64) for x in range(64)])
        plane(1, 32, 32, 0x100000,
              [0xff0000ff if y < 16 else 0xff646464 for y in range(32) for x in range(32)])
        plane(2, 64, 64, 0x200000, [0xffffffff] * 4096)
        mpcc(0, 0, 2, 0xffff0413)
        mpcc(2, 2, 1, 0xff000423)               # hidden: global alpha 0
        mpcc(1, 1, 0xf, 0xffff0411)
        self.assertEqual(picture('planes'), [(0, 0, 255), (128, 0, 127), (0, 255, 0),
                                             (0, 0, 255), (100, 100, 100)])
        mpcc(2, 2, 1, 0xffff0423)               # now opaque, it hides the lowest plane
        self.assertEqual(picture('covered')[0], (255, 255, 255))
        mpcc(0, 0, 0xf, 0xffff0411)             # not blended: the top plane alone
        self.assertEqual(picture('alone')[:3], [(0, 0, 0), (255, 0, 0), (0, 255, 0)])

    def test_3c_a_plane_cleared_through_its_dcc_keys(self):
        """Run 378: the system cleared its menus in the DCC keys, over old black pixels."""
        surface, keys, below = 0x100000, 0x200000, 0x300000
        self._program_scanout(64, 64, fmt=8)
        self.qt.write_mem(FB_PA + surface, struct.pack('<I', 0xff000000) * 0x4000)
        # 8x8 pixels a key; in mode 27 pixel (8, 0) is at 0x100 and (0, 8) at 0x200,
        # both before the pipe and bank bits, which are flipped by bits 3 to 6
        self.qt.write_mem(FB_PA + keys, b'\xff' + b'\0' * 255)
        self.qt.write_mem(FB_PA + below, struct.pack('<I', 0xff0000ff) * 4096)
        for n, tiling, pitch, at in ((1, 0, 64, below), (0, 27, 128, surface)):
            base = GPU_BAR5 + n * 0x370
            for reg, value in ((HUBP_SURF_CONFIG_0, 8), (HUBP_TILING_0, tiling),
                               (HUBP_VP_START_0, 0), (HUBP_VP_DIM_0, 64 << 16 | 64),
                               (HUBP_PITCH_0, pitch - 1), (HUBP_CNTL_0, 0),
                               (HUBPRET_CONTROL_0, 0), (0xeb68, 0 if n else 0x406),
                               (HUBP_FLIP_CTL_0, 1 << 1),       # flips at once
                               (0xeb4c, FB_VM + keys >> 32), (0xeb48, FB_VM + keys & 0xffffffff),
                               (HUBP_PRI_ADDR_HI_0, FB_VM + at >> 32),
                               (HUBP_PRI_ADDR_0, FB_VM + at & 0xffffffff)):
                self.qt.writel(base + reg, value)
        for m, values in ((0, (0, 1, 0, 0xffff0413)), (1, (1, 0xf, 0, 0xffff0411))):
            for i, value in enumerate(values):
                self.qt.writel(GPU_BAR5 + MPCC_TOP_SEL_0 + m * 0x6c + 4 * i, value)

        def colours(name):
            w, _, pixels = self._dump(name)
            return [tuple(pixels[(y * w + x) * 3:(y * w + x) * 3 + 3])
                    for x, y in ((0, 0), (7, 7), (8, 0), (0, 8), (60, 60))]

        black, blue, white = (0, 0, 0), (0, 0, 255), (255, 255, 255)
        self.assertEqual(colours('keys'), [black, black, blue, blue, blue])
        self.qt.write_mem(FB_PA + keys, b'\xc0' * 256)             # cleared to opaque white
        self.assertEqual(colours('white'), [white] * 5)
        self.qt.write_mem(FB_PA + keys, b'\0' * 256)
        self.qt.writel(GPU_BAR5 + 0xeb68, 0)                       # no DCC: the pixels
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM + surface & 0xffffffff)
        self.assertEqual(colours('pixels'), [black] * 5)

    def test_4_dpg_pattern_mode_and_disable_returns_black(self):
        w, h = 64, 64
        self.qt.write_mem(FB_PA, b'\xff' * (w * h * 4))
        self._program_scanout(w, h, fmt=8, swap_rb=False)

        # DPG pattern mode enabled -> reported, black panel
        self.qt.writel(GPU_BAR5 + DPG_CONTROL_0, (1 << 4) | 1)
        ppm_dpg = Path(self.tmpdir.name) / 'dpg.ppm'
        self.qmp.cmd('screendump', filename=str(ppm_dpg), format='ppm')
        _, _, pix_dpg = _parse_ppm(ppm_dpg)
        self.assertTrue(all(b == 0 for b in pix_dpg))
        self.assertIn('DPG pattern mode 1', self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='scanout'))

        # Disable DPG and OTG0 -> no signal, black panel
        self.qt.writel(GPU_BAR5 + DPG_CONTROL_0, 0)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 0)
        ppm_off = Path(self.tmpdir.name) / 'off.ppm'
        self.qmp.cmd('screendump', filename=str(ppm_off), format='ppm')
        _, _, pix_off = _parse_ppm(ppm_off)
        self.assertTrue(all(b == 0 for b in pix_off))
        self.assertIn('no OTG running', self.qmp.cmd('qom-get', path='/machine/prospero-gpu', property='scanout'))

    def _dump(self, name):
        capture = os.environ.get('PROSPERO_GPU_CAPTURE')
        folder = Path(capture) if capture else Path(self.tmpdir.name)
        folder.mkdir(parents=True, exist_ok=True)
        path = folder / (name + '.ppm')
        self.qmp.cmd('screendump', filename=str(path.resolve()), format='ppm')
        return _parse_ppm(path)

    def _hd_pattern(self, w, h, fmt):
        # Padded stride and nonzero viewport exercise every fetched row.
        pitch, x0, y0 = w + 64, 16, 2
        colors = (0xff0000, 0x00ff00, 0x0000ff, 0xffffff)
        expected = bytearray()
        for y in range(h):
            left, right = colors[(y >= h // 2) * 2:(y >= h // 2) * 2 + 2]
            def pixel(c):
                if fmt == 8:
                    return struct.pack('<I', c)
                return struct.pack('<I', ((c >> 16) * 1023 // 255 << 20) |
                                   (((c >> 8) & 255) * 1023 // 255 << 10) |
                                   ((c & 255) * 1023 // 255))
            row = (pixel(left) * (w // 2) + pixel(right) * (w - w // 2))
            self.qt.write_mem(FB_PA + ((y + y0) * pitch + x0) * 4, row)
            expected += left.to_bytes(3, 'big') * (w // 2)
            expected += right.to_bytes(3, 'big') * (w - w // 2)
        self._program_scanout(w, h, fmt)
        self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, pitch - 1)
        self.qt.writel(GPU_BAR5 + HUBP_VP_START_0, y0 << 16 | x0)
        # Equal FB_BASE/TOP is a valid single 16 MiB window.
        self.qt.writel(GPU_BAR5 + DCN_VM_FB_TOP, FB_VM >> 24)
        sw, sh, pix = self._dump(f'{w}x{h}-fmt{fmt}')
        self.assertEqual((sw, sh), (w, h))
        self.assertEqual(hashlib.sha256(pix).digest(), hashlib.sha256(expected).digest())
        self.assertEqual(pix, expected)

    def test_5_720p_padded_stride_viewport_and_single_window(self):
        self._hd_pattern(1280, 720, 8)

    def test_11_rgba8_and_argb16_unorm_linear_surfaces(self):
        # Linux hubp1_program_pixel_format maps RGBA8888 to 9 and
        # ARGB16161616_UNORM to 26. Check every fetched pixel, not a string.
        w, h, pitch, x0, y0 = 37, 19, 64, 3, 2
        for fmt in (9, 26):
            cpp = 8 if fmt == 26 else 4
            pixels = bytearray()
            for y in range(h):
                row = bytearray()
                for x in range(w):
                    if fmt == 9:
                        r, g, b = (x * 7) & 255, (y * 13) & 255, (x * 17 + y * 3) & 255
                        row += bytes(((x + y) & 255, b, g, r))
                    else:
                        r16, g16, b16 = (x * 1237 + y * 41) & 65535, (y * 2579 + x * 71) & 65535, (x * 7919 + y * 31) & 65535
                        row += struct.pack('<4H', b16, g16, r16, (x * y * 997) & 65535)
                        r, g, b = r16 >> 8, g16 >> 8, b16 >> 8
                    pixels += bytes((r, g, b))
                self.qt.write_mem(FB_PA + ((y + y0) * pitch + x0) * cpp, row)
            for swap in (False, True):
                with self.subTest(fmt=fmt, swap=swap):
                    self._program_scanout(w, h, fmt, swap_rb=swap)
                    self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, pitch - 1)
                    self.qt.writel(GPU_BAR5 + HUBP_VP_START_0, y0 << 16 | x0)
                    sw, sh, got = self._dump(f'openfw-fmt{fmt}-swap{int(swap)}')
                    expected = bytes(pixels)
                    if swap:
                        expected = b''.join(pixels[i:i+3][::-1] for i in range(0, len(pixels), 3))
                    self.assertEqual((sw, sh), (w, h))
                    self.assertEqual(got, expected)

    def test_12_new_surface_formats_preserve_unsupported_mode_errors(self):
        self.qt.write_mem(FB_PA, bytes([255]) * (64 * 64 * 8))
        for fmt, tiling, pitch in ((27, 0, 63), (26, 1, 63), (9, 0, 31)):
            with self.subTest(fmt=fmt, tiling=tiling, pitch=pitch):
                self._program_scanout(64, 64, fmt)
                self.qt.writel(GPU_BAR5 + HUBP_TILING_0, tiling)
                self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, pitch)
                _, _, pixels = self._dump(f'openfw-invalid-{fmt}-{tiling}-{pitch}')
                self.assertEqual(set(pixels), {0})
                self.assertIn('not rendered', self.qmp.cmd('qom-get',
                    path='/machine/prospero-gpu', property='scanout'))

    def test_13_ppm_odd_width_has_no_stride_padding(self):
        w, h = 37, 19
        self.qt.write_mem(FB_PA, bytes([255]) * (w * h * 4))
        self._program_scanout(w, h, 8)
        sw, sh, pixels = self._dump('openfw-odd-width-rgb8')
        self.assertEqual((sw, sh), (w, h))
        self.assertEqual(pixels, bytes([255]) * (w * h * 3))

    def test_6_1080p_2101010_padded_stride_and_viewport(self):
        self._hd_pattern(1920, 1080, 10)

    def test_7_virtual_timing_wrap_and_nonwrapping_vblank(self):
        frame_ns = 1000000000 // 60
        self.qt.writel(GPU_BAR5 + 0x13fa8, 2199)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 1)
        self.qt.clock_step((frame_ns * 1100 + 1124) // 1125)
        pos = self.qt.readl(GPU_BAR5 + OTG_STATUS_POS_0)
        self.assertEqual(pos & 0x7fff, 1100)
        self.assertLess(pos >> 16, 2200)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_STATUS_0), 1)
        self.qt.clock_step(frame_ns)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_FRAME_COUNT_0), 1)
        # Non-wrapping blank: [100, 200), line 1100 is active.
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 200 << 16 | 100)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_STATUS_0), 2)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 0)
        self.qt.clock_step(frame_ns * 3)
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_FRAME_COUNT_0), 0)

    def test_8_atomic_deferred_flip_lock_and_screendump(self):
        self.qt.write_mem(FB_PA, struct.pack('<I', 0xff0000) * 4096)
        self.qt.write_mem(FB_PA + 0x10000, struct.pack('<I', 0x0000ff) * 4096)
        self._program_scanout(64, 64, 8)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        # High alone must not change in-use. Lock defers even an immediate flip.
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 3)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_HI_0, 0x12)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_HI_0), 0)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_HI_0, 0)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM + 0x10000)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_FLIP_CTL_0) & 0x100, 0x100)
        # Unlock with synchronous type: old red stays until blank start.
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 0)
        self.assertEqual(self._dump('flip-before')[2], b'\xff\0\0' * 4096)
        self.qt.clock_step(16000000 - 1)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM)
        self.qt.clock_step(1)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM + 0x10000)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_FLIP_CTL_0) & 0x100, 0)
        self.assertEqual(self._dump('flip-after')[2], b'\0\0\xff' * 4096)

    def _map_scanout_vmid(self, vmid, size, pixel):
        root = 0x1000000 + vmid * 0x4000
        pd1, pd0 = root + 0x1000, root + 0x2000
        target = FB_PA + vmid * 0x200000
        self.qt.writeq(root + ((FB_VM >> 39) & 511) * 8, pd1 | 5)
        self.qt.writeq(pd1 + ((FB_VM >> 30) & 511) * 8, pd0 | 5)
        self.qt.writeq(pd0 + ((FB_VM >> 21) & 511) * 8,
                       target | (1 << 54) | 0x37)
        self.qt.write_mem(target, struct.pack('<I', pixel) * (size * size))
        for reg, value in [(0x1a6c0 + vmid, 7),
                           (0x1a72b + 2 * vmid, root | 5),
                           (0x1a74b + 2 * vmid, FB_VM >> 12),
                           (0x1a76b + 2 * vmid, (FB_VM + size * size * 4 - 1) >> 12)]:
            self.qt.writel(GPU_BAR5 + reg * 4, value)

    def test_flip_keeps_active_and_submitted_address_spaces(self):
        size = 8
        self.qt.write_mem(FB_PA, struct.pack('<I', 0xff0000) * (size * size))
        self._map_scanout_vmid(1, size, 0x00ff00)
        self._map_scanout_vmid(2, size, 0x0000ff)
        self._program_scanout(size, size, 8)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        self.assertEqual(self._dump('vmid-initial'),
                         (size, size, b'\xff\0\0' * (size * size)))

        self.qt.writel(GPU_BAR5 + HUBP_VMID_0, 1)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM)
        self.qt.writel(GPU_BAR5 + HUBP_VMID_0, 2)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_FLIP_CTL_0) & 0x100, 0x100)
        self.assertEqual(self._dump('vmid-pending'),
                         (size, size, b'\xff\0\0' * (size * size)))

        self.qt.clock_step(16000000)
        self.assertEqual(self._dump('vmid-first-latch'),
                         (size, size, b'\0\xff\0' * (size * size)))
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM)
        self.qt.clock_step(1000000000 // 60)
        self.assertEqual(self._dump('vmid-second-latch'),
                         (size, size, b'\0\0\xff' * (size * size)))

    def test_surface_lock_holds_submitted_pair(self):
        size = 8
        self._map_scanout_vmid(1, size, 0x00ff00)
        self._map_scanout_vmid(2, size, 0x0000ff)
        self._program_scanout(size, size, 8)
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 3)
        self.qt.writel(GPU_BAR5 + HUBP_VMID_0, 1)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM)
        self.qt.writel(GPU_BAR5 + HUBP_VMID_0, 2)
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 2)
        self.assertEqual(self._dump('surface-unlock')[2], b'\0\xff\0' * size**2)

    def test_surface_lock_can_hold_an_already_pending_flip(self):
        self._program_scanout(8, 8, 8)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM + 0x10000)
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 1)
        self.qt.clock_step(16000000)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM)
        self.qt.writel(GPU_BAR5 + HUBP_FLIP_CTL_0, 0)
        self.qt.clock_step(1000000000 // 60)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM + 0x10000)

    def test_pending_flip_resumes_on_otg_restart(self):
        self._program_scanout(8, 8, 8)
        self.qt.writel(GPU_BAR5 + OTG_V_TOTAL_0, 1124)
        self.qt.writel(GPU_BAR5 + OTG_V_BLANK_SE_0, 1080)
        self.qt.writel(GPU_BAR5 + HUBP_PRI_ADDR_0, FB_VM + 0x10000)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 0)
        self.qt.clock_step(20000000)
        self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 1)
        self.qt.clock_step(15999999)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM)
        self.qt.clock_step(1)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), FB_VM + 0x10000)
        self.assertFalse(self.qt.readl(GPU_BAR5 + HUBP_FLIP_CTL_0) & 0x100)

    def test_9_reset_and_reject_invalid_surface(self):
        self.qt.write_mem(FB_PA, b'\xff' * 16384)
        self._program_scanout(64, 64, 8)
        self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, 31)
        self.assertEqual(set(self._dump('bad-pitch')[2]), {0})
        self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, 63)
        self.qt.writel(GPU_BAR5 + HUBP_SURF_CONFIG_0, 99)
        self.assertEqual(set(self._dump('unsupported-format')[2]), {0})
        self.qmp.cmd('system_reset')
        self._init_gpu_pci()
        self.assertEqual(self.qt.readl(GPU_BAR5 + OTG_CONTROL_0), 0)
        self.assertEqual(self.qt.readl(GPU_BAR5 + HUBP_INUSE_0), 0)
        self.assertEqual(set(self._dump('reset')[2]), {0})

    def test_10_rgb565_and_argb1555_pixel_expansion(self):
        for fmt, colors in ((3, [0xf800, 0x07e0, 0x001f, 0xffff]),
                            (1, [0x7c00, 0x03e0, 0x001f, 0xffff])):
            with self.subTest(fmt=fmt):
                self.qt.writel(GPU_BAR5 + OTG_CONTROL_0, 0)
                # Alternating four-color bars; padding must not become pixels.
                row = b''.join(struct.pack('<H', c) * 16 for c in colors) + b'\x5a' * 32
                self.qt.write_mem(FB_PA, row * 64)
                self._program_scanout(64, 64, fmt)
                self.qt.writel(GPU_BAR5 + HUBP_PITCH_0, 79)
                w, h, pix = self._dump(f'64x64-fmt{fmt}')
                expected_row = b'\xff\0\0' * 16 + b'\0\xff\0' * 16 + b'\0\0\xff' * 16 + b'\xff\xff\xff' * 16
                self.assertEqual((w, h), (64, 64))
                self.assertEqual(pix, expected_row * 64)


if __name__ == '__main__':
    unittest.main()
