# SPDX-License-Identifier: GPL-3.0-or-later
"""Recording with DJI's own recorder, which every recording starts with: what the scripts, the menu library and the PC do for it.

The recorder is a part of dji_media_server, which every other session pauses. A recording goes on without
the process that started it, so djirec.active marks it from the start until the recorder is idle again.
The shell functions run in a real POSIX shell with stubs; the refusal in n3_guard.h runs as host C.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

from openn3display.bundle import BOOT_HOOK_TEXT
from test_dvr_needs_sd_card import CARD, _run
from test_wave4_lifecycle import ROOT, _func, _read, _run_sh

LAUNCHER = "n3_analog_launcher.sh"
BOOT = "11111111-2222-3333-4444-555555555555"
MENU, HELPER, SU = "u:r:start_dji_system:s0", "u:r:dji_services:s0", "u:r:su:s0"
STUBS = """set -u
RUN_DIR=.; ANALOG_HOME=.; DISP_BIN=./disp; MEDIA_MARK=./media_server.saved
sleep() { echo "sleep $1" >> ./naps; }
flock() { [ ! -e ./lock_held ]; }
pidof() { cat ./pid 2>/dev/null; }
getprop() {
    case "$1" in
        ro.product.device) echo e3t_zv300 ;;
        dji.prop.external_version) echo 01.00.09.00 ;;
        init.svc.dji_media_server) cat ./state ;;
        dji.media_server) cat ./prop ;;
    esac
}
setprop() {
    echo "$1=$2" >> ./props
    [ "$1" = dji.media_server ] || return 0
    echo "$2" > ./prop
    if [ "$2" = 0 ]; then echo stopped > ./state; else echo running > ./state; fi
}
"""


def _funcs(*names: str) -> str:
    src = _read(LAUNCHER)
    out = []
    for name in names:
        # media_watch opens the lock with its closing brace.
        text = src[src.index(f"{name}() {{"):]
        out.append(text[:text.index("\n}") + 2] + "\n" if "\n}" in text and not text.split("\n", 1)[0].endswith("}")
                   else text.split("\n", 1)[0] + "\n")
    return ("".join(out).replace("/proc/sys/kernel/random/boot_id", "./boot_id").replace("/proc/$MEDIA_PID", "./proc/$MEDIA_PID"))


MEDIA = ("media_pause", "disp_has_djirec", "media_wanted", "bg_services_pause", "media_kept_alive", "media_watch",
         "wait_renderer")


def _goggles(tmp: Path, *, renderer: bytes = b"\x7fELF\0/data/local/tmp/odji/djirec.active\0") -> None:
    (tmp / "boot_id").write_bytes(BOOT.encode() + b"\n")
    (tmp / "analog.conf").write_bytes(b"conf_v=4\naspect169=1\nosd=1\n")
    (tmp / "disp").write_bytes(renderer)
    (tmp / "state").write_bytes(b"running\n")
    (tmp / "prop").write_bytes(b"1\n")
    (tmp / "pid").write_bytes(b"915\n")
    (tmp / "proc" / "915").mkdir(parents=True)


def _session(tmp: Path, body: str, *, ctx: str = MENU, cmd: str = "start-menu", env: str = "") -> tuple[str, str]:
    res = _run_sh(STUBS + f"CUR_CTX={ctx}; cmd={cmd}; {env}\nMEDIA_KEPT=0; MEDIA_PID=\n" + _funcs(*MEDIA) + body, tmp)
    assert res.returncode == 0, res.stderr.decode()
    return res.stdout.decode(), res.stderr.decode()


def _paused(tmp: Path) -> bool:
    kept = not (tmp / "props").exists()
    assert kept != (tmp / "media_server.saved").exists()
    return not kept


@pytest.mark.parametrize("ctx", [MENU, HELPER])
def test_service_stays_on_for_djis_recorder(tmp_path: Path, ctx: str) -> None:
    _goggles(tmp_path)
    out, _ = _session(tmp_path, 'bg_services_pause\necho "KEPT=$MEDIA_KEPT"\n', ctx=ctx)
    assert not _paused(tmp_path) and "KEPT=1" in out and "pid 915" in out


@pytest.mark.parametrize("conf", [None, b"", b"conf_v=4\n", b"conf_v=4\ndvr_mode=0\n", b"conf_v=4\ndvr_mode=1\n",
                                  b"conf_v=4\ndvr_mode=2\n", b"conf_v=4\ndvr_mode=3\n",
                                  b"conf_v=4\nrec_mode=1\n", b"conf_v=4\nrec_mode=2\n"])
def test_no_saved_choice_switches_djis_recorder_off(tmp_path: Path, conf: bytes | None) -> None:
    """The recorder cannot be picked any more; what an earlier version saved does not count."""
    _goggles(tmp_path)
    (tmp_path / "analog.conf").unlink()
    if conf is not None:
        (tmp_path / "analog.conf").write_bytes(conf)
    _session(tmp_path, "bg_services_pause\n")
    assert not _paused(tmp_path)
    for name in ("mod_n3_menu.c", "n3_menu.h", "n3_ui_draw.h", "n3_dvr.h", "n3_analog_launcher.sh"):
        assert "rec_mode" not in _read(name) and "SET_FORMAT" not in _read(name), name


@pytest.mark.parametrize("case", ["su", "pc_start", "opt_out", "old_renderer"])
def test_service_is_paused_when_the_recorder_cannot_be_used(tmp_path: Path, case: str) -> None:
    _goggles(tmp_path, renderer=b"\x7fELF\0--avc\0" if case == "old_renderer" else b"djirec.active\0")
    if case == "opt_out":
        (tmp_path / "no_dji_rec").touch()
    _session(tmp_path, "bg_services_pause\n", ctx=SU if case == "su" else MENU,
             cmd="start" if case == "pc_start" else "start-menu")
    assert _paused(tmp_path)


def test_bench_switch_still_keeps_it_on(tmp_path: Path) -> None:
    _goggles(tmp_path)
    _session(tmp_path, "bg_services_pause\n", env="N3_KEEP_MEDIA=1", ctx=SU, cmd="start")
    assert not _paused(tmp_path)


@pytest.mark.parametrize("case", ["alive", "gone", "restarted", "restarting", "no_pid_alive", "no_pid_gone", "locked"])
def test_kept_service_that_ended_stays_paused(tmp_path: Path, case: str) -> None:
    # init starts a crashed service again at once: "running" with another pid.
    _goggles(tmp_path)
    if case.startswith("no_pid"):
        (tmp_path / "pid").unlink()
    change = {"alive": "", "no_pid_alive": "", "gone": "rmdir ./proc/915; echo stopped > ./state",
              "restarted": "rmdir ./proc/915; mkdir ./proc/2001", "restarting": "rmdir ./proc/915; echo restarting > ./state",
              "no_pid_gone": "echo restarting > ./state", "locked": "rmdir ./proc/915; : > ./lock_held"}[case]
    out, err = _session(tmp_path, f'bg_services_pause\nmedia_watch\n{change}\nmedia_watch\nmedia_watch\necho "KEPT=$MEDIA_KEPT"\n')
    alive = case in ("alive", "no_pid_alive", "locked")   # locked: looked at again at the next turn
    assert _paused(tmp_path) != alive and f"KEPT={int(alive)}" in out
    if not alive:
        assert (tmp_path / "props").read_text().split() == ["dji.media_server=0"]   # once, by its normal mark
        assert (tmp_path / "media_server.saved").read_text().startswith(BOOT + ":")
        assert err.count("ended during Analog") == 1 and "ERROR" not in err


def test_menu_session_watches_the_service_while_it_waits(tmp_path: Path) -> None:
    _goggles(tmp_path)
    out, _ = _session(tmp_path, r"""
