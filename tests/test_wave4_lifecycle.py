# SPDX-License-Identifier: GPL-3.0-or-later
"""Wave 4 lifecycle regressions (audit P1-1 and P2-3).

P1-1: waits on an observable condition in s2_rf_switch.sh and n3_analog_launcher.sh poll
in short steps up to the old fixed maximum and log on timeout; the sleeps that remain are
hardware settles or display dwells with nothing to observe.
P2-3: analog.stamp identifies the binaries the native menu copies to /vendor; it ships in
the /data bundle, rides the /vendor transaction as odji_analog.stamp, and the launcher
warns when the /vendor copy does not match the /data bundle.

All shell logic runs in a real POSIX shell with stubbed sleep/getprop and a fake sysfs;
nothing here touches hardware."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
from pathlib import Path
from typing import Any
from unittest.mock import MagicMock, patch

import pytest

from openn3display import analog as analog_mod
from openn3display.analog import (
    ANALOG_FILES,
    BUNDLE_FILES,
    MENU_BINARIES,
    MENU_FILES,
    STAMP_NAME,
    VENDOR_STAMP_NAME,
    AnalogController,
    _menu_transaction,
    analog_stamp_text,
    bundled_analog_dir,
    verify_analog_bundle,
)
from openn3display.config import StreamConfig

REPO = Path(__file__).resolve().parents[1]
ROOT = REPO / "device" / "analog-sdr"


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8")


def _posix_shell() -> str:
    shell = shutil.which("sh")
    if os.name == "nt":
        git_sh = Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/bin/sh.exe"
        if git_sh.exists():
            shell = str(git_sh)
    if not shell:
        pytest.skip("No POSIX shell available")
    return shell


def _run_sh(script: str, cwd: Path, *args: str) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run([_posix_shell(), "-s", "--", *args], input=script.encode(), cwd=cwd,
                          capture_output=True, timeout=60)


def _func(src: str, name: str) -> str:
    start = src.index(f"{name}() {{")
    return src[start:src.index("\n}\n", start) + 3]


def _naps(tmp: Path) -> list[str]:
    log = tmp / "naps.log"
    return log.read_text().split() if log.exists() else []


# Stubbed sleep/usleep record every call in naps.log (works inside $(...) subshells)
# and run on_nap, so a test can change the world after N naps.
_STUBS = r"""
set -u
LOG_FILE=./rf-switch.log
on_nap() { :; }
sleep() { echo "$1" >> ./naps.log; on_nap; }
usleep() { echo "u$1" >> ./naps.log; on_nap; }
nap_count() { [ -f ./naps.log ] && wc -l < ./naps.log | tr -d ' ' || echo 0; }
add_usb() { mkdir -p "./usb/$1"; echo "$2" > "./usb/$1/idVendor"; echo "$3" > "./usb/$1/idProduct"; echo 1 > "./usb/$1/busnum"; echo "$4" > "./usb/$1/devnum"; }
# The agent holding the radio: usbfs shows up as the driver of its four interfaces.
claim() { for n in ${2:-4 7 8 9}; do mkdir -p "./usb/$1/$1:1.$n"; : > "./usb/$1/$1:1.$n/driver"; done; }
echo bootA > ./boot_id
mkdir -p ./usb
[ -e ./unix ] || echo other > ./unix
"""


def _rf_helpers() -> str:
    rf = _read("s2_rf_switch.sh")
    funcs = "".join(_func(rf, n) for n in (
        "now_ts", "log_warn", "poll_nap", "usb_node", "find_usb_devnode", "wait_usb_gone", "wait_svc_stopped",
        "ui_bound", "popup_dwell", "hook_mark_set", "hook_mark_state", "agent_claimed", "wait_agent_claimed"))
    step = re.search(r"^POLL_STEP_MS=\d+$", rf, re.M)
    assert step
    consts = "".join(f"{line}\n" for line in re.findall(r"^(?:AGENT_IFACES|AGENT_SETTLE)=.*$", rf, re.M))
    return (step.group(0) + "\n" + consts + "HOOK_MARK=./hook_live\n" + funcs).replace(
        "/sys/bus/usb/devices", "./usb").replace("/proc/net/unix", "./unix").replace(
        "/proc/sys/kernel/random/boot_id", "./boot_id")


# ---------------------------------------------------------------- P1-1: s2_rf_switch.sh


def test_find_usb_devnode_returns_at_once_when_enumerated(tmp_path: Path) -> None:
    script = _STUBS + _rf_helpers() + r"""
add_usb 1-1 2ca3 1020 7
node="$(find_usb_devnode 2ca3 1020 14000)" || exit 2
[ "$node" = /dev/bus/usb/001/007 ] || exit 3
"""
    res = _run_sh(script, tmp_path)
    assert res.returncode == 0, res.stderr.decode()
    assert _naps(tmp_path) == []  # no fixed delay before or after the hit


def test_find_usb_devnode_polls_in_short_steps_until_it_appears(tmp_path: Path) -> None:
    script = _STUBS + _rf_helpers() + r"""
