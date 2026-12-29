# SPDX-License-Identifier: GPL-3.0-or-later
"""Who starts the head tracking reader on the goggles, and who ends it.

n3_menu_supervisor.sh starts it on request and sends the stop when a reader is gone but its stream may still be on.
n3_analog_launcher.sh ends it before Analog. Both scripts run here in this PC's shell, with their folders moved into
a temporary one and a stand-in for the reader; nothing was tried on goggles."""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from test_wave4_lifecycle import _func, _naps, _read, _run_sh

BOOT = "boot-1"
SERVICES = "u:r:dji_services:s0"
COLD_BOOT = "u:r:start_dji_system:s0"
SU = "u:r:su:s0"
GONE = 4194305  # above Linux's highest process number


@pytest.fixture
def goggles(tmp_path: Path) -> Path:
    for folder in ("run", "vendor", "analog", "proc/net", "proc/self/attr", "proc/sys/kernel/random"):
        (tmp_path / folder).mkdir(parents=True)
    (tmp_path / "proc/net/unix").write_bytes(b"other\n")
    (tmp_path / "proc/sys/kernel/random/boot_id").write_bytes(f"{BOOT}\n".encode())
    (tmp_path / "analog/n3_analog_launcher.sh").write_bytes(b"")
    _reader(tmp_path)
    return tmp_path


def _reader(goggles: Path, does: str = "") -> None:
    """A stand-in that notes how it was called."""
    path = goggles / "vendor/odji_n3_head_rx"
    path.write_bytes(f'#!/bin/sh\necho "${{1:-start}}" >> calls\necho said\n{does}\n'.encode())
    path.chmod(0o755)


def _calls(goggles: Path) -> list[str]:
    path = goggles / "calls"
    return path.read_text().split() if path.exists() else []


def _supervisor(goggles: Path, *role: str, ctx: str, before: str = "", passes: int = 6) -> str:
    """Runs the whole script for some passes of its loop and returns its log."""
    (goggles / "proc/self/attr/current").write_bytes(f"{ctx}\n".encode())
    src = _read("n3_menu_supervisor.sh")
    for real, here in (("/data/local/tmp/odji", "./run"), ("/data/dji/analog", "./analog"), ("/vendor/", "./vendor/"),
                       ("/system/bin/sh", "sh"), ("/proc/", "./proc/")):
        src = src.replace(real, here)
    stubs = f"""NAPS=0
sleep() {{ NAPS=$((NAPS + 1)); [ "$NAPS" -lt {passes} ] || {{ wait; exit 0; }}; }}
getprop() {{ :; }}
setprop() {{ :; }}
{before}
"""
    res = _run_sh(stubs + src, goggles, *role)
    assert res.returncode == 0, res.stderr.decode()
    return (goggles / "run/menu_supervisor.log").read_text()


def _marker(goggles: Path, boot: str = BOOT, pid: int = GONE) -> Path:
    path = goggles / "run/head_on"
    path.write_bytes(f"{boot} {pid}\n".encode())
    return path


# A marker whose process lives: the shell that runs the script.
ALIVE = f'echo "{BOOT} $$" > run/head_on'


@pytest.mark.parametrize(("role", "ctx"), [(("helper",), SERVICES), ((), COLD_BOOT)])
def test_a_request_starts_one_reader_and_is_removed(goggles: Path, role: tuple[str, ...], ctx: str) -> None:
    # Written during the loop: the cold-boot supervisor drops a request that is older than itself.
    asks = 'sleep() { NAPS=$((NAPS + 1)); [ "$NAPS" != 3 ] || : > run/head_start; ' \
           '[ "$NAPS" -lt 9 ] || { wait; exit 0; }; }'
    _supervisor(goggles, *role, ctx=ctx, before=asks)
    assert _calls(goggles) == ["start"]
    assert not (goggles / "run/head_start").exists()
    assert (goggles / "run/head_rx.log").read_text() == "said\n"


def test_a_request_without_the_reader_file_is_dropped(goggles: Path) -> None:
    (goggles / "vendor/odji_n3_head_rx").unlink()
    (goggles / "run/head_start").write_bytes(b"")
    log = _supervisor(goggles, "helper", ctx=SERVICES)
    assert not (goggles / "run/head_start").exists()
    assert log.count("odji_n3_head_rx") == 1


def test_a_reader_starts_even_when_its_log_cannot_be_written(goggles: Path) -> None:
    # Three users write into this folder. A shell that cannot open the log would not run the program at all.
    (goggles / "run/head_rx.log").mkdir()
    (goggles / "run/head_start").write_bytes(b"")
    _supervisor(goggles, "helper", ctx=SERVICES)
    assert _calls(goggles) == ["start"]


