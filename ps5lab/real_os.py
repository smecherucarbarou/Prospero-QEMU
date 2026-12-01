"""Real distro boot, bounded serial transport and independent storage validation.

The legacy synthetic Multiboot ABI is deliberately not used for Linux. SeaBIOS
boots the ISO's ISOLINUX, which hands off using the distro's Linux boot protocol.
"""
import base64
import hashlib
import io
import json
import platform
import re
import secrets
import shutil
import socket
import struct
import subprocess
import tarfile
import time
import urllib.request
from pathlib import Path

from .harness import ROOT, QemuSession, new_run, qemu_path, sha256, write_json

CONFIG = ROOT / "configs/real-os.json"


def prepare_iso():
    cfg = json.loads(CONFIG.read_text())
    target = ROOT / "build/phase6" / cfg["iso_url"].rsplit("/", 1)[1]
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.exists():
        partial = target.with_suffix(".partial")
        try:
            with urllib.request.urlopen(cfg["iso_url"], timeout=60) as src, partial.open("wb") as dst:
                remaining = cfg["iso_bytes"]
                while remaining:
                    data = src.read(min(1024 * 1024, remaining))
                    if not data:
                        raise ValueError("Truncated ISO download")
                    dst.write(data)
                    remaining -= len(data)
                if src.read(1):
                    raise ValueError("Oversized ISO download")
            if sha256(partial) != cfg["iso_sha256"]:
                raise ValueError("Official ISO does not match the pinned SHA-256")
            partial.replace(target)
        finally:
            partial.unlink(missing_ok=True)
    if target.stat().st_size != cfg["iso_bytes"] or sha256(target) != cfg["iso_sha256"]:
        raise ValueError("Cached ISO size/hash mismatch; existing input preserved")
    return target


class SerialLog:
    def __init__(self, conn, path, session, deadline, limit):
        self.conn, self.path, self.session = conn, path, session
        self.deadline, self.limit = deadline, limit
        self.data = bytearray()
        self.cursor = 0
        conn.settimeout(0.2)

    def receive_until(self, marker):
        start = self.cursor
        while marker not in self.data[start:]:
            if time.monotonic() > self.deadline:
                raise TimeoutError(f"Real-OS deadline waiting for {marker!r}")
            trace = self.path.parent / "qemu-trace.log"
            if len(self.data) > self.limit or (trace.exists() and trace.stat().st_size > self.limit):
                raise RuntimeError("Real-OS evidence log limit exceeded")
            try:
                chunk = self.conn.recv(65536)
            except socket.timeout:
                if self.session.proc.poll() is not None:
                    raise RuntimeError("QEMU exited before expected serial milestone")
                continue
            except ConnectionResetError as exc:
                raise RuntimeError("Serial closed before expected milestone") from exc
            if not chunk:
                raise RuntimeError("Serial EOF before expected milestone")
            self.data.extend(chunk)
            with self.path.open("ab") as output:
                output.write(chunk)
            if b"P6_FAILURE" in self.data:
                raise RuntimeError("Guest verification script failed; see serial.log")
        self.cursor = self.data.index(marker, start) + len(marker)
        return bytes(self.data[start:self.cursor])

    def send(self, data):
        # The input has short canonical lines; preserve serial RX backpressure.
        for pos in range(0, len(data), 512):
            self.conn.sendall(data[pos:pos + 512])
            time.sleep(0.005)


def unpack_evidence(serial, nonce, output):
    begin = f"P6_ARCHIVE_BEGIN_{nonce}\n".encode()
    end = f"P6_ARCHIVE_END_{nonce}".encode()
    serial = serial.replace(b"\r", b"")
    if serial.count(begin) != 1 or serial.count(end) != 1:
        raise ValueError("Missing or ambiguous guest evidence archive")
    encoded = serial.split(begin)[1].split(end)[0]
    archive = base64.b64decode(b"".join(encoded.split()), validate=True)
    if len(archive) > 4 * 1024 * 1024:
        raise ValueError("Oversized guest archive")
    (output / "guest-evidence.tgz").write_bytes(archive)
    guest = output / "guest"
    guest.mkdir()
    total = 0
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
        for member in tar:
            if member.isdir() and member.name == ".":
                continue
            name = member.name.removeprefix("./")
            total += member.size
            if (not member.isfile() or not re.fullmatch(r"[a-zA-Z0-9_.-]+", name)
                    or total > 8 * 1024 * 1024 or member.size > 2 * 1024 * 1024
                    or (guest / name).exists()):
                raise ValueError("Invalid or oversized guest evidence member")
            (guest / name).write_bytes(tar.extractfile(member).read())
    return guest


