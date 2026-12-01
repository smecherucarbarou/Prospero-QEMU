"""Compare recorded synthetic outcomes. Elapsed wall time is descriptive only."""
import argparse
import json
from pathlib import Path
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
args = parser.parse_args()
before = json.loads(args.before.read_text())
after = json.loads(args.after.read_text())
regressions = [name for name, passed in before.get("milestones", {}).items()
               if passed and not after.get("milestones", {}).get(name)]
if before.get("passed") and not after.get("passed"):
    regressions.append("overall outcome")
result = {"scope": "synthetic outcomes only", "regressions": regressions,
          "profile_equal": before.get("profile") == after.get("profile"),
          "qemu_version_changed": before.get("qemu_version") != after.get("qemu_version"),
          "cpuid_changed": before.get("cpuid") != after.get("cpuid"),
          "elapsed_wall_seconds_before": before.get("elapsed_wall_seconds"),
          "elapsed_wall_seconds_after": after.get("elapsed_wall_seconds"),
          "performance_note": "Whole-launch wall time; not a PS5 performance measurement"}
print(json.dumps(result, indent=2))
sys.exit(1 if regressions else 0)
