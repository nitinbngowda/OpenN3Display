# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks that run before a stream, while the DJI screen is still on."""

from __future__ import annotations

import subprocess
import threading
from typing import Any

import pytest

from openn3display import stream_checks, usb_state
from openn3display.config import StreamConfig
from openn3display.device import DeviceController
from openn3display.gpu_probe import EncoderProbeResult


def answer(out: str = "", rc: int = 0) -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess("adb", rc, out, "")


@pytest.fixture
def dev(monkeypatch: pytest.MonkeyPatch) -> Any:
    """Goggles that pass every check. A test breaks one thing."""
    d = DeviceController(StreamConfig())
    d.analog_out = "IDLE\nAT=\n"  # type: ignore[attr-defined]
    d.firmware = "01.00.0900"  # type: ignore[attr-defined]
    d.touched = []  # type: ignore[attr-defined]

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        if "getprop ro.product.device" in cmd:
            return answer(f"DEV=e3t_zv300\nFW1={d.firmware}\n")
        if "echo IDLE" in cmd:
            return answer(d.analog_out() if callable(d.analog_out) else d.analog_out)
        d.touched.append(cmd)
        return answer()

    monkeypatch.setattr(d, "shell", shell)
    monkeypatch.setattr(d, "wait_for_adb_ready", lambda timeout=4.0: True)
    monkeypatch.setattr(d, "enable_adb_session", lambda: (True, "on"))
    monkeypatch.setattr(d, "ping_host", lambda *_: True)
    monkeypatch.setattr(stream_checks, "goggles_on_usb", lambda: "ready")
    monkeypatch.setattr(
        stream_checks, "detect_best_encoder", lambda _p, **_k: EncoderProbeResult("dxgi-nvenc", ("dxgi-nvenc",), {})
    )
    monkeypatch.setattr(stream_checks.time, "sleep", lambda _s: None)
    return d


def break_usb(d: Any, mp: pytest.MonkeyPatch) -> None:
    mp.setattr(d, "wait_for_adb_ready", lambda timeout=4.0: False)
    mp.setattr(stream_checks, "goggles_on_usb", lambda: "absent")


def break_driver(d: Any, mp: pytest.MonkeyPatch) -> None:
    mp.setattr(d, "wait_for_adb_ready", lambda timeout=4.0: False)
    mp.setattr(stream_checks, "goggles_on_usb", lambda: "needs_driver")


def break_encoder(d: Any, mp: pytest.MonkeyPatch) -> None:
    mp.setattr(stream_checks, "detect_best_encoder", lambda _p, **_k: EncoderProbeResult("d3d11-nvenc", (), {}))


CASES = {
    "usb": (break_usb, "plugged in"),
    "usb ": (break_driver, "USB driver"),
    "adb": (lambda d, mp: mp.setattr(d, "enable_adb_session", lambda: (False, "Timed out")), "Timed out"),
    "compat": (lambda d, mp: setattr(d, "firmware", "01.00.0800"), "01.00.0800"),
    "analog": (lambda d, mp: setattr(d, "analog_out", "AT=\n"), "running"),
    "encoder": (break_encoder, "graphics card"),
    "network": (lambda d, mp: mp.setattr(d, "ping_host", lambda *_: False), "192.168.60.2"),
}


@pytest.mark.parametrize("case", CASES)
def test_a_failed_check_stops_the_start_and_leaves_the_dji_screen_on(
    dev: Any, monkeypatch: pytest.MonkeyPatch, case: str
) -> None:
    breaks, text = CASES[case]
    breaks(dev, monkeypatch)
    for name in ("_start_receiver_impl", "restore_stock_ui", "stop_stock_ui"):
        monkeypatch.setattr(dev, name, lambda *_a, _n=name, **_k: pytest.fail(f"{_n} must not run"))
    seen: list[tuple[str, str]] = []
    ok, msg = dev.start_receiver(on_check=lambda k, s, _t: seen.append((k, s)))
    key = case.strip()
    assert not ok and text in msg
    assert seen[-1] == (key, "fail")
    order = [k for k, _ in stream_checks.CHECKS]
    assert [k for k, s in seen if s == "done"] == order[: order.index(key)]
    assert dev.touched == []