def read_fat_files(path):
    """Read only two 8.3 files from our FAT32 scratch disk, without guest code.

    Independent host-side interpretation detects missing writes and verifies
    every byte of the guest random file after QEMU has closed the block backend.
    """
    with Path(path).open("rb") as disk:
        size = Path(path).stat().st_size
        boot = disk.read(512)
        bps = struct.unpack_from("<H", boot, 11)[0]
        spc = boot[13]
        reserved = struct.unpack_from("<H", boot, 14)[0]
        fats = boot[16]
        fat_size = struct.unpack_from("<I", boot, 36)[0]
        root = struct.unpack_from("<I", boot, 44)[0]
        total = struct.unpack_from("<I", boot, 32)[0]
        if (boot[510:512] != b"\x55\xaa" or bps != 512 or not spc
                or spc & (spc - 1) or not reserved or fats not in (1, 2)
                or not fat_size or not total or total * bps != size
                or struct.unpack_from("<H", boot, 17)[0] != 0):
            raise ValueError("Not the expected bounded FAT32 scratch disk")
        data_sector = reserved + fats * fat_size
        clusters = (total - data_sector) // spc
        if clusters < 1 or root < 2:
            raise ValueError("Invalid FAT32 geometry")

        def chain(first, maximum):
            result = bytearray()
            seen = set()
            cluster = first
            while cluster < 0x0ffffff8:
                if (cluster < 2 or cluster >= clusters + 2 or cluster in seen
                        or len(result) >= maximum or cluster * 4 >= fat_size * bps):
                    raise ValueError("Invalid, cyclic or oversized FAT cluster chain")
                seen.add(cluster)
                disk.seek((data_sector + (cluster - 2) * spc) * bps)
                result.extend(disk.read(spc * bps))
                disk.seek(reserved * bps + cluster * 4)
                cluster = struct.unpack("<I", disk.read(4))[0] & 0x0fffffff
            return bytes(result)

        entries = chain(root, 1024 * 1024)
        found = {}
        wanted = {b"PROOF   TXT": "proof.txt", b"DATA    BIN": "data.bin"}
        for offset in range(0, len(entries), 32):
            row = entries[offset:offset + 32]
            if row[0] == 0:
                break
            if row[0] == 0xe5 or row[11] & 0x18 or row[:11] not in wanted:
                continue
            length = struct.unpack_from("<I", row, 28)[0]
            first = (struct.unpack_from("<H", row, 20)[0] << 16) | struct.unpack_from("<H", row, 26)[0]
            if not 0 < length <= 1024 * 1024:
                raise ValueError("Unexpected proof/data length")
            content = chain(first, 2 * 1024 * 1024)
            if len(content) < length or wanted[row[:11]] in found:
                raise ValueError("Truncated or duplicate FAT file")
            found[wanted[row[:11]]] = content[:length]
        if set(found) != {"proof.txt", "data.bin"}:
            raise ValueError("Scratch disk is missing required evidence files")
        return found


def task_counters(text):
    result = {}
    for line in text.splitlines():
        pid, name, values = line.split("|")
        result[int(pid)] = {"name": name.strip(), "counters": [int(n) for n in values.split()]}
    return result


def local_timer(text):
    line = next(row for row in text.splitlines() if row.strip().startswith("LOC:"))
    return [int(n) for n in line.split()[1:] if n.isdecimal()]


def validate_host_observations(run, mode):
    snapshot = json.loads((run / "qmp-booted.json").read_text())
    registers = snapshot["registers"]
    crs = re.findall(r"CR0=([0-9a-f]+) CR2=[0-9a-f]+ CR3=([0-9a-f]+) CR4=([0-9a-f]+)", registers, re.I)
    efers = re.findall(r"EFER=([0-9a-f]+)", registers, re.I)
    checks = {"qmp_two_cpus": len(snapshot["cpus"]) == 2,
              "qmp_paging_long_mode_both_cpus": len(crs) == len(efers) == 2 and all(
                  int(cr0, 16) & (1 << 31) and int(cr3, 16) > 0 and int(cr4, 16) & (1 << 5)
                  and int(efer, 16) & (1 << 10) for (cr0, cr3, cr4), efer in zip(crs, efers))}
    deltas = {}
    if mode != "missing":
        old, new = (next(row["stats"] for row in json.loads((run / f"blockstats-{when}.json").read_text())
                         if row.get("device") == "p6disk") for when in ("before", "after"))
        deltas = {key: new[key] - old[key] for key in
                  ("rd_bytes", "wr_bytes", "rd_operations", "wr_operations", "flush_operations")}
        checks["qmp_block_reads"] = deltas["rd_bytes"] >= 1048576 and deltas["rd_operations"] > 0
        checks["qmp_block_no_io_errors"] = new["failed_rd_operations"] == new["failed_wr_operations"] == 0
        if mode == "write":
            checks["qmp_block_writes_flushed"] = deltas["wr_bytes"] >= 1048576 and deltas["flush_operations"] > 0
    return checks, deltas


