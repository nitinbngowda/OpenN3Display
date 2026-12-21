# SPDX-License-Identifier: GPL-3.0-or-later
"""Host platform capabilities and defaults live in one place."""

from __future__ import annotations

from pathlib import Path

from openn3display import platforms, usb_state
from openn3display.platforms.base import Capabilities, HostPlatform
from openn3display.platforms.linux import LINUX
from openn3display.platforms.windows import WINDOWS


def test_selection_returns_the_os_implementation(monkeypatch) -> None:
    monkeypatch.setattr("sys.platform", "win32")
    assert platforms.get_platform() is WINDOWS
    monkeypatch.setattr("sys.platform", "linux")
    assert platforms.get_platform() is LINUX
    monkeypatch.setattr("sys.platform", "darwin")
    assert isinstance(platforms.get_platform(), HostPlatform)


def test_windows_capabilities_and_defaults() -> None:
    caps = WINDOWS.capabilities
    assert caps == Capabilities(True, True, True, True, True)
    assert WINDOWS.default_backup_dir() == r"C:\n3-backup"
    assert WINDOWS.cycles_adb_around_duml()
    assert WINDOWS.open_folder_command(Path("/tmp/x"), Path("/tmp/x/a"))[0] == "explorer"


def test_linux_has_no_windows_capabilities() -> None:
    assert LINUX.capabilities == Capabilities()
    assert LINUX.default_backup_dir().endswith(".openn3display/backup")
    assert not LINUX.cycles_adb_around_duml()
    assert LINUX.monitor_count() == 1
    assert LINUX.open_folder_command(Path("/tmp/x")) == ["xdg-open", "/tmp/x"]


def test_usb_state_keeps_injectable_windows_probe() -> None:
    def instances(_hardware: str):
        yield "USB\\one", "WinUSB"

    assert usb_state.goggles_on_usb(instances=instances, present=lambda _ident: True) == "ready"


def test_unknown_platform_is_offline_and_safe() -> None:
    base = HostPlatform()
    assert base.capabilities == Capabilities()
    assert base.usb_state() == "unknown"
    base.style_window(object())  # no-op on unknown platforms
