# SPDX-License-Identifier: MIT
"""Managed Prospero checkpoints over QEMU's native TCP migration stream."""

import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import tempfile
import time
from pathlib import Path

FORMAT = 1
# Bump for incompatible wire or state-semantic changes, including upstream.
EPOCH = "qemu-11.0-prospero-gpu5-eng2-regfn3-fabric1-psp4-titania2"
BUFFER = 1 << 20
VERIFY_CHUNK = 8 << 20
MEDIA_SAMPLE = 64 << 10
DRIVE_ID = re.compile(r"[a-zA-Z][a-zA-Z0-9_-]{0,62}")
MANIFEST = "manifest.json"
STREAM = "state.mig"


def file_hash(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as source:
        while chunk := source.read(BUFFER):
            digest.update(chunk)
    return digest.hexdigest()


def media_identity(path):
    """Bounded change detection for local files under the operator's control."""
    path = Path(path).resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"checkpoint media must be a regular file: {path}")
    with path.open("rb") as source:
        stat = os.fstat(source.fileno())
        last = max(0, stat.st_size - MEDIA_SAMPLE)
        digest = hashlib.sha256()
        for offset in sorted({0, last // 4, last // 2, last * 3 // 4, last}):
            source.seek(offset)
            digest.update(source.read(MEDIA_SAMPLE))
        after = os.fstat(source.fileno())
        if (after.st_mtime_ns, after.st_size) != (stat.st_mtime_ns, stat.st_size):
            raise ValueError(f"checkpoint media changed during identification: {path}")
    return dict(path=str(path), size=stat.st_size, mtime_ns=stat.st_mtime_ns,
                device=stat.st_dev, inode=stat.st_ino, sample_sha256=digest.hexdigest())


def initial_media(readonly, writable):
    storage = {}
    for mode, entries in (("readonly", readonly), ("cow", writable)):
        for item in entries:
            drive, sep, path = item.partition("=")
            if not sep or not path or not DRIVE_ID.fullmatch(drive) or drive in storage:
                raise ValueError(f"invalid or duplicate checkpoint drive: {item}")
            storage[drive] = dict(mode=mode, chain=[media_identity(path)])
    return storage


def validate_media(storage):
    for drive, disk in storage.items():
        if not DRIVE_ID.fullmatch(drive):
            raise ValueError(f"invalid checkpoint drive ID: {drive}")
        chain = disk["chain"]
        if disk["mode"] not in ("readonly", "cow") or not chain:
            raise ValueError(f"invalid checkpoint drive record: {drive}")
        if disk["mode"] == "readonly" and len(chain) != 1:
            raise ValueError(f"read-only drive has a backing chain: {drive}")
        for expected in chain:
            # Windows Pythons disagree on the separator (MSYS2 uses '/'), so
            # compare the recorded path in this interpreter's spelling.
            recorded = dict(expected, path=str(Path(expected["path"])))
            if media_identity(expected["path"]) != recorded:
                raise ValueError(f"checkpoint drive {drive} changed: {expected['path']}")


def load_bundle(path, *, verify=False, require_current_epoch=True):
    path = Path(path).resolve(strict=True)
    try:
        with (path / MANIFEST).open("rb") as source:
            data = source.read(BUFFER + 1)
        if len(data) > BUFFER:
            raise ValueError("checkpoint manifest exceeds 1 MiB")
        manifest = json.loads(data)
        epoch = manifest["epoch"]
        if (manifest["format"] != FORMAT or not isinstance(epoch, str) or not epoch or
                (require_current_epoch and epoch != EPOCH)):
            raise ValueError("unsupported checkpoint format or state epoch")
        if (not isinstance(manifest["config"], dict) or
                not isinstance(manifest["storage"], dict) or
                not isinstance(manifest["stop"], str) or
                not re.fullmatch(r"[a-f0-9]{64}", manifest["build"]["sha256"]) or
                not isinstance(manifest["build"]["qemu_version"]["qemu"], dict)):
            raise ValueError("invalid checkpoint configuration or producer")
        stream = manifest["stream"]
        stream_path = path / STREAM
        if (stream["bytes"] <= 0 or stream_path.stat().st_size != stream["bytes"] or
                not re.fullmatch(r"[a-f0-9]{64}", stream["sha256"]) or
                not isinstance(stream["chunks"], list) or
                len(stream["chunks"]) != (stream["bytes"] + VERIFY_CHUNK - 1) // VERIFY_CHUNK or
                any(not re.fullmatch(r"[a-f0-9]{64}", chunk) for chunk in stream["chunks"])):
            raise ValueError("checkpoint stream length or digest record is invalid")
        for drive, disk in manifest["storage"].items():
            if disk["mode"] == "cow":
                expected_leaf = path / (drive + ".qcow2")
                if len(disk["chain"]) < 2 or Path(disk["chain"][-1]["path"]) != expected_leaf:
                    raise ValueError(f"wrong checkpoint overlay location: {drive}")
        validate_media(manifest["storage"])
        if verify and file_hash(stream_path) != stream["sha256"]:
            raise ValueError("checkpoint stream SHA-256 mismatch")
    except (OSError, KeyError, TypeError, ValueError, AttributeError) as error:
        raise ValueError(f"invalid checkpoint {path}: {error}") from error
    return path, manifest


def verify_build(manifest, config, build, compatibility=None):
    if manifest["config"] != config:
        changed = sorted(k for k in manifest["config"].keys() | config.keys()
                         if manifest["config"].get(k) != config.get(k))
        raise ValueError("checkpoint configuration differs: " + ", ".join(changed))
    old = manifest["build"]["sha256"]
    new = build["sha256"]
    if old == new:
        return
    if compatibility is not None:
        with Path(compatibility).open("rb") as source:
            data = source.read(BUFFER + 1)
        if len(data) <= BUFFER:
            receipt = json.loads(data)
            if (isinstance(receipt, dict) and receipt.get("epoch") == EPOCH and receipt.get("source_sha256") == old and
                    receipt.get("target_sha256") == new and
                    receipt.get("configuration") == config and
                    isinstance(receipt.get("review_evidence"), str) and
                    receipt["review_evidence"].strip()):
                return
    raise ValueError(f"checkpoint build {old} differs from {new}; "
                     "a directional compatibility receipt for this configuration is required")


def overlay_arguments(storage, area, qemu_img):
    expected = {}
    overlays = {}
    argv = []
    for drive, disk in sorted(storage.items()):
        chain = disk["chain"]
        path = Path(chain[-1]["path"])
        read_only = disk["mode"] == "readonly"
        fmt = "raw"
        if not read_only:
            if not qemu_img:
                raise ValueError("writable checkpoint drives require --checkpoint-qemu-img")
            backing_format = "raw" if len(chain) == 1 else "qcow2"
            overlay = area / (drive + ".qcow2")
            subprocess.run([qemu_img, "create", "-q", "-f", "qcow2",
                            "-F", backing_format, "-b", str(path), str(overlay)],
                           check=True, timeout=60, stdin=subprocess.DEVNULL)
            overlays[drive] = path = overlay
            fmt = "qcow2"
        filename = str(path).replace(",", ",,")
        argv += ["-drive", f"if=none,id={drive},format={fmt},file={filename}"
                           + (",readonly=on" if read_only else "")]
        expected[drive] = (fmt, read_only)
    return argv, expected, overlays


def verify_block_graph(qmp, expected):
    actual = {block["device"]: (block["inserted"]["drv"], block["inserted"]["ro"])
              for block in qmp.cmd("query-block") if block.get("inserted")}
    if actual != expected:
        raise ValueError(f"checkpoint block graph differs from managed drives: {actual!r}")


def migration_status(qmp):
    info = qmp.cmd("query-migrate")
    if info.get("status") in ("failed", "cancelled", "cancelling"):
        raise RuntimeError(f"migration {info['status']}: "
                           f"{info.get('error-desc', 'see QEMU stderr for device diagnostics')}")
    return info


def check_deadline(deadline):
    if time.monotonic() >= deadline:
        raise TimeoutError("checkpoint migration deadline expired")


def wait_migration(qmp, deadline):
    while True:
        check_deadline(deadline)
        info = migration_status(qmp)
        if info.get("status") == "completed":
            return info
        time.sleep(0.1)


def save_stream(qmp, path, seconds):
    """Receive one loopback migration without a worker or a RAM-sized buffer."""
    deadline = time.monotonic() + seconds
    digest = hashlib.sha256()
    chunk_digest = hashlib.sha256()
    chunks = []
    chunk_bytes = 0
    size = 0
    last_status = None
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(0.25)
        qmp.cmd("migrate", uri=f"tcp:127.0.0.1:{listener.getsockname()[1]}")
        while True:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"checkpoint migration did not connect: {last_status}")
            try:
                stream, _ = listener.accept()
                break
            except socket.timeout:
                last_status = migration_status(qmp)
        with stream, path.open("xb") as target:
            stream.settimeout(0.25)
            while True:
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"checkpoint migration stalled after {size} bytes: {last_status}")
                try:
                    chunk = stream.recv(min(BUFFER, VERIFY_CHUNK - chunk_bytes))
                except socket.timeout:
                    last_status = migration_status(qmp)
                    # The normal single-channel stream is fully accounted for by
                    # QEMU's transferred-byte counter. Windows can keep the TCP
                    # channel open after the source reports completion.
                    if (last_status.get("status") == "completed" and
                            size == last_status.get("ram", {}).get("transferred")):
                        break
                    continue
                if not chunk:
                    break
                digest.update(chunk)
                chunk_digest.update(chunk)
                chunk_bytes += len(chunk)
                if chunk_bytes == VERIFY_CHUNK:
                    chunks.append(chunk_digest.hexdigest())
                    chunk_digest = hashlib.sha256()
                    chunk_bytes = 0
                target.write(chunk)
                size += len(chunk)
            final = wait_migration(qmp, deadline)
            transferred = final.get("ram", {}).get("transferred")
            if not size or transferred != size:
                raise RuntimeError(f"checkpoint migration length mismatch: received {size}, "
                                   f"QEMU reported {transferred}")
            target.flush()
            os.fsync(target.fileno())
    if chunk_bytes:
        chunks.append(chunk_digest.hexdigest())
    return dict(bytes=size, sha256=digest.hexdigest(), chunks=chunks)