def validate_guest(guest, cfg, mode, nonce):
    def read(name):
        return (guest / name).read_text()

    checks = {}
    checks["distribution_identity"] = read("release.txt").strip() == cfg["version"]
    checks["kernel_x86_64"] = "x86_64" in read("uname.txt") and "-virt" in read("uname.txt")
    checks["init_and_openrc"] = "Pid:\t1\n" in read("init-status.txt") and "started" in read("openrc.txt")
    checks["root_environment"] = bool(re.search(r"^tmpfs / tmpfs rw", read("mounts.txt"), re.M))
    checks["two_cpus_online"] = read("cpus.txt").strip() == "0-1"
    checks["acpi_discovery"] = "APIC" in read("acpi.txt") and "FACP" in read("acpi.txt")
    checks["pci_enumeration"] = len(read("pci.txt").splitlines()) >= 3
    checks["userspace_virtual_memory"] = " r-xp " in read("user-maps.txt") and "/bin/busybox" in read("user-maps.txt")
    before = local_timer(read("interrupts-before.txt"))
    after = local_timer(read("interrupts-after.txt"))
    timer_deltas = [b - a for a, b in zip(before, after)]
    checks["lapic_timers_both_cpus"] = len(timer_deltas) == 2 and all(n > 0 for n in timer_deltas)
    stat1 = re.search(r"^ctxt (\d+)$", read("stat-before.txt"), re.M)
    stat2 = re.search(r"^ctxt (\d+)$", read("stat-after.txt"), re.M)
    context_delta = int(stat2[1]) - int(stat1[1])
    checks["scheduler_context_switches"] = context_delta > 0
    kt1, kt2 = (task_counters(read(f"kthreads-{when}.txt")) for when in ("before", "after"))
    executed = [{"pid": pid, "name": value["name"],
                 "runtime_delta_ns": value["counters"][0] - kt1[pid]["counters"][0],
                 "timeslice_delta": value["counters"][2] - kt1[pid]["counters"][2]}
                for pid, value in kt2.items() if pid in kt1
                and value["counters"][0] > kt1[pid]["counters"][0]
                and value["counters"][2] > kt1[pid]["counters"][2]]
    checks["kernel_threads_executed"] = len(executed) > 0 and any(v["name"] == "kthreadd" for v in kt1.values())
    trace = read("scheduler-trace.txt")
    workers = []
    for pid in map(int, read("worker-pids.txt").split()):
        old = [int(n) for n in read(f"worker-{pid}-before.txt").split()]
        new = [int(n) for n in read(f"worker-{pid}-after.txt").split()]
        status = read(f"worker-{pid}-status.txt")
        switches = int(re.search(r"^nonvoluntary_ctxt_switches:\s+(\d+)$", status, re.M)[1])
        workers.append({"pid": pid, "runtime_delta_ns": new[0] - old[0], "timeslice_delta": new[2] - old[2],
                        "involuntary_context_switches": switches,
                        "traced_switch": bool(re.search(rf"next_pid={pid}\b", trace)),
                        "userspace_executable": read(f"worker-{pid}-exe.txt").strip()})
    checks["userspace_scheduled_preempted"] = len(workers) == 4 and all(
        w["runtime_delta_ns"] > 0 and w["timeslice_delta"] > 0 and w["involuntary_context_switches"] > 0
        and w["traced_switch"] and w["userspace_executable"] == "/bin/busybox" for w in workers)
    worker_cpus = {int(cpu) for cpu, pid in re.findall(r"\[(\d+)\].*next_pid=(\d+)\b", trace)
                   if int(pid) in {w["pid"] for w in workers}}
    checks["userspace_traced_on_both_cpus"] = worker_cpus == {0, 1}
    checks["kernel_threads_traced"] = any(re.search(rf"next_pid={v['pid']}\b", trace) for v in executed)
    if mode != "missing":
        checks["filesystem_mounted"] = bool(re.search(r"^/dev/vda /mnt/phase6 vfat rw", read("mounts.txt"), re.M))
        checks["nonce_read_from_filesystem"] = read("proof.txt") == nonce + "\n"
        checks["filesystem_unmounted"] = read("unmount.txt").strip() == "unmounted"
        checks["virtio_pci_device"] = "0x1af4" in read("pci.txt")
    return {"checks": checks, "passed": all(checks.values()), "timer_delta": timer_deltas,
            "context_switch_delta": context_delta, "executing_kernel_threads": executed,
            "workers": workers, "kernel": read("uname.txt").strip(), "clocksource": read("clocksource.txt").strip()}


