# SPDX-License-Identifier: MIT
"""Reads from the composed exFAT disk through xHCI and usb-storage, checked and timed.

The device is driven over qtest, without a console: SCSI READ(10) in USB
bulk-only transport, with the data TD in 4 KiB TRBs as the guest's pages are.

The tests check that every byte read is the right one; they time nothing.

The benchmark reads a large file of a composed disk, as exfat.drive() gives it:

    PROSPERO_QEMU=.../qemu-system-x86_64.exe PROSPERO_RUNTIME_DIR=.../ucrt64/bin \\
        python -m prospero.tests.test_usb_storage_speed [--native-aio] [--other-qemu PATH]

--native-aio and --other-qemu add variants to compare ("native-aio": the file's
extent read with overlapped I/O; "other-qemu": a second QEMU build, for a patch).
Variants run side by side, in alternating blocks of reads, so a loaded host slows
them alike. Run it on an idle host: under load the differences are not to be trusted.

"MB/s" is all the bytes over all the time of the reads, this program's qtest round
trips included; "us to data" ends when the data's transfer event is seen. The
time per layer is from QEMU's trace events, a mean. "pieces" is how many reads of
the image one command makes: a count, the same on any host.
"""
import argparse
import datetime
import os
import random
import re
import shutil
import socket
import statistics
import struct
import subprocess
import tempfile
import time
import unittest
import weakref
from pathlib import Path

from prospero import exfat
from prospero.tests import test_exfat
from prospero.tests import test_xhci_split_control as xhci

QEMU = os.environ.get('PROSPERO_QEMU')
SECTOR = 512
PAGE = 4096

CR_CONFIGURE_ENDPOINT = 12
TR_NORMAL = 1
TRB_LK_TC = 1 << 1
TRB_TR_CH = 1 << 4

BULK_IN, BULK_OUT = 3, 4            # endpoint context indexes of usb-storage's 0x81 and 0x02
RING_TRBS = 4096
OUT_RING_PA = 0x01100000
IN_RING_PA = 0x01200000
CBW_PA = 0x01300000
CSW_PA = 0x01301000
BUFFER_PA = 0x02000000
BUFFER = 4 << 20

TRACE = ('usb_xhci_doorbell_write', 'usb_xhci_xfer_success', 'usb_msd_cmd_submit', 'usb_msd_cmd_complete',
         'scsi_disk_read_data_count', 'scsi_disk_read_complete')


class Ring:
    def __init__(self, base):
        self.base, self.at, self.cycle = base, 0, 1

    def put(self, trbs):
        """Place a TD, [(address, length, flags)]; returns the guest memory writes."""
        writes = []

        def add(pa, data):
            if writes and writes[-1][0] + len(writes[-1][1]) == pa:
                writes[-1][1] += data
            else:
                writes.append([pa, bytearray(data)])
        for param, length, ctrl in trbs:
            if self.at == RING_TRBS - 1:
                link = (xhci.TR_LINK << xhci.TRB_TYPE_SHIFT) | TRB_LK_TC | (ctrl & TRB_TR_CH) | self.cycle
                add(self.base + self.at * 16, struct.pack('<QII', self.base, 0, link))
                self.at, self.cycle = 0, self.cycle ^ 1
            add(self.base + self.at * 16, struct.pack('<QII', param, length, ctrl | self.cycle))
            self.at += 1
        return writes