on_nap() { [ "$(nap_count)" -lt 3 ] || add_usb 1-1 2ca3 0040 9; }
node="$(find_usb_devnode 2ca3 0040 8000)" || exit 2
[ "$node" = /dev/bus/usb/001/009 ] || exit 3
"""
    res = _run_sh(script, tmp_path)
    assert res.returncode == 0, res.stderr.decode()
    assert _naps(tmp_path) == ["0.1"] * 3


def test_find_usb_devnode_times_out_with_a_log_line(tmp_path: Path) -> None:
    script = _STUBS + _rf_helpers() + r"""
if find_usb_devnode 18d1 d00d 500 >/dev/null; then exit 2; fi
# A single quiet look (cmd_status) neither sleeps nor logs.
if find_usb_devnode 2ca3 1020 0 >/dev/null 2>./quiet.err; then exit 3; fi
[ ! -s ./quiet.err ] || exit 4
"""
    res = _run_sh(script, tmp_path)
    assert res.returncode == 0, res.stderr.decode()
    assert _naps(tmp_path) == ["0.1"] * 5  # 500 ms budget in 100 ms steps, all from the first call
    msg = "timeout: USB 18d1:d00d not enumerated after 500 ms"
    assert msg in res.stderr.decode()
    assert msg in (tmp_path / "rf-switch.log").read_text()


def test_wait_usb_gone_reports_time_spent_and_times_out(tmp_path: Path) -> None:
    script = _STUBS + _rf_helpers() + r"""
add_usb 1-1 18d1 d00d 3
on_nap() { [ "$(nap_count)" -lt 4 ] || rm -rf ./usb/1-1; }
wait_usb_gone 18d1 d00d 2000 || exit 2
[ "$USB_WAITED_MS" = 400 ] || exit 3
rm -f ./naps.log
on_nap() { :; }
add_usb 1-2 18d1 d00d 4
if wait_usb_gone 18d1 d00d 300; then exit 4; fi
[ "$USB_WAITED_MS" = 300 ] || exit 5
rm -rf ./usb/1-2
wait_usb_gone 18d1 d00d 2000 || exit 6
[ "$USB_WAITED_MS" = 0 ] || exit 7
"""
    res = _run_sh(script, tmp_path)
    assert res.returncode == 0, (res.stdout.decode(), res.stderr.decode())
    assert _naps(tmp_path) == ["0.1"] * 3
    assert "timeout: USB 18d1:d00d still enumerated after 300 ms; continuing" in res.stderr.decode()


@pytest.mark.parametrize(("states", "budget", "naps", "timeout"), [
    ("stopped", 400, 0, False),             # already stopped: no fixed 400 ms
    ("", 600, 0, False),                    # never started: nothing to wait for
    ("running running stopped", 600, 2, False),
    ("running", 400, 4, True),              # never stops: old maximum, then a log line
])
def test_wait_svc_stopped(tmp_path: Path, states: str, budget: int, naps: int, timeout: bool) -> None:
    script = _STUBS + _rf_helpers() + f"""
getprop() {{
    [ "$1" = init.svc.dji_sdrs_agent ] || exit 9
    n=$(nap_count); i=0
    for s in {states or '""'}; do last=$s; [ "$i" -lt "$n" ] || {{ echo "$s"; return; }}; i=$((i+1)); done
    echo "$last"
}}
wait_svc_stopped dji_sdrs_agent {budget}
echo "RC=$?"
"""
    res = _run_sh(script, tmp_path)
    out, err = res.stdout.decode(), res.stderr.decode()
    assert f"RC={1 if timeout else 0}" in out, err
    assert _naps(tmp_path) == ["0.1"] * naps
    assert (f"timeout: dji_sdrs_agent not stopped after {budget} ms" in err) == timeout


@pytest.mark.parametrize("bound", [False, True])
def test_popup_dwell_only_with_a_viewer(tmp_path: Path, bound: bool) -> None:
    (tmp_path / "unix").write_text("@/duss/mb/0x1c00\n" if bound else "other\n")
    res = _run_sh(_STUBS + _rf_helpers() + "popup_dwell 1500\n", tmp_path)
    assert res.returncode == 0, res.stderr.decode()
    assert _naps(tmp_path) == (["u1500000"] if bound else [])


def _setup_tail() -> str:
    """The last LK command of the shell path, then everything setup_finish does after it."""
    rf = _read("s2_rf_switch.sh")
    boot = '    DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbflash modem-sparrow-dsp'
    line = rf[rf.index(boot):]
    return _func(rf, "setup_finish") + "setup_tail() {\n" + line[:line.index("\n") + 1] + "    setup_finish\n}\n"


_TAIL_HARNESS = r"""
lk_node=/dev/bus/usb/001/003
FW_SUB=fw
DIE_PROBE=probe
probe() { echo "probe $*" >> ./events.log; }
stop_uart_reader() { echo "uart-stop naps=$(nap_count)" >> ./events.log; }
setprop() { echo "setprop $*" >> ./events.log; }
popup_set() { :; }
popup_clear() { :; }
log_msg() { echo "LOG $1"; }
fail_and_revert() { echo "FAIL $1"; return 1; }
RF_SETUP_DIRTY=1
USB3_CTL=./ctl
printf '#!/bin/sh\n[ -e ./pong ]\n' > ./ctl
chmod +x ./ctl
"""


def test_setup_tail_waits_for_lk_handoff_instead_of_2s(tmp_path: Path) -> None:
    """LK leaves at the 3rd nap, the hooked AP enumerates 2 naps later, the agent claims it after 4 more."""
    script = _STUBS + _rf_helpers() + _TAIL_HARNESS + _setup_tail() + r"""
