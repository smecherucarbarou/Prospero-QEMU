"""Archive bounded text/JSON evidence only; never copy guest/kernel binaries."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.boot import analyze_boot


def main():
    output = ROOT / "evidence/phase3"
    output.mkdir(parents=True, exist_ok=True)
    selected = {}
    allowed = {".json", ".log", ".txt"}
    def archive(label, directory):
        directory = Path(directory)
        target = output / label
        target.mkdir(parents=True, exist_ok=True)
        for source in directory.iterdir():
            if source.is_file() and source.suffix in allowed:
                shutil.copyfile(source, target / source.name)
        selected[label] = {"source_run": str(directory), "files": {
            p.name: sha256(p) for p in target.iterdir() if p.is_file()}}
    suite = json.loads((ROOT / "build/phase3-boot-suite.json").read_text())
    if not suite["passed"]: raise SystemExit("Boot suite not passing")
    for case in suite["cases"]: archive("boot/" + case["case"], case["run_dir"])
    archive("boot/dmap-1g-repeat", suite["repeat_run"])
    shutil.copyfile(ROOT / "build/phase3-boot-suite.json", output / "boot-suite.json")
    log = (ROOT / "build/phase3-all.log").read_text(encoding="utf-8")
    match = re.search(r"Ran (\d+) tests in", log)
    if not match or "\nOK\n" not in log or "FAILED" in log or "skipped=" in log:
        raise SystemExit("Full unskipped regression log missing")
    # Read the actual paths emitted by the final complete run, not arbitrary
    # latest reports with potentially different source/binary identities.
    decoder = json.JSONDecoder(); objects = []
    for start in re.finditer(r"(?m)^\{", log):
        try: objects.append(decoder.raw_decode(log[start.start():])[0])
        except json.JSONDecodeError: pass
    for item in objects:
        if "run_dir" not in item: continue
        directory = Path(item["run_dir"])
        report = json.loads((directory / "report.json").read_text())
        if "result" in item or "results" in item or "device" in item:
            archive("regression/" + directory.name.split("Z-", 1)[-1], directory)
    for source in ("phase3-all.log", "phase3-baseline-tests.log", "phase3-stable-regression.log",
                   "phase3-qemu-build.log", "phase3-qemu-build-icount-fixed.log"):
        shutil.copyfile(ROOT / "build" / source, output / source)
    failures = []
    for directory in (ROOT / "runs").glob("*-boot-*"):
        err = directory / "stderr.log"
        if err.exists() and "Bad icount read" in err.read_text(errors="replace"):
            failures.append(directory)
    if failures:
        first = sorted(failures)[0]
        archive("initial-icount-failure", first)
        original = json.loads((first / "report.json").read_text())
        current = analyze_boot((first / "debugcon.log").read_text(errors="replace"),
            (first / "qemu-trace.log").read_text(errors="replace"), original.get("exit_code"), None,
            (first / "stderr.log").read_text(errors="replace"))
        current["note"] = "Reanalysis of retained raw logs; original report predates fatal-stderr classification"
        write_json(output / "initial-icount-failure/analysis-current.json", current)
    # Source manifests include the applied core patch and assembly, but no binary.
    suffixes = {".py", ".c", ".h", ".asm", ".ps1", ".sh", ".json", ".patch", ".fragment"}
    source_files = [p for folder in ("ps5lab", "gpu", "guest", "qemu-overlay", "configs", "scripts", "tests")
                    for p in (ROOT / folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    qemu = ROOT / "build/qemu/qemu-system-x86_64.exe"
    stable = ROOT / "build/stable-613b0e8/qemu-system-x86_64.exe"
    stable_expected = "6f8766de606b8e6434cef2016753be1ffddbd5c24c82557cdd546dfc0b312e70"
    if sha256(stable) != stable_expected: raise SystemExit("Preserved stable binary changed")
    for case in suite["cases"]:
        launch = json.loads((Path(case["run_dir"]) / "launch.json").read_text())
        if launch["qemu_sha256"] != sha256(qemu): raise SystemExit("Boot used stale QEMU")
    firmware = ROOT / "firmware/PS5UPDATE.PUP"
    pup_hash = sha256(firmware)
    if pup_hash != "767a94eac034d33907a6ff57af05bc30ce057258ad1cf4b5ffb75d5e21112561":
        raise SystemExit("Original PUP integrity changed")
    manifest = {"base_commit": "613b0e8", "branch": "experimental/phase3-boot",
        "unit_and_integration_tests_passed": int(match[1]),
        "boot_cases_expectations_met": len(suite["cases"]), "repeat_fault_fingerprint_equal": suite["repeat_fault_fingerprint_equal"],
        "custom_qemu_sha256": sha256(qemu), "stable_qemu_sha256": sha256(stable),
        "pup_sha256_unchanged": pup_hash,
        "source_sha256": {p.relative_to(ROOT).as_posix(): sha256(p) for p in source_files},
        "pins": json.loads((ROOT / "tools.lock.json").read_text()), "selected_runs": selected,
        "sony_kernel_executed": False, "ps5_graphics_verified": False,
        "new_physical_controller_test": False, "binary_payloads_archived": False}
    write_json(output / "manifest.json", manifest)
    print(json.dumps({"evidence": str(output), "regressions": int(match[1]),
                      "boot_cases": len(suite["cases"]), "qemu_sha256": manifest["custom_qemu_sha256"]}, indent=2))


if __name__ == "__main__": main()
