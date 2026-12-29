# SPDX-License-Identifier: GPL-3.0-or-later
"""The logs of the last sessions: kept by a start, bounded, whole, and never a reason for a start to fail.

keep_old_logs runs in a real POSIX shell; the changes a pilot makes in the menu are logged by the C function cut out
of the renderer. Nothing touches hardware."""

from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

from test_wave4_lifecycle import _func, _read, _run_sh

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
LAUNCHER = _read("n3_analog_launcher.sh")
DISP = _read("n3_analog_disp.c")
DAEMON = _read("s2_sdr_daemon_n3.c")
KEEP = ("set -u\nRUN_DIR=.\n" + LAUNCHER[LAUNCHER.index('OLD_LOGS="$RUN_DIR'):LAUNCHER.index("keep_old_logs() {")]
        + _func(LAUNCHER, "keep_old_logs"))
LOGS = ("analog_disp.log", "sdr_daemon.log")


def _keep(tmp: Path, before: str = "", after: str = "") -> str:
    run = _run_sh(f"{KEEP}{before}\nkeep_old_logs || echo FAILED\n{after}\necho started\n", tmp)
    out = run.stdout.decode()
    assert run.returncode == 0 and out.endswith("started\n") and "FAILED" not in out, (out, run.stderr)
    return out


def _kept(tmp: Path) -> list[int]:
    return sorted(int(p.name) for p in (tmp / "old_logs").iterdir())


def test_the_last_sessions_are_kept_and_no_more(tmp_path: Path) -> None:
    for session in range(1, 12):
        for name in LOGS:
            (tmp_path / name).write_text(f"{name} of session {session}\n")
        _keep(tmp_path)
        assert not any((tmp_path / name).exists() for name in LOGS)   # the start writes into new files
    assert _kept(tmp_path) == list(range(1004, 1012))
    for number in _kept(tmp_path):
        for name in LOGS:
            assert (tmp_path / "old_logs" / str(number) / name).read_text() == f"{name} of session {number - 1000}\n"
    _keep(tmp_path)   # a start that failed before anything was logged pushes no session out
    assert _kept(tmp_path) == list(range(1004, 1012))


def test_a_long_log_keeps_its_beginning_and_its_end(tmp_path: Path) -> None:
    lines = [f"line {i:06d}" for i in range(200_000)]
    (tmp_path / "sdr_daemon.log").write_text("\n".join(lines) + "\n", newline="\n")
    _keep(tmp_path)
    files = list((tmp_path / "old_logs" / "1001").iterdir())
    assert [f.name for f in files] == ["sdr_daemon.log"]
    text = files[0].read_text()
    assert len(text) <= 262144   # the PC app takes no more of it
    assert text.startswith("line 000000\n") and text.endswith("line 199999\n") and "\n[... cut ...]\n" in text


def test_strange_names_are_left_alone(tmp_path: Path) -> None:
    for name in ("notes", "12", "1001x"):
        (tmp_path / "old_logs" / name).mkdir(parents=True)
    (tmp_path / "analog_disp.log").write_text("x\n")
    _keep(tmp_path)
    assert sorted(p.name for p in (tmp_path / "old_logs").iterdir()) == ["1001", "1001x", "12", "notes"]


@pytest.mark.parametrize("broken", [
    "mkdir() { return 1; }", "mv() { return 1; }", "stat() { return 1; }", "tail() { return 1; }", "dd() { return 1; }",
    "rm() { return 1; }", "mkdir() { return 1; }; mv() { return 1; }; stat() { return 1; }; rm() { return 1; }",
    "rm -rf old_logs; echo file > old_logs",
])
def test_a_log_that_cannot_be_kept_never_stops_a_start(tmp_path: Path, broken: str) -> None:
    for name in LOGS:
        (tmp_path / name).write_text("y" * 300_000)
    _keep(tmp_path, broken)
    if "rm()" not in broken:   # /data must not fill up either: what was not moved or cut is gone
        assert not any((tmp_path / name).exists() for name in LOGS)
    if broken.startswith("tail"):
        assert not list((tmp_path / "old_logs" / "1001").iterdir())


def test_every_writer_of_a_log_appends(tmp_path: Path) -> None:
    """Opened with >, a second opening of the file starts at 0 and writes over the lines that are there."""
    to_log = re.findall(r'(>+)"(?:\$RUN_DIR/(?:analog_disp|sdr_daemon)\.log|\$5)" 2>&1 &', LAUNCHER)
    assert to_log == [">>"] * 6
    # A process of the session before that still writes stays in its own file.
    _keep(tmp_path, 'exec 5>>analog_disp.log\necho "old 1" >&5',
          'echo "new 1" >>analog_disp.log\necho "old 2" >&5\necho "new 2" >>analog_disp.log')
    assert (tmp_path / "analog_disp.log").read_text() == "new 1\nnew 2\n"
    assert (tmp_path / "old_logs/1001/analog_disp.log").read_text() == "old 1\nold 2\n"


