# SPDX-License-Identifier: GPL-3.0-or-later
"""Second batch of faults from the code review of 2026-12-16: the window, adb and the report."""

from __future__ import annotations

import json
from pathlib import Path
import re
import subprocess
import threading
import time
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import MagicMock, PropertyMock, patch
import zipfile

import pytest

from fake_app import headless_app
from openn3display import app as app_mod, cli, device, diagnostics, flow, gpu_probe, paths, stream_checks
from openn3display.config import StreamConfig, load_settings, save_settings
from openn3display.device import DeviceController
from openn3display.state import AppState, DeviceTaskRunner, StateMachine
from test_window import window  # noqa: F401  (fixture)

REPO = Path(__file__).resolve().parents[1]


def wait(until: Callable[[], Any], seconds: float = 5.0) -> None:
    end = time.monotonic() + seconds
    while not until() and time.monotonic() < end:
        time.sleep(0.005)
    assert until()


# ------------------------------------------------------------------ which device (A2-10)

class Usb:
    """What adb.exe says with these devices attached: {serial: (ro.product.device, user id)}."""

    def __init__(self, **devices: tuple[str, int]) -> None:
        self.devices = devices
        self.ran: list[tuple[str, str]] = []  # (serial, command) of every command a device got

    def run(self, cmd: list[str], timeout: float = 20.0, **_text: str) -> subprocess.CompletedProcess[str]:
        args, serial = cmd[1:], ""
        if args[0] == "-s":
            serial, args = args[1], args[2:]
        if args[0] == "devices":
            rows = "".join(f"{s}\tdevice\n" for s in self.devices)
            return self.answer(0, f"List of devices attached\n{rows}\n")
        if args[0] in ("kill-server", "start-server"):
            return self.answer(0)
        if serial and serial not in self.devices:
            return self.answer(1, err=f"adb.exe: device '{serial}' not found\n")
        if not serial and len(self.devices) != 1:
            return self.answer(1, err="adb.exe: more than one device/emulator\n" if self.devices
                               else "adb.exe: no devices/emulators found\n")
        serial = serial or next(iter(self.devices))
        name, uid = self.devices[serial]
        self.ran.append((serial, " ".join(args)))
        out = "device\n" if args[0] == "get-state" else ""
        if "id" in re.split(r"\W+", " ".join(args)):
            out += f"uid={uid}(x) gid={uid}(x)\n"
        if "ro.product.device" in args[-1]:
            out += f"DEV={name}\n"
        return self.answer(0, out)

    @staticmethod
    def answer(rc: int, out: str = "", err: str = "") -> subprocess.CompletedProcess[str]:
        return subprocess.CompletedProcess("adb", rc, out, err)


N3, PHONE, EMULATOR = ("e3t_zv300", 0), ("pixel", 2000), ("emu64x", 0)


@pytest.fixture
def usb(monkeypatch: pytest.MonkeyPatch) -> Usb:
    u = Usb(n3=N3)
    monkeypatch.setattr(device, "_goggles_serial", "", raising=False)
    monkeypatch.setattr(DeviceController, "_run", lambda _self, cmd, timeout=20.0, **kw: u.run(cmd, timeout, **kw))
    return u


def test_goggles_alone_are_used_without_extra_commands(usb: Usb) -> None:
    assert DeviceController(StreamConfig()).shell("ls").returncode == 0
    assert usb.ran == [("n3", "shell ls")]


def test_a_phone_beside_the_goggles_is_left_alone(usb: Usb) -> None:
    usb.devices = {"phone": PHONE, "n3": N3}
    assert DeviceController(StreamConfig()).shell("ls").returncode == 0
    assert DeviceController(StreamConfig()).shell("pwd").returncode == 0  # another controller, same goggles
    assert [(s, c) for s, c in usb.ran if "getprop" not in c] == [("n3", "shell ls"), ("n3", "shell pwd")]


def test_goggles_with_a_new_serial_are_found_again(usb: Usb) -> None:
    usb.devices = {"phone": PHONE, "n3": N3}
    dev = DeviceController(StreamConfig())
    dev.shell("ls")
    usb.devices = {"phone": PHONE}
    assert dev.shell("rm x").returncode != 0
    usb.devices = {"phone": PHONE, "other": N3}
    assert dev.shell("pwd").returncode == 0
    assert ("other", "shell pwd") in usb.ran
    assert not any(s == "phone" and "getprop" not in c for s, c in usb.ran)


