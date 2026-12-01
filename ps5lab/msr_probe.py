"""Independently executed CPU tests, with a paused guest mailbox readback."""
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from .boot import validate_profile, validate_images
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json

BOX = 0x90200


def build_probe(bits=48):
    profile = validate_profile(json.loads((ROOT / "configs/boot/lab-dmap.json").read_text()))
    output = ROOT / f"build/phase7-msr/{bits}"
    output.mkdir(parents=True, exist_ok=True)
    m = profile["memory"]
    constants = {name.upper(): int(value) for name, value in m.items()}
    constants.update(DMAP_PML4=(m["dmap_base"] >> 39) & 511, DMAP_PDPT=(m["dmap_base"] >> 30) & 511,
                     TEST_BITS=bits, KERNEL_BYTES=0)
    commands = []
    for source, role in (("msr-probe.asm", "kernel"), ("loader.asm", "loader")):
        (output / "layout.inc").write_text("".join(f"{k} equ {v:#x}\n" for k, v in constants.items()))
        argv = [tool("nasm", []), "-Werror", "-f", "bin", "-I", output.as_posix()+"/",
                str(ROOT / "guest/boot" / source), "-o", str(output / f"{role}.bin")]
        subprocess.run(argv, check=True, timeout=30)
        commands.append(argv)
        if role == "kernel":
            constants["KERNEL_BYTES"] = (output / "kernel.bin").stat().st_size
    images = {"contract": profile["contract"]}
    for role in ("kernel", "loader"):
        path = output / f"{role}.bin"
        images[role] = {"path": str(path), "sha256": sha256(path), "bytes": path.stat().st_size,
                        "provenance": "independent architectural MSR guest, built from source"}
    write_json(output / "images.json", images)
    validate_images(profile, output / "images.json")
    write_json(output / "build.json", {"commands": commands, "source_sha256": {
        p: sha256(ROOT / p) for p in ("guest/boot/msr-probe.asm", "guest/boot/loader.asm", "ps5lab/msr_probe.py")}})
    return output


def decode_mailbox(data):
    if len(data) != 0x408 or data[:8] != b"P7MSR001":
        raise ValueError("Bad architectural-probe mailbox")
    state, checks, gp, current, bits, count = struct.unpack_from("<6I", data, 8)
    if bits not in (48, 57) or count > 18 or state not in (1, 2):
        raise ValueError("Invalid architectural-probe bounds")
    records = []
    for i in range(count):
        index, expected, requested, observed, error, seen, rip = struct.unpack_from("<IIQQIIQ", data, 32 + i*40)
        records.append({"index": index, "expected_gp": expected, "requested": requested, "observed": observed,
                        "gp_error": error, "gp_seen": seen, "fault_rip": rip})
    return {"state": state, "checks": checks, "gp_count": gp, "current_msr": current, "bits": bits,
            "records": records, "memory_swapgs_flags": struct.unpack_from("<I", data, 0x400)[0]}


def validate_mailbox(box):
    bits = box["bits"]
    values = [0, (1 << (bits-1))-1, (1 << 64)-(1 << (bits-1)), (1 << 64)-1,
              1 << (bits-1), (1 << 64)-(1 << (bits-1))-1]
    records = box["records"]
    if box["state"] != 1 or box["checks"] != 18 or box["gp_count"] != 6 or len(records) != 18 or box["memory_swapgs_flags"] != 15:
        return False
    for i, record in enumerate(records):
        invalid = i % 6 >= 4
        if (record["index"] != 0xc0000100 + i//6 or record["requested"] != values[i % 6]
                or record["expected_gp"] != int(invalid) or record["gp_seen"] != int(invalid)
                or record["observed"] != (values[3] if invalid else values[i % 6])
                or record["gp_error"] != 0 or bool(record["fault_rip"]) != invalid):
            return False
    return True


