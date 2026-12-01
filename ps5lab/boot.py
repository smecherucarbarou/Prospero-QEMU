"""Experimental, manifest-bound boot research; no automatic console downloads.

The laboratory handoff is a documented test ABI, not a substitute Sony loader.
Reference-profile memory fields describe expected external-loader behavior;
the harness never rewrites an external image to force those mappings.
"""
import copy
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time
from .harness import ROOT, QemuSession, new_run, qemu_path, sha256, tool, write_json
from .trace import analyze_trace

REQUIRED = ["BOOT:loader32", "BOOT:module-relocated", "BOOT:page-tables-ready",
            "BOOT:kernel-entry64", "BOOT:handoff-validated", "BOOT:gsbase-alias-ok",
            "BOOT:tsc-msr-coherent", "BOOT:dmap-mmio-ok", "BOOT:PASS synthetic-only"]


class BootInputError(ValueError): pass


def number(value):
    if type(value) not in (int, str): raise BootInputError("Expected an integer or hexadecimal string")
    return int(value, 0) if isinstance(value, str) else int(value)


def canonical(value):
    return 0 <= value < 2**64 and (value >> 47 in (0, 0x1FFFF))


def validate_profile(profile):
    p = copy.deepcopy(profile)
    if p.get("contract") not in ("ps5lab-handoff-v1", "reference-1360-trampoline"):
        raise BootInputError("Unknown loader contract")
    if p.get("software_origin") not in ("synthetic", "user-supplied"):
        raise BootInputError("Image origin must be explicit")
    cpu, memory = p["cpu"], p["memory"]
    if not re.fullmatch(r"[A-Za-z0-9_-]+", cpu["model"]) or type(cpu["count"]) is not int or not 1 <= cpu["count"] <= 8:
        raise BootInputError("Invalid CPU model/count")
    if any(type(cpu[key]) is not bool for key in ("strict_msr", "tsc_msr")):
        raise BootInputError("CPU compatibility flags must be booleans")
    if type(p["deterministic"]) is not bool or p["deterministic"] and cpu["count"] != 1:
        raise BootInputError("Deterministic mode requires one vCPU")
    for key in ("ram_mib", "loader_phys", "kernel_phys", "kernel_va", "kernel_entry",
                "dmap_base", "dmap_gib", "tables_phys", "info_phys", "stack_top"):
        memory[key] = number(memory[key])
    if not 64 <= memory["ram_mib"] <= 3072 or not 1 <= memory["dmap_gib"] <= 4:
        raise BootInputError("RAM/DMAP outside supported research bounds")
    base = memory["dmap_base"]
    if not canonical(base) or base & ((1 << 30) - 1) or ((base >> 39) & 511) in (0, 511):
        raise BootInputError("DMAP must be canonical, GiB-aligned and use a distinct PML4 slot")
    if ((base >> 30) & 511) + memory["dmap_gib"] > 512:
        raise BootInputError("DMAP crosses its allocated PDPT")
    if memory["kernel_va"] != 0xFFFFFFFF80000000 + memory["kernel_phys"]:
        raise BootInputError("Laboratory KVA mapping requires KVA_BASE + kernel_phys")
    if not memory["kernel_va"] <= memory["kernel_entry"] < memory["kernel_va"] + 64 * 1024 * 1024:
        raise BootInputError("Entry outside bounded kernel window")
    ranges = [(memory["tables_phys"], 0xB000, "tables+IDT+4K-alias"),
              (memory["info_phys"], 0x1000, "handoff"),
              (memory["stack_top"] - 0x4000, 0x4000, "stack")]
    for start, size, name in ranges:
        if start < 0x10000 or start & 4095 or start + size > 0x9F000:
            raise BootInputError(f"Unsafe bootstrap range: {name}")
    for i, (start, size, name) in enumerate(ranges):
        for other, length, other_name in ranges[i + 1:]:
            if start < other + length and other < start + size:
                raise BootInputError(f"Overlapping {name}/{other_name}")
    if memory["loader_phys"] != 0x100000 or not 0x200000 <= memory["kernel_phys"] < 0x40000000:
        raise BootInputError("Loader/kernel physical addresses outside supported bootstrap window")
    if type(memory["uart_readonly"]) is not bool or type(p["devices"]["titania"]) is not bool:
        raise BootInputError("Device/mapping flags must be booleans")
    if not 1 <= p["limits"]["timeout_s"] <= 120 or not 1 <= p["limits"]["trace_mib"] <= 64:
        raise BootInputError("Invalid execution bounds")
    if type(p["workload"]["fault_op"]) is not int or p["workload"]["fault_op"] not in range(8):
        raise BootInputError("Unknown synthetic fault operation")
    if p["expect"]["outcome"] not in ("completed", "fault", "failure", "timeout", "observe"):
        raise BootInputError("Unknown expected outcome")
    markers=p["expect"].get("milestones",[])
    if not isinstance(markers,list) or any(not isinstance(marker,str) or not marker.startswith("BOOT:") for marker in markers):
        raise BootInputError("Expected milestones must be an explicit BOOT marker list")
    return p


