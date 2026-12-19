# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression tests for code-review defects fixed across Python host and Analog tooling."""

from __future__ import annotations

import importlib.util
import json
import re
import subprocess
from pathlib import Path
import threading
from unittest.mock import MagicMock, patch

import pytest

from fake_goggles import FakeGoggles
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
    assert __version__ == "0.5.0"


def test_goggles_panel_names_what_analog_is_doing() -> None:
    """The old window crashed on an undefined colour here; every state must have one."""
    from openn3display.flow import Model, side
    from openn3display.ui.theme import TONES
    from test_flow import goggles

    for live, state in (
        ({"analog_running": False}, "Connected"),
        ({"analog_running": True, "channel": "R5"}, "Live on R5"),
        ({"analog_running": True, "channel": "R5", "recording": True}, "Recording R5"),
        ({"analog_running": True}, "Analog is on"),
    ):
        shown = side(Model(goggles=goggles(), live=app_mod.live_from(live)))
        assert shown.state == state and shown.tone in TONES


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


def test_analog_install_native_menu_fails_closed_on_helper_copy_error(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    ctl._stop_glasses_clean = MagicMock()  # type: ignore[method-assign]
    ctl._vendor_is_ro = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev.query_status = MagicMock(return_value=MagicMock(battery_percent=80))  # type: ignore[method-assign]
    ctl.dev.find_mapped_pids = MagicMock(return_value=(True, [], ""))  # type: ignore[method-assign]

    def shell(cmd: str, timeout: float = 20.0):
        if "echo IDLE" in cmd:
            return MagicMock(returncode=0, stdout="IDLE\n", stderr="")
        if "getprop" in cmd:
            return MagicMock(returncode=0, stdout="DEV=e3t_zv300\nFW1=01.00.0900\n", stderr="")
        return goggles.shell(cmd, timeout)

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "restored"))  # type: ignore[method-assign]
    # The device-side /vendor guard (rw window) is covered in test_wave1_hardening.py.
    ctl._open_vendor_window = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ctl._close_vendor_window = MagicMock(return_value=True)  # type: ignore[method-assign]
    # Single transactional commit script call fails -> must remount ro and restore stock UI
    ctl.dev.run_in_dji_services = MagicMock(return_value=(1, "ENOSPC"))  # type: ignore[method-assign]

    with patch("openn3display.mod_manager.verify_vendor_backups", return_value=(True, "ok")):
        ok, msg = ctl.install_native_menu()
    assert not ok
    assert "Transactional /vendor menu commit failed" in msg
    ctl.dev.restore_stock_ui.assert_called_once()
    assert ctl.dev.run_in_dji_services.call_count == 1
    assert ".n3_menu_commit.sh" in ctl.dev.run_in_dji_services.call_args.args[0]
    # The /data half of the install is undone with it.
    assert not goggles.path("/data/dji/analog").exists()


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


@pytest.fixture
def analog_start(monkeypatch):
    ctl = AnalogController(StreamConfig())
    monkeypatch.setattr(ctl, "_ensure_adb", lambda: (True, ""))
    monkeypatch.setattr(ctl, "refresh_bundle", lambda: (True, ""))
    monkeypatch.setattr("openn3display.analog.check_device_compatibility", lambda _: MagicMock(ok=True))
    clock = MagicMock()
    clock.monotonic.return_value = 0
    clock.sleep.side_effect = lambda dt: setattr(clock.monotonic, "return_value", clock.monotonic() + dt)
    monkeypatch.setattr("openn3display.analog.time", clock)
    ctl.dev.shell = MagicMock()
    return ctl


def _adb_result(out="", rc=0, err=""):
    return subprocess.CompletedProcess(["adb"], rc, out, err)


def test_detached_analog_start(analog_start) -> None:
    shell = analog_start.dev.shell
    shell.side_effect = [_adb_result(), _adb_result("DISP=1"), _adb_result("ANALOG_STARTED band=A ch=1")]
    assert analog_start.start_analog("a", 1)[0]
    launch, first, second = [c.args[0] for c in shell.call_args_list]
    assert "nohup /system/bin/sh /data/dji/analog/n3_analog_launcher.sh start A 1 5865 0" in launch
    assert launch.endswith(">/data/local/tmp/odji/analog_start.log 2>&1 </dev/null &")
    assert first == second and "pgrep -x n3_analog_disp" in first
    assert "cat /data/local/tmp/odji/analog_start.log" in first


