"""Offline evidence grading; Bluetooth metadata is not XInput input capture."""
import json
import math
from pathlib import Path
from .controller import BUTTONS


def assess_capture(report, events):
    pressed, released = set(), set()
    ranges = {name: [None, None] for name in ("left_x", "left_y", "right_x", "right_y", "left_trigger", "right_trigger")}
    states = 0; disconnected = False; reconnected = False; actual = False
    independent_left = independent_right = False
    previous = set()
    for event in events:
        state = event["state"]
        if event["kind"] == "disconnected":
            disconnected = True; released.update(previous); previous.clear(); continue
        if not state["connected"]: continue
        if event["kind"] == "connected" and disconnected: reconnected = True
        buttons = set(state["buttons"])
        if not buttons <= set(BUTTONS.values()): raise ValueError("Unknown canonical control in saved capture")
        values = (*state["left_stick"], *state["right_stick"], *state["triggers"])
        if len(values) != 6 or not all(type(v) in (int, float) and math.isfinite(v) for v in values):
            raise ValueError("Invalid saved axis values")
        if any(not -1 <= v <= 1 for v in values[:4]) or any(not 0 <= v <= 1 for v in values[4:]):
            raise ValueError("Saved normalized axes outside contract")
        states += 1; pressed.update(buttons); released.update(previous - buttons); previous = buttons
        actual |= bool(buttons) or any(abs(v) > 0.1 for v in values)
        for name, value in zip(ranges, values):
            low, high = ranges[name]
            ranges[name] = [value if low is None else min(low, value), value if high is None else max(high, value)]
        independent_left |= values[4] >= .8 and values[5] <= .1
        independent_right |= values[5] >= .8 and values[4] <= .1
    checks = {name: name in pressed and name in released for name in BUTTONS.values()}
    checks.update({name: low is not None and low <= (-.5 if "trigger" not in name else .05)
                          and high >= (.5 if "trigger" not in name else .95) for name, (low,high) in ranges.items()})
    checks["independent_triggers"] = independent_left and independent_right
    return {"physical_attempt_recorded": report.get("physical_polled") is True,
            "xinput_detection_in_capture": states > 0, "connected_state_records": states,
            "actual_input_observed": actual, "controls_verified": checks,
            "controls_missing_evidence": [name for name,passed in checks.items() if not passed],
            "full_control_coverage": bool(states) and all(checks.values()),
            "disconnect_observed": disconnected, "reconnect_observed": reconnected,
            "normalized_axis_ranges_from_events": ranges,
            "ps5_guest_device_emulation_verified": False,
            "scope": "Saved canonical XInput events only; no new hardware polling and no DualSense protocol claim"}


def assess_directory(directory):
    directory = Path(directory)
    report = json.loads((directory / "report.json").read_text(encoding="utf-8-sig"))
    events = [json.loads(line) for line in (directory / "events.jsonl").read_text(encoding="utf-8").splitlines() if line.strip()]
    return assess_capture(report, events)
