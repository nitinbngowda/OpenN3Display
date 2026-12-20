# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the N3 launcher's service lifecycle and the native DSP offline."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest


ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _posix_shell() -> str:
    shell = shutil.which("sh")
    if os.name == "nt":
        git_sh = Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/bin/sh.exe"
        if git_sh.exists():
            shell = str(git_sh)
    if not shell:
        pytest.skip("No POSIX shell available")
    return shell


def test_gfsk_lifecycle(tmp_path: Path) -> None:
    shell = _posix_shell()
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    functions = launcher[launcher.index("GFSK_MARK="):launcher.index("\nstop_daemons() {")]
    # Use only the two functions, with no access to device properties.
    script = r"""
set -eu
RUN_DIR=.
bootid=first
state=running
enabled=1
changes=
age=19
boot_age_s() { echo "$age"; }
cat() {
    if [ "$1" = /proc/sys/kernel/random/boot_id ]; then echo "$bootid"
    else command cat "$@"; fi
}
getprop() {
    case "$1" in
        ro.product.device) echo e3t_zv300 ;;
        dji.prop.external_version) echo 01.00.09.00 ;;
        init.svc.dji_gfsk_agent) echo "$state" ;;
        dji.gfsk_agent_service) echo "$enabled" ;;
    esac
}
setprop() {
    [ "$1" = dji.gfsk_agent_service ] || exit 2
    changes="$changes$2"
    enabled=$2
    if [ "$2" = 0 ]; then state=stopped; else state=running; fi
}
""" + functions + r"""
gfsk_pause
age=
gfsk_pause
age=20
N3_KEEP_GFSK=1 gfsk_pause
state=stopped
gfsk_pause
gfsk_restore
[ -z "$changes" ]
state=running
gfsk_pause
[ "$changes" = 0 ]
[ -s "$GFSK_MARK" ]
gfsk_restore
gfsk_restore
[ "$changes" = 01 ]
[ ! -f "$GFSK_MARK" ]
gfsk_pause
bootid=second
gfsk_restore
[ "$changes" = 010 ]
[ ! -f "$GFSK_MARK" ]
"""
    result = subprocess.run([shell, "-s"], input=script.encode(), cwd=tmp_path, timeout=15)
    if os.name == "nt" and result.returncode == 0xC0000142:
        pytest.skip("Git Bash runtime could not initialize in this Windows environment")
    result.check_returncode()


def test_bg_services_lifecycle(tmp_path: Path) -> None:
    shell = _posix_shell()
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    functions = launcher[launcher.index("PERF_MARK="):launcher.index("\n# Only sessions that actually paused")]
    script = r"""
set -eu
RUN_DIR=.
bootid=first
perf_state=running
media_state=running
media_prop=1
changes=
cat() {
    if [ "$1" = /proc/sys/kernel/random/boot_id ]; then echo "$bootid"
    else command cat "$@"; fi
}
getprop() {
    case "$1" in
        ro.product.device) echo e3t_zv300 ;;
        dji.prop.external_version) echo 01.00.09.00 ;;
        init.svc.sys_perf_log) echo "$perf_state" ;;
        init.svc.dji_media_server) echo "$media_state" ;;
        dji.media_server) echo "$media_prop" ;;
    esac
}
setprop() {
    case "$1:$2" in
        ctl.stop:sys_perf_log) perf_state=stopped; changes="${changes}P-" ;;
        ctl.start:sys_perf_log) perf_state=running; changes="${changes}P+" ;;
        dji.media_server:0) media_prop=0; media_state=stopped; changes="${changes}M-" ;;
        dji.media_server:1) media_prop=1; media_state=running; changes="${changes}M+" ;;
        *) exit 2 ;;
    esac
}
""" + functions + r"""
N3_KEEP_MEDIA=1 bg_services_pause
bg_services_restore
[ -z "$changes" ]
# sys_perf_log is never touched: all four kernel panics on record came less than
# half a second after it was started again (goggles, 2026-12-16).
bg_services_pause
[ "$changes" = "M-" ]
[ ! -e "$PERF_MARK" ] && [ -s "$MEDIA_MARK" ]
bg_services_restore
bg_services_restore
[ "$changes" = "M-M+" ]
[ ! -f "$MEDIA_MARK" ]
bg_services_pause
bootid=second
bg_services_restore
[ "$changes" = "M-M+M-" ]
[ ! -f "$MEDIA_MARK" ]
"""
    result = subprocess.run([shell, "-s"], input=script.encode(), cwd=tmp_path, timeout=15)
    if os.name == "nt" and result.returncode == 0xC0000142:
        pytest.skip("Git Bash runtime could not initialize in this Windows environment")
    result.check_returncode()