def test_analog_start_survives_usb_reset(analog_start) -> None:
    shell = analog_start.dev.shell
    shell.side_effect = [
        subprocess.TimeoutExpired("adb", 5), _adb_result("ANALOG_STARTED", 1, "offline"),
        subprocess.TimeoutExpired("adb", 4), _adb_result("[rf-switch] SETUP OK"),
        _adb_result("[rf-switch] SETUP OK\nDISP=1"),
    ]
    assert analog_start.start_analog()[0]
    assert shell.call_count == 5
    assert sum("nohup" in c.args[0] for c in shell.call_args_list) == 1


@pytest.mark.parametrize("failure", ["ERROR: renderer failed", "[rf-switch] ABORT: unsupported device"])
def test_analog_start_reports_failure(analog_start, failure) -> None:
    out = f"SETUP OK\n{failure}\nDISP=1"
    analog_start.dev.shell.side_effect = [_adb_result(), _adb_result(out)]
    assert analog_start.start_analog() == (False, out)


def test_analog_start_deadline(analog_start) -> None:
    analog_start.dev.shell.return_value = _adb_result("SETUP OK")
    ok, msg = analog_start.start_analog()
    assert not ok and "60s" in msg and "SETUP OK" in msg
    assert analog_start.dev.shell.call_count == 40


def test_analog_status_live_usb_owner(analog_start) -> None:
    analog_start._has_adb = MagicMock(return_value=True)
    analog_start.dev.check_persistent_root = MagicMock(return_value=(False, ""))
    analog_start.dev.shell.return_value = _adb_result(
        "DISP=1\nHOOK=0\ndie=Sparrow2-Analog-RX\ntuned_band=0\ntuned_ch=1\nsignal_db=-46"
    )
    st = analog_start.query_analog_status()
    assert st["sparrow2_hook"] and st["freq_mhz"] == 5865 and st["rssi_db"] == -46


def test_analog_shell_scripts_hardening() -> None:
    root = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
    rf_sh = (root / "s2_rf_switch.sh").read_text(encoding="utf-8")
    assert '. "$ANALOG_HOME/n3_seize_patch.conf"' not in rf_sh
    assert '. "$ANALOG_HOME/n3_cp_offsets.conf"' not in rf_sh
    assert "load_hex_conf" in rf_sh
    assert "RF_SETUP_DIRTY=1" in rf_sh

    launch_sh = (root / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    assert "trap 'trap \"\" EXIT INT TERM; restore_glasses_ui; start_lock_release' EXIT INT TERM" in launch_sh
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


def test_cli_help_has_no_raw_argparse_interpolation() -> None:
    root = Path(__file__).resolve().parents[1]
    proc = subprocess.run(
        ["python", "-m", "openn3display", "--help"],
        cwd=root,
        capture_output=True,
        text=True,
        check=True,
    )
    assert "option_strings" not in proc.stdout
    assert "100% stock" in proc.stdout
    assert "analog-uninstall-all" in proc.stdout


def test_uninstall_everything_enables_session_adb_and_cleans_all() -> None:
    ctl = AnalogController(StreamConfig())
    ctl._has_adb = MagicMock(return_value=False)  # type: ignore[method-assign]
    ctl.dev.enable_adb_session = MagicMock(return_value=(True, "ADB active"))  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(  # type: ignore[method-assign]
        side_effect=[
            _adb_result("RUN=0\nV0=0\nSUP=0\n"),  # what runs
            _adb_result("MENU=1\nEXP=0\nBUNDLE=1\nSCRATCH=1\n"),  # what is installed
            _adb_result(""),  # rm -rf /data/dji/analog ...
        ]
    )
    ctl.dev.check_persistent_root = MagicMock(return_value=(True, "ARMED"))  # type: ignore[method-assign]
    ctl.remove_native_menu = MagicMock(return_value=(True, "Menu removed"))  # type: ignore[method-assign]
    ctl.dev.uninstall_persistent_root = MagicMock(return_value=(True, "Persist removed"))  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "Restored"))  # type: ignore[method-assign]

    ok, msg = ctl.uninstall_everything()
    assert ok
    ctl.dev.enable_adb_session.assert_called_once()
    ctl.remove_native_menu.assert_called_once()
    ctl.dev.uninstall_persistent_root.assert_called_once()
    assert "Disconnect USB and reboot your goggles" in msg
    assert "Persistent Root" in msg
    assert "Native Settings > Analog menu" in msg
    rm_cmd = ctl.dev.shell.call_args_list[2].args[0]
    assert "[n]3_menu_supervisor.sh" in rm_cmd
    assert "[n]3_video0_rx" in rm_cmd