def inspect_image(path):
    path = Path(path).resolve(strict=True)
    size = path.stat().st_size
    with path.open("rb") as stream: header = stream.read(8192)
    result = {"path": str(path), "bytes": size, "sha256": sha256(path), "kind": "raw-unknown", "load_segments": []}
    if header[:4] in (b"SLB2", b"SCE\0", bytes.fromhex("5414f5ee")):
        result["kind"] = "protected-container"
        return result
    if header.startswith((b"\x1f\x8b", b"PK\x03\x04", b"\xfd7zXZ\x00")):
        result["kind"] = "compressed-container"
        return result
    if header.startswith(b"\x7fELF"):
        if len(header) < 52 or header[4] not in (1, 2) or header[5] != 1 or header[6] != 1:
            raise BootInputError("Unsupported/truncated ELF identification")
        bits = 32 if header[4] == 1 else 64
        length = 52 if bits == 32 else 64
        if len(header) < length: raise BootInputError("Truncated ELF header")
        values = struct.unpack_from("<HHIIIIIHHHHHH" if bits == 32 else "<HHIQQQIHHHHHH", header, 16)
        etype, machine, version, entry, phoff, _, _, ehsize, phsize, phcount, *_ = values
        expected = 32 if bits == 32 else 56
        if etype not in (2, 3) or machine != (3 if bits == 32 else 62) or version != 1 or ehsize != length:
            raise BootInputError("ELF class/machine/header mismatch")
        if not 1 <= phcount <= 128 or phsize != expected or phoff > size or phsize * phcount > size - phoff:
            raise BootInputError("ELF program table out of bounds")
        with path.open("rb") as stream:
            stream.seek(phoff); table = stream.read(phcount * phsize)
        for index in range(phcount):
            fields = struct.unpack_from("<8I" if bits == 32 else "<II6Q", table, index * phsize)
            if bits == 32: typ, offset, va, pa, filesz, memsz, flags, align = fields
            else: typ, flags, offset, va, pa, filesz, memsz, align = fields
            if typ != 1: continue
            if filesz > memsz or offset > size or filesz > size - offset or pa + memsz > 2**64:
                raise BootInputError("ELF load segment out of bounds")
            if align not in (0, 1) and (align & (align - 1) or (va - offset) % align):
                raise BootInputError("Invalid ELF segment alignment")
            result["load_segments"].append({"offset": offset, "va": va, "pa": pa,
                "file_bytes": filesz, "memory_bytes": memsz, "flags": flags})
        if not result["load_segments"]: raise BootInputError("ELF has no loadable segment")
        if not any(s["flags"] & 1 and s["va"] <= entry < s["va"] + s["memory_bytes"] for s in result["load_segments"]):
            raise BootInputError("ELF entry outside executable segment")
        result.update(kind=f"elf{bits}", entry=entry)
    for offset in range(0, len(header) - 11, 4):
        magic, flags, checksum = struct.unpack_from("<III", header, offset)
        if magic != 0x1BADB002 or (magic + flags + checksum) & 0xFFFFFFFF: continue
        mb = {"offset": offset, "flags": flags}
        if flags & 0x10000:
            if offset + 32 > len(header): raise BootInputError("Truncated Multiboot address fields")
            address, load, end, bss, entry = struct.unpack_from("<5I", header, offset + 12)
            start = load + offset - address
            if start != 0 or end - load != size or bss < end or not load <= entry < end:
                raise BootInputError("Inconsistent flat Multiboot load bounds")
            mb.update(load=load, end=end, bss_end=bss, entry=entry)
            if result["kind"] == "raw-unknown": result["kind"] = "multiboot-flat"
        result["multiboot"] = mb
        break
    return result