def run_case(qemu, iso, disk, mode, nonce, cfg):
    run = new_run("real-os-" + mode)
    report = {"passed": False, "mode": mode, "software_origin": "official open-source Alpine ISO",
              "sony_execution_verified": False, "run_dir": str(run)}
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    listener.settimeout(15)
    args = ["-name", "PS5LAB Alpine real OS", "-machine", cfg["machine"], "-accel", "tcg,thread=multi",
            "-cpu", cfg["cpu"], "-m", str(cfg["memory_mib"]), "-smp", str(cfg["cpus"]),
            "-S", "-display", "none", "-monitor", "none", "-nic", "none", "-no-reboot", "-no-shutdown",
            "-boot", "order=d,strict=on", "-cdrom", str(iso),
            "-serial", f"tcp:127.0.0.1:{listener.getsockname()[1]}",
            "-d", "guest_errors,cpu_reset", "-D", "qemu-trace.log"]
    if mode != "missing":
        args += ["-drive", f"file={disk},format=raw,if=none,id=p6disk,cache=writeback",
                 "-device", "virtio-blk-pci,drive=p6disk,serial=PS5LAB-PHASE6,write-cache=on"]
    write_json(run / "inputs.json", {"config": cfg, "iso_sha256": sha256(iso),
               "script_sha256": sha256(ROOT / "guest/real-os/verify.sh"), "nonce": nonce,
               "disk_before_sha256": sha256(disk) if disk else None})
    shutil.copyfile(ROOT / "guest/real-os/verify.sh", run / "verify.sh")
    try:
        with QemuSession(qemu, run, args) as session:
            report["qemu_version"] = session.greeting
            report["pid"] = session.proc.pid
            try:
                with listener.accept()[0] as conn:
                    wire = SerialLog(conn, run / "serial.log", session,
                                     time.monotonic() + cfg["timeout_seconds"], cfg["log_limit_bytes"])
                    session.qmp("cont")
                    wire.receive_until(b"boot:")
                    wire.send(cfg["boot_command"].encode() + b"\r")
                    wire.receive_until(b"login:")
                    wire.send(b"root\r")
                    wire.receive_until(b"localhost:~#")
                    write_json(run / "qmp-booted.json", {"cpus": session.qmp("query-cpus-fast"),
                               "pci": session.qmp("query-pci"), "block": session.qmp("query-block"),
                               "registers": session.qmp("human-monitor-command", {"command-line": "info registers -a"}),
                               "memory": session.qmp("human-monitor-command", {"command-line": "info mtree"})})
                    wire.send(f"stty -echo; echo P6_READY_{nonce}\n".encode())
                    wire.receive_until(f"P6_READY_{nonce}".encode())
                    encoded = base64.encodebytes((run / "verify.sh").read_bytes().replace(b"\r\n", b"\n"))
                    wire.send(b"base64 -d > /tmp/phase6.sh <<'P6_SCRIPT'\n" + encoded + b"P6_SCRIPT\n")
                    write_json(run / "blockstats-before.json", session.qmp("query-blockstats"))
                    wire.send(f"sh /tmp/phase6.sh {mode} {nonce}\n".encode())
                    wire.receive_until(f"P6_COMPLETE_{nonce}".encode())
                    write_json(run / "blockstats-after.json", session.qmp("query-blockstats"))
                    wire.receive_until(b"reboot: Power down")
                    shutdown_deadline = time.monotonic() + 15
                    while session.qmp("query-status")["status"] != "shutdown":
                        if time.monotonic() > shutdown_deadline:
                            raise TimeoutError("Guest did not enter ACPI shutdown")
                        time.sleep(0.05)
                    report["guest_final_state"] = "shutdown"
                    session.qmp("quit")
                    report["guest_exit_code"] = session.proc.wait(timeout=30)
                    # Drain the process-owned QMP channel to preserve SHUTDOWN.
                    try:
                        while True:
                            session._qmp_read()
                    except (RuntimeError, OSError):
                        pass
                    report["shutdown_events"] = [v for v in session.events if v.get("event") == "SHUTDOWN"]
                    # Drain final guest console bytes (including Linux power-down).
                    try:
                        while True:
                            chunk = conn.recv(65536)
                            if not chunk:
                                break
                            wire.data.extend(chunk)
                            with wire.path.open("ab") as f:
                                f.write(chunk)
                    except (socket.timeout, ConnectionResetError):
                        pass
                    guest = unpack_evidence(bytes(wire.data), nonce, run)
                    report.update(validate_guest(guest, cfg, mode, nonce))
                    host_checks, block_deltas = validate_host_observations(run, mode)
                    report["checks"].update(host_checks)
                    report["block_io_delta"] = block_deltas
                    report["checks"]["iso_bootloader_executed"] = b"ISOLINUX 6.04" in wire.data and b"boot:" in wire.data
                    report["checks"]["clean_guest_shutdown"] = report["guest_exit_code"] == 0 and any(
                        e.get("data", {}).get("guest") is True and e["data"].get("reason") == "guest-shutdown"
                        for e in report["shutdown_events"]) and b"reboot: Power down" in wire.data
                    if mode == "missing":
                        report["checks"]["explicit_missing_disk"] = b"P6_EXPECTED_FAILURE missing-block-device" in wire.data
                    else:
                        files = read_fat_files(disk)
                        host_hash = hashlib.sha256(files["data.bin"]).hexdigest()
                        report["disk_data_sha256"] = host_hash
                        report["checks"]["host_disk_readback"] = (
                            files["proof.txt"] == (nonce + "\n").encode() and len(files["data.bin"]) == 1048576
                            and (guest / "data-sha256.txt").read_text().split()[0] == host_hash)
                        report["disk_after_sha256"] = sha256(disk)
                    report["passed"] = all(report["checks"].values())
            except Exception:
                if session.proc.poll() is None:
                    try:
                        write_json(run / "failure-cpu.json", {"status": session.qmp("query-status"),
                            "registers": session.qmp("human-monitor-command", {"command-line": "info registers -a"})})
                    except Exception:
                        pass
                raise
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
    finally:
        listener.close()
        write_json(run / "report.json", report)
    return report