def test_tuning_unlocks_l1c2_slot_hold() -> None:
    root = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
    daemon_src = (root / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    hook_src = (root / "s2_ap_hook.c").read_text(encoding="utf-8")
    assert "n3_set_slot_hold(fd, 0);" in daemon_src
    assert "n3_set_slot_hold(fd, 1);" in daemon_src
    assert "0x73029db0u" in daemon_src
    assert "0x73029db0u" in hook_src


def test_uninstall_everything_aborts_if_active_analog_fails_to_stop() -> None:
    """Must never delete /data or /vendor files if active Analog fails to stop."""
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    probe_out = "RUN=1\nV0=0\nSUP=0\nMENU=1\nODJI_V=1\nEXP=0\nBUNDLE=1\nSCRATCH=1\n"
    shell_calls: list[str] = []

    def fake_shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        shell_calls.append(cmd)
        if "echo RUN=1" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, probe_out, "")
        return subprocess.CompletedProcess(["adb"], 0, "ACTIVE\n", "")

    ctl.dev.shell = MagicMock(side_effect=fake_shell)  # type: ignore[method-assign]
    ctl.dev.check_persistent_root = MagicMock(return_value=(True, "ARMED"))  # type: ignore[method-assign]
    ctl.stop_analog = MagicMock(return_value=(False, "still locked"))  # type: ignore[method-assign]
    ctl.remove_native_menu = MagicMock(return_value=(True, "ok"))  # type: ignore[method-assign]
    ctl.dev.uninstall_persistent_root = MagicMock(return_value=(True, "ok"))  # type: ignore[method-assign]

    ok, msg = ctl.uninstall_everything()
    assert ok is False
    assert "Safety abort" in msg
    ctl.stop_analog.assert_called_once()
    ctl.remove_native_menu.assert_not_called()
    ctl.dev.uninstall_persistent_root.assert_not_called()
    assert not any("rm -rf" in c for c in shell_calls)


def test_uninstall_everything_handles_legacy_partial_installs() -> None:
    """Earlier-version remnants (/vendor/odji_* without mod_n3_menu.so, mod_pc_display_exp.so, scratch) clean up."""
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    probe_out = "RUN=0\nV0=0\nSUP=0\nMENU=0\nODJI_V=1\nEXP=1\nBUNDLE=1\nSCRATCH=1\n"
    shell_calls: list[str] = []

    def fake_shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        shell_calls.append(cmd)
        if "echo RUN=0" in cmd or "echo RUN=1" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, probe_out, "")
        if "mod_pc_display_exp.so ] && echo EXISTS" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "GONE\n", "")
        if "/proc/mounts" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "/dev/block/vendor /vendor ext4 ro,relatime 0 0\n", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    ctl.dev.shell = MagicMock(side_effect=fake_shell)  # type: ignore[method-assign]
    ctl.dev.check_persistent_root = MagicMock(return_value=(False, "NOT INSTALLED"))  # type: ignore[method-assign]
    ctl.remove_native_menu = MagicMock(return_value=(True, "Removed menu"))  # type: ignore[method-assign]
    ctl.dev.run_in_dji_services = MagicMock(return_value=(0, ""))  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "Stock UI running"))  # type: ignore[method-assign]
    ctl._open_vendor_window = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ctl._close_vendor_window = MagicMock(return_value=True)  # type: ignore[method-assign]

    ok, msg = ctl.uninstall_everything()
    assert ok is True
    ctl.remove_native_menu.assert_called_once()
    assert any("mod_pc_display_exp.so" in call.args[0] for call in ctl.dev.run_in_dji_services.call_args_list)
    assert any("/data/local/tmp/run_pcd_exp.sh" in c for c in shell_calls)
    assert "mod_pc_display_exp.so" in msg