add_usb 1-1 18d1 d00d 3
on_nap() {
    n=$(nap_count)
    [ "$n" -ne 3 ] || rm -rf ./usb/1-1
    [ "$n" -ne 5 ] || add_usb 1-1 2ca3 1020 4
    [ "$n" -ne 9 ] || { claim 1-1; : > ./pong; }
}
setup_tail || exit 2
[ "$RF_SETUP_DIRTY" = 0 ] || exit 3
[ "$(hook_mark_state)" = match ] || exit 4
"""
    res = _run_sh(script, tmp_path)
    out = res.stdout.decode()
    assert res.returncode == 0, (out, res.stderr.decode())
    assert "SETUP OK" in out and "hooked AP enumerated 2ca3:1020 at /dev/bus/usb/001/004" in out
    # 3 naps for the LK handoff, 2 for enumeration, 4 for the agent's claims, the short settle
    # (was a fixed 3 s), no ping retries.
    assert _naps(tmp_path) == ["0.1"] * 9 + ["0.3"]
    events = (tmp_path / "events.log").read_text().splitlines()
    assert events[0].startswith("probe /dev/bus/usb/001/003 fbflash modem-sparrow-dsp")
    assert events[1] == "uart-stop naps=3"
    assert events[2] == "setprop dji.sdrs_agent_service 1"


def test_setup_tail_keeps_the_old_22s_enumeration_budget(tmp_path: Path) -> None:
    """LK never leaves and the AP never enumerates: 2 s + 20 s in 100 ms steps, then revert."""
    script = _STUBS + _rf_helpers() + _TAIL_HARNESS + _setup_tail() + r"""
add_usb 1-1 18d1 d00d 3
if setup_tail; then exit 2; fi
"""
    res = _run_sh(script, tmp_path)
    out, err = res.stdout.decode(), res.stderr.decode()
    assert "FAIL hooked AP 2ca3:1020 timeout" in out, (out, err)
    assert _naps(tmp_path) == ["0.1"] * 220
    assert "still enumerated after 2000 ms" in err
    assert "timeout: USB 2ca3:1020 not enumerated after 20000 ms" in err


def test_setup_tail_ping_poll_keeps_10s_and_logs(tmp_path: Path) -> None:
    script = _STUBS + _rf_helpers() + _TAIL_HARNESS + _setup_tail() + r"""
