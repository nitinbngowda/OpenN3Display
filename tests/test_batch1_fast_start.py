# SPDX-License-Identifier: GPL-3.0-or-later
"""Batch 1 start-up regressions: cold-boot menu attach and Sparrow2 bring-up waits.

The settle before stopping dji_glasses counts from the UI's own start (its input device nodes),
a stock radio is never pinged on the start path, and every step is logged with a time. The shell
logic runs in a real POSIX shell against fake /proc, /sys and /dev trees; nothing touches hardware."""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest

from test_wave4_lifecycle import ROOT, _STUBS, _func, _posix_shell, _read, _rf_helpers, _run_sh

SETTLE_START = 'GLASSES_UP="$RUN_DIR/glasses_bound_at"'


def _settle_block() -> str:
    src = _read("n3_menu_supervisor.sh")
    block = src[src.index(SETTLE_START):]
    block = block[:block.index("\n}\n", block.index("wait_glasses_settled() {")) + 3]
    for real, fake in (("/proc/net/unix", "./unix"), ("/proc/sys/kernel/random/boot_id", "./boot_id"),
                       ("/sys/class/input", "./input"), ("/dev/input", "./devinput"),
                       ("/proc/self/stat", "./stat")):
        assert real in block, real
        block = block.replace(real, fake)
    return block


# now = 1000, booted 100 s ago (epoch 900). stat prints the fake node's own content as its mtime.
_SETTLE_HARNESS = """set -u
RUN_DIR=.
slept=''
log() { echo "LOG $1"; }
sleep() { slept="$1"; }
date() { echo 1000; }
stat() { cat "$3" 2>/dev/null; }
getprop() { [ "$1" = ro.boottime.dji_glasses ] && cat ./boottime 2>/dev/null; }
"""


def _stat_line(uptime_s: int) -> str:
    return "77 (cat) R 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 " + str(uptime_s * 100) + " 1 2 3\n"


def _input_tree(tmp: Path, nodes: dict[str, tuple[str, int | None]]) -> None:
    (tmp / "devinput").mkdir()
    for event, (name, mtime) in nodes.items():
        dev = tmp / "input" / event / "device"
        dev.mkdir(parents=True)
        (dev / "name").write_bytes(name.encode() + b"\n")
        if mtime is not None:
            (tmp / "devinput" / event).write_bytes(str(mtime).encode() + b"\n")


FULL = {"event0": ("gpio_keys", 904), "event1": ("ext_touch", 906), "event2": ("ext_key", 906),
        "event3": ("omc_keys", 907)}


@pytest.mark.parametrize(("nodes", "stamp", "uptime", "expect"), [
    # The UI came up 93 s ago, whatever the stamp says (cold boot: the stamp was 17 s late).
    (FULL, "bootA 999", 100, ""),
    (FULL, "", 100, ""),
    # Restarted 5 s ago while the stamp still describes the previous instance.
    ({**FULL, "event3": ("omc_keys", 995)}, "bootA 950", 100, "10"),
    # The newest of the UI's own devices counts, not gpio_keys (event0 is the kernel's).
    ({**FULL, "event2": ("ext_key", 996)}, "bootA 950", 100, "11"),
    ({**FULL, "event0": ("gpio_keys", 999)}, "", 100, ""),
    # Socket bound, omc_keys not there yet: still starting, whatever the stamp says.
    ({"event0": ("gpio_keys", 904), "event1": ("ext_touch", 999)}, "bootA 950", 100, "15"),
    # Node older than this boot (the clock was set after it was made) or in the future: use the stamp.
    ({**FULL, "event1": ("ext_touch", 20), "event2": ("ext_key", 20), "event3": ("omc_keys", 20)}, "bootA 995", 100, "10"),
    ({**FULL, "event3": ("omc_keys", 5000)}, "", 100, "15"),
    # /proc/self/stat not usable, or the node cannot be read: the stamp decides, else the full wait.
    (FULL, "bootA 990", None, "5"),
    (FULL, "", None, "15"),
    ({**FULL, "event3": ("omc_keys", None)}, "", 100, "15"),
])
def test_settle_counts_from_the_ui_start(tmp_path: Path, nodes: dict[str, tuple[str, int | None]], stamp: str,
                                         uptime: int | None, expect: str) -> None:
    _input_tree(tmp_path, nodes)
    (tmp_path / "unix").write_bytes(b"@/duss/mb/0x1c00\n")
    (tmp_path / "boot_id").write_bytes(b"bootA\n")
    if uptime is not None:
        (tmp_path / "stat").write_bytes(_stat_line(uptime).encode())
    if stamp:
        (tmp_path / "glasses_bound_at").write_bytes(stamp.encode() + b"\n")
    res = _run_sh(_SETTLE_HARNESS + _settle_block() + 'wait_glasses_settled\necho "SLEPT=$slept"\n', tmp_path)
    assert f"SLEPT={expect}\n" in res.stdout.decode(), (res.stdout.decode(), res.stderr.decode())
    assert not res.stderr


