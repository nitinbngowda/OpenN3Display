"""Unit tests for configuration models, presets, backup verification, and bundled assets."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import pytest

from openn3display.config import PRESETS, OmxConfig, StreamConfig, load_settings, save_settings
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


def test_all_presets_validate():
    for name, preset in PRESETS.items():
        cfg = StreamConfig.from_dict(preset)
        cfg.validate()
        assert cfg.fps >= 60, name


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
