import ctypes
import unittest
from ps5lab.windows_input_diagnostics import BluetoothDeviceInfo, BluetoothSearch, RawDevice, GUID


class DiagnosticsABITests(unittest.TestCase):
    def test_bluetooth_device_win64_layout(self):
        self.assertEqual(ctypes.sizeof(GUID), 16)
        self.assertEqual(ctypes.sizeof(BluetoothDeviceInfo), 560)
        self.assertEqual(BluetoothDeviceInfo.name.offset, 64)
        self.assertEqual(BluetoothDeviceInfo.connected.offset, 20)

    @unittest.skipUnless(ctypes.sizeof(ctypes.c_void_p) == 8, "Win64 layout")
    def test_search_and_raw_list_win64_layout(self):
        self.assertEqual(ctypes.sizeof(BluetoothSearch), 40)
        self.assertEqual(BluetoothSearch.radio.offset, 32)
        self.assertEqual(ctypes.sizeof(RawDevice), 16)
