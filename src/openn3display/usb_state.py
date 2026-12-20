# SPDX-License-Identifier: GPL-3.0-or-later
"""Find the goggles on USB without ADB, admin rights or a special driver.

Windows lists every USB device it has ever seen in the registry; cfgmgr32 says
which of them are plugged in now. Reading both takes a few milliseconds.
macOS keeps the live USB tree in IOKit; ioreg exposes the same VID/PID and
product name. Drivers are handled by macOS, so a present N3 is ready to use.
"""

from __future__ import annotations

import re
import subprocess
import sys
from typing import Callable, Iterator, Literal

UsbState = Literal["absent", "no_interface", "needs_driver", "ready", "unknown"]

_ENUM = r"SYSTEM\CurrentControlSet\Enum\USB"
_GOGGLES = "VID_2CA3&PID_0020"
_CONTROL = f"{_GOGGLES}&MI_04"  # the interface that turns ADB on
_N3_VID = 0x2CA3
_N3_PID = 0x0020


def _ioreg_usb() -> str:
    """Return the live IOUSBHostDevice tree on macOS."""
    try:
        r = subprocess.run(
            ["ioreg", "-p", "IOUSB", "-l", "-w", "0", "-r", "-c", "IOUSBHostDevice"],
            capture_output=True,
            text=True,
            timeout=2.0,
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    return r.stdout if r.returncode == 0 else ""


def _mac_usb_state(text: str) -> UsbState:
    if not text:
        return "unknown"
    if "Goggles_N3" in text:
        return "ready"
    vid = re.search(r'"idVendor"\s*=\s*(0x[0-9a-f]+|\d+)', text, re.I)
    pid = re.search(r'"idProduct"\s*=\s*(0x[0-9a-f]+|\d+)', text, re.I)
    if vid and pid and int(vid.group(1), 0) == _N3_VID and int(pid.group(1), 0) == _N3_PID:
        return "ready"
    return "absent"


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


def goggles_on_usb(
    instances: Callable[[str], Iterator[tuple[str, str]]] = _instances,
    present: Callable[[str], bool] = _present,
    *,
    platform: str | None = None,
    mac_ioreg: Callable[[], str] | None = None,
) -> UsbState:
    """Say whether the goggles are plugged in and whether the app can turn ADB on."""
    plat = platform or sys.platform
    if plat == "darwin" and instances is _instances and present is _present:
        return _mac_usb_state((mac_ioreg or _ioreg_usb)())
    if plat != "win32" and instances is _instances:
        return "unknown"
    try:
        services = [svc for ident, svc in instances(_CONTROL) if present(ident)]
        if services:
            return "ready" if any(s.lower() == "winusb" for s in services) else "needs_driver"
        return "no_interface" if any(present(ident) for ident, _ in instances(_GOGGLES)) else "absent"
    except OSError:
        return "unknown"
