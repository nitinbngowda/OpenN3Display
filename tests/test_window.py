# SPDX-License-Identifier: GPL-3.0-or-later
"""What the window does with clicks and answers, with stand-ins for the goggles."""

from __future__ import annotations

from contextlib import contextmanager, nullcontext
import threading
import time
from typing import Any, Callable, Iterator
from unittest.mock import MagicMock, patch

import pytest

from fake_app import headless_app
from openn3display import app as app_mod
from openn3display.app import Reading
from openn3display.config import StreamConfig
from openn3display.flow import Live
from openn3display.install import Outcome
from openn3display.state import AppState
from openn3display.streamer import StreamStats
from openn3display.ui import sprites
from openn3display.ui.widgets import Text
from test_flow import NEW, OLD, goggles, split_goggles


def wait(condition: Callable[[], object], timeout: float = 5.0) -> None:
    end = time.monotonic() + timeout
    while not condition():
        assert time.monotonic() < end, "timed out"
        time.sleep(0.01)


def reading(g: Any = None, live: Live = Live()) -> Reading:
    return Reading(g or goggles(), live, True, True)


@contextmanager
def stand_ins(read: Any = None, **installer: Any) -> Iterator[MagicMock]:
    """Replace everything that talks to the goggles."""
    ins = MagicMock(**installer)
    with patch.object(app_mod, "read_goggles", side_effect=read or (lambda _cfg: reading())), \
         patch.object(app_mod, "Installer", return_value=ins) as cls, \
         patch.object(app_mod, "DeviceController") as dev, \
         patch.object(app_mod, "AnalogController") as analog, \
         patch.object(app_mod, "goggles_on_usb", return_value="ready"), \
         patch.object(app_mod, "save_settings"):
        ins.cls, ins.dev_cls, ins.analog_cls = cls, dev, analog
        yield ins


# ------------------------------------------------------------------ connecting

def test_connect_reads_the_goggles() -> None:
    app = headless_app()
    with stand_ins() as ins:
        ins.dev_cls.return_value.enable_adb_session.return_value = (True, "on")
        app._on_connect()
        wait(lambda: app._fsm.is_idle and app.m.goggles)
    assert app.m.connect == "" and app.m.fast_ready


def test_failed_connect_keeps_the_reason() -> None:
    app = headless_app()
    app._page = "Device"
    with stand_ins() as ins:
        ins.dev_cls.return_value.enable_adb_session.return_value = (False, "Timed out")
        app._on_connect()
        wait(lambda: app.m.connect == "failed")
    assert app.m.connect_error == "Timed out" and app.m.goggles is None
    assert app._page == "Analog"  # where the reasons are shown


def test_goggles_with_adb_on_are_read_without_a_click() -> None:
    app = headless_app()
    app._refresh_all_status_async = MagicMock()
    app._seen(0, "ready", False, True, False, False, None)
    app._refresh_all_status_async.assert_not_called()
    app._seen(0, "ready", False, True, True, False, None)
    app._refresh_all_status_async.assert_called_once()


def test_one_missed_answer_does_not_lose_the_goggles() -> None:
    app = headless_app()
    app.m.goggles, app.m.usb = goggles(), "ready"
    app._seen(0, "absent", True, True, True, True, None)
    assert app.m.goggles is not None
    app._seen(0, "ready", True, True, True, True, {"analog_running": False, "dji_screen": True})
    app._seen(0, "absent", True, True, True, True, None)
    assert app.m.goggles is not None
    app._seen(0, "absent", True, True, True, True, None)
    assert app.m.goggles is None


def test_an_old_answer_is_dropped_after_a_change() -> None:
    app = headless_app()
    app.m.goggles = goggles()
    app._status_epoch = 5
    for _ in range(3):
        app._seen(4, "absent", True, True, True, False, None)
    assert app.m.goggles is not None


def test_nobody_looks_at_the_goggles_while_something_runs() -> None:
    app = headless_app(AppState.STREAMING)
    app._safe_after = lambda *_a: None
    app._tasks = MagicMock()
    app._watch()
    app._tasks.submit_background.assert_not_called()


# ------------------------------------------------------------------ install and update

