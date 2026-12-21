# SPDX-License-Identifier: GPL-3.0-or-later
"""Linux host implementation: sysfs USB access and the Analog-only host workflow."""

from __future__ import annotations

from pathlib import Path

from .base import Capabilities, HostPlatform, UsbState


def _linux_usb_state(root: Path | None = None) -> UsbState:
    """Linux has no driver chooser: USB access comes from the kernel and udev rules."""
    directory = root or Path("/sys/bus/usb/devices")
    if not directory.is_dir():
        return "unknown"
    found = False
    try:
        for device in directory.iterdir():
            try:
                vid = (device / "idVendor").read_text().strip().lower()
                pid = (device / "idProduct").read_text().strip().lower()
            except OSError:
                continue
            if vid == "2ca3" and pid in ("0020", "0021"):
                found = True
    except OSError:
        return "unknown"
    return "ready" if found else "absent"


class LinuxPlatform(HostPlatform):
    name = "linux"
    # PC capture/encoding and the Windows installer/updater have no Linux backend yet.
    capabilities = Capabilities()

    def usb_state(self) -> UsbState:
        return _linux_usb_state()


LINUX = LinuxPlatform()
