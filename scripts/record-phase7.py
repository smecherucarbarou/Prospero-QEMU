"""Archive measured Phase 7 results and compare existing logs without execution."""
import hashlib
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.boot_comparison import compare_manifest
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.real_os import validate_guest, validate_host_observations


def main():
    output = ROOT / "evidence/phase7"
    output.mkdir(parents=True, exist_ok=True)
    qemu = ROOT / "build/qemu-display/qemu-system-x86_64.exe"
    binary_hash = sha256(qemu)
    selected = {}

    def archive(label, path, guest=False, current_qemu=False):
        path = Path(path).resolve(strict=True)
        if not path.is_relative_to(ROOT / "runs"):
            raise SystemExit("Expected an owned recorded run")
        target = output / label
        target.mkdir(parents=True, exist_ok=True)
        if current_qemu and json.loads((path / "launch.json").read_text())["qemu_sha256"] != binary_hash:
            raise SystemExit("Stale QEMU runtime result")
        for file in path.iterdir():
            if file.is_file() and file.suffix in (".json", ".log", ".sh", ".inc"):
                shutil.copyfile(file, target / file.name)
        if guest:
            shutil.copytree(path / "guest", target / "guest", dirs_exist_ok=True)
        selected[label] = {"source_run": str(path), "files": {p.relative_to(target).as_posix(): sha256(p)
                           for p in target.rglob("*") if p.is_file()}}
        return target

    os_suite = json.loads((ROOT / "build/phase6-suite.json").read_text())
    msr = json.loads((ROOT / "build/phase7-msr-suite.json").read_text())
    before = json.loads((ROOT / "build/phase7-msr-before.json").read_text())
    boot = json.loads((ROOT / "build/phase3-boot-suite.json").read_text())
    graphics = json.loads((ROOT / "build/graphics-suite.json").read_text())
    if not all(row["passed"] for row in (os_suite, msr, before, boot, graphics)):
        raise SystemExit("A required suite failed")
    if not os_suite["cross_boot_persistence_verified"]:
        raise SystemExit("Storage persistence missing")
    for case in os_suite["cases"]:
        run = Path(case["run_dir"])
        inputs = json.loads((run / "inputs.json").read_text())
        guest = validate_guest(run / "guest", inputs["config"], case["mode"], inputs["nonce"])
        host, _ = validate_host_observations(run, case["mode"])
        if not guest["passed"] or not all(host.values()):
            raise SystemExit("OS evidence failed recomputation")
        archive("os/" + case["mode"], run, guest=True, current_qemu=True)
    archive("os/suite", os_suite["run_dir"])
    for i, case in enumerate(msr["cases"], 1):
        archive("msr/case-" + str(i), case["run_dir"], current_qemu=True)
    archive("msr/before", before["cases"][0]["run_dir"])
    for case in boot["cases"]:
        archive("synthetic-boot/" + case["case"], case["run_dir"], current_qemu=True)
    archive("synthetic-boot/repeat", boot["repeat_run"], current_qemu=True)
    for i, case in enumerate(graphics["cases"], 1):
        archive("graphics/case-" + str(i), case["run_dir"], current_qemu=True)
    native = {}
    all_log = (ROOT / "build/phase7-all.log").read_text()
    decoder = json.JSONDecoder()
    for offset in re.finditer(r"(?m)^\{", all_log):
        try:
            item = decoder.raw_decode(all_log[offset.start():])[0]
        except json.JSONDecodeError:
            continue
        if item.get("physical_polled") is False and "run_dir" in item:
            archive("controller-passive", item["run_dir"])
        if not item.get("passed") or "run_dir" not in item:
            continue
        counts = item.get("results", {}).get("native_checks")
        if counts is not None:
            for label, suffix in (("backend", "gpu-backend"), ("bridge", "gpu-guest-bridge"),
                                  ("queue", "gpu-command-queue"), ("texture", "gpu-texture")):
                if Path(item["run_dir"]).name.endswith(suffix):
                    native[label] = counts
                    archive("native/" + label, item["run_dir"])
    if native != {"backend": 171, "bridge": 27, "queue": 22, "texture": 22}:
        raise SystemExit("Native Vulkan checks incomplete")

    # Only text/metadata from the historical proprietary experiment is read.
    # Neither images nor its launch scripts are executed or copied.
    historical = ROOT / "runs/20261112T212207.135992Z-boot-sony-live-unpatched-gs-scratch"
    archive("experimental-archive", historical)
    reference = ROOT / "third_party/ps5-kernel-qemu"
    target = output / "reference-local"
    target.mkdir(exist_ok=True)
    reference_hash_before = sha256(reference / "serial.log")
    shutil.copyfile(reference / "serial.log", target / "serial.log")
    # The source script is provenance only, never assumed to be an exact launch receipt.
    shutil.copyfile(reference / "run.sh", target / "run.sh")
    write_json(target / "provenance.json", {"source_log": str(reference / "serial.log"),
        "source_log_sha256": reference_hash_before, "source_mtime_ns": (reference / "serial.log").stat().st_mtime_ns,
        "qemu_executable_hash_known": False, "guest_image_hash_known": False,
        "scope": "User independently reproduced this frontier; this is a read-only log observation, not our machine"})
    inputs = []
    for label, kind, directory, console, note in (
        ("reference-local", "reference-log", target, "serial.log", "Separate user-recorded R0nov4 environment; launch hash unavailable"),
        ("experimental-historical", "experimental-archive", output / "experimental-archive", "debugcon.log", "Deferred Phase 4 archival entry proof only; not reexecuted"),
        ("synthetic-current", "synthetic-run", output / "synthetic-boot/dmap-full", "debugcon.log", "Current custom QEMU, independently authored synthetic payload"),
        ("alpine-current", "real-os-run", output / "os/write", "serial.log", "Current custom QEMU, official open-source OS")):
        files = [p for p in directory.rglob("*") if p.is_file() and p.suffix in (".json", ".log", ".txt", ".sh")]
        inputs.append({"id": label, "kind": kind, "directory": directory.relative_to(output).as_posix(),
            "console": console, "source_note": note,
            "files_sha256": {p.relative_to(directory).as_posix(): sha256(p) for p in files}})
    compare_file = output / "comparison-inputs.json"
    write_json(compare_file, {"format": "ps5lab-boot-comparison-v1", "inputs": inputs})
    comparison = compare_manifest(compare_file)
    write_json(output / "boot-comparison.json", comparison)
    if sha256(reference / "serial.log") != reference_hash_before:
        raise SystemExit("Reference log changed during read-only comparison")
    original = json.loads((output / "msr/before/images.json").read_text())
    improved = json.loads((output / "msr/case-1/images.json").read_text())
    if any(original[k]["sha256"] != improved[k]["sha256"] for k in ("loader", "kernel")):
        raise SystemExit("MSR A/B guest bytes differ")

    for name in ("phase7-before.log", "phase7-all.log", "phase7-final-regression.log", "phase7-qemu-build.log",
                 "phase7-msr-before.log", "phase7-msr-after.log", "phase7-new-tests.log", "phase7-final-comparison-tests.log",
                 "phase7-msr-before.json", "phase7-msr-suite.json", "phase7-alpine-before.json",
                 "phase7-boot-before.json", "phase7-graphics-before.json"):
        shutil.copyfile(ROOT / "build" / name, output / name)
    for source, name in (("build/phase6-suite.json", "os-suite.json"), ("build/phase3-boot-suite.json", "boot-suite.json"),
                         ("build/graphics-suite.json", "graphics-suite.json"), ("build/reference-comparison.json", "reference-comparison.json")):
        shutil.copyfile(ROOT / source, output / name)
    baseline_log = (ROOT / "build/phase7-before.log").read_text()
    final_log = (ROOT / "build/phase7-final-regression.log").read_text()
    counts = []
    for log in (baseline_log, final_log):
        match = re.search(r"Ran (\d+) tests in", log)
        if not match or "\nOK\n" not in log or "FAILED" in log or "skipped=" in log:
            raise SystemExit("Passing unskipped baseline/final regression required")
        counts.append(int(match[1]))
    previous = json.loads((ROOT / "evidence/phase6/manifest.json").read_text())
    if sha256(ROOT / "build/phase7-baseline/qemu-system-x86_64.exe") != previous["qemu_sha256"]:
        raise SystemExit("Before binary was not preserved")
    phase5 = json.loads((ROOT / "evidence/phase5/manifest.json").read_text())
    if sha256(ROOT / "build/qemu/qemu-system-x86_64.exe") != phase5["headless_binary_preserved_sha256"]:
        raise SystemExit("Existing headless QEMU changed")
    main_commit = subprocess.check_output(["git", "rev-parse", "main"], cwd=ROOT, text=True).strip()
    if main_commit != previous["stable_main"]:
        raise SystemExit("Stable main changed")
    pin = json.loads((ROOT / "tools.lock.json").read_text())["reference"]["commit"]
    refs = {}
    for name in ("run.sh", "wp3_boot/trampoline.asm", "wp3_boot/patches.inc", "scripts/wp21_patch_g18_socpci.py",
                 "scripts/wp21_patch_g28_apicvector.py", "ps5_wp1/wp1_2_msr.json"):
        data = subprocess.check_output(["git", "-C", str(reference), "show", pin + ":" + name])
        refs[name] = {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}
    write_json(output / "reference-source-audit.json", {"commit": pin, "mode": "static Git objects only", "files": refs})
    suffixes = {".py", ".asm", ".json", ".ps1", ".sh", ".patch", ".c", ".h", ".fragment"}
    sources = [p for folder in ("ps5lab", "scripts", "guest", "qemu-overlay", "configs", "tests", "gpu")
               for p in (ROOT / folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    manifest = {"base_commit": "0e800f27785e969aefff225a711d10abdb3c287a", "branch": "experimental/phase3-boot",
        "stable_main": main_commit, "qemu_source_commit": "98b060da3a4f92b2a994ead5b16a87e783baf77c",
        "qemu_before_sha256": previous["qemu_sha256"], "qemu_after_sha256": binary_hash,
        "host": {"platform": platform.platform(), "processor": platform.processor(), "python": platform.python_version()},
        "baseline_python_qtest": counts[0], "final_python_qtest": counts[1], "native_checks": native,
        "synthetic_boot_expectations": len(boot["cases"]), "graphics_cases": len(graphics["cases"]),
        "os_cases": len(os_suite["cases"]), "os_persistence_verified": True, "msr_cases": len(msr["cases"]),
        "architectural_msr_correction_verified": True, "same_guest_bytes_in_ab": True,
        "sony_specific_compatibility_newly_verified": False, "proprietary_images_executed_this_phase": False,
        "new_physical_controller_poll": False, "comparison_executed_guests": False,
        "source_sha256": {p.relative_to(ROOT).as_posix(): sha256(p) for p in sources}, "selected_runs": selected,
        "binary_images_archived": False}
    write_json(output / "manifest.json", manifest)
    print(json.dumps({"evidence": str(output), "baseline_tests": counts[0], "final_tests": counts[1],
        "qemu_sha256": binary_hash, "msr_cases": len(msr["cases"]),
        "comparison": [{"id": r["id"], "last_verified": r["last_verified_execution_milestone"]} for r in comparison["traces"]]}, indent=2))


if __name__ == "__main__":
    main()