def validate_images(profile, manifest_path):
    manifest_path = Path(manifest_path).resolve(strict=True)
    manifest = json.loads(manifest_path.read_text(encoding="utf-8-sig"))
    if manifest.get("contract") != profile["contract"]: raise BootInputError("Loader contract mismatch")
    images = {}
    for role in ("loader", "kernel"):
        item = manifest[role]
        if not re.fullmatch(r"[0-9a-f]{64}", item.get("sha256", "")) or not item.get("provenance"):
            raise BootInputError("Image requires exact SHA-256 and declared provenance")
        path = Path(item["path"])
        if not path.is_absolute(): path = manifest_path.parent / path
        image = inspect_image(path)
        if image["kind"] == "protected-container": raise BootInputError("PUP/SELF container is not a decrypted kernel or loader")
        if image["kind"] == "compressed-container": raise BootInputError("Compressed archive is not a raw boot image")
        if image["sha256"] != item["sha256"] or image["bytes"] != item["bytes"]:
            raise BootInputError(f"Image integrity mismatch: {role}")
        if not 0 < image["bytes"] <= 256 * 1024 * 1024: raise BootInputError("Image exceeds bounded input size")
        images[role] = image
    loader, kernel = images["loader"], images["kernel"]
    if loader["kind"] not in ("elf32", "multiboot-flat") or "multiboot" not in loader:
        raise BootInputError("Loader must be a reviewed Multiboot ELF32 or bounded flat image")
    if kernel["kind"] != "raw-unknown":
        raise BootInputError("These loader contracts require a raw payload; ELF/container loading needs a different contract")
    m = profile["memory"]
    for segment in loader["load_segments"]:
        if segment["pa"] < m["loader_phys"] or segment["pa"] + segment["memory_bytes"] > m["kernel_phys"]:
            raise BootInputError("ELF loader overlaps bootstrap/kernel ranges")
    if m["kernel_phys"] + kernel["bytes"] > m["ram_mib"] * 1024 * 1024:
        raise BootInputError("Relocated kernel extends beyond guest RAM")
    if m["kernel_phys"] + kernel["bytes"] > 0x40000000:
        raise BootInputError("Relocated kernel extends beyond initial KVA mapping")
    if not m["kernel_va"] <= m["kernel_entry"] < m["kernel_va"] + kernel["bytes"]:
        raise BootInputError("Kernel entry outside supplied image")
    if profile["contract"] == "reference-1360-trampoline" and kernel["bytes"] != 65224704:
        raise BootInputError("Reference contract requires audited raw kernel size; no PUP substitution")
    if profile["contract"] == "ps5lab-handoff-v1":
        if loader["kind"] != "multiboot-flat" or loader["multiboot"]["load"] != m["loader_phys"]:
            raise BootInputError("Laboratory loader physical load mismatch")
        if loader["multiboot"]["bss_end"] > m["kernel_phys"]:
            raise BootInputError("Loader overlaps relocated payload")
    return images