def test_generated_analog_boot_hook_claims_each_boot_once(tmp_path: Path) -> None:
    from openn3display.bundle import BOOT_HOOK_TEXT

    shell = _posix_shell()
    hook = BOOT_HOOK_TEXT
    assert "n3_menu_supervisor.sh </dev/null" in hook
    hook = (
        hook.replace("/data/local/tmp", "./tmp")
        .replace("/data/dji", "./dji")
        .replace("/vendor/", "./vendor/")
    )
    (tmp_path / "on_boot.sh").write_bytes((hook + "\n").encode())
    script = r"""
set -eu
mkdir -p dji/analog tmp/odji
touch dji/analog/die_probe
echo running > tmp/odji/menu_supervisor.pid
cat() {
    if [ "$1" = /proc/sys/kernel/random/boot_id ]; then echo "$BOOT_ID_MOCK"
    else command cat "$@"; fi
}
cp() { echo copy >> copies; command cp "$@"; }
for BOOT_ID_MOCK in a1 b2 c3; do
    echo stale > tmp/odji/menu_supervisor.pid
    (. ./on_boot.sh) &
    one=$!
    (. ./on_boot.sh) &
    two=$!
    wait "$one"
    wait "$two"
    [ ! -e tmp/odji/menu_supervisor.pid ]
    echo running > tmp/odji/menu_supervisor.pid
    (. ./on_boot.sh)
    [ "$(cat tmp/odji/menu_supervisor.pid)" = running ]
done
[ "$(wc -l < copies)" -eq 3 ]
"""
    result = subprocess.run([shell, "-s"], input=script.encode(), cwd=tmp_path, timeout=15)
    if os.name == "nt" and result.returncode == 0xC0000142:
        pytest.skip("Git Bash runtime could not initialize in this Windows environment")
    result.check_returncode()


def test_persist_script_and_menu_constructor_locking() -> None:
    from openn3display.device import PERSIST_SCRIPT
    from openn3display.elf_validate import validate_bytes

    assert "persist_boot_${BOOT_ID}.done" in PERSIST_SCRIPT
    src = (ROOT / "mod_n3_menu.c").read_text(encoding="utf-8")
    for forbidden in ("fopen(", "fscanf(", "fprintf("):
        assert forbidden not in src
    assert "flock(fd, LOCK_EX)" in src
    report = validate_bytes((ROOT.parent / "prebuilt" / "analog" / "mod_n3_menu.so").read_bytes(), require_entry=True)
    assert report.entry_found is True


def test_analog_scripts_match() -> None:
    for script in ROOT.glob("*.sh"):
        data = script.read_bytes()
        assert b"\r" not in data
        assert (ROOT.parent / "prebuilt" / "analog" / script.name).read_bytes() == data


