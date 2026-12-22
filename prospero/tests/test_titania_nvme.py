# SPDX-License-Identifier: MIT
"""Focused qtest regression suite for Prospero Titania NVMe (40:00.0).

Exercises the live Prospero machine's Titania F0 NVMe controller (104d:90eb)
backed by an independently generated synthetic raw disk image:
  1. PCI identity (104d:90eb, class 018000), BAR0 NVMe registers, and
     MSI-X capability targeting BAR4 (msix-exclusive-bar).
  2. Controller enable/disable lifecycle (CC.EN -> CSTS.RDY).
  3. Admin Identify Controller & Identify Namespace (verifying NSZE matches
     the synthetic disk image).
  4. I/O CQ/SQ creation and sector Write + Readback verification against both
     guest DMA buffers and the host backing file.

Run with:
    PROSPERO_QEMU=build/prospero-qemu/out/qemu-system-x86_64.exe \
        python -m unittest prospero.tests.test_titania_nvme -v
"""
import os
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from prospero.run import Qmp

QEMU = os.environ.get('PROSPERO_QEMU')

NVME_BAR0 = 0xf2000000
MSIX_BAR4 = 0xf2100000

ASQ_PA = 0x01000000
ACQ_PA = 0x01010000
ID_CTRL_PA = 0x01020000
ID_NS_PA = 0x01022000
IOCQ_PA = 0x01030000
IOSQ_PA = 0x01040000
WR_BUF_PA = 0x01050000
RD_BUF_PA = 0x01060000

DISK_SECTORS = 2048  # 1 MiB synthetic raw image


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

    def write_mem(self, addr, data: bytes):
        self.cmd(f'write 0x{addr:x} 0x{len(data):x} 0x{data.hex()}')

    def read_mem(self, addr, length: int) -> bytes:
        resp = self.cmd(f'read 0x{addr:x} 0x{length:x}')
        return bytes.fromhex(resp.split()[1][2:])

    def outl(self, port, val):
        self.cmd(f'outl 0x{port:x} 0x{val:x}')

    def inl(self, port):
        return int(self.cmd(f'inl 0x{port:x}').split()[1], 16)

    def clock_step(self, ns=100000):
        self.cmd(f'clock_step {ns}')

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