def build_synthetic(profile, output):
    p = validate_profile(profile)
    if p["contract"] != "ps5lab-handoff-v1" or p["software_origin"] != "synthetic":
        raise BootInputError("Synthetic builder only implements its explicitly named lab ABI")
    output = Path(output).resolve(); output.mkdir(parents=True, exist_ok=True)
    m = p["memory"]
    constants = {k.upper(): v for k, v in m.items()}
    constants.update(DMAP_PML4=(m["dmap_base"] >> 39) & 511, DMAP_PDPT=(m["dmap_base"] >> 30) & 511,
                     FAULT_OP=p["workload"]["fault_op"], KERNEL_BYTES=0)
    def include():
        (output / "layout.inc").write_text("".join(f"{name} equ {int(value):#x}\n" for name, value in constants.items()))
    include()
    nasm = tool("nasm", [])
    common = [nasm, "-Werror", "-f", "bin", "-I", output.as_posix() + "/"]
    subprocess.run([*common, str(ROOT / "guest/boot/kernel-probe.asm"), "-o", str(output / "kernel.bin")], check=True)
    constants["KERNEL_BYTES"] = (output / "kernel.bin").stat().st_size
    include()
    subprocess.run([*common, str(ROOT / "guest/boot/loader.asm"), "-o", str(output / "loader.bin")], check=True)
    manifest = {"contract": p["contract"], "loader": {}, "kernel": {}}
    for role in ("loader", "kernel"):
        path = output / f"{role}.bin"
        manifest[role] = {"path": path.name, "bytes": path.stat().st_size,
                          "sha256": sha256(path), "provenance": "built from ps5lab authored synthetic source"}
    write_json(output / "images.json", manifest)
    write_json(output / "profile.json", p)
    validate_images(p, output / "images.json")
    return output / "images.json"


def analyze_boot(debug, trace, exit_code, stop_reason, stderr=""):
    faults = []
    for match in re.finditer(r"BOOT:FAULT vector=([0-9a-f]+) error=([0-9a-f]+) rip=([0-9a-f]+) cr2=([0-9a-f]+) (?:msr|rcx)=([0-9a-f]+)", debug):
        faults.append(dict(zip(("vector", "error", "rip", "cr2", "rcx"), (int(x, 16) for x in match.groups()))))
    msrs = [{"operation": op, "index": int(index, 16), "policy": policy} for op, index, policy in
            re.findall(r"PS5LAB-MSR (read|write) index=0x([0-9a-f]+) policy=(gp|zero|ignore)", trace)]
    # If a failure precedes our payload IDT, keep QEMU's first architectural frame.
    qemu_fault = None
    for match in re.finditer(r"v=([0-9a-f]{2}) e=([0-9a-f]+)[^\n]*IP=([0-9a-f]+):([0-9a-f]+)", trace):
        if int(match[1], 16) >= 32: continue
        tail = trace[match.end():match.end() + 1800]
        cr2 = re.search(r"CR2=([0-9a-f]+)", tail)
        qemu_fault = {"vector": int(match[1], 16), "error": int(match[2], 16),
                      "rip": int(match[4], 16), "cr2": int(cr2[1], 16) if cr2 else None}
        qemu_fault["registers"] = {name.lower(): int(value, 16) for name, value in
            re.findall(r"\b(RAX|RBX|RCX|RDX|RSI|RDI|RBP|RSP)=([0-9a-f]+)", tail)}
        gs = re.search(r"(?m)^GS =[0-9a-f]+ ([0-9a-f]+)", tail)
        if gs: qemu_fault["gs_base"] = int(gs[1], 16)
        break
    milestones = [line for line in debug.splitlines() if line.startswith("BOOT:") and not line.startswith("BOOT:FAULT")]
    first = faults[0] if faults else qemu_fault
    fatal = [line for line in stderr.splitlines() if any(term in line.lower() for term in ("bad icount read", "assertion", "fatal error", "aborted"))]
    reason = "cpu-fault" if first else "triple-fault" if "Triple fault" in trace else "qemu-fatal" if fatal else stop_reason or (
        "guest-failure" if "BOOT:FAIL" in debug else "completed" if exit_code == 33 else "guest-exit")
    normalized = {"reason": reason, "first_fault": first, "last_milestone": milestones[-1] if milestones else None,
                  "unhandled_msrs": msrs, "exit_code": exit_code}
    fingerprint = hashlib.sha256(json.dumps(normalized, sort_keys=True).encode()).hexdigest()
    mmio = [line[line.index("ps5lab_titania_"):] for line in trace.splitlines() if "ps5lab_titania_" in line]
    return {**normalized, "fingerprint": fingerprint, "milestones": milestones, "guest_fault_records": faults,
            "emulator_fatal_lines": fatal,
            "qemu_first_fault": qemu_fault, "mmio_event_count": len(mmio), "mmio_events_first_128": mmio[:128],
            "diagnostics": analyze_trace(trace)}


