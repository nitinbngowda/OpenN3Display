# SPDX-License-Identifier: GPL-3.0-or-later
"""Host platform contract shared by the Windows and Linux implementations."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Literal

UsbState = Literal["absent", "no_interface", "needs_driver", "ready", "unknown"]


@dataclass(frozen=True)
class Capabilities:
    """Host features the app may offer. Device features are not platform capabilities."""

    pc_streaming: bool = False
    app_self_update: bool = False
    global_hotkey: bool = False
    usb_driver_tool: bool = False
    fast_network: bool = False


class HostPlatform:
    """One host operating system: its capabilities, defaults and local operations.

    Keep device protocols, capture backends and UI decisions outside this class. The
    platform answers which local facilities exist and how to perform OS-specific
    actions; future capture backends plug into the streaming layer separately.
    """

    name = "unknown"
    capabilities = Capabilities()

    def default_backup_dir(self) -> str:
        return str(Path.home() / ".openn3display" / "backup")

    def open_folder_command(self, folder: Path, select: Path | None = None) -> list[str]:
        return ["xdg-open", str(folder)]

    def usb_state(self) -> UsbState:
        return "unknown"

    def cycles_adb_around_duml(self) -> bool:
        """True when ADB and the DUML interface cannot stay claimed together."""
        return False

    def monitor_count(self) -> int:
        """Number of selectable desktop outputs (PC streaming only)."""
        return 1

    def style_window(self, root: object) -> None:
        """Apply optional native window chrome. Unknown platforms leave Tk's default."""