def run_suite(qemu, iso):
    cfg = json.loads(CONFIG.read_text())
    qemu = qemu_path(qemu)
    work = new_run("real-os-suite")
    # Exclusive creation: never format an existing user image or physical disk.
    disk = work / "scratch.raw"
    with disk.open("xb") as output:
        output.truncate(cfg["disk_bytes"])
    nonce = secrets.token_hex(24)
    write_json(work / "environment.json", {"host": platform.platform(), "python": platform.python_version(),
        "source_commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "stable_main": subprocess.check_output(["git", "rev-parse", "main"], cwd=ROOT, text=True).strip(),
        "qemu_sha256": sha256(qemu), "iso_sha256": sha256(iso), "config": cfg,
        "sources": {str(p.relative_to(ROOT)): sha256(p) for p in
                    (CONFIG, ROOT / "ps5lab/real_os.py", ROOT / "guest/real-os/verify.sh", ROOT / "scripts/real-os.py")}})
    cases = []
    for mode in ("write", "read", "missing"):
        print(f"Booting official Alpine ISO: {mode}", flush=True)
        result = run_case(qemu, iso, disk if mode != "missing" else None, mode, nonce, cfg)
        cases.append(result)
        print(json.dumps({"case": mode, "passed": result["passed"], "run_dir": result["run_dir"],
                          "error": result.get("error"), "failed_checks": [k for k, v in result.get("checks", {}).items() if not v]}), flush=True)
        if not result["passed"]:
            break
    persistent = (len(cases) >= 2 and cases[0]["passed"] and cases[1]["passed"]
                  and bool(cases[0].get("disk_data_sha256"))
                  and cases[0]["disk_data_sha256"] == cases[1].get("disk_data_sha256"))
    report = {"passed": len(cases) == 3 and all(v["passed"] for v in cases) and persistent,
              "cross_boot_persistence_verified": persistent, "run_dir": str(work), "cases": cases,
              "ps5_compatibility_verified": False, "disk": str(disk)}
    write_json(work / "report.json", report)
    write_json(ROOT / "build/phase6-suite.json", report)
    return report
