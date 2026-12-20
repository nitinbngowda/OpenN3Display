# SPDX-License-Identifier: GPL-3.0-or-later
"""Which screen the app shows for which state."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from openn3display import __version__, flow
from openn3display.bundle import Installed
from openn3display.compat import CompatibilityResult
from openn3display.flow import Live, Model
from openn3display.install import Goggles, Outcome, steps
from openn3display.stream_checks import ANALOG_IS_ON, CHECKS


def goggles(data: Any = "same", menu: Any = "same", persist: Any = "on", battery: int | None = 78, version: str = "",
            ok: bool = True, interrupted: bool = False) -> Goggles:
    compat = CompatibilityResult(ok, "e3t_zv300", "01.00.0900" if ok else "01.00.0800", "" if ok else "Wrong firmware")
    return Goggles(compat, Installed(data, menu, version, interrupted), persist, battery)


def split_goggles(analog: str = "same", digital: str = "none", persist: str = "on") -> Goggles:
    components = tuple(name for name, state in (("analog", analog), ("digital", digital)) if state != "none")
    data = "same" if all(state == "same" for state in (analog, digital) if state != "none") else "older"
    if not components:
        data, menu = "none", "none"
    else:
        menu = "same"
    installed = Installed(
        data=data, menu=menu, analog=analog, digital=digital, components=components, hook_current=True
    )
    return Goggles(CompatibilityResult(True, "e3t_zv300", "01.00.0900", ""), installed, persist, 78)


def model(g: Goggles | None = None, **state: Any) -> Model:
    return Model(goggles=g, steps=steps(g) if g else (), **state)


NEW = goggles("none", "none", "off")
OLD = goggles("older", "older", "older", version="0.3.3")


def actions(view: flow.View) -> list[str]:
    return [action for _text, action, _kind in view.buttons]


@pytest.mark.parametrize(("usb", "buttons"), [("absent", []), ("unknown", ["connect"]), ("no_interface", []),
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


def test_same_version_offers_no_update() -> None:
    m = model(goggles())
    strip = flow.version_strip(m)
    assert flow.offer(m) is None
    assert strip is not None and "up to date" in strip.title
    assert [a for _t, a in strip.buttons] == ["reinstall", "uninstall_analog"]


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


def test_gs_key_selector_shows_default_custom_and_invalid_states() -> None:
    m = Model()
    default = flow.gs_key_strip(m)
    assert "default" in default.text.lower()
    assert default.buttons == (("Choose key", "choose_gs_key"),)

    m.gs_key_path = "/tmp/fpv/gs.key"
    m.gs_key_valid = True
    m.goggles = goggles()
    custom = flow.gs_key_strip(m)
    assert "gs.key" in custom.text and custom.buttons == (
        ("Change key", "choose_gs_key"), ("Use default", "use_default_gs_key"), ("Apply key", "apply_gs_key")
    )

    m.gs_key_valid = False
    invalid = flow.gs_key_strip(m)
    assert "not 64 bytes" in invalid.text
    assert not flow.allowed(m, "install_digital")
    assert flow.allowed(m, "install")  # Analog does not depend on the Digital key.
    assert flow.allowed(m, "choose_gs_key") and flow.allowed(m, "use_default_gs_key")
    assert flow.allowed(m, "apply_gs_key")


def test_install_choices_are_split_between_analog_and_digital() -> None:
    view = flow.analog_view(model(NEW))
    assert view is not None and actions(view) == ["install", "pc_only"]
    digital = flow.digital_strip(model(goggles("none", "none", "off")))
    assert [action for _text, action in digital.buttons] == ["install_digital"]
    assert flow.digital_view(model(goggles("none", "none", "off"))) is None


def test_digital_page_reuses_detection_but_has_its_own_install_choices() -> None:
    for usb in ("absent", "unknown", "ready", "needs_driver", "no_interface"):
        assert flow.digital_view(model(usb=usb)) == flow.analog_view(model(usb=usb))

    empty = flow.digital_strip(model(split_goggles("none", "none")))
    assert [a for _t, a in empty.buttons] == ["install_digital"]
    older = flow.digital_strip(model(split_goggles("same", "older")))
    assert [a for _t, a in older.buttons] == ["install_digital", "uninstall_digital"]
    damaged = flow.digital_strip(model(split_goggles("same", "damaged")))
    assert [a for _t, a in damaged.buttons] == ["install_digital", "uninstall_digital"]
    both = flow.digital_strip(model(split_goggles("same", "same")))
    assert [a for _t, a in both.buttons] == ["reinstall_digital", "uninstall_digital"]
    only_digital = flow.digital_strip(model(split_goggles("none", "same")))
    assert [a for _t, a in only_digital.buttons] == ["reinstall_digital", "uninstall_digital"]
    restarting = flow.digital_strip(model(split_goggles("none", "same", persist="restart")))
    assert "Restart the goggles once" in restarting.text
    no_startup = flow.digital_strip(model(split_goggles("none", "same", persist="off")))
    assert [a for _t, a in no_startup.buttons] == ["install_digital", "uninstall_digital"]
    assert "Persistent Root is off" in no_startup.text


def test_failed_digital_startup_names_digital_not_analog() -> None:
    g = split_goggles("none", "same", persist="off")
    m = model(
        g,
        setup="failed",
        install_target="digital",
        first_time=True,
        marks={"persist": "fail"},
        outcome=Outcome(False, "no answer", "persist", changed=True),
    )
    m.steps = steps(g, components=("digital",))
    view = flow.digital_view(m)
    assert view is not None
    assert "Digital" in view.title and "Analog" not in view.sub


def test_analog_page_can_add_analog_when_digital_is_already_installed() -> None:
    view = flow.analog_view(model(split_goggles("none", "same")))
    assert view is not None
    assert [a for _t, a, _k in view.buttons] == ["install", "pc_only"]


def test_no_install_both_action_exists() -> None:
    root = Path(__file__).resolve().parents[1]
    for path in (
        root / "src/openn3display/flow.py",
        root / "src/openn3display/ui/pages.py",
        root / "src/openn3display/app.py",
    ):
        assert "Install Both" not in path.read_text(encoding="utf-8")


def test_each_feature_button_ignores_the_other_features_condition() -> None:
    analog_pending = Goggles(
        CompatibilityResult(True, "e3t_zv300", "01.00.0900", ""),
        Installed(
            data="older",
            menu="same",
            analog="same",
            digital="same",
            components=("analog", "digital"),
            pending_components=("analog",),
        ),
        "on",
        78,
    )
    assert analog_pending.component_action("analog") == "repair"
    assert analog_pending.component_action("digital") == "current"

    digital_pending = Goggles(
        CompatibilityResult(True, "e3t_zv300", "01.00.0900", ""),
        Installed(
            data="older",
            menu="same",
            analog="same",
            digital="same",
            components=("analog", "digital"),
            pending_components=("digital",),
        ),
        "on",
        78,
    )
    assert digital_pending.component_action("digital") == "repair"
    assert digital_pending.component_action("analog") == "current"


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