add_usb 1-1 2ca3 1020 4
claim 1-1 "4 7 8"
if setup_tail; then exit 2; fi
"""
    res = _run_sh(script, tmp_path)
    out, err = res.stdout.decode(), res.stderr.decode()
    assert "FAIL post-bringup ping failed" in out, (out, err)
    # One of the four claims never shows: the old 3 s in full, then the ping poll.
    assert _naps(tmp_path) == ["0.1"] * 30 + ["0.2"] * 50
    assert "claims not seen after 3000 ms" in err
    assert "timeout: hooked AP did not answer ping within 10 s" in err


def test_rf_switch_remaining_fixed_sleeps_are_the_documented_ones() -> None:
    rf = _read("s2_rf_switch.sh")
    code = "\n".join(line.split("#", 1)[0] for line in rf.splitlines())
    sleeps = re.findall(r"\b(u?sleep) (\S+)", code)
    allowed = {
        ("usleep", "30000"),            # gpio0 reset pulse width
        ("usleep", "100000"),           # UART reader start (lk_sync_prompt retries anyway)
        ("usleep", "15000"),            # lk_send_cmd reply poll step
        ("usleep", "300000"),           # post-reset settle, revert paths
        ("usleep", '"$(($1'),           # popup_dwell, only with a viewer
        ("sleep", "1"),                 # fallbacks when usleep is missing
        ("sleep", "0.1"),               # poll_nap
        ("sleep", "0.2"),               # ping poll step
        ("sleep", '"$AGENT_SETTLE"'),   # 0.3 s after the agent's last claim
    }
    assert set(sleeps) <= allowed, set(sleeps) - allowed
    assert not re.search(r"(?<!u)sleep 3\b", code) and code.count("usleep 300000") == 2
    assert "AGENT_SETTLE=0.3\n" in rf and 'while [ "$waited" -lt 3000 ]; do' in _func(rf, "wait_agent_claimed")
    for gone in ("usleep 250000", "usleep 400000", "usleep 600000", "sleep 2\n", "usleep 500000", "usleep 700000"):
        assert gone not in code


def test_rf_switch_staging_order_and_ui_refusal_unchanged() -> None:
    rf = _read("s2_rf_switch.sh")
    setup = rf[rf.index("cmd_setup() {"):]
    order = [
        "ALREADY ACTIVE", "refuse_if_ui_bound setup", "setprop dji.sdrs_agent_service 0",
        "wait_svc_stopped dji_sdrs_agent 600", "pulse_gpio0_reset", "find_usb_devnode 2ca3 0040 8000",
        "brload /vendor/modem_firmware/sparrow2/bootarea.img", "find_usb_devnode 18d1 d00d 8000",
        "lk_start_uart", "lk_sync_prompt", '"modem-pub_key:', '"modem-sparrow-ap:', "fbdownload \"$HOOK_BIN\"",
        "mw $OMC_SLOT 0x00051001", "0x6110bcca", "fbflash modem-sparrow-dsp \"$FW_SUB/dsp.img\" >/dev/null",
        "wait_usb_gone 18d1 d00d 2000", "stop_uart_reader", "find_usb_devnode 2ca3 1020 $((22000 - USB_WAITED_MS))",
        "setprop dji.sdrs_agent_service 1", "wait_agent_claimed", "VERIFYING ANALOG RX LINK",
    ]
    pos = [setup.index(token) for token in order]
    assert pos == sorted(pos)
    for fn in ("cmd_revert", "do_hw_revert"):
        body = _func(rf, fn)
        assert body.index("wait_svc_stopped dji_sdrs_agent 400") < body.index("pulse_gpio0_reset")
        assert body.index("pulse_gpio0_reset") < body.index("usleep 300000") < body.index("dji.sdrs_agent_service 1")
        assert "find_usb_devnode 2ca3 1020 14000" in body
    revert = _func(rf, "cmd_revert")
    assert revert.index("refuse_if_ui_bound revert") < revert.index("pulse_gpio0_reset")


# ---------------------------------------------------------------- P1-1: launcher


def _rf_lock_func() -> str:
    launcher = _read("n3_analog_launcher.sh")
    return (_func(launcher, "lockdir_stale") + _func(launcher, "wait_rf_switch_lock")).replace(
        "/proc/sys/kernel/random/boot_id", "./boot_id")


@pytest.mark.parametrize(("case", "naps", "rc", "warn"), [
    ("none", 0, 0, False),
    ("stale", 0, 0, False),
    ("released", 3, 0, False),
    ("held", 150, 1, True),
])
def test_wait_rf_switch_lock(tmp_path: Path, case: str, naps: int, rc: int, warn: bool) -> None:
    setup = {
        "none": "",
        "stale": 'mkdir L; echo bootZ > L/boot_id; echo $$ > L/pid',
        "released": 'mkdir L; echo bootA > L/boot_id; echo $$ > L/pid; on_nap() { [ "$(nap_count)" -lt 3 ] || rm -rf L; }',
        "held": 'mkdir L; echo bootA > L/boot_id; echo $$ > L/pid',
    }[case].replace("L", "rf-switch.lock")
    script = _STUBS + "RUN_DIR=.\necho bootA > boot_id\n" + _rf_lock_func() + setup + \
        "\nwait_rf_switch_lock\necho RC=$?\n"
    res = _run_sh(script, tmp_path)
    assert f"RC={rc}" in res.stdout.decode(), res.stderr.decode()
    assert _naps(tmp_path) == ["0.2"] * naps
    assert ("still held by pid" in res.stderr.decode() and "after 30 s" in res.stderr.decode()) == warn
    if case == "stale":
        assert not (tmp_path / "rf-switch.lock").exists()


@pytest.mark.parametrize("lingers", [False, True])
def test_stop_daemons_sigkill_wait_is_a_poll(tmp_path: Path, lingers: bool) -> None:
    func = _func(_read("n3_analog_launcher.sh"), "stop_daemons")
    script = _STUBS + r"""