@pytest.mark.parametrize("suite", ["cvbs", "cvbs_quality", "gain", "agc", "dcf", "lk_load", "scale_yuv", "dvr_mjpeg", "n3_media", "n3_dvr", "ring_snap", "s2_rate", "gain_map", "scan_slot", "overlay_yuv", "video0_rx", "lat_stats", "bw5_v2"])
def test_native_replay(tmp_path: Path, suite: str) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    sdr = ROOT / "sdr"
    sources = [sdr / "test_n3_fast_gain.c"]
    if suite == "cvbs":
        sources = [sdr / "cvbs" / f"{name}.c" for name in
                   ("test_cvbs", "cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")]
    elif suite == "cvbs_quality":  # default output byte-identical to main (golden hashes); weak_adapt / chroma_smooth
        sources = [sdr / "cvbs" / f"{name}.c" for name in
                   ("test_cvbs_quality", "cvbs", "cvbs_sync", "cvbs_line", "cvbs_field", "cvbs_yuv")]
    elif suite == "lk_load":
        sources = [ROOT / "test_n3_lk_load.c"]
    elif suite == "agc":
        sources = [sdr / "test_n3_agc_step.c"]
    elif suite == "dcf":
        sources = [sdr / "test_s2_dcf.c"]
    elif suite == "scale_yuv":
        sources = [ROOT / "test_n3_scale_yuv.c"]
    elif suite == "dvr_mjpeg":
        sources = [sdr / "test_dvr_mjpeg.c"]
    elif suite == "n3_media":
        sources = [ROOT / "test_n3_media.c"]
    elif suite == "n3_dvr":  # recorder/guard state machine of n3_dvr.h (also tests/test_wave3_dvr.py)
        sources = [ROOT / "test_n3_dvr.c"]
    elif suite == "ring_snap":
        sources = [ROOT / "test_ring_snap.c"]
    elif suite == "s2_rate":
        sources = [sdr / "test_s2_rate.c"]
    elif suite == "gain_map":
        sources = [sdr / "test_n3_gain_map.c"]
    elif suite == "scan_slot":
        sources = [sdr / "test_n3_scan_slot.c"]
    elif suite == "overlay_yuv":
        sources = [ROOT / "test_n3_overlay_yuv.c"]
    elif suite == "video0_rx":
        sources = [ROOT.parent / "video0-rx" / "test_video0_rx.c"]
    elif suite == "lat_stats":  # lat_us= percentiles and the exp_disp_latest queue rule of the renderer
        sources = [ROOT / "test_n3_lat_stats.c"]
    elif suite == "bw5_v2":  # opt-in 20 MHz read-loop rules of s2_ap_hook.c (s2_bw5_v2.h)
        sources = [ROOT / "test_bw5_v2.c"]
    exe = tmp_path / f"test_{suite}.exe"
    # CI sets N3_TEST_CFLAGS (e.g. ASan/UBSan) on top of the default -O3.
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    shim = ["-I", ROOT / "test_shim"] if suite == "n3_dvr" else []  # <sys/file.h> for MinGW
    subprocess.run([compiler, "-O3", *extra, *shim, "-I", ROOT.parent / "pc-display" / "include", *sources, "-lm", "-o", exe], check=True, timeout=90)
    # ASan + UBSan instrumentation (N3_TEST_CFLAGS) adds ~3-4x overhead to the
    # full CVBS synthetic replay suite (~29s native -> ~100-120s instrumented).
    subprocess.run([exe], cwd=tmp_path, check=True, timeout=300 if extra else 120)


