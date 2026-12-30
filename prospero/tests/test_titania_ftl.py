# SPDX-License-Identifier: MIT
"""Focused real NVMe queue/DMA checks for provisioned virtual FTL semantics.

No guest OS runs here. These checks are device correctness evidence only;
original-kernel progress must be measured separately.
"""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

from prospero import savestate
from prospero.tests import remove_tempdir, test_titania_nvme as nvme

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(nvme.QEMU, 'set PROSPERO_QEMU')
class TitaniaFtlTests(unittest.TestCase):
    def setUp(self):
        self.provision()
        self.start()

    def provision(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='titania-native-ftl-')
        self.addCleanup(remove_tempdir, self.tmp)
        self.root = Path(self.tmp.name)
        self.medium = self.root / 'media'
        subprocess.run([sys.executable, str(ROOT / 'scripts/provision-titania-ftl.py'),
                        '--out', str(self.medium), '--ns1-tlc', '2', '--ns2-tlc', '2',
                        '--ns3-slc', '2', '--partition', '2:5:1', '--partition', '2:6:1',
                        '--partition', '3:7:1', '--partition', '3:8:1'],
                       check=True, stdout=subprocess.DEVNULL)
        self.profile = json.loads((self.medium / 'provision.json').read_text())
        self.hw = nvme.TestTitaniaNvme()
        self.hw.img_path = self.medium / 'data.raw'
        self.hw.extra_qemu_args = [
            '-drive', f'if=none,id=native-meta,format=raw,file={self.medium / "metadata.raw"}',
            '-global', 'prospero-titania-f0.native-ftl-metadata=native-meta']
        self.addCleanup(self.hw._stop_qemu)

    def start(self):
        try:
            self.hw._start_qemu()
        except Exception as exc:
            diagnostic = self.hw.qemu_stderr.read_text(errors='replace')
            self.fail(f'FTL device startup failed: {exc}\n{diagnostic}')
        cap = self.hw._cfgr(0x40, 0, 0, 0x34) & 255
        while cap and self.hw._cfgr(0x40, 0, 0, cap) & 255 != 0x11:
            cap = (self.hw._cfgr(0x40, 0, 0, cap) >> 8) & 255
        self.assertNotEqual(cap, 0)
        self.msix = nvme.MSIX_BAR4 + (self.hw._cfgr(0x40, 0, 0, cap + 4) & ~7)
        self.pba = nvme.MSIX_BAR4 + (self.hw._cfgr(0x40, 0, 0, cap + 8) & ~7)
        self.hw.qt.writeq(self.msix, 0xfee00000)
        self.hw.qt.writel(self.msix + 8, 0x40)
        self.hw.qt.writel(self.msix + 12, 1)
        ctrl = self.hw._cfgr(0x40, 0, 0, cap)
        self.hw._cfgw(0x40, 0, 0, cap, (ctrl | (1 << 31)) & ~(1 << 30))
        self.hw._boundary_queues()
        self.hw.qt.writel(self.msix + 12, 0)
        self.hw.qt.writel(self.msix + 12, 1)
        self.admin_index = 2
        self.io_index = 0

    def command(self, opcode, ns=0, cdw10=0, cdw11=0, cdw12=0, cdw13=0,
                cdw14=0, dma=0, prp2=0, io=False):
        index = self.io_index if io else self.admin_index
        if io:
            self.io_index += 1
        else:
            self.admin_index += 1
        cmd = bytearray(64)
        struct.pack_into('<II', cmd, 0, opcode | ((index + 200) << 16), ns)
        struct.pack_into('<Q', cmd, 24, dma)
        struct.pack_into('<Q', cmd, 32, prp2)
        struct.pack_into('<5I', cmd, 40, cdw10, cdw11, cdw12, cdw13, cdw14)
        cq = self.hw._submit_cqe(nvme.IOSQ_PA if io else nvme.ASQ_PA,
                                 nvme.IOCQ_PA if io else nvme.ACQ_PA,
                                 0x1008 if io else 0x1000, 0x100c if io else 0x1004,
                                 index % 16, 1 ^ ((index // 16) & 1), cmd)
        return struct.unpack_from('<H', cq, 14)[0] >> 1, struct.unpack_from('<I', cq)[0]

    def lifecycle(self, operation):
        return self.command(0xc8, cdw12=0x50, cdw13=operation)[0]

    def test_open_media_checkpoint_restores_into_private_children(self):
        qemu_img = os.environ.get('PROSPERO_QEMU_IMG') or shutil.which('qemu-img')
        if not qemu_img:
            self.skipTest('set PROSPERO_QEMU_IMG for managed FTL migration')
        self.hw._stop_qemu()
        bundle = self.root / 'checkpoint'
        media = savestate.initial_media([], [f'titania-nvme={self.medium / "data.raw"}',
                                             f'native-meta={self.medium / "metadata.raw"}'])
        raw_hashes = {path: savestate.file_hash(path)
                      for path in (self.medium / 'data.raw', self.medium / 'metadata.raw')}
        meta_property = self.hw.extra_qemu_args[-2:]
        pattern = bytes(range(256)) * 2
        other = b'\x92' * len(pattern)
        ram = 256 << 20
        with savestate.Checkpoint(bundle, self.root, media, ram) as checkpoint:
            try:
                self.hw.drive_args, graph, overlays = savestate.overlay_arguments(
                    media, checkpoint.area, qemu_img)
                self.hw.extra_qemu_args = meta_property
                self.start()
                source_pid = self.hw.proc.pid
                savestate.verify_block_graph(self.hw.qmp, graph)
                self.assertEqual(self.lifecycle(0), 0x7c0)
                self.hw.qt.write_mem(nvme.WR_BUF_PA, pattern)
                self.assertEqual(self.command(1, 2, 4, 5, cdw12=1 << 30,
                                              dma=nvme.WR_BUF_PA, io=True)[0], 0)
                self.assertEqual(self.command(0, 0xffffffff, io=True)[0], 0)
                build = dict(sha256=savestate.file_hash(nvme.QEMU),
                             qemu_version=self.hw.qmp.cmd('query-version'))
                stream = savestate.save_stream(self.hw.qmp, checkpoint.area / savestate.STREAM, 30)
                self.hw.qmp.cmd('quit')
                self.assertEqual(self.hw.proc.wait(timeout=10), 0)
            finally:
                self.hw._stop_qemu()
            checkpoint.publish(dict(machine='prospero', ram=ram), build, stream, overlays, 'ftl-open')

        _, manifest = savestate.load_bundle(bundle, verify=True)
        parents = [Path(record['path']) for disk in manifest['storage'].values()
                   for record in disk['chain']]
        hashes = {path: savestate.file_hash(path) for path in parents}
        self.assertEqual({path: hashes[path] for path in raw_hashes}, raw_hashes)
        pids = {source_pid}
        for repeat in range(2):
            with self.subTest(restore=repeat), savestate.Checkpoint(
                    None, self.root, manifest['storage'], ram) as destination:
                try:
                    self.hw.drive_args, graph, _ = savestate.overlay_arguments(
                        manifest['storage'], destination.area, qemu_img)
                    self.hw.extra_qemu_args = [*meta_property, '-incoming', 'defer']
                    self.hw._start_qemu()
                    self.assertNotIn(self.hw.proc.pid, pids)
                    pids.add(self.hw.proc.pid)
                    savestate.verify_block_graph(self.hw.qmp, graph)
                    savestate.restore_stream(self.hw.qmp, bundle, stream, 30)
                    # The normal launcher activates the graph with cont. This
                    # fixture issues device I/O directly while CPUs stay paused.
                    self.hw.qmp.cmd('blockdev-set-active', active=True)
                    self.admin_index, self.io_index = 3, 2
                    self.assertEqual(self.command(0xc4, cdw12=0x32), (0x7c0, 0x200401c0))
                    self.assertEqual(self.command(2, 2, 4, 5, dma=nvme.RD_BUF_PA, io=True)[0], 0)
                    self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, len(pattern)), pattern)
                    self.hw.qt.write_mem(nvme.WR_BUF_PA, other)
                    self.assertEqual(self.command(1, 2, 4, 5, cdw12=1 << 30,
                                                  dma=nvme.WR_BUF_PA, io=True)[0], 0)
                    self.assertEqual(self.command(2, 2, 4, 5, dma=nvme.RD_BUF_PA, io=True)[0], 0)
                    self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, len(other)), other)
                    self.assertEqual(self.lifecycle(1), 0x7c0)
                    self.hw.qmp.cmd('quit')
                    self.assertEqual(self.hw.proc.wait(timeout=10), 0)
                finally:
                    self.hw._stop_qemu()
            self.assertEqual({path: savestate.file_hash(path) for path in parents}, hashes)

    def test_transport_stop_preserves_mount_until_explicit_close(self):
        self.assertEqual(self.lifecycle(0), 0x7c0)
        # Native A53 handoff disables NVMe transport after C8 open. Rebuild
        # queues on that same controller and verify the mount is still real.
        self.hw.qt.writel(nvme.NVME_BAR0 + 0x14, 0)
        self.hw._wait_csts_rdy(0)
        self.hw._boundary_queues()
        self.admin_index = 2
        self.io_index = 0
        self.assertEqual(self.command(0xc4, cdw12=0x32), (0x7c0, 0x200401c0))
        self.assertEqual(self.lifecycle(0), 0x400c)
        self.assertEqual(self.command(2, 1, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.lifecycle(1), 0x7c0)
        self.assertEqual(self.command(2, 1, dma=nvme.RD_BUF_PA, io=True)[0], 0x82)

    def test_persistent_lifecycle_namespace_isolation_and_fallbacks(self):
        self.assertEqual(self.command(2, 1, io=True)[0], 0x82)
        for ns, capacity in enumerate(self.profile['namespace_bytes'], 1):
            self.assertEqual(self.command(6, ns, dma=nvme.RD_BUF_PA)[0], 0)
            data = self.hw.qt.read_mem(nvme.RD_BUF_PA, 4096)
            self.assertEqual(struct.unpack_from('<3Q', data), (capacity // 512,) * 3)
            self.assertEqual(data[130], 9)
        self.assertEqual(self.lifecycle(2), 0x4001)  # safe-open unsupported
        self.assertEqual(self.lifecycle(0), 0x7c0)
        # Completion is already readable when masked MSI-X is pending.
        self.assertEqual(self.hw.qt.readl(self.pba) & 1, 1)
        self.hw.qt.writel(self.msix + 12, 0)
        self.assertEqual(self.hw.qt.readl(self.pba) & 1, 0)
        self.hw.qt.writel(self.msix + 12, 1)
        self.assertEqual(self.lifecycle(0), 0x400c)
        self.assertEqual(self.command(0xc4, cdw12=0x32), (0x7c0, 0x200401c0))
        self.assertEqual(self.command(0x80, 1)[0], 0x4001)  # no generic format
        sentinel = bytes([0x93]) * 512
        self.hw.qt.write_mem(nvme.RD_BUF_PA, sentinel)
        self.assertEqual(self.command(0x8e, 1, cdw12=7, cdw14=0x1000001,
                                     dma=nvme.RD_BUF_PA, io=True)[0], 0x4001)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), sentinel)
        # An absent LP is not zero-filled data. High SLBA bits select LP identity.
        self.assertEqual(self.command(2, 2, dma=nvme.RD_BUF_PA, io=True)[0], 0x82)
        patterns = []
        for ns, lp in [(1, 0), (2, 5), (2, 6), (3, 7), (3, 8)]:
            payload = bytes((i * 13 + ns * 31 + lp) & 255 for i in range(512))
            patterns.append((ns, lp, payload))
            self.hw.qt.write_mem(nvme.WR_BUF_PA, payload)
            self.assertEqual(self.command(1, ns, 4, lp, cdw12=1 << 30,
                                         dma=nvme.WR_BUF_PA, io=True)[0], 0)
        # Invalid DMA must not report success or change an existing sector.
        self.assertNotEqual(self.command(1, 1, 4, dma=0xfed00000, io=True)[0], 0)
        payload = bytes((i * 7 + 11) & 255 for i in range(12288))
        self.hw.qt.write_mem(nvme.WR_BUF_PA, payload)
        self.hw.qt.write_mem(nvme.WR_BUF_PA + 0x8000,
                             struct.pack('<2Q', nvme.WR_BUF_PA + 4096,
                                         nvme.WR_BUF_PA + 8192))
        self.assertNotEqual(self.command(1, 1, 128, cdw12=23, dma=nvme.WR_BUF_PA,
                                         prp2=0xfed00000, io=True)[0], 0)
        self.assertEqual(self.command(1, 1, 128, cdw12=23, dma=nvme.WR_BUF_PA,
                                      prp2=nvme.WR_BUF_PA + 0x8000, io=True)[0], 0)
        self.hw.qt.write_mem(nvme.RD_BUF_PA + 0x8000,
                             struct.pack('<2Q', nvme.RD_BUF_PA + 4096,
                                         nvme.RD_BUF_PA + 8192))
        self.assertEqual(self.command(2, 1, 128, cdw12=23, dma=nvme.RD_BUF_PA,
                                      prp2=nvme.RD_BUF_PA + 0x8000, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 12288), payload)
        self.assertEqual(self.command(0, 0xffffffff, io=True)[0], 0)
        self.assertEqual(self.lifecycle(1), 0x7c0)
        self.assertEqual(self.command(2, 1, io=True)[0], 0x82)
        first_pid = self.hw.proc.pid
        self.hw._stop_qemu()
        self.start()
        self.assertNotEqual(first_pid, self.hw.proc.pid)
        self.assertEqual(self.lifecycle(0), 0x7c0)
        for ns, lp, payload in patterns:
            self.assertEqual(self.command(2, ns, 4, lp, dma=nvme.RD_BUF_PA, io=True)[0], 0)
            self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), payload)
        self.assertEqual(self.lifecycle(1), 0x7c0)
        raw = (self.medium / 'metadata.raw').read_bytes()
        slot = len(raw) // 2
        newest = max((raw[:slot], raw[slot:]), key=lambda p: struct.unpack_from('<Q', p, 16)[0])
        self.assertEqual(struct.unpack_from('<I', newest, 24)[0], 0)

    def test_actual_block_flush_failure_does_not_open_media(self):
        # Restart closed, with a one-shot real backend flush error.
        self.hw._stop_qemu()
        meta = self.medium / 'metadata.raw'
        self.hw.extra_qemu_args[1] = (
            'if=none,id=native-meta,format=raw,file.driver=blkdebug,'
            f'file.image.driver=file,file.image.filename={meta},'
            'file.inject-error.0.event=none,file.inject-error.0.iotype=flush,'
            'file.inject-error.0.errno=5,'
            'file.inject-error.0.once=on')
        self.start()
        self.assertNotEqual(self.lifecycle(0), 0x7c0)
        self.assertNotEqual(self.command(2, 1, dma=nvme.RD_BUF_PA, io=True)[0], 0)

    def configure_a53io(self, rings=(0, 1, 3)):
        """Use three MP4 queues in RAM disjoint from the NVMe queues."""
        from prospero.tests import test_mp4_a53io as mp4

        cfg_pa, out_pa, out_ptr = 0x02000000, 0x02200000, 0x02201000

        self.assertEqual(len(set(rings)), 3)
        helper = mp4.TestMp4A53Io()
        helper.qt = self.hw.qt
        helper._init_mp4_pci()
        cfg = bytearray(0x8c0)
        struct.pack_into('<HHIQ', cfg, 0, 1, 2, 0x0abe4001, len(cfg))
        struct.pack_into('<IIII', cfg, 0x40, 0x11, 0x70, 3, 0)
        for index, ring in enumerate(rings):
            pa = 0x02100000 + ring * 0x2000
            self.hw.qt.write_mem(pa, bytes(0x1008))
            struct.pack_into('<IIQQHHHH', cfg, 0x50 + index * 32,
                             ring, 256, pa, pa + 0x1000, ring + 1, 0, 0, 0)
        struct.pack_into('<IIII', cfg, 0xb0, 0x12, 0x30, 1, 0)
        struct.pack_into('<IIQQHHHH', cfg, 0xc0,
                         0, 64, out_pa, out_ptr, 0x10, 0, 0, 0)
        self.hw.qt.write_mem(out_pa, bytes(64 * 32))
        self.hw.qt.write_mem(out_ptr, bytes(8))
        self.hw.qt.write_mem(cfg_pa, cfg)
        self.hw.qt.writel(mp4.MP4_BAR2 + mp4.MP4_A53IO_CFG_LO, cfg_pa)
        self.hw.qt.writel(mp4.MP4_BAR2 + mp4.MP4_A53IO_CFG_HI, 0)
        self.assertEqual(self.hw.qt.readl(out_ptr), 1)
        cursors = dict.fromkeys(rings, 0)

        def submit(ring, words, error=False, recover=True):
            qt = self.hw.qt
            pa = 0x02100000 + ring * 0x2000
            before = qt.readl(out_ptr)
            wp = cursors[ring]
            for word in words:
                qt.writel(pa + wp * 4, word)
                wp = (wp + 1) & 255
            cursors[ring] = wp
            mailbox = mp4.MP4_BAR2 + mp4.MP4_MBX_BASE + ((ring + 1) << 12)
            qt.writel(mailbox, wp | (1 << 30))
            self.assertEqual(qt.readl(out_ptr), (before + 1) & 63)
            completion = struct.unpack('<QII', qt.read_mem(out_pa + before * 32, 16))
            self.assertEqual(bool(completion[0] & 1), error)
            if error and recover:
                self.assertTrue(qt.readl(pa + 0x1000) & 0x80000000)
                qt.writel(mailbox, wp)  # acknowledge the actual error
                qt.writel(mailbox, wp | (1 << 30))  # resume
            return completion

        return cursors, submit

    def test_a53_lp_lifecycle_capacity_erasure_and_persistent_reopen(self):
        """Device-only test: native LP wire formats, real metadata and data.

        Reuses the NVMe fixture; no guest executes. This establishes storage
        correctness, independently of the separately recorded Sony boot.
        """
        from prospero.tests import test_mp4_a53io as mp4
        query_pa = 0x02300000

        def query(lp, ns=3):
            self.hw.qt.write_mem(query_pa, bytes([0xa5]) * 4096)
            submit(3, [(0x39f if ns == 3 else 0x39e) | (lp << 12), query_pa, 0, 0x456])
            return struct.unpack('<Q', self.hw.qt.read_mem(query_pa, 8))[0]

        self.assertEqual(self.lifecycle(0), 0x7c0)
        cursors, submit = self.configure_a53io()
        submit(0, [0xd1])
        # Native recovery discards a queued geometry request, copies it to
        # the new producer position, and reassigns its RID to that position.
        submit(0, [0x4f0, 0, 0, 0, 0], error=True, recover=False)
        replay = [0x2e0, query_pa, 0]
        wp = cursors[0]
        for word in replay:
            self.hw.qt.writel(0x02100000 + wp * 4, word)
            wp += 1
        mailbox = mp4.MP4_BAR2 + mp4.MP4_MBX_BASE + (1 << 12)
        self.hw.qt.writel(mailbox, wp | (1 << 30))
        self.hw.qt.writel(mailbox, wp | (3 << 30))
        self.hw.qt.writel(mailbox, wp)
        cursors[0] = wp
        self.hw.qt.write_mem(query_pa, bytes([0xa5]) * 16)
        replay_completion = submit(0, replay)
        self.assertEqual((replay_completion[0] >> 16) & 65535, wp)
        # A provisioned FTL reports NS1 in 64 KiB blocks. The raw block
        # backend alone has no flash geometry. Reserved bits survive DMA.
        q0, q1 = struct.unpack('<QQ', self.hw.qt.read_mem(query_pa, 16))
        self.assertEqual(q0 & 0x0fffffff, self.profile['namespace_bytes'][0] >> 16)
        self.assertEqual(q0 & 0xf0000000, 0xa0000000)
        self.assertEqual(q0 >> 32, 2 | (2 << 16))
        self.assertEqual(q1 >> 24, 0xa5a5a5a5a5)
        self.assertEqual(query(7), 2 | (1 << 20) | (1 << 32) | (1 << 48))
        for lp, byte in ((7, 0xd5), (8, 0x6a)):
            self.hw.qt.write_mem(nvme.WR_BUF_PA, bytes([byte]) * 512)
            self.assertEqual(self.command(1, 3, cdw11=lp, dma=nvme.WR_BUF_PA, io=True)[0], 0)
        submit(1, [0x1b3 | (7 << 12), 0])  # deactivate (bit 28 clear)
        self.assertEqual(query(7) & 65535, 3)
        self.assertEqual(self.command(2, 3, cdw11=7, dma=nvme.RD_BUF_PA, io=True)[0], 0x82)
        submit(1, [0x1b2 | (7 << 12), 0])  # delete
        self.assertEqual(query(7), 0)
        submit(1, [0x1b0 | (9 << 12) | (1 << 21), 0], error=True)  # two SB, only one free
        self.assertEqual(query(9), 0)
        submit(1, [0x1b0 | (9 << 12), 0])  # one SB; ID order differs from extent order
        self.assertEqual(query(9) & 65535, 3)
        duplicate = submit(1, [0x1b0 | (9 << 12), 0], error=True)
        self.assertEqual((duplicate[0] >> 8) & 0x7f, 0x3b)
        self.assertEqual(self.command(2, 3, cdw11=9, dma=nvme.RD_BUF_PA, io=True)[0], 0x82)
        submit(1, [0x100001b3 | (9 << 12), 0])  # activate (bit 28 set)
        self.assertEqual(query(9) & 65535, 2)
        self.assertEqual(self.command(2, 3, cdw11=9, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), bytes(512))
        # NS2 uses the same LP metadata contract but a different command
        # layout, TLC multiplier and independent namespace allocation pool.
        self.assertEqual(query(5, 2), 2 | (1 << 20) | (1 << 32) | (3 << 48))
        submit(1, [0x800001a3 | (5 << 12), 0])
        submit(1, [0x1a2 | (5 << 12), 0])
        submit(1, [0x2a0 | (9 << 12), 0, 0])
        submit(1, [0x500001a3 | (9 << 12), 0])
        self.assertEqual(query(9, 2) & 65535, 2)
        self.hw.qt.write_mem(nvme.WR_BUF_PA, bytes([0x7b]) * 512)
        self.assertEqual(self.command(1, 2, cdw11=9, dma=nvme.WR_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.command(2, 3, cdw11=9, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), bytes(512))
        submit(1, [0x1b2 | (9 << 12), 0], error=True)  # active LP cannot be deleted
        self.assertEqual(query(9) & 65535, 2)
        self.assertEqual(query(9, 2) & 65535, 2)
        self.assertEqual(self.command(2, 2, cdw11=9, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), bytes([0x7b]) * 512)
        self.assertEqual(self.command(2, 3, cdw11=8, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), bytes([0x6a]) * 512)
        # Run 183: NSID1 media scan start (opcode 0x41, tag in the last word).
        scan = submit(1, [0x2c1 | (0x11 << 12), 0, 0x20])
        self.assertEqual(scan[0] >> 32, 0x20)
        self.assertEqual(self.lifecycle(1), 0x7c0)
        self.hw._stop_qemu()
        self.start()  # new process must validate and load non-ID-ordered extents
        self.assertEqual(self.lifecycle(0), 0x7c0)
        cursors, submit = self.configure_a53io()
        submit(0, [0xd1])
        self.assertEqual(query(7), 0)
        self.assertEqual(query(9) & 65535, 2)
        self.assertEqual(self.command(2, 3, cdw11=8, dma=nvme.RD_BUF_PA, io=True)[0], 0)
        self.assertEqual(self.hw.qt.read_mem(nvme.RD_BUF_PA, 512), bytes([0x6a]) * 512)
        self.assertEqual(self.lifecycle(1), 0x7c0)


if __name__ == '__main__':
    unittest.main()
