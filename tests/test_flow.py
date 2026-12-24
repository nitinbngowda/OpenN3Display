# SPDX-License-Identifier: GPL-3.0-or-later
"""Which screen the app shows for which state."""

from __future__ import annotations

from pathlib import Path
from typing import Any
from unittest.mock import patch

import pytest

from openn3display import __version__, flow
from openn3display.bundle import Installed
from openn3display.compat import CompatibilityResult
from openn3display.flow import Live, Model
from openn3display.install import Goggles, Outcome, steps
from openn3display.stream_checks import ANALOG_IS_ON, CHECKS
from openn3display.update import version_key


def goggles(data: Any = "same", menu: Any = "same", persist: Any = "on", battery: int | None = 78, version: str = "",
            ok: bool = True, interrupted: bool = False) -> Goggles:
    compat = CompatibilityResult(ok, "e3t_zv300", "01.00.0900" if ok else "01.00.0800", "" if ok else "Wrong firmware")
    return Goggles(compat, Installed(data, menu, version, interrupted), persist, battery)


def model(g: Goggles | None = None, **state: Any) -> Model:
    return Model(goggles=g, steps=steps(g) if g else (), **state)


NEW = goggles("none", "none", "off")
OLD = goggles("older", "older", "older", version="0.3.3")


def actions(view: flow.View) -> list[str]:
    return [action for _text, action, _kind in view.buttons]


@pytest.mark.parametrize(("usb", "buttons"), [("absent", []), ("unknown", []), ("no_interface", []),
                                              ("needs_driver", ["driver"]), ("ready", ["connect"])])
def test_connect_offers_only_what_can_work(usb: Any, buttons: list[str]) -> None:
    for view in (flow.analog_view(model(usb=usb)), flow.stream_view(model(usb=usb))):
        assert view is not None and actions(view) == buttons


def test_nothing_is_claimed_about_goggles_that_were_not_read() -> None:
    for usb in ("absent", "needs_driver", "ready"):
        assert flow.side(model(usb=usb)).facts is None


def test_driver_instructions_close_by_themselves_once_the_driver_works() -> None:
    waiting = flow.analog_view(model(usb="needs_driver", zadig=True))
    assert waiting is not None and "Interface 4" in " ".join(waiting.numbers)
    ready = flow.analog_view(model(usb="ready", zadig=True))
    assert ready is not None and actions(ready) == ["connect"]


def test_new_goggles_get_install_and_old_ones_get_update() -> None:
    view = flow.analog_view(model(NEW))
    assert view is not None and actions(view) == ["install", "pc_only"]

    assert flow.analog_view(model(OLD)) is None
    offer = flow.offer(model(OLD))
    assert offer is not None and offer.title == f"Update to {__version__}" and "0.3.3" in offer.sub
    assert offer.button == ("Update now", "install")


def test_every_release_says_what_is_new() -> None:
    """The list written for 0.4.0 was still shown in 0.6.3. A new version needs its own entry, or () for nothing to say."""
    assert next(iter(flow.WHATS_NEW)) == __version__
    keys = [version_key(v) for v in flow.WHATS_NEW]
    assert keys == sorted(keys, reverse=True)


def test_an_update_lists_only_what_the_goggles_do_not_have_yet() -> None:
    def points(version: str) -> tuple[str, ...]:
        offer = flow.offer(model(goggles("older", "older", version=version)))
        assert offer is not None
        return offer.points

    news = {"0.3": ("c1", "c2"), "0.2.1": (), "0.2": ("b1", "b2"), "0.1": ("a1",)}
    with patch.object(flow, "WHATS_NEW", news):
        assert points("0.2.1") == points("0.2") == ("c1", "c2")
        assert points("0.3rc1") == ("c1", "c2")  # a prerelease comes before its release
        assert points("0.1") == ("c1", "c2", "b1", "b2")
        assert points("0.0.9") == points("") == ("c1", "c2", "b1", "b2")  # the newest four; "" is an old install
    assert points(__version__) == ()  # other files of the same version: nothing new to promise


def test_same_version_offers_no_update() -> None:
    m = model(goggles())
    strip = flow.version_strip(m)
    assert flow.offer(m) is None
    assert strip is not None and "up to date" in strip.title
    assert [a for _t, a in strip.buttons] == ["reinstall", "uninstall"]


def test_newer_goggles_only_offer_a_newer_app() -> None:
    m = model(goggles("older", "older", version="99.0.0"))
    strip = flow.version_strip(m)
    assert flow.offer(m) is None and strip is not None
    assert strip.buttons == (("Check for updates", "app_update_check"),)  # nothing that changes the goggles
    m.app_update, m.app_new_version, m.app_can_install = "available", "99.0.0", True
    assert flow.version_strip(m).buttons == (("Update app", "app_update"),)