class TestTitaniaNvme(unittest.TestCase):
    def setUp(self):
        qemu = QEMU
        if not qemu or not Path(qemu).exists():
            self.skipTest('PROSPERO_QEMU not set or binary missing')

        self.tmpdir = tempfile.TemporaryDirectory()
        self.img_path = Path(self.tmpdir.name) / 'nvme-test.img'
        with open(self.img_path, 'wb') as f:
            f.write(b'\x00' * (DISK_SECTORS * 512))

        self.addCleanup(self._cleanup)
        self._start_qemu()

    def _start_qemu(self):
        qemu = QEMU

        port = _free_port()
        qmp_port = _free_port()
        pc_bios = Path(qemu).parent / 'pc-bios'
        drives = getattr(self, 'drive_args', [
            '-drive', f'if=none,id=titania-nvme,format=raw,file={self.img_path}'])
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
            *drives,
            '-S',
            '-qtest', f'tcp:127.0.0.1:{port},server=on',
            '-qtest-log', 'none',
            '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
        ]
        block_size = getattr(self, 'block_size', 512)
        argv += ['-global', f'prospero-titania-f0.logical_block_size={block_size}',
                 '-global', f'prospero-titania-f0.physical_block_size={block_size}']
        argv += getattr(self, 'extra_qemu_args', [])
        self.qemu_stderr = self.img_path.with_suffix('.stderr')
        with self.qemu_stderr.open('wb') as stderr:
            self.proc = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=stderr)
        self.qt = _QTest(port)
        self.qmp = Qmp(qmp_port)
        self._init_pci()

    def _stop_qemu(self):
        if getattr(self, 'qmp', None) is not None:
            self.qmp.sock.close()
            self.qmp = None
        if getattr(self, 'qt', None) is not None:
            self.qt.close()
            self.qt = None
        if getattr(self, 'proc', None) is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
            self.proc = None

    def _cleanup(self):
        self._stop_qemu()
        if getattr(self, 'tmpdir', None) is not None:
            self.tmpdir.cleanup()
            self.tmpdir = None

    def _cfgr(self, bus, dev, fn, off):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        return self.qt.inl(0xcfc)

    def _cfgw(self, bus, dev, fn, off, val):
        addr = 0x80000000 | (bus << 16) | (dev << 11) | (fn << 8) | (off & 0xfc)
        self.qt.outl(0xcf8, addr)
        self.qt.outl(0xcfc, val)

    def _init_pci(self):
        self._cfgw(0, 1, 1, 0x18, 0x00404000)
        self._cfgw(0, 1, 1, 0x20, 0xf4f0f200)
        self._cfgw(0, 1, 1, 0x04, 0x0007)
        vid_did = self._cfgr(0x40, 0, 0, 0x00)
        self.assertEqual(vid_did, 0x90eb104d, 'Titania F0 40:00.0 not found')
        cls_rev = self._cfgr(0x40, 0, 0, 0x08)
        self.assertEqual(cls_rev >> 8, 0x018000)

        self._cfgw(0x40, 0, 0, 0x10, NVME_BAR0)
        self._cfgw(0x40, 0, 0, 0x14, 0)
        self._cfgw(0x40, 0, 0, 0x20, MSIX_BAR4)
        self._cfgw(0x40, 0, 0, 0x24, 0)
        self._cfgw(0x40, 0, 0, 0x04, 0x0006)

    def _wait_csts_rdy(self, expected):
        for _ in range(50):
            csts = self.qt.readl(NVME_BAR0 + 0x1c)
            if (csts & 1) == expected:
                return
            time.sleep(0.01)
        self.fail(f'NVMe CSTS.RDY did not reach {expected}')

    def _submit_cmd(self, sq_pa, cq_pa, sq_db_off, cq_db_off, tail_idx, phase, cmd_bytes):
        cqe = self._submit_cqe(sq_pa, cq_pa, sq_db_off, cq_db_off,
                               tail_idx, phase, cmd_bytes)
        return (struct.unpack_from('<H', cqe, 14)[0] >> 1) & 0x7ff

    def _submit_cqe(self, sq_pa, cq_pa, sq_db_off, cq_db_off, tail_idx, phase, cmd_bytes):
        # All queues configured by this fixture have 16 entries. Preserve the
        # complete CQE for tests of CID, SQHD, SCT, DNR and phase rollover.
        sqe_pa = sq_pa + (tail_idx * 64)
        cqe_pa = cq_pa + (tail_idx * 16)
        self.qt.write_mem(sqe_pa, cmd_bytes)
        self.qt.writel(NVME_BAR0 + sq_db_off, (tail_idx + 1) % 16)
        for _ in range(100):
            try:
                cqe = self.qt.read_mem(cqe_pa, 16)
            except (OSError, EOFError) as exc:
                self.fail(f'QEMU connection lost: {exc}; '
                          f'stderr: {self.qemu_stderr.read_text(errors="replace")}')
            status_field = struct.unpack_from('<H', cqe, 14)[0]
            if (status_field & 1) == phase:
                self.qt.writel(NVME_BAR0 + cq_db_off, (tail_idx + 1) % 16)
                self.assertEqual(struct.unpack_from('<H', cqe, 12)[0],
                                 struct.unpack_from('<H', cmd_bytes, 2)[0])
                self.assertEqual(struct.unpack_from('<H', cqe, 8)[0],
                                 (tail_idx + 1) % 16)
                self.assertEqual(struct.unpack_from('<H', cqe, 10)[0],
                                 0 if sq_pa == ASQ_PA else 1)
                return cqe
            time.sleep(0.01)
        self.fail('NVMe command timed out waiting for CQE')

    def _vendor_cmd(self, cid, selector, address=0, entries=0, opcode=0xc4):
        cmd = bytearray(64)
        struct.pack_into('<I', cmd, 0, opcode | (cid << 16))
        struct.pack_into('<IQI', cmd, 48, selector, address, entries)
        return cmd

    def _events(self):
        return tuple(self.qmp.cmd('qom-get', path='/machine/prospero-titania-f0',
                                  property=prop) for prop in
                     ('event-table-address', 'event-table-entries', 'event-buffer-address'))

    def test_vendor_cqe_validation_wrap_and_msix(self):
        cap = self._cfgr(0x40, 0, 0, 0x34) & 0xff
        while cap and self._cfgr(0x40, 0, 0, cap) & 0xff != 0x11:
            cap = (self._cfgr(0x40, 0, 0, cap) >> 8) & 0xff
        self.assertNotEqual(cap, 0)
        table = MSIX_BAR4 + (self._cfgr(0x40, 0, 0, cap + 4) & ~7)
        pba = MSIX_BAR4 + (self._cfgr(0x40, 0, 0, cap + 8) & ~7)
        self.qt.writeq(table, 0xfee00000)
        self.qt.writel(table + 8, 0x40)
        self.qt.writel(table + 12, 1)  # Mask vector 0; observe pending delivery.
        ctrl = self._cfgr(0x40, 0, 0, cap)
        self._cfgw(0x40, 0, 0, cap, (ctrl | (1 << 31)) & ~(1 << 30))
        # Upstream NVMe reserves MSI-X vectors when it creates each CQ.
        self._boundary_queues()
        self.qt.writel(table + 12, 0)  # Drain queue-creation completions.
        self.qt.writel(table + 12, 1)
        self.assertEqual(self.qt.readl(pba) & 1, 0)
        before = self.img_path.read_bytes()
        sentinel = bytes([0xa7]) * 4096
        self.qt.write_mem(WR_BUF_PA, sentinel)
        self.qt.write_mem(RD_BUF_PA, sentinel)
        cases = [(self._vendor_cmd(101, 0x43, WR_BUF_PA, 65536), 0,
                  (WR_BUF_PA, 65536, 0)),
                 (self._vendor_cmd(102, 0x44, RD_BUF_PA), 0,
                  (WR_BUF_PA, 65536, RD_BUF_PA))]
        state = cases[-1][2]
        # Reserved fields and unsupported transfer modes must fail atomically.
        for offset, value in ((1, 1), (1, 0x40), (1, 0x80), (4, 1),
                              (16, 1), (24, WR_BUF_PA), (32, RD_BUF_PA),
                              (40, 1), (44, 1)):
            cmd = self._vendor_cmd(110 + len(cases), 0x44, RD_BUF_PA)
            struct.pack_into('<B' if offset == 1 else '<I', cmd, offset, value)
            cases.append((cmd, 0x4002, state))
        for selector, addr, count in ((0x43, 0, 1), (0x43, WR_BUF_PA, 0),
                                      (0x43, WR_BUF_PA + 1, 1),
                                      (0x43, WR_BUF_PA, 65537),
                                      (0x44, RD_BUF_PA + 1, 0),
                                      (0x44, RD_BUF_PA, 1)):
            cases.append((self._vendor_cmd(130 + len(cases), selector, addr, count),
                          0x4002, state))
        for opcode, selector in ((0xc8, 0x50), (0xc8, 0x60), (0xc4, 0x32),
                                 (0xc4, 0xdead), (0xff, 0)):
            cases.append((self._vendor_cmd(160 + len(cases), selector, opcode=opcode),
                          0x4001, state))
        cases += [(self._vendor_cmd(201, 0x44), 0, (WR_BUF_PA, 65536, 0)),
                  (self._vendor_cmd(202, 0x43), 0, (0, 0, 0))]
        for index, (cmd, status, expected) in enumerate(cases, 2):
            with self.subTest(index=index, cid=struct.unpack_from('<H', cmd, 2)[0]):
                cqe = self._submit_cqe(ASQ_PA, ACQ_PA, 0x1000, 0x1004,
                                       index % 16, 1 ^ ((index // 16) & 1), cmd)
                self.assertEqual(struct.unpack_from('<H', cqe, 14)[0] >> 1, status)
                self.assertEqual(struct.unpack_from('<II', cqe), (0, 0))
                self.assertEqual(self._events(), expected)
                self.assertEqual(self.qt.readl(pba) & 1, 1)
                # Unmasking delivers the pending MSI-X and clears its PBA bit.
                self.qt.writel(table + 12, 0)
                self.assertEqual(self.qt.readl(pba) & 1, 0)
                self.qt.writel(table + 12, 1)
        self.assertEqual(self.qt.read_mem(WR_BUF_PA, 4096), sentinel)
        self.assertEqual(self.qt.read_mem(RD_BUF_PA, 4096), sentinel)
        self.assertEqual(self.img_path.read_bytes(), before)

    def _migration_destination(self):
        target = type(self)(self._testMethodName)
        target.extra_qemu_args = ['-incoming', 'defer']
        self.addCleanup(target.doCleanups)
        target.setUp()
        uri = f'tcp:127.0.0.1:{_free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        self.qmp.cmd('migrate', uri=uri)
        for endpoint in (self, target):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                result = endpoint.qmp.cmd('query-migrate')
                if result.get('status') in ('completed', 'failed'):
                    break
                time.sleep(0.02)
            self.assertEqual(result.get('status'), 'completed', result)
        return target

    def test_pending_intx_completion_can_be_acknowledged_after_restore(self):
        self._boundary_queues()
        irq_bit = 1 << 19  # PCI_STATUS_INTERRUPT in the command/status dword.
        self.assertEqual(self._cfgr(0x40, 0, 0, 0x04) & irq_bit, 0)
        self.qt.write_mem(ASQ_PA + 2 * 64, self._vendor_cmd(51, 0x43, WR_BUF_PA, 1))
        self.qt.writel(NVME_BAR0 + 0x1000, 3)
        deadline = time.monotonic() + 5
        while not self._cfgr(0x40, 0, 0, 0x04) & irq_bit:
            self.assertLess(time.monotonic(), deadline, 'NVMe did not assert INTx')
            time.sleep(0.01)
        cqe = self.qt.read_mem(ACQ_PA + 2 * 16, 16)
        self.assertEqual(struct.unpack_from('<HH', cqe, 12), (51, 1))

        target = self._migration_destination()
        self.assertEqual(target.qt.read_mem(ACQ_PA + 2 * 16, 16), cqe)
        self.assertNotEqual(target._cfgr(0x40, 0, 0, 0x04) & irq_bit, 0)
        target.qt.writel(NVME_BAR0 + 0x1004, 3)
        self.assertEqual(target._cfgr(0x40, 0, 0, 0x04) & irq_bit, 0)
        self.assertEqual(target._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004,
                                            3, 1, self._vendor_cmd(52, 0x44, RD_BUF_PA)), 0)
        self.assertEqual(target._cfgr(0x40, 0, 0, 0x04) & irq_bit, 0)

    def test_events_migrate_with_live_queues_and_reset(self):
        self._boundary_queues()
        for index, cmd in enumerate((self._vendor_cmd(51, 0x43, 0x53060000, 65536),
                                     self._vendor_cmd(52, 0x44, 0x800000000)), 2):
            self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004,
                                              index, 1, cmd), 0)
        expected = (0x53060000, 65536, 0x800000000)
        self.assertEqual(self._events(), expected)
        target = self._migration_destination()
        self.assertEqual(target._events(), expected)
        # Source is paused: QEMU leaves incoming backends inactive until cont.
        # Activate explicitly so qtest can exercise DMA without running CPUs.
        target.qmp.cmd('blockdev-set-active', active=True)
        # Continue from the migrated admin head/tail, without queue recreation.
        cmd = self._vendor_cmd(53, 0x50, opcode=0xc8)
        cqe = target._submit_cqe(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 4, 1, cmd)
        self.assertEqual(struct.unpack_from('<H', cqe, 14)[0] >> 1, 0x4001)
        self.assertEqual(target._events(), expected)
        pattern = bytes((i * 13 + 19) & 255 for i in range(512))
        target.qt.write_mem(WR_BUF_PA, pattern)
        self.assertEqual(target._boundary_io(1, 7, 0, 0, WR_BUF_PA), 0)
        self.assertEqual(target._boundary_io(0, 0, 0, 1), 0)
        self.assertEqual(target._boundary_io(2, 7, 0, 2), 0)
        self.assertEqual(target.qt.read_mem(RD_BUF_PA, 512), pattern)
        self.assertEqual(target.img_path.read_bytes()[7 * 512:8 * 512], pattern)
        self.assertEqual(self.img_path.read_bytes(), bytes(DISK_SECTORS * 512))
        target.qmp.cmd('system_reset')
        target._init_pci()
        target._wait_csts_rdy(0)
        self.assertEqual(target._events(), (0, 0, 0))
        target._boundary_queues()
        self.assertEqual(target._boundary_io(2, 7, 0, 0), 0)
        self.assertEqual(target.qt.read_mem(RD_BUF_PA, 512), pattern)

    def test_1_msix_bar4_and_registers(self):
        cap_lo = self.qt.readl(NVME_BAR0 + 0x00)
        cap_hi = self.qt.readl(NVME_BAR0 + 0x04)
        self.assertNotEqual(cap_lo | cap_hi, 0)
        vs = self.qt.readl(NVME_BAR0 + 0x08)
        self.assertGreaterEqual(vs, 0x00010000)
        self.assertEqual(self.qt.readl(NVME_BAR0 + 0x1c) & 1, 0)

        ptr = self._cfgr(0x40, 0, 0, 0x34) & 0xff
        msix_cap = None
        for _ in range(16):
            if ptr == 0:
                break
            hdr = self._cfgr(0x40, 0, 0, ptr)
            if (hdr & 0xff) == 0x11:
                msix_cap = ptr
                break
            ptr = (hdr >> 8) & 0xff
        self.assertIsNotNone(msix_cap, 'MSI-X capability missing on 40:00.0')
        tbl_off = self._cfgr(0x40, 0, 0, msix_cap + 4)
        pba_off = self._cfgr(0x40, 0, 0, msix_cap + 8)
        self.assertEqual(tbl_off & 0x7, 4, 'Titania F0 MSI-X table must be on BAR4')
        self.assertEqual(pba_off & 0x7, 4, 'Titania F0 MSI-X PBA must be on BAR4')

    def test_2_admin_identify_and_io_write_read(self):
        self._admin_identify_and_io_write_read()

    def _admin_identify_and_io_write_read(self):
        self.qt.write_mem(ASQ_PA, b'\x00' * 4096)
        self.qt.write_mem(ACQ_PA, b'\x00' * 4096)
        self.qt.write_mem(IOCQ_PA, b'\x00' * 4096)
        self.qt.write_mem(IOSQ_PA, b'\x00' * 4096)

        self.qt.writel(NVME_BAR0 + 0x24, 0x000f000f)  # AQA: 16 entries each
        self.qt.writeq(NVME_BAR0 + 0x28, ASQ_PA)
        self.qt.writeq(NVME_BAR0 + 0x30, ACQ_PA)
        self.qt.writel(NVME_BAR0 + 0x14, 0x00460001)  # CC: EN=1, IOSQES=6, IOCQES=4
        self._wait_csts_rdy(1)

        # Admin 0: Identify Controller (OPC=0x06, CNS=1)
        cmd = bytearray(64)
        struct.pack_into('<I', cmd, 0, 0x06 | (1 << 16))
        struct.pack_into('<Q', cmd, 24, ID_CTRL_PA)
        struct.pack_into('<I', cmd, 40, 1)
        self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 0, 1, bytes(cmd)), 0)
        ctrl = self.qt.read_mem(ID_CTRL_PA, 64)
        self.assertNotEqual(ctrl[:4], b'\x00\x00\x00\x00')

        # Admin 1: Identify Namespace (OPC=0x06, NSID=1, CNS=0)
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, 0x06 | (2 << 16), 1)
        struct.pack_into('<Q', cmd, 24, ID_NS_PA)
        self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 1, 1, bytes(cmd)), 0)
        nsze = struct.unpack_from('<Q', self.qt.read_mem(ID_NS_PA, 16), 0)[0]
        self.assertEqual(nsze, DISK_SECTORS)

        # Admin 2: Create I/O CQ (OPC=0x05, QID=1, QSIZE=15, PC=1)
        cmd = bytearray(64)
        struct.pack_into('<I', cmd, 0, 0x05 | (3 << 16))
        struct.pack_into('<Q', cmd, 24, IOCQ_PA)
        struct.pack_into('<II', cmd, 40, (15 << 16) | 1, 1)
        self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 2, 1, bytes(cmd)), 0)

        # Admin 3: Create I/O SQ (OPC=0x01, QID=1, QSIZE=15, CQID=1, PC=1)
        cmd = bytearray(64)
        struct.pack_into('<I', cmd, 0, 0x01 | (4 << 16))
        struct.pack_into('<Q', cmd, 24, IOSQ_PA)
        struct.pack_into('<II', cmd, 40, (15 << 16) | 1, (1 << 16) | 1)
        self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 3, 1, bytes(cmd)), 0)

        # I/O 0: Write 1 sector at LBA 4 (512 bytes)
        pattern = bytes((i * 17 + 0x5a) & 0xff for i in range(512))
        self.qt.write_mem(WR_BUF_PA, pattern)
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, 0x01 | (5 << 16), 1)
        struct.pack_into('<Q', cmd, 24, WR_BUF_PA)
        struct.pack_into('<QI', cmd, 40, 4, 0)  # SLBA=4, NLB=0 (1 block)
        self.assertEqual(self._submit_cmd(IOSQ_PA, IOCQ_PA, 0x1008, 0x100c, 0, 1, bytes(cmd)), 0)

        # I/O 1: Read 1 sector at LBA 4 back into RD_BUF_PA
        self.qt.write_mem(RD_BUF_PA, b'\x00' * 512)
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, 0x02 | (6 << 16), 1)
        struct.pack_into('<Q', cmd, 24, RD_BUF_PA)
        struct.pack_into('<QI', cmd, 40, 4, 0)
        self.assertEqual(self._submit_cmd(IOSQ_PA, IOCQ_PA, 0x1008, 0x100c, 1, 1, bytes(cmd)), 0)
        self.assertEqual(self.qt.read_mem(RD_BUF_PA, 512), pattern)

        # Verify backing file on host received the write at LBA 4
        with open(self.img_path, 'rb') as f:
            f.seek(4 * 512)
            self.assertEqual(f.read(512), pattern)

        # Disable controller cleanly
        self.qt.writel(NVME_BAR0 + 0x14, 0)
        self._wait_csts_rdy(0)

    def test_3_persistent_sector_survives_independent_qemu_process(self):
        self._admin_identify_and_io_write_read()
        first_pid = self.proc.pid
        self._stop_qemu()
        self._start_qemu()
        self.assertNotEqual(first_pid, self.proc.pid)
        # Fresh guest RAM and controller queues, same backing file. The
        # second process performs only queue setup and an NVMe READ.
        for pa in (ASQ_PA, ACQ_PA, IOCQ_PA, IOSQ_PA):
            self.qt.write_mem(pa, bytes(4096))
        self.qt.writel(NVME_BAR0 + 0x24, 0x000f000f)
        self.qt.writeq(NVME_BAR0 + 0x28, ASQ_PA)
        self.qt.writeq(NVME_BAR0 + 0x30, ACQ_PA)
        self.qt.writel(NVME_BAR0 + 0x14, 0x00460001)
        self._wait_csts_rdy(1)
        for i, (op, pa, flags) in enumerate(((5, IOCQ_PA, 1), (1, IOSQ_PA, 0x10001))):
            cmd = bytearray(64)
            struct.pack_into('<I', cmd, 0, op | ((i + 1) << 16))
            struct.pack_into('<Q', cmd, 24, pa)
            struct.pack_into('<II', cmd, 40, (15 << 16) | 1, flags)
            self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, i, 1, cmd), 0)
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, 2 | (3 << 16), 1)
        struct.pack_into('<Q', cmd, 24, RD_BUF_PA)
        struct.pack_into('<QI', cmd, 40, 4, 0)
        self.assertEqual(self._submit_cmd(IOSQ_PA, IOCQ_PA, 0x1008, 0x100c, 0, 1, cmd), 0)
        expected = bytes((i * 17 + 0x5a) & 0xff for i in range(512))
        self.assertEqual(self.qt.read_mem(RD_BUF_PA, 512), expected)

    def _boundary_queues(self):
        for pa in (ASQ_PA, ACQ_PA, IOCQ_PA, IOSQ_PA):
            self.qt.write_mem(pa, bytes(4096))
        self.qt.writel(NVME_BAR0 + 0x24, 0x000f000f)
        self.qt.writeq(NVME_BAR0 + 0x28, ASQ_PA)
        self.qt.writeq(NVME_BAR0 + 0x30, ACQ_PA)
        self.qt.writel(NVME_BAR0 + 0x14, 0x00460001)
        self._wait_csts_rdy(1)
        for i, (op, pa, flags) in enumerate(((5, IOCQ_PA, 1), (1, IOSQ_PA, 0x10001))):
            cmd = bytearray(64)
            struct.pack_into('<I', cmd, 0, op | ((i + 1) << 16))
            struct.pack_into('<Q', cmd, 24, pa)
            struct.pack_into('<II', cmd, 40, (15 << 16) | 1, flags)
            self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, i, 1, cmd), 0)

    def test_event_buffer_registration_and_reset(self):
        self._boundary_queues()
        def address():
            return self.qmp.cmd('qom-get', path='/machine/prospero-titania-f0',
                                property='event-buffer-address')
        self.assertEqual(address(), 0)

        # Valid registration, malformed replacement, unknown geometry request,
        # and unregister. Only the exact supported selector changes state.
        cases = ((0x44, WR_BUF_PA, 0, WR_BUF_PA),
                 (0x44, WR_BUF_PA + 1, 2, WR_BUF_PA),
                 (0x32, WR_BUF_PA, 1, WR_BUF_PA),
                 (0x44, 0, 0, 0),
                 (0x44, WR_BUF_PA, 0, WR_BUF_PA))
        pattern = bytes([0xA7]) * 4096
        self.qt.write_mem(WR_BUF_PA, pattern)
        for i, (selector, bus_addr, status, expected) in enumerate(cases, 2):
            cmd = bytearray(64)
            struct.pack_into('<I', cmd, 0, 0xc4 | ((i + 1) << 16))
            struct.pack_into('<IQ', cmd, 48, selector, bus_addr)
            result = self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, i, 1, cmd)
            self.assertEqual(result, status)
            self.assertEqual(address(), expected)
        self.assertEqual(self.qt.read_mem(WR_BUF_PA, 4096), pattern)
        self.qt.writel(NVME_BAR0 + 0x14, 0)
        self._wait_csts_rdy(0)
        self.assertEqual(address(), 0)

    def test_event_table_registration_and_unknown_nand_open(self):
        self._boundary_queues()
        def prop(name):
            return self.qmp.cmd('qom-get', path='/machine/prospero-titania-f0', property=name)
        def submit(i, op, selector, arg=0, count=0):
            cmd = bytearray(64)
            struct.pack_into('<I', cmd, 0, op | ((i + 1) << 16))
            struct.pack_into('<IQI', cmd, 48, selector, arg, count)
            return self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, i, 1, cmd)
        self.assertEqual(submit(2, 0xc4, 0x43, WR_BUF_PA, 65537), 2)
        self.assertEqual(prop('event-table-entries'), 0)
        self.assertEqual(submit(3, 0xc4, 0x43, WR_BUF_PA, 65536), 0)
        self.assertEqual(prop('event-table-address'), WR_BUF_PA)
        self.assertEqual(prop('event-table-entries'), 65536)
        self.assertEqual(submit(4, 0xc8, 0x50), 1)  # Not an invented NAND completion.
        self.assertEqual(prop('event-table-address'), WR_BUF_PA)
        self.assertEqual(submit(5, 0xc4, 0x43), 0)  # Unregister.
        self.assertEqual(prop('event-table-entries'), 0)
        self.assertEqual(submit(6, 0xc4, 0x43, WR_BUF_PA, 65536), 0)
        self.qt.writel(NVME_BAR0 + 0x14, 0)
        self._wait_csts_rdy(0)
        self.assertEqual(prop('event-table-address'), 0)
        self.assertEqual(prop('event-table-entries'), 0)

    def _boundary_io(self, op, slba, nlb, index, pa=RD_BUF_PA):
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, op | ((index + 10) << 16), 1)
        struct.pack_into('<Q', cmd, 24, pa)
        struct.pack_into('<QI', cmd, 40, slba, nlb)
        return self._submit_cmd(IOSQ_PA, IOCQ_PA, 0x1008, 0x100c, index, 1, cmd)

    def test_4_geometry_bounds_flush_and_reset_with_generated_media(self):
        for block_size, blocks in ((512, 2051), (4096, 517)):
            with self.subTest(block_size=block_size, blocks=blocks):
                self._stop_qemu()
                self.block_size = block_size
                with self.img_path.open('wb') as f:
                    f.truncate(block_size * blocks)
                self._start_qemu()
                self._boundary_queues()
                cmd = bytearray(64)
                struct.pack_into('<II', cmd, 0, 6 | (3 << 16), 1)
                struct.pack_into('<Q', cmd, 24, ID_NS_PA)
                self.assertEqual(self._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 2, 1, cmd), 0)
                ns = self.qt.read_mem(ID_NS_PA, 4096)
                self.assertEqual(struct.unpack_from('<3Q', ns), (blocks, blocks, blocks))
                lbaf = ns[26] & 15
                self.assertEqual(1 << ns[128 + lbaf * 4 + 2], block_size)
                pattern = bytes((i * 19 + 27) & 255 for i in range(block_size))
                self.qt.write_mem(WR_BUF_PA, pattern)
                self.assertEqual(self._boundary_io(1, blocks - 1, 0, 0, WR_BUF_PA), 0)
                self.assertEqual(self._boundary_io(0, 0, 0, 1), 0)  # real NVMe FLUSH
                self.assertEqual(self._boundary_io(2, blocks - 1, 0, 2), 0)
                self.assertEqual(self.qt.read_mem(RD_BUF_PA, block_size), pattern)
                before = self.img_path.read_bytes()
                self.qt.write_mem(RD_BUF_PA, bytes([0xa5]) * block_size * 2)
                for index, (op, lba, nlb) in enumerate(
                        ((2, blocks, 0), (1, blocks, 0), (2, blocks - 1, 1),
                         (1, blocks - 1, 1), (2, 0xffffffffffffffff, 0)), start=3):
                    self.assertEqual(self._boundary_io(op, lba, nlb, index), 0x80)
                self.assertEqual(self.qt.read_mem(RD_BUF_PA, block_size * 2),
                                 bytes([0xa5]) * block_size * 2)
                self.assertEqual(self.img_path.read_bytes(), before)
                self.assertEqual(len(before), blocks * block_size)

                self.qmp.cmd('system_reset')
                self._init_pci()
                self.assertEqual(self.qt.readl(NVME_BAR0 + 0x14), 0)
                self._wait_csts_rdy(0)
                self._boundary_queues()
                self.assertEqual(self._boundary_io(2, blocks - 1, 0, 0), 0)
                self.assertEqual(self.qt.read_mem(RD_BUF_PA, block_size), pattern)
                self.assertEqual(self.img_path.read_bytes(), before)


if __name__ == '__main__':
    unittest.main()
