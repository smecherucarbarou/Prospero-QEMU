import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.smp import run_smp
from ps5lab.harness import ROOT, write_json

p = argparse.ArgumentParser(description="Execute an independently authored two-vCPU architectural guest")
p.add_argument("--qemu", default="build/qemu-display/qemu-system-x86_64.exe")
p.add_argument("--baseline", action="store_true")
p.add_argument("--core-only", action="store_true")
p.add_argument("--one", action="store_true")
a = p.parse_args()
cases = []
cases.append(run_smp(a.qemu, check_tsc=not a.core_only, expected_error=8 if a.baseline else 0, label="init-tsc",
                     reset_once=not a.core_only))
if not a.one and not a.baseline and not a.core_only:
    cases += [run_smp(a.qemu, check_tsc=False, thread="single", ap_id=1, label="single-thread"),
              run_smp(a.qemu, mode=1, expected_error=1, label="no-sipi"),
              run_smp(a.qemu, mode=2, expected_error=3, label="wrong-target"),
              run_smp(a.qemu, mode=3, expected_error=2, label="shared-gs"),
              run_smp(a.qemu, mode=4, expected_error=4, label="no-eoi")]
r = {"passed": all(c["passed"] for c in cases), "cases": cases, "baseline": a.baseline}
name = "build/phase8-smp-before.json" if a.baseline else "build/phase8-smp-suite.json"
write_json(ROOT/name, r)
print(json.dumps(r, indent=2))
sys.exit(0 if r["passed"] else 1)
