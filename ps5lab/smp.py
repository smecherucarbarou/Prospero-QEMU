"""Two-vCPU architectural execution and INIT/TSC regression evidence."""
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

from .boot import validate_profile, validate_images
from .harness import ROOT, QemuSession, new_run, sha256, tool, write_json

BOX = 0x60000
ERRORS = {1: "ap-startup", 2: "per-cpu-isolation", 3: "ipi-target", 4: "missing-eoi",
          5: "ipi-order", 6: "unexpected-gp", 7: "acpi-discovery", 8: "tsc-lost-on-init"}


def build_smp(mode=0, check_tsc=True):
    profile = validate_profile(json.loads((ROOT / "configs/boot/lab-dmap.json").read_text()))
    output = ROOT / f"build/smp/mode-{mode}-tsc-{int(check_tsc)}"
    output.mkdir(parents=True, exist_ok=True)
    m = profile["memory"]
    constants = {k.upper(): int(v) for k, v in m.items()}
    constants.update(DMAP_PML4=(m["dmap_base"] >> 39) & 511, DMAP_PDPT=(m["dmap_base"] >> 30) & 511,
                     TEST_MODE=mode, CHECK_TSC_INIT=int(check_tsc), KERNEL_BYTES=0)
    commands = []
    nasm = tool("nasm", [])
    for source, name in (("guest/smp/ap-start.asm", "ap-start"), ("guest/smp/probe.asm", "kernel"),
                         ("guest/boot/loader.asm", "loader")):
        (output / "layout.inc").write_text("".join(f"{k} equ {v:#x}\n" for k, v in constants.items()))
        argv = [nasm, "-Werror", "-f", "bin", "-I", output.as_posix()+"/", "-I", (ROOT/"guest/smp").as_posix()+"/",
                str(ROOT/source), "-o", str(output/f"{name}.bin")]
        commands.append(argv)
        built = subprocess.run(argv, capture_output=True, timeout=30)
        with (output/"build.log").open("ab") as log:
            log.write(built.stdout+built.stderr)
        if built.returncode:
            write_json(output/"build-failure.json", {"commands": commands, "exit_code": built.returncode})
            raise RuntimeError(built.stderr.decode(errors="replace"))
        if name == "kernel":
            constants["KERNEL_BYTES"] = (output/"kernel.bin").stat().st_size
    images = {"contract": profile["contract"]}
    for name in ("kernel", "loader"):
        path = output/f"{name}.bin"
        images[name] = {"path": str(path), "bytes": path.stat().st_size, "sha256": sha256(path),
                        "provenance": "independently authored x86 SMP architectural probe"}
    write_json(output/"images.json", images)
    validate_images(profile, output/"images.json")
    write_json(output/"build.json", {"commands": commands, "mode": mode, "check_tsc_init": check_tsc,
        "source_sha256": {p: sha256(ROOT/p) for p in ("guest/smp/ap-start.asm", "guest/smp/probe.asm",
            "guest/smp/protocol.inc", "guest/boot/loader.asm", "ps5lab/smp.py")}})
    return output


