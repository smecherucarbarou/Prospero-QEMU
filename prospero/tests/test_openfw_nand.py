# SPDX-License-Identifier: MIT
"""Authored OpenFW NAND ABI on full-system QEMU; no Sony ABI claims."""
import json
import os
from pathlib import Path
import struct
import tempfile
import time
import unittest

from prospero.tests import test_titania_nvme as nvme
from prospero.tests.test_titania_nvme import (
    QEMU, ASQ_PA, ACQ_PA, WR_BUF_PA, RD_BUF_PA, NVME_BAR0, _free_port,
)

MAGIC = 0x444e464f
PAGE = 2048
ERASE_PAGES = 64
MEDIA_SIZE = PAGE * ERASE_PAGES * 8
EVENTS = 0x1700000


@unittest.skipUnless(QEMU, 'set PROSPERO_QEMU')
class OpenFwNandTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='openfw-nand-')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.serial = 0

    def start(self, enabled=True, readonly=False, absent=False, data=None, extra=(),
              fault=None):
        self.serial += 1
        path = self.root / f'flash-{self.serial}.img'
        path.write_bytes(bytes([255]) * MEDIA_SIZE if data is None else data)
        hw = nvme.TestTitaniaNvme()
        hw.flash_path = path
        hw.extra_qemu_args = list(extra)
        if enabled:
            hw.extra_qemu_args += ['-global', 'prospero-titania-f0.openfw-nand=on']
        if not absent:
            backend = f'file={path}'
            if fault:
                # Inject an actual block-layer failure, not a forged CQE.
                rule = dict(event='none', errno=5, once=True, **fault)
                backend = ('file.driver=blkdebug,file.image.driver=file,'
                           f'file.image.filename={path},' + ','.join(
                               f'file.inject-error.0.{k}={str(v).lower()}'
                               for k, v in rule.items()))
            hw.extra_qemu_args += ['-drive',
                f'if=none,id=openfw-nand,format=raw,{backend}' + (',readonly=on' if readonly else '')]
        self.addCleanup(hw.doCleanups)
        hw.setUp()
        if '-incoming' not in extra:
            hw._boundary_queues()
        hw.ofnd_index = 2
        return hw

    def call(self, hw, op, index=0, count=0, dma=0, mutate=None):
        n = hw.ofnd_index
        hw.ofnd_index += 1
        cmd = bytearray(64)
        struct.pack_into('<I', cmd, 0, 0xc0 | ((n + 0x100) << 16))
        struct.pack_into('<Q', cmd, 24, dma)
        struct.pack_into('<3IQI', cmd, 40, MAGIC, 1, op, index, count)
        if mutate:
            mutate(cmd)
        cqe = hw._submit_cqe(ASQ_PA, ACQ_PA, 0x1000, 0x1004, n % 16,
                             1 ^ ((n // 16) & 1), cmd)
        return struct.unpack_from('<H', cqe, 14)[0] >> 1

    def info(self, hw):
        self.assertEqual(self.call(hw, 0, dma=RD_BUF_PA), 0)
        fields = struct.unpack('<4IQ2I2Q2I8x', hw.qt.read_mem(RD_BUF_PA, 64))
        self.assertEqual(fields[:4], (MAGIC, 1, PAGE, ERASE_PAGES))
        return dict(zip(('magic', 'version', 'page', 'erase_pages', 'size', 'state',
                         'readonly', 'producer', 'consumer', 'last_error', 'max_dma'), fields))

    def register(self, hw, entries=8):
        self.assertEqual(self.call(hw, 7, count=entries, dma=EVENTS), 0)

    def event(self, hw, sequence, entries=8):
        return struct.unpack('<QIHHQII', hw.qt.read_mem(
            EVENTS + ((sequence - 1) % entries) * 32, 32))

    def ack(self, hw):
        self.assertEqual(self.call(hw, 8, index=self.info(hw)['producer']), 0)

    def test_default_off_and_foreign_commands_remain_unsupported(self):
        hw = self.start(enabled=False)
        self.assertEqual(self.call(hw, 1), 0x4001)
        hw.qt.writel(NVME_BAR0 + 0x14, 0)
        hw._wait_csts_rdy(0)
        hw._admin_identify_and_io_write_read()  # Existing logical NVMe still works.
        self.assertEqual(hw.flash_path.read_bytes(), bytes([255]) * MEDIA_SIZE)
        hw = self.start()
        self.assertEqual(self.call(hw, 1, mutate=lambda c: struct.pack_into('<I', c, 40, 0)), 0x4001)
        cmd = hw._vendor_cmd(77, 0x50, opcode=0xc8)
        self.assertEqual(hw._submit_cmd(ASQ_PA, ACQ_PA, 0x1000, 0x1004, 3, 1, cmd), 1)

    def test_lifecycle_geometry_events_program_erase_and_restart(self):
        hw = self.start()
        self.assertEqual(self.info(hw)['state'], 0)
        self.assertEqual(self.call(hw, 2, count=1, dma=WR_BUF_PA), 0x82)
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.event(hw, 1), (1, 1, 0, 1, 0, 0, 0))
        info = self.info(hw)
        self.assertEqual((info['state'], info['size'], info['readonly']), (1, MEDIA_SIZE, 0))
        pattern = bytes((i * 13 + 19) & 255 for i in range(PAGE))
        hw.qt.write_mem(WR_BUF_PA, pattern)
        self.assertEqual(self.call(hw, 3, index=65, count=1, dma=WR_BUF_PA), 0)
        self.assertEqual(self.call(hw, 2, index=65, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), pattern)
        self.assertEqual(self.event(hw, 3), (3, 2, 0, 1, 65, 1, 0))
        self.assertEqual(hw.flash_path.read_bytes()[65 * PAGE:66 * PAGE], pattern)
        # A NAND program cannot restore zero bits; erase is required.
        hw.qt.write_mem(WR_BUF_PA, bytes([255]) * PAGE)
        before = hw.flash_path.read_bytes()
        self.assertEqual(self.call(hw, 3, index=65, count=1, dma=WR_BUF_PA), 0x4280)
        self.assertEqual(hw.flash_path.read_bytes(), before)
        self.assertEqual(self.info(hw)['state'], 1)
        self.assertEqual(self.call(hw, 4, index=1), 0)
        self.assertEqual(hw.flash_path.read_bytes(), bytes([255]) * MEDIA_SIZE)
        hw.qt.write_mem(WR_BUF_PA, pattern)
        self.assertEqual(self.call(hw, 3, index=129, count=1, dma=WR_BUF_PA), 0)
        self.assertEqual(self.call(hw, 5), 0)
        self.ack(hw)
        self.assertEqual(self.call(hw, 6), 0)
        self.assertEqual(self.info(hw)['state'], 0)
        persisted = hw.flash_path.read_bytes()
        first_pid = hw.proc.pid
        hw._stop_qemu()
        hw._start_qemu()
        hw._boundary_queues()
        hw.ofnd_index = 2
        self.assertNotEqual(first_pid, hw.proc.pid)
        self.assertEqual(self.info(hw)['state'], 0)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 2, index=129, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), pattern)
        self.assertEqual(hw.flash_path.read_bytes(), persisted)

    def test_event_backpressure_ack_wrap_and_reset(self):
        hw = self.start()
        self.register(hw, 2)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 5), 0)
        before = hw.flash_path.read_bytes()
        hw.qt.write_mem(WR_BUF_PA, bytes(PAGE))
        self.assertEqual(self.call(hw, 3, count=1, dma=WR_BUF_PA), 0x400c)
        self.assertEqual(hw.flash_path.read_bytes(), before)
        self.assertEqual(self.call(hw, 8, index=3), 0x4002)
        self.assertEqual(self.call(hw, 7), 0x4002)  # Cannot discard pending events.
        self.assertEqual(self.call(hw, 8, index=2), 0)
        self.assertEqual(self.call(hw, 8, index=1), 0x4002)
        self.assertEqual(self.call(hw, 3, count=1, dma=WR_BUF_PA), 0)
        self.assertEqual(self.event(hw, 3, 2), (3, 3, 0, 1, 0, 1, 0))
        hw.qmp.cmd('system_reset')
        hw._init_pci()
        hw._boundary_queues()
        hw.ofnd_index = 2
        info = self.info(hw)
        self.assertEqual((info['state'], info['size'], info['producer'], info['consumer']), (0, 0, 0, 0))
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), bytes(PAGE))

    def test_validation_bounds_and_dma_failures_do_not_mutate_media(self):
        hw = self.start()
        self.register(hw, 256)
        self.assertEqual(self.call(hw, 1), 0)
        before = hw.flash_path.read_bytes()
        hw.qt.write_mem(WR_BUF_PA, bytes([0xa5]) * 65536)
        for op, index, count, dma in ((2, 0, 0, WR_BUF_PA), (3, 0, 33, WR_BUF_PA),
                (2, 0, 1, 0xf2000014), (3, 0, 1, 0xf2000014),
                (2, 0, 1, (1 << 64) - 1024), (3, 0, 1, 0x0ffffc00),
                (2, 0, 1, EVENTS), (3, 0, 1, EVENTS), (4, 0, 1, 0)):
            with self.subTest(op=op, index=index, count=count, dma=dma):
                self.assertEqual(self.call(hw, op, index, count, dma), 0x4002)
        for op, index, count, dma in ((2, MEDIA_SIZE // PAGE, 1, WR_BUF_PA),
                (3, (1 << 64) - 1, 1, WR_BUF_PA), (2, MEDIA_SIZE // PAGE - 1, 2, WR_BUF_PA),
                (4, MEDIA_SIZE // (PAGE * ERASE_PAGES), 0, 0)):
            self.assertEqual(self.call(hw, op, index, count, dma), 0x4080)
        self.assertEqual(hw.qt.read_mem(WR_BUF_PA, 65536), bytes([0xa5]) * 65536)
        for offset, value in ((4, 1), (16, 1), (32, 1), (44, 2)):
            self.assertEqual(self.call(hw, 1, mutate=lambda c, o=offset, v=value:
                                      struct.pack_into('<I', c, o, v)), 0x4002)
        self.assertEqual(self.call(hw, 99), 0x4002)
        self.assertEqual(hw.flash_path.read_bytes(), before)
        self.assertEqual(self.info(hw)['state'], 1)

    def test_absent_readonly_and_invalid_backing_geometry(self):
        absent = self.start(absent=True)
        self.assertEqual(self.call(absent, 1), 0x82)
        self.assertEqual((self.info(absent)['state'], self.info(absent)['size']), (3, 0))
        readonly = self.start(readonly=True)
        self.assertEqual(self.call(readonly, 1), 0)
        self.assertEqual(self.info(readonly)['readonly'], 1)
        readonly.qt.write_mem(WR_BUF_PA, bytes(PAGE))
        self.assertEqual(self.call(readonly, 3, count=1, dma=WR_BUF_PA), 0x4280)
        self.assertEqual(self.call(readonly, 4), 0x4280)
        self.assertEqual(self.call(readonly, 2, count=1, dma=RD_BUF_PA), 0)
        bad = self.start(data=bytes([255]) * (MEDIA_SIZE - 512))
        self.assertEqual(self.call(bad, 1), 0x4006)
        self.assertEqual(self.info(bad)['state'], 2)
        self.assertEqual(self.call(bad, 2, count=1, dma=RD_BUF_PA), 0x82)

    def migrate(self, source, target):
        uri = f'tcp:127.0.0.1:{_free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        source.qmp.cmd('migrate', uri=uri)
        results = []
        for hw in (source, target):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                try:
                    result = hw.qmp.cmd('query-migrate')
                except (OSError, EOFError):
                    hw.proc.wait(timeout=5)
                    result = {'status': 'failed',
                              'error-desc': hw.qemu_stderr.read_text(errors='replace')}
                if result.get('status') in ('completed', 'failed'):
                    break
                time.sleep(0.02)
            results.append(result)
        return results

    def test_migration_preserves_media_events_and_live_queue(self):
        hw = self.start()
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0)
        pattern = bytes((i * 7 + 11) & 255 for i in range(PAGE))
        hw.qt.write_mem(WR_BUF_PA, pattern)
        self.assertEqual(self.call(hw, 3, index=80, count=1, dma=WR_BUF_PA), 0)
        before = self.info(hw)
        target = self.start(data=hw.flash_path.read_bytes(), extra=['-incoming', 'defer'])
        for result in self.migrate(hw, target):
            self.assertEqual(result.get('status'), 'completed', result)
        target.ofnd_index = hw.ofnd_index
        target.qmp.cmd('blockdev-set-active', active=True)
        self.assertEqual(self.info(target), before)
        self.assertEqual(self.event(target, 2), (2, 3, 0, 1, 80, 1, 0))
        self.assertEqual(self.call(target, 8, index=2), 0)
        self.assertEqual(self.call(target, 2, index=80, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(target.qt.read_mem(RD_BUF_PA, PAGE), pattern)
        self.assertEqual(self.event(target, 3), (3, 2, 0, 1, 80, 1, 0))
        self.assertEqual(target.flash_path.read_bytes(), hw.flash_path.read_bytes())

    def test_migration_rejects_mismatched_destination_geometry(self):
        hw = self.start()
        self.assertEqual(self.call(hw, 1), 0)
        target = self.start(extra=['-incoming', 'defer', '-global',
                                  'prospero-titania-f0.openfw-page-size=4096'])
        results = self.migrate(hw, target)
        self.assertTrue(any(x.get('status') == 'failed' for x in results), results)
        self.assertIn('incompatible media/configuration', target.qemu_stderr.read_text())

    def test_media_capacity_change_requires_reinitialization(self):
        hw = self.start()
        self.assertEqual(self.call(hw, 1), 0)
        hw.qmp.cmd('block_resize', device='openfw-nand', size=MEDIA_SIZE // 2)
        hw.qt.write_mem(RD_BUF_PA, bytes([0xa5]) * PAGE)
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0x4006)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), bytes([0xa5]) * PAGE)
        self.assertEqual(self.info(hw)['state'], 2)
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0x82)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.info(hw)['size'], MEDIA_SIZE // 2)

    def test_migration_cannot_turn_readonly_destination_writable(self):
        hw = self.start()
        self.assertEqual(self.call(hw, 1), 0)
        target = self.start(readonly=True, extra=['-incoming', 'defer'])
        results = self.migrate(hw, target)
        self.assertTrue(any(x.get('status') == 'failed' for x in results), results)
        self.assertIn('incompatible media/configuration', target.qemu_stderr.read_text())
        self.assertEqual(target.flash_path.read_bytes(), bytes([255]) * MEDIA_SIZE)

    def shutdown_controller(self, hw):
        cc = hw.qt.readl(NVME_BAR0 + 0x14)
        hw.qt.writel(NVME_BAR0 + 0x14, cc | (1 << 14))
        self.assertEqual(hw.qt.readl(NVME_BAR0 + 0x1c) & 0xc, 8)

    def test_controller_shutdown_flushes_flash_and_preserves_pending_events(self):
        hw = self.start()
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0)
        pattern = bytes((i * 3 + 17) & 255 for i in range(PAGE))
        hw.qt.write_mem(WR_BUF_PA, pattern)
        self.assertEqual(self.call(hw, 3, index=80, count=1, dma=WR_BUF_PA), 0)
        pending = hw.qt.read_mem(EVENTS, 64)
        before = self.info(hw)
        self.shutdown_controller(hw)
        after = self.info(hw)
        self.assertEqual(after, dict(before, state=0))
        self.assertEqual(hw.qt.read_mem(EVENTS, 64), pending)
        self.assertEqual(hw.flash_path.read_bytes()[80 * PAGE:81 * PAGE], pattern)
        # Clearing SHN alone must not silently rediscover the flash.
        hw.qt.writel(NVME_BAR0 + 0x14, hw.qt.readl(NVME_BAR0 + 0x14) & ~(3 << 14))
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0x82)
        self.ack(hw)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 2, index=80, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), pattern)

    def test_controller_shutdown_without_flash_does_not_invent_readiness(self):
        for enabled, absent in ((False, False), (True, True)):
            with self.subTest(enabled=enabled, absent=absent):
                hw = self.start(enabled=enabled, absent=absent)
                if enabled:
                    self.assertEqual(self.call(hw, 1), 0x82)
                self.shutdown_controller(hw)
                if enabled:
                    self.assertEqual(self.info(hw)['state'], 3)
                else:
                    self.assertEqual(self.call(hw, 1), 0x4001)

    def test_backend_read_program_erase_errors_report_events_and_allow_recovery(self):
        for op, fault in ((2, dict(iotype='read', sector=PAGE // 512)),
                          (3, dict(iotype='write')),
                          (4, dict(iotype='write'))):
            with self.subTest(op=op):
                hw = self.start(fault=fault)
                self.register(hw)
                self.assertEqual(self.call(hw, 1), 0)
                hw.qt.write_mem(WR_BUF_PA, bytes(PAGE))
                hw.qt.write_mem(RD_BUF_PA, bytes([0xa5]) * PAGE)
                index = 1 if op != 4 else 0
                count = 1 if op != 4 else 0
                dma = (RD_BUF_PA if op == 2 else WR_BUF_PA) if count else 0
                before = hw.flash_path.read_bytes()
                self.assertEqual(self.call(hw, op, index, count, dma), 0x4006)
                self.assertEqual(self.event(hw, 2), (2, op, 0x4006, 2, index, count, 0))
                self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), bytes([0xa5]) * PAGE)
                self.assertEqual(hw.flash_path.read_bytes(), before)
                self.assertEqual(self.info(hw)['last_error'], 0x4006)
                self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0x82)
                self.assertEqual(self.call(hw, 1), 0)  # One-shot fault consumed.
                self.assertEqual(self.call(hw, op, index, count, dma), 0)

    def test_probe_read_error_never_publishes_capacity_or_ready(self):
        hw = self.start(fault=dict(iotype='read', sector=0))
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0x4006)
        info = self.info(hw)
        self.assertEqual((info['state'], info['size'], info['last_error']), (2, 0, 0x4006))
        self.assertEqual(self.event(hw, 1), (1, 1, 0x4006, 2, 0, 0, 0))
        self.shutdown_controller(hw)
        self.assertEqual(self.info(hw)['state'], 2)
        self.assertEqual(self.call(hw, 1), 0)

    def dirty_backend(self, hw):
        # A non-FUA host write through QEMU's backend makes FLUSH observable
        # to blkdebug. Normal OFND writes use FUA and may already be clean.
        result = hw.qmp.cmd('human-monitor-command', **{
            'command-line': 'qemu-io openfw-nand "write -q -P 0 0 512"'})
        self.assertEqual(result.strip(), '', result)
        self.assertEqual(hw.flash_path.read_bytes()[:512], bytes(512))

    def test_controller_shutdown_preserves_real_flush_failure(self):
        hw = self.start(fault=dict(iotype='flush'))
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0)
        self.dirty_backend(hw)
        pending = hw.qt.read_mem(EVENTS, 32)
        self.shutdown_controller(hw)
        info = self.info(hw)
        self.assertEqual((info['state'], info['last_error'], info['producer']), (2, 0x4006, 1))
        self.assertEqual(hw.qt.read_mem(EVENTS, 32), pending)
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0x82)
        hw.qt.writel(NVME_BAR0 + 0x14, 0)
        hw._wait_csts_rdy(0)
        hw._boundary_queues()
        hw.ofnd_index = 2
        self.assertEqual(self.info(hw)['state'], 0)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 2, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(hw.qt.read_mem(RD_BUF_PA, PAGE), bytes(512) + bytes([255]) * (PAGE - 512))

    def test_flush_error_is_a_failed_operation_event(self):
        hw = self.start(fault=dict(iotype='flush'))
        self.register(hw)
        self.assertEqual(self.call(hw, 1), 0)
        self.dirty_backend(hw)
        self.assertEqual(self.call(hw, 5), 0x4006)
        self.assertEqual(self.event(hw, 2), (2, 5, 0x4006, 2, 0, 0, 0))
        self.assertEqual(self.info(hw)['last_error'], 0x4006)
        self.assertEqual(self.call(hw, 1), 0)
        self.assertEqual(self.call(hw, 5), 0)

    def test_migration_refuses_failed_flash_flush(self):
        hw = self.start(fault=dict(iotype='flush'))
        self.assertEqual(self.call(hw, 1), 0)
        self.dirty_backend(hw)
        target = self.start(data=hw.flash_path.read_bytes(), extra=['-incoming', 'defer'])
        uri = f'tcp:127.0.0.1:{_free_port()}'
        target.qmp.cmd('migrate-incoming', uri=uri)
        hw.qmp.cmd('migrate', uri=uri)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            result = hw.qmp.cmd('query-migrate')
            if result.get('status') in ('failed', 'completed'):
                break
            time.sleep(0.02)
        self.assertEqual(result.get('status'), 'failed', result)
        # QEMU's global block flush can reject this before device pre_save.
        self.assertIn('Input/output error', result.get('error-desc', ''))

    def test_controller_shutdown_migrates_with_full_event_ring_and_persisted_page(self):
        hw = self.start()
        self.register(hw, 2)
        self.assertEqual(self.call(hw, 1), 0)
        hw.qt.write_mem(WR_BUF_PA, bytes([0x96]) * PAGE)
        self.assertEqual(self.call(hw, 3, index=80, count=1, dma=WR_BUF_PA), 0)
        self.shutdown_controller(hw)  # A full authored ring cannot block CC.SHN.
        before = self.info(hw)
        self.assertEqual((before['state'], before['producer'], before['consumer']), (0, 2, 0))
        pending = hw.qt.read_mem(EVENTS, 64)
        target = self.start(data=hw.flash_path.read_bytes(), extra=['-incoming', 'defer'])
        for result in self.migrate(hw, target):
            self.assertEqual(result.get('status'), 'completed', result)
        target.ofnd_index = hw.ofnd_index
        target.qmp.cmd('blockdev-set-active', active=True)
        self.assertEqual(target.qt.readl(NVME_BAR0 + 0x1c) & 0xc, 8)
        self.assertEqual(self.info(target), before)
        self.assertEqual(target.qt.read_mem(EVENTS, 64), pending)
        self.assertEqual(self.call(target, 1), 0x400c)  # Pending records retained.
        self.assertEqual(self.call(target, 8, index=2), 0)
        target.qt.writel(NVME_BAR0 + 0x14, target.qt.readl(NVME_BAR0 + 0x14) & ~(3 << 14))
        self.assertEqual(self.call(target, 1), 0)
        self.assertEqual(self.call(target, 2, index=80, count=1, dma=RD_BUF_PA), 0)
        self.assertEqual(target.qt.read_mem(RD_BUF_PA, PAGE), bytes([0x96]) * PAGE)
        target.qmp.cmd('system_reset')
        target._init_pci()
        target._boundary_queues()
        target.ofnd_index = 2
        reset = self.info(target)
        self.assertEqual((reset['state'], reset['producer'], reset['consumer']), (0, 0, 0))
        self.assertEqual(target.flash_path.read_bytes()[80 * PAGE:81 * PAGE], bytes([0x96]) * PAGE)