@pytest.mark.parametrize("case", ["start", "start-menu"])
def test_both_ways_of_starting_keep_the_logs(case: str) -> None:
    body = LAUNCHER[LAUNCHER.index(f"\n    {case})\n"):]
    body = body[:body.index("\n        ;;\n")]
    # before the radio is prepared: no wait between the radio and the receiver
    assert body.index("sync_runtime") < body.index("\n        keep_old_logs\n") < body.index("prepare_live")
    assert LAUNCHER.index("ERROR: Analog session already active") < LAUNCHER.index(f"\n    {case})\n")


def test_djis_lines_reach_the_log_whole() -> None:
    """DJI's library prints to stdout. Collected in blocks of 4 KB, its lines are cut and ours land in the cut."""
    main = DISP[DISP.index("\nint main("):]
    first = re.sub(r"/\*.*?\*/", "", main[main.index("{") + 1:], flags=re.S).strip()
    assert first.startswith("setvbuf(stdout, NULL, _IOLBF, ")


def _run_c(tmp: Path, code: str) -> str:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    (tmp / "t.c").write_text(code, encoding="utf-8")
    subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused", "-I", str(ROOT), str(tmp / "t.c"),
                    "-lm", "-o", str(tmp / "t.exe")], check=True, timeout=120)
    return subprocess.run([str(tmp / "t.exe")], capture_output=True, text=True, timeout=60, check=True).stderr


def test_a_change_in_the_menu_is_logged_by_name_and_value(tmp_path: Path) -> None:
    start = DISP.index("static void log_setting(")
    source = DISP[start:DISP.index("\nstatic void apply_setting(", start)]
    names = DISP[DISP.index("static const char *k_ant_names["):]
    names = names[:names.index(";") + 1]
    fields = sorted(set(re.findall(r"ic->(\w+)", source)) - {"menu"})
    said = _run_c(tmp_path, f"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_ui_draw.h"
{names}
typedef struct {{ n3_menu menu; int {", ".join(fields)}; }} input_ctl_t;
{source}
int main(void)
{{
    input_ctl_t ic = {{ .ant_mode = ANT_QUAD, .saturation = 120, .rf_bw = 5 }};
    for (int s = 0; s < SET_COUNT; s++) log_setting(&ic, (menu_setting_t)s);
    return 0;
}}
""").splitlines()
    assert all(re.fullmatch(r"n3_analog_disp: menu: [A-Z][\w -]+ = \S.*", line) for line in said), said
    for want in ("Antenna = QUAD", "Colour = 120", "Bandwidth = 20 MHz at the next start"):
        assert f"n3_analog_disp: menu: {want}" in said, want
    assert len(said) == len(set(said)) == 17   # every setting has its line


def test_each_change_is_logged_once() -> None:
    setting = DISP[DISP.index("static void apply_setting("):]
    setting = setting[:setting.index("\n}\n")]
    assert DISP.count("log_setting(") == 2 and setting.count("log_setting(ic, set);") == 1
    assert setting.index("log_setting(ic, set);") > setting.index("case SET_COUNT:")


def test_the_state_line() -> None:
    """state: one line a report."""
    keys = ("timing=%s why=%s phase_us=%d drift_ppm=%s lcd_changes=%u missed=%s vsync_wait_us=%s "
            "vsync_late_us=%u lat_p99_us=%u ant=%s ants=%s load=%u%%%s%s")
    assert f'"state: {keys}\\n"' in DISP and 'scan_runs ? "rows" : "whole", n3_lcd_why_word[lcd.why], lcd.phase_us, drift_text, lcd.changes, missed_text,' in DISP
    assert "if (!rc) field_pushed(pushed, sts);" in DISP
    # missed= counts pictures with sync only, of NTSC's size. Noise has fields too.
    assert "shm->hsync_score >= 90u && (shm->flags & (1u << 20))" in DISP
    assert "const int lcd_field = video_locked(shm) && sh == (sfmt & SHM3_FMT_FIELD ? 240u : 480u);" in DISP
    assert "__atomic_load_n(&g_st_on_time, __ATOMIC_RELAXED) >= 50u ? (1u << 20) : 0u" in DAEMON