bg_services_pause
alive=3
kill() { [ "$1" = -0 ] && [ "$alive" -gt 0 ] || return 1; alive=$((alive - 1)); [ "$alive" != 1 ] || rmdir ./proc/915; }
wait() { echo "WAIT $1"; }
wait_renderer 77
MEDIA_KEPT=0; alive=9; wait_renderer 78
echo "alive=$alive"
""")
    # A session without the kept service waits as before: no loop, no delay.
    assert out.index("WAIT 77") < out.index("WAIT 78") and "alive=9" in out and _paused(tmp_path)
    assert (tmp_path / "naps").read_text().split("\n").count("sleep 0.2") == 2


def test_only_the_menu_start_waits_with_the_watch() -> None:
    src = _read(LAUNCHER)
    menu = src[src.index("    start-menu)\n        # Foreground"):]
    menu = menu[:menu.index("        ;;")]
    assert 'wait_renderer "$!"' in menu and src.count("wait_renderer") == 2


# ------------------------------------------------------------------ a recording that is left over


def _stop(tmp: Path, *, ctx: str = MENU, mark: str | None = BOOT, works: bool = True, worker_ticks: int = 0) -> tuple[str, str]:
    """stop_daemons with a renderer whose --djirec-stop takes the mark away, or not."""
    if mark:
        (tmp / "djirec.active").write_bytes(f"{mark}\n/mnt/media_rw/sdcard0/DCIM/100MEDIA/DJI_0063.MOV\n".encode())
    (tmp / "disp").write_bytes(b"#!/bin/sh\n# djirec.active\necho \"$*\" >> ./disp_calls\n"
                              + (b"rm -f ./djirec.active\n" if works else b""))
    (tmp / "disp").chmod(0o755)
    funcs = _funcs("disp_has_djirec", "djirec_stop", "stop_daemons")
    res = _run_sh(STUBS + f"""CUR_CTX={ctx}; DISP_PID=./disp.pid; ticks={worker_ticks}
