"""Archive source-bound SMP evidence and preserved OS/graphics regressions."""
import json
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.smp import verify_core, verify_runtime_trace, verify_negative, tsc_snapshot_ok
from ps5lab.real_os import validate_guest, validate_host_observations


def main():
    out = ROOT/"evidence/phase8"
    out.mkdir(parents=True, exist_ok=True)
    qemu_hash = sha256(ROOT/"build/qemu-display/qemu-system-x86_64.exe")
    selected = {}

    def archive(label, run, guest=False, current=False):
        run = Path(run).resolve(strict=True)
        if not run.is_relative_to(ROOT/"runs"):
            raise SystemExit("Expected an owned runtime directory")
        if current and json.loads((run/"launch.json").read_text())["qemu_sha256"] != qemu_hash:
            raise SystemExit("Runtime binary hash mismatch")
        target = out/label
        target.mkdir(parents=True, exist_ok=True)
        for file in run.iterdir():
            if file.is_file() and file.suffix in (".json", ".log", ".inc", ".sh"):
                shutil.copyfile(file, target/file.name)
        if guest:
            shutil.copytree(run/"guest", target/"guest", dirs_exist_ok=True)
        selected[label] = {"source_run": str(run), "files": {p.relative_to(target).as_posix(): sha256(p)
                           for p in target.rglob("*") if p.is_file()}}
        return target

    smp = json.loads((ROOT/"build/phase8-smp-suite.json").read_text())
    before = json.loads((ROOT/"build/phase8-smp-before.json").read_text())
    os_suite = json.loads((ROOT/"build/phase6-suite.json").read_text())
    boot = json.loads((ROOT/"build/phase3-boot-suite.json").read_text())
    msr = json.loads((ROOT/"build/phase7-msr-suite.json").read_text())
    graphics = json.loads((ROOT/"build/graphics-suite.json").read_text())
    if not all(r["passed"] for r in (smp, before, os_suite, boot, msr, graphics)):
        raise SystemExit("A required runtime suite failed")
    if len(smp["cases"]) != 6 or not os_suite["cross_boot_persistence_verified"]:
        raise SystemExit("Incomplete SMP or persistent storage evidence")
    for i, case in enumerate(smp["cases"], 1):
        run = Path(case["run_dir"])
        if case["expected_error"] == 0:
            path = run/("core-after-reset.json" if case["system_reset_verified"] else "core-snapshot.json")
            snapshot = json.loads(path.read_text())
            ap_id = snapshot["header"]["ap_id"]
            if not verify_core(snapshot, ap_id)["passed"] or not verify_runtime_trace(
                    case, snapshot, (run/"qemu-trace.log").read_text(), ap_id, case["system_reset_verified"])["passed"]:
                raise SystemExit("Independent SMP recomputation failed")
            if case["check_tsc_init"] and not tsc_snapshot_ok(case["final"]):
                raise SystemExit("INIT TSC preservation failed")
        elif not verify_negative(case["final"], (run/"qemu-trace.log").read_text(), case["expected_error"])["passed"]:
            raise SystemExit("Negative-control evidence failed recomputation")
        archive("smp/case-"+str(i), run, current=True)
    archive("smp/before", before["cases"][0]["run_dir"])
    old_images = json.loads((out/"smp/before/images.json").read_text())
    new_images = json.loads((out/"smp/case-1/images.json").read_text())
    if any(old_images[k]["sha256"] != new_images[k]["sha256"] for k in ("loader", "kernel")):
        raise SystemExit("SMP A/B guest bytes differ")
    if not before["cases"][0]["core"]["passed"] or before["cases"][0]["final"]["header"]["error"] != 8:
        raise SystemExit("The original defect was not isolated after a successful SMP core")
    for case in os_suite["cases"]:
        run = Path(case["run_dir"])
        inputs = json.loads((run/"inputs.json").read_text())
        valid = validate_guest(run/"guest", inputs["config"], case["mode"], inputs["nonce"])
        host, _ = validate_host_observations(run, case["mode"])
        if not valid["passed"] or not all(host.values()):
            raise SystemExit("OS evidence failed recomputation")
        archive("os/"+case["mode"], run, guest=True, current=True)
    archive("os/suite", os_suite["run_dir"])
    for case in boot["cases"]:
        archive("boot/"+case["case"], case["run_dir"], current=True)
    archive("boot/repeat", boot["repeat_run"], current=True)
    for i, case in enumerate(msr["cases"], 1):
        archive("msr/case-"+str(i), case["run_dir"], current=True)
    for i, case in enumerate(graphics["cases"], 1):
        archive("graphics/case-"+str(i), case["run_dir"], current=True)
    # A failed harness reset attempt is retained as a failure, not an OS/CPU pass.
    failed = ROOT/"runs/20261113T185105.356796Z-smp-init-tsc"
    if failed.is_dir():
        archive("diagnostics/reset-harness-failure", failed)
    counts = []
    for name in ("phase8-before.log", "phase8-all.log"):
        text = (ROOT/"build"/name).read_text()
        match = re.search(r"Ran (\d+) tests in", text)
        if not match or "\nOK\n" not in text or "FAILED" in text or "skipped=" in text:
            raise SystemExit("Passing unskipped baseline/final regression required")
        counts.append(int(match[1]))
    native = {}
    text = (ROOT/"build/phase8-all.log").read_text()
    decoder = json.JSONDecoder()
    for offset in re.finditer(r"(?m)^\{", text):
        try:
            item = decoder.raw_decode(text[offset.start():])[0]
        except json.JSONDecodeError:
            continue
        if item.get("physical_polled") is False and "run_dir" in item:
            archive("controller-passive", item["run_dir"])
        if not item.get("passed") or "run_dir" not in item:
            continue
        checks = item.get("results", {}).get("native_checks")
        if checks is not None:
            for name, suffix in (("backend", "gpu-backend"), ("bridge", "gpu-guest-bridge"),
                                 ("queue", "gpu-command-queue"), ("texture", "gpu-texture")):
                if Path(item["run_dir"]).name.endswith(suffix):
                    native[name] = checks
                    archive("native/"+name, item["run_dir"])
    if native != {"backend": 171, "bridge": 27, "queue": 22, "texture": 22}:
        raise SystemExit("Native GPU checks incomplete")
    for name in ("phase8-before.log", "phase8-all.log", "phase8-qemu-build.log", "phase8-qemu-build-first-error.log",
                 "phase8-smp-before.log", "phase8-smp-after.log", "phase8-smp-before.json", "phase8-smp-suite.json",
                 "phase8-smp-first.log", "phase8-smp-second.log", "phase8-smp-third.log", "phase8-smp-fourth.log",
                 "phase8-new-tests.log", "phase8-os-before.json", "phase8-boot-before.json",
                 "phase8-graphics-before.json", "phase8-msr-before.json"):
        shutil.copyfile(ROOT/"build"/name, out/name)
    for path, name in (("build/phase6-suite.json", "os-suite.json"), ("build/phase3-boot-suite.json", "boot-suite.json"),
                       ("build/phase7-msr-suite.json", "msr-suite.json"), ("build/graphics-suite.json", "graphics-suite.json")):
        shutil.copyfile(ROOT/path, out/name)
    previous = json.loads((ROOT/"evidence/phase7/manifest.json").read_text())
    if sha256(ROOT/"build/phase8-baseline/qemu-system-x86_64.exe") != previous["qemu_after_sha256"]:
        raise SystemExit("Phase 7 binary copy changed")
    phase5 = json.loads((ROOT/"evidence/phase5/manifest.json").read_text())
    headless_hash = sha256(ROOT/"build/qemu/qemu-system-x86_64.exe")
    if headless_hash != phase5["headless_binary_preserved_sha256"]:
        raise SystemExit("Preserved headless QEMU changed")
    main_commit = subprocess.check_output(["git", "rev-parse", "main"], cwd=ROOT, text=True).strip()
    if main_commit != previous["stable_main"]:
        raise SystemExit("Stable main changed")
    suffixes = {".py", ".asm", ".inc", ".json", ".ps1", ".sh", ".patch", ".c", ".h", ".fragment"}
    sources = [p for folder in ("ps5lab", "guest", "scripts", "qemu-overlay", "configs", "tests", "gpu")
               for p in (ROOT/folder).rglob("*") if p.is_file() and p.suffix in suffixes]
    manifest = {"base_commit": "20ca6cd73e95075268de5e85db71bdd328021f2e", "branch": "experimental/phase3-boot",
        "stable_main": main_commit, "qemu_source_commit": "98b060da3a4f92b2a994ead5b16a87e783baf77c",
        "qemu_before_sha256": previous["qemu_after_sha256"], "qemu_after_sha256": qemu_hash,
        "headless_qemu_preserved_sha256": headless_hash,
        "host": {"platform": platform.platform(), "python": platform.python_version(), "processor": platform.processor()},
        "baseline_python_qtest": counts[0], "final_python_qtest": counts[1], "smp_expectations_met": 6,
        "smp_positive_cases": 2, "smp_negative_controls": 4, "smp_already_worked_before_qemu_change": True,
        "custom_tsc_init_bug_verified_and_corrected": True, "full_reset_clears_custom_offset": True,
        "same_guest_bytes_ab": True, "os_cases": len(os_suite["cases"]), "os_persistence_verified": True,
        "synthetic_boot_cases": len(boot["cases"]), "msr_cases": len(msr["cases"]),
        "graphics_cases": len(graphics["cases"]), "native_checks": native,
        "sony_specific_compatibility_verified": False, "proprietary_images_executed": False,
        "new_physical_controller_poll": False, "standalone_guest_cpl": 0,
        "source_sha256": {p.relative_to(ROOT).as_posix(): sha256(p) for p in sources}, "selected_runs": selected,
        "executables_or_guest_images_archived": False}
    write_json(out/"manifest.json", manifest)
    print(json.dumps({"evidence": str(out), "tests_before": counts[0], "tests_after": counts[1],
        "smp_cases": 6, "qemu_sha256": qemu_hash, "same_guest_bytes_ab": True}, indent=2))


if __name__ == "__main__":
    main()
