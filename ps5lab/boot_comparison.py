"""Read-only, hash-bound comparison of observations and corroborated execution.

Text is always a printed observation. Only typed laboratory artifacts may
corroborate a subsystem, with their original scope retained. Nothing is run.
"""
import json
from itertools import combinations
from pathlib import Path
import re

from .boot import REQUIRED, analyze_boot
from .harness import sha256
from .real_os import validate_guest, validate_host_observations

STAGES = ("loader_handoff", "kernel_entry", "cpu_initialization", "memory_initialization",
          "interrupts_timers", "device_configuration", "thread_creation", "scheduler_progress",
          "filesystem_initialization", "userspace_startup", "clean_shutdown")
PATTERNS = {
    "loader_handoff": r"PS5-TRAMPOLINE:|BOOT:loader32|ISOLINUX|BOOT:module-relocated",
    "kernel_entry": r"SIE CONFIDENTIAL|Kernel Build ID|BOOT:kernel-entry64|MSR:entry64|Linux version |entering long mode",
    "cpu_initialization": r"^CPU:|FreeBSD/SMP:|smp: Brought up|smpboot:.*processor|BOOT:gsbase-alias-ok",
    "memory_initialization": r"^Memory mode:|^Memory:|BOOT:page-tables-ready|BOOT:translation-remap-ok",
    "interrupts_timers": r"Event timer|Timecounter|Timecounters tick|BOOT:tsc-msr-coherent|clocksource:|APIC.*Table",
    "device_configuration": r"Device configuration finished\.|BOOT:dmap-mmio-ok|virtio_blk|\bvda:|BOOT:ioapic",
    "thread_creation": r"(?:kthread|kproc|thread).*(?:created|started)|Created.*thread",
    "scheduler_progress": r"sched_switch:|scheduler.*(?:started|running)",
    "filesystem_initialization": r"Mounted root|EXT[234]-fs.*mounted|Mounting modloop|VFS: Mounted root|tmpfs.*mounted",
    "userspace_startup": r"Run /init as init process|OpenRC .*starting|Welcome to Alpine|localhost login:",
    "clean_shutdown": r"reboot: Power down",
}


def scan_text(text):
    observations = {key: [] for key in STAGES}
    failures, fatals = [], []
    for number, line in enumerate(text.splitlines(), 1):
        item = {"line": number, "text": line[:1000]}
        lower = line.lower()
        negative = bool(re.search(r"\bfail(?:ed|ure)?\b|\berror\s+[0-9]|not supported|calib failed|invalid tsc freq", lower))
        if ("kthread_add" in lower or "kproc_create" in lower or "failed to kick bufdaemon" in lower) and negative:
            failures.append({**item, "stage": "thread_creation", "kind": "printed-failure"})
        elif negative:
            failures.append({**item, "stage": "unresolved", "kind": "printed-diagnostic"})
        if re.search(r"sx_slock\(allproc\):.*nonsleeping lock", line):
            fatals.append({**item, "kind": "terminal-lock-frontier", "stage": "scheduler_progress"})
        elif (re.search(r"^panic:|Fatal trap \d+|Triple fault|BOOT:FAULT|fatal error|Assertion .*failed", line, re.I)
              or re.search(r"\bv=(?:0[0-9a-f]|1[0-9a-f]) e=", line, re.I)):
            fatals.append({**item, "kind": "exception-or-fatal-observation"})
        if negative:
            # A failed registration is not a successful filesystem/thread milestone.
            continue
        for stage, pattern in PATTERNS.items():
            if re.search(pattern, line):
                observations[stage].append({**item, "grade": "printed-only"})
    return {"printed_observations": observations, "failures": failures, "fatal_observations": fatals,
            "last_printed_observation": max((v for rows in observations.values() for v in rows),
                                            key=lambda v: v["line"], default=None)}


