import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.firmware import inspect_firmware
from ps5lab.harness import ROOT, write_json

parser = argparse.ArgumentParser(description="Read-only firmware inspection; never decrypts or boots")
parser.add_argument("--directory", type=Path, default=ROOT / "firmware")
parser.add_argument("--metadata-xml", type=Path, default=ROOT / "third_party/ps5-official-firmware-list/updatelists/updatelist.2026_0717.13.60.00.xml")
parser.add_argument("--output", type=Path, default=ROOT / "evidence/iteration-002/firmware-analysis.json")
args = parser.parse_args()
files = sorted(p for p in args.directory.rglob("*") if p.is_file() and p.suffix.lower() == ".pup")
if not files:
    raise SystemExit("No PUP file found")
args.output.parent.mkdir(parents=True, exist_ok=True)
reports = [inspect_firmware(path, args.metadata_xml) for path in files]
write_json(args.output, reports)
print(json.dumps([{k: report[k] for k in ("file", "size", "sha256_before", "identity", "original_unchanged")} for report in reports], indent=2))
