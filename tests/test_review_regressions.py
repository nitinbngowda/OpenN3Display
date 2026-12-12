"""Regression tests for code-review defects fixed across Python host and Analog tooling."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import threading
from unittest.mock import MagicMock, patch

import pytest

from openn3display import __version__
from openn3display import app as app_mod
from openn3display.analog import AnalogController
from openn3display.compat import check_device_compatibility, load_compatibility_manifest
from openn3display.config import StreamConfig, load_settings
from openn3display.device import DeviceController
from openn3display.diagnostics import export_support_bundle
from openn3display.mod_manager import verify_vendor_backups
from openn3display.state import AppState, DeviceTaskRunner, StateMachine
from openn3display.streamer import AUD, split_aus


def test_version_matches_release() -> None:
    assert __version__ == "0.3.3"


def test_accent_amber_defined_and_analog_status_ui_no_nameerror() -> None:
    assert isinstance(app_mod.ACCENT_AMBER, str) and app_mod.ACCENT_AMBER.startswith("#")

    fake = object.__new__(app_mod.OpenN3DisplayApp)
    fake._last_analog_status = {}
    fake.val_analog_state = MagicMock()
    fake.val_analog_rf = MagicMock()
    fake.val_analog_menu = MagicMock()
    fake.val_analog_chan = MagicMock()
    fake.var_analog_band = MagicMock(get=lambda: "R")
    fake.var_analog_ch = MagicMock(get=lambda: "5")
    fake.lbl_analog_chk_summary = MagicMock()
    fake._sync_install_button_states = MagicMock()
    fake._analog_chk_rows = {
        k: (MagicMock(), MagicMock(), MagicMock())
        for k in ("adb", "bundle", "menu", "persist")
    }

    # Exercise all 3 branches that previously referenced undefined ACCENT_AMBER
    fake._apply_analog_status_ui({"adb_ok": False})
    fake._apply_analog_status_ui(
        {"adb_ok": True, "bundle_installed": True, "menu_installed": True, "menu_persistent": False}
    )
    fake._apply_analog_status_ui(
        {"adb_ok": True, "bundle_installed": True, "menu_installed": True, "menu_persistent": True}
    )


def test_task_runner_rolls_back_on_thread_start_failure() -> None:
    fsm = StateMachine()
    runner = DeviceTaskRunner(fsm)

    with patch.object(threading.Thread, "start", side_effect=RuntimeError("cannot start thread")):
        with pytest.raises(RuntimeError, match="cannot start thread"):
            runner.submit_exclusive(AppState.DEVICE_OP, "OP", lambda _ev: None)

    assert fsm.state == AppState.IDLE
    assert not runner.has_active_exclusive

    # Subsequent submission should succeed normally once Thread.start works
    done = threading.Event()
    assert runner.submit_exclusive(AppState.DEVICE_OP, "OP2", lambda _ev: done.set())
    assert done.wait(timeout=2.0)

    # Background task rollback on Thread.start failure
    with patch.object(threading.Thread, "start", side_effect=RuntimeError("bg start fail")):
        with pytest.raises(RuntimeError, match="bg start fail"):
            runner.submit_background("probe", lambda: None)

    bg_done = threading.Event()
    assert runner.submit_background("probe", bg_done.set)
    assert bg_done.wait(timeout=2.0)


@pytest.mark.parametrize(
    "field,bad_val",
    [
        ("host", "192.168.60.2\n"),
        ("bitrate", "12M\n"),
        ("bufsize", "400K\n"),
    ],
)
def test_config_rejects_trailing_newline(field: str, bad_val: str) -> None:
    cfg = StreamConfig(**{field: bad_val})
    with pytest.raises(ValueError):
        cfg.validate()


def test_load_settings_warns_on_corrupt_json(tmp_path: Path) -> None:
    p = tmp_path / "settings.json"
    p.write_text("{not valid json", encoding="utf-8")
    warnings: list[str] = []
    cfg = load_settings(p, on_warn=warnings.append)
    assert isinstance(cfg, StreamConfig)
    assert len(warnings) == 1
    assert "falling back to defaults" in warnings[0]

    p.write_text("[1, 2, 3]", encoding="utf-8")
    warnings.clear()
    cfg2 = load_settings(p, on_warn=warnings.append)
    assert isinstance(cfg2, StreamConfig)
    assert len(warnings) == 1


def test_split_aus_flush_clears_exact_bare_aud() -> None:
    buf = bytearray(AUD)
    aus = split_aus(buf, flush=True)
    assert aus == []
    assert len(buf) == 0

    buf2 = bytearray(AUD + b"\x65\x88\x01" + AUD)
    aus2 = split_aus(buf2, flush=True)
    assert aus2 == [AUD + b"\x65\x88\x01"]
    assert len(buf2) == 0


def test_verify_vendor_backups_rejects_malformed_manifest_types(tmp_path: Path) -> None:
    for name in ("vendor", "vendor_2"):
        (tmp_path / f"{name}.img").write_bytes(b"abc")

    # Non-dict root
    (tmp_path / "manifest.json").write_text("[]", encoding="utf-8")
    ok, msg = verify_vendor_backups(str(tmp_path))
    assert not ok
    assert "expected JSON object" in msg

    # Non-string sha256 value (int/list/dict) must not crash with AttributeError
    for bad_sha in (12345, ["deadbeef"], {"hex": "deadbeef"}):
        (tmp_path / "manifest.json").write_text(
            json.dumps({"partitions": {"vendor": {"sha256": bad_sha}, "vendor_2": {"sha256": "aa"}}}),
            encoding="utf-8",
        )
        ok, msg = verify_vendor_backups(str(tmp_path))
        assert not ok
        assert "Invalid or missing sha256" in msg


def test_export_support_bundle_avoids_same_second_collision(tmp_path: Path) -> None:
    fixed_dt = MagicMock()
    fixed_dt.strftime.return_value = "20261212-120000"
    with patch("openn3display.diagnostics.datetime") as mock_dt:
        mock_dt.now.return_value = fixed_dt
        z1, _ = export_support_bundle(None, out_dir=tmp_path)
        z2, _ = export_support_bundle(None, out_dir=tmp_path)
    assert z1 != z2
    assert z1.is_file() and z2.is_file()
    assert z2.name == "openn3display-support-20261212-120000-1.zip"


def test_n3_lk_probe_rejects_huge_sparse_dump() -> None:
    probe_path = Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "n3_lk_probe.py"
    spec = importlib.util.spec_from_file_location("n3_lk_probe_test", probe_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    huge_text = "0x00000000: 11223344\n0x70000000: 55667788\n"
    with pytest.raises(ValueError, match="exceeds safety limit"):
        mod.parse_lk_dw_text(huge_text)


def test_analog_install_native_menu_fails_closed_on_helper_copy_error() -> None:
    ctl = AnalogController(StreamConfig())
    ctl.install_bundle = MagicMock(return_value=(True, "ok"))  # type: ignore[method-assign]
    ctl._stop_glasses_clean = MagicMock()  # type: ignore[method-assign]
    ctl._vendor_is_ro = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev.query_status = MagicMock(return_value=MagicMock(battery_percent=80))  # type: ignore[method-assign]
    ctl.dev.find_mapped_pids = MagicMock(return_value=(True, [], ""))  # type: ignore[method-assign]
    ctl.dev.adb = MagicMock(return_value=MagicMock(returncode=0, stdout="", stderr=""))  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(
        return_value=MagicMock(returncode=0, stdout="DEV=e3t_zv300\nFW1=01.00.0900\n", stderr="")
    )  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "restored"))  # type: ignore[method-assign]
    # Phase 1: first file stages OK, second fails, third call is rollback rm -f /vendor/.odji_stage_*
    ctl.dev.run_in_dji_services = MagicMock(side_effect=[(0, ""), (1, "ENOSPC"), (0, "")])  # type: ignore[method-assign]

    ok, msg = ctl.install_native_menu()
    assert not ok
    assert ".odji_stage_die_probe" in msg
    ctl.dev.restore_stock_ui.assert_called_once()
    # Verify rollback command ran
    rollback_cmd = ctl.dev.run_in_dji_services.call_args_list[-1].args[0]
    assert "rm -f /vendor/.odji_stage_*" in rollback_cmd


def test_compatibility_manifest_and_early_abort() -> None:
    m = load_compatibility_manifest()
    assert "e3t_zv300" in m["targets"]
    assert "01.00.0900" in m["targets"]["e3t_zv300"]["supported_firmware"]

    dev_ok = MagicMock()
    dev_ok.shell.return_value = MagicMock(returncode=0, stdout="DEV=e3t_zv300\nFW1=01.00.0900\n", stderr="")
    res_ok = check_device_compatibility(dev_ok)
    assert res_ok.ok and res_ok.device_id == "e3t_zv300" and res_ok.firmware_version == "01.00.0900"

    dev_bad_hw = MagicMock()
    dev_bad_hw.shell.return_value = MagicMock(returncode=0, stdout="DEV=e3t_zv902\nFW1=01.00.1400\n", stderr="")
    res_hw = check_device_compatibility(dev_bad_hw)
    assert not res_hw.ok and "Unsupported goggles hardware" in res_hw.reason

    dev_bad_fw = MagicMock()
    dev_bad_fw.shell.return_value = MagicMock(returncode=0, stdout="DEV=e3t_zv300\nFW1=01.00.1200\n", stderr="")
    res_fw = check_device_compatibility(dev_bad_fw)
    assert not res_fw.ok and "Unsupported firmware 01.00.1200" in res_fw.reason


def test_persistent_root_backup_snapshots_existing_files(tmp_path: Path) -> None:
    dev = DeviceController(StreamConfig())
    dev.shell = MagicMock(  # type: ignore[method-assign]
        side_effect=[
            MagicMock(returncode=0, stdout="EXISTS\n#!/system/bin/sh\necho old\n", stderr=""),
            MagicMock(returncode=0, stdout="ABSENT\n", stderr=""),
            MagicMock(returncode=0, stdout="ABSENT\n", stderr=""),
        ]
    )
    bdir = dev.backup_persistent_root_state(backup_root=tmp_path)
    assert (bdir / "persist.sh").is_file()
    assert (bdir / "manifest.json").is_file()
    assert (bdir / "RECOVERY.txt").is_file()
    manifest = json.loads((bdir / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["files"]["persist.sh"]["existed"] is True
    assert manifest["files"]["upgrade_info"]["existed"] is False


def test_analog_shell_scripts_hardening() -> None:
    root = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
    rf_sh = (root / "s2_rf_switch.sh").read_text(encoding="utf-8")
    assert '. "$ANALOG_HOME/n3_seize_patch.conf"' not in rf_sh
    assert '. "$ANALOG_HOME/n3_cp_offsets.conf"' not in rf_sh
    assert "load_hex_conf" in rf_sh
    assert "RF_SETUP_DIRTY=1" in rf_sh

    launch_sh = (root / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    assert "trap 'trap \"\" EXIT INT TERM; restore_glasses_ui' EXIT INT TERM" in launch_sh
    assert 'while [ -d "$RUN_DIR/rf-switch.lock" ]' in launch_sh
    assert "do_recover()" in launch_sh

    sup_sh = (root / "n3_menu_supervisor.sh").read_text(encoding="utf-8")
    assert "pid_is_menu_sup" in sup_sh
    assert "/proc/$p/cmdline" in sup_sh
    assert "recover --no-ui" in sup_sh


def test_analog_status_uses_ground_truth_persistent_root_check() -> None:
    ctl = AnalogController(StreamConfig())
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(  # type: ignore[method-assign]
        return_value=MagicMock(returncode=0, stdout="BUNDLE=1\nMENU=1\nBOOTMENU=1\nDISP=0\nHOOK=0\n", stderr="")
    )
    # Even if stale persist.log exists on device, check_persistent_root() == False must report False
    ctl.dev.check_persistent_root = MagicMock(return_value=(False, "NOT INSTALLED"))  # type: ignore[method-assign]
    st = ctl.query_analog_status()
    assert st["persist_armed"] is False
    assert st["menu_persistent"] is False