pgrep() {{ [ "$ticks" -gt 0 ] || return 1; ticks=$((ticks - 1)); }}
pkill() {{ echo "pkill $*" >> ./pkills; }}
restore_cpu_dvfs() {{ :; }}
disp_kill() {{ echo "renderer $(ls disp_stop)" >> ./pkills; }}
disp_running() {{ return 1; }}
daemon_running() {{ return 1; }}
""" + funcs + "stop_daemons\necho RC=$?\n", tmp)
    assert res.returncode == 0 and b"RC=0" in res.stdout, res.stderr.decode()
    calls = (tmp / "disp_calls").read_text() if (tmp / "disp_calls").exists() else ""
    return calls, res.stderr.decode()


def test_left_over_recording_is_stopped_at_the_end(tmp_path: Path) -> None:
    _goggles(tmp_path)
    assert _stop(tmp_path) == ("--djirec-stop\n", "")
    assert not (tmp_path / "djirec.active").exists()


def test_no_mark_no_call_and_the_old_wait(tmp_path: Path) -> None:
    _goggles(tmp_path)
    assert _stop(tmp_path, mark=None, worker_ticks=99) == ("", "")
    assert (tmp_path / "naps").read_text().split("\n").count("sleep 0.1") == 30


def test_worker_gets_6_s_to_close_djis_clip(tmp_path: Path) -> None:
    _goggles(tmp_path)
    assert _stop(tmp_path, worker_ticks=99)[0] == "--djirec-stop\n"
    assert (tmp_path / "naps").read_text().split("\n").count("sleep 0.1") == 60
    # The live feed first, then the renderer: it would start its own recorder for the killed one.
    assert (tmp_path / "pkills").read_text().split("\n")[:3] == ["pkill -x n3_feed", "renderer disp_stop", "pkill -9 -x n3_avc"]


def test_su_warns_and_keeps_the_mark(tmp_path: Path) -> None:
    _goggles(tmp_path)
    calls, err = _stop(tmp_path, ctx=SU)
    assert calls == "" and err.startswith("WARN:") and (tmp_path / "djirec.active").exists()


@pytest.mark.parametrize("ctx", [MENU, SU])
@pytest.mark.parametrize("case", ["other_boot", "service_stopped"])
def test_mark_of_a_recording_that_cannot_run_any_more_goes(tmp_path: Path, ctx: str, case: str) -> None:
    _goggles(tmp_path)
    if case == "service_stopped":
        (tmp_path / "state").write_bytes(b"stopped\n")
    calls, err = _stop(tmp_path, ctx=ctx, mark="0000" if case == "other_boot" else BOOT)
    assert calls == err == "" and not (tmp_path / "djirec.active").exists()


def test_stop_that_fails_is_told(tmp_path: Path) -> None:
    _goggles(tmp_path)
    calls, err = _stop(tmp_path, works=False)
    assert calls and "could not be stopped" in err and (tmp_path / "djirec.active").exists()


def test_older_renderer_is_never_called_with_the_new_option(tmp_path: Path) -> None:
    # It would take it for a normal start.
    src = _read(LAUNCHER)
    body = _func(src, "djirec_stop")
    assert body.index("if disp_has_djirec; then") < body.index('"$DISP_BIN" --djirec-stop')
    assert src.count("--djirec-stop") == 1


# ------------------------------------------------------------------ DJI's UI (n3_guard.h, mod_n3_menu.c)

GUARD_C = r"""
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
static int asked, handle_seen, id_seen;
static int real_stop(void *h, int id) { asked++; handle_seen = h != NULL; id_seen = id; return -1005; }
static void *guard_lookup(const char *name) { return strcmp(name, "media_recorder_stop") ? NULL : (void *)real_stop; }
#include "n3_guard.h"
int main(void) {
    int h;
    FILE *f;
    remove(N3_GUARD_DJIREC);
    fake_locked = 1;                                     /* no mark: DJI's own function and its answer */
    assert(media_recorder_stop(&h, 0) == -1005 && asked == 1 && handle_seen && id_seen == 0);
    assert((f = fopen(N3_GUARD_DJIREC, "w")) != NULL && !fclose(f));
    assert(media_recorder_stop(&h, 0) == 0 && media_recorder_stop(&h, 0) == 0 && asked == 1 && rec_stops == 2);
    assert(media_recorder_stop(&h, 1) == -1005 && asked == 2 && id_seen == 1);  /* another recording of DJI's */
    fake_locked = 0;                                     /* the worker died: DJI's UI may stop */
    assert(media_recorder_stop(&h, 0) == -1005 && asked == 3 && rec_stops == 2);
    fake_locked = -1;                                    /* the lock cannot be tried */
    assert(media_recorder_stop(&h, 0) == -1005 && asked == 4);
    remove(N3_GUARD_DJIREC);
    puts("guard ok");
    return 0;
}
"""
# flock() that says what the test wants, also for a compiler without <sys/file.h>.
FAKE_FILE_H = """#ifndef FAKE_FILE_H
#define FAKE_FILE_H
#include <errno.h>
#include <fcntl.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#undef LOCK_SH
#undef LOCK_NB
#define LOCK_SH 1
#define LOCK_NB 4
static int fake_locked;
static int flock(int fd, int how) {
    assert(fd >= 0 && how == (LOCK_SH | LOCK_NB));      /* never one that waits */
    errno = fake_locked > 0 ? EWOULDBLOCK : EACCES;
    return fake_locked ? -1 : 0;
}
#endif
"""


def test_djis_ui_cannot_stop_our_recording(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    (tmp_path / "sys").mkdir()
    (tmp_path / "sys" / "file.h").write_text(FAKE_FILE_H)
    (tmp_path / "t.c").write_text('#define _GNU_SOURCE\n#include <assert.h>\n#include "sys/file.h"\n' + GUARD_C)
    exe = tmp_path / "t.exe"
    subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wno-unused-function", "-DN3_GUARD_TEST", "-DN3_GUARD_TEST_LOCK",
                    '-DN3_GUARD_DJIREC="djirec.active"', "-I", str(tmp_path), "-I", str(ROOT), str(tmp_path / "t.c"),
                    "-o", str(exe)], check=True, timeout=120)
    assert b"guard ok" in subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, check=True, timeout=20).stdout


def test_the_refusal_is_logged_away_from_the_ui_thread() -> None:
    guard = _read("n3_guard.h")
    stop = guard[guard.index("int media_recorder_stop("):]
    assert "mlog" not in stop[:stop.index("\n}\n")] and "active" not in stop[:stop.index("\n}\n")]
    loop = guard[guard.index("static void *guard_loop("):]
    assert "refused a stop" in loop[:loop.index("static int guard_resolve(")]


# ------------------------------------------------------------------ PC and boot hook


def test_boot_hook_and_pc_stop_know_the_mark() -> None:
    assert "/data/local/tmp/odji/djirec.active" in BOOT_HOOK_TEXT
    src = (ROOT.parents[1] / "src/openn3display/analog.py").read_text(encoding="utf-8")
    assert "sys_perf_log.saved avc.request djirec.active; " in src


@pytest.mark.parametrize(("action", "naps", "timeout"), [("start", 114, 20.0), ("stop", 64, 13.0)])
def test_pc_waits_long_enough_for_djis_recorder(ctl, goggles, monkeypatch, action, naps, timeout) -> None:
    seen = {}
    shell = goggles.shell
    monkeypatch.setattr(goggles, "shell", lambda cmd, t=20.0: seen.update(cmd=cmd, timeout=t) or shell(cmd, 60))
    ok, _, _ = _run(ctl, goggles, monkeypatch, CARD, action, before=int(action == "stop"))
    assert ok and seen["timeout"] == timeout and f"[ $i -lt {naps} ]" in seen["cmd"]
    # The renderer has 2 s to take the request, then 0.6 s and the loop.
    assert timeout > 2 + 0.6 + naps * 0.1


@pytest.mark.parametrize(("left", "naps"), [("", 50), ("avc.request", 114), ("djirec.active", 114)])
def test_pc_hears_of_a_failed_start_as_early_as_before(ctl, goggles, monkeypatch, left, naps) -> None:
    # The long wait is only for a recorder that still starts.
    _run(ctl, goggles, monkeypatch, CARD, "start")
    run_dir = goggles.path("/data/local/tmp/odji")
    stubs = ("pgrep() { return 0; }; stat() { case \"$3\" in */sdcard0) echo 12 ;; */media_rw) echo 7 ;; esac; }; "
             f"sleep() {{ echo $1 >> naps; rm -f dvr.request avc.status; {f': > {left}' if left else ':'}; }}; ")
    monkeypatch.setattr(ctl.dev, "shell", lambda cmd, timeout=20.0: goggles.shell(stubs + cmd, 60))
    (run_dir / "avc.status").unlink()
    ok, msg = ctl.set_dvr("start")
    assert not ok and "not confirmed" in msg
    assert (run_dir / "naps").read_text().split().count("0.1") == naps + 1   # and one for the request


def test_pc_stop_waits_for_a_recorder_that_still_starts(ctl, goggles, monkeypatch) -> None:
    run_dir = goggles.path("/data/local/tmp/odji")
    _run(ctl, goggles, monkeypatch, CARD, "start")
    (run_dir / "avc.status").write_bytes(b"recording=0\nstate=starting\n")
    stubs = ("pgrep() { return 0; }; n=0; sleep() { rm -f dvr.request; n=$((n+1)); case $n in "
             "5) printf 'recording=1\\nstate=recording\\n' > avc.status ;; "
             "9) printf 'recording=0\\ndvr_file=/x/DJI_0042.MOV\\nstate=saved\\n' > avc.status ;; esac; }; ")
    monkeypatch.setattr(ctl.dev, "shell", lambda cmd, timeout=20.0: goggles.shell(stubs + cmd, 60))
    ok, msg = ctl.set_dvr("stop")
    assert ok and "DJI_0042.MOV" in msg


def test_pc_lists_djis_clips_only_with_our_mark(ctl, goggles, monkeypatch) -> None:
    folder = goggles.path("/mnt/media_rw/sdcard0/DCIM/100MEDIA")
    folder.mkdir(parents=True, exist_ok=True)
    goggles.path("/data/local/tmp/odji").mkdir(parents=True, exist_ok=True)
    mark = b"OpenN3Display"

    def clip(name: str, at: int | None) -> None:
        data = bytearray(200)
        if at is not None:
            data[at:at + len(mark)] = mark
        (folder / name).write_bytes(data)

    clip("DJI_0001.MP4", 44)
    clip("DJI_0002.MOV", 80)
    clip("DJI_0003.MOV", None)   # DJI's own recordings
    clip("DJI_0004.MP4", None)
    clip("DJI_0005.MOV", 44)     # DJI keeps a pointer there: never our mark
    clip("DJI_0006.MP4", 80)
    monkeypatch.setattr(ctl, "_has_adb", lambda: True)

    def shell(cmd: str, timeout: float = 20.0):
        r = goggles.shell(cmd.replace("/mnt/", goggles.root.as_posix() + "/mnt/"), 60)
        r.stdout = r.stdout.replace(goggles.root.as_posix(), "")   # the goggles' own paths
        return r

    monkeypatch.setattr(ctl.dev, "shell", shell)
    ok, clips, msg = ctl.list_dvr_clips()
    assert ok, msg
    assert sorted(str(c["name"]) for c in clips) == ["DJI_0001.MP4", "DJI_0002.MOV"]
