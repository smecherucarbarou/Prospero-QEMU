"""Bind an independent Computer Use observation to the exact successful QEMU run."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from ps5lab.harness import ROOT,write_json,sha256
parser=argparse.ArgumentParser(description=__doc__);parser.add_argument("run_dir",type=Path)
args=parser.parse_args();run=args.run_dir.resolve(strict=True)
if not run.is_relative_to(ROOT/"runs"):raise SystemExit("Expected an owned run directory")
report=json.loads((run/"report.json").read_text());obs=json.loads((run/"ui-observation.json").read_text())
launch=json.loads((run/"launch.json").read_text())
expected_app="process:"+str(Path(launch["argv"][0]))
if not (report["passed"] and report["display_backend"]=="sdl" and obs["observed"] is True and obs["pid"]==report["pid"]
        and obs["window"]["app"].casefold()==expected_app.casefold() and "PS5LAB Framebuffer" in obs["window"]["title"]):
    raise SystemExit("UI observation does not match the successful SDL run")
shot=run/obs["screenshot_file"]
if shot.parent!=run or sha256(shot)!=obs["screenshot_sha256"]:raise SystemExit("UI screenshot hash/path mismatch")
result={"window_visually_verified":True,"guest_pixels_visible":True,"run_dir":str(run),"pid":report["pid"],
    "qemu_sha256":launch["qemu_sha256"],
    "automated_report_sha256":sha256(run/"report.json"),"ui_observation_sha256":sha256(run/"ui-observation.json"),
    "screenshot_file":shot.name,"screenshot_sha256":sha256(shot),
    "scope":"Independent UI observation combined with successful guest VRAM/scanout validation"}
write_json(run/"window-verification.json",result);print(json.dumps(result,indent=2))