def run_probe(qemu, model="EPYC", strict=True, bits=48, expected_success=True):
    output = build_probe(bits)
    run = new_run("msr-canonical-" + model.split(",")[0] + ("-strict" if strict else "-legacy"))
    for name in ("loader.bin", "kernel.bin", "images.json", "build.json", "layout.inc"):
        shutil.copyfile(output / name, run / name)
    cpu = model + f",x-ps5lab-strict-msr={'on' if strict else 'off'}"
    argv = ["-machine", "pc-i440fx-11.0", "-accel", "tcg,thread=single", "-cpu", cpu,
            "-m", "768", "-smp", "1", "-nodefaults", "-nic", "none", "-display", "none", "-monitor", "none",
            "-kernel", str(run / "loader.bin"), "-initrd", str(run / "kernel.bin"),
            "-chardev", "file,id=debug,path=debugcon.log", "-device", "isa-debugcon,iobase=0x402,chardev=debug",
            "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-d", "int,cpu_reset,guest_errors,unimp", "-D", "qemu-trace.log",
            "-icount", "shift=0,align=off,sleep=off", "-no-reboot", "-S"]
    report = {"passed": False, "expected_success": expected_success, "strict": strict, "model": model,
              "software_origin": "synthetic", "sony_execution_verified": False, "run_dir": str(run)}
    try:
        with QemuSession(str(Path(qemu).resolve(strict=True)), run, argv, qtest=True) as session:
            session.qmp("cont")
            deadline = time.monotonic() + 15
            while True:
                debug = (run / "debugcon.log").read_text(errors="replace") if (run / "debugcon.log").exists() else ""
                if "MSR:PASS" in debug or "MSR:FAIL" in debug:
                    break
                if time.monotonic() > deadline or session.proc.poll() is not None:
                    raise TimeoutError("MSR probe did not complete; see CPU trace")
                if (run / "qemu-trace.log").stat().st_size > 16*1024*1024:
                    raise RuntimeError("MSR probe trace bound")
                time.sleep(.01)
            session.qmp("stop")
            data = bytes.fromhex(session.qtest(f"read {BOX:#x} 0x408").removeprefix("0x"))
            (run / "mailbox.bin").write_bytes(data)
            box = decode_mailbox(data)
            report["mailbox"] = box
            report["registers"] = session.qmp("human-monitor-command", {"command-line": "info registers"})
            session.qtest(f"writel {BOX+0x404:#x} 1")
            session.qmp("cont")
            report["exit_code"] = session.proc.wait(timeout=5)
        valid = validate_mailbox(box)
        trace = (run / "qemu-trace.log").read_text(errors="replace")
        diagnostics = re.findall(r"PS5LAB-MSR rejected-write index=0x([0-9a-f]+) value=0x([0-9a-f]+) "
                                 r"rip=0x([0-9a-f]+) cpu=(\d+) virtual-bits=(\d+) reason=noncanonical policy=gp", trace)
        expected = [(r["index"], r["requested"], r["fault_rip"], 0, bits) for r in box["records"] if r["gp_seen"]]
        observed = [tuple(int(n, 16 if i < 3 else 10) for i, n in enumerate(row)) for row in diagnostics]
        frames = [(int(error, 16), int(rip, 16)) for error, rip in re.findall(
            r"v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)", trace)]
        report["rejected_write_diagnostics"] = len(diagnostics)
        report["diagnostics_match_mailbox"] = observed == expected
        report["gp_zero_frames_match"] = len([row for row in frames if row == (0, expected[0][2])]) == 6 if expected else False
        report["architecture_verified"] = (valid and report["exit_code"] == 33 and "MSR:PASS" in debug
            and report["diagnostics_match_mailbox"] and report["gp_zero_frames_match"])
        report["explicit_legacy_failure"] = (box["state"] == 2 and len(box["records"]) == 5 and box["gp_count"] == 0
            and box["records"][-1]["requested"] == box["records"][-1]["observed"]
            and report["exit_code"] == 35 and "MSR:FAIL" in debug)
        report["passed"] = report["architecture_verified"] if expected_success else report["explicit_legacy_failure"]
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
    write_json(run / "report.json", report)
    return report
