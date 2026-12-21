# SPDX-License-Identifier: GPL-3.0-or-later
"""Select the host platform implementation without importing the other OS's modules."""

from __future__ import annotations

import sys

from .base import Capabilities, HostPlatform, UsbState


def get_platform() -> HostPlatform:
    if sys.platform == "win32":
        from .windows import WINDOWS

        return WINDOWS
    if sys.platform.startswith("linux"):
        from .linux import LINUX

        return LINUX
    return HostPlatform()


__all__ = ["Capabilities", "HostPlatform", "UsbState", "get_platform"]