def decode_snapshot(data):
    if len(data) != 0x3000 or data[:8] != b"P8SMP001":
        raise ValueError("Invalid SMP mailbox size/magic")
    names = ("state", "error", "stage", "mode", "bsp_id", "ap_id", "enabled_cpus", "ap_starts", "phase", "init_count")
    header = dict(zip(names, struct.unpack_from("<10I", data, 8)))
    if header["state"] not in (1, 2, 3) or header["error"] not in range(9):
        raise ValueError("Invalid SMP mailbox state")
    header.update(ap_entry=struct.unpack_from("<Q", data, 48)[0], round=struct.unpack_from("<I", data, 68)[0],
                  ap_ack=struct.unpack_from("<I", data, 76)[0], bsp_ack=struct.unpack_from("<I", data, 80)[0],
                  rsdp=struct.unpack_from("<Q", data, 96)[0], madt=struct.unpack_from("<Q", data, 104)[0],
                  failure_slot=struct.unpack_from("<I", data, 144)[0], failure_location=struct.unpack_from("<Q", data, 152)[0])
    cpus = []
    for i in range(2):
        offset = (i+1)*0x1000
        values = struct.unpack_from("<8I", data, offset)
        row = dict(zip(("role", "apic_id", "online", "gp_count", "ipi_count", "eoi_count", "gp_active", "flags"), values))
        for name, where in (("entry_rsp", 32), ("irq_rsp", 40), ("fs_base", 48), ("gs_base", 56), ("kernel_gs_base", 64),
                            ("tsc_before", 80), ("tsc_after", 88), ("tsc_msr_after", 96), ("tsc_initial", 104),
                            ("irq_fs", 128), ("irq_gs", 136), ("irq_kernel_gs", 144), ("gp_rip", 160),
                            ("fs_marker", 0x300), ("gs_marker", 0x308), ("kernel_gs_marker", 0x310)):
            row[name] = struct.unpack_from("<Q", data, offset+where)[0]
        for name, where in (("isr_seen", 112), ("isr_after", 116), ("cpuid_apic_id", 152), ("tpr", 156)):
            row[name] = struct.unpack_from("<I", data, offset+where)[0]
        cpus.append(row)
    return {"header": header, "cpus": cpus}


def verify_core(snapshot, ap_id=3):
    h, cpus = snapshot["header"], snapshot["cpus"]
    checks = {"core_checkpoint": h["state"] == 1 and h["stage"] == 4 and h["mode"] == 0,
              "acpi_two_enabled": h["enabled_cpus"] == 2 and h["bsp_id"] == 0 and h["ap_id"] == ap_id
              and bool(h["rsdp"]) and bool(h["madt"]),
              "init_sipi_ack": h["ap_starts"] == h["init_count"] == 1 and cpus[1]["online"] == 1,
              "ordered_exchange": h["round"] == h["ap_ack"] == h["bsp_ack"] == 4,
              "no_guest_error": h["error"] == 0}
    for i, row in enumerate(cpus):
        base = BOX+(i+1)*0x1000
        low, high = ((0x94000, 0x98000) if i == 0 else (0x70000, 0x78000))
        checks[f"cpu{i}_identity_stack"] = (row["role"] == i and row["online"] == 1 and row["apic_id"] == row["cpuid_apic_id"] == (0 if i == 0 else ap_id)
            and row["entry_rsp"] == high and low < row["irq_rsp"] < high and row["tpr"] == i*16)
        checks[f"cpu{i}_msr_isolation"] = (row["fs_base"] == base+0x300 and row["gs_base"] == base+0x308
            and row["kernel_gs_base"] == base+0x310 and row["fs_marker"] == 0xf500000000000000+i
            and row["gs_marker"] == (0x6500000000000004 if i == 0 else 0x6500000000000001)
            and row["kernel_gs_marker"] == 0x6b00000000000000+i)
        checks[f"cpu{i}_invalid_writes_preserved"] = row["gp_count"] == 3 and row["gp_active"] == 0 and bool(row["gp_rip"])
        checks[f"cpu{i}_ipi_context_eoi"] = (row["ipi_count"] == row["eoi_count"] == 4 and row["isr_after"] == 0
            and row["isr_seen"] & (1 << (18 if i == 0 else 17)) and row["flags"] == 3
            and row["irq_fs"] == base+0x300 and row["irq_gs"] == base+0x310 and row["irq_kernel_gs"] == base+0x308)
    return {"passed": all(checks.values()), "checks": {k: bool(v) for k, v in checks.items()}}


def tsc_snapshot_ok(snapshot):
    row = snapshot["cpus"][1]
    return (snapshot["header"]["ap_starts"] == 2
        and row["tsc_before"] <= row["tsc_after"] <= row["tsc_msr_after"]
        and row["tsc_after"] >> 32 == row["tsc_msr_after"] >> 32 == 0x12345678)