RUN_DIR=.
DISP_PID=./disp.pid
LINGER=""" + ("1" if lingers else "0") + r"""
restore_cpu_dvfs() { :; }
disp_kill() { [ "${1:-}" != -9 ] || echo killed9 > ./k9; }
kill() { :; }
pkill() { :; }
pgrep() { return 1; }
alive() { [ "$LINGER" = 1 ] && return 0; [ ! -e ./k9 ] || return 1; [ "$(nap_count)" -lt 10 ]; }
disp_running() { alive; }
daemon_running() { alive; }
echo 1 > ./sdr_daemon.pid
echo 2 > ./disp.pid
""" + func + "stop_daemons\n[ ! -e ./sdr_daemon.pid ] && [ ! -e ./disp.pid ] || exit 2\n"
    res = _run_sh(script, tmp_path)
    err = res.stderr.decode()
    assert res.returncode == 0, err
    assert "still running 2 s after SIGTERM; sending SIGKILL" in err
    # Ten 0.2 s graceful polls, then up to two 0.1 s polls after SIGKILL (none once gone).
    assert _naps(tmp_path) == ["0.2"] * 10 + (["0.1"] * 2 if lingers else [])
    assert ("still present 0.2 s after SIGKILL" in err) == lingers


def test_launcher_remaining_fixed_sleeps_are_the_documented_ones() -> None:
    launcher = _read("n3_analog_launcher.sh")
    code = "\n".join(line.split("#", 1)[0] for line in launcher.splitlines())
    fixed = sorted(set(re.findall(r"\bsleep (\S+)", code)))
    # 0.1/0.2 are poll steps; 1 is the stream_healthy sample period and the guard-reset watch tick;
    # 0.3 waits for set-mode digital (no acknowledgement); 0.8 is the legacy pre-ready-marker
    # daemon; 5 is the post-attach repause window; the settle sleep is the P0-8 minimum bound age.
    assert fixed == ["$((GLASSES_SETTLE_SEC", "0.1", "0.2", "0.3", "0.8", "1", "5"]
    assert "sleep 0.5" not in code
    assert 'while [ -d "$RUN_DIR/rf-switch.lock" ] && [ "$w" -lt 150 ]' in code
    sd = _func(launcher, "stop_daemons")
    assert sd.rstrip().endswith('rm -f "$RUN_DIR/sdr_daemon.pid" "$RUN_DIR/disp_stop" "$DISP_PID"\n}')


def test_launcher_poll_timeouts_log() -> None:
    launcher = _read("n3_analog_launcher.sh")
    assert "WARN: dji_glasses not stopped after 6 s" in _func(launcher, "wait_glasses_stopped")
    assert "did not bind 0x1c00 within 12 s" in _func(launcher, "glasses_up_menu")


# ---------------------------------------------------------------- P2-3: launcher stamp check


def _stamp_funcs() -> str:
    launcher = _read("n3_analog_launcher.sh")
    start = launcher.index('DATA_STAMP="$ANALOG_HOME/analog.stamp"')
    block = launcher[start:launcher.index("\n}\n", launcher.index("check_vendor_stamp() {")) + 3]
    return block.replace("/vendor/", "./vendor/")


def _stamp(set_hex: str, disp: str = "a") -> str:
    body = "".join(f"{n}={(disp if n == 'n3_analog_disp' else 'b') * 64}\n" for n in sorted(MENU_BINARIES))
    return f"format=1\nset={set_hex * 64}\n{body}"


@pytest.mark.parametrize(("case", "ctx", "state", "warn"), [
    ("absent", "u:r:su:s0", "absent", None),
    ("absent_with_stale_stamp", "u:r:dji_services:s0", "absent", None),
    ("match", "u:r:dji_services:s0", "match", None),
    ("mismatch", "u:r:dji_services:s0", "mismatch",
     "WARN: /vendor analog binaries (stamp 111111111111) do not match /data bundle (stamp 222222222222; "
     "differ: n3_analog_disp); this menu session runs them; reinstall the native menu"),
    ("mismatch", "u:r:su:s0", "mismatch", "Settings > Analog sessions run them"),
    ("unstamped", "u:r:start_dji_system:s0", "unstamped",
     "WARN: /vendor analog binaries carry no stamp (installed before stamps) and cannot be matched to "
     "/data bundle (stamp 222222222222)"),
    ("nodata", "u:r:su:s0", "nodata", "WARN: /data bundle has no analog.stamp"),
])
def test_launcher_vendor_stamp_check(tmp_path: Path, case: str, ctx: str, state: str, warn: str | None) -> None:
    vendor, data = tmp_path / "vendor", tmp_path / "data"
    vendor.mkdir()
    data.mkdir()
    if case != "absent" and case != "absent_with_stale_stamp":
        (vendor / "odji_s2_sdr_daemon").write_bytes(b"elf")
    if case == "absent_with_stale_stamp":
        (vendor / VENDOR_STAMP_NAME).write_text(_stamp("1"), newline="\n")
    if case != "nodata":
        (data / STAMP_NAME).write_text(_stamp("2", "c"), newline="\n")
    if case == "match":
        (vendor / VENDOR_STAMP_NAME).write_text(_stamp("2", "c"), newline="\n")
    elif case in ("mismatch", "nodata"):
        (vendor / VENDOR_STAMP_NAME).write_text(_stamp("1"), newline="\n")
    script = f"set -u\nANALOG_HOME=./data\nCUR_CTX={ctx}\n" + _stamp_funcs() + (
        'echo "STATE=$(vendor_stamp_state)"\ncheck_vendor_stamp\necho "RC=$?"\n')
    res = _run_sh(script, tmp_path)
    out, err = res.stdout.decode(), res.stderr.decode()
    assert f"STATE={state}\n" in out, err
    assert f"RC={0 if warn is None else 1}" in out
    if warn is None:
        assert err == ""
    else:
        assert warn in err
        assert "ERROR:" not in err  # the PC treats ERROR: in the start log as a failed start


def test_launcher_checks_stamp_once_per_session_start_and_reports_it() -> None:
    launcher = _read("n3_analog_launcher.sh")
    dispatch = launcher[launcher.index('\ncmd="$1"'):]
    first = dispatch[:dispatch.index("\nesac\n")]
    assert first.count("check_vendor_stamp || true") == 1
    assert first.index("start_lock_wait start") < first.index("check_vendor_stamp")
    assert launcher.count("check_vendor_stamp") == 2  # definition + the one call
    status = dispatch[dispatch.index("    status)"):]
    assert 'echo "vendor_stamp=$(vendor_stamp_state)"' in status[:status.index(";;")]
    # The /vendor and /data stamp names match the Python transaction.
    assert f'VENDOR_STAMP="/vendor/{VENDOR_STAMP_NAME}"' in launcher
    assert f'DATA_STAMP="$COMMON_HOME/{STAMP_NAME}"' in launcher
    names = re.search(r'^STAMPED_BINS="([^"]+)"$', launcher, re.M)
    assert names and names.group(1).split() == sorted(MENU_BINARIES)


# ---------------------------------------------------------------- P2-3: bundle and build


def test_shipped_stamp_describes_the_bundled_binaries() -> None:
    d = bundled_analog_dir()
    data = (d / STAMP_NAME).read_bytes()
    assert data == analog_stamp_text(d).encode("ascii")
    assert b"\r" not in data
    lines = data.decode().splitlines()
    assert lines[0] == "format=1" and re.fullmatch(r"set=[0-9a-f]{64}", lines[1])
    assert [ln.split("=")[0] for ln in lines[2:]] == sorted(MENU_BINARIES)
    assert hashlib.sha256("".join(ln + "\n" for ln in lines[2:]).encode()).hexdigest() == lines[1][4:]
    assert STAMP_NAME in BUNDLE_FILES and MENU_FILES[STAMP_NAME] == VENDOR_STAMP_NAME
    assert set(MENU_BINARIES).issubset(MENU_FILES)


def test_verify_bundle_rejects_a_stale_stamp(tmp_path: Path) -> None:
    src = bundled_analog_dir()
    shutil.copytree(src, tmp_path / "b")
    b = tmp_path / "b"
    assert verify_analog_bundle(b)[0]
    # A rebuilt binary with an updated manifest but an old stamp.
    (b / "n3_analog_disp").write_bytes(b"rebuilt")
    sums = (b / "SHA256SUMS.txt").read_text()
    sums = re.sub(r"^[0-9a-f]{64}(  n3_analog_disp)$", hashlib.sha256(b"rebuilt").hexdigest() + r"\1", sums, flags=re.M)
    (b / "SHA256SUMS.txt").write_text(sums, newline="\n")
    ok, msg = verify_analog_bundle(b)
    assert not ok and "analog.stamp does not describe the bundled binaries" in msg
    # A CRLF stamp (checkout conversion) is refused too.
    shutil.copyfile(src / "n3_analog_disp", b / "n3_analog_disp")
    shutil.copyfile(src / "SHA256SUMS.txt", b / "SHA256SUMS.txt")
    crlf = (src / STAMP_NAME).read_bytes().replace(b"\n", b"\r\n")
    (b / STAMP_NAME).write_bytes(crlf)
    sums = (b / "SHA256SUMS.txt").read_text()
    sums = re.sub(r"^[0-9a-f]{64}(  analog\.stamp)$", hashlib.sha256(crlf).hexdigest() + r"\1", sums, flags=re.M)
    (b / "SHA256SUMS.txt").write_text(sums, newline="\n")
    assert not verify_analog_bundle(b)[0]


def test_build_userspace_regenerates_the_stamp() -> None:
    ps = _read("build_userspace.ps1")
    names = re.search(r"\$stampBody = \(@\(([^)]*)\)", ps)
    assert names and [n.strip().strip("'") for n in names.group(1).split(",")] == sorted(MENU_BINARIES)
    assert "\"format=1`nset=$stampSet`n$stampBody\"" in ps
    assert "[Text.Encoding]::ASCII" in ps
    # Written before the manifest pass, which may rewrite its hash.
    assert ps.index("'analog.stamp'") < ps.index("$manifest = ")
    assert "analog\\.stamp)$'" in ps
    assert "*.stamp text eol=lf" in (REPO / ".gitattributes").read_text()
    sums = (bundled_analog_dir() / "SHA256SUMS.txt").read_text()
    assert re.search(r"^[0-9a-f]{64}  analog\.stamp$", sums, re.M)


# ---------------------------------------------------------------- P2-3: install / uninstall


def test_install_bundle_puts_the_stamp_in_place(ctl: AnalogController, goggles: Any) -> None:
    ok, msg = ctl.install_bundle(enable_boot_sync=False)
    assert ok, msg
    installed = goggles.path(f"/data/dji/common/{STAMP_NAME}").read_bytes()
    assert installed == (bundled_analog_dir() / STAMP_NAME).read_bytes()


def _vendor_txn(tmp_path: Path) -> tuple[Path, Path, Any]:
    vendor, bundle = tmp_path / "vendor", tmp_path / "bundle"
    vendor.mkdir()
    for component in ("common", "analog", "digital"):
        (bundle / component).mkdir(parents=True)
    from openn3display import bundle as _bundle
    for src in (*MENU_FILES, STAMP_NAME):
        component = "common" if src in (STAMP_NAME, "mod_n3_menu.so") else _bundle.vendor_source_component(src)
        shutil.copyfile(bundled_analog_dir() / src, bundle / component / src)

    def invoke(
        phase: str, remove: bool = False, break_at: str | None = None, components: Any = None
    ) -> int:
        if components is not None and not remove:
            from openn3display.bundle import component_stamp_text
            (bundle / "common" / STAMP_NAME).write_text(
                component_stamp_text(components), encoding="ascii"
            )
        script = (
            _menu_transaction(remove, components)
            .replace("cd /vendor", "cd vendor")
            .replace("/data/dji/common", "../bundle/common")
            .replace("/data/dji/analog", "../bundle/analog")
            .replace("/data/dji/digital", "../bundle/digital")
        )
        if break_at:
            script = script.replace('    mv ".odji_stage_$name"',
                                    f'    [ "$name" != {break_at} ] || exit 1\n    mv ".odji_stage_$name"')
        return _run_sh(script, tmp_path, phase).returncode

    return vendor, bundle, invoke


def test_vendor_transaction_installs_verifies_and_removes_the_stamp(tmp_path: Path) -> None:
    vendor, bundle, invoke = _vendor_txn(tmp_path)
    # A /vendor install from before stamps: binaries, no stamp.
    legacy = {n: b"old " + n.encode() for n in MENU_BINARIES.values()}
    for name, data in legacy.items():
        (vendor / name).write_bytes(data)

    def contents() -> dict[str, bytes]:
        return {f.name: f.read_bytes() for f in vendor.iterdir()}

    assert invoke("apply") == 0
    assert (vendor / VENDOR_STAMP_NAME).read_bytes() == analog_stamp_text().encode()
    assert invoke("rollback") == 0  # unverified: back to the stampless legacy state
    assert contents() == legacy
    # The transaction embeds the exact final stamp, so damaged /data metadata
    # cannot make it describe the wrong binaries.
    (bundle / "common" / STAMP_NAME).write_bytes(b"format=1\nset=0\n")
    assert invoke("apply") == 0
    assert (vendor / VENDOR_STAMP_NAME).read_bytes() == analog_stamp_text().encode()
    assert invoke("rollback") == 0
    assert contents() == legacy
    shutil.copyfile(bundled_analog_dir() / STAMP_NAME, bundle / "common" / STAMP_NAME)
    # Interrupted after earlier renames: the rollback trap restores the legacy files.
    assert invoke("apply", break_at=VENDOR_STAMP_NAME) != 0
    assert contents() == legacy
    assert invoke("apply") == 0 and invoke("finish") == 0
    installed = contents()
    assert installed[VENDOR_STAMP_NAME] == analog_stamp_text().encode()
    assert not any(n.startswith(".odji_") for n in installed)
    # Removal takes the stamp with the binaries; a rolled-back removal puts it back.
    assert invoke("apply", remove=True) == 0
    assert not (vendor / VENDOR_STAMP_NAME).exists()
    assert invoke("rollback", remove=True) == 0
    assert contents() == installed
    assert invoke("apply", remove=True) == 0 and invoke("finish", remove=True) == 0
    assert contents() == {}


def test_vendor_transaction_stamp_is_not_executable() -> None:
    script = _menu_transaction(False)
    assert f"chmod 644 .odji_stage_{VENDOR_STAMP_NAME}" in script
    for name in MENU_BINARIES.values():
        assert f"chmod 755 .odji_stage_{name}" in script
    digest = hashlib.sha256((bundled_analog_dir() / STAMP_NAME).read_bytes()).hexdigest()
    assert f'[ "$(sha256sum {VENDOR_STAMP_NAME} | cut -d " " -f1)" = {digest} ] || exit 1' in script


def test_vendor_transaction_for_one_feature_preserves_the_other(tmp_path: Path) -> None:
    vendor, _bundle, invoke = _vendor_txn(tmp_path)
    (vendor / "odji_die_probe").write_bytes(b"existing analog binary")
    assert invoke("apply", components=("digital",)) == 0
    assert (vendor / "odji_die_probe").read_bytes() == b"existing analog binary"
    assert (vendor / "odji_n3_openipc_rx").is_file()
    assert not (vendor / "odji_s2_sdr_daemon").exists()
    stamp = (vendor / VENDOR_STAMP_NAME).read_text(encoding="ascii")
    assert "mod_n3_menu.so=" in stamp and "n3_openipc_rx=" in stamp
    assert "s2_sdr_daemon=" not in stamp


def _change_ctl() -> tuple[Any, list[str]]:
    ctl = AnalogController(StreamConfig())
    commands: list[str] = []

    def shell(cmd: str, *_a: Any, **_k: Any) -> MagicMock:
        commands.append(cmd)
        if "echo IDLE" in cmd:
            return MagicMock(returncode=0, stdout="IDLE\n", stderr="")
        if cmd.startswith(f"sha256sum /vendor/{VENDOR_STAMP_NAME}"):
            return MagicMock(returncode=0, stdout="", stderr="")
        if cmd.startswith("sha256sum /vendor/"):
            lines = [
                f"{hashlib.sha256((bundled_analog_dir() / s).read_bytes()).hexdigest()}  /vendor/{d}"
                for s, d in MENU_FILES.items()
            ]
            return MagicMock(returncode=0, stdout="\n".join(lines) + "\n", stderr="")
        if "echo GONE" in cmd:
            return MagicMock(returncode=0, stdout="GONE\n", stderr="")
        return MagicMock(returncode=0, stdout="", stderr="")

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    ctl.dev.query_status = MagicMock(return_value=MagicMock(battery_percent=80))  # type: ignore[method-assign]
    ctl.dev.find_mapped_pids = MagicMock(return_value=(True, [], ""))  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "restored"))  # type: ignore[method-assign]
    ctl._vendor_is_ro = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl._stop_glasses_clean = MagicMock()  # type: ignore[method-assign]
    ctl._start_single_menu_ui = MagicMock()  # type: ignore[method-assign]
    ctl._menu_phase = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    return ctl, commands


@pytest.mark.parametrize("remove", [False, True])
def test_menu_change_verifies_the_vendor_stamp(remove: bool) -> None:
    ctl, commands = _change_ctl()
    with patch("openn3display.analog.check_device_compatibility", return_value=MagicMock(ok=True)), \
         patch("openn3display.mod_manager.verify_vendor_backups", return_value=(True, "ok")):
        ok, msg = ctl._change_menu(remove)
    assert ok, msg
    marker = "echo GONE" if remove else "sha256sum /vendor/"
    check = next(
        c for c in commands
        if marker in c and f"/vendor/{VENDOR_STAMP_NAME}" in c
    )
    assert f"/vendor/{VENDOR_STAMP_NAME}" in check
    staged = [c for c in commands if c.startswith(f"cat > {analog_mod.MENU_COMMIT_SCRIPT}")]
    assert staged and VENDOR_STAMP_NAME in staged[-1]


def test_menu_change_rolls_back_when_the_stamp_does_not_verify() -> None:
    ctl, commands = _change_ctl()
    original = ctl.dev.shell.side_effect

    def shell(cmd: str, *a: Any, **k: Any) -> MagicMock:
        if cmd.startswith("sha256sum /vendor/"):
            res = original(cmd, *a, **k)
            res.stdout = res.stdout.replace(
                hashlib.sha256((bundled_analog_dir() / STAMP_NAME).read_bytes()).hexdigest(), "0" * 64)
            return res
        return original(cmd, *a, **k)

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    with patch("openn3display.analog.check_device_compatibility", return_value=MagicMock(ok=True)), \
         patch("openn3display.mod_manager.verify_vendor_backups", return_value=(True, "ok")):
        ok, msg = ctl._change_menu(False)
    assert not ok and "SHA-256 verification failed" in msg
    assert [c.args[0] for c in ctl._menu_phase.call_args_list] == ["apply", "rollback"]
    ctl.dev.restore_stock_ui.assert_called()


def test_uninstall_everything_sees_a_leftover_vendor_stamp() -> None:
    ctl = AnalogController(StreamConfig())
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    ctl.dev = MagicMock()
    ctl.dev.check_persistent_root.return_value = (False, "")
    ctl.dev.restore_stock_ui.return_value = (True, "ok")
    ctl.dev.shell.return_value = MagicMock(returncode=0, stdout="ODJI_V=1\n", stderr="")
    ctl.remove_native_menu = MagicMock(return_value=(True, "removed"))  # type: ignore[method-assign]
    ok, _msg = ctl.uninstall_everything()
    probe = ctl.dev.shell.call_args_list[1].args[0]
    assert f"/vendor/{VENDOR_STAMP_NAME}" in probe
    for name in MENU_BINARIES.values():
        if name != "mod_n3_menu.so":
            assert f"/vendor/{name}" in probe
    ctl.remove_native_menu.assert_called_once()
    assert ok


def test_install_native_menu_validates_only_the_binaries_as_elf(ctl: AnalogController) -> None:
    seen: list[str] = []
    with patch("openn3display.elf_validate.validate_executable", side_effect=lambda p: seen.append(Path(p).name)), \
         patch("openn3display.elf_validate.validate_library",
               side_effect=lambda p, **kw: seen.append(Path(p).name)):
        ctl.menu_preflight = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
        ctl._change_menu = MagicMock(return_value=(True, "installed"))  # type: ignore[method-assign]
        ok, msg = ctl.install_native_menu()
    assert ok, msg
    assert sorted(seen) == sorted(MENU_BINARIES)
    assert ctl.inspect().data == "same"
