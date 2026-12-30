# SPDX-License-Identifier: MIT
"""Standalone checkpoint tests. No QEMU or qemu-img subprocesses."""

import hashlib
import json
import os
import socket
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from prospero import run, savestate


DATA = b"small synthetic migration payload"
SHA = hashlib.sha256(DATA).hexdigest()
STREAM = dict(bytes=len(DATA), sha256=SHA, chunks=[SHA])
BUILD = dict(sha256="a" * 64, qemu_version={"qemu": {"major": 11, "minor": 0, "micro": 0}})


class TestCheckpoints(unittest.TestCase):
    def setUp(self):
        area = tempfile.TemporaryDirectory()
        self.addCleanup(area.cleanup)
        self.root = Path(area.name)

    def checkpoint(self, name="milestone", storage=None, overlays=None):
        dest = self.root / name
        with savestate.Checkpoint(dest, self.root, storage or {}, 0) as stage:
            (stage.area / savestate.STREAM).write_bytes(DATA)
            extra = {}
            for drive, data in (overlays or {}).items():
                extra[drive] = stage.area / f"{drive}.qcow2"
                extra[drive].write_bytes(data)
            stage.publish({"smp": "1"}, BUILD, STREAM,
                          extra, "milestone:sysinit-entry")
        return dest

    def test_publication_is_exclusive_and_failed_stage_is_removed(self):
        dest = self.checkpoint()
        with self.assertRaisesRegex(ValueError, "already exists"):
            savestate.Checkpoint(dest, self.root, {}, 0)
        with self.assertRaisesRegex(RuntimeError, "interrupted"):
            with savestate.Checkpoint(self.root / "failed", self.root, {}, 0) as stage:
                (stage.area / savestate.STREAM).write_bytes(DATA[:3])
                raise RuntimeError("interrupted")
        # Names, not paths: MSYS2 Python's iterdir() joins with '\\' while its
        # own separator is '/', so equal paths compare unequal.
        self.assertEqual([p.name for p in self.root.iterdir()], [dest.name])
        self.assertEqual(savestate.load_bundle(dest, verify=True)[1]["stream"], STREAM)

    def test_refuses_missing_or_changed_storage(self):
        raw = self.root / "base.raw"
        raw.write_bytes(b"base")
        storage = savestate.initial_media([], [f"nm={raw}"])
        dest = self.checkpoint(storage=storage, overlays={"nm": b"overlay"})
        self.assertEqual(savestate.load_bundle(dest)[1]["storage"]["nm"]["mode"], "cow")
        raw.write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "drive nm changed"):
            savestate.load_bundle(dest)
        (dest / "nm.qcow2").unlink()
        with self.assertRaisesRegex(ValueError, "invalid checkpoint"):
            savestate.load_bundle(dest)

    @unittest.skipUnless(os.name == "nt", "Windows path separators")
    def test_media_recorded_by_another_windows_python_is_accepted(self):
        raw = self.root / "base.raw"
        raw.write_bytes(b"base")
        for separator, other in (("/", "\\"), ("\\", "/")):
            with self.subTest(separator=separator):
                storage = savestate.initial_media([], [f"nm={raw}"])
                record = storage["nm"]["chain"][0]
                record["path"] = record["path"].replace(other, separator)
                savestate.validate_media(storage)
                record["size"] += 1
                with self.assertRaisesRegex(ValueError, "drive nm changed"):
                    savestate.validate_media(storage)

    def test_cow_branch_uses_sealed_parent_without_copying_it(self):
        raw = self.root / "base.raw"
        raw.write_bytes(b"base")
        dest = self.checkpoint(storage=savestate.initial_media([], [f"nm={raw}"]),
                               overlays={"nm": b"sealed"})
        storage = savestate.load_bundle(dest)[1]["storage"]
        session = self.root / "session"
        session.mkdir()
        with patch.object(savestate.subprocess, "run") as create:
            argv, expected, overlays = savestate.overlay_arguments(storage, session, "test-qemu-img")
        self.assertEqual(create.call_args.args[0],
                         ["test-qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2",
                          "-b", str(dest / "nm.qcow2"), str(session / "nm.qcow2")])
        self.assertIn(f"format=qcow2,file={session / 'nm.qcow2'}", argv[1])
        self.assertEqual(overlays["nm"], session / "nm.qcow2")
        self.assertEqual(expected, {"nm": ("qcow2", False)})

    def test_readonly_and_comma_escaping(self):
        raw = self.root / "a,b.raw"
        raw.write_bytes(b"x")
        storage = savestate.initial_media([f"disk={raw}"], [])
        argv, expected, overlays = savestate.overlay_arguments(storage, self.root, None)
        self.assertIn("a,,b.raw,readonly=on", argv[1])
        self.assertEqual(expected, {"disk": ("raw", True)})
        self.assertEqual(overlays, {})
        with self.assertRaisesRegex(ValueError, "duplicate"):
            savestate.initial_media([f"disk={raw}"], [f"disk={raw}"])

    def test_same_size_corruption_and_truncation(self):
        dest = self.checkpoint()
        (dest / savestate.STREAM).write_bytes(bytes(len(DATA)))
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            savestate.load_bundle(dest, verify=True)
        (dest / savestate.STREAM).write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "stream length"):
            savestate.load_bundle(dest)

    def test_historical_epoch_can_be_inspected_but_not_restored(self):
        dest = self.checkpoint()
        path = dest / savestate.MANIFEST
        manifest = json.loads(path.read_text())
        manifest["epoch"] = "historical-state"
        path.write_text(json.dumps(manifest))
        with self.assertRaisesRegex(ValueError, "state epoch"):
            savestate.load_bundle(dest)
        self.assertEqual(savestate.load_bundle(dest, verify=True,
                                               require_current_epoch=False)[1], manifest)

    def test_compatibility_is_directional_and_bound_to_configuration(self):
        config = {"smp": "1"}
        dest = self.checkpoint()
        manifest = savestate.load_bundle(dest)[1]
        savestate.verify_build(manifest, config, dict(BUILD, repository_head="other"))
        with self.assertRaisesRegex(ValueError, "directional"):
            savestate.verify_build(manifest, config, {"sha256": "next"})
        receipt = self.root / "receipt.json"
        receipt.write_text(json.dumps(dict(epoch=savestate.EPOCH, source_sha256=BUILD["sha256"],
                                           target_sha256="next", configuration=config,
                                           review_evidence="test fixture")))
        savestate.verify_build(manifest, config, {"sha256": "next"}, receipt)
        with self.assertRaisesRegex(ValueError, "configuration differs: smp"):
            savestate.verify_build(manifest, {"smp": "2"}, {"sha256": "next"}, receipt)
        with self.assertRaisesRegex(ValueError, "directional"):
            savestate.verify_build(manifest, config, {"sha256": "different"}, receipt)

    def test_free_space_guard(self):
        with patch.object(savestate.shutil, "disk_usage") as disk:
            disk.return_value.free = 1024
            with self.assertRaisesRegex(ValueError, "insufficient"):
                savestate.Checkpoint(self.root / "space", self.root, {}, 0)

    def test_graph_refuses_unmanaged_or_unsafe_storage(self):
        class Qmp:
            def cmd(self, name):
                return [{"device": "data", "inserted": {"drv": "raw", "ro": False}}]
        with self.assertRaisesRegex(ValueError, "graph differs"):
            savestate.verify_block_graph(Qmp(), {"data": ("qcow2", False)})

    def test_save_socket_and_hash_chunk_boundaries(self):
        class Sender:
            def cmd(self, name, **kwargs):
                if name == "migrate":
                    port = int(kwargs["uri"].rpartition(":")[2])
                    with socket.create_connection(("127.0.0.1", port)) as conn:
                        conn.sendall(DATA)
                else:
                    return {"status": "completed", "ram": {"transferred": len(DATA)}}

        path = self.root / savestate.STREAM
        with patch.object(savestate, "VERIFY_CHUNK", 7):
            receipt = savestate.save_stream(Sender(), path, 2)
        self.assertEqual(path.read_bytes(), DATA)
        self.assertEqual(receipt["sha256"], SHA)
        self.assertEqual(receipt["chunks"],
                         [hashlib.sha256(DATA[i:i+7]).hexdigest()
                          for i in range(0, len(DATA), 7)])

    def test_completed_source_can_keep_socket_open(self):
        class Sender:
            def cmd(self, name, **kwargs):
                if name == "migrate":
                    port = int(kwargs["uri"].rpartition(":")[2])
                    self.conn = socket.create_connection(("127.0.0.1", port))
                    self.conn.sendall(DATA)
                else:
                    return {"status": "completed", "ram": {"transferred": len(DATA)}}

        sender = Sender()
        self.addCleanup(lambda: sender.conn.close())
        path = self.root / savestate.STREAM
        self.assertEqual(savestate.save_stream(sender, path, 2), STREAM)

    def test_save_rejects_eof_before_reported_byte_count(self):
        class Sender:
            def cmd(self, name, **kwargs):
                if name == "migrate":
                    port = int(kwargs["uri"].rpartition(":")[2])
                    with socket.create_connection(("127.0.0.1", port)) as conn:
                        conn.sendall(DATA[:-1])
                else:
                    return {"status": "completed", "ram": {"transferred": len(DATA)}}

        with self.assertRaisesRegex(RuntimeError, "migration length mismatch"):
            savestate.save_stream(Sender(), self.root / savestate.STREAM, 2)

    def test_restore_sends_only_verified_bytes_and_keeps_guest_paused(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(2)
            port = listener.getsockname()[1]

            class Receiver:
                def cmd(self, name, **kwargs):
                    if name == "query-status":
                        return {"running": False}
                    if name == "query-migrate":
                        return {"status": "completed",
                                "socket-address": [{"type": "inet", "host": "127.0.0.1", "port": str(port)}]}

            (self.root / savestate.STREAM).write_bytes(DATA)
            savestate.restore_stream(Receiver(), self.root, STREAM, 2)
            conn, _ = listener.accept()
            with conn, conn.makefile("rb") as source:
                self.assertEqual(source.read(), DATA)
            (self.root / savestate.STREAM).write_bytes(bytes(len(DATA)))
            with self.assertRaisesRegex(ValueError, "mismatch in chunk 0"):
                savestate.restore_stream(Receiver(), self.root, STREAM, 2)
            conn, _ = listener.accept()
            with conn:
                self.assertEqual(conn.recv(1), b"")

    def test_failed_migration_keeps_original_diagnostic(self):
        class Failed:
            def cmd(self, name):
                return {"status": "failed", "error-desc": "device boundary"}
        with self.assertRaisesRegex(RuntimeError, "device boundary"):
            savestate.migration_status(Failed())

    def test_incremental_milestone_and_bounded_tail(self):
        path = self.root / "monitor.log"
        tail = run.MilestoneTail(path, "target")
        self.assertFalse(tail.found())
        path.write_bytes(b"hit name=target\nmilestone t=0 name=target-extra\nmilestone t=1 name=tar")
        self.assertFalse(tail.found())
        with path.open("ab") as monitor:
            monitor.write(b"get\r\n")
        self.assertTrue(tail.found())
        self.assertFalse(tail.found())
        self.assertEqual(run.tail_bytes(path, 8), b"target\r\n")

    def test_hit_tail_accepts_signature_probe_lines_only_when_requested(self):
        path = self.root / "monitor.log"
        path.write_bytes(b"image-hit name=draw addr=0x1\nhit name=drawx n=1 t=1\n")
        tail = run.MilestoneTail(path, "draw", hits=True)
        self.assertFalse(tail.found())
        with path.open("ab") as monitor:
            monitor.write(b"hit name=draw n=1 t=2 icount=3\n")
        self.assertFalse(run.MilestoneTail(path, "draw").found())
        self.assertTrue(tail.found())

    def test_stop_after_milestone_option_parses(self):
        self.assertIn("--stop-after-milestone", Path(run.__file__).read_text(encoding="utf-8"))

    def test_livelock_sampling_is_opt_in_and_read_only(self):
        src = Path(run.__file__).read_text(encoding="utf-8")
        self.assertIn("--livelock-interval", src)
        self.assertIn("if args.livelock_interval > 0 else None", src)
        self.assertIn("q.hmp('info registers -a')", src)
        self.assertIn("livelock.jsonl", src)

    def test_monitor_maxlines_is_forwarded_only_when_set(self):
        src = Path(run.__file__).read_text(encoding="utf-8")
        self.assertIn("--monitor-maxlines", src)
        self.assertIn("if args.monitor_maxlines > 0:", src)
        self.assertIn("',maxlines=%d' % args.monitor_maxlines", src)


if __name__ == "__main__":
    unittest.main()
