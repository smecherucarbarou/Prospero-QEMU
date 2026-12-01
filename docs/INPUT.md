# Host input foundation

Phase 5 makes `controller-diagnostics.py` passive by default: cached Bluetooth
and Raw Input metadata plus DLL binding, without XInput slot polling. The
`--physical-slots` option is reserved for a user-authorized physical test. No
new controller test was performed for the graphics milestone. The previous
physical attempt remains unverified for received input, as described below.

Phase 4 adds an offline evidence grader, `scripts/audit-controller-capture.py`.
It confirms the prior physical attempt (448 polls over about 45 seconds) but no
received XInput events. Buttons, independent triggers, sticks and D-pad therefore
remain physically unverified. It separates detection, observed input, complete
control coverage and guest-device emulation. No new connection or physical poll
was requested. New captures include `coverage.json`; a connection alone no longer
gives the capture command a successful input-observation exit status. Existing
mapping/deadzones and the native driver are preserved.

`ps5lab/controller.py` implements a transport-neutral state/event layer backed by
Windows XInput. The system DLL is loaded from System32 only; `xinput1_4.dll` is
preferred, with `xinput9_1_0.dll` fallback. Binding the DLL does not query a device.
Actual `XInputGetState` calls occur only during explicit physical testing.

The ABI, four controller slots, unsigned packet counter, signed sticks, separate
8-bit triggers and button bits follow Microsoft's
[XINPUT_GAMEPAD](https://learn.microsoft.com/en-us/windows/win32/api/xinput/ns-xinput-xinput_gamepad),
[XINPUT_STATE](https://learn.microsoft.com/en-us/windows/win32/api/xinput/ns-xinput-xinput_state)
and [XInputGetState](https://learn.microsoft.com/en-us/windows/win32/api/xinput/nf-xinput-xinputgetstate)
contracts. Unexpected Windows errors propagate; only error 1167 is interpreted
as disconnected. The ABI is checked with injected fake functions, without
polling hardware in unit tests.

| Xbox control | Canonical intent | Future PS5 semantic mapping |
| --- | --- | --- |
| A / B / X / Y | south / east / west / north | Cross / Circle / Square / Triangle |
| LB / RB | left/right shoulder | L1 / R1 |
| LT / RT | independent normalized axes | L2 / R2 |
| Stick clicks | left/right thumb | L3 / R3 |
| Menu / View | start / back | Options / Create |
| D-pad | four buttons plus signed pair | Direction controls |

The future mapping column is an application-level intent, **not** an implemented
DualSense HID report, USB descriptor or authenticated PS5 device. Xbox/Guide,
touchpad, gyro, adaptive triggers, audio and haptics are not supplied by this
implementation. Classic documented XInput does not expose all of those inputs.

Sticks use radial deadzones (7,849 left / 8,689 right), symmetric endpoint
normalization for -32,768 and 32,767, diagonal unit-length clamping and positive
Y **up**. A future HID encoder must perform its own coordinate conversion.
Triggers are independent, with threshold 30 and normalized remainder 0..1.
These are explicit host normalization policies; they are configurable and do
not claim PS5 hardware calibration.

The poller emits connection, state and disconnection events. Packet numbers are
compared for equality, so wraparound is supported. Disconnect produces a neutral
state and release events for held buttons, avoiding stuck buttons after device
loss. A reconnect with the same packet number still emits connection/state.
The capture script polls at approximately 125 Hz while connected and 10 Hz while
disconnected, with monotonic timestamps and bounded duration.

## Physical test procedure and limits

The user must be notified and confirm connection before physical polling. The
required Romanian notification was sent after offline tests passed; the user
confirmed Bluetooth. Metadata-only driver binding was verified before that
confirmation and was not labeled a physical controller pass.

```powershell
python scripts/controller.py                  # bind DLL; no physical poll
python scripts/controller-diagnostics.py      # after connection confirmation
python scripts/controller.py --physical --duration 45 --slot 0
```

The diagnostics read classic Bluetooth connection flags, Raw Input gamepad
metadata and four XInput connection states. They do not change pairing, drivers,
services or controller firmware. Bluetooth device-cache flags have a narrower
scope than all BLE state. Hardware addresses and device-instance paths are not
included in the saved report.

The first physical attempt reported an active/paired/authenticated Xbox Bluetooth
connection, but no Raw Input gamepad and no connected XInput slot. The 45-second
capture contained no controller events. This is a **failed detection attempt**,
not proof of working Bluetooth input. It does not establish a root cause in
the controller, adapter or Windows driver. The user was offered a micro-USB data
cable test to separate the transport issue from the input implementation.
See the latest iteration report for any subsequent physical result.

A later metadata check found the controller remembered/authenticated but
disconnected, with HID service `00001124-0000-1000-8000-00805f9b34fb` already
enabled. No service installation or driver modification was justified by that
evidence. The user could not reconnect it and asked development to continue
with the existing setup; no further connection prompt or unverified physical
pass was substituted for observed input.

The HID service ID is defined in Microsoft's
[`bthdef.h`](https://github.com/microsoft/win32metadata/blob/main/generation/WinSDK/RecompiledIdlHeaders/shared/bthdef.h);
the installed-service query follows
[`BluetoothEnumerateInstalledServices`](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothapis/nf-bluetoothapis-bluetoothenumerateinstalledservices).
An enabled service alone is not evidence of received controller reports.

For a complete physical check, record all 14 mapped buttons, independent trigger
travel, both stick axes in both directions, and disconnect/reconnect behavior.
Each item must be reported as observed or untested. Synthetic tests validate
mapping logic but cannot substitute for those physical observations. XInput
itself does not establish the exact controller model; the Xbox One S model is
user-provided information. No PS5 guest input interface is connected yet.