def restore_stream(qmp, bundle, receipt, seconds):
    deadline = time.monotonic() + seconds
    # Port 0 lets QEMU own the bind. Query the actual address before connecting.
    qmp.cmd("migrate-incoming", uri="tcp:127.0.0.1:0", **{"exit-on-error": False})
    info = migration_status(qmp)
    addresses = info.get("socket-address", [])
    if (len(addresses) != 1 or addresses[0].get("type") != "inet" or
            addresses[0].get("host") != "127.0.0.1"):
        raise RuntimeError(f"unexpected incoming migration address: {addresses!r}")
    port = int(addresses[0]["port"])
    if not 0 < port < 65536:
        raise ValueError(f"invalid incoming migration port: {port}")
    digest = hashlib.sha256()
    size = 0
    with socket.create_connection(("127.0.0.1", port), timeout=5) as stream:
        stream.settimeout(0.25)
        with (bundle / STREAM).open("rb") as source:
            for index, expected in enumerate(receipt["chunks"]):
                chunk = source.read(VERIFY_CHUNK)
                if hashlib.sha256(chunk).hexdigest() != expected:
                    raise ValueError(f"checkpoint stream SHA-256 mismatch in chunk {index}")
                digest.update(chunk)
                size += len(chunk)
                view = memoryview(chunk)
                while view:
                    check_deadline(deadline)
                    try:
                        sent = stream.send(view)
                    except socket.timeout:
                        migration_status(qmp)
                        continue
                    if not sent:
                        raise ConnectionError("incoming migration socket closed")
                    view = view[sent:]
            if source.read(1):
                raise ValueError("checkpoint stream has unexpected trailing data")
    if size != receipt["bytes"] or digest.hexdigest() != receipt["sha256"]:
        raise ValueError("checkpoint stream SHA-256 or length mismatch")
    wait_migration(qmp, deadline)
    if qmp.cmd("query-status").get("running"):
        raise RuntimeError("QEMU started before checkpoint verification")


