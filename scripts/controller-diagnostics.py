"""Passive Windows metadata by default; physical slot polling is explicit."""
import argparse
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.controller import XInputBackend
from ps5lab.windows_input_diagnostics import bluetooth_xbox_metadata, raw_gamepad_metadata
from ps5lab.harness import new_run, write_json

def collect_report(physical_slots=False,backend_factory=XInputBackend):
    report={"changed_pairing_or_drivers":False,"physical_polled":physical_slots,
        "note":"Cached Bluetooth/Raw Input metadata is not observed input or proof of guest emulation"}
    for name,function in (("bluetooth_xbox",bluetooth_xbox_metadata),("raw_gamepads",raw_gamepad_metadata)):
        try:report[name]=function()
        except Exception as exc:report[name+"_error"]=str(exc)
    driver=backend_factory()
    report["xinput_binding"]={"dll":driver.dll_name,"bound":True}
    report["xinput_slots"]=([{ "slot":slot,"connected":driver.read(slot) is not None} for slot in range(4)]
        if physical_slots else None)
    report["xinput_slot_scope"]="queried after explicit connection authorization" if physical_slots else "not polled"
    return report

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--physical-slots",action="store_true",help="Only after user confirms a new physical test")
    args=parser.parse_args()
    run=new_run("controller-diagnostics")
    report=collect_report(args.physical_slots)
    write_json(run/"report.json",report)
    print(json.dumps({"run_dir":str(run),**report},indent=2))

if __name__=="__main__":main()
