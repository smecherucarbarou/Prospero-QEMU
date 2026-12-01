"""Archive current verified outcomes without changing iteration-001 evidence."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json


def main():
    output = ROOT / "evidence/iteration-002"
    output.mkdir(parents=True, exist_ok=True)
    qemu = ROOT / "build/qemu/qemu-system-x86_64.exe"
    binary_hash = sha256(qemu)
    reports = [(p, json.loads(p.read_text())) for p in sorted((ROOT / "runs").glob("*/report.json"))]
    selected = {}
    predicates = {
        "baseline": lambda r: r.get("passed") and r.get("titania_guest") is False,
        "titania": lambda r: r.get("passed") and r.get("device_attached") and not r.get("ioapic_guest"),
        "ioapic": lambda r: r.get("passed") and r.get("ioapic_guest"),
        "titania-negative-control": lambda r: r.get("expected_failure_verified") and not r.get("ioapic_guest"),
        "ioapic-negative-control": lambda r: r.get("expected_failure_verified") and r.get("ioapic_guest"),
        "gpu-backend": lambda r: r.get("passed") and "results" in r,
        "vulkan-probe": lambda r: r.get("passed") and "capabilities" in r,
        "controller-physical": lambda r: r.get("physical_polled") is True,
        "controller-diagnostics": lambda r: "xinput_slots" in r,
    }
    for name, predicate in predicates.items():
        matches = [(p, r) for p, r in reports if predicate(r)]
        if not matches: raise SystemExit(f"Missing evidence: {name}")
        path, report = matches[-1]
        if "qemu_version" in report:
            launch = json.loads((path.parent / "launch.json").read_text())
            if launch["qemu_sha256"] != binary_hash:
                raise SystemExit(f"Stale executable evidence: {name}")
        target = output / name
        target.mkdir(exist_ok=True)
        for artifact in path.parent.iterdir():
            if artifact.is_file(): shutil.copyfile(artifact, target / artifact.name)
        selected[name] = {"source_run": str(path.parent),
            "files": {p.name: sha256(p) for p in target.iterdir() if p.is_file()}}
    for directory in sorted((ROOT / "runs").glob("*-test_*")):
        label = directory.name.split("-test_", 1)[1]
        target = output / "qtest" / label
        target.mkdir(parents=True, exist_ok=True)
        for name in ("launch.json", "qmp.json", "qtest.log", "stderr.log", "device-errors.log"):
            if (directory / name).is_file(): shutil.copyfile(directory / name, target / name)
    for source, name in (
        ("build/iteration-002-baseline-tests.log", "baseline-17-tests.log"),
        ("build/iteration-002-final-tests.log", "tests.log"),
        ("build/iteration-002-qemu-build.log", "initial-build-failure.log"),
        ("build/iteration-002-qemu-build-fixed.log", "qemu-build.log"),
        ("build/iteration-002-final-build.log", "incremental-build.log"),
    ):
        shutil.copyfile(ROOT / source, output / name)
    tests = (output / "tests.log").read_text()
    match = re.search(r"Ran (\d+) tests in", tests)
    if not match or "\nOK\n" not in tests or "skipped=" in tests or "FAILED" in tests:
        raise SystemExit("Final tests do not show an unskipped passing suite")
    source_files = [p for folder in ("ps5lab", "gpu", "qemu-overlay", "guest", "scripts", "tests")
                    for p in (ROOT / folder).rglob("*") if p.is_file() and p.suffix in (".py", ".c", ".h", ".asm", ".ps1", ".sh")]
    roots = json.loads((ROOT / "tools.lock.json").read_text())
    manifest = {"base_commit": "32d4e50", "unit_and_integration_tests_passed": int(match.group(1)),
        "native_gpu_checks_passed": json.loads((output / "gpu-backend/report.json").read_text())["results"]["native_checks"],
        "custom_qemu_sha256": binary_hash, "selected_runs": selected,
        "source_sha256": {str(p.relative_to(ROOT)): sha256(p) for p in source_files},
        "research_pins": roots, "reference_pristine": not subprocess.check_output([
            "git", "-C", str(ROOT / "third_party/ps5-kernel-qemu"), "status", "--porcelain"]).strip(),
        "sony_kernel_executed": False, "ps5_games_executed": False,
        "controller_physical_passed": False, "controller_reason": "No XInput/HID gamepad input observed in confirmed-Bluetooth capture"}
    write_json(output / "manifest.json", manifest)
    print(json.dumps({"manifest": str(output / "manifest.json"), "tests": manifest["unit_and_integration_tests_passed"],
        "native_gpu_checks": manifest["native_gpu_checks_passed"]}, indent=2))


if __name__ == "__main__": main()
