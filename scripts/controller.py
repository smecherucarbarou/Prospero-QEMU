"""Driver binding is safe offline. --physical must follow user connection confirmation."""
import argparse
from dataclasses import asdict
import json
from pathlib import Path
import sys
import time
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ps5lab.controller import ControllerPoller, XInputBackend, XInputGamepad, XInputState
from ps5lab.harness import new_run, write_json
from ps5lab.input_evidence import assess_directory
import ctypes


def serializable(value):
    if isinstance(value, frozenset): return sorted(value)
    raise TypeError(type(value).__name__)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--physical", action="store_true")
    parser.add_argument("--duration", type=float, default=30)
    parser.add_argument("--slot", type=int, choices=range(4), default=0)
    args = parser.parse_args()
    if not 1 <= args.duration <= 120:
        parser.error("duration must be 1..120 seconds")
    driver = XInputBackend()
    if not args.physical:
        print(json.dumps({"dll": driver.dll_name, "binding_verified": True,
            "gamepad_struct_bytes": ctypes.sizeof(XInputGamepad), "state_struct_bytes": ctypes.sizeof(XInputState),
            "physical_polled": False, "ps5_hid_implemented": False}, indent=2))
        return 0
    run = new_run("controller-physical")
    poller = ControllerPoller(driver, args.slot)
    samples = 0
    observed = set()
    connection_events = []
    axes = {name: [None, None] for name in ("left_x", "left_y", "right_x", "right_y", "left_trigger", "right_trigger")}
    start = time.monotonic()
    with (run / "events.jsonl").open("w", encoding="utf-8") as output:
        while time.monotonic() - start < args.duration:
            events = poller.poll(time.monotonic_ns())
            samples += 1
            state = poller.state
            if state.connected:
                observed.update(state.buttons)
                values = (*state.left_stick, *state.right_stick, *state.triggers)
                for name, value in zip(axes, values):
                    low, high = axes[name]
                    axes[name] = [value if low is None else min(low, value), value if high is None else max(high, value)]
            for event in events:
                output.write(json.dumps(asdict(event), default=serializable) + "\n")
                if event.kind != "state":
                    connection_events.append(event.kind)
                    print(event.kind, flush=True)
            time.sleep(0.008 if state.connected else 0.1)
    write_json(run / "report.json", {"physical_polled": True, "slot": args.slot,
        "dll": driver.dll_name, "samples": samples, "elapsed_seconds": time.monotonic() - start,
        "connection_events": connection_events, "observed_buttons": sorted(observed), "normalized_axis_ranges": axes,
        "ps5_hid_implemented": False, "hardware_model_identification": "XInput gamepad; exact model not established by this API"})
    coverage = assess_directory(run)
    write_json(run / "coverage.json", coverage)
    print(run)
    # Connection by itself is not observed button/axis input or full coverage.
    return 0 if coverage["actual_input_observed"] else 1


if __name__ == "__main__": sys.exit(main())