class UsbDisk(xhci.XhciHarness):
    """A qtest machine with DRIVE (a -drive value with id=salina-usb2) behind usb-storage."""
    def __init__(self, drive, log=None, qemu=None):
        port = xhci.free_port()
        env = dict(os.environ)
        runtime = env.get('PROSPERO_RUNTIME_DIR')
        if runtime:     # first, or another mingw's DLLs make QEMU much slower
            env['PATH'] = runtime + os.pathsep + env.get('PATH', '')
        args = [qemu or QEMU, '-M', 'pc', '-m', '128M', '-accel', 'qtest', '-display', 'none',
                '-nodefaults', '-no-user-config', '-qtest', f'tcp:127.0.0.1:{port},server=on,wait=on',
                '-qtest-log', 'none',
                '-device', 'qemu-xhci,id=xhci,addr=04.0', '-drive', drive,
                '-device', 'usb-storage,bus=xhci.0,drive=salina-usb2']
        if log:
            args += ['-msg', 'timestamp=on', '-D', str(log)]
            for event in TRACE:
                args += ['-trace', event]
        self.errors = tempfile.TemporaryFile()
        self.proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=self.errors, env=env)
        weakref.finalize(self, self.proc.kill)      # also if whoever holds this never closes it
        try:
            self.qt = xhci.QTest(port)
            self.qt.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.qt.sock.settimeout(60)
            self.cmd_idx = self.ev_idx = self.ep0_idx = 0
            self.ev_cycle = 1
            self.tag = 0
            self._init_controller()
            self._configure()
        except BaseException:
            self.errors.seek(0)
            print(self.errors.read().decode(errors='replace'))
            self.close()
            raise

    def close(self):
        if hasattr(self, 'qt'):
            self.qt.close()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.errors.close()

    def read_next_event(self):
        param, status, ctrl = struct.unpack('<QII', self.qt.read_mem(xhci.EVRING_PA + self.ev_idx * 16, 16))
        if (ctrl & xhci.TRB_C) != self.ev_cycle:
            return None
        self.ev_idx += 1
        if self.ev_idx == 64:
            self.ev_idx, self.ev_cycle = 0, self.ev_cycle ^ 1
        self.qt.writel(self.rt + 0x38, (xhci.EVRING_PA + self.ev_idx * 16) | (1 << 3))
        return {'param': param, 'resid': status & 0xffffff, 'cc': status >> 24,
                'type': (ctrl >> 10) & 0x3f, 'slot': ctrl >> 24, 'ctrl': ctrl}

    def _configure(self):
        setup = struct.unpack('<Q', struct.pack('<BBHHH', 0, 9, 1, 0, 0))[0]     # SET_CONFIGURATION(1)
        self.ep0_put(setup, 8, (xhci.TR_SETUP << xhci.TRB_TYPE_SHIFT) | xhci.TRB_TR_IDT | xhci.TRB_C)
        self.ep0_put(0, 0, (xhci.TR_STATUS << xhci.TRB_TYPE_SHIFT) | xhci.TRB_TR_DIR | xhci.TRB_TR_IOC | xhci.TRB_C)
        self.kick_ep0()
        self._events(1)
        contexts = bytearray(32 * 6)
        struct.pack_into('<II', contexts, 0, 0, 1 | 1 << BULK_IN | 1 << BULK_OUT)
        struct.pack_into('<II', contexts, 32, (BULK_OUT << 27) | (self.speed << 20), self.port_id << 16)
        for index, kind, ring in ((BULK_IN, 6, IN_RING_PA), (BULK_OUT, 2, OUT_RING_PA)):
            packet = 1024 if self.speed >= 4 else 512
            struct.pack_into('<IIQI', contexts, 32 * (index + 1), 0, (3 << 1) | (kind << 3) | (packet << 16),
                             ring | 1, PAGE)
        self.qt.write_mem(xhci.INPCTX_PA, bytes(contexts))
        for base in (OUT_RING_PA, IN_RING_PA):
            self.qt.write_mem(base, bytes(RING_TRBS * 16))
        event = self.send_cmd(xhci.INPCTX_PA, 0, (self.slot_id << 24) |
                              (CR_CONFIGURE_ENDPOINT << xhci.TRB_TYPE_SHIFT) | xhci.TRB_C)
        assert event['cc'] == xhci.CC_SUCCESS, event
        self.rings = {BULK_OUT: Ring(OUT_RING_PA), BULK_IN: Ring(IN_RING_PA)}
        for _ in range(4):              # the unit attention of a new disk
            if self.command(bytes(6), 0)[0] == 0:
                return
            self.command(bytes([3, 0, 0, 0, 18, 0]), 18)
        raise AssertionError('the disk does not become ready')

    def _events(self, n, timeout=60):
        events, deadline = [], time.monotonic() + timeout
        while len(events) < n:
            event = self.read_next_event()
            if event:
                assert event['type'] == xhci.ER_TRANSFER and event['cc'] == xhci.CC_SUCCESS, event
                events.append(event)
            elif time.monotonic() > deadline:
                raise AssertionError(f'{len(events)} of {n} transfer events')
        return events

    def _pipeline(self, lines):
        """Send LINES at once: a round trip each would be most of a short read's time."""
        qt = self.qt
        qt.sock.sendall(''.join(line + '\n' for line in lines).encode('ascii'))
        for _ in lines:
            while b'\n' not in qt.buf:
                chunk = qt.sock.recv(65536)
                assert chunk, 'qtest closed'
                qt.buf += chunk
            reply, qt.buf = qt.buf.split(b'\n', 1)
            assert reply.startswith(b'OK'), reply

    def _submit(self, writes, endpoints, events):
        doorbell = self.db + self.slot_id * 4
        self._pipeline([f'write {pa:#x} {len(b):#x} 0x{b.hex()}' for pa, b in writes] +
                       [f'writel {doorbell:#x} {endpoint:#x}' for endpoint in endpoints])
        self._events(events)

    def command(self, cdb, length, out=None):
        """One bulk-only command of LENGTH data bytes; returns (CSW status, residue).

        Data in is left at BUFFER_PA; OUT is data to send instead.
        """
        assert length <= BUFFER
        self.tag += 1
        cbw = struct.pack('<IIIBBB16s', 0x43425355, self.tag, length, 0 if out else 0x80, 0, len(cdb), cdb)
        kind = TR_NORMAL << xhci.TRB_TYPE_SHIFT
        data = [(BUFFER_PA + at, min(PAGE, length - at),
                 kind | (TRB_TR_CH if at + PAGE < length else xhci.TRB_TR_IOC))
                for at in range(0, length, PAGE)]
        writes = [[CBW_PA, cbw]]
        if out:
            assert len(out) == length
            writes.append([BUFFER_PA, out])
        writes += self.rings[BULK_OUT].put([(CBW_PA, 31, kind | xhci.TRB_TR_IOC)])
        if data:
            writes += self.rings[BULK_OUT if out else BULK_IN].put(data)
        start = time.perf_counter()
        self._submit(writes, [BULK_OUT] + ([] if out or not data else [BULK_IN]), 2 if data else 1)
        self.to_data = time.perf_counter() - start
        # The status is asked for after the data has arrived, as the guest's umass does.
        self._submit(self.rings[BULK_IN].put([(CSW_PA, 13, kind | xhci.TRB_TR_IOC)]), [BULK_IN], 1)
        signature, tag, residue, status = struct.unpack('<IIIB', self.qt.read_mem(CSW_PA, 13))
        assert (signature, tag) == (0x53425355, self.tag), (signature, tag)
        return status, residue

    def read(self, offset, length):
        """READ(10) LENGTH bytes at byte OFFSET into BUFFER_PA."""
        assert not offset % SECTOR and not length % SECTOR
        status = self.command(struct.pack('>BBIBHB', 0x28, 0, offset // SECTOR, 0, length // SECTOR, 0), length)
        assert status == (0, 0), (offset, length, status)

    def write(self, offset, data):
        cdb = struct.pack('>BBIBHB', 0x2A, 0, offset // SECTOR, 0, len(data) // SECTOR, 0)
        status = self.command(cdb, len(data), out=data)
        assert status == (0, 0), (offset, len(data), status)

    def data(self, length):
        return self.qt.read_mem(BUFFER_PA, length)


def extents(vmdk):
    """{host path: (offset on the disk, length)} of the descriptor's extents."""
    return {part[2]: (part[0], part[1]) for part in test_exfat.Disk(vmdk).parts}


@unittest.skipUnless(QEMU and Path(QEMU).is_file(), 'set PROSPERO_QEMU')
class UsbStorageRead(unittest.TestCase):
    """What QEMU serves over USB is what the descriptor says, byte for byte."""
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='usb-speed-test-'))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        rng = random.Random(3)
        files = {}
        for name, size in (('a/large', (9 << 20) + 1234), ('a/next', 3 << 20), ('small', 70_000)):
            host = cls.tmp / name.replace('/', '-')
            host.write_bytes(rng.randbytes(size))
            files[name] = host
        cls.originals = {host: host.read_bytes() for host in files.values()}
        cls.vmdk = exfat.compose(files, cls.tmp)
        cls.disk = test_exfat.Disk(cls.vmdk)
        cls.usb = UsbDisk(exfat.drive(cls.vmdk))
        cls.addClassCleanup(cls.usb.close)

    def check(self, offset, length):
        self.usb.read(offset, length)
        self.assertEqual(self.usb.data(length), self.disk.read(offset, length), (hex(offset), length))

    def test_every_extent_and_the_boundaries_between_them(self):
        parts = self.disk.parts
        self.assertGreaterEqual(len(parts), 5)
        for at, n, *_ in parts:
            self.check(at, min(n, 64 << 10))
            if at:
                self.check(at - (64 << 10), 128 << 10)
        self.check(self.disk.size - (64 << 10), 64 << 10)

    def test_sequential_and_random_reads_of_a_large_file(self):
        host = self.tmp / 'a-large'
        at, n = extents(self.vmdk)[host.resolve()]
        for size in (64 << 10, 256 << 10, 1 << 20):
            for offset in range(0, 4 << 20, size):
                self.check(at + offset, size)
        rng = random.Random(4)
        for _ in range(24):
            size = rng.choice((512, 4096, 64 << 10, 128 << 10, (128 << 10) + 512, 1 << 20))
            self.check(at + rng.randrange((n - size) // SECTOR) * SECTOR, size)

    def test_many_large_files(self):
        tmp = self.tmp / 'many'
        tmp.mkdir()
        rng = random.Random(6)
        files = {}
        for i in range(70):             # more than 63: aio=native on all of them would stop QEMU on Windows
            host = tmp / f'f{i}'
            host.write_bytes(rng.randbytes((8 << 10) + 512 * i))
            files[f'f{i}'] = host
        vmdk = exfat.compose(files, tmp, direct=4096)
        disk = test_exfat.Disk(vmdk)
        usb = UsbDisk(exfat.drive(vmdk))
        self.addCleanup(usb.close)
        for host, (at, _) in extents(vmdk).items():
            usb.read(at, 8 << 10)
            self.assertEqual(usb.data(8 << 10), disk.read(at, 8 << 10), host.name)

    def test_a_guest_write_is_read_back_and_no_original_changes(self):
        at, _ = extents(self.vmdk)[(self.tmp / 'a-next').resolve()]
        data = random.Random(5).randbytes(96 << 10)
        offset = at + (1 << 20) + 512
        self.usb.write(offset, data)
        self.usb.read(offset - 512, len(data) + 1024)
        expected = self.disk.read(offset - 512, 512) + data + self.disk.read(offset + len(data), 512)
        self.assertEqual(self.usb.data(len(expected)), expected)
        for host, content in self.originals.items():
            self.assertEqual(host.read_bytes(), content, host.name)


def layers(log, reads):
    """Microseconds per command in each layer, from the trace of the last READS commands.

    The log's clock steps by up to a millisecond on Windows: only the mean over many commands means anything.
    """
    events = []
    for line in Path(log).read_text(errors='replace').splitlines():
        match = re.match(r'(\d{4}-\d\d-\d\dT[\d:.]+Z) (\w+)', line)
        if match:
            events.append((datetime.datetime.fromisoformat(match[1]).timestamp() * 1e6, match[2]))
    # One command: from the doorbell before its CBW to the last event before the next one's doorbell.
    starts = [i for i, e in enumerate(events) if e[1] == 'usb_msd_cmd_submit']
    begins = []
    for i in starts:
        while events[i][1] != 'usb_xhci_doorbell_write':
            i -= 1
        begins.append(i)
    commands = [events[a:b] for a, b in zip(begins, begins[1:] + [len(events)])][-reads:]
    total = dict.fromkeys(('pieces', 'block layer', 'usb-storage', 'xHCI'), 0.0)
    for command in commands:
        first = command[0][0]
        storage = blocks = 0.0
        issued = done = began = reading = end = None
        for t, name in command:
            if name == 'scsi_disk_read_data_count':
                if done is not None:        # the piece is copied to the guest before the next one
                    storage += t - done
                    done = None
                issued = t
                began = began or t
            elif name == 'scsi_disk_read_complete':
                blocks += t - issued
                total['pieces'] += 1
                done = t
            elif name == 'usb_msd_cmd_complete':
                if done is not None:
                    storage += t - done
                    done = None
                reading = t
            elif name == 'usb_xhci_xfer_success' and reading is not None and end is None:
                end = t                     # the data's event; the status waits for this program
        total['block layer'] += blocks
        total['usb-storage'] += storage
        total['xHCI'] += (began - first) + (end - reading)
    return {key: value / len(commands) for key, value in total.items()}


def variants(vmdk, big, native_aio, other_qemu):
    """{name: (-drive value, QEMU binary)}: exfat.drive() as it is, and what to compare with it."""
    drive = exfat.drive(vmdk)
    found = {'as-is': (drive, None)}
    if native_aio:          # only the extent measured: QEMU on Windows stops at start with 64 such files
        index = [part[2] for part in test_exfat.Disk(vmdk).parts].index(big.resolve())
        found['native-aio'] = (f'{drive},extents.{index}.aio=native', None)
    if other_qemu:
        found['other-qemu'] = (drive, other_qemu)
    return found


def measure(usb, offsets, size, check):
    """[(seconds for the read, seconds to its data)] of SIZE bytes at OFFSETS; CHECK(offset, data) is not timed."""
    times = []
    for i, offset in enumerate(offsets):
        start = time.perf_counter()
        usb.read(offset, size)
        times.append((time.perf_counter() - start, usb.to_data))
        if i % 16 == 0 or i == len(offsets) - 1:
            check(offset, usb.data(size))
    return times


def alternate(disks, offsets, size, check, blocks):
    """measure() OFFSETS on every disk, a block at a time, the order turning round each block."""
    times = {name: [] for name in disks}
    step = -(-len(offsets) // blocks)
    for i, at in enumerate(range(0, len(offsets), step)):
        for name in list(disks)[::-1 if i % 2 else 1]:
            times[name] += measure(disks[name], offsets[at:at + step], size, check)
    return times


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--mib', type=int, default=256, help='bytes read per row')
    ap.add_argument('--trace-mib', type=int, default=64, help='bytes read per row for the time per layer')
    ap.add_argument('--sizes', type=int, nargs='+', default=[64, 128, 256, 1024], help='KiB per read')
    ap.add_argument('--blocks', type=int, default=16, help='turns each variant takes per row')
    ap.add_argument('--work', type=Path, help='folder for the files; kept, and used again')
    ap.add_argument('--native-aio', action='store_true', help="compare with aio=native on the file's extent")
    ap.add_argument('--other-qemu', help='compare with a second QEMU build')
    a = ap.parse_args(argv)
    if not QEMU:
        ap.error('set PROSPERO_QEMU')
    work = a.work or Path(tempfile.mkdtemp(prefix='usb-speed-'))
    work.mkdir(parents=True, exist_ok=True)
    try:
        big = work / 'BREWTEST.BIN'
        length = max(a.mib, a.trace_mib) << 20
        if not big.exists() or big.stat().st_size != length:
            rng = random.Random(1)
            with big.open('wb') as f:       # real data: a sparse file would be read faster than it is
                for _ in range(length >> 20):
                    f.write(rng.randbytes(1 << 20))
        vmdk = exfat.compose({'BREWTEST.BIN': big}, work)
        start = extents(vmdk)[big.resolve()][0]
        found = variants(vmdk, big, a.native_aio, a.other_qemu)
        for name, (drive, binary) in found.items():
            print(f'{name:10} -drive {drive}' + (f'  in {binary}' if binary else ''))

        print(f'{"":32}{"":>7}{"us to data":>23}   mean per read in the device (trace), us')
        print(f'{"read":>9} {"":10} {"":10} {"MB/s":>6} {"median":>7} {"mean":>7} {"95%":>7}   '
              f'{"pieces":>6} {"block layer":>11} {"usb-storage":>11} {"xHCI":>6}')
        with big.open('rb') as original:
            def check(offset, data):
                original.seek(offset - start)
                assert data == original.read(len(data)), f'wrong data at {offset:#x}'

            for kib in a.sizes:
                size = kib << 10
                for kind in ('sequential', 'random'):
                    def offsets(mib):
                        n = (mib << 20) // size
                        if kind == 'sequential':
                            return [start + i * size for i in range(n)]
                        rng = random.Random(kib)
                        return [start + rng.randrange((length - size) // 4096) * 4096 for _ in range(n)]
                    logs = {name: work / f'trace-{name}.log' for name in found}
                    disks, traced = {}, {}
                    try:
                        for name, (drive, binary) in found.items():
                            logs[name].unlink(missing_ok=True)
                            disks[name] = UsbDisk(drive, qemu=binary)
                            traced[name] = UsbDisk(drive, logs[name], binary)
                        times = alternate(disks, offsets(a.mib), size, check, a.blocks)
                        reads = offsets(a.trace_mib)
                        alternate(traced, reads, size, check, a.blocks)
                    finally:
                        for usb in (*disks.values(), *traced.values()):
                            usb.close()
                    for name in found:
                        whole, to_data = zip(*times[name])
                        t = layers(logs[name], len(reads))
                        print(f'{kib:>5} KiB {kind:10} {name:10} {size * len(whole) / sum(whole) / 1e6:6.0f} '
                              f'{statistics.median(to_data) * 1e6:7.0f} {statistics.fmean(to_data) * 1e6:7.0f} '
                              f'{statistics.quantiles(to_data, n=20)[-1] * 1e6:7.0f}   {t["pieces"]:6.1f} '
                              f'{t["block layer"]:11.0f} {t["usb-storage"]:11.0f} {t["xHCI"]:6.0f}', flush=True)
    finally:
        if not a.work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    main()
