# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for configuration models, backup verification, and bundled assets."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import pytest

from openn3display.config import OmxConfig, StreamConfig, load_settings, save_settings
from openn3display.mod_manager import verify_vendor_backups
from openn3display.paths import bundled_launcher_sh, bundled_mod_so


def test_default_omx_env_args():
    omx = OmxConfig()
    args = omx.to_env_args()
    assert "ODJI_PC_DISABLE_REORDER=1" in args
    assert "ODJI_PC_TCP_NODELAY=1" in args
    assert "ODJI_PC_IN_BUF=4" in args
    assert "ODJI_PC_MAIN_BUF=4" in args
    assert "ODJI_PC_SKIP_SUB=1" in args
    assert "ODJI_PC_TS_MODE=real" in args


def test_omx_validation_bounds():
    with pytest.raises(ValueError):
        OmxConfig(in_buf=2).validate()
    with pytest.raises(ValueError):
        OmxConfig(main_buf=2).validate()
    with pytest.raises(ValueError):
        OmxConfig(ts_mode="invalid").validate()  # type: ignore[arg-type]


def test_settings_roundtrip(tmp_path: Path):
    p = tmp_path / "settings.json"
    cfg = StreamConfig(host="192.168.60.2", bitrate="16M", fps=120, omx=OmxConfig(main_buf=3, ts_mode="zero"))
    save_settings(cfg, p)
    loaded = load_settings(p)
    assert loaded.bitrate == "16M"
    assert loaded.fps == 120
    assert loaded.omx.main_buf == 3
    assert loaded.omx.ts_mode == "zero"