# Every N3 cold boot: the clock is set from the gfsk RTC after omc_keys was made, so the node is
# older than the boot. init's monotonic start time (3.9 s) + 1 s rounding + 4 s bring-up = 8 s.
@pytest.mark.parametrize(("boottime", "stamp", "uptime", "expect"), [
    ("3917071874", "", 20, "3"),
    ("3917071874", "", 23, ""),
    ("3917071874", "", 10, "13"),
    ("3917071874", "", 6, "15"),           # still inside the bring-up allowance
    ("3917071874", "bootA 995", 100, "10"),  # not early boot: may be another instance
    ("3917071874", "", 60, "15"),
    ("", "", 20, "15"),
    ("917071874", "", 20, "15"),
    ("garbage-value", "", 20, "15"),
])
def test_cold_boot_clock_step_does_not_restart_the_settle(tmp_path: Path, boottime: str, stamp: str,
                                                          uptime: int, expect: str) -> None:
    _input_tree(tmp_path, {e: (n, 20) for e, (n, _) in FULL.items()})
    (tmp_path / "unix").write_bytes(b"@/duss/mb/0x1c00\n")
    (tmp_path / "boot_id").write_bytes(b"bootA\n")
    (tmp_path / "stat").write_bytes(_stat_line(uptime).encode())
    (tmp_path / "boottime").write_bytes(boottime.encode() + b"\n")
    if stamp:
        (tmp_path / "glasses_bound_at").write_bytes(stamp.encode() + b"\n")
    res = _run_sh(_SETTLE_HARNESS + _settle_block() + 'wait_glasses_settled\necho "SLEPT=$slept"\n', tmp_path)
    assert f"SLEPT={expect}\n" in res.stdout.decode(), (res.stdout.decode(), res.stderr.decode())
    assert not res.stderr


def test_both_scripts_share_the_settle_code() -> None:
    def block(name: str) -> str:
        src = _read(name)
        return src[src.index("now_s() {"):src.index("wait_glasses_settled() {")]
    assert block("n3_menu_supervisor.sh") == block("n3_analog_launcher.sh")


def test_bound_stamp_records_the_ui_start_not_the_time_it_was_noticed(tmp_path: Path) -> None:
    _input_tree(tmp_path, FULL)
    (tmp_path / "unix").write_bytes(b"@/duss/mb/0x1c00\n")
    (tmp_path / "boot_id").write_bytes(b"bootA\n")
    (tmp_path / "stat").write_bytes(_stat_line(100).encode())
    _run_sh(_SETTLE_HARNESS + _settle_block() + "note_glasses_bound\n", tmp_path)
    assert (tmp_path / "glasses_bound_at").read_text() == "bootA 907\n"


