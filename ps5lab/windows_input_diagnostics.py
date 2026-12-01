"""Read-only Windows connection metadata; no pairing, driver changes or output reports."""
import ctypes as c
import os
import struct
import uuid


class BluetoothDeviceInfo(c.Structure):
    _fields_ = [("size", c.c_uint32), ("address", c.c_uint64), ("device_class", c.c_uint32),
                ("connected", c.c_int32), ("remembered", c.c_int32), ("authenticated", c.c_int32),
                ("last_seen", c.c_uint16 * 8), ("last_used", c.c_uint16 * 8), ("name", c.c_uint16 * 248)]


class BluetoothSearch(c.Structure):
    _fields_ = [("size", c.c_uint32), ("authenticated", c.c_int32), ("remembered", c.c_int32),
                ("unknown", c.c_int32), ("connected", c.c_int32), ("issue_inquiry", c.c_int32),
                ("timeout", c.c_uint8), ("radio", c.c_void_p)]


class RawDevice(c.Structure):
    _fields_ = [("handle", c.c_void_p), ("kind", c.c_uint32)]


class GUID(c.Structure):
    _fields_ = [("data1", c.c_uint32), ("data2", c.c_uint16), ("data3", c.c_uint16), ("data4", c.c_uint8 * 8)]


def installed_services(api, device):
    api.BluetoothEnumerateInstalledServices.argtypes = [c.c_void_p, c.POINTER(BluetoothDeviceInfo),
        c.POINTER(c.c_uint32), c.POINTER(GUID)]
    api.BluetoothEnumerateInstalledServices.restype = c.c_uint32
    count = c.c_uint32()
    code = api.BluetoothEnumerateInstalledServices(None, c.byref(device), c.byref(count), None)
    if code not in (0, 234): return {"error_code": code}
    if count.value > 256: raise ValueError("Unexpected Bluetooth service count")
    if not count.value: return []
    services = (GUID * count.value)()
    code = api.BluetoothEnumerateInstalledServices(None, c.byref(device), c.byref(count), services)
    if code: return {"error_code": code}
    return [str(uuid.UUID(bytes_le=bytes(service))) for service in services[:count.value]]


def bluetooth_xbox_metadata():
    if os.name != "nt": raise OSError("Windows required")
    api = c.WinDLL("BluetoothAPIs.dll", winmode=0x800, use_last_error=True)
    api.BluetoothFindFirstDevice.argtypes = [c.POINTER(BluetoothSearch), c.POINTER(BluetoothDeviceInfo)]
    api.BluetoothFindFirstDevice.restype = c.c_void_p
    api.BluetoothFindNextDevice.argtypes = [c.c_void_p, c.POINTER(BluetoothDeviceInfo)]
    api.BluetoothFindNextDevice.restype = c.c_int32
    api.BluetoothFindDeviceClose.argtypes = [c.c_void_p]
    api.BluetoothFindDeviceClose.restype = c.c_int32
    search = BluetoothSearch(c.sizeof(BluetoothSearch), 1, 1, 1, 1, 0, 0, None)
    device = BluetoothDeviceInfo(); device.size = c.sizeof(device)
    handle = api.BluetoothFindFirstDevice(c.byref(search), c.byref(device))
    result = []
    if not handle:
        error = c.get_last_error()
        if error != 259: raise OSError(error, "BluetoothFindFirstDevice failed")
        return result
    try:
        while True:
            name = bytes(device.name).decode("utf-16-le").split("\0", 1)[0]
            if "xbox" in name.lower():
                result.append({"name": name, "connected": bool(device.connected),
                    "remembered": bool(device.remembered), "authenticated": bool(device.authenticated),
                    "enabled_services": installed_services(api, device)})
            device = BluetoothDeviceInfo(); device.size = c.sizeof(device)
            if not api.BluetoothFindNextDevice(handle, c.byref(device)):
                error = c.get_last_error()
                if error != 259: raise OSError(error, "BluetoothFindNextDevice failed")
                break
    finally:
        api.BluetoothFindDeviceClose(handle)
    return result


def raw_gamepad_metadata():
    if os.name != "nt": raise OSError("Windows required")
    api = c.WinDLL("user32.dll", winmode=0x800, use_last_error=True)
    api.GetRawInputDeviceList.argtypes = [c.POINTER(RawDevice), c.POINTER(c.c_uint32), c.c_uint32]
    api.GetRawInputDeviceList.restype = c.c_uint32
    api.GetRawInputDeviceInfoW.argtypes = [c.c_void_p, c.c_uint32, c.c_void_p, c.POINTER(c.c_uint32)]
    api.GetRawInputDeviceInfoW.restype = c.c_uint32
    count = c.c_uint32()
    if api.GetRawInputDeviceList(None, c.byref(count), c.sizeof(RawDevice)) == 0xFFFFFFFF:
        raise c.WinError(c.get_last_error())
    if count.value > 4096: raise ValueError("Unexpected raw-input device count")
    devices = (RawDevice * count.value)()
    actual = api.GetRawInputDeviceList(devices, c.byref(count), c.sizeof(RawDevice))
    if actual == 0xFFFFFFFF: raise c.WinError(c.get_last_error())
    result = []
    for device in devices[:actual]:
        if device.kind != 2: continue
        info = (c.c_uint32 * 8)(); info[0] = 32
        size = c.c_uint32(32)
        if api.GetRawInputDeviceInfoW(device.handle, 0x2000000B, info, c.byref(size)) == 0xFFFFFFFF:
            raise c.WinError(c.get_last_error())
        vendor, product, version, page, usage = struct.unpack_from("<IIIHH", bytes(info), 8)
        if page == 1 and usage in (4, 5):
            result.append({"vendor_id": vendor, "product_id": product, "version": version,
                           "usage_page": page, "usage": usage})
    return result