def test_two_goggles_are_refused_with_a_clear_text(usb: Usb) -> None:
    usb.devices = {"a": N3, "b": N3}
    r = DeviceController(StreamConfig()).shell("rm x")
    assert r.returncode != 0 and "More than one pair of goggles" in r.stderr
    assert not any("rm x" in c for _s, c in usb.ran)


def test_a_failed_command_on_the_goggles_is_not_run_twice(usb: Usb, monkeypatch: pytest.MonkeyPatch) -> None:
    ran: list[str] = []

    def run(_self: Any, cmd: list[str], timeout: float = 20.0, **_k: str) -> subprocess.CompletedProcess[str]:
        ran.append(cmd[-1])
        return Usb.answer(1, err="mount: device 'mmcblk0p16' not found\n")

    monkeypatch.setattr(DeviceController, "_run", run)
    assert DeviceController(StreamConfig()).shell("mount x").returncode == 1
    assert ran == ["mount x"]


@pytest.mark.parametrize("other", [PHONE, EMULATOR])
def test_another_device_alone_is_not_taken_for_the_goggles(
    usb: Usb, monkeypatch: pytest.MonkeyPatch, other: tuple[str, int]
) -> None:
    monkeypatch.setattr("time.sleep", lambda _s: None)
    usb.devices = {"other": other}
    dev = DeviceController(StreamConfig())
    assert dev.wait_for_adb_ready(timeout=0.05) is False

    def toggle(_cmd: str, timeout: float = 20.0) -> tuple[int, str]:
        usb.devices = {"other": other, "n3": N3}
        return 0, ""

    monkeypatch.setattr(dev, "run_in_dji_services", toggle)
    ok, _msg = dev.enable_adb_session(timeout_sec=2.0)
    assert ok
    assert dev.wait_for_adb_ready(timeout=0.5)
    dev.shell("ls")
    assert usb.ran[-1] == ("n3", "shell ls")


def test_the_partition_backup_reads_the_goggles_too(usb: Usb) -> None:
    usb.devices = {"phone": PHONE, "n3": N3}
    dev = DeviceController(StreamConfig())
    dev.shell("sha256sum x")
    assert dev.adb_command("exec-out", "dd")[1:] == ["-s", "n3", "exec-out", "dd"]
    source = (REPO / "src/openn3display/mod_manager.py").read_text(encoding="utf-8")
    assert "adb_exe" not in source


# ------------------------------------------------------------------ why adb failed (A1-10, A2-13)

def test_a_timeout_is_shown_as_one(monkeypatch: pytest.MonkeyPatch) -> None:
    dev = DeviceController(StreamConfig())

    def run(cmd: list[str], timeout: float = 20.0, **_k: str) -> None:
        raise subprocess.TimeoutExpired(cmd, timeout)

    monkeypatch.setattr(dev, "_run", run)
    with pytest.raises(subprocess.TimeoutExpired) as err:
        dev.shell("a long script " * 40, timeout=8.0)
    assert flow.last_line(str(err.value)) == "The goggles didn't answer within 8 s."


@pytest.mark.parametrize(("helper", "text"), [
    (lambda *_a, **_k: (4, "no DJI USB device"), "no DJI USB device"),
    (lambda *_a, **_k: (1, "vendor_push.py not found"), "vendor_push.py not found"),
    (MagicMock(side_effect=ImportError("No module named 'usb'")), "No module named 'usb'"),
])
def test_connecting_says_why_it_failed(monkeypatch: pytest.MonkeyPatch, helper: Any, text: str) -> None:
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "shell", lambda *_a, **_k: Usb.answer(1, err="no devices/emulators found"))
    monkeypatch.setattr(dev, "run_in_dji_services", helper)
    monkeypatch.setattr("time.sleep", lambda _s: None)
    ok, msg = dev.enable_adb_session(timeout_sec=0.05)
    assert not ok and text in msg


def test_a_missing_adb_is_reported_at_once(monkeypatch: pytest.MonkeyPatch) -> None:
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "_run", MagicMock(side_effect=FileNotFoundError(2, "not found")))
    monkeypatch.setattr(dev, "run_in_dji_services", lambda *_a, **_k: pytest.fail("nothing to ask without adb"))
    ok, msg = dev.enable_adb_session(timeout_sec=20.0)
    assert not ok and "adb.exe" in msg