def test_install_goes_on_to_the_restart_check() -> None:
    app = headless_app()
    app.m.goggles = NEW
    with stand_ins() as ins:
        ins.run.return_value = Outcome(True, "ok", changed=True)
        app._on_install()
        wait(lambda: app.m.setup == "restart" and app._fsm.is_idle)
    ins.run.assert_called_once_with(components=("analog",), reinstall=False)
    assert app.m.first_time

    app._restart_seen(0, "starting", None)  # an answer from before the install
    assert app.m.restart == "waiting"
    app._restart_seen(app._status_epoch, "starting", None)
    assert app.m.setup == "restart" and app.m.restart == "starting"
    app._restart_seen(app._status_epoch, "ready", reading())
    assert app.m.setup == "done"


@pytest.mark.parametrize(
    ("target", "expected"),
    [("analog", ("analog",)), ("digital", ("digital",))],
)
def test_install_buttons_pass_the_selected_components(target: str, expected: tuple[str, ...]) -> None:
    app = headless_app()
    app.m.goggles = NEW
    with stand_ins() as ins:
        ins.run.return_value = Outcome(True, "ok")
        app._on_install(target=target)
        wait(lambda: app.m.setup == "restart" and app._fsm.is_idle)
    ins.run.assert_called_once_with(components=expected, reinstall=False)
    assert app.m.install_target == target


def test_uninstall_button_removes_only_the_selected_component() -> None:
    app = headless_app()
    app.m.goggles = split_goggles("same", "same")
    with stand_ins() as ins:
        ins.analog_cls.return_value.uninstall_component.return_value = (True, "Digital uninstalled.")
        app._on_uninstall_component("digital")
        wait(lambda: app.m.analog_busy == "" and app._fsm.is_idle)
    ins.analog_cls.return_value.uninstall_component.assert_called_once_with("digital")
    assert app.m.notices["Digital"].title == "Digital uninstalled"


def test_failed_update_keeps_its_steps_on_screen_and_can_be_retried() -> None:
    app = headless_app()
    app.m.goggles = OLD

    def run(**_k: Any) -> Outcome:
        on_step = ins.cls.call_args.kwargs["on_step"]
        on_step("backup", "done", "")
        on_step("copy", "fail", "cable")
        return Outcome(False, "cable", "copy")

    with stand_ins(read=lambda _cfg: reading(OLD)) as ins:
        ins.run.side_effect = run
        app._on_install()
        wait(lambda: app.m.setup == "failed" and app._fsm.is_idle)
        assert app.m.marks == {"backup": "done", "copy": "fail"} and app.m.old_version == "0.3.3"
        app._on_install()
        wait(lambda: ins.run.call_count == 2 and app.m.setup == "failed" and app._fsm.is_idle)


def test_install_runs_as_a_step_that_closing_waits_for() -> None:
    app = headless_app()
    app.m.goggles = OLD
    hold, inside = threading.Event(), threading.Event()

    def run(**_k: Any) -> Outcome:
        inside.set()
        hold.wait(5)
        return Outcome(True, "ok")

    with stand_ins() as ins:
        ins.run.side_effect = run
        app._on_install()
        assert inside.wait(5)
        assert app._tasks.has_active_critical
        app._on_force_restore()  # must not interrupt it either
        assert not app._tasks.cancel_event.is_set()
        hold.set()
        wait(lambda: app._fsm.is_idle)


def test_choose_gs_key_saves_a_valid_file_and_rejects_a_bad_one(tmp_path, monkeypatch: pytest.MonkeyPatch) -> None:
    app = headless_app()
    good = tmp_path / "custom-gs.key"
    good.write_bytes(bytes(range(64)))
    bad = tmp_path / "wrong.key"
    bad.write_bytes(b"short")
    picker = MagicMock(return_value=str(good))
    monkeypatch.setattr(app_mod.filedialog, "askopenfilename", picker)
    with patch.object(app_mod, "save_settings") as save:
        app._on_choose_gs_key()
    assert app.cfg.gs_key_path == str(good)
    assert app.m.gs_key_path == str(good) and app.m.gs_key_valid
    assert app.m.notices["Digital"].title == "GS key selected"
    save.assert_called_once()

    picker.return_value = str(bad)
    with patch.object(app_mod, "save_settings") as save:
        app._on_choose_gs_key()
    assert app.cfg.gs_key_path == str(good)
    assert app.m.notices["Digital"].title == "Invalid GS key"
    save.assert_not_called()


