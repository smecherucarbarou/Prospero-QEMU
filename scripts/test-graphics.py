"""Automated graphical scanout checks; SDL visibility is verified separately."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.graphics import GraphicsMode,run_graphics
from ps5lab.harness import ROOT,write_json
parser=argparse.ArgumentParser(description=__doc__);parser.add_argument("--qemu")
args=parser.parse_args();results=[]
for mode,attached in ((GraphicsMode(),True),(GraphicsMode(800,600,800),True),(GraphicsMode(),False)):
    report,run=run_graphics(mode,qemu=args.qemu,attach=attached,vulkan=attached)
    results.append({"mode":{"width":mode.width,"height":mode.height,"stride":mode.stride},"device_attached":attached,
        "passed":report["passed"],"run_dir":str(run)})
summary={"passed":all(row["passed"] for row in results),"cases":results,
    "scope":"Guest-authored pixels, direct physical readback, QMP scanout and optional Vulkan transfer; not UI visibility"}
write_json(ROOT/"build/graphics-suite.json",summary)
print(json.dumps(summary,indent=2));sys.exit(0 if summary["passed"] else 1)
