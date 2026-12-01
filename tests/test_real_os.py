import base64
import io
from pathlib import Path
import struct
import tarfile
import tempfile
import time
import unittest
from unittest.mock import Mock

from ps5lab.real_os import SerialLog, read_fat_files, unpack_evidence


class RealOSEvidenceTests(unittest.TestCase):
    def fat_fixture(self, path):
        # Independent on-disk FAT32 fixture, sparse 64 MiB. Two known 8.3 files.
        with path.open("wb") as disk:
            disk.truncate(67108864)
            header = bytearray(512)
            struct.pack_into("<H", header, 11, 512)
            header[13] = 1
            struct.pack_into("<H", header, 14, 32)
            header[16] = 2
            struct.pack_into("<I", header, 32, 131072)
            struct.pack_into("<I", header, 36, 1024)
            struct.pack_into("<I", header, 44, 2)
            header[510:512] = b"\x55\xaa"
            disk.write(header)
            disk.seek(32 * 512 + 8)
            disk.write(struct.pack("<III", 0x0fffffff, 0x0fffffff, 0x0fffffff))
            disk.seek(2080 * 512)
            for name, cluster, data in ((b"PROOF   TXT", 3, b"challenge\n"), (b"DATA    BIN", 4, b"\x00\x01\xffguest-data")):
                row = bytearray(32)
                row[:11], row[11] = name, 0x20
                struct.pack_into("<H", row, 26, cluster)
                struct.pack_into("<I", row, 28, len(data))
                disk.write(row)
            disk.seek(2081 * 512)
            disk.write(b"challenge\n")
            disk.seek(2082 * 512)
            disk.write(b"\x00\x01\xffguest-data")

    def test_host_reads_actual_fat_content_including_binary_bytes(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "disk.raw"
            self.fat_fixture(path)
            self.assertEqual(read_fat_files(path), {"proof.txt": b"challenge\n", "data.bin": b"\x00\x01\xffguest-data"})

    def test_corrupt_fat_chain_and_bad_geometry_fail_closed(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "disk.raw"
            for value in (3, 0, 0x0ffffff7):
                self.fat_fixture(path)
                with path.open("r+b") as disk:
                    disk.seek(32 * 512 + 12)
                    disk.write(struct.pack("<I", value))
                with self.subTest(value=value), self.assertRaises(ValueError):
                    read_fat_files(path)
            self.fat_fixture(path)
            with path.open("r+b") as disk:
                disk.seek(13)
                disk.write(b"\x03")
            with self.assertRaises(ValueError):
                read_fat_files(path)

    def archive(self, name, kind=tarfile.REGTYPE):
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode="w:gz") as tar:
            member = tarfile.TarInfo(name)
            member.type = kind
            member.linkname = "outside"
            member.size = 1 if kind == tarfile.REGTYPE else 0
            tar.addfile(member, io.BytesIO(b"x"))
        return b"P6_ARCHIVE_BEGIN_nonce\r\n" + base64.encodebytes(data.getvalue()) + b"P6_ARCHIVE_END_nonce\r\n"

    def test_archive_rejects_traversal_links_and_ambiguous_markers(self):
        for name, kind in (("../escape", tarfile.REGTYPE), ("safe", tarfile.SYMTYPE), ("/absolute", tarfile.REGTYPE)):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as folder, self.assertRaises(ValueError):
                unpack_evidence(self.archive(name, kind), "nonce", Path(folder))
        with tempfile.TemporaryDirectory() as folder, self.assertRaises(ValueError):
            unpack_evidence(self.archive("safe") * 2, "nonce", Path(folder))

    def test_archive_accepts_exact_bytes_and_binds_run_nonce(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            guest = unpack_evidence(self.archive("./boot.txt"), "nonce", path)
            self.assertEqual((guest / "boot.txt").read_bytes(), b"x")
        with tempfile.TemporaryDirectory() as folder, self.assertRaises(ValueError):
            unpack_evidence(self.archive("boot.txt"), "stale-run", Path(folder))

    def test_fragmented_guest_failure_cannot_wait_for_false_success(self):
        with tempfile.TemporaryDirectory() as folder:
            conn = Mock()
            conn.recv.side_effect = [b"P6_FAIL", b"URE shell=1\n"]
            wire = SerialLog(conn, Path(folder) / "serial.log", Mock(), time.monotonic() + 1, 4096)
            with self.assertRaisesRegex(RuntimeError, "verification script failed"):
                wire.receive_until(b"P6_COMPLETE")
            self.assertIn(b"P6_FAILURE", (Path(folder) / "serial.log").read_bytes())

    def test_serial_preserves_multiple_milestones_in_one_receive(self):
        with tempfile.TemporaryDirectory() as folder:
            conn = Mock()
            conn.recv.side_effect = [b"FIRST then SECOND"]
            wire = SerialLog(conn, Path(folder) / "serial.log", Mock(), time.monotonic() + 1, 4096)
            self.assertEqual(wire.receive_until(b"FIRST"), b"FIRST")
            self.assertEqual(wire.receive_until(b"SECOND"), b" then SECOND")
            conn.recv.assert_called_once()
