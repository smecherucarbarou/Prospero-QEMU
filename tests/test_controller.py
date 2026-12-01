import ctypes
import math
from types import SimpleNamespace
import unittest
from ps5lab.controller import (BUTTONS, ControllerPoller, InputConfig, RawGamepad, XInputBackend,
    XInputError, XInputGamepad, XInputState, normalize)


class SequenceBackend:
    def __init__(self, values): self.values = iter(values)
    def read(self, slot): return next(self.values)


class FakeCall:
    def __init__(self, code=0): self.code, self.calls = code, []
    def __call__(self, slot, output):
        self.calls.append(slot)
        state = ctypes.cast(output, ctypes.POINTER(XInputState)).contents
        state.packet_number = 7
        state.gamepad.buttons = 0x1000
        state.gamepad.left_trigger = 255
        state.gamepad.right_y = -32768
        return self.code


class ControllerTests(unittest.TestCase):
    def test_fixed_width_windows_abi(self):
        self.assertEqual(ctypes.sizeof(XInputGamepad), 12)
        self.assertEqual(ctypes.sizeof(XInputState), 16)
        self.assertEqual(XInputState.gamepad.offset, 4)

    def test_binding_does_not_poll_physical_hardware(self):
        call = FakeCall()
        backend = XInputBackend(SimpleNamespace(XInputGetState=call))
        self.assertEqual(call.calls, [])
        raw = backend.read(2)
        self.assertEqual(call.calls, [2])
        self.assertEqual((raw.packet_number, raw.buttons, raw.left_trigger, raw.right_y), (7, 0x1000, 255, -32768))

    def test_disconnect_distinct_from_unexpected_error(self):
        backend = XInputBackend(SimpleNamespace(XInputGetState=FakeCall(1167)))
        self.assertIsNone(backend.read(0))
        backend = XInputBackend(SimpleNamespace(XInputGetState=FakeCall(5)))
        with self.assertRaises(XInputError): backend.read(0)

    def test_all_documented_buttons_map_individually(self):
        for mask, name in BUTTONS.items():
            with self.subTest(name=name):
                self.assertEqual(normalize(RawGamepad(buttons=mask), 1).buttons, frozenset([name]))
        self.assertFalse(normalize(RawGamepad(buttons=0xC00), 1).buttons)

    def test_stick_signed_endpoints_and_y_up(self):
        for value, expected in ((32767, 1), (-32768, -1)):
            state = normalize(RawGamepad(left_x=value, right_y=value), 1)
            self.assertAlmostEqual(state.left_stick[0], expected)
            self.assertAlmostEqual(state.right_stick[1], expected)

    def test_radial_deadzone_and_diagonal_clamp(self):
        state = normalize(RawGamepad(left_x=7849, right_y=8689), 1)
        self.assertEqual(state.left_stick, (0, 0))
        self.assertEqual(state.right_stick, (0, 0))
        diagonal = normalize(RawGamepad(left_x=32767, left_y=32767), 1).left_stick
        self.assertAlmostEqual(math.hypot(*diagonal), 1)
        self.assertAlmostEqual(diagonal[0], diagonal[1])

    def test_independent_triggers_and_threshold(self):
        state = normalize(RawGamepad(left_trigger=30, right_trigger=255), 1)
        self.assertEqual(state.triggers, (0, 1))
        state = normalize(RawGamepad(left_trigger=255, right_trigger=0), 1)
        self.assertEqual(state.triggers, (1, 0))

    def test_dpad_combinations_and_conflicts(self):
        self.assertEqual(normalize(RawGamepad(buttons=0x9), 1).dpad, (1, 1))
        self.assertEqual(normalize(RawGamepad(buttons=0xF), 1).dpad, (0, 0))

    def test_connection_events_releases_and_neutral_disconnect(self):
        poller = ControllerPoller(SequenceBackend([None, RawGamepad(1, 0x1000, 255, 255, 32767),
                                                   RawGamepad(1, 0x1000), None, RawGamepad(1)]))
        self.assertEqual(poller.poll(0), [])
        self.assertEqual([e.kind for e in poller.poll(1)], ["connected", "state"])
        self.assertEqual(poller.poll(2), [])
        disconnected = poller.poll(3)[0]
        self.assertEqual(disconnected.kind, "disconnected")
        self.assertEqual(disconnected.released, frozenset(["south"]))
        self.assertFalse(poller.state.connected)
        self.assertEqual(poller.state.triggers, (0, 0))
        self.assertEqual(poller.state.left_stick, (0, 0))
        self.assertEqual([e.kind for e in poller.poll(4)], ["connected", "state"])

    def test_packet_wrap_and_button_release(self):
        poller = ControllerPoller(SequenceBackend([RawGamepad(0xFFFFFFFF, 0x1000), RawGamepad(0)]))
        poller.poll(1)
        events = poller.poll(2)
        self.assertEqual(events[0].released, frozenset(["south"]))

    def test_invalid_slots_and_ranges_rejected(self):
        with self.assertRaises(ValueError): ControllerPoller(None, 4)
        with self.assertRaises(ValueError): RawGamepad(left_x=-32769)
        with self.assertRaises(ValueError): RawGamepad(right_trigger=256)
        with self.assertRaises(ValueError): InputConfig(trigger_threshold=255)
        backend = XInputBackend(SimpleNamespace(XInputGetState=FakeCall()))
        with self.assertRaises(ValueError): backend.read(-1)