def test_persistent_root_may_still_come_up_after_the_helper_failed(monkeypatch: pytest.MonkeyPatch) -> None:
    dev = DeviceController(StreamConfig())
    out = iter([Usb.answer(1), Usb.answer(1), Usb.answer(0, "uid=0(root)\n")])
    monkeypatch.setattr(dev, "shell", lambda *_a, **_k: next(out))
    monkeypatch.setattr(dev, "run_in_dji_services", lambda *_a, **_k: (4, "busy"))
    monkeypatch.setattr("time.sleep", lambda _s: None)
    assert dev.enable_adb_session(timeout_sec=2.0)[0]


def test_adb_from_winget_is_found(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    exe = tmp_path / "Microsoft/WinGet/Packages/Google.PlatformTools_x/platform-tools/adb.exe"
    exe.parent.mkdir(parents=True)
    exe.write_bytes(b"")
    monkeypatch.setenv("LOCALAPPDATA", str(tmp_path))
    monkeypatch.setattr(paths.shutil, "which", lambda _n: None)
    monkeypatch.setattr(paths, "_portable_bin_candidates", lambda _n: [])
    assert Path(paths.find_adb()) == exe


# ------------------------------------------------------------------ closing (A1-03, A1-04, A1-08)

def test_closing_does_not_freeze_while_a_worker_talks_to_the_window(window: Any) -> None:  # noqa: F811
    """The worker's after() waits for the Tk thread, and the Tk thread used to wait for the worker."""
    steps: list[str] = []
    beats: list[float] = []
    inside = threading.Event()

    def work(cancel: threading.Event) -> None:
        inside.set()
        assert cancel.wait(5.0)
        time.sleep(0.3)
        window.after(0, lambda: None)  # it looked at _closing just before the window was closed
        steps.append("DJI screen is back")

    def beat() -> None:
        beats.append(time.monotonic())
        window.after(20, beat)

    closed = MagicMock(side_effect=lambda: (steps.append("window closed"), window.quit()))
    with patch.object(window, "destroy", closed):
        assert window._tasks.submit_exclusive(AppState.DEVICE_OP, "Copying the last clip", work)
        assert inside.wait(5.0)
        window.after(0, beat)
        window.after(50, window._on_close)
        window.after(100, window._on_close)  # a second click on X changes nothing
        window.after(10_000, window.quit)
        window.mainloop()
        assert "Copying the last clip" in window.title()
    assert steps == ["DJI screen is back", "window closed"]
    assert max(b - a for a, b in zip(beats, beats[1:])) < 0.25  # the window kept answering


def test_closing_gives_up_on_a_stuck_task_but_never_on_a_critical_one() -> None:
    for critical, closes in ((False, True), (True, False)):
        app = headless_app(AppState.CLOSING)
        app._tasks = MagicMock(has_active_exclusive=True, has_active_critical=critical)
        app.after, app.destroy = MagicMock(), MagicMock()
        app._destroyed = False
        app._close_by = time.monotonic() - 1.0
        app._wait_closed()
        assert app.destroy.called is closes and app.after.called is not closes


def test_a_stream_that_ends_by_itself_does_not_break_stop_and_close() -> None:
    worker = MagicMock()
    for press in ("_on_stop_stream", "_on_force_restore", "_on_close"):
        app = headless_app(AppState.STREAMING)
        app._set = MagicMock()
        app._tasks = MagicMock(has_active_critical=False, has_active_exclusive=True)
        app._hotkey, app.title, app.after, app._destroyed = MagicMock(), MagicMock(), MagicMock(), False
        # The worker thread clears it between two looks.
        with patch.object(app_mod.OpenN3DisplayApp, "_stream_worker", create=True,
                          new_callable=PropertyMock, side_effect=[worker, None, None]):
            getattr(app, press)()
    assert worker.stop.call_count == 3


# ------------------------------------------------------------------ reading the goggles (A1-05, A1-06, A1-09)

def test_an_operation_during_a_reading_does_not_leave_the_buttons_off() -> None:
    app = headless_app()
    app._tasks = MagicMock()
    app._refresh_all_status_async()
    assert app.m.working
    assert app._run_serialized_device_op("Recording", lambda: None)
    assert not app.m.working


def test_a_channel_bar_does_nothing_while_the_goggles_are_read() -> None:
    app = headless_app()
    app._analog = MagicMock()
    app._analog_op = MagicMock()
    app.m.live = flow.Live(True, "R5", 5806)
    app.m.connect = "read"
    app._on_pick_channel("R", 1)
    app._analog_op.assert_not_called()
    app.m.connect = ""
    app._on_pick_channel("R", 1)
    app._analog_op.assert_called_once()


def test_a_failed_automatic_reading_is_named_right_and_tried_again() -> None:
    app = headless_app()
    with patch.object(app_mod, "DeviceController") as dev, patch.object(app_mod, "goggles_on_usb", lambda: "ready"), \
         patch.object(app_mod, "read_goggles", side_effect=RuntimeError("still starting")), \
         patch.object(app_mod.time, "sleep"):
        dev.return_value.wait_for_adb_ready.return_value = True
        app._refresh_all_status_async()
        wait(lambda: app.m.connect == "failed")
        assert flow.connect_view(app.m).title == "Couldn't read the goggles"

        app._tasks = MagicMock()
        looks: list[bool] = []
        app._watch_goggles = lambda _epoch, _known, quiet, _net, _tick: looks.append(quiet)
        app._tasks.submit_background.side_effect = lambda _name, work: work()
        app._safe_after = MagicMock()
        for _ in range(20):
            app._watch()
    assert looks.count(True) == 2


def test_a_failed_connect_is_not_repeated_by_itself() -> None:
    app = headless_app()
    app.m.connect, app.m.adb_came_on = "failed", False
    app._tasks, app._safe_after = MagicMock(), MagicMock()
    app._tasks.submit_background.side_effect = lambda _name, work: work()
    looks: list[bool] = []
    app._watch_goggles = lambda _epoch, _known, quiet, _net, _tick: looks.append(quiet)
    for _ in range(20):
        app._watch()
    assert looks == [False] * 20


def test_a_switched_off_menu_is_not_read_again_and_again() -> None:
    app = headless_app()
    app._tasks, app._safe_after = MagicMock(), MagicMock()
    app.m.setup, app.m.restart = "restart", "no_menu"
    for _ in range(4):
        app._watch()
    app._tasks.submit_background.assert_not_called()
    app.m.restart = "waiting"
    for _ in range(4):
        app._watch()
    assert app._tasks.submit_background.call_count == 2


# ------------------------------------------------------------------ small things in the window (A1-12, A1-13)

def test_an_error_in_the_background_reaches_the_log_once() -> None:
    told: list[str] = []
    tasks = DeviceTaskRunner(StateMachine(), on_bg_error=told.append)
    for _ in range(3):
        ended = threading.Event()

        def work() -> None:
            ended.set()
            raise ValueError("odd registry entry")

        wait(lambda: tasks.submit_background("watch", work))
        assert ended.wait(2.0)
    wait(lambda: told)
    time.sleep(0.05)
    assert len(told) == 1 and "watch" in told[0] and "odd registry entry" in told[0]


def test_the_window_logs_background_errors(window: Any) -> None:  # noqa: F811
    window._tasks.submit_background("x", lambda: 1 / 0)
    wait(lambda: any("division by zero" in line for line in list(window._log_queue.queue)))


def test_a_hidden_spinner_rests(window: Any) -> None:  # noqa: F811
    import tkinter as tk

    from openn3display.ui.widgets import Mark

    def frames(mark: Any, seconds: float) -> int:
        seen, end = 0, time.monotonic() + seconds
        last = mark._frame
        while time.monotonic() < end:
            window.update()
            seen += mark._frame != last
            last = mark._frame
            time.sleep(0.005)
        return seen

    window.deiconify()
    window.update()
    if not window.winfo_viewable():
        pytest.skip("no visible window here")
    box = tk.Toplevel(window)
    mark = Mark(box, window.theme, "now")
    mark.pack()
    assert frames(mark, 1.2) >= 4
    mark.pack_forget()
    window.update()
    assert frames(mark, 0.6) <= 1
    mark.pack()
    assert frames(mark, 1.2) >= 4
    box.destroy()


# ------------------------------------------------------------------ encoder check (A1-11)

@pytest.fixture
def probes(monkeypatch: pytest.MonkeyPatch) -> list[str]:
    tested: list[str] = []

    def ffmpeg(_exe: str, codec: str, _args: list[str]) -> tuple[bool, str]:
        tested.append(codec)
        return True, "OK"

    def native(_exe: str = "") -> tuple[bool, str]:
        tested.append("native")
        return False, "no NVIDIA card"

    monkeypatch.setattr(gpu_probe, "probe_ffmpeg_encoder", ffmpeg)
    monkeypatch.setattr(gpu_probe, "probe_dxgi_nvenc", native)
    return tested


def encoder_dev(mode: str) -> Any:
    return SimpleNamespace(cfg=StreamConfig(encoder_mode=mode), encoder="")  # type: ignore[arg-type]


def test_automatic_stops_at_the_first_encoder_that_works(probes: list[str]) -> None:
    dev = encoder_dev("auto")
    assert stream_checks.check_encoder(dev) == (True, "")
    assert probes == ["native", "h264_nvenc"] and dev.encoder == "d3d11-nvenc"


@pytest.mark.parametrize(("mode", "codec"), [("qsv-zc", "h264_qsv"), ("nvenc-cpu", "h264_nvenc")])
def test_a_chosen_encoder_is_the_only_one_tested(probes: list[str], mode: str, codec: str) -> None:
    assert stream_checks.check_encoder(encoder_dev(mode)) == (True, "")
    assert probes == [codec]


def test_cancel_ends_the_encoder_check(probes: list[str]) -> None:
    cancel = threading.Event()
    cancel.set()
    assert stream_checks.check_encoder(encoder_dev("auto"), cancel) == (False, "Cancelled")
    assert probes == []


def test_the_first_look_at_the_pc_still_tests_every_encoder(probes: list[str]) -> None:
    assert gpu_probe.detect_best_encoder().available_modes == ("d3d11-nvenc", "qsv-zc", "amf-d3d11")


# ------------------------------------------------------------------ settings (A2-29)

def test_one_bad_setting_does_not_reset_the_others(tmp_path: Path) -> None:
    path = tmp_path / "settings.json"
    good = StreamConfig(bitrate="20M", host="10.0.0.7", transport_mode="usb-adb")
    path.write_text(json.dumps({**good.to_dict(), "fps": "abc", "port": 0}), encoding="utf-8")
    before = path.read_bytes()
    told: list[str] = []
    cfg = load_settings(path, on_warn=told.append)
    assert (cfg.bitrate, cfg.host, cfg.transport_mode) == ("20M", "10.0.0.7", "usb-adb")
    assert (cfg.fps, cfg.port) == (60, 5572)
    assert "fps" in told[0] and "port" in told[0]
    save_settings(cfg, path)
    assert (tmp_path / "settings.json.bad").read_bytes() == before


def test_an_unreadable_settings_file_is_kept(tmp_path: Path) -> None:
    path = tmp_path / "settings.json"
    path.write_text('{"bitrate": "20M", ', encoding="utf-8")
    assert load_settings(path, on_warn=lambda _m: None) == StreamConfig()
    assert (tmp_path / "settings.json.bad").read_text(encoding="utf-8").startswith('{"bitrate"')


# ------------------------------------------------------------------ the support report (A2-22, A2-23)

def test_every_log_in_the_report_is_one_that_something_writes() -> None:
    sources = [p for pattern in ("*.c", "*.h", "*.sh") for p in (REPO / "device").rglob(pattern)]
    sources += [REPO / "src/openn3display" / n for n in ("analog.py", "device.py")]
    text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in sources)
    names = [remote.rsplit("/", 1)[1] for remote, _arc in diagnostics.GOGGLES_LOG_FILES]
    assert [n for n in names if n not in text] == []
    for needed in ("analog_start.log", "rf-switch.log", "v0.log", "n3_menu.log", "guard_attach.log", "lk-uart.log",
                   "vendor_txn.log", "persist.log", "pc-display.log"):
        assert needed in names


