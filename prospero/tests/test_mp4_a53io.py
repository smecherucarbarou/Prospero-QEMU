# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for Prospero MP4 / A53IO hardware model.

Exercises the live Prospero machine's MP4 PCI function (20:00.5, 1022:13ef)
and its A53IO ring/block controller (mp4_fw.c) against a synthetic 2 MiB disk
fixture via QEMU's qtest protocol:
  1. MP4 firmware boot handshake (+0xf6000 -> +0x10500 ready + MSI vector 0)
  2. A53IO TLV boot-config submission (+0xee000/+0xef000 -> Boot Complete
     event qw0=0x4 in oring + *oring.ptr_iova advance + MSI vector 1)
  3. A53IO ring-0 admin commands: SetupFlashDevice (0xd1 / opc 0x51) and
     Shutdown (0xd2 / opc 0x52)
  4. A53IO ring-2 64 KiB block reads (opc 0x10) from synthetic disk fixture
     with exact DMA payload verification and ring-wrap handling
  5. A53IO ring-2 64 KiB block write (opc 0x50) and readback verification
  6. Error completion paths: out-of-bounds block read and unknown opcode
     (type=1, status=0x80|0x3f, result=0)

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_mp4_a53io -v
"""
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from prospero.run import Qmp

ROOT = Path(__file__).resolve().parents[2]
QEMU = os.environ.get('PROSPERO_QEMU')

# MP4 PCI BAR2 base and registers
MP4_BAR2 = 0xf0000000
MP4_STATUS = 0x10500
MP4_POST = 0xf6000
MP4_PARAM_IOVA = 0xf7000
MP4_MBX_BASE = 0xc0000
MP4_A53IO_CFG_LO = 0xee000
MP4_A53IO_CFG_HI = 0xef000

# Guest physical addresses (within 256 MiB RAM, identity-mapped when IOMMU is off)
CFG_PA = 0x01000000
IRING0_PA = 0x01010000
IRING0_PTR_PA = 0x01011000
IRING2_PA = 0x01012000
IRING2_PTR_PA = 0x01013000
ORING_PA = 0x01014000
ORING_PTR_PA = 0x01015000
DMA_READ_PA = 0x01020000
DMA_WRITE_PA = 0x01040000

LAPIC_BASE = 0xfee00000
MSI_BASE_VEC = 0x54  # vec 0=0x54 (mp4), vec 1=0x55 (a53io), vec 2=0x56 (a53mm)

A53IO_BLOCK_SIZE = 0x10000  # 64 KiB
DISK_BLOCKS = 32            # 2 MiB synthetic disk
DISK_SIZE = DISK_BLOCKS * A53IO_BLOCK_SIZE


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


class QTest:
    def __init__(self, port, timeout=15):
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=5)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        self.f = self.sock.makefile('rwb', buffering=0)

    def cmd(self, line):
        self.f.write((line + '\n').encode())
        while True:
            resp = self.f.readline().decode().strip()
            if not resp.startswith('IRQ '):
                return resp

    def readl(self, addr):
        r = self.cmd(f'readl {addr:#x}')
        assert r.startswith('OK '), r
        return int(r.split()[1], 16)

    def writel(self, addr, val):
        r = self.cmd(f'writel {addr:#x} {val & 0xffffffff:#x}')
        assert r.startswith('OK'), r

    def outl(self, port, val):
        r = self.cmd(f'outl {port:#x} {val & 0xffffffff:#x}')
        assert r.startswith('OK'), r

    def inl(self, port):
        r = self.cmd(f'inl {port:#x}')
        assert r.startswith('OK '), r
        return int(r.split()[1], 16)

    def memwrite(self, addr, data):
        # Chunk writes to fit comfortably in qtest's input line buffer
        step = 256
        for off in range(0, len(data), step):
            chunk = data[off:off + step]
            r = self.cmd(f'write {addr + off:#x} {len(chunk):#x} 0x{chunk.hex()}')
            assert r.startswith('OK'), r

    def memread(self, addr, size):
        out = bytearray()
        step = 256
        for off in range(0, size, step):
            n = min(step, size - off)
            r = self.cmd(f'read {addr + off:#x} {n:#x}')
            assert r.startswith('OK 0x'), r
            out.extend(bytes.fromhex(r[5:]))
        return bytes(out)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class A53IoFixture(unittest.TestCase):
    read_only = False

    def setUp(self):
        qemu = QEMU or str(ROOT / 'build' / 'prospero-qemu' / 'out' / 'qemu-system-x86_64.exe')
        if not Path(qemu).exists():
            self.skipTest(f'QEMU binary not found: {qemu}')
        self.tmp = Path(tempfile.mkdtemp(prefix='prospero-mp4-qtest-'))
        self.disk = self.tmp / 'a53io-ssd.img'

        # Synthetic 2 MiB disk with distinct per-block signatures
        buf = bytearray(DISK_SIZE)
        for blk in range(DISK_BLOCKS):
            off = blk * A53IO_BLOCK_SIZE
            hdr = f'A53IO-BLK-{blk:02d}----'.encode('ascii')
            buf[off:off + 16] = hdr
            # Distinct tail marker at end of 64 KiB block
            buf[off + A53IO_BLOCK_SIZE - 16:off + A53IO_BLOCK_SIZE] = (
                f'TAIL-BLK-{blk:02d}-----'.encode('ascii')
            )
            # Fill interior with deterministic pattern
            for p in range(16, A53IO_BLOCK_SIZE - 16, 4096):
                struct.pack_into('<II', buf, off + p, blk, p)
        self.disk.write_bytes(buf)
        self.disk_initial = bytes(buf)
        self._start(qemu, self.disk)

    def _start(self, qemu, disk):
        port = free_port()
        qmp_port = free_port()
        pc_bios = Path(qemu).parent / 'pc-bios'
        argv = [
            qemu,
            '-L', str(pc_bios),
            '-machine', 'prospero,memory-backend=ram',
            '-object', 'memory-backend-ram,id=ram,size=256M',
            '-accel', 'tcg',
            '-smp', '1',
            '-nodefaults',
            '-display', 'none',
            '-no-user-config',
            '-S',
            '-drive', f'if=none,id=a53io-ssd,format=raw,file={str(disk).replace(",", ",,")}' +
                      (',readonly=on' if self.read_only else ''),
            '-qtest', f'tcp:127.0.0.1:{port},server=on',
            '-qtest-log', 'none',
            '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
        ]
        self.proc = subprocess.Popen(
            argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        try:
            self.qt = QTest(port)
            self.qmp = Qmp(qmp_port)
            self._init_mp4_pci()
        except Exception:
            self.tearDown()
            raise

    def tearDown(self):
        if hasattr(self, 'qmp'):
            self.qmp.sock.close()
        if hasattr(self, 'qt'):
            self.qt.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _cfgr(self, bus, dev, fn, off):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        return self.qt.inl(0xcfc)

    def _cfgw(self, bus, dev, fn, off, val):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        self.qt.outl(0xcfc, val)

    def _init_mp4_pci(self):
        # Program 00:08.1 root port: pri=0, sec=0x20, sub=0x20, mem=0xf0000000..0xf0ffffff
        self._cfgw(0, 8, 1, 0x18, 0x00202000)
        self._cfgw(0, 8, 1, 0x20, 0xf0f0f000)
        self._cfgw(0, 8, 1, 0x04, 0x0007)
        vid_did = self._cfgr(0x20, 0, 5, 0x00)
        self.assertEqual(vid_did, 0x13ef1022, 'MP4 PCI 20:00.5 not found')

        # Assign BAR2 and enable MEM + BME
        self._cfgw(0x20, 0, 5, 0x18, MP4_BAR2)
        self._cfgw(0x20, 0, 5, 0x04, 0x0006)

        # Find and enable MSI capability (cap ID 0x05) with 4 vectors (MME=2)
        cap = self._cfgr(0x20, 0, 5, 0x34) & 0xff
        msi_cap = None
        while cap:
            hdr = self._cfgr(0x20, 0, 5, cap)
            if (hdr & 0xff) == 0x05:
                msi_cap = cap
                break
            cap = (hdr >> 8) & 0xff
        self.assertIsNotNone(msi_cap, 'MP4 MSI capability not found')
        msg_ctrl = (self._cfgr(0x20, 0, 5, msi_cap) >> 16) & 0xffff
        is_64 = bool(msg_ctrl & (1 << 7))
        self._cfgw(0x20, 0, 5, msi_cap + 0x04, LAPIC_BASE)
        if is_64:
            self._cfgw(0x20, 0, 5, msi_cap + 0x08, 0)
            self._cfgw(0x20, 0, 5, msi_cap + 0x0c, MSI_BASE_VEC)
        else:
            self._cfgw(0x20, 0, 5, msi_cap + 0x08, MSI_BASE_VEC)
        # Enable MSI (bit 0) + 4 vectors (MME = 2 in bits 6:4 -> 0x20)
        new_ctrl = (msg_ctrl & ~(0x7 << 4)) | (2 << 4) | 1
        hdr_lo = self._cfgr(0x20, 0, 5, msi_cap) & 0xffff
        self._cfgw(0x20, 0, 5, msi_cap, hdr_lo | (new_ctrl << 16))

        # Enable LAPIC SVR (bit 8) so LAPIC latches MSI interrupts in IRR
        svr = self.qt.readl(LAPIC_BASE + 0x0f0)
        self.qt.writel(LAPIC_BASE + 0x0f0, svr | 0x100)

        self.iring0_wp = 0
        self.iring2_wp = 0

    def _lapic_irr_bit(self, vec):
        reg = LAPIC_BASE + 0x200 + (vec // 32) * 0x10
        return bool((self.qt.readl(reg) >> (vec % 32)) & 1)

    def _setup_a53io_rings(self):
        self.iring0_wp = 0
        self.iring2_wp = 0
        # Clear rings and pointers
        self.qt.memwrite(IRING0_PA, bytes(256 * 4))
        self.qt.memwrite(IRING0_PTR_PA, bytes(8))
        self.qt.memwrite(IRING2_PA, bytes(256 * 4))
        self.qt.memwrite(IRING2_PTR_PA, bytes(8))
        self.qt.memwrite(ORING_PA, bytes(64 * 32))
        self.qt.memwrite(ORING_PTR_PA, bytes(8))

        # Build PS5 A53IO TLV boot config (0x8c0 bytes):
        #   +0x00: u16 ver=1, u16 num_tlvs=2, u32 magic=0x0abe4001
        #   +0x08: u64 total_size=0x8c0
        #   +0x40: TLV type=0x11 (irings: ring 0 mbx=0x01, ring 2 mbx=0x02)
        #   +0x90: TLV type=0x12 (oring: 64 entries, mbx=0x10)
        cfg = bytearray(0x8c0)
        struct.pack_into('<HHIQ', cfg, 0x00, 1, 2, 0x0abe4001, 0x8c0)

        # TLV 0: type=0x11, size=16 + 2*32 = 0x50, count=2
        struct.pack_into('<IIII', cfg, 0x40, 0x11, 0x50, 2, 0)
        struct.pack_into('<IIQQHHHH', cfg, 0x50,
                         0, 256, IRING0_PA, IRING0_PTR_PA, 0x01, 0, 0, 0)
        struct.pack_into('<IIQQHHHH', cfg, 0x70,
                         2, 256, IRING2_PA, IRING2_PTR_PA, 0x02, 0, 0, 0)

        # TLV 1: type=0x12, size=16 + 32 = 0x30, count=1
        struct.pack_into('<IIII', cfg, 0x90, 0x12, 0x30, 1, 0)
        struct.pack_into('<IIQQHHHH', cfg, 0xa0,
                         0, 64, ORING_PA, ORING_PTR_PA, 0x10, 0, 0, 0)

        self.qt.memwrite(CFG_PA, bytes(cfg))
        self.qt.writel(MP4_BAR2 + MP4_A53IO_CFG_LO, CFG_PA & 0xffffffff)
        self.qt.writel(MP4_BAR2 + MP4_A53IO_CFG_HI, CFG_PA >> 32)

    def _read_oring_wp(self):
        val = struct.unpack('<Q', self.qt.memread(ORING_PTR_PA, 8))[0]
        return val & 0x3fffffff

    def _read_oring_entry(self, idx):
        raw = self.qt.memread(ORING_PA + idx * 32, 32)
        qw0, dw2, dw3 = struct.unpack_from('<QII', raw, 0)
        return qw0, dw2, dw3

    def _submit_iring(self, ring_pa, mbx_reg, wp_attr, words):
        wp = getattr(self, wp_attr)
        for w in words:
            self.qt.memwrite(ring_pa + wp * 4, struct.pack('<I', w))
            wp = (wp + 1) % 256
        setattr(self, wp_attr, wp)
        self.qt.writel(MP4_BAR2 + MP4_MBX_BASE + (mbx_reg << 12), wp)
        return wp


class ReadOnlyA53IoFixture(A53IoFixture):
    read_only = True


class TestReadOnlyA53Io(ReadOnlyA53IoFixture):
    def test_linear_media_attach_does_not_invent_ftl_geometry(self):
        self._setup_a53io_rings()
        self._submit_iring(IRING0_PA, 1, 'iring0_wp', [0xd1])
        self.assertEqual(self._read_oring_entry(1)[0] & 7, 0)
        poison = bytes(range(16))
        self.qt.memwrite(DMA_READ_PA, poison)
        self._submit_iring(IRING0_PA, 1, 'iring0_wp', [0x2e0, DMA_READ_PA, 0])
        status, op, count = self._read_oring_entry(2)
        self.assertEqual((status & 7, op & 127, count), (1, 0x60, 0))
        self.assertEqual(self.qt.memread(DMA_READ_PA, 16), poison)

    def test_read_only_backend_delivers_data_and_rejects_writes(self):
        self._setup_a53io_rings()
        self._submit_iring(IRING2_PA, 2, 'iring2_wp', [0x310, DMA_READ_PA, 0, 100])
        qw0, dw2, count = self._read_oring_entry(1)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 127, count),
                         (0, 100, 0x10, A53IO_BLOCK_SIZE))
        self.assertEqual(self.qt.memread(DMA_READ_PA, count), self.disk_initial[:count])
        self.qt.memwrite(DMA_WRITE_PA, bytes(count))
        self._submit_iring(IRING2_PA, 2, 'iring2_wp', [0x350, DMA_WRITE_PA, 0, 101])
        qw0, dw2, count = self._read_oring_entry(2)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 127, count), (1, 101, 0x50, 0))
        self.assertEqual(self.disk.read_bytes(), self.disk_initial)


class TestMp4A53Io(A53IoFixture):
    def test_1_mp4_boot_handshake_msi_vec0(self):
        self.assertEqual(self.qt.readl(MP4_BAR2 + MP4_STATUS), 0x10110000)
        self.qt.writel(MP4_BAR2 + MP4_PARAM_IOVA, 0x10000)
        self.qt.writel(MP4_BAR2 + MP4_POST, 0x20113001)
        self.assertEqual(self.qt.readl(MP4_BAR2 + MP4_STATUS), 0x10030001)
        self.assertTrue(self._lapic_irr_bit(MSI_BASE_VEC + 0),
                        'MSI vector 0 (0x54) not latched in LAPIC IRR')

    def test_2_a53io_boot_config_and_msi_vec1(self):
        self._setup_a53io_rings()
        for pointer in (IRING0_PTR_PA, IRING2_PTR_PA):
            self.assertEqual(self.qt.memread(pointer, 8),
                             struct.pack('<II', 0x40000000, 0),
                             'Consumer queues must exist before boot completion')
        self.assertEqual(self._read_oring_wp(), 1)
        qw0, dw2, dw3 = self._read_oring_entry(0)
        self.assertEqual(qw0, 0x4, 'Boot Complete event must have type=4, subtype=0')
        self.assertEqual(dw2, 0)
        self.assertEqual(dw3, 0)
        self.assertTrue(self._lapic_irr_bit(MSI_BASE_VEC + 1),
                        'MSI vector 1 (0x55) not latched in LAPIC IRR')

    def test_3_a53io_setup_flash_device_and_shutdown(self):
        self._setup_a53io_rings()
        self.qt.memwrite(IRING0_PTR_PA + 4, struct.pack('<I', 0x12345678))
        # Ring 0: SetupFlashDevice (0xd1 -> opc=0x51, payload_words=0)
        wp = self._submit_iring(IRING0_PA, 0x01, 'iring0_wp', [0x000000d1])
        rp = struct.unpack('<H', self.qt.memread(IRING0_PTR_PA, 2))[0]
        self.assertEqual(rp, wp)
        self.assertEqual(self.qt.memread(IRING0_PTR_PA, 8),
                         struct.pack('<II', 0x40000001, 0x12345678))
        self.assertEqual(self._read_oring_wp(), 2)
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual(qw0 & 0x7, 0)           # type 0 = success
        self.assertEqual((qw0 >> 3) & 0x1f, 0)   # ring_id 0
        self.assertEqual(dw2 & 0x7f, 0x51)       # SetupFlashDevice

        # Ring 0: Shutdown (0xd2 -> opc=0x52, payload_words=0)
        wp = self._submit_iring(IRING0_PA, 0x01, 'iring0_wp', [0x000000d2])
        rp = struct.unpack('<H', self.qt.memread(IRING0_PTR_PA, 2))[0]
        self.assertEqual(rp, wp)
        self.assertEqual(self._read_oring_wp(), 3)
        qw0, dw2, _ = self._read_oring_entry(2)
        self.assertEqual(qw0 & 0x7, 0)
        self.assertEqual(dw2 & 0x7f, 0x52)

    def test_invalid_ring_config_has_no_boot_completion(self):
        self._setup_a53io_rings()
        before = self.qt.memread(ORING_PA, 64)
        # A complete descriptor list is required. A truncated final descriptor
        # must revoke old consumer queues without posting another boot event.
        self.qt.memwrite(CFG_PA + 0x98, struct.pack('<I', 2))
        self.qt.writel(MP4_BAR2 + MP4_A53IO_CFG_LO, CFG_PA)
        self.qt.writel(MP4_BAR2 + MP4_A53IO_CFG_HI, 0)
        self.assertEqual(self._read_oring_wp(), 1)
        self.assertEqual(self.qt.memread(ORING_PA, 64), before)
        self.assertEqual(self.qt.readl(IRING0_PTR_PA), 0)
        self._submit_iring(IRING0_PA, 1, 'iring0_wp', [0xd1])
        self.assertEqual(self._read_oring_wp(), 1)

    def test_4_a53io_block_read_64k(self):
        self._setup_a53io_rings()
        for idx, (blk, tag) in enumerate([(1, 0x11223344), (3, 0x55667788)], start=1):
            self.qt.memwrite(DMA_READ_PA, bytes(A53IO_BLOCK_SIZE))
            w0 = 0x10 | (3 << 8) | ((DMA_READ_PA >> 32) << 12)
            w1 = DMA_READ_PA & 0xffffffff
            w2 = blk
            w3 = tag
            wp = self._submit_iring(IRING2_PA, 0x02, 'iring2_wp', [w0, w1, w2, w3])
            rp = struct.unpack('<H', self.qt.memread(IRING2_PTR_PA, 2))[0]
            self.assertEqual(rp, wp)
            self.assertEqual(self._read_oring_wp(), idx + 1)
            qw0, dw2, dw3 = self._read_oring_entry(idx)
            self.assertEqual(qw0 & 0x7, 0)
            self.assertEqual((qw0 >> 3) & 0x1f, 2)
            self.assertEqual((qw0 >> 32) & 0xffffffff, tag)
            self.assertEqual(dw2 & 0x7f, 0x10)
            self.assertEqual(dw3, A53IO_BLOCK_SIZE)

            got = self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE)
            exp = self.disk_initial[blk * A53IO_BLOCK_SIZE:(blk + 1) * A53IO_BLOCK_SIZE]
            self.assertEqual(got, exp, f'64 KiB DMA read mismatch on block {blk}')

    def test_5_a53io_block_write_and_readback_64k(self):
        self._setup_a53io_rings()
        payload = bytearray(A53IO_BLOCK_SIZE)
        for off in range(0, A53IO_BLOCK_SIZE, 16):
            struct.pack_into('<IIII', payload, off, 0xdeadbeef, off, 0x5a5aa5a5, off ^ 0x1234)
        self.qt.memwrite(DMA_WRITE_PA, bytes(payload))

        # Write block 2 via opc 0x50
        w0 = 0x50 | (3 << 8) | ((DMA_WRITE_PA >> 32) << 12)
        self._submit_iring(IRING2_PA, 0x02, 'iring2_wp', [w0, DMA_WRITE_PA, 2, 0xabcd0001])
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual(qw0 & 0x7, 0)
        self.assertEqual((qw0 >> 32) & 0xffffffff, 0xabcd0001)
        self.assertEqual(dw2 & 0x7f, 0x50)
        self.assertEqual(dw3, A53IO_BLOCK_SIZE)

        # Read block 2 back via opc 0x10 into DMA_READ_PA
        self.qt.memwrite(DMA_READ_PA, bytes(A53IO_BLOCK_SIZE))
        w0_r = 0x10 | (3 << 8) | ((DMA_READ_PA >> 32) << 12)
        self._submit_iring(IRING2_PA, 0x02, 'iring2_wp', [w0_r, DMA_READ_PA, 2, 0xabcd0002])
        qw0, dw2, dw3 = self._read_oring_entry(2)
        self.assertEqual(qw0 & 0x7, 0)
        self.assertEqual((qw0 >> 32) & 0xffffffff, 0xabcd0002)
        self.assertEqual(dw2 & 0x7f, 0x10)
        self.assertEqual(dw3, A53IO_BLOCK_SIZE)
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE), bytes(payload))

    def test_6_a53io_error_oob_and_unknown_opcode(self):
        self._setup_a53io_rings()
        # Out-of-bounds block read (block 999 > 32 blocks)
        w0_oob = 0x10 | (3 << 8)
        self._submit_iring(IRING2_PA, 0x02, 'iring2_wp', [w0_oob, DMA_READ_PA, 999, 0xee000001])
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual(qw0 & 0x7, 1, 'OOB read must complete with error type=1')
        self.assertEqual((qw0 >> 8) & 0xff, 0x80 | 0x3f)
        self.assertEqual((qw0 >> 32) & 0xffffffff, 0xee000001)
        self.assertEqual(dw2 & 0x7f, 0x10)
        self.assertEqual(dw3, 0)
        self.assertEqual(self.qt.readl(IRING2_PTR_PA), 0xc0000004)
        # A faulted consumer stops before fetching another command. The host
        # acknowledges the error and explicitly resumes the queue.
        self.qt.writel(MP4_BAR2 + MP4_MBX_BASE + (2 << 12), 4)
        self.assertEqual(self.qt.readl(IRING2_PTR_PA), 0x40000004)
        self.qt.writel(MP4_BAR2 + MP4_MBX_BASE + (2 << 12), 0x40000004)
        # Unknown opcode 0x7e on ring 2
        w0_unk = 0x7e | (3 << 8)
        self._submit_iring(IRING2_PA, 0x02, 'iring2_wp', [w0_unk, 0, 0, 0xee000002])
        qw0, dw2, dw3 = self._read_oring_entry(2)
        self.assertEqual(qw0 & 0x7, 1, 'Unknown opcode must complete with error type=1')
        self.assertEqual((qw0 >> 8) & 0xff, 0x80 | 0x3f)
        self.assertEqual((qw0 >> 32) & 0xffffffff, 0xee000002)
        self.assertEqual(dw2 & 0x7f, 0x7e)
        self.assertEqual(dw3, 0)

    def test_7_reset_revokes_old_rings_and_preserves_backing(self):
        self._setup_a53io_rings()
        payload = bytes((i * 13 + 19) & 255 for i in range(A53IO_BLOCK_SIZE))
        self.qt.memwrite(DMA_WRITE_PA, payload)
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x350, DMA_WRITE_PA, DISK_BLOCKS - 1, 0xabcdef01])
        self.assertEqual(self._read_oring_entry(1)[0] & 7, 0)
        self.qt.writel(MP4_BAR2 + MP4_POST, 0x20113001)

        self.qmp.cmd('system_reset')
        self._init_mp4_pci()
        self.assertEqual(self.qt.readl(MP4_BAR2 + MP4_STATUS), 0x10110000)
        self.assertEqual(self.qt.readl(MP4_BAR2 + MP4_A53IO_CFG_LO), 0)
        self.assertEqual(self.qt.readl(MP4_BAR2 + MP4_A53IO_CFG_HI), 0)
        # RAM survives system_reset, but stale firmware ring descriptors must
        # not execute DMA or publish a completion before a new boot config.
        before_wp = self._read_oring_wp()
        self.qt.memwrite(DMA_READ_PA, bytes([0xa5]) * A53IO_BLOCK_SIZE)
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x310, DMA_READ_PA, DISK_BLOCKS - 1, 0xabcdef02])
        self.assertEqual(self._read_oring_wp(), before_wp)
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE),
                         bytes([0xa5]) * A53IO_BLOCK_SIZE)

        self._setup_a53io_rings()
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x310, DMA_READ_PA, DISK_BLOCKS - 1, 0xabcdef03])
        self.assertEqual(self._read_oring_entry(1)[0] & 7, 0)
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE), payload)
        with self.disk.open('rb') as f:
            f.seek((DISK_BLOCKS - 1) * A53IO_BLOCK_SIZE)
            self.assertEqual(f.read(A53IO_BLOCK_SIZE), payload)

    def test_9_a53io_nsid1_unreserve_completes(self):
        # Run 181: opcode 0x59 (BFS nsid1 unreserve) completes with success,
        # echoes the cmd[3] tag, leaves the ring running and the media intact.
        self._setup_a53io_rings()
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x59 | (3 << 8), 0xfbff6, 0xfbffe, 0x46100000])
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 0x7f, dw3), (0, 0x46100000, 0x59, 0))
        self.assertEqual(self.qt.readl(IRING2_PTR_PA) & 0x80000000, 0)
        self.qt.memwrite(DMA_READ_PA, bytes(A53IO_BLOCK_SIZE))
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x10 | (3 << 8), DMA_READ_PA, 1, 0x46100001])
        qw0, dw2, dw3 = self._read_oring_entry(2)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw3), (0, 0x46100001, A53IO_BLOCK_SIZE))
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE),
                         self.disk_initial[A53IO_BLOCK_SIZE:2 * A53IO_BLOCK_SIZE])

    def test_10_a53io_nsid1_reserve_ranges_completes(self):
        # Run 183: opcode 0x58 (BFS nsid1 reserve_ranges, w1/w2 = range-list
        # IOVA) completes like 0x59, echoing tag cmd[3].
        self._setup_a53io_rings()
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           [0x58 | (3 << 8), 0x01003000, 0, 0x37])
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 0x7f, dw3), (0, 0x37, 0x58, 0))
        self.assertEqual(self.qt.readl(IRING2_PTR_PA) & 0x80000000, 0)

    def test_8_a53io_6word_read_and_write(self):
        self._setup_a53io_rings()
        # 6-word read (opc 0x12): cmd[5] is tag (0x34), NOT block count; must
        # transfer exactly 1 block (64 KiB) without overwriting adjacent RAM.
        guard_pa = DMA_READ_PA + A53IO_BLOCK_SIZE
        self.qt.memwrite(DMA_READ_PA, bytes(A53IO_BLOCK_SIZE))
        self.qt.memwrite(guard_pa, b'\x7e' * 64)
        self._submit_iring(
            IRING2_PA, 2, 'iring2_wp',
            [0x12 | (5 << 8), DMA_READ_PA, 0, 4, 4, 0x34],
        )
        qw0, dw2, dw3 = self._read_oring_entry(1)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 0x7f, dw3),
                         (0, 0x34, 0x12, A53IO_BLOCK_SIZE))
        exp = self.disk_initial[4 * A53IO_BLOCK_SIZE:5 * A53IO_BLOCK_SIZE]
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE), exp)
        self.assertEqual(self.qt.memread(guard_pa, 64), b'\x7e' * 64)

        # 6-word write (opc 0x52): block 6 with tag 0x55
        payload = bytearray(A53IO_BLOCK_SIZE)
        for off in range(0, A53IO_BLOCK_SIZE, 16):
            struct.pack_into('<IIII', payload, off, 0xcafebabe, off, 0x12345678, off ^ 0x55aa)
        self.qt.memwrite(DMA_WRITE_PA, bytes(payload))
        self._submit_iring(
            IRING2_PA, 2, 'iring2_wp',
            [0x52 | (5 << 8), DMA_WRITE_PA, 0, 6, 6, 0x55],
        )
        qw0, dw2, dw3 = self._read_oring_entry(2)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 0x7f, dw3),
                         (0, 0x55, 0x52, A53IO_BLOCK_SIZE))

        # Read back block 6 via opc 0x12
        self.qt.memwrite(DMA_READ_PA, bytes(A53IO_BLOCK_SIZE))
        self._submit_iring(
            IRING2_PA, 2, 'iring2_wp',
            [0x12 | (5 << 8), DMA_READ_PA, 0, 6, 6, 0x56],
        )
        qw0, dw2, dw3 = self._read_oring_entry(3)
        self.assertEqual((qw0 & 7, qw0 >> 32, dw2 & 0x7f, dw3),
                         (0, 0x56, 0x12, A53IO_BLOCK_SIZE))
        self.assertEqual(self.qt.memread(DMA_READ_PA, A53IO_BLOCK_SIZE), bytes(payload))

        # Reject short 6-word command (nwords < 6)
        self._submit_iring(IRING2_PA, 2, 'iring2_wp', [0x12 | (3 << 8), DMA_READ_PA, 0, 0])
        qw0, dw2, dw3 = self._read_oring_entry(4)
        self.assertEqual((qw0 & 7, dw2 & 0x7f, dw3), (1, 0x12, 0))



class AsyncTransfers:
    """The same protocol with transfers that complete later."""

    def _start(self, qemu, disk):
        os.environ['PROSPERO_A53IO_ASYNC'] = '1'
        try:
            super()._start(qemu, disk)
        finally:
            del os.environ['PROSPERO_A53IO_ASYNC']

    def _wait_wp(self, wp, timeout=5):
        end = time.monotonic() + timeout
        while self._read_oring_wp() < wp and time.monotonic() < end:
            time.sleep(0.002)
        return self._read_oring_wp()

    def _submit_iring(self, ring_pa, mbx_reg, wp_attr, words):
        before = self._read_oring_wp()
        r = super()._submit_iring(ring_pa, mbx_reg, wp_attr, words)
        self._wait_wp(before + 1, 0.5)
        return r


class TestReadOnlyA53IoAsync(AsyncTransfers, TestReadOnlyA53Io):
    pass


class TestMp4A53IoAsync(AsyncTransfers, TestMp4A53Io):
    def test_20_many_transfers_in_flight(self):
        self._setup_a53io_rings()
        words = []
        for i in range(24):
            words += [0x310, DMA_READ_PA + i * A53IO_BLOCK_SIZE, i, 0x700 + i]
        self._submit_iring(IRING2_PA, 2, 'iring2_wp', words)
        self.assertEqual(self._wait_wp(25), 25)
        tags = set()
        for i in range(24):
            qw0, dw2, count = self._read_oring_entry(1 + i)
            self.assertEqual((qw0 & 7, dw2 & 0x7f, count),
                             (0, 0x10, A53IO_BLOCK_SIZE))
            tag = qw0 >> 32
            self.assertEqual((qw0 >> 16) & 0xffff, 4 * (tag - 0x700))
            tags.add(tag)
        self.assertEqual(tags, {0x700 + i for i in range(24)})
        self.assertEqual(self.qt.memread(DMA_READ_PA, 24 * A53IO_BLOCK_SIZE),
                         self.disk_initial[:24 * A53IO_BLOCK_SIZE])

    def test_21_error_comes_after_the_transfers_before_it(self):
        self._setup_a53io_rings()
        words = []
        for i in range(8):
            words += [0x310, DMA_READ_PA, i, 0x800 + i]
        self._submit_iring(IRING2_PA, 2, 'iring2_wp',
                           words + [0x310, DMA_READ_PA, 999, 0x8ff])
        self.assertEqual(self._wait_wp(10), 10)
        self.assertTrue(all(self._read_oring_entry(1 + i)[0] & 7 == 0
                            for i in range(8)))
        qw0, _, _ = self._read_oring_entry(9)
        self.assertEqual((qw0 & 7, qw0 >> 32), (1, 0x8ff))
        self.assertEqual(self.qt.readl(IRING2_PTR_PA), 0xc0000000 | 36)

    def test_22_reset_with_transfers_in_flight(self):
        self._setup_a53io_rings()
        words = []
        for i in range(16):
            words += [0x310, DMA_READ_PA, i, 0x900 + i]
        A53IoFixture._submit_iring(self, IRING2_PA, 2, 'iring2_wp', words)
        self.qmp.cmd('system_reset')
        self._init_mp4_pci()
        wp = self._read_oring_wp()
        time.sleep(0.2)
        self.assertEqual(self._read_oring_wp(), wp, 'completion after reset')


if __name__ == '__main__':
    unittest.main()