def test_guard_requires_matching_ack_and_releases(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    functions = launcher[launcher.index('LEASE="'):launcher.index('\nwait_glasses_stopped() {')]
    prepare = functions[functions.index("prepare_live() {"):functions.index("\nstream_healthy() {")]
    attach = functions[functions.index("guarded_attach() {"):]
    # The radio is reset with the UI stopped. The UI and guard come back only
    # once the stream is healthy, so no reset is ever needed under a live UI.
    assert (prepare.index("gfsk_pause") < prepare.index("wait_glasses_stopped || return 1")
            < prepare.index("ensure_sparrow2_hook"))
    assert "guard_enter" not in prepare and "glasses_up_menu" not in prepare
    assert attach.index("session_live") < attach.index("glasses_up_menu") < attach.index("guard_enter 100")
    for name in ("start)", "start-menu)"):
        body = launcher[launcher.index("    " + name + "\n"):]
        # The renderer starts as in a legacy session; the UI attaches beside it.
        # set-mode goes out once the daemon is ready (no fixed 0.8 s sleep).
        assert (body.index("start_daemon_and_tune") < body.index("attach_guard_async")
                < body.index("start_lock_release") < body.index("$DISP_BIN"))
    attach_async = launcher[launcher.index("attach_guard_async() {"):]
    # The unbounded health wait runs before the lock, so a stop is never delayed.
    assert (attach_async.index("stream_healthy 4 0") < attach_async.index("flock -x 9")
            < attach_async.index("guarded_attach") < attach_async.index('9< "$RUN_DIR"'))
    dvr = (ROOT / "n3_dvr.h").read_text(encoding="utf-8")
    alive = dvr[dvr.index("static int guard_alive(void) {"):]
    alive = alive[:alive.index("\n}\n")]
    # Guarded only after the lease/ack handshake, never from the environment.
    assert "N3_GUARDED" not in dvr
    assert alive.index("guard_matched()") < alive.index("utimensat")
    functions = functions.replace("/vendor/mod_n3_menu.so", "./mod.so")
    script = r"""
set -eu
RUN_DIR=.
getprop() {
    case "$1" in
        ro.product.device) echo e3t_zv300 ;;
        dji.prop.external_version) echo 01.00.09.00 ;;
    esac
}
grep() { echo 1; }
cat() { echo boot; }
sleep() {
    if [ ! -f "$LEASE" ]; then rm -f "$ACK"
    elif [ "$live" = 1 ]; then cp "$LEASE" "$ACK"
    else echo stale > "$ACK"; fi
}
""" + functions + r"""
live=0
if guard_enter; then exit 2; fi
touch mod.so
if guard_enter; then exit 3; fi
[ ! -e "$LEASE" ]
live=1
N3_NO_GUARD=1
if guard_enter; then exit 6; fi
N3_NO_GUARD=0
touch no_guard
if guard_enter; then exit 7; fi
rm no_guard
[ ! -e "$LEASE" ]
guard_enter
[ "$N3_GUARDED" = 1 ]
cmp "$ACK" "$LEASE"
guard_leave
[ ! -e "$LEASE" ] && [ ! -e "$ACK" ] && [ -z "${N3_GUARDED:-}" ]
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)


def test_menu_transaction_reverts_partial_and_failed_verification(tmp_path: Path) -> None:
    from openn3display.analog import MENU_FILES, _menu_transaction, bundled_analog_dir

    vendor = tmp_path / "vendor"
    bundle = tmp_path / "bundle"
    vendor.mkdir()
    for component in ("common", "analog", "digital"):
        (bundle / component).mkdir(parents=True)
    original = {"mod_n3_menu.so": b"old", "odji_die_probe": b"old probe", "unrelated": b"keep"}
    for name, data in original.items():
        (vendor / name).write_bytes(data)
    from openn3display import bundle as _bundle
    for src in (*MENU_FILES, _bundle.STAMP_NAME):
        component = "common" if src in ("mod_n3_menu.so", _bundle.STAMP_NAME) else _bundle.vendor_source_component(src)
        shutil.copyfile(bundled_analog_dir() / src, bundle / component / src)

    def invoke(phase, remove=False, interrupt=False):
        script = (
            _menu_transaction(remove)
            .replace("cd /vendor", "cd vendor")
            .replace("/data/dji/common", "../bundle/common")
            .replace("/data/dji/analog", "../bundle/analog")
            .replace("/data/dji/digital", "../bundle/digital")
        )
        if interrupt:
            script = script.replace('    mv ".odji_stage_$name"', '    [ "$name" != odji_s2_sdr_daemon ] || exit 1\n    mv ".odji_stage_$name"')
        return subprocess.run([_posix_shell(), "-s", "--", phase], input=script.encode(), cwd=tmp_path, timeout=30).returncode

    def contents():
        return {f.name: f.read_bytes() for f in vendor.iterdir()}

    assert invoke("apply", interrupt=True)
    assert contents() == original
    (bundle / "analog" / "die_probe").write_bytes(b"damaged")
    assert invoke("apply")
    assert contents() == original
    shutil.copyfile(bundled_analog_dir() / "die_probe", bundle / "analog" / "die_probe")
    assert not invoke("apply")
    assert invoke("apply")  # Never overwrite a rollback in progress.
    assert not invoke("rollback")
    assert contents() == original
    assert not invoke("apply")
    assert not invoke("finish")
    installed = contents()
    expected = {"unrelated": b"keep"}
    for src, dst in MENU_FILES.items():
        if src == _bundle.STAMP_NAME:
            component = "common"
        else:
            component = _bundle.vendor_source_component(src)
        expected[dst] = (bundle / component / src).read_bytes()
    assert installed == expected
    assert not invoke("apply", remove=True)
    assert not invoke("rollback", remove=True)
    assert contents() == installed
    assert not invoke("apply", remove=True)
    assert not invoke("finish", remove=True)
    assert contents() == {"unrelated": b"keep"}


def test_recovery_serializes_and_checks_rf(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    functions = launcher[launcher.index("do_recover() {"):launcher.index('\ncmd="$1"')]
    functions = functions.replace('/system/bin/sh "$ANALOG_HOME/s2_rf_switch.sh"', 'switch_rf')
    # The second (watcher) stop must recheck under the lock. A successful
    # reset with a still-responsive Analog image must fail even with UI up.
    script = r"""
set -eu
RUN_DIR=.
GFSK_MARK=gfsk.saved
MEDIA_MARK=media.saved
PERF_MARK=perf.saved
USB3_CTL=mock
rf=1
stuck=0
reverts=0
released=0
locked=0
ui=up
ui_stoppable=1
flock() { if [ "$1" = -x ]; then locked=1; else locked=0; fi; }
daemon_running() { return 1; }
stop_daemons() { [ "$locked" = 1 ] || exit 2; }
wait_rf_switch_lock() { :; }
hook_live() { [ "$rf" = 1 ]; }
guard_leave() { :; }
wait_glasses_stopped() { [ "$ui_stoppable" = 1 ] || return 1; ui=down; }
switch_rf() {
    [ "$1" = revert ] || exit 3
    [ "$ui" = down ] || exit 9
    reverts=$((reverts+1))
    rf=$stuck
}
gfsk_restore() { rm -f "$GFSK_MARK"; }
bg_services_restore() { rm -f "$MEDIA_MARK" "$PERF_MARK"; }
restore_glasses_ui() { released=$((released+1)); }
getprop() { echo running; }
grep() { echo 1; }
""" + functions + r"""
touch "$GFSK_MARK" "$PERF_MARK" "$MEDIA_MARK"
do_stop
do_stop
[ "$reverts" = 1 ] && [ "$released" = 2 ] && [ "$locked" = 0 ] || exit 4
stuck=1
rf=1
if do_stop; then exit 5; fi
[ "$released" = 3 ] && [ "$locked" = 0 ] && [ ! -e "$GFSK_MARK" ] || exit 6
# A UI that will not stop blocks the revert but still restores services.
stuck=0
rf=1
ui=up
ui_stoppable=0
before=$reverts
touch "$GFSK_MARK" "$PERF_MARK" "$MEDIA_MARK"
if do_stop; then exit 7; fi
[ "$reverts" = "$before" ] && [ ! -e "$GFSK_MARK" ] && [ ! -e "$PERF_MARK" ] && [ ! -e "$MEDIA_MARK" ]
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)


