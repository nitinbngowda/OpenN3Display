"""Unit tests for the N3 5.8 GHz Sparrow2 Analog FPV module."""

from __future__ import annotations

import pytest

from openn3display.analog import FPV_BANDS, channel_freq_mhz, verify_analog_bundle


def test_channel_freq_mhz() -> None:
    assert channel_freq_mhz("R", 1) == 5658
    assert channel_freq_mhz("r", 5) == 5806
    assert channel_freq_mhz("F", 4) == 5800
    assert len(FPV_BANDS) == 5
    with pytest.raises(ValueError):
        channel_freq_mhz("Z", 1)
    with pytest.raises(ValueError):
        channel_freq_mhz("R", 9)


def test_verify_analog_bundle_sha256() -> None:
    ok, msg = verify_analog_bundle()
    assert ok, msg
    assert "verified" in msg


def test_uninstall_bundle_aborts_if_stop_fails(monkeypatch: pytest.MonkeyPatch) -> None:
    from openn3display.analog import AnalogController
    from openn3display.config import StreamConfig

    ctrl = AnalogController(StreamConfig())
    monkeypatch.setattr(ctrl, "_ensure_adb", lambda: (True, "ok"))
    monkeypatch.setattr(ctrl, "stop_analog", lambda: (False, "restore timed out"))
    shell_called = False

    def fake_shell(*_a, **_kw):
        nonlocal shell_called
        shell_called = True
        raise AssertionError("rm -rf should not run when stop_analog fails")

    monkeypatch.setattr(ctrl.dev, "shell", fake_shell)
    ok, msg = ctrl.uninstall_bundle()
    assert not ok
    assert "restore timed out" in msg
    assert not shell_called


def test_cli_stream_preserves_saved_settings(monkeypatch: pytest.MonkeyPatch) -> None:
    from openn3display import cli
    from openn3display.config import StreamConfig

    saved = StreamConfig(fps=120, bitrate="20M", bufsize="600K", duration_sec=15.0)
    captured: dict[str, StreamConfig] = {}

    monkeypatch.setattr(cli, "load_settings", lambda: saved)

    class DummyWorker:
        def __init__(self, cfg: StreamConfig, **_kw) -> None:
            captured["cfg"] = cfg

        def run(self) -> None:
            return None

    monkeypatch.setattr(cli, "StreamWorker", DummyWorker)
    rc = cli.main(["stream", "--dry-run-enc", "--no-device-launch"])
    assert rc == 0
    assert captured["cfg"].fps == 120
    assert captured["cfg"].bitrate == "20M"
    assert captured["cfg"].bufsize == "600K"
    assert captured["cfg"].duration_sec == 15.0


def test_sync_video0_binary_fails_closed_without_manifest(tmp_path, monkeypatch: pytest.MonkeyPatch) -> None:
    import openn3display.device as dev_mod
    from openn3display.config import StreamConfig
    from openn3display.device import DeviceController

    fake_bin = tmp_path / "n3_video0_rx"
    fake_bin.write_bytes(b"fake")
    monkeypatch.setattr(dev_mod, "bundled_video0_rx", lambda: fake_bin)
    monkeypatch.setattr(dev_mod, "validate_executable", lambda _p: None)

    dc = DeviceController(StreamConfig())
    ok, msg = dc.sync_video0_binary()
    assert not ok
    assert "manifest missing" in msg.lower()