def test_choosing_a_gs_key_applies_it_when_the_goggles_are_already_installed(
    tmp_path, monkeypatch: pytest.MonkeyPatch
) -> None:
    app = headless_app()
    app.m.goggles = goggles()
    key = tmp_path / "gs.key"
    key.write_bytes(bytes(range(64)))
    monkeypatch.setattr(app_mod.filedialog, "askopenfilename", lambda **_k: str(key))
    app._analog_op = MagicMock()
    with patch.object(app_mod, "save_settings"):
        app._on_choose_gs_key()
    app._analog_op.assert_called_once()
    assert app._analog_op.call_args.args[0] == "gs_key"


def test_choosing_a_gs_key_only_saves_it_when_digital_is_not_installed(
    tmp_path, monkeypatch: pytest.MonkeyPatch
) -> None:
    app = headless_app()
    app.m.goggles = split_goggles("same", "none")
    key = tmp_path / "gs.key"
    key.write_bytes(bytes(range(64)))
    monkeypatch.setattr(app_mod.filedialog, "askopenfilename", lambda **_k: str(key))
    app._analog_op = MagicMock()
    with patch.object(app_mod, "save_settings"):
        app._on_choose_gs_key()
    app._analog_op.assert_not_called()
    assert app.m.notices["Digital"].title == "GS key selected"
    assert app.cfg.gs_key_path == str(key)


def test_use_default_gs_key_clears_the_custom_choice(tmp_path) -> None:
    app = headless_app()
    app.cfg.gs_key_path = str(tmp_path / "gs.key")
    app.m.gs_key_path = app.cfg.gs_key_path
    with patch.object(app_mod, "save_settings"):
        app._on_use_default_gs_key()
    assert app.cfg.gs_key_path == ""
    assert app.m.gs_key_path == "" and app.m.gs_key_valid


def test_apply_gs_key_uses_the_saved_custom_file(tmp_path, monkeypatch: pytest.MonkeyPatch) -> None:
    app = headless_app()
    app.m.goggles = goggles()
    key = tmp_path / "gs.key"
    key.write_bytes(bytes(range(64)))
    app.cfg.gs_key_path = app.m.gs_key_path = str(key)
    app._analog_op = MagicMock()
    app._on_apply_gs_key()
    app._analog_op.assert_called_once()
    assert app._analog_op.call_args.args[0] == "gs_key"


def test_worker_callbacks_run_from_the_tk_queue() -> None:
    app = headless_app()
    app._destroyed = False
    app._tk_thread = threading.current_thread()
    app._ui_lock = threading.Lock()
    app._ui_callbacks = []
    app.after = MagicMock()
    seen: list[int] = []
    worker = threading.Thread(
        target=lambda: app_mod.OpenN3DisplayApp._safe_after(app, 0, lambda: seen.append(1))
    )
    worker.start()
    worker.join()
    assert seen == [] and len(app._ui_callbacks) == 1
    app.after.assert_not_called()

    app_mod.OpenN3DisplayApp._pump_ui_callbacks(app)
    assert seen == [1]
    app.after.assert_called_once()


@pytest.mark.parametrize("battery", [39, None])
def test_low_battery_stops_before_anything_starts(battery: int | None) -> None:
    app = headless_app()
    app.m.goggles = goggles("older", "older", "on", battery)
    with stand_ins() as ins:
        app._on_install()
    assert app.m.setup == "battery"
    ins.run.assert_not_called()
    app._apply_reading(reading(goggles("older", "older", "on", 60)))
    assert app.m.setup == ""


def test_a_retry_that_cannot_start_remembers_the_unfinished_update() -> None:
    app = headless_app()
    app.m.setup, app.m.outcome = "failed", Outcome(False, "cable", "switch", undo_pending=True)

    def offline(_cfg: Any) -> Reading:
        raise RuntimeError("ADB is off")

    with stand_ins(read=offline) as ins:
        ins.run.return_value = Outcome(False, "ADB is off")
        app._on_install()
        wait(lambda: app.m.outcome is not None and app._fsm.is_idle)
    assert app.m.outcome.undo_pending


def test_a_partial_uninstall_shows_what_is_left() -> None:
    app = headless_app()
    app.m.goggles = goggles()
    app._refresh_all_status_async = MagicMock()
    summary = "Partial uninstall — some items failed.\n\nRemoved:\n• Files\n\nNot finished:\n• Remove Persistent Root: no answer"
    with stand_ins() as ins:
        ins.analog_cls.return_value.uninstall_everything.return_value = (False, summary)
        app._on_uninstall_everything()
        wait(lambda: app.m.uninstall == "" and app._fsm.is_idle)
    assert app.m.notices["Device"].text.startswith("Remove Persistent Root: no answer")


