"""Snapshot successful runtime evidence after running build/tests/probe."""
from pathlib import Path
import shutil
import subprocess
import sys
import json
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, runtime_env, sha256, write_json


def main():
    reports = [(path, json.loads(path.read_text())) for path in sorted((ROOT / "runs").glob("*/report.json"))]
    selection = {}
    criteria = {
        "stock-baseline": lambda r: r.get("passed") and not r.get("titania_guest", True)
              and r.get("qemu_version", {}).get("QMP", {}).get("version", {}).get("qemu", {}).get("micro") == 50,
        "custom-baseline": lambda r: r.get("passed") and not r.get("titania_guest", True)
              and r.get("qemu_version", {}).get("QMP", {}).get("version", {}).get("qemu", {}).get("micro") == 0,
        "custom-titania": lambda r: r.get("passed") and r.get("device_attached"),
        "negative-control": lambda r: r.get("expected_failure_verified"),
        "vulkan": lambda r: r.get("passed") and "capabilities" in r,
    }
    output = ROOT / "evidence/iteration-001"
    output.mkdir(exist_ok=True)
    for name, predicate in criteria.items():
        matches = [(path, report) for path, report in reports if predicate(report)]
        if not matches:
            raise SystemExit(f"Missing verified evidence: {name}")
        path, report = matches[-1]
        target = output / name
        target.mkdir(exist_ok=True)
        artifact_names = ["report.json", "launch.json", "build.json", "serial.log", "debugcon.log",
                          "titania.log", "stderr.log", "qemu-trace.log", "qmp.json"]
        for artifact in artifact_names:
            if (path.parent / artifact).is_file():
                shutil.copyfile(path.parent / artifact, target / artifact)
        selection[name] = {"run_dir": str(path.parent),
                           "files": {p.name: sha256(p) for p in target.iterdir() if p.is_file()}}
    # Retain direct device-model protocol transcripts/diagnostics too.
    for path in sorted((ROOT / "runs").glob("*-test_*")):
        label = path.name.split("-test_", 1)[1]
        target = output / "qtest" / label
        target.mkdir(parents=True, exist_ok=True)
        for artifact in ("launch.json", "qtest.log", "qmp.json", "device-errors.log", "stderr.log"):
            if (path / artifact).is_file():
                shutil.copyfile(path / artifact, target / artifact)
    qemu = ROOT / "build/qemu/qemu-system-x86_64.exe"
    version = subprocess.check_output([str(qemu), "--version"], env=runtime_env()).decode()
    write_json(ROOT / "evidence/iteration-001.json", {"selected_evidence": selection,
        "custom_qemu_sha256": sha256(qemu), "custom_qemu_version": version,
        "overlay_sha256": sha256(ROOT / "qemu-overlay/hw/char/ps5-titania-uart.c"),
        "reference_pristine": not subprocess.check_output(["git", "-C", str(ROOT / "third_party/ps5-kernel-qemu"), "status", "--porcelain"]).strip(),
        "kernel_executed": False, "games_executed": False})
    print(ROOT / "evidence/iteration-001.json")


if __name__ == "__main__":
    main()
