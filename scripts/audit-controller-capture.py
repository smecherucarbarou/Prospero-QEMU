"""Grade saved physical test evidence without connecting/polling a controller."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT, sha256, write_json
from ps5lab.input_evidence import assess_directory

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--capture",type=Path,default=ROOT / "evidence/iteration-002/controller-physical")
parser.add_argument("--output",type=Path,default=ROOT / "build/phase4/controller-evidence.json")
args=parser.parse_args()
result=assess_directory(args.capture)
result["source_files"]={p.name:sha256(p) for p in args.capture.iterdir() if p.is_file()}
args.output.parent.mkdir(parents=True,exist_ok=True); write_json(args.output,result)
print(json.dumps(result,indent=2))