def test_uninstall_says_to_restart() -> None:
    app = headless_app()
    app.m.goggles = goggles()
    app._refresh_all_status_async = MagicMock()
    with stand_ins() as ins:
        ins.analog_cls.return_value.uninstall_everything.return_value = (True, "done")
        app._on_uninstall_everything()
        wait(lambda: app.m.uninstall == "" and app._fsm.is_idle)
    assert "Restart the goggles" in app.m.notices["Device"].text


# ------------------------------------------------------------------ Analog

def _analog(app: Any, status: dict[str, Any] | None) -> MagicMock:
    app._analog = MagicMock()
    app._analog.bands.value, app._analog.channels.value = "R", "5"
    ctl = MagicMock()
    ctl.read_live.return_value = status
    return ctl


def test_picking_a_channel_tunes_only_while_analog_runs() -> None:
    app = headless_app()
    ctl = _analog(app, {"analog_running": True, "channel": "F2"})
    ctl.tune.return_value = (True, "")
    with stand_ins() as ins:
        ins.analog_cls.return_value = ctl
        app._on_pick_channel("F", 2)
        ctl.tune.assert_not_called()
        app.m.live = Live(True, "R5")
        app._on_pick_channel("F", 2)
        wait(lambda: app.m.live.channel == "F2" and app._fsm.is_idle)
    ctl.tune.assert_called_once_with("F", 2)
    assert app.m.analog_busy == ""


def test_a_failed_channel_change_goes_back_to_the_real_channel() -> None:
    app = headless_app()
    app.m.live = Live(True, "R5")
    ctl = _analog(app, {"analog_running": True, "channel": "R5"})
    ctl.tune.return_value = (False, "no answer")
    with stand_ins() as ins:
        ins.analog_cls.return_value = ctl
        app._on_pick_channel("F", 2)
        wait(lambda: "Analog" in app.m.notices and app._fsm.is_idle)
    assert [c.args for c in app._analog.choose.call_args_list] == [("F", 2), ("R", 5)]


def test_failed_start_is_shown_and_frees_the_buttons() -> None:
    app = headless_app()
    ctl = _analog(app, None)
    ctl.start_analog.return_value = (False, "log\nERROR: no radio")
    with stand_ins() as ins:
        ins.analog_cls.return_value = ctl
        app._on_analog_start()
        wait(lambda: "Analog" in app.m.notices and app.m.analog_busy == "")
    assert app.m.notices["Analog"].text == "ERROR: no radio"


# ------------------------------------------------------------------ streaming

def test_failed_check_is_kept_and_the_screen_is_not_restored() -> None:
    app = headless_app()
    app._refresh_all_status_async = MagicMock()

    def start(cancel_event: Any, on_check: Any) -> tuple[bool, str]:
        on_check("usb", "done", "")
        on_check("adb", "fail", "ADB is off")
        return False, "ADB is off"

    with stand_ins() as ins:
        dev = ins.dev_cls.return_value
        dev.start_receiver.side_effect = start
        app._on_start_stream()
        wait(lambda: app.m.stream == "failed")
    assert app.m.checks == {"usb": ("done", ""), "adb": ("fail", "ADB is off")}
    dev.restore_stock_ui.assert_not_called()
    assert app._page == "Stream"  # also when started with the shortcut


def test_stop_analog_and_stream_stops_if_analog_stays_on() -> None:
    app = headless_app()
    app._refresh_all_status_async = MagicMock()
    with stand_ins() as ins:
        ins.analog_cls.return_value.stop_analog.return_value = (False, "still on")
        app._on_start_stream(stop_analog=True)
        wait(lambda: app.m.stream == "failed")
        ins.dev_cls.return_value.start_receiver.assert_not_called()
    assert app.m.checks["analog"] == ("fail", "still on")


def test_a_failed_return_to_the_dji_screen_is_reported() -> None:
    app = headless_app()
    app._refresh_all_status_async = MagicMock()
    app._stream = MagicMock()
    with stand_ins() as ins, patch.object(app_mod, "StreamWorker") as worker:
        dev = ins.dev_cls.return_value
        dev.encoder = "qsv-zc"
        worker.return_value.run.return_value = StreamStats()
        dev.start_receiver.return_value = (True, "")
        dev.restore_stock_ui.return_value = (False, "no answer")
        app._on_start_stream()
        wait(lambda: app.m.stream == "failed")
    assert worker.call_args.args[0].encoder_mode == "qsv-zc"
    assert "didn't come back" in app.m.stream_error