@pytest.mark.parametrize(("g", "why"), [
    (goggles("damaged"), "missing or damaged"),
    (goggles("damaged", interrupted=True), "cut off"),
    (goggles(persist="off"), "Persistent Root is off"),
])
def test_repair_says_what_is_wrong(g: Goggles, why: str) -> None:
    offer = flow.offer(model(g))
    assert offer is not None and offer.title == "Repair Analog" and why in offer.sub


def test_pc_only_can_still_be_set_up_fully() -> None:
    m = model(goggles("same", "none", "off"))
    strip = flow.version_strip(m)
    assert flow.analog_view(m) is None and strip is not None and strip.buttons[0][1] == "review"
    m.setup = "review"
    view = flow.analog_view(m)
    assert view is not None and actions(view) == ["install", "home"]


def test_wrong_firmware_offers_no_install() -> None:
    view = flow.analog_view(model(goggles("none", "none", "off", ok=False)))
    assert view is not None and "install" not in actions(view)


def test_low_and_unknown_battery_read_differently() -> None:
    low = flow.analog_view(model(goggles("none", "none", "off", 22), setup="battery"))
    unknown = flow.analog_view(model(goggles("none", "none", "off", None), setup="battery"))
    assert low is not None and low.battery == 22
    assert unknown is not None and unknown.battery is None and "unknown" in unknown.title


def test_failed_update_names_the_step_and_the_version_still_there() -> None:
    m = model(OLD, setup="failed", old_version="0.3.3", marks={"backup": "done", "copy": "fail"},
              outcome=Outcome(False, "adb: error\nThe cable came out", "copy"))
    view = flow.analog_view(m)
    assert view is not None and "0.3.3" in view.sub
    assert [r.mark for r in view.rows] == ["done", "bad", "todo", "todo", "todo"]
    assert view.rows[1].detail == "The cable came out"


def test_failure_never_claims_the_goggles_are_back_when_that_is_unfinished() -> None:
    m = model(OLD, setup="failed", old_version="0.3.3", marks={"switch": "fail"},
              outcome=Outcome(False, "x", "switch", undo_pending=True))
    view = flow.analog_view(m)
    assert view is not None and "between two versions" in view.sub and "are back" not in view.sub


def test_failed_persistent_root_says_analog_is_in_place() -> None:
    m = model(OLD, setup="failed", marks={"persist": "fail"}, outcome=Outcome(False, "x", "persist", changed=True))
    view = flow.analog_view(m)
    assert view is not None and "new Analog files are in place" in view.sub


@pytest.mark.parametrize("bad", [k for k, _ in CHECKS])
def test_every_failed_stream_check_has_its_own_screen(bad: str) -> None:
    checks: dict[str, tuple[str, str]] = {}
    for key, _ in CHECKS:
        checks[key] = ("fail", "because") if key == bad else ("done", "")
        if key == bad:
            break
    view = flow.stream_view(model(goggles(), stream="failed", checks=checks))
    assert view is not None and view.buttons
    marks = [r.mark for r in view.rows]
    at = [k for k, _ in CHECKS].index(bad)
    assert marks == ["done"] * at + ["bad"] + ["todo"] * (len(CHECKS) - at - 1)
    assert view.rows[at].detail == "because"
    assert ("DJI screen stayed on" in view.note) == (bad != "switch")


def _failed_stream(bad: str, why: str, **state: Any) -> flow.View:
    view = flow.stream_view(model(goggles(), stream="failed", checks={bad: ("fail", why)}, **state))
    assert view is not None
    return view


def test_analog_is_only_called_running_when_it_is() -> None:
    running = _failed_stream("analog", ANALOG_IS_ON)
    assert "is running" in running.title and "swap_to_stream" in actions(running)
    unknown = _failed_stream("analog", "Could not ask the goggles: device offline")
    assert "Couldn't check" in unknown.title and "swap_to_stream" not in actions(unknown)
    stuck = _failed_stream("analog", "still on", analog_stopped=True)
    assert "didn't stop" in stuck.title and "Nothing was changed" not in stuck.note


def test_a_start_that_stopped_analog_does_not_say_nothing_changed() -> None:
    assert "Nothing was changed" in _failed_stream("encoder", "x").note
    assert "Analog was stopped" in _failed_stream("encoder", "x", analog_stopped=True).note


def test_goggles_that_stop_answering_are_not_a_failed_unlock() -> None:
    off = flow.analog_view(model(connect="failed", connect_error="x"))
    silent = flow.analog_view(model(connect="failed", connect_error="x", adb_came_on=True))
    assert off is not None and silent is not None
    assert "turn on" in off.title and "read the goggles" in silent.title


