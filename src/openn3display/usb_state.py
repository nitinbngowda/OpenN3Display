# SPDX-License-Identifier: GPL-3.0-or-later
"""Find the goggles on USB without ADB. The per-OS lookup lives in platforms."""

from __future__ import annotations

from typing import Callable, Iterator

from .platforms import UsbState, get_platform
from .platforms.windows import _instances, _present, usb_state_from

__all__ = ["UsbState", "goggles_on_usb"]


def goggles_on_usb(
    instances: Callable[[str], Iterator[tuple[str, str]]] = _instances,
    present: Callable[[str], bool] = _present,
) -> UsbState:
    """Say whether the goggles are plugged in and whether this PC can reach them."""
    if instances is _instances and present is _present:
        return get_platform().usb_state()
    return usb_state_from(instances, present)