def test_the_report_names_missing_logs_and_hides_the_user_name(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    home = Path(r"C:\Users\Jane Doe")
    monkeypatch.setattr(diagnostics.Path, "home", classmethod(lambda _c: home))
    log, settings = tmp_path / "app.log", tmp_path / "settings.json"
    log.write_text("saved C:\\Users\\Jane Doe\\Videos\\a.mp4 and c:/users/jane doe/x\n", encoding="utf-8")
    settings.write_text(json.dumps({"adb_path": r"C:\Users\Jane Doe\adb.exe"}), encoding="utf-8")

    def shell(cmd: str, timeout: float = 3.0) -> subprocess.CompletedProcess[str]:
        if "v0.log" in cmd:
            return Usb.answer(3)
        return Usb.answer(0, "text")

    path, files = diagnostics.export_support_bundle(
        SimpleNamespace(shell=shell), status_text=r"Failed: C:\Users\Jane Doe\clip.mp4",
        out_dir=tmp_path, log_path=log, settings_path=settings,
    )
    with zipfile.ZipFile(path) as zf:
        everything = "\n".join(zf.read(n).decode("utf-8") for n in zf.namelist())
        summary = zf.read("summary.txt").decode("utf-8")
        assert json.loads(zf.read("pc/settings.json"))["adb_path"] == r"%USERPROFILE%\adb.exe"
    assert "jane" not in everything.lower()
    assert "v0.log: not on the goggles" in summary
    assert "goggles/v0.log" not in files and "goggles/rf-switch.log" in files


# ------------------------------------------------------------------ command line (A2-24, A2-25)

def test_stream_reports_a_dji_screen_that_stays_off(capsys: pytest.CaptureFixture[str],
                                                    monkeypatch: pytest.MonkeyPatch) -> None:
    from openn3display.platforms.windows import WINDOWS
    monkeypatch.setattr(cli, "get_platform", lambda: WINDOWS)
    with patch.object(cli, "load_settings", return_value=StreamConfig()), patch.object(cli, "DeviceController") as dev, \
         patch.object(cli, "StreamWorker") as worker:
        dev.return_value.start_receiver.return_value = (True, "")
        dev.return_value.encoder = "qsv-zc"
        worker.return_value.run.return_value = SimpleNamespace(frames=10)
        dev.return_value.restore_stock_ui.return_value = (False, "no answer")
        assert cli.main(["stream"]) == 1
        assert "no answer" in capsys.readouterr().err
        dev.return_value.restore_stock_ui.return_value = (True, "")
        assert cli.main(["stream"]) == 0


def test_backup_commands_use_the_folder_from_the_settings(tmp_path: Path) -> None:
    cfg = StreamConfig(backup_dir=str(tmp_path))
    with patch.object(cli, "load_settings", return_value=cfg), patch.object(cli, "ModManager") as mgr, \
         patch.object(cli, "verify_vendor_backups", return_value=(True, "")) as verify:
        mgr.return_value.backup_vendor_partitions.return_value = (True, "")
        cli.main(["verify-backups"])
        cli.main(["backup-vendor"])
        verify.assert_called_once_with(str(tmp_path))
        mgr.return_value.backup_vendor_partitions.assert_called_once_with(str(tmp_path))
        cli.main(["verify-backups", "--backup-dir", "D:\\x"])
        assert verify.call_args.args == ("D:\\x",)


@pytest.mark.parametrize("error", [subprocess.TimeoutExpired("adb", 5), FileNotFoundError("adb")])
def test_analog_status_without_an_answer_is_one_line(error: Exception, capsys: pytest.CaptureFixture[str]) -> None:
    with patch.object(cli, "load_settings", return_value=StreamConfig()), patch.object(cli, "Installer") as inst:
        inst.return_value.dev.enable_adb_session.return_value = (True, "")
        inst.return_value.read.side_effect = error
        assert cli.main(["analog-status"]) == 1
    assert "FAILED" in capsys.readouterr().out


def test_offline_transport_is_kicked_with_reconnect(monkeypatch: pytest.MonkeyPatch) -> None:
    """On Linux adb lingers 'offline' after a DUML round-trip; wait_for_adb_ready must reconnect."""
    monkeypatch.setattr("time.sleep", lambda _s: None)
    monkeypatch.setattr(device, "_goggles_serial", "SERIAL", raising=False)
    dev = DeviceController(StreamConfig())
    calls: list[tuple[str, ...]] = []
    states = iter(["offline", "device"])  # offline first, then online after the kick

    def fake_adb(*args: str, timeout: float = 20.0) -> subprocess.CompletedProcess:
        calls.append(args)
        if args[0] == "get-state":
            return subprocess.CompletedProcess("adb", 0, next(states), "")
        return subprocess.CompletedProcess("adb", 0, "", "")

    monkeypatch.setattr(dev, "adb", fake_adb)
    assert dev.wait_for_adb_ready(timeout=5.0)
    assert ("reconnect", "offline") in calls