def checked_directory(item, base):
    directory = (base / item["directory"]).resolve(strict=True)
    hashes = item.get("files_sha256", {})
    if not hashes or item["console"] not in hashes:
        raise ValueError("Every trace needs a pinned console and evidence hashes")
    for name, expected in hashes.items():
        path = (directory / name).resolve(strict=True)
        if not path.is_relative_to(directory) or not path.is_file() or path.stat().st_size > 32*1024*1024:
            raise ValueError("Evidence path escapes its input or exceeds bounds")
        if not re.fullmatch(r"[0-9a-f]{64}", expected) or sha256(path) != expected:
            raise ValueError(f"Evidence SHA-256 mismatch: {name}")
    return directory


def historical_entry(observation):
    steps = observation.get("steps", [])
    if (observation.get("verified") is not True or len(steps) != 9
            or observation.get("bda_before") != "0000" or observation.get("bda_after") != "3412"
            or not re.fullmatch(r"[0-9a-f]{64}", observation.get("source_sha256", ""))):
        return False
    return all(s.get("source_bytes_match") is True and s.get("before", {}).get("rip") is not None
               and s.get("after", {}).get("rip") is not None for s in steps) and all(
        a["after"]["rip"] == b["before"]["rip"] for a, b in zip(steps, steps[1:]))


def analyze_input(item, base):
    kind = item["kind"]
    if kind not in ("reference-log", "experimental-archive", "synthetic-run", "real-os-run"):
        raise ValueError("Unsupported trace origin/kind")
    directory = checked_directory(item, base)
    pinned = item["files_sha256"]

    def require(*names):
        if any(name not in pinned for name in names):
            raise ValueError("Unpinned corroboration input")

    def read(name):
        require(name)
        return (directory / name).read_text(errors="replace")

    def data(name):
        return json.loads(read(name))

    text = read(item["console"])
    scanned = scan_text(text)
    verified = {}
    diagnostics = []
    launch = data("launch.json") if "launch.json" in pinned else {}
    report = data("report.json") if "report.json" in pinned else {}
    identity = {"kind": kind, "qemu_sha256": launch.get("qemu_sha256"),
                "source_note": item.get("source_note"), "current_execution": False,
                "source_run": str(directory), "files_sha256": pinned}
    if kind == "synthetic-run":
        require("profile.json", "debugcon.log", "qemu-trace.log", "serial.log", "titania.log", "launch.json", "report.json")
        profile = data("profile.json")
        if profile.get("software_origin") != "synthetic" or report.get("software_origin") != "synthetic":
            raise ValueError("Synthetic evidence origin mismatch")
        analyzed = analyze_boot(read("debugcon.log"), read("qemu-trace.log"), report.get("exit_code"), None)
        markers = analyzed["milestones"]
        positions = [markers.index(key) for key in REQUIRED if key in markers]
        valid = (report.get("guest_completed") is True and analyzed["reason"] == "completed"
                 and not analyzed["first_fault"] and len(positions) == len(REQUIRED) and positions == sorted(positions)
                 and read("serial.log") == text[text.find("BOOT:kernel-entry64\n"):]
                 and read("titania.log") == "BOOT:uart-via-dmap\n" and analyzed["mmio_event_count"] > 0)
        if valid:
            for stage in ("loader_handoff", "kernel_entry", "cpu_initialization", "memory_initialization", "device_configuration"):
                verified[stage] = {"grade": "artifact-corroborated", "scope": "authored synthetic payload only; no OS scheduler/userland",
                                   "evidence": ["report.json", "qemu-trace.log", "serial.log", "titania.log"]}
        diagnostics += analyzed["guest_fault_records"]
    elif kind == "real-os-run":
        require("inputs.json", "qmp-booted.json", "blockstats-before.json", "blockstats-after.json", "qmp.json", "report.json", "launch.json")
        # Pin every file consumed by the Phase 6 verifier, including proc/trace.
        if any(p.relative_to(directory).as_posix() not in pinned for p in (directory / "guest").iterdir()):
            raise ValueError("Guest evidence is not fully pinned")
        inputs = data("inputs.json")
        cfg = inputs["config"]
        guest_check = validate_guest(directory / "guest", cfg, report["mode"], inputs["nonce"])
        host_checks, _ = validate_host_observations(directory, report["mode"])
        events = data("qmp.json")
        shutdown = any(e.get("event") == "SHUTDOWN" and e.get("data", {}).get("guest") is True
                       and e["data"].get("reason") == "guest-shutdown" for e in events)
        valid = (report.get("passed") is True and guest_check["passed"] and all(host_checks.values()) and shutdown
                 and report.get("guest_exit_code") == 0 and report.get("checks", {}).get("host_disk_readback") is True)
        if valid:
            for stage in STAGES:
                verified[stage] = {"grade": "artifact-corroborated", "scope": "Alpine Linux on standard QEMU PC devices",
                    "evidence": ["report.json", "qmp-booted.json", "qmp.json", "guest/scheduler-trace.txt", "blockstats-after.json"]}
        identity["guest_os"] = guest_check["kernel"]
        identity["guest_iso_sha256"] = inputs["iso_sha256"]
    elif kind == "experimental-archive":
        require("entry-observation.json", "launch.json", "report.json", "qemu-trace.log")
        observation = data("entry-observation.json")
        if historical_entry(observation):
            verified["kernel_entry"] = {"grade": "historical-debugger-artifacts", "scope": observation.get("scope"),
                "instruction_steps": 9, "side_effect": "BDA 0x472: 0000 -> 3412",
                "evidence": ["entry-observation.json"], "reexecuted": False}
        analyzed = analyze_boot(text, read("qemu-trace.log"), report.get("exit_code"), None)
        diagnostics += [analyzed["first_fault"]] if analyzed["first_fault"] else []
        diagnostics += analyzed["unhandled_msrs"]
        scanned["fatal_observations"] += scan_text(read("qemu-trace.log"))["fatal_observations"]
    # A reference log never gains execution verification from its text or title.
    last = next((stage for stage in reversed(STAGES) if stage in verified), None)
    return {"id": item["id"], "identity": identity, **scanned, "verified_milestones": verified,
            "last_verified_execution_milestone": last, "architectural_diagnostics": diagnostics,
            "sony_os_boot_verified": False}