def test_rf_switch_refuses_reset_while_ui_bound(tmp_path: Path) -> None:
    rf = (ROOT / "s2_rf_switch.sh").read_text(encoding="utf-8")
    revert = rf[rf.index("cmd_revert() {"):rf.index("fail_and_revert() {")]
    assert revert.index("refuse_if_ui_bound revert") < revert.index("pulse_gpio0_reset")
    setup = rf[rf.index("cmd_setup() {"):]
    # The no-reset fast path stays allowed; everything after it is refused.
    assert setup.index("ALREADY ACTIVE") < setup.index("refuse_if_ui_bound setup") < setup.index("gpio0")
    functions = rf[rf.index("ui_bound() {"):rf.index("cmd_revert() {")]
    script = r"""
set -eu
log_msg() { echo "$1" >> log.txt; }
grep() { echo "$sockets"; }
""" + functions + r"""
sockets=1
refuse_if_ui_bound revert
command grep -q "REFUSED revert" log.txt
sockets=0
if refuse_if_ui_bound setup; then exit 2; fi
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)


def test_daemon_leaves_guard_lease_alone_and_checks_ui() -> None:
    src = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8")
    assert "PATH_ANALOG_ON" not in src
    assert 'ODJI_DIR "/analog-on"' not in src.replace('/* ODJI_DIR "/analog-on"', "")
    body = src[src.index("static int run_rf_switch(const char *action)"):]
    body = body[:body.index("\n}\n")]
    assert body.index("ui_bound()") < body.index("SYS_clone")
    assert '"/disp_stop"' in body


def test_supervisor_launches_dji_glasses_exactly_once(tmp_path: Path) -> None:
    sup = (ROOT / "n3_menu_supervisor.sh").read_text(encoding="utf-8")
    functions = sup[sup.index("claim_once() {"):sup.index("pid_is_menu_sup() {")]
    assert "launch_glasses_with_menu\n" not in sup.split("pid_is_menu_sup() {")[1].replace(
        "launch_glasses_with_menu_once", "")
    script = r"""
