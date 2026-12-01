"""Compare existing hash-pinned logs and artifacts without starting a guest."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.boot_comparison import compare_manifest, validate_output_path
from ps5lab.harness import write_json

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("manifest", type=Path)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
validate_output_path(args.manifest, args.output)
result = compare_manifest(args.manifest)
write_json(args.output, result)
print(json.dumps({"output": str(args.output), "execution_performed": False,
    "results": [{"id": r["id"], "last_verified": r["last_verified_execution_milestone"],
                 "failures": len(r["failures"]), "fatals": len(r["fatal_observations"])} for r in result["traces"]]}, indent=2))