@pytest.mark.parametrize(("role", "ctx"), [(("helper",), SERVICES), ((), COLD_BOOT)])
def test_a_marker_without_a_living_reader_gets_a_stop(goggles: Path, role: tuple[str, ...], ctx: str) -> None:
    _marker(goggles)
    _reader(goggles, "rm -f run/head_on")
    _supervisor(goggles, *role, ctx=ctx, passes=9)
    assert set(_calls(goggles)) == {"--stop"}
    assert not (goggles / "run/head_on").exists()


def test_a_marker_from_another_boot_gets_a_stop(goggles: Path) -> None:
    _supervisor(goggles, "helper", ctx=SERVICES, before='echo "boot-0 $$" > run/head_on')
    assert _calls(goggles) == ["--stop"]


def test_a_marker_whose_number_belongs_to_another_program_gets_a_stop(goggles: Path) -> None:
    _supervisor(goggles, "helper", ctx=SERVICES,
                before=ALIVE + "\nmkdir -p proc/$$\necho dji_something > proc/$$/comm")
    assert _calls(goggles) == ["--stop"]


def test_a_stop_that_changes_nothing_is_tried_again_but_not_in_every_pass(goggles: Path) -> None:
    _marker(goggles)
    _supervisor(goggles, "helper", ctx=SERVICES, passes=60)
    assert 2 <= len(_calls(goggles)) <= 4


def test_a_forgotten_stream_is_logged_once(goggles: Path) -> None:
    _marker(goggles)
    log = _supervisor(goggles, "helper", ctx=SERVICES, passes=60)
    assert len(_calls(goggles)) >= 2  # it goes on trying
    assert log.count("left on without a reader") == 1


def test_the_next_forgotten_stream_is_logged_again(goggles: Path) -> None:
    _marker(goggles)
    other = f'sleep() {{ NAPS=$((NAPS + 1)); [ "$NAPS" != 30 ] || echo "{BOOT} {GONE + 1}" > run/head_on; ' \
            '[ "$NAPS" -lt 60 ] || { wait; exit 0; }; }'
    log = _supervisor(goggles, "helper", ctx=SERVICES, before=other)
    assert log.count("left on without a reader") == 2


def test_a_request_is_not_held_up_by_a_stop(goggles: Path) -> None:
    _marker(goggles)
    asks = 'sleep() { NAPS=$((NAPS + 1)); [ "$NAPS" != 3 ] || : > run/head_start; ' \
           '[ "$NAPS" -lt 6 ] || { wait; exit 0; }; }'
    _supervisor(goggles, "helper", ctx=SERVICES, before=asks)
    assert sorted(_calls(goggles)) == ["--stop", "start"]


@pytest.mark.parametrize("comm", ["odji_n3_head_rx", None])
def test_a_living_reader_is_left_alone(goggles: Path, comm: str | None) -> None:
    # None: /proc hides the processes of other users on the goggles.
    before = ALIVE + (f"\nmkdir -p proc/$$\necho {comm} > proc/$$/comm" if comm else "")
    _supervisor(goggles, "helper", ctx=SERVICES, before=before)
    assert _calls(goggles) == []
    assert (goggles / "run/head_on").exists()


def test_the_su_supervisor_never_touches_the_reader(goggles: Path) -> None:
    _marker(goggles)
    for name in ("head_start", "head_stop"):
        (goggles / "run" / name).write_bytes(b"")
    _supervisor(goggles, ctx=SU)
    assert _calls(goggles) == []
    assert all((goggles / "run" / name).exists() for name in ("head_on", "head_start", "head_stop"))


def test_the_cold_boot_supervisor_leaves_it_to_a_helper(goggles: Path) -> None:
    _marker(goggles)
    (goggles / "run/menu_helper.pid").write_bytes(b"4271\n")
    asks = 'sleep() { NAPS=$((NAPS + 1)); : > run/head_start; [ "$NAPS" -lt 6 ] || { wait; exit 0; }; }'
    _supervisor(goggles, ctx=COLD_BOOT, before=asks)
    assert _calls(goggles) == []
    assert (goggles / "run/head_start").exists()


def test_the_cold_boot_supervisor_drops_old_requests_but_not_the_marker(goggles: Path) -> None:
    _marker(goggles)
    for name in ("head_start", "head_stop"):
        (goggles / "run" / name).write_bytes(b"")
    _supervisor(goggles, ctx=COLD_BOOT)
    assert _calls(goggles) == ["--stop"]
    assert not (goggles / "run/head_start").exists() and not (goggles / "run/head_stop").exists()
    assert (goggles / "run/head_on").exists()