def _cold_boot(tmp: Path, *, ctx: str, bootmode: str, binds_after: int,
               choice: str | None = None) -> subprocess.CompletedProcess[bytes]:
    """Run the supervisor's cold-boot part with the UI stubs recording what it does."""
    sup = _read("n3_menu_supervisor.sh")
    part = sup[sup.index("# DJI's charge-only boot"):sup.index("# Main trigger watch loop")]
    for real, fake in (("/proc/net/unix", "./unix"), ("/proc/self/attr/current", "./ctx"),
                       ("/vendor/mod_n3_menu.so", "./menu.so")):
        part = part.replace(real, fake)
    (tmp / "ctx").write_text(ctx)
    (tmp / "menu.so").write_text("x")
    (tmp / "pid").write_text("")
    (tmp / "analog").mkdir(exist_ok=True)
    if choice is not None:   # Start in Analog: switched off in Analog with the setting on
        (tmp / "analog" / "boot_analog").write_text("", newline="\n")
        (tmp / "analog" / "choice.conf").write_text(choice, newline="\n")
        (tmp / "analog" / "analog.conf").write_text("boot_analog=1\n", newline="\n")
    script = _STUBS + f"""
RUN_DIR=.
NO_MENU=./no_menu
PIDFILE=./pid
ANALOG_HOME=./analog
TRIGGER=./menu_trigger
echo "$$" > ./pid
log() {{ echo "LOG $1"; }}
getprop() {{ [ "$1" = ro.bootmode ] && echo "{bootmode}"; }}
glasses_bound_age() {{ echo 18; }}
launch_glasses_with_menu_once() {{ echo "ATTACH naps=$(nap_count)"; }}
on_nap() {{ [ "$(nap_count)" -lt {binds_after} ] || echo '@/duss/mb/0x1c00' > ./unix; }}
[ {binds_after} -gt 0 ] || on_nap
""" + part + "echo LOOP\n"
    return _run_sh(script, tmp)


def test_cold_boot_attaches_without_a_fixed_wait(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="normal", binds_after=0).stdout.decode()
    assert "ATTACH naps=0" in out and "(UI up 18s)" in out and "LOOP" in out
    sup = _read("n3_menu_supervisor.sh")
    assert "sleep 4" not in sup and "GLASSES_SETTLE_SEC=15" in sup
    # The settle still runs before the UI is stopped for the menu.
    assert "stop_glasses_clean" in _func(sup, "launch_glasses_with_menu")


def test_cold_boot_waits_for_a_ui_that_is_not_bound_yet(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="", binds_after=3).stdout.decode()
    assert "ATTACH naps=3" in out


def test_cold_boot_wait_is_bounded(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="", binds_after=1000).stdout.decode()
    assert "not bound after 10 s" in out and "ATTACH naps=50" in out


@pytest.mark.parametrize("mode", ["Charger", "charger"])
def test_charge_only_boot_starts_nothing(tmp_path: Path, mode: str) -> None:
    res = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode=mode, binds_after=0)
    out = res.stdout.decode()
    assert res.returncode == 0 and "Charge-only boot" in out
    assert "ATTACH" not in out and "LOOP" not in out
    assert not (tmp_path / "pid").exists()