# ------------------------------------------------------------------ the real window

@pytest.fixture
def window(request: pytest.FixtureRequest) -> Iterator[Any]:
    """One real window, with the timers that look for goggles switched off.

    An indirect parameter sets the display scaling in percent. Without one it is the scaling of this PC.
    """
    import tkinter as tk

    cls = app_mod.OpenN3DisplayApp
    quiet = {n: patch.object(cls, n, lambda self: None)
             for n in ("_watch", "_probe_gpu_async", "_register_global_hotkey", "_refresh_all_status_async")}
    percent = getattr(request, "param", None)
    dpi = patch.object(cls, "winfo_fpixels", lambda self, _d: 96 * percent / 100) if percent else nullcontext()
    with patch.object(app_mod, "load_settings", return_value=StreamConfig()), \
         patch.object(app_mod, "save_settings"), patch.object(app_mod, "RotatingLogWriter"), dpi, \
         quiet["_watch"], quiet["_probe_gpu_async"], quiet["_register_global_hotkey"], quiet["_refresh_all_status_async"]:
        for attempt in range(3):  # Tcl sometimes fails to start when many windows come and go
            try:
                win = cls()
                break
            except tk.TclError as exc:
                if "display" in str(exc):
                    pytest.skip(str(exc))
                if attempt == 2:
                    raise
                time.sleep(0.5)
        errors: list[str] = []
        win.report_callback_exception = lambda *e: errors.append(repr(e[1]))
        yield win
        win._destroyed = True
        win.destroy()
    assert errors == []


def test_text_wraps_when_tk_returns_its_own_number_object() -> None:
    """Python 3.10 and 3.11 return a Tcl_Obj for wraplength. int() refuses it, str() does not."""
    class TclObj:
        def __str__(self) -> str:
            return "300"

    label = MagicMock()
    label.__getitem__.return_value = TclObj()
    Text._wrap(label, MagicMock(width=301))
    label.configure.assert_not_called()
    Text._wrap(label, MagicMock(width=200))
    label.configure.assert_called_once_with(wraplength=200)


def test_every_state_can_be_drawn(window: Any) -> None:
    states: list[dict[str, Any]] = [
        {"usb": "absent"}, {"usb": "needs_driver", "zadig": True}, {"usb": "ready"}, {"connect": "failed"},
        {"goggles": NEW}, {"goggles": NEW, "setup": "install", "marks": {"backup": "run"}},
        {"goggles": OLD}, {"goggles": OLD, "setup": "battery"}, {"goggles": goggles(), "setup": "restart"},
        {"goggles": goggles(), "setup": "done"}, {"goggles": goggles(), "live": Live(True, "F2", 5760, True, -9)},
        {"goggles": goggles(), "stream": "checking"}, {"goggles": goggles(), "stream": "live"},
        {"goggles": goggles(), "stream": "stopping"}, {"goggles": goggles(), "stream": "failed"},
        {"goggles": goggles(), "uninstall": "ask"}, {"goggles": goggles(), "uninstall": "run"},
    ]
    for state in states:
        window.m = app_mod.Model()
        window._set(**state)
        if "goggles" in state:
            window._update_steps()
        for page in app_mod.PAGES:
            window._select_page(page)
            window.update()


def test_every_button_the_screens_offer_does_something(window: Any) -> None:
    import re
    from pathlib import Path

    from openn3display import flow
    from openn3display.ui import pages

    source = Path(flow.__file__).read_text(encoding="utf-8") + Path(pages.__file__).read_text(encoding="utf-8")
    offered = set(re.findall(r'\("[A-Z][^"\n]*", "([a-z_]+)"(?:, "(?:main|ghost|danger)")?\)', source))
    offered |= set(re.findall(r'act\("([a-z_]+)"\)', source)) | {"scan", "bars", "record", "copy_clip"}
    assert len(offered) > 20
    names = {a for a in offered if a not in ("main", "ghost")}
    for name in dir(window):
        if name.startswith("_on_") and name not in ("_on_root_configure", "_on_wheel", "_on_close"):
            setattr(window, name, MagicMock())
    window._open_folder = MagicMock()
    for action in sorted(names):
        window._act(action)  # KeyError for a button without an action