def sync_directory(path):
    if os.name != "nt":
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


class Checkpoint:
    """Own transient overlays until QEMU exits, then publish the whole bundle."""

    def __init__(self, output, work_parent, storage, ram):
        self.output = Path(output).resolve() if output else None
        self.storage = storage
        parent = self.output.parent if self.output else work_parent
        parent.mkdir(parents=True, exist_ok=True)
        if self.output and self.output.exists():
            raise ValueError(f"checkpoint already exists: {self.output}")
        if self.output and shutil.disk_usage(parent).free < ram + (64 << 20):
            raise ValueError("insufficient free checkpoint space for RAM plus 64 MiB")
        self.temp = tempfile.TemporaryDirectory(prefix=".prospero-save-", dir=parent)
        self.area = Path(self.temp.name)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.temp.cleanup()

    def publish(self, config, build, stream, overlays, stop):
        validate_media(self.storage)
        storage = {}
        for drive, disk in self.storage.items():
            chain = list(disk["chain"])
            if drive in overlays:
                with overlays[drive].open("r+b") as image:
                    os.fsync(image.fileno())
                leaf = media_identity(overlays[drive])
                leaf["path"] = str(self.output / overlays[drive].name)
                chain.append(leaf)
            storage[drive] = dict(mode=disk["mode"], chain=chain)
        manifest = dict(format=FORMAT, epoch=EPOCH, config=config, build=build,
                        stream=stream, storage=storage, stop=stop)
        with (self.area / MANIFEST).open("x", encoding="utf-8") as target:
            json.dump(manifest, target, indent=2)
            target.write("\n")
            if target.tell() > BUFFER:
                raise ValueError("checkpoint manifest exceeds 1 MiB")
            target.flush()
            os.fsync(target.fileno())
        sync_directory(self.area)
        if self.output.exists():
            raise ValueError(f"checkpoint already exists: {self.output}")
        self.area.rename(self.output)
        sync_directory(self.output.parent)
        return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    inspect = commands.add_parser("inspect")
    inspect.add_argument("path", type=Path)
    inspect.add_argument("--verify", action="store_true", help="hash the full RAM stream")
    listing = commands.add_parser("list")
    listing.add_argument("path", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "inspect":
            _, manifest = load_bundle(args.path, verify=args.verify, require_current_epoch=False)
            print(json.dumps(manifest, indent=2))
        else:
            for path in sorted(args.path.iterdir()):
                if not path.name.startswith(".") and (path / MANIFEST).is_file():
                    try:
                        _, manifest = load_bundle(path, require_current_epoch=False)
                        print(f"{path.name}\t{manifest['stream']['bytes']}\t{manifest['stop']}")
                    except ValueError as error:
                        print(f"{path.name}\t{error}")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
