"""Windows XInput capture and transport-neutral gamepad events.

No PS5 USB/Bluetooth identity or HID report is claimed. Constructing the native
driver only loads/binds the system DLL; physical polling is an explicit call.
"""
from dataclasses import dataclass
import ctypes
import math
import os

ERROR_DEVICE_NOT_CONNECTED = 1167
BUTTONS = {
    0x0001: "dpad_up", 0x0002: "dpad_down", 0x0004: "dpad_left", 0x0008: "dpad_right",
    0x0010: "start", 0x0020: "back", 0x0040: "left_thumb", 0x0080: "right_thumb",
    0x0100: "left_shoulder", 0x0200: "right_shoulder",
    0x1000: "south", 0x2000: "east", 0x4000: "west", 0x8000: "north",
}


class XInputGamepad(ctypes.Structure):
    _fields_ = [("buttons", ctypes.c_uint16), ("left_trigger", ctypes.c_uint8),
                ("right_trigger", ctypes.c_uint8), ("left_x", ctypes.c_int16),
                ("left_y", ctypes.c_int16), ("right_x", ctypes.c_int16), ("right_y", ctypes.c_int16)]


class XInputState(ctypes.Structure):
    _fields_ = [("packet_number", ctypes.c_uint32), ("gamepad", XInputGamepad)]


@dataclass(frozen=True)
class RawGamepad:
    packet_number: int = 0
    buttons: int = 0
    left_trigger: int = 0
    right_trigger: int = 0
    left_x: int = 0
    left_y: int = 0
    right_x: int = 0
    right_y: int = 0

    def __post_init__(self):
        if not 0 <= self.packet_number <= 0xFFFFFFFF or not 0 <= self.buttons <= 0xFFFF:
            raise ValueError("Invalid XInput packet/button range")
        if not all(0 <= value <= 255 for value in (self.left_trigger, self.right_trigger)):
            raise ValueError("Invalid XInput trigger range")
        if not all(-32768 <= value <= 32767 for value in (self.left_x, self.left_y, self.right_x, self.right_y)):
            raise ValueError("Invalid XInput signed axis range")


@dataclass(frozen=True)
class InputConfig:
    left_deadzone: int = 7849
    right_deadzone: int = 8689
    trigger_threshold: int = 30

    def __post_init__(self):
        if not (0 <= self.left_deadzone < 32767 and 0 <= self.right_deadzone < 32767
                and 0 <= self.trigger_threshold < 255):
            raise ValueError("Invalid deadzone/threshold")


@dataclass(frozen=True)
class GamepadState:
    connected: bool = False
    buttons: frozenset[str] = frozenset()
    left_stick: tuple[float, float] = (0.0, 0.0)
    right_stick: tuple[float, float] = (0.0, 0.0)
    triggers: tuple[float, float] = (0.0, 0.0)
    dpad: tuple[int, int] = (0, 0)
    packet_number: int | None = None
    timestamp_ns: int = 0


@dataclass(frozen=True)
class InputEvent:
    kind: str
    state: GamepadState
    pressed: frozenset[str] = frozenset()
    released: frozenset[str] = frozenset()


def radial_stick(x, y, deadzone):
    nx, ny = x / (32767 if x >= 0 else 32768), y / (32767 if y >= 0 else 32768)
    magnitude = math.hypot(nx, ny)
    threshold = deadzone / 32767
    if magnitude <= threshold:
        return (0.0, 0.0)
    scaled = min(1.0, (magnitude - threshold) / (1 - threshold))
    return (nx / magnitude * scaled, ny / magnitude * scaled)


def normalize(raw, timestamp_ns, config=InputConfig()):
    buttons = frozenset(name for mask, name in BUTTONS.items() if raw.buttons & mask)
    threshold = config.trigger_threshold
    triggers = tuple(max(0.0, (value - threshold) / (255 - threshold))
                     for value in (raw.left_trigger, raw.right_trigger))
    return GamepadState(True, buttons,
        radial_stick(raw.left_x, raw.left_y, config.left_deadzone),
        radial_stick(raw.right_x, raw.right_y, config.right_deadzone), triggers,
        (int("dpad_right" in buttons) - int("dpad_left" in buttons),
         int("dpad_up" in buttons) - int("dpad_down" in buttons)), raw.packet_number, timestamp_ns)


class XInputError(RuntimeError):
    def __init__(self, code):
        self.code = code
        super().__init__(f"XInputGetState failed with Windows error {code}")


class XInputBackend:
    """Native backend. No device query occurs before read() is invoked."""

    def __init__(self, library=None):
        if library is None:
            if os.name != "nt":
                raise OSError("XInput backend requires Windows")
            errors = []
            for name in ("xinput1_4.dll", "xinput9_1_0.dll"):
                try:
                    library = ctypes.WinDLL(name, winmode=0x800)  # system32 only
                    self.dll_name = name
                    break
                except OSError as exc:
                    errors.append(str(exc))
            else:
                raise OSError("No system XInput library: " + "; ".join(errors))
        else:
            self.dll_name = "injected-test-library"
        self.library = library
        self.get_state = library.XInputGetState
        self.get_state.argtypes = [ctypes.c_uint32, ctypes.POINTER(XInputState)]
        self.get_state.restype = ctypes.c_uint32

    def read(self, index):
        if not 0 <= index <= 3:
            raise ValueError("XInput slot must be 0..3")
        state = XInputState()
        result = self.get_state(index, ctypes.byref(state))
        if result == ERROR_DEVICE_NOT_CONNECTED:
            return None
        if result:
            raise XInputError(result)
        pad = state.gamepad
        return RawGamepad(state.packet_number, pad.buttons, pad.left_trigger, pad.right_trigger,
                          pad.left_x, pad.left_y, pad.right_x, pad.right_y)


class ControllerPoller:
    def __init__(self, backend, slot=0, config=InputConfig()):
        if not 0 <= slot <= 3:
            raise ValueError("XInput slot must be 0..3")
        self.backend, self.slot, self.config = backend, slot, config
        self.state = GamepadState()

    def poll(self, timestamp_ns):
        raw = self.backend.read(self.slot)
        previous = self.state
        if raw is None:
            self.state = GamepadState(timestamp_ns=timestamp_ns)
            return [InputEvent("disconnected", self.state, released=previous.buttons)] if previous.connected else []
        if previous.connected and raw.packet_number == previous.packet_number:
            return []
        self.state = normalize(raw, timestamp_ns, self.config)
        events = []
        if not previous.connected:
            events.append(InputEvent("connected", self.state))
        if (not previous.connected or self.state.buttons != previous.buttons
            or self.state.left_stick != previous.left_stick or self.state.right_stick != previous.right_stick
            or self.state.triggers != previous.triggers):
            events.append(InputEvent("state", self.state, self.state.buttons - previous.buttons,
                                     previous.buttons - self.state.buttons))
        return events