def test_channel_chips_and_settings_work(window: Any) -> None:
    window._set(goggles=goggles())
    window.update()
    window._analog.channels.chips["3"].invoke()
    assert window._channel() == ("R", 3)
    window._select_page("Stream")
    window.update()
    window._stream.connection.chips["usb-adb"].invoke()
    assert window.cfg.transport_mode == "usb-adb"
    window._change_settings(bitrate="nonsense")
    assert window.cfg.bitrate == "12M" and "Stream" in window.m.notices


@pytest.mark.parametrize("g", [OLD, goggles("damaged"), goggles("none", "none", "on")])
def test_device_page_can_uninstall_whatever_is_there(window: Any, g: Any) -> None:
    window._set(goggles=g)
    window._select_page("Device")
    window.update()
    assert window._pages["Device"].uninstall.winfo_ismapped()
    window._act("uninstall")
    assert window.m.uninstall == "ask"


def test_tab_key_goes_through_the_pages_from_left_to_right(window: Any) -> None:
    window.update()
    reached, widget = [], window._nav["Analog"]
    while widget in window._nav.values():
        reached.append(widget)
        widget = widget.tk_focusNext()
    assert reached == [window._nav[p] for p in app_mod.PAGES]


def test_log_page_keeps_the_newest_lines(window: Any) -> None:
    window._logs.KEEP = 5
    for i in range(12):
        window._logs.add([f"line {i}"])
    shown = window._logs.text.get("1.0", "end-1c").splitlines()
    assert shown == [f"line {i}" for i in range(7, 12)]


def test_picture_sheets_match_their_table() -> None:
    from pathlib import Path
    import struct

    folder = Path(sprites.__file__).parent / "assets"
    for percent in sprites.SCALES:
        size = struct.unpack(">II", (folder / f"sheet-{percent}.png").read_bytes()[16:24])
        assert size == tuple(round(v * percent / 100) for v in sprites.SHEET)


@pytest.mark.parametrize("window", [100, 120, 125, 149, 150, 175, 200, 250, 300], indirect=True)
def test_window_opens_with_every_picture_at_each_display_scaling(window: Any) -> None:
    """At 125 % the icon row ends one pixel below the sheet, so no window opened from 125 to 149 %."""
    window.update()
    for name in (*sprites.PICTURES, *sprites.ICONS):
        window.theme.picture(name)


@pytest.mark.parametrize("window", [100, 125, 150, 200], indirect=True)
def test_a_picture_is_as_large_as_its_place_on_the_sheet(window: Any, request: pytest.FixtureRequest) -> None:
    """At 125 % most pictures were made a pixel larger than the part copied into them: an empty edge."""
    percent = request.node.callspec.params["window"]
    for name in (*sprites.PICTURES, *sprites.ICONS):
        x, y, w, h = sprites.box(name)
        left, top, right, bottom = (round(v * percent / 100) for v in (x, y, x + w, y + h))
        img = window.theme.picture(name)
        assert (img.width(), img.height()) == (right - left, bottom - top), name


@pytest.mark.parametrize("window", [125], indirect=True)
def test_the_turning_mark_keeps_its_size(window: Any) -> None:
    """Its frames are 27 or 28 pixels wide at 125 %: the text beside it must not shake."""
    from openn3display.ui.widgets import Mark

    mark = Mark(window, window.theme, "now")
    sizes, frames = set(), set()
    for frame in range(sprites.SPIN_FRAMES):
        mark.configure(image="")
        mark._frame = frame
        mark._spin()
        frames.add(window.theme.picture(f"spin{frame}").width())
        sizes.add((mark.winfo_reqwidth(), mark.winfo_reqheight()))
    mark.destroy()
    assert len(frames) == 2 and len(sizes) == 1


@pytest.mark.parametrize("window", [100, 125, 150, 200], indirect=True)
def test_pictures_have_no_strip_of_their_neighbour(window: Any) -> None:
    """At 125 % the grey circle had a red edge, from the icon to the right of it."""
    todo = window.theme.picture("todo")
    seen = [todo.get(x, y) for x in range(todo.width()) for y in range(todo.height())
            if not todo.transparency_get(x, y)]
    assert seen and all(red - green < 60 for red, green, _blue in seen)
