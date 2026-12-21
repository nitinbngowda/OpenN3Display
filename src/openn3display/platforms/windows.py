# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows host implementation: WinUSB, RNDIS, DXGI capture and in-app updates."""

from __future__ import annotations

from pathlib import Path
from typing import Callable, Iterator

from .base import Capabilities, HostPlatform, UsbState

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


def usb_state_from(
    instances: Callable[[str], Iterator[tuple[str, str]]],
    present: Callable[[str], bool],
) -> UsbState:
    """Classify the goggles from plug-and-play device instances."""
    try:
        services = [svc for ident, svc in instances(_CONTROL) if present(ident)]
        if services:
            return "ready" if any(s.lower() == "winusb" for s in services) else "needs_driver"
        return "no_interface" if any(present(ident) for ident, _ in instances(_GOGGLES)) else "absent"
    except OSError:
        return "unknown"


class WindowsPlatform(HostPlatform):
    name = "windows"
    capabilities = Capabilities(
        pc_streaming=True,
        app_self_update=True,
        global_hotkey=True,
        usb_driver_tool=True,
        fast_network=True,
    )

    def default_backup_dir(self) -> str:
        return r"C:\n3-backup"

    def open_folder_command(self, folder: Path, select: Path | None = None) -> list[str]:
        return ["explorer", f"/select,{select}" if select else str(folder)]

    def usb_state(self) -> UsbState:
        return usb_state_from(_instances, _present)

    def cycles_adb_around_duml(self) -> bool:
        # WinUSB is exclusive: adb must release the device before DUML can claim it.
        return True

    def monitor_count(self) -> int:
        import ctypes

        return max(1, ctypes.windll.user32.GetSystemMetrics(80))  # SM_CMONITORS

    def style_window(self, root: object) -> None:
        import ctypes

        try:
            root.update_idletasks()  # type: ignore[attr-defined]
            hwnd = ctypes.windll.user32.GetParent(root.winfo_id())  # type: ignore[attr-defined]
            val = ctypes.c_int(1)
            for attr in (20, 19):
                ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, attr, ctypes.byref(val), ctypes.sizeof(val))
        except Exception:
            pass


WINDOWS = WindowsPlatform()