set -eu
RUN_DIR=.
LAUNCH_LOCK=./glasses_launch.lock
launches=0
bound=0
log() { :; }
sleep() { :; }
cat() { echo bootA; }
date() { echo 1000; }
grep() { echo "$bound"; }
noted=0
note_glasses_bound() { noted=$((noted+1)); }
launch_glasses_with_menu() { launches=$((launches+1)); bound=1; }
""" + functions + r"""
claim_once once "x"
if claim_once once "y"; then exit 2; fi
# A launch already in progress (fresh lock, same boot) is skipped.
echo "bootA 995" > "$LAUNCH_LOCK"
launch_glasses_with_menu_once
[ "$launches" = 0 ]
# A lock from another boot is stale: launch once and release the lock.
echo "bootZ 1" > "$LAUNCH_LOCK"
launch_glasses_with_menu_once
[ "$launches" = 1 ] && [ ! -e "$LAUNCH_LOCK" ]
# The bind time is recorded for the 15 s settle before the next stop.
[ "$noted" = 1 ]
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)
    # Replaced helpers and supervisors retire themselves (su cannot signal them).
    assert sup.count('!= "$$" ]') >= 2


def test_cleanup_stale_drops_other_boot_markers(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    block = launcher[launcher.index("    cleanup-stale)\n") + len("    cleanup-stale)\n"):]
    block = block[:block.index("        ;;")]
    script = r"""
set -eu
RUN_DIR=.
GFSK_MARK=gfsk.saved
PERF_MARK=sys_perf_log.saved
MEDIA_MARK=media_server.saved
LEASE=analog-on
ACK=analog-ack
LAUNCH_LOCK=glasses_launch.lock
MENU_SESSION=menu_session
cat() {
    if [ "$1" = /proc/sys/kernel/random/boot_id ]; then echo now; else command cat "$@"; fi
}
echo old:1 > "$GFSK_MARK"
echo old:2 > "$PERF_MARK"
echo now:3 > "$MEDIA_MARK"
echo old:4 > "$LEASE"
echo old:7 > "$MENU_SESSION"
echo "old 5" > "$LAUNCH_LOCK"
echo "now 6" > menu_helper.lock
""" + block.replace("exit 1", "exit 3") + r"""
[ ! -e "$GFSK_MARK" ] && [ ! -e "$PERF_MARK" ] && [ ! -e "$LEASE" ] && [ ! -e "$LAUNCH_LOCK" ]
[ ! -e "$MENU_SESSION" ]
[ -e "$MEDIA_MARK" ] && [ -e menu_helper.lock ]
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)
    sup = (ROOT / "n3_menu_supervisor.sh").read_text(encoding="utf-8")
    assert sup.index("cleanup-stale") < sup.index("# Main trigger watch loop")


def test_prepare_live_resets_radio_only_with_ui_stopped(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    prepare = launcher[launcher.index("prepare_live() {"):]
    prepare = prepare[:prepare.index("\n}\n") + 3]
    script = r"""
set -eu
RUN_DIR=.
LEASE=analog-on
ACK=analog-ack
ui=up
hooked=0
events=
note() { events="$events $1"; }
stop_daemons() { :; }
guard_leave() { :; }
gfsk_restore() { :; }
bg_services_restore() { :; }
gfsk_pause() { :; }
boost_cpu_dvfs() { :; }
step() { :; }
bg_services_pause() { :; }
services_repause() { note repause; }
getprop() {
    case "$1" in
        init.svc.dji_gfsk_agent) echo stopped ;;
        dji.gfsk_agent_service) echo 0 ;;
    esac
}
guard_eligible() { return 0; }
hook_live() { [ "$hooked" = 1 ]; }
wait_glasses_stopped() { ui=down; note stop; }
ensure_sparrow2_hook() { [ "$ui" = down ] || exit 9; hooked=1; note reset; }
glasses_up_menu() { ui=up; note up; }
guard_enter() { [ "$ui" = up ] || exit 8; echo t > "$LEASE"; cp "$LEASE" "$ACK"; N3_GUARDED=1; note guard; }
grep() { [ "$ui" = up ] && echo 1 || echo 0; }
""" + prepare + r"""
prepare_live
[ "$events" = " stop reset repause" ] && [ "$ui" = down ] && [ "$GUARD_WANTED" = 1 ] || { echo "$events"; exit 2; }
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=10)


