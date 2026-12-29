# SPDX-License-Identifier: GPL-3.0-or-later
"""60 Hz again for the LCD after the renderer and its watcher were both killed: when the launcher runs
`n3_analog_disp --lcd-restore`, when it must not, and that a stop goes on whatever happens to it.

The functions of n3_analog_launcher.sh run in a real POSIX shell, the renderer is a script. What the option does to the
display is tested in test_n3_lcd_restore.c. Nothing touches hardware."""

from __future__ import annotations

import time
from pathlib import Path

import pytest

from test_wave4_lifecycle import _func, _read, _run_sh

LAUNCHER = _read("n3_analog_launcher.sh")
# The two copies of the renderer, chosen as the launcher does.
CHOICE = LAUNCHER[LAUNCHER.index('case "$CUR_CTX" in'):LAUNCHER.index("\nesac\n") + 6].replace("/vendor/", "./vendor/")
FUNCS = _func(LAUNCHER, "disp_running") + LAUNCHER[LAUNCHER.index("disp_can_restore() {"):LAUNCHER.index("stop_daemons() {")]
NEW = "#!/bin/sh\n# lcd-restore-v1\necho \"$0 $*\" >> ran\n"
OLD = "#!/bin/sh\necho \"$0 $*\" >> ran\nsleep 60\n"   # ignores the option and runs as a renderer
SU, MENU = "u:r:su:s0", "u:r:dji_services:s0"
GONE = 999999   # no such process


def _stop(tmp: Path, *, ctx: str = SU, data: str = NEW, vendor: str = NEW, pid: int | str = GONE, stubs: str = "",
          body: str = "lcd_restore") -> tuple[list[str], str, float]:
    """The runs of the renderer's binary, what was said, and how long it took."""
    for path, text in (("data/n3_analog_disp", data), ("vendor/odji_n3_analog_disp", vendor)):
        (tmp / path).parent.mkdir(exist_ok=True)
        (tmp / path).write_text(text, newline="\n")
    if pid:
        (tmp / "disp.pid").write_text(f"{pid}\n", newline="\n")
    begun = time.monotonic()
    run = _run_sh(f"""set -u
RUN_DIR=.; ANALOG_HOME=./data; DISP_PID=./disp.pid; CUR_CTX={ctx}
chmod 755 data/* vendor/*
{CHOICE}
pgrep() {{ return 1; }}
{FUNCS}
{stubs}
{body}
echo "DJI UI starts"
""", tmp)
    took = time.monotonic() - begun
    assert run.returncode == 0 and run.stdout.decode().endswith("DJI UI starts\n"), run.stderr.decode()
    ran = (tmp / "ran").read_text().splitlines() if (tmp / "ran").exists() else []
    return ran, run.stderr.decode(), took


@pytest.mark.parametrize(("ctx", "binary"), [(SU, "./data/n3_analog_disp"), (MENU, "./vendor/odji_n3_analog_disp")])
def test_a_stop_checks_the_lcd_once_with_the_binary_of_its_session(tmp_path: Path, ctx: str, binary: str) -> None:
    ran, said, _ = _stop(tmp_path, ctx=ctx, stubs="sleep() { echo $1 >> naps; command sleep $1; }")
    assert ran == [f"{binary} --lcd-restore"] and not said
    naps = (tmp_path / "naps").read_text().split() if (tmp_path / "naps").exists() else []
    assert len(naps) < 20   # a process start on this PC, not the wait for a watcher


def test_an_older_renderer_in_vendor_is_never_started(tmp_path: Path) -> None:
    ran, said, _ = _stop(tmp_path, ctx=MENU, vendor=OLD)
    assert not ran and "WARN: ./vendor/odji_n3_analog_disp cannot check" in said


def test_nothing_runs_without_a_session_before(tmp_path: Path) -> None:
    assert _stop(tmp_path, pid="")[:2] == ([], "")


def test_a_live_watcher_goes_first(tmp_path: Path) -> None:
    stubs = """pgrep() { [ "$2" = n3_lcd_watch ] && [ ! -e watcher_gone ]; }
sleep() {
    echo x >> naps
    [ "$(wc -l < naps)" != 5 ] || { echo watcher ended >> ran; : > watcher_gone; }
    command sleep "$1"
}"""
    ran, said, _ = _stop(tmp_path, stubs=stubs)
    assert ran == ["watcher ended", "./data/n3_analog_disp --lcd-restore"] and not said