def test_all_checks_pass_and_then_the_switch_starts(dev: Any, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: list[tuple[str, str]] = []
    monkeypatch.setattr(dev, "_start_receiver_impl", lambda _c: (True, "ready"))
    assert dev.start_receiver(on_check=lambda k, s, _t: seen.append((k, s)))[0]
    assert seen[-1] == ("switch", "run")
    assert [k for k, s in seen if s == "done"] == [k for k, _ in stream_checks.CHECKS][:-1]


def test_plug_and_play_needs_no_network(dev: Any, monkeypatch: pytest.MonkeyPatch) -> None:
    dev.cfg.transport_mode = "usb-adb"
    monkeypatch.setattr(dev, "ping_host", lambda *_: pytest.fail("no ping over USB"))
    assert stream_checks.run_checks(dev)[0]


def test_network_gets_a_few_seconds_after_adb_is_turned_on(dev: Any, monkeypatch: pytest.MonkeyPatch) -> None:
    answers = iter([False, False, True])
    monkeypatch.setattr(dev, "ping_host", lambda *_: next(answers))
    assert stream_checks.check_network(dev) == (True, "")


def test_analog_that_was_just_stopped_is_not_called_running(dev: Any) -> None:
    out = iter(["AT=100\n", "AT=100\n", "IDLE\nAT=100\n"])
    dev.analog_out = lambda: next(out)
    assert stream_checks.check_analog(dev) == (True, "")


def test_analog_started_from_the_goggles_menu_is_seen_quickly(dev: Any) -> None:
    out = iter(["AT=100\n", "AT=101\n"])
    dev.analog_out = lambda: next(out)
    assert stream_checks.check_analog(dev)[0] is False


def test_a_chosen_encoder_must_work_itself(dev: Any) -> None:
    dev.cfg.encoder_mode = "qsv-zc"
    assert not stream_checks.check_encoder(dev)[0]
    dev.cfg.encoder_mode = "testsrc2"
    assert stream_checks.check_encoder(dev)[0]


def test_cancel_stops_between_checks(dev: Any) -> None:
    cancel = threading.Event()
    ok, msg = stream_checks.run_checks(
        dev, cancel, lambda k, s, _t: cancel.set() if (k, s) == ("adb", "done") else None
    )
    assert not ok and "Cancelled" in msg


@pytest.mark.parametrize(
    ("control", "goggles", "plugged", "state"),
    [
        ([], [], set(), "absent"),
        ([("C", "WinUSB")], [("G", "usbccgp")], set(), "absent"),  # remembered, not plugged in
        ([("C", "WinUSB")], [("G", "usbccgp")], {"C", "G"}, "ready"),
        ([("C", "")], [("G", "usbccgp")], {"C", "G"}, "needs_driver"),
        ([("C", "libusbK")], [("G", "usbccgp")], {"C", "G"}, "needs_driver"),
        ([], [("G", "usbccgp")], {"G"}, "no_interface"),
    ],
)
def test_goggles_on_usb(control: Any, goggles: Any, plugged: set[str], state: str) -> None:
    found = usb_state.goggles_on_usb(
        lambda hw: iter(control if "MI_04" in hw else goggles), lambda ident: ident in plugged
    )
    assert found == state


@pytest.mark.parametrize(
    ("text", "state"),
    [
        ('"idVendor" = 11427\n"idProduct" = 32\n"USB Product Name" = "Goggles_N3 -8HAXN170A15847"', "ready"),
        ('"idVendor" = 11427\n"idProduct" = 32', "ready"),
        ('"idVendor" = 0x2ca3\n"idProduct" = 0x20', "ready"),
        ('"idVendor" = 0x05ac\n"idProduct" = 0x1234', "absent"),
        ("", "unknown"),
    ],
)
def test_goggles_on_usb_macos(text: str, state: str) -> None:
    assert usb_state.goggles_on_usb(platform="darwin", mac_ioreg=lambda: text) == state