def verify_runtime_trace(report, snapshot, trace, ap_id, reset_done):
    """Corroborate the guest mailbox with actual QMP state and CPU/APIC logs."""
    cycles = 2 if reset_done else 1
    ids = [row["cpu-index"] for row in report["qmp_cpus"]]
    checks = {"qmp_two_cpus": sorted(ids) == [0, ap_id]}
    registers = report["core_registers"].replace("\r", "")
    blocks = {int(index): content for index, content in re.findall(r"CPU#(\d+)\n(.*?)(?=\nCPU#|\Z)", registers, re.S)}
    for role, cpu in enumerate((0, ap_id)):
        text = blocks.get(cpu, "")
        def number(pattern):
            match = re.search(pattern, text)
            return int(match[1], 16) if match else -1
        base = BOX+(role+1)*0x1000
        checks[f"qmp_cpu{role}_paging_bases"] = (number(r"CR0=([0-9a-f]+)") & 0x80000000 != 0
            and number(r"CR3=([0-9a-f]+)") == 0x80000 and number(r"CR4=([0-9a-f]+)") & 0x20 != 0
            and number(r"EFER=([0-9a-f]+)") & 0x400 != 0
            and number(r"\nFS =[0-9a-f]+ ([0-9a-f]+)") == base+0x300
            and number(r"\nGS =[0-9a-f]+ ([0-9a-f]+)") == base+0x308
            and number(r"RBP=([0-9a-f]+)") == base
            and number(r"R12=([0-9a-f]+)") == 0x1212121212121200 | base
            and number(r"R13=([0-9a-f]+)") == 0x1313131313131300 | base)
    rejections = re.findall(r"PS5LAB-MSR rejected-write index=0x([0-9a-f]+) value=0x([0-9a-f]+) "
        r"rip=0x([0-9a-f]+) cpu=(\d+) virtual-bits=(\d+) reason=noncanonical policy=gp", trace)
    for role, cpu in enumerate((0, ap_id)):
        rows = [(int(index, 16), int(value, 16), int(rip, 16), int(bits))
                for index, value, rip, actor, bits in rejections if int(actor) == cpu]
        expected = [(index, 0x800000000000, snapshot["cpus"][role]["gp_rip"], 48)
                    for index in (0xc0000100, 0xc0000101, 0xc0000102)]*cycles
        checks[f"cpu{role}_gp_trace"] = rows == expected
    frames = re.findall(r"v=0d e=([0-9a-f]+)[^\n]*IP=[0-9a-f]+:([0-9a-f]+)", trace)
    site = snapshot["cpus"][0]["gp_rip"]
    checks["gp_zero_frames"] = sum(int(error, 16) == 0 and int(rip, 16) == site for error, rip in frames) == 6*cycles
    checks["delivered_vectors"] = (trace.count("Servicing hardware INT=0x51") == 4*cycles
                                    and trace.count("Servicing hardware INT=0x52") == 4*cycles)
    destination = None
    routes = []
    for reg, value in re.findall(r"apic_register_write register 0x(31|30) = 0x([0-9a-f]+)", trace):
        value = int(value, 16)
        if reg == "31":
            destination = value >> 24
        elif value in (0x51, 0x52):
            routes.append((destination, value))
    checks["directed_ipi_order"] = routes == [(ap_id, 0x51), (0, 0x52)]*(4*cycles)
    return {"passed": all(checks.values()), "checks": {key: bool(value) for key, value in checks.items()},
            "routes": routes, "cycles": cycles}