def run_boot(profile, manifest, qemu=None):
    p = validate_profile(profile)
    images = validate_images(p, manifest)  # Reject before a QEMU child exists.
    if qemu is None:
        qemu = next((path for path in (ROOT / "build/qemu/qemu-system-x86_64.exe",
                                      ROOT / "build/qemu/qemu-system-x86_64") if path.is_file()), None)
        if qemu is None: raise BootInputError("Build the experimental QEMU or pass --qemu explicitly")
    qemu = qemu_path(qemu)
    run = new_run("boot-" + re.sub(r"[^A-Za-z0-9_-]", "_", p["name"]))
    snapshots = {}
    for role, image in images.items():
        path = run / f"{role}.bin"
        shutil.copyfile(image["path"], path)
        if sha256(path) != image["sha256"]:
            raise BootInputError("Input changed between verification and the private launch snapshot")
        snapshots[role] = str(path)
    cpu = p["cpu"]
    cpu_arg = cpu["model"] + f",x-ps5lab-tsc-msr={'on' if cpu['tsc_msr'] else 'off'},x-ps5lab-strict-msr={'on' if cpu['strict_msr'] else 'off'}"
    argv = ["-machine", "pc-i440fx-11.0", "-accel", "tcg,thread=single", "-cpu", cpu_arg,
            "-smp", str(cpu["count"]), "-m", str(p["memory"]["ram_mib"]), "-nodefaults", "-nic", "none",
            "-display", "none", "-monitor", "none", "-serial", "file:serial.log",
            "-chardev", "file,id=dbg,path=debugcon.log", "-device", "isa-debugcon,iobase=0x402,chardev=dbg",
            "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-kernel", snapshots["loader"],
            "-initrd", snapshots["kernel"], "-d", "int,cpu_reset,guest_errors,unimp", "-D", "qemu-trace.log",
            "-trace", "enable=ps5lab_titania_*", "-no-reboot", "-S"]
    if p["deterministic"]: argv += ["-icount", "shift=0,align=off,sleep=off"]
    if p["devices"]["titania"]:
        argv += ["-chardev", "file,id=tx,path=titania.log", "-device", "ps5-titania-uart,chardev=tx"]
    write_json(run / "profile.json", p); write_json(run / "images.json", images)
    report = {"software_origin": p["software_origin"], "sony_execution_verified": False,
              "expectation_met": False, "guest_completed": False}
    start, stop_reason, exit_code = time.monotonic(), None, None
    try:
        with QemuSession(qemu, run, argv) as session:
            report["qemu_version"] = session.greeting
            report["cpus"] = session.qmp("query-cpus-fast")
            report["mtree"] = session.qmp("human-monitor-command", {"command-line": "info mtree"})
            session.qmp("cont")
            while session.proc.poll() is None:
                if time.monotonic() - start > p["limits"]["timeout_s"]:
                    stop_reason = "timeout"; break
                trace_path = run / "qemu-trace.log"
                if trace_path.exists() and trace_path.stat().st_size > p["limits"]["trace_mib"] * 1024 * 1024:
                    stop_reason = "trace-limit"; break
                time.sleep(0.01)
            exit_code = session.proc.poll()
            if exit_code is None:
                session.qmp("stop")
                report["registers"] = session.qmp("human-monitor-command", {"command-line": "info registers"})
                report["last_status"] = session.qmp("query-status")
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"; stop_reason = "harness-error"
    def read(name):
        path = run / name
        return path.read_text(errors="replace") if path.exists() else ""
    debug, trace = read("debugcon.log"), read("qemu-trace.log")
    analysis = analyze_boot(debug, trace, exit_code, stop_reason, read("stderr.log"))
    report.update(analysis)
    reference_markers = ("PS5-TRAMPOLINE:", "SIE CONFIDENTIAL", "Memory mode:", "Device configuration finished.",
                         "Timecounters tick", "kthread_add", "kproc_create fail", "SceSwapper has nonsleeping lock")
    report["reference_printed_milestones"] = [{"line": index + 1, "text": line} for index, line in enumerate(debug.splitlines())
        if any(marker in line for marker in reference_markers)]
    report["reference_milestone_scope"] = "printed text only; not proof of functional subsystem or full boot"
    report["elapsed_wall_seconds"] = round(time.monotonic() - start, 6)
    report["serial_matches_payload"] = read("serial.log") == debug[debug.find("BOOT:kernel-entry64\n"):]
    report["uart_matches"] = (run / "titania.log").exists() and (run / "titania.log").read_bytes() == b"BOOT:uart-via-dmap\n"
    report["required_milestones_in_order"] = all(marker in debug for marker in REQUIRED) and [debug.find(x) for x in REQUIRED] == sorted(debug.find(x) for x in REQUIRED)
    report["guest_completed"] = (p["software_origin"] == "synthetic" and exit_code == 33
        and analysis["reason"] == "completed" and report["required_milestones_in_order"]
        and report["serial_matches_payload"] and report["uart_matches"]
        and not analysis["diagnostics"]["triple_fault"] and not analysis["first_fault"]
        and not analysis["unhandled_msrs"] and not analysis["diagnostics"]["device_diagnostic_count"]
        and analysis["mmio_event_count"] > 0)
    expected = p["expect"]
    if expected["outcome"] == "completed": report["expectation_met"] = report["guest_completed"]
    elif expected["outcome"] == "fault":
        fault = report["first_fault"] or {}
        report["expectation_met"] = (exit_code == 35 and all(fault.get(k) == number(v) for k, v in expected.items() if k not in ("outcome","milestones"))
                                     and report["serial_matches_payload"] and bool(report["guest_fault_records"]))
    elif expected["outcome"] == "failure":
        report["expectation_met"] = (exit_code == 35 and not report["first_fault"]
            and expected.get("marker", "BOOT:FAIL") in debug and report["serial_matches_payload"])
    elif expected["outcome"] == "timeout":
        report["expectation_met"] = (stop_reason == "timeout" and bool(report.get("registers"))
            and report["last_milestone"] == "BOOT:tsc-msr-coherent" and report["serial_matches_payload"]
            and not report["first_fault"])
    # An external original-kernel observation is never auto-promoted to a pass.
    markers=expected.get("milestones",[])
    positions=[report["milestones"].index(marker) for marker in markers if marker in report["milestones"]]
    report["configured_milestones_in_order"] = len(positions)==len(markers) and positions==sorted(positions)
    report["expectation_met"] = report["expectation_met"] and report["configured_milestones_in_order"]
    report["artifact_sha256"] = {path.name: sha256(path) for path in run.iterdir() if path.is_file()}
    write_json(run / "report.json", report)
    print(json.dumps({"run_dir": str(run), "reason": report["reason"], "expectation_met": report["expectation_met"],
                      "guest_completed": report["guest_completed"], "first_fault": report["first_fault"]}, indent=2))
    return report, run
