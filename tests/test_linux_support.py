# SPDX-License-Identifier: GPL-3.0-or-later
"""Linux keeps the Analog workflow and hides the Windows-only PC streaming backend."""

from __future__ import annotations

from dataclasses import replace

from openn3display import cli, flow, usb_state
from openn3display.platforms.base import Capabilities, HostPlatform
from openn3display.config import StreamConfig, default_backup_dir
from openn3display.flow import Model


def test_linux_default_backup_is_a_real_home_folder(monkeypatch) -> None:
    class Linux(HostPlatform):
        name = "linux"

    monkeypatch.setattr("openn3display.config.get_platform", lambda: Linux())
    path = default_backup_dir()
    assert not path.startswith("C:")
    assert path.endswith(".openn3display/backup")


def test_linux_hides_the_stream_rows_and_page() -> None:
    m = Model(usb="ready", stream_supported=False)
    titles = [row.title for row in flow.device_rows(m)]
    assert "Fast network for streaming" not in titles
    assert "Graphics card" not in titles
    assert "Persistent Root" in titles


def test_cli_refuses_pc_streaming_without_a_capture_backend(monkeypatch, capsys) -> None:
    class Linux(HostPlatform):
        capabilities = Capabilities()

    monkeypatch.setattr(cli, "get_platform", lambda: Linux())
    assert cli.main(["probe-gpu"]) == 2
    assert "Windows-only" in capsys.readouterr().err


def test_linux_usb_state_reads_sysfs(tmp_path, monkeypatch) -> None:
    dev = tmp_path / "3-3"
    dev.mkdir()
    (dev / "idVendor").write_text("2ca3\n")
    (dev / "idProduct").write_text("0020\n")
    monkeypatch.setattr("openn3display.platforms.linux.Path", lambda _p: tmp_path)
    monkeypatch.setattr("sys.platform", "linux")
    assert usb_state.goggles_on_usb() == "ready"
    (dev / "idProduct").write_text("9999\n")
    assert usb_state.goggles_on_usb() == "absent"