def test_an_unfinished_update_is_never_called_unchanged() -> None:
    for g, out in ((OLD, Outcome(False, "ADB is off", undo_pending=True)), (None, Outcome(False, "x", undo_pending=True))):
        view = flow.analog_view(model(g, setup="failed", outcome=out))
        assert view is not None and "Nothing has been changed" not in view.note and "unfinished" in view.note
    low = flow.analog_view(model(goggles(battery=20, interrupted=True), setup="battery"))
    assert low is not None and "unfinished" in low.note


def test_matching_files_of_a_cut_off_update_still_need_a_repair() -> None:
    g = goggles(interrupted=True)
    assert g.action == "repair" and steps(g) and g.version == "Unfinished"


def test_a_lost_stream_shows_its_error() -> None:
    view = flow.stream_view(model(goggles(), stream="failed", checks={k: ("done", "") for k, _ in CHECKS},
                                  stream_error="The connection was lost"))
    assert view is not None and view.rows[-1].detail == "The connection was lost"


def test_buttons_stay_off_while_the_goggles_are_busy() -> None:
    for busy in ({"setup": "install"}, {"stream": "live"}, {"analog_busy": "start"}, {"uninstall": "run"},
                 {"pc_files": True}, {"connect": "adb"}, {"other_work": True}):
        m = model(goggles(), **busy)
        for action in ("install", "stream", "start_analog", "uninstall_yes", "connect", "network", "pc_only"):
            assert not flow.allowed(m, action), (busy, action)
        assert flow.allowed(m, "report")
    assert flow.allowed(model(goggles(), stream="live"), "restore")
    assert not flow.allowed(model(goggles(), setup="install"), "restore")


def test_device_page_offers_fixes_only_where_needed() -> None:
    rows = {r.title: r for r in flow.device_rows(model(goggles(), usb="needs_driver", encoders=("qsv-zc",), dji_screen=True))}
    assert rows["USB driver"].button == ("Install", "driver")
    assert rows["Fast network for streaming"].button == ("Set up", "network")
    assert rows["Persistent Root"].button is None
    assert rows["Graphics card"].detail.startswith("Intel")
    assert all(r.button is None for r in flow.device_rows(model(usb="absent")) if r.title != flow.APP_ROW)


def test_dji_screen_off_is_fine_during_analog_but_not_otherwise() -> None:
    def screen(**state: Any) -> flow.Row:
        return next(r for r in flow.device_rows(model(goggles(), dji_screen=False, **state)) if r.title == "DJI screen")

    assert screen(live=Live(True)).mark == "done"
    assert screen().mark == "warn"


def test_encoder_list_shows_what_works_and_what_is_chosen() -> None:
    assert flow.encoder_options(Model(), "auto") == [("auto", "Automatic")]
    options = flow.encoder_options(Model(encoders=("dxgi-nvenc", "d3d11-nvenc")), "amf-d3d11")
    assert options[0] == ("auto", "Automatic (NVIDIA found)")
    assert [v for v, _ in options] == ["auto", "dxgi-nvenc", "d3d11-nvenc", "amf-d3d11"]


@pytest.mark.parametrize(("rate", "text"), [("12M", "12"), ("6500K", "6.5"), ("8m", "8")])
def test_mbps(rate: str, text: str) -> None:
    assert flow.mbps(rate) == text


def test_long_tool_output_becomes_one_short_line() -> None:
    assert flow.last_line("a\n  b  \n\n") == "b"
    assert len(flow.last_line("x" * 500)) == 160


def test_the_app_describes_the_menu_that_is_on_the_goggles() -> None:
    """The app's instructions name the rows and keys of mod_n3_menu.c and n3_menu.h."""
    root = Path(__file__).resolve().parents[1]
    menu = (root / "device/analog-sdr/mod_n3_menu.c").read_text(encoding="utf-8")
    flow_text = (root / "src/openn3display/flow.py").read_text(encoding="utf-8")
    pages = (root / "src/openn3display/ui/pages.py").read_text(encoding="utf-8")
    assert '"Start Analog (' in menu and "Press Start Analog." in flow_text
    assert "Turn on Analog Mode" not in flow_text
    # A joystick push opens the channel grid; the channel changes only with OK.
    assert "Push the joystick to pick a channel, then press OK." in pages


def test_the_restart_after_an_update_says_why_it_matters() -> None:
    # It was called a check, so it got skipped, and recording failed (goggles, 2026-12-16).
    view = flow.analog_view(model(OLD, setup="restart"))
    assert view is not None and "Recording" in view.sub
    assert [b[0] for b in view.buttons] == ["Restart later"]