@pytest.mark.parametrize("before", ["", ALIVE], ids=["nothing", "reader"])
def test_a_quiet_pass_starts_no_program(goggles: Path, before: str) -> None:
    # Four times a second, for as long as the goggles are on.
    src = _read("n3_menu_supervisor.sh")
    funcs = "".join(_func(src, name) for name in ("head_alive", "head_run", "head_tick"))
    assert not re.search(r"\$\((?!\()", _func(src, "head_alive") + _func(src, "head_tick"))
    res = _run_sh(f"RUN_DIR=./run\nHEAD_RX=./vendor/odji_n3_head_rx\nHEAD_BOOT={BOOT}\nHEAD_PAUSE=0\n"
                  f"log() {{ echo \"$1\" >&2; }}\n{funcs}{before}\nPATH=/nowhere\nhead_tick\n", goggles)
    assert res.stderr == b""
    assert _calls(goggles) == []


# ---- Analog ----


def _analog(goggles: Path, cmd: str = "start", on_nap: str = "") -> tuple[int, str]:
    """The part that every Analog start goes through."""
    src = _read("n3_analog_launcher.sh")
    start = src.index('case "$cmd" in\n    start|start-menu|synth|synth-menu|scan)')
    gate = src[start:src.index("\nesac\n", start) + 6]
    res = _run_sh(f"""exec 2>&1
cmd={cmd}
RUN_DIR=./run
MENU_SESSION=./run/menu_session
GFSK_MARK=./none; PERF_MARK=./none; MEDIA_MARK=./none; LEASE=./none; ACK=./none
start_lock_wait() {{ return 0; }}
start_lock_release() {{ :; }}
disp_running() {{ [ -e active ]; }}
daemon_running() {{ return 1; }}
pgrep() {{ return 1; }}
mark_is_ours() {{ return 1; }}
check_vendor_stamp() {{ :; }}
lcd_step_retry() {{ :; }}
NAPS=0
sleep() {{ echo "$1" >> naps.log; NAPS=$((NAPS + 1)); [ -e run/head_stop ] || echo NOT_ASKED; {on_nap or ':'}; }}
{_func(src, "end_head_reader").replace("/proc/", "./proc/")}{gate}echo STARTS
""", goggles)
    return res.returncode, res.stdout.decode()


@pytest.mark.parametrize("cmd", ["start", "start-menu", "synth", "synth-menu", "scan"])
def test_analog_waits_for_the_stop(goggles: Path, cmd: str) -> None:
    _marker(goggles)
    rc, out = _analog(goggles, cmd, on_nap='[ "$NAPS" != 5 ] || rm -f run/head_on')
    assert (rc, out) == (0, "STARTS\n")
    assert sum(map(float, _naps(goggles))) == pytest.approx(1)
    assert not (goggles / "run/head_stop").exists()


def test_analog_starts_anyway_after_5_s(goggles: Path) -> None:
    _marker(goggles)
    rc, out = _analog(goggles)
    assert rc == 0 and out.endswith("STARTS\n")
    # The PC takes an ERROR: line for a failed start.
    assert out.startswith("WARN:") and out.count("WARN:") == 1 and "ERROR:" not in out
    assert sum(map(float, _naps(goggles))) == pytest.approx(5)
    assert (goggles / "run/head_on").exists() and not (goggles / "run/head_stop").exists()


def test_analog_without_a_marker_loses_no_time(goggles: Path) -> None:
    assert _analog(goggles) == (0, "STARTS\n")
    assert _naps(goggles) == []


def test_analog_does_not_wait_for_a_marker_of_an_earlier_boot(goggles: Path) -> None:
    # A restart ends the stream. The supervisor clears the file.
    _marker(goggles, boot="boot-0")
    (goggles / "run/head_stop").write_bytes(b"untouched")
    assert _analog(goggles) == (0, "STARTS\n")
    assert _naps(goggles) == []
    assert (goggles / "run/head_stop").read_bytes() == b"untouched"
    assert (goggles / "run/head_on").exists()


@pytest.mark.parametrize("marker", [b"", b"\n", b"boot-", b"boot-0", b"boot-0 ", None])
def test_a_marker_that_cannot_be_read_counts_as_this_boots(goggles: Path, marker: bytes | None) -> None:
    path = goggles / "run/head_on"
    if marker is None:
        path.mkdir()
    else:
        path.write_bytes(marker)
    rc, out = _analog(goggles, on_nap='[ "$NAPS" != 2 ] || rm -rf run/head_on')
    assert (rc, out) == (0, "STARTS\n")
    assert len(_naps(goggles)) == 2


def test_without_its_own_boot_id_analog_waits_for_any_marker(goggles: Path) -> None:
    _marker(goggles)
    (goggles / "proc/sys/kernel/random/boot_id").unlink()
    rc, out = _analog(goggles, on_nap='[ "$NAPS" != 2 ] || rm -f run/head_on')
    assert (rc, out) == (0, "STARTS\n")
    assert len(_naps(goggles)) == 2


def test_an_analog_start_that_is_refused_leaves_the_reader_alone(goggles: Path) -> None:
    _marker(goggles)
    (goggles / "active").write_bytes(b"")
    rc, _ = _analog(goggles)
    assert rc == 3
    assert _naps(goggles) == [] and not (goggles / "run/head_stop").exists()