def verify_negative(snapshot, trace, error):
    h = snapshot["header"]
    bsp, ap = snapshot["cpus"]
    checks = {"failure_label_recorded": 0xffffffff9e642a90 <= h["failure_location"] < 0xffffffff9e652a90}
    if error == 1:
        checks["no_startup_delivery_or_ack"] = (h["ap_starts"] == ap["online"] == 0 and h["init_count"] == 1
            and "apic_register_write register 0x30 = 0x4610" not in trace and h["failure_slot"] == 0x61000)
    elif error == 2:
        checks["shared_gs_storage_detected"] = (ap["gs_base"] == bsp["gs_base"] == 0x61308
            and ap["gs_marker"] != bsp["gs_marker"] and h["failure_slot"] == 0x62000)
    elif error == 3:
        checks["request_on_wrong_cpu"] = (h["failure_slot"] == 0x61000 and ap["online"] == 1
            and trace.count("Servicing hardware INT=0x51") == 1 and "Servicing hardware INT=0x52" not in trace
            and bsp["ipi_count"] == ap["ipi_count"] == 0)
    elif error == 4:
        checks["isr_remains_without_eoi"] = (h["failure_slot"] == 0x62000 and ap["isr_after"] & 0x20000 != 0
            and ap["eoi_count"] == 0 and "Servicing hardware INT=0x52" not in trace)
    else:
        return {"passed": False, "checks": {"known_control": False}}
    return {"passed": all(checks.values()), "checks": {key: bool(value) for key, value in checks.items()}}