def test_verify_vendor_backups(tmp_path: Path):
    v1 = b"vendor-slot-a"
    v2 = b"vendor-slot-b"
    (tmp_path / "vendor.img").write_bytes(v1)
    (tmp_path / "vendor_2.img").write_bytes(v2)
    manifest = {
        "partitions": {
            "vendor": {"sha256": hashlib.sha256(v1).hexdigest()},
            "vendor_2": {"sha256": hashlib.sha256(v2).hexdigest()},
        }
    }
    (tmp_path / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")

    ok, msg = verify_vendor_backups(str(tmp_path))
    assert ok is True
    assert "vendor.img=OK" in msg

    # Tamper one byte -> must fail
    (tmp_path / "vendor.img").write_bytes(b"corrupted")
    ok2, msg2 = verify_vendor_backups(str(tmp_path))
    assert ok2 is False
    assert "mismatch" in msg2.lower()


def test_stream_config_validation_edge_cases():
    with pytest.raises(ValueError):
        StreamConfig(host="bad host; rm -rf").validate()
    with pytest.raises(ValueError):
        StreamConfig(bitrate="fast").validate()
    with pytest.raises(ValueError):
        StreamConfig(bufsize="0K").validate()
    with pytest.raises(ValueError):
        StreamConfig(listen_timeout_sec=-5).validate()
    with pytest.raises(ValueError):
        StreamConfig(width=99999).validate()
    with pytest.raises(ValueError):
        StreamConfig(encoder_mode="unknown").validate()  # type: ignore[arg-type]


def test_load_settings_falls_back_on_invalid_values(tmp_path: Path):
    p = tmp_path / "bad_settings.json"
    p.write_text(json.dumps({"port": 999999, "fps": -10}), encoding="utf-8")
    loaded = load_settings(p)
    assert loaded.port == 5572
    assert loaded.fps == 60


def test_bundled_device_assets_present_and_lf():
    from openn3display.paths import bundled_video0_rx

    so = bundled_mod_so()
    v0 = bundled_video0_rx()
    sh = bundled_launcher_sh()
    sums_file = so.parent / "SHA256SUMS.txt"
    assert so.is_file()
    assert v0.is_file()
    assert sh.is_file()
    assert sums_file.is_file()
    assert b"\r\n" not in sh.read_bytes()

    by_name = {}
    for line in sums_file.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line:
            continue
        sha = line.split()[0]
        rel = line.split()[1]
        by_name[Path(rel).name] = sha

    assert hashlib.sha256(so.read_bytes()).hexdigest() == by_name[so.name]
    assert hashlib.sha256(v0.read_bytes()).hexdigest() == by_name[v0.name]
    assert hashlib.sha256(sh.read_bytes()).hexdigest() == by_name[sh.name]


def test_transport_mode_effective_host_and_validation():
    c_usb = StreamConfig(transport_mode="usb-adb", host="192.168.60.2")
    c_usb.validate()
    assert c_usb.effective_host() == "127.0.0.1"

    c_rndis = StreamConfig(transport_mode="rndis-tcp", host="192.168.60.2")
    c_rndis.validate()
    assert c_rndis.effective_host() == "192.168.60.2"

    with pytest.raises(ValueError):
        StreamConfig(transport_mode="wifi").validate()  # type: ignore[arg-type]


def test_gpu_probe_priority_order(monkeypatch):
    from openn3display import gpu_probe

    monkeypatch.setattr(gpu_probe, "find_ffmpeg", lambda _p="": "ffmpeg")
    monkeypatch.setattr(gpu_probe, "probe_dxgi_nvenc", lambda _p="": (True, "OK"))
    monkeypatch.setattr(gpu_probe, "probe_ffmpeg_encoder", lambda _ff, codec, _args: (codec in ("h264_nvenc", "h264_amf"), "OK" if codec in ("h264_nvenc", "h264_amf") else "no"))
    res = gpu_probe.detect_best_encoder()
    assert res.selected_mode == "dxgi-nvenc"
    assert res.available_modes == ("dxgi-nvenc", "d3d11-nvenc", "amf-d3d11")

    monkeypatch.setattr(gpu_probe, "probe_dxgi_nvenc", lambda _p="": (False, "no nvidia"))
    monkeypatch.setattr(gpu_probe, "probe_ffmpeg_encoder", lambda _ff, codec, _args: (codec == "h264_amf", "OK" if codec == "h264_amf" else "no"))
    res2 = gpu_probe.detect_best_encoder()
    assert res2.selected_mode == "amf-d3d11"
    assert res2.available_modes == ("amf-d3d11",)


def test_amf_ffmpeg_cmd_and_bitrate_parser():
    from openn3display.streamer import build_ffmpeg_cmd, parse_bitrate_bps

    cmd = build_ffmpeg_cmd(StreamConfig(encoder_mode="amf-d3d11", bitrate="10M", bufsize="400K"), ffmpeg_exe="ffmpeg")
    assert "h264_amf" in cmd
    assert "-usage" in cmd and "ultralowlatency" in cmd
    assert parse_bitrate_bps("12M") == 12_000_000
    assert parse_bitrate_bps("400K") == 400_000


def test_start_receiver_usb_adb_forwards_without_rndis_ping(monkeypatch):
    import subprocess
    from openn3display.device import DeviceController

    cfg = StreamConfig(transport_mode="usb-adb", receiver_backend="video0", auto_enable_adb=False)
    dev = DeviceController(cfg)
    monkeypatch.setattr(dev, "sync_video0_binary", lambda: (True, "ok"))
    monkeypatch.setattr(dev, "stop_stock_ui", lambda: (True, "stopped"))
    monkeypatch.setattr(dev, "_stop_video0_receiver", lambda: True)
    monkeypatch.setattr(dev, "ping_host", lambda *_a, **_kw: (_ for _ in ()).throw(AssertionError("should not ping RNDIS in usb-adb mode")))

    adb_calls: list[tuple[str, ...]] = []

    def fake_adb(*args: str, timeout: float = 15.0):
        adb_calls.append(args)
        return subprocess.CompletedProcess(["adb", *args], 0, "5572\n", "")

    def fake_shell(cmd: str, timeout: float = 15.0):
        if "/proc/net/tcp" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "0: 00000000:15C4 00000000:0000 0A\n", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    monkeypatch.setattr(dev, "adb", fake_adb)
    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr("openn3display.stream_checks.run_checks", lambda *_a: (True, ""))
    ok, msg = dev.start_receiver()
    assert ok is True
    assert "USB bulk" in msg
    assert ("forward", "tcp:5572", "tcp:5572") in adb_calls


def test_output_idx_validation_and_rndis_autodetect(monkeypatch):
    import subprocess
    from openn3display.device import DeviceController
    from openn3display.streamer import build_ffmpeg_cmd

    cfg = StreamConfig(output_idx=1, encoder_mode="d3d11-nvenc")
    cfg.validate()
    cmd = build_ffmpeg_cmd(cfg, ffmpeg_exe="ffmpeg")
    assert any("output_idx=1" in a for a in cmd)

    with pytest.raises(ValueError):
        StreamConfig(output_idx=9).validate()

    dev = DeviceController(StreamConfig())
    monkeypatch.setattr("openn3display.device.sys.platform", "win32")  # this asserts the netsh path
    monkeypatch.setattr(dev, "detect_windows_rndis_adapter", lambda: "Ethernet 7")
    seen: list[list[str]] = []

    def fake_run(cmd_list, timeout=10.0):
        seen.append(list(cmd_list))
        return subprocess.CompletedProcess(cmd_list, 0, "", "")

    monkeypatch.setattr(dev, "_run", fake_run)
    ok, msg = dev.assign_windows_rndis_ip()
    assert ok is True
    assert "Ethernet 7" in msg
    assert any("name=Ethernet 7" in arg for arg in seen[0])


def test_bare_bitrate_rejected_and_start_receiver_cancel_event(monkeypatch):
    import threading
    from openn3display.device import DeviceController

    with pytest.raises(ValueError):
        StreamConfig(bitrate="12").validate()
    with pytest.raises(ValueError):
        StreamConfig(bufsize="400").validate()

    cancel = threading.Event()
    cancel.set()
    dev = DeviceController(StreamConfig(auto_enable_adb=False))
    ok, msg = dev.start_receiver(cancel_event=cancel)
    assert ok is False
    assert "Cancelled" in msg
