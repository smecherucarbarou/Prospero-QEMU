import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, write_json
from ps5lab.msr_probe import run_probe

parser = argparse.ArgumentParser(description="Execute independent architectural MSR boundary/fault tests")
parser.add_argument("--qemu", default="build/qemu-display/qemu-system-x86_64.exe")
parser.add_argument("--baseline", action="store_true")
args = parser.parse_args()
cases = [run_probe(args.qemu, expected_success=not args.baseline)]
if not args.baseline:
    cases += [run_probe(args.qemu, "EPYC-Rome"),
              run_probe(args.qemu, "EPYC,+la57", bits=57),
              run_probe(args.qemu, strict=False, expected_success=False)]
result = {"passed": all(row["passed"] for row in cases), "baseline": args.baseline, "cases": cases}
write_json(ROOT / ("build/phase7-msr-before.json" if args.baseline else "build/phase7-msr-suite.json"), result)
print(json.dumps(result, indent=2))
sys.exit(0 if result["passed"] else 1)