def test_query_analog_status_reuses_supplied_persist_armed() -> None:
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev.check_persistent_root = MagicMock(side_effect=AssertionError("should not be called"))  # type: ignore[method-assign]
    out = "BUNDLE=1\nMENU=1\nBOOTMENU=1\nDISP=0\nHOOK=0\n"
    ctl.dev.shell = MagicMock(return_value=subprocess.CompletedProcess(["adb"], 0, out, ""))  # type: ignore[method-assign]

    st = ctl.query_analog_status(persist_armed=True)
    assert st["adb_ok"] is True
    assert st["persist_armed"] is True
    assert st["menu_persistent"] is True
    ctl.dev.check_persistent_root.assert_not_called()


@pytest.mark.parametrize("platform,cycles", [("win32", True), ("linux", False)])
def test_run_in_dji_services_adb_handling(monkeypatch, tmp_path: Path, platform: str, cycles: bool) -> None:
    import sys
    import types

    tools_dir = tmp_path / "tools" / "root"
    tools_dir.mkdir(parents=True)
    (tools_dir / "vendor_push.py").write_text("# stub\n", encoding="utf-8")

    fake_vp = types.ModuleType("vendor_push")
    fake_vp.rce_cmd = lambda _cmd, timeout=45.0: (0, "", "")  # type: ignore[attr-defined]
    fake_libusb = types.ModuleType("libusb_package")
    fake_libusb.get_libusb1_backend = lambda: "stub"  # type: ignore[attr-defined]
    fake_usb = types.ModuleType("usb")
    fake_usb_core = types.ModuleType("usb.core")
    fake_usb_core.find = lambda *a, **kw: None  # type: ignore[attr-defined]
    fake_usb.core = fake_usb_core  # type: ignore[attr-defined]

    monkeypatch.setitem(sys.modules, "vendor_push", fake_vp)
    monkeypatch.setitem(sys.modules, "libusb_package", fake_libusb)
    monkeypatch.setitem(sys.modules, "usb", fake_usb)
    monkeypatch.setitem(sys.modules, "usb.core", fake_usb_core)
    monkeypatch.setattr("openn3display.device.find_opendji_root", lambda _p="": tmp_path)
    monkeypatch.setattr("openn3display.device.sys.platform", platform)

    slept: list[float] = []
    monkeypatch.setattr("openn3display.device.time.sleep", lambda s: slept.append(s))

    dev = DeviceController(StreamConfig())
    adb_calls: list[tuple[str, ...]] = []
    state_count = {"n": 0}

    def fake_adb(*args: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        adb_calls.append(args)
        if args == ("get-state",):
            state_count["n"] += 1
            # 1st call: before kill-server -> connected; 2nd: re-enumerating; 3rd: ready again
            return subprocess.CompletedProcess(["adb"], 0, "device\n" if state_count["n"] != 2 else "", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    dev.adb = fake_adb  # type: ignore[method-assign]
    rc, err = dev.run_in_dji_services("echo ok")
    assert rc == 0
    assert err == ""
    assert state_count["n"] == 3  # had_adb check + 2 readiness polls (2nd re-enumerating)
    # Windows cycles the adb server (WinUSB is exclusive); Linux must not (it wedges offline).
    assert (("kill-server",) in adb_calls) is cycles
    assert (("start-server",) in adb_calls) is cycles
    # Linux has no server-cycle delay, so it must settle to let the DUML command land.
    assert (2.0 in slept) is (not cycles)


def test_serialized_device_op_refreshes_only_after_fsm_idle() -> None:
    from fake_app import headless_app

    fake = headless_app()
    observed_idle: list[bool] = []
    done_ev = threading.Event()

    def record_refresh() -> None:
        observed_idle.append(fake._fsm.is_idle)
        done_ev.set()

    fake._refresh_all_status_async = MagicMock(side_effect=record_refresh)  # type: ignore[method-assign]
    finished = MagicMock()
    fake._run_serialized_device_op("TEST", lambda: None, on_done=finished, refresh_after=True)
    assert done_ev.wait(timeout=3.0)
    assert observed_idle == [True]
    finished.assert_called_once()


def test_launcher_waits_for_daemon_recovery_and_reverts_on_startup_abort() -> None:
    root = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
    launch_sh = (root / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    assert "wait_rf_switch_lock()" in launch_sh
    assert 'while [ "$i" -lt 225 ]' in launch_sh
    assert 'if [ "$i" -ge 25 ] && ! daemon_running && [ ! -d "$RUN_DIR/rf-switch.lock" ]' in launch_sh
    assert "do_stop --revert" in launch_sh
    assert "do_recover --revert" in launch_sh
    assert 's2_rf_switch.sh" revert' in launch_sh


def test_daemon_and_ap_hook_site5_recovery_hardening() -> None:
    root = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
    daemon_src = (root / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    disp_src = (root / "n3_analog_disp.c").read_text(encoding="utf-8")
    assert "static int n3_tune_and_clock(int fd, u32 nf)" in daemon_src
    assert "site5_reclock" in daemon_src
    assert "int site5 = (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000005u);" in daemon_src
    # The in-place re-arm runs only when the L1C 0xc001 consumer is moving.
    assert "site5 && !site5_reclock && q_frozen != 0" in daemon_src
    assert "PATH_DISP_STOP" in disp_src


def test_analog_install_native_menu_requires_verified_vendor_backups() -> None:
    ctl = AnalogController(StreamConfig())
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev.adb = MagicMock()  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(
        return_value=MagicMock(returncode=0, stdout="DEV=e3t_zv300\nFW1=01.00.0900\n", stderr="")
    )  # type: ignore[method-assign]
    ctl.dev.run_in_dji_services = MagicMock(return_value=(0, ""))  # type: ignore[method-assign]
    ctl.dev.query_status = MagicMock(return_value=MagicMock(battery_percent=80))  # type: ignore[method-assign]
    with patch("openn3display.mod_manager.verify_vendor_backups", return_value=(False, "missing vendor.img")):
        ok, msg = ctl.install_native_menu()
    assert not ok
    assert "Verified vendor backups are required" in msg
    ctl.dev.run_in_dji_services.assert_not_called()
    ctl.dev.adb.assert_not_called()  # nothing was copied either


def _menu_ui_controller(counts: list[str]) -> AnalogController:
    ctl = AnalogController(StreamConfig())
    seen = iter(counts)

    def shell(cmd: str, *_a, **_k):
        if "menu_helper.pid" in cmd and cmd.startswith("cat"):
            return MagicMock(returncode=0, stdout="123\n", stderr="")
        if "grep -o 'N3 guard ready'" in cmd:
            return MagicMock(returncode=0, stdout=next(seen), stderr="")
        return MagicMock(returncode=0, stdout="", stderr="")

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    ctl.dev.run_in_dji_services = MagicMock(return_value=(0, ""))  # type: ignore[method-assign]
    return ctl


def test_menu_ui_is_started_once_through_the_helper() -> None:
    ctl = _menu_ui_controller(["0 0 0", "1 1 1", "1 1 1"])
    with patch("openn3display.analog.time.sleep"):
        ctl._start_single_menu_ui()
    # The USB helper can run a payload twice: it may start the singleton
    # helper, but never dji_glasses itself.
    for call in ctl.dev.run_in_dji_services.call_args_list:
        assert "dji_glasses" not in call.args[0] and "LD_PRELOAD" not in call.args[0]
    commands = [c.args[0] for c in ctl.dev.shell.call_args_list]
    assert sum("glasses_start" in c and c.startswith("echo 1") for c in commands) == 1


def test_menu_ui_rejects_a_duplicate_instance() -> None:
    ctl = _menu_ui_controller(["1 1 1", "1 2 2"])
    with patch("openn3display.analog.time.sleep"), pytest.raises(RuntimeError, match="More than one"):
        ctl._start_single_menu_ui()


def test_packaged_entry_point_routes_every_cli_command() -> None:
    """A command missing here opened the GUI from OpenN3Display.exe (analog-dvr, 2026-12-14)."""
    src = Path(__file__).resolve().parents[1] / "src" / "openn3display"
    commands = set(re.findall(r'sub\.add_parser\(\s*"([^"]+)"', (src / "cli.py").read_text(encoding="utf-8")))
    entry = (src / "__main__.py").read_text(encoding="utf-8")
    routed = set(re.findall(r'^ {8}"([^"]+)",$', entry, re.MULTILINE))
    assert "analog-dvr" in commands
    assert routed - {"--help", "-h", "--version"} == commands