@pytest.mark.parametrize("alive", [
    'pgrep() { [ "$2" = n3_lcd_watch ]; }',
    'pgrep() { [ "$2" = n3_analog_disp ]; }',
    'kill() { echo "sh: kill: 5: Operation not permitted" >&2; return 1; }',   # a menu session's, seen from su
    'kill() { echo "sh: kill: 5: Permission denied" >&2; return 1; }',
])
def test_the_display_is_left_to_a_renderer_or_watcher_that_stays(tmp_path: Path, alive: str) -> None:
    ran, said, _ = _stop(tmp_path, stubs=alive + "\nsleep() { echo $1 >> naps; }")
    assert not ran and "is left to it" in said
    assert (tmp_path / "naps").read_text().split() == ["0.1"] * 50


@pytest.mark.parametrize("stuck", [False, True])
def test_a_check_that_hangs_does_not_keep_the_ui_away(tmp_path: Path, stuck: bool) -> None:
    """stuck: it hangs in the driver, where not even SIGKILL ends it."""
    hangs = NEW + "trap '' TERM\nexec sleep 20\n"
    stubs = 'kill() { [ "$1" != -9 ] || { echo killed >> ran; return 0; }; command kill "$@"; }' if stuck else ""
    ran, said, took = _stop(tmp_path, data=hangs, stubs=stubs)
    assert ran == ["./data/n3_analog_disp --lcd-restore"] + ["killed"] * stuck
    assert "hung; going on without it" in said and took < 15


def test_a_check_that_fails_is_said_and_the_stop_goes_on(tmp_path: Path) -> None:
    ran, said, _ = _stop(tmp_path, data=NEW + "exit 1\n")
    assert len(ran) == 1 and "WARN: the LCD may not be back at 60 Hz" in said


@pytest.mark.parametrize("killed", [False, True])
def test_both_ways_out_of_stop_daemons_check_the_lcd(tmp_path: Path, killed: bool) -> None:
    """After the renderer has gone, and before its pid file goes: a stop that is cut short is made up for by the next."""
    stubs = f"""restore_cpu_dvfs() {{ :; }}
disp_kill() {{ [ "${{1:-}}" != -9 ] || : > killed; }}
pkill() {{ :; }}
sleep() {{ :; }}
daemon_running() {{ return 1; }}
disp_running() {{ [ {int(killed)} = 1 ] && [ ! -e killed ]; }}
lcd_restore() {{ disp_running && echo beside it >> ran; [ -s "$DISP_PID" ] && echo checked >> ran; }}
{_func(LAUNCHER, "stop_daemons")}"""
    ran, _, _ = _stop(tmp_path, stubs=stubs, body="stop_daemons")
    assert ran == ["checked"] and not (tmp_path / "disp.pid").exists()


def test_the_lcd_is_checked_before_the_radio_and_the_ui_are_touched() -> None:
    recover = LAUNCHER[LAUNCHER.index("do_recover_locked() {"):LAUNCHER.index("MENU_SESSION=")]
    assert recover.index("flock -x 9") < recover.index("    stop_daemons") < recover.index("wait_glasses_stopped")
    assert recover.index("s2_rf_switch.sh") < recover.index("restore_glasses_ui")
    body = _func(LAUNCHER, "lcd_restore")
    assert not any(word in body for word in ("setprop", "s2_rf_switch", "glasses", "/dev/mem"))


def test_lcd_step_off_lasts_until_another_bundle(tmp_path: Path) -> None:
    funcs = _func(LAUNCHER, "stamp_field") + LAUNCHER[LAUNCHER.index('LCD_STEP_STAMP="'):LAUNCHER.index("lcd_step_retry() {")]
    off, stamp = tmp_path / "lcd_step_off", tmp_path / "analog.stamp"

    def start(version: str, before: str = "") -> bool:
        stamp.write_text(f"format=1\nset={version * 64}\n" if version else "format=1\n", newline="\n")
        off.write_text("")
        run = _run_sh(f"set -u\nRUN_DIR=.\nDATA_STAMP=./analog.stamp\n{funcs}{_func(LAUNCHER, 'lcd_step_retry')}"
                      f"{before}\nlcd_step_retry || exit 9\n", tmp_path)
        assert run.returncode == 0, run.stderr.decode()
        return off.exists()

    assert not start("a")   # the first start of this build: nothing of it has judged the panel yet
    assert start("a") and start("a")
    assert not start("b") and start("b")
    assert start("")        # no stamp: nothing is known
    (tmp_path / "lcd_step_stamp").unlink()
    assert start("c", "mkdir lcd_step_stamp")   # it cannot be kept: not a new try at every start
    gate = LAUNCHER[LAUNCHER.index("    start|start-menu|synth|synth-menu|scan)"):]
    assert "        lcd_step_retry\n" in gate[:gate.index("        ;;\nesac")]
