"""Archive source-bound Linux boot evidence and preserved regression results."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.real_os import validate_guest, validate_host_observations, read_fat_files


def main():
    output = ROOT / "evidence/phase6"
    output.mkdir(parents=True, exist_ok=True)
    suite = json.loads((ROOT / "build/phase6-suite.json").read_text())
    if not suite["passed"] or not suite["cross_boot_persistence_verified"]:
        raise SystemExit("Passing real-OS suite with cross-boot persistence required")
    environment = json.loads((Path(suite["run_dir"]) / "environment.json").read_text())
    for name, digest in environment["sources"].items():
        if sha256(ROOT / name) != digest:
            raise SystemExit(f"Runtime source changed after this suite started: {name}")
    cfg = environment["config"]
    qemu = ROOT / "build/qemu-display/qemu-system-x86_64.exe"
    if sha256(qemu) != environment["qemu_sha256"]:
        raise SystemExit("QEMU changed after validation")
    selected = {}

    def archive(label, source, guest=False):
        source = Path(source).resolve(strict=True)
        if not source.is_relative_to(ROOT / "runs"):
            raise SystemExit("Evidence must originate in owned runs")
        target = output / label
        target.mkdir(parents=True, exist_ok=True)
        for file in source.iterdir():
            if file.is_file() and file.suffix in (".json", ".log", ".sh"):
                shutil.copyfile(file, target / file.name)
        if guest:
            shutil.copytree(source / "guest", target / "guest", dirs_exist_ok=True)
        selected[label] = {"source_run": str(source), "files": {
            p.relative_to(target).as_posix(): sha256(p) for p in target.rglob("*") if p.is_file()}}

    for case in suite["cases"]:
        run = Path(case["run_dir"])
        inputs = json.loads((run / "inputs.json").read_text())
        recomputed = validate_guest(run / "guest", cfg, case["mode"], inputs["nonce"])
        host_checks, _ = validate_host_observations(run, case["mode"])
        if not recomputed["passed"] or not all(host_checks.values()) or not all(case["checks"].values()):
            raise SystemExit("Recomputed runtime evidence failed")
        if json.loads((run / "launch.json").read_text())["qemu_sha256"] != environment["qemu_sha256"]:
            raise SystemExit("Case QEMU hash mismatch")
        archive("os/" + case["mode"], run, guest=True)
    # The retained disk still contains the same nonce and complete random data.
    files = read_fat_files(suite["disk"])
    import hashlib
    if hashlib.sha256(files["data.bin"]).hexdigest() != suite["cases"][0]["disk_data_sha256"]:
        raise SystemExit("Retained scratch disk changed")
    archive("suite", suite["run_dir"])
    for label, filename in (("initial-baseline.log", "phase6-before.log"),
                            ("regression-and-flush-diagnostic.log", "phase6-all.log"),
                            ("final-regression.log", "phase6-final-regression.log"),
                            ("real-os.log", "phase6-final-os.log"),
                            ("qemu-build.log", "phase6-qemu-build.log")):
        shutil.copyfile(ROOT / "build" / filename, output / label)
    shutil.copyfile(ROOT / "build/phase6-host.json", output / "host.json")
    log = (output / "final-regression.log").read_text()
    match = re.search(r"Ran (\d+) tests in", log)
    if not match or "\nOK\n" not in log or "FAILED" in log or "skipped=" in log:
        raise SystemExit("Passing final unskipped Python/qtest regression required")
    graphics = json.loads((ROOT / "build/graphics-suite.json").read_text())
    boot = json.loads((ROOT / "build/phase3-boot-suite.json").read_text())
    if not graphics["passed"] or not boot["passed"] or boot["sony_kernel_executed"]:
        raise SystemExit("Preserved graphics/synthetic boot regressions failed")
    for case in graphics["cases"]:
        run = Path(case["run_dir"])
        archive("graphics/" + str(len([k for k in selected if k.startswith("graphics/")]) + 1), run)
    for case in boot["cases"]:
        archive("synthetic-boot/" + case["case"], case["run_dir"])
    archive("synthetic-boot/repeat", boot["repeat_run"])
    for path, name in (("build/graphics-suite.json", "graphics-suite.json"),
                       ("build/phase3-boot-suite.json", "boot-suite.json"),
                       ("build/reference-comparison.json", "reference-comparison.json")):
        shutil.copyfile(ROOT / path, output / name)
    native_checks = {}
    full_log = (ROOT / "build/phase6-all.log").read_text()
    decoder = json.JSONDecoder()
    for offset in re.finditer(r"(?m)^\{", full_log):
        try:
            item = decoder.raw_decode(full_log[offset.start():])[0]
        except json.JSONDecodeError:
            continue
        if not item.get("passed") or "run_dir" not in item:
            continue
        counts = item.get("results", {}).get("native_checks")
        if counts is not None:
            for label, suffix in (("backend", "gpu-backend"), ("bridge", "gpu-guest-bridge"),
                                  ("queue", "gpu-command-queue"), ("texture", "gpu-texture")):
                if Path(item["run_dir"]).name.endswith(suffix):
                    native_checks[label] = counts
                    archive("native/" + label, item["run_dir"])
    if native_checks != {"backend": 171, "bridge": 27, "queue": 22, "texture": 22}:
        raise SystemExit(f"Preserved native checks mismatch: {native_checks}")
    # Curated diagnostic attempts; never call a failed evidence run a passed boot.
    failures = []
    for path in sorted((ROOT / "runs").glob("*-real-os-write/report.json")):
        report = json.loads(path.read_text())
        if report["passed"]:
            continue
        label = f"failures/attempt-{len(failures) + 1}"
        archive(label, path.parent)
        failures.append({"source_run": str(path.parent), "error": report.get("error"),
                         "failed_checks": [k for k, v in report.get("checks", {}).items() if not v]})
    pin = json.loads((ROOT / "tools.lock.json").read_text())["reference"]["commit"]
    refs = {}
    for name in ("run.sh", "wp3_boot/trampoline.asm", "wp3_boot/patches.inc",
                 "scripts/wp21_patch_g18_socpci.py", "scripts/wp21_patch_g28_apicvector.py"):
        data = subprocess.check_output(["git", "-C", str(ROOT / "third_party/ps5-kernel-qemu"), "show", pin + ":" + name])
        refs[name] = {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}
    write_json(output / "reference-source-audit.json", {"commit": pin, "mode": "static Git objects only", "files": refs})
    main_commit = subprocess.check_output(["git", "rev-parse", "main"], cwd=ROOT, text=True).strip()
    if main_commit != "613b0e8aa8ab69ba7f134ea015f80b8d415ba4c8":
        raise SystemExit("Stable main changed")
    suffixes = {".py", ".c", ".h", ".asm", ".ps1", ".sh", ".json", ".patch", ".fragment"}
    sources = [p for folder in ("ps5lab", "gpu", "guest", "qemu-overlay", "configs", "scripts", "tests")
               for p in (ROOT / folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    manifest = {"base_commit": "4b9e449", "branch": "experimental/phase3-boot", "stable_main": main_commit,
        "qemu_source_commit": "98b060da3a4f92b2a994ead5b16a87e783baf77c",
        "qemu_sha256": environment["qemu_sha256"], "guest_iso": cfg,
        "python_qtest_passed": int(match[1]), "synthetic_boot_expectations_met": len(boot["cases"]),
        "graphics_cases_passed": len(graphics["cases"]), "native_checks": native_checks,
        "real_os_cases": [{"mode": c["mode"], "checks": len(c["checks"]), "passed": c["passed"],
                           "kernel": c["kernel"], "block_io_delta": c["block_io_delta"],
                           "timer_delta": c["timer_delta"], "context_switch_delta": c["context_switch_delta"],
                           "executing_kernel_threads": len(c["executing_kernel_threads"])} for c in suite["cases"]],
        "cross_boot_persistence_verified": True, "ps5_compatibility_verified": False,
        "new_controller_physical_poll": False, "failed_attempts": failures,
        "source_sha256": {p.relative_to(ROOT).as_posix(): sha256(p) for p in sources},
        "selected_runs": selected, "binaries_or_random_guest_data_archived": False}
    write_json(output / "manifest.json", manifest)
    print(json.dumps({"evidence": str(output), "python_qtest_passed": int(match[1]),
                      "os_cases": manifest["real_os_cases"], "qemu_sha256": manifest["qemu_sha256"]}, indent=2))


if __name__ == "__main__":
    main()