def compare_manifest(path):
    path = Path(path).resolve(strict=True)
    manifest = json.loads(path.read_text())
    if manifest.get("format") != "ps5lab-boot-comparison-v1" or not 1 <= len(manifest.get("inputs", [])) <= 8:
        raise ValueError("Invalid comparison manifest")
    ids = [row["id"] for row in manifest["inputs"]]
    if len(ids) != len(set(ids)):
        raise ValueError("Trace IDs must be unique")
    results = [analyze_input(row, path.parent) for row in manifest["inputs"]]
    pairs = []
    for left, right in combinations(results, 2):
        a, b = left["identity"].get("qemu_sha256"), right["identity"].get("qemu_sha256")
        pairs.append({"left": left["id"], "right": right["id"],
            "shared_printed_categories": [stage for stage in STAGES
                if left["printed_observations"][stage] and right["printed_observations"][stage]],
            "left_only_verified": sorted(set(left["verified_milestones"]) - set(right["verified_milestones"])),
            "right_only_verified": sorted(set(right["verified_milestones"]) - set(left["verified_milestones"])),
            "same_qemu_executable": a == b if a and b else None, "equivalence_established": False,
            "regression_inferred_from_cross_origin_logs": False})
    return {"comparison_completed": True, "execution_performed": False,
            "manifest_sha256": sha256(path), "traces": results, "pairwise_comparisons": pairs,
            "environments_equivalent": False, "sony_os_boot_verified": False,
            "interpretation": "Similar printed markers do not establish equivalent hardware or execution; missing evidence remains unverified."}


def validate_output_path(manifest_path, output_path):
    """Never let an output file overwrite the manifest or a pinned input."""
    manifest_path = Path(manifest_path).resolve(strict=True)
    output = Path(output_path).resolve()
    spec = json.loads(manifest_path.read_text())
    sources = [manifest_path]
    for row in spec.get("inputs", []):
        directory = (manifest_path.parent / row["directory"]).resolve(strict=True)
        sources += [(directory / name).resolve(strict=True) for name in row["files_sha256"]]
    if any(output == source or output.exists() and output.samefile(source) for source in sources):
        raise ValueError("Comparison output would overwrite an input")
    return output