def test_guarded_attach_waits_for_a_healthy_stream(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    functions = launcher[launcher.index("stream_healthy() {"):launcher.index("\nwait_glasses_stopped() {")]
    script = r"""
set -eu
RUN_DIR=.
LEASE=analog-on
ACK=analog-ack
frames=0
step=5
ui=down
events=
daemon=1
disp=1
note() { events="$events $1"; }
daemon_running() { [ "$daemon" = 1 ]; }
disp_running() { [ "$disp" = 1 ]; }
sleep() {
    frames=$((frames + step))
    printf 'link=1\nframes=%s\n' "$frames" > analog.status
    [ "$ui" = down ] || note live
}
glasses_up_menu() { [ "$ui" = down ] || exit 9; ui=up; note up; }
guard_enter() { echo t > "$LEASE"; cp "$LEASE" "$ACK"; note guard; }
guard_leave() { rm -f "$LEASE" "$ACK"; note leave; }
services_repause() { :; }
wait_glasses_stopped() { ui=down; note stop; }
""" + functions + r"""
# Not wanted: nothing happens.
GUARD_WANTED=0
guarded_attach
[ -z "$events" ] || exit 2
# Healthy within four advancing samples; no limit (0) keeps waiting.
GUARD_WANTED=1
stream_healthy 4 0
[ "$frames" -ge 20 ] || exit 3
guarded_attach
[ "$events" = " up guard" ] || { echo "$events"; exit 3; }
# A radio reset in progress restarts the count; a stalled stream times out.
ui=down; events=; rm -f "$LEASE" "$ACK"
mkdir rf-switch.lock
if stream_healthy 4 6; then exit 4; fi
rmdir rf-switch.lock
step=0
if stream_healthy 4 6; then exit 5; fi
# The renderer exited: even an unlimited wait ends, and the UI is not touched.
step=5; disp=0; events=
if stream_healthy 4 0; then exit 6; fi
guarded_attach
[ -z "$events" ] || { echo "$events"; exit 7; }
# The UI start failed while the session lives: fall back to the stopped UI.
disp=1
glasses_up_menu() { note upfail; return 1; }
guarded_attach
[ "$events" = " upfail leave stop" ] && [ "$ui" = down ] || { echo "$events"; exit 8; }
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=60)


def test_renderer_is_tracked_by_pid(tmp_path: Path) -> None:
    launcher = (ROOT / "n3_analog_launcher.sh").read_text(encoding="utf-8")
    # Menu sessions run /vendor/odji_n3_analog_disp: never rely on the name alone.
    helpers = launcher[launcher.index('DISP_PID="'):launcher.index("\nboost_cpu_dvfs() {")]
    rest = launcher.replace(helpers, "")
    assert "pgrep -x n3_analog_disp" not in rest and "pkill -x n3_analog_disp" not in rest
    for name in ("start)", "start-menu)"):
        body = launcher[launcher.index("    " + name + "\n"):]
        body = body[:body.index("\n        ;;")]
        assert body.count('> "$DISP_PID"') + body.count('"$DISP_PID" \\') >= 1
    script = r"""
set -u
RUN_DIR=.
pgrep() { return 1; }
pkill() { return 1; }
""" + helpers + r"""
if disp_running; then exit 2; fi
sleep 30 &
echo "$!" > "$DISP_PID"
disp_running || exit 3
disp_kill
wait "$(cat "$DISP_PID")" 2>/dev/null || true
if disp_running; then exit 4; fi
"""
    subprocess.run([_posix_shell(), "-s"], input=script.encode(), cwd=tmp_path, check=True, timeout=30)


def test_renderer_reopens_ui_input_devices() -> None:
    src = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8")
    poll = src[src.index("static void input_poll(input_ctl_t *ic)"):src.index("int main(int argc, char **argv)")]
    # event1..3 are uinput devices that dji_glasses recreates on every start:
    # reopen them when the guard attaches, retry missing ones, drop removed ones.
    assert poll.index("guard_on && !guard_inputs") < poll.index("input_open_missing(ic, 1)")
    assert "errno == ENODEV" in poll and "ic->fds[i] = -1" in poll
    init = src[src.index("static void input_init("):src.index("static void save_analog_conf(")]
    assert "input_open_missing(ic, 0)" in init
