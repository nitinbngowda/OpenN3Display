from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import zipfile

from openn3display.diagnostics import RotatingLogWriter, export_support_bundle


@dataclass
class _FakeResult:
    returncode: int
    stdout: str
    stderr: str = ""


class _FakeDevice:
    def __init__(self, connected: bool = True) -> None:
        self.connected = connected

    def shell(self, command: str, timeout: float = 20.0) -> _FakeResult:
        if command == "id":
            return _FakeResult(0 if self.connected else 1, "uid=0(root)\n" if self.connected else "")
        if "=== PROPS ===" in command:
            return _FakeResult(0, "=== PROPS ===\ne3t_zv300\n")
        if "sdr_daemon.log" in command:
            return _FakeResult(0, "sdr daemon v10 ok\n")
        if "analog_disp.log" in command:
            return _FakeResult(0, "shm3 connected\n")
        return _FakeResult(0, "")


def test_rotating_log_writer_rotates_on_size(tmp_path: Path) -> None:
    log_p = tmp_path / "openn3display.log"
    writer = RotatingLogWriter(path=log_p, max_bytes=1024)
    for i in range(40):
        writer.write(f"line-{i:03d} " + "x" * 60)

    assert log_p.is_file()
    assert writer.backup_path.is_file()
    assert "line-039" in log_p.read_text(encoding="utf-8")


def test_export_support_bundle_offline(tmp_path: Path) -> None:
    log_p = tmp_path / "openn3display.log"
    log_p.write_text("[2026-12-11 12:00:00] hello\n", encoding="utf-8")
    cfg_p = tmp_path / "settings.json"
    cfg_p.write_text('{"fps": 60}\n', encoding="utf-8")

    zip_path, included = export_support_bundle(
        _FakeDevice(connected=False),
        status_text="ADB: disconnected",
        out_dir=tmp_path,
        log_path=log_p,
        settings_path=cfg_p,
    )

    assert zip_path.is_file()
    assert "summary.txt" in included
    assert "pc/openn3display.log" in included
    assert "pc/settings.json" in included
    with zipfile.ZipFile(zip_path) as zf:
        names = set(zf.namelist())
        assert {"summary.txt", "pc/openn3display.log", "pc/settings.json"} <= names
        summary = zf.read("summary.txt").decode("utf-8")
        assert "Goggles ADB Connected: False" in summary
        assert "ADB: disconnected" in summary


def test_export_support_bundle_with_goggles(tmp_path: Path) -> None:
    log_p = tmp_path / "openn3display.log"
    log_p.write_text("pc log\n", encoding="utf-8")

    zip_path, included = export_support_bundle(
        _FakeDevice(connected=True),
        status_text="ADB: connected",
        out_dir=tmp_path,
        log_path=log_p,
        settings_path=tmp_path / "missing.json",
    )

    assert zip_path.is_file()
    with zipfile.ZipFile(zip_path) as zf:
        names = set(zf.namelist())
        assert "goggles/system_info.txt" in names
        assert "goggles/sdr_daemon.log" in names
        assert "goggles/analog_disp.log" in names
        assert "sdr daemon v10 ok" in zf.read("goggles/sdr_daemon.log").decode("utf-8")
        assert "Goggles ADB Connected: True" in zf.read("summary.txt").decode("utf-8")