def run_smp(qemu, mode=0, check_tsc=True, expected_error=0, thread="multi", ap_id=3, label="", reset_once=False):
    output = build_smp(mode, check_tsc)
    run = new_run("smp-"+(label or f"mode-{mode}"))
    for name in ("kernel.bin", "loader.bin", "ap-start.bin", "images.json", "build.json", "layout.inc"):
        shutil.copyfile(output/name, run/name)
    flags = "x-ps5lab-strict-msr=on,x-ps5lab-tsc-msr=on"
    argv = ["-machine", "pc-i440fx-11.0", "-accel", f"tcg,thread={thread}", "-cpu", "EPYC,"+flags,
        "-smp", "1,maxcpus=4,sockets=4,cores=1,threads=1", "-device", f"EPYC-x86_64-cpu,apic-id={ap_id},"+flags,
        "-m", "768", "-nodefaults", "-nic", "none", "-display", "none", "-monitor", "none",
        "-kernel", str(run/"loader.bin"), "-initrd", str(run/"kernel.bin"), "-S",
        "-chardev", "file,id=debug,path=debugcon.log", "-device", "isa-debugcon,iobase=0x402,chardev=debug",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-d", "int,cpu_reset,guest_errors,unimp", "-D", "qemu-trace.log",
        "-trace", "enable=apic_register_write", "-trace", "enable=apic_deliver_irq"]
    if not reset_once:
        argv += ["-no-reboot"]
    report = {"passed": False, "software_origin": "synthetic", "sony_execution_verified": False,
              "mode": mode, "check_tsc_init": check_tsc, "expected_error": expected_error, "run_dir": str(run)}
    try:
        with QemuSession(str(Path(qemu).resolve(strict=True)), run, argv, qtest=True) as session:
            report["qemu_version"] = session.greeting
            report["qmp_cpus"] = session.qmp("query-cpus-fast")
            session.qmp("cont")
            deadline = time.monotonic()+15
            core_done = False
            reset_done = False
            console_start = 0
            while True:
                console = (run/"debugcon.log").read_text(errors="replace") if (run/"debugcon.log").exists() else ""
                debug = console[console_start:]
                if "SMP:CORE" in debug and not core_done:
                    session.qmp("stop")
                    data = bytes.fromhex(session.qtest(f"read {BOX:#x} 0x3000").removeprefix("0x"))
                    snapshot = decode_snapshot(data)
                    core_snapshot = snapshot
                    write_json(run/("core-after-reset.json" if reset_done else "core-snapshot.json"), snapshot)
                    report["core"] = verify_core(snapshot, ap_id)
                    report["core_registers"] = session.qmp("human-monitor-command", {"command-line": "info registers -a"})
                    guards = [session.qtest(f"readq {addr:#x}") for addr in (0x94000, 0x70000)]
                    report["stack_guards"] = [int(value, 0) for value in guards]
                    report["guards_preserved"] = report["stack_guards"] == [0xb5b5b5b5b5b5b5b5, 0xa5a5a5a5a5a5a5a5]
                    session.qtest(f"writel {BOX+0xf0:#x} 1")
                    session.qmp("cont")
                    core_done = True
                if "SMP:PASS" in debug and reset_once and not reset_done:
                    session.qmp("stop")
                    data = bytes.fromhex(session.qtest(f"read {BOX:#x} 0x3000").removeprefix("0x"))
                    report["before_system_reset"] = decode_snapshot(data)
                    report["core_before_system_reset"] = report["core"]
                    console_start = len((run/"debugcon.log").read_text(errors="replace"))
                    session.qmp("system_reset")
                    session.qmp("cont")
                    reset_done, core_done = True, False
                    deadline = time.monotonic()+15
                    continue
                if "SMP:PASS" in debug or "SMP:FAIL" in debug:
                    break
                if session.proc.poll() is not None or time.monotonic() > deadline:
                    raise TimeoutError("SMP did not reach an explicit outcome")
                if (run/"qemu-trace.log").exists() and (run/"qemu-trace.log").stat().st_size > 32*1024*1024:
                    raise RuntimeError("SMP trace bound exceeded")
                time.sleep(.01)
            session.qmp("stop")
            raw = bytes.fromhex(session.qtest(f"read {BOX:#x} 0x3000").removeprefix("0x"))
            final = decode_snapshot(raw)
            report["final"] = final
            report["final_registers"] = session.qmp("human-monitor-command", {"command-line": "info registers -a"})
            report["lapic"] = []
            for cpu in (row["cpu-index"] for row in report["qmp_cpus"]):
                session.qmp("human-monitor-command", {"command-line": f"cpu {cpu}"})
                report["lapic"].append({"cpu_index": cpu, "state": session.qmp("human-monitor-command", {"command-line": "info lapic"})})
            session.qtest(f"writel {BOX+0xf4:#x} 1")
            session.qmp("cont")
            report["exit_code"] = session.proc.wait(timeout=5)
        h, cpus = final["header"], final["cpus"]
        report["error_name"] = ERRORS.get(h["error"])
        report["tsc_preserved_on_init"] = check_tsc and tsc_snapshot_ok(final)
        report["system_reset_verified"] = (reset_done and report["core_before_system_reset"]["passed"]
            and report["before_system_reset"]["header"]["state"] == 2
            and tsc_snapshot_ok(report["before_system_reset"])
            and all(row["tsc_initial"] >> 32 < 0x1000 for row in cpus))
        if expected_error:
            report["passed"] = h["state"] == 3 and h["error"] == expected_error and report["exit_code"] == 35 and "SMP:FAIL" in debug
            if expected_error in (1, 2, 3, 4):
                report["negative_control_evidence"] = verify_negative(final,
                    (run/"qemu-trace.log").read_text(errors="replace"), expected_error)
                report["passed"] = report["passed"] and report["negative_control_evidence"]["passed"]
        else:
            report["independent_trace_checks"] = verify_runtime_trace(report, core_snapshot,
                (run/"qemu-trace.log").read_text(errors="replace"), ap_id, reset_done)
            report["passed"] = (h["state"] == 2 and h["error"] == 0 and report["exit_code"] == 33 and report.get("core", {}).get("passed")
                and report["guards_preserved"] and (not check_tsc or report["tsc_preserved_on_init"])
                and report["independent_trace_checks"]["passed"])
            if reset_once:
                report["passed"] = report["passed"] and report["system_reset_verified"]
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
    write_json(run/"report.json", report)
    return report