def test_pc_started_supervisor_does_not_touch_the_ui(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:su:s0", bootmode="Charger", binds_after=0).stdout.decode()
    assert "ATTACH" not in out and "LOOP" in out


# ---------------------------------------------------------------- hook marker


@pytest.mark.parametrize(("marker", "devnum", "state"), [
    ("bootA /dev/bus/usb/001/003", "3", "match"),
    ("bootA /dev/bus/usb/001/003", "4", "other"),    # reset since: stock radio under a new number
    ("bootA /dev/bus/usb/001/003", "", "other"),     # no radio on the bus
    ("bootZ /dev/bus/usb/001/003", "3", "absent"),   # numbers repeat across boots
    ("bootA", "3", "absent"),
    ("", "3", "absent"),
])
def test_hook_mark_state(tmp_path: Path, marker: str, devnum: str, state: str) -> None:
    if marker:
        (tmp_path / "hook_live").write_bytes(marker.encode() + b"\n")
    add = f"add_usb 2-1 2ca3 1020 {devnum}\n" if devnum else ""
    res = _run_sh(_STUBS + _rf_helpers() + add + "hook_mark_state\n", tmp_path)
    assert res.stdout.decode() == state + "\n", res.stderr.decode()


def test_setup_pings_only_a_radio_it_hooked() -> None:
    rf = _read("s2_rf_switch.sh")
    setup = rf[rf.index("cmd_setup() {"):]
    fast = setup[:setup.index("Sparrow2 analog RX hook already active")]
    assert fast.index('"$(hook_mark_state)" = match') < fast.index('"$USB3_CTL" ping')
    assert fast.count(" ping ") == 1
    # The marker goes down when the hooked AP enumerates, before anything can fail.
    assert setup.index('hook_mark_set "$node"') < setup.index("setprop dji.sdrs_agent_service 1")
    # The explicit status command still asks the radio itself.
    assert "hook_mark" not in _func(rf, "cmd_status")


@pytest.mark.parametrize(("state", "answers", "pings", "setups"), [
    ("absent", False, 0, 1),
    ("other", False, 0, 1),
    ("match", True, 1, 0),
    ("match", False, 1, 1),     # an accidental match is settled by the ping
])
def test_ensure_hook_pings_by_marker(tmp_path: Path, state: str, answers: bool, pings: int, setups: int) -> None:
    body = _func(_read("n3_analog_launcher.sh"), "ensure_sparrow2_hook").replace("/system/bin/sh", "run_sh")
    script = f"""
ANALOG_HOME=.
hook_mark() {{ echo {state}; }}
hook_live() {{ echo ping >> ./calls; {'return 0' if answers else 'return 1'}; }}
wait_rf_switch_lock() {{ :; }}
run_sh() {{ echo "setup $2" >> ./calls; }}
: > ./calls
""" + body + "ensure_sparrow2_hook\n"
    _run_sh(script, tmp_path)
    calls = (tmp_path / "calls").read_text().splitlines()
    assert calls.count("ping") == pings and calls.count("setup setup") == setups


def test_recovery_still_pings_before_it_decides_to_revert() -> None:
    """A wrong marker must never leave a hooked radio behind: only the check after a revert trusts it."""
    rec = _func(_read("n3_analog_launcher.sh"), "do_recover_locked")
    before, after = rec.split('s2_rf_switch.sh" revert', 1)
    assert '[ "$force_revert" -eq 1 ] || hook_live; then' in before and "hook_mark" not in before
    assert '[ "$(hook_mark)" != other ] && hook_live' in after


# ---------------------------------------------------------------- timestamps


def test_step_logs_carry_a_time_and_stdout_keeps_its_text(tmp_path: Path) -> None:
    rf = _read("s2_rf_switch.sh")
    script = "set -u\nLOG_FILE=./rf.log\n" + _func(rf, "now_ts") + _func(rf, "log_msg") + _func(rf, "log_warn") + \
        'log_msg "SETUP OK: x"\nEPOCHREALTIME=1797309920.123456\nlog_msg "a"\nlog_warn "b"\n'
    res = _run_sh(script, tmp_path)
    # The PC app searches stdout for these exact prefixes.
    assert res.stdout.decode().splitlines() == ["[rf-switch] SETUP OK: x", "[rf-switch] a"]
    assert res.stderr.decode() == "[rf-switch] b\n"
    lines = (tmp_path / "rf.log").read_text().splitlines()
    assert re.fullmatch(r"\[rf-switch\] \d{10}(\.\d{3})? SETUP OK: x", lines[0])


def test_now_ts_without_epochrealtime(tmp_path: Path) -> None:
    for name in ("s2_rf_switch.sh", "n3_analog_launcher.sh", "n3_menu_supervisor.sh"):
        fn = _func(_read(name), "now_ts").replace("EPOCHREALTIME", "NO_SUCH_VAR")
        res = _run_sh("set -u\ndate() { echo 1797309920; }\n" + fn + 'now_ts\necho "$TS"\n', tmp_path)
        assert res.stdout.decode() == "1797309920\n", name


def test_launcher_logs_each_start_step_in_order() -> None:
    live = _func(_read("n3_analog_launcher.sh"), "prepare_live")
    order = ['step "start: preparing"', "stop_daemons", 'step "stopping dji_glasses"', "wait_glasses_stopped",
             'step "dji_glasses stopped', "ensure_sparrow2_hook", 'step "Sparrow2 ready"']
    pos = [live.index(t) for t in order]
    assert pos == sorted(pos)


def test_scripts_parse_and_stay_lf() -> None:
    for name in ("s2_rf_switch.sh", "n3_analog_launcher.sh", "n3_menu_supervisor.sh"):
        assert b"\r" not in (ROOT / name).read_bytes()
        assert subprocess.run([_posix_shell(), "-n", str(ROOT / name)], capture_output=True).returncode == 0


# ---------------------------------------------------------------- AGC wiring


def test_daemon_uses_the_tested_agc_step() -> None:
    src = _read("s2_sdr_daemon_n3.c")
    assert '#include "n3_agc_step.h"' in src
    assert src.count("n3_agc_step(&g_agc, agc_now_us, cur_pk_iq, g_rf_gain_idx, agc_locked)") == 1
    # the higher resting level goes with the 8-bit stream (mask 0x0f), which DUAL at 20 MHz has too, not with the setting
    assert src.count("g_agc.int8 = ") == 1
    assert "g_agc.int8 = !g_agc.old_rules && g_gain_v2 && asel == 0x0fu;" in src
    assert "n3_agc_locked(__atomic_load_n(&g_last_good_us" in src
    # Every tune goes through the demodulator reset, which restarts the quick step-down.
    assert src.count("n3_agc_retune(&g_agc)") == 1
    assert re.search(r"static void bb_signal_epoch\(int reset_demod\)\n\{\n    if \(reset_demod\) \{\n"
                     r"        n3_agc_retune\(&g_agc\);", src)
    # One rule only: no second threshold table left in the daemon.
    assert "g_agc_hi_streak" not in src and "agc_cool" not in src
    header = (ROOT / "sdr" / "n3_agc_step.h").read_text(encoding="utf-8")
    assert header.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    assert re.search(r"#define N3_AGC_COOL_US\s+2500000ull", header)


def test_a_start_in_analog_boot_asks_for_the_start_instead_of_the_menu_attach(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="normal", binds_after=0,
                     choice="0 7\n").stdout.decode()
    assert "ATTACH" not in out and "LOOP" in out and "starting R8 (5917 MHz) again" in out
    assert (tmp_path / "menu_trigger").read_text() == "start R 8 5917\n"
    assert not (tmp_path / "analog" / "boot_analog").exists()


def test_a_charge_only_boot_never_starts_analog(tmp_path: Path) -> None:
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="charger", binds_after=0,
                     choice="0 7\n").stdout.decode()
    assert not (tmp_path / "menu_trigger").exists() and "Charge-only boot" in out
    assert (tmp_path / "analog" / "boot_analog").exists(), "kept for the next normal boot"


def test_a_boot_without_the_menu_uses_the_marker_up(tmp_path: Path) -> None:
    """No menu this boot (no_menu, or the menu is not installed): no start, and no marker left for a later boot."""
    (tmp_path / "no_menu").write_text("")
    out = _cold_boot(tmp_path, ctx="u:r:start_dji_system:s0", bootmode="normal", binds_after=0,
                     choice="0 7\n").stdout.decode()
    assert "ATTACH" not in out and not (tmp_path / "menu_trigger").exists()
    assert not (tmp_path / "analog" / "boot_analog").exists() and (tmp_path / "analog" / "boot_analog.used").exists()
