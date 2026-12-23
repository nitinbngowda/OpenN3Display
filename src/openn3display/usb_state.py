# SPDX-License-Identifier: GPL-3.0-or-later
"""Find the goggles on USB without ADB, admin rights or a special driver.

Windows lists every USB device it has ever seen in the registry; cfgmgr32 says
which of them are plugged in now. Reading both takes a few milliseconds.
"""

from __future__ import annotations

import sys
from typing import Callable, Iterator, Literal

UsbState = Literal["absent", "no_interface", "needs_driver", "ready", "unknown"]

_ENUM = r"SYSTEM\CurrentControlSet\Enum\USB"
_GOGGLES = "VID_2CA3&PID_0020"
_CONTROL = f"{_GOGGLES}&MI_04"  # the interface that turns ADB on


def _instances(hardware_id: str) -> Iterator[tuple[str, str]]:
    """Yield (instance ID, bound service) for every remembered device with this ID."""
    import winreg

    try:
        root = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, rf"{_ENUM}\{hardware_id}")
    except FileNotFoundError:
        return
    with root:
        for i in range(winreg.QueryInfoKey(root)[0]):
            name = winreg.EnumKey(root, i)
            service = ""
            try:
                with winreg.OpenKey(root, name) as key:
                    service = str(winreg.QueryValueEx(key, "Service")[0])
            except OSError:
                pass  # no driver bound
            yield rf"USB\{hardware_id}\{name}", service


def _present(instance_id: str) -> bool:
    import ctypes

    node = ctypes.c_ulong()
    # CM_LOCATE_DEVNODE_NORMAL (0) finds only devices that are plugged in.
    return ctypes.windll.cfgmgr32.CM_Locate_DevNodeW(ctypes.byref(node), ctypes.c_wchar_p(instance_id), 0) == 0


def _goggles_present_linux() -> bool:
    """True if the goggles' USB device (2ca3:0020) is plugged in (sysfs; no pyusb, no root)."""
    import glob

    for vid_path in glob.glob("/sys/bus/usb/devices/*/idVendor"):
        try:
            if open(vid_path, encoding="ascii").read().strip().lower() != "2ca3":
                continue
            if open(vid_path[: -len("idVendor")] + "idProduct", encoding="ascii").read().strip().lower() == "0020":
                return True
        except OSError:
            continue
    return False


def goggles_on_usb(
    instances: Callable[[str], Iterator[tuple[str, str]]] = _instances,
    present: Callable[[str], bool] = _present,
) -> UsbState:
    """Say whether the goggles are plugged in and whether the app can turn ADB on."""
    if sys.platform != "win32" and instances is _instances:
        # Linux needs no WinUSB/driver step: the logind uaccess ACL lets the DUML trigger claim
        # MI_04, so "present" means "ready to turn ADB on".
        return "ready" if _goggles_present_linux() else "absent"
    try:
        services = [svc for ident, svc in instances(_CONTROL) if present(ident)]
        if services:
            return "ready" if any(s.lower() == "winusb" for s in services) else "needs_driver"
        return "no_interface" if any(present(ident) for ident, _ in instances(_GOGGLES)) else "absent"
    except OSError:
        return "unknown"
