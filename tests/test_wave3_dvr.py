# SPDX-License-Identifier: GPL-3.0-or-later
"""Wave 3: crash-safe MP4 / AVI DVR (audit P0-10, P1-8).

The C suite (device/analog-sdr/test_n3_media.c) writes real clips: one cut by
a simulated power loss, one cut mid-sample, a finalised one and a worst-case
54,000-sample moov. Here an independent, strict ISO BMFF walker checks them
the way a desktop player would (top-level box chain only, no knowledge of the
checkpoint slots), plus ffprobe when it is installed. Structural tests pin the
display-thread offload, watchdog, notices and the AVI write-error handling.

device/analog-sdr/test_n3_dvr.c runs the real n3_dvr.h state machines on the host
(issue #29 item 2): MP4 start/record/stop, crash and stall fallback to AVI, the
SIGTERM/SIGKILL watchdog, and the UI guard lease, with OS calls sent to test doubles
so it runs the same on MinGW and on Linux with ASan/UBSan.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SDR = ROOT / "device" / "analog-sdr"
MP4_FRONT = 2 * 1024 * 1024
MP4_MAX = 54000


def _source(name: str) -> str:
    return (SDR / name).read_text(encoding="utf-8")


def _function(src: str, name: str) -> str:
    match = re.search(rf"^static [^\n;]*\b{name}\([^;{{]*\{{", src, re.M)  # not a prototype
    assert match, name
    start = match.end() - 1
    depth = 0
    for i in range(start, len(src)):
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        if depth == 0:
            return src[match.start() : i + 1]
    raise AssertionError(name)


# ---- strict MP4 walker -------------------------------------------------------


def _boxes(data: bytes, start: int, end: int, top: bool = False):
    pos = start
    while pos < end:
        assert end - pos >= 8, f"truncated box header at {pos}"
        size, kind = struct.unpack(">I4s", data[pos : pos + 8])
        if size == 0:
            assert top and kind == b"mdat", "size 0 is only legal for a top-level mdat"
            size = end - pos
        assert size >= 8 and pos + size <= end, f"{kind!r} at {pos} overruns its parent"
        yield kind, pos, size
        pos += size
    assert pos == end


def _child(data: bytes, start: int, end: int, kind: bytes) -> tuple[int, int]:
    found = [(p, s) for k, p, s in _boxes(data, start, end) if k == kind]
    assert len(found) == 1, f"expected one {kind!r}"
    return found[0]


def _check_mp4(path: Path, frames: int | None = None) -> int:
    data = path.read_bytes()
    top = list(_boxes(data, 0, len(data), top=True))
    kinds = [k for k, _, _ in top]
    assert kinds[0] == b"ftyp" and kinds.count(b"moov") == 1 and kinds.count(b"mdat") == 1
    assert data[8:12] == b"isom"
    _, mpos, msize = next(t for t in top if t[0] == b"moov")
    _, dpos, dsize = next(t for t in top if t[0] == b"mdat")
    assert dpos == MP4_FRONT and mpos + msize <= MP4_FRONT
    assert data[mpos + 16 : mpos + 29] == b"OpenN3Display"
    moov = (mpos + 8, mpos + msize)
    mvhd, _ = _child(data, *moov, b"mvhd")
    assert struct.unpack(">I", data[mvhd + 20 : mvhd + 24])[0] == 90000
    trak, tsize = _child(data, *moov, b"trak")
    mdia, msz = _child(data, trak + 8, trak + tsize, b"mdia")
    mdhd, _ = _child(data, mdia + 8, mdia + msz, b"mdhd")
    assert struct.unpack(">I", data[mdhd + 20 : mdhd + 24])[0] == 90000
    minf, nsz = _child(data, mdia + 8, mdia + msz, b"minf")
    stbl, ssz = _child(data, minf + 8, minf + nsz, b"stbl")
    box = {k: (p, s) for k, p, s in _boxes(data, stbl + 8, stbl + ssz)}
    assert set(box) >= {b"stsd", b"stts", b"stss", b"stsc", b"stsz", b"stco"}
    p, _ = box[b"stsz"]
    count = struct.unpack(">I", data[p + 16 : p + 20])[0]
    sizes = struct.unpack(f">{count}I", data[p + 20 : p + 20 + 4 * count])
    p, _ = box[b"stts"]
    entries = struct.unpack(">I", data[p + 12 : p + 16])[0]
    deltas = struct.unpack(f">{2 * entries}I", data[p + 16 : p + 16 + 8 * entries])
    assert sum(deltas[0::2]) == count and all(deltas[1::2])
    p, _ = box[b"stss"]
    nsync = struct.unpack(">I", data[p + 12 : p + 16])[0]
    sync = struct.unpack(f">{nsync}I", data[p + 16 : p + 16 + 4 * nsync])
    assert sync and sync[0] == 1 and list(sync) == sorted(set(sync)) and sync[-1] <= count
    p, _ = box[b"stco"]
    assert struct.unpack(">II", data[p + 12 : p + 20]) == (1, dpos + 8)
    # Every sample the moov names is fully inside the mdat, and each one is a
    # sequence of length-prefixed NAL units.
    assert sum(sizes) <= dsize - 8
    off = dpos + 8
    for i, n in enumerate(sizes):
        end, a = off + n, off
        while a < end:
            ln = struct.unpack(">I", data[a : a + 4])[0]
            assert ln and a + 4 + ln <= end
            a += 4 + ln
        if i + 1 in sync:  # IDR samples carry SPS and PPS in band
            assert data[off + 4] & 31 == 7
        off = end
    if frames is not None:
        assert count == frames
    if shutil.which("ffprobe"):
        out = subprocess.run(
            ["ffprobe", "-v", "error", "-count_packets", "-select_streams", "v:0",
             "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0", str(path)],
            capture_output=True, text=True, timeout=60, check=True,
        ).stdout.strip()
        assert int(out) == count
    return count


@pytest.fixture(scope="module")
def clips(tmp_path_factory: pytest.TempPathFactory) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    out = tmp_path_factory.mktemp("wave3")
    exe = out / "media.exe"
    subprocess.run([compiler, "-O2", "-I", str(ROOT / "device" / "pc-display" / "include"),
                    str(SDR / "test_n3_media.c"), "-lm", "-o", str(exe)], check=True, timeout=120)
    subprocess.run([str(exe)], cwd=out, check=True, timeout=120)
    return out


def test_power_cut_clip_plays_last_checkpoint(clips: Path) -> None:
    # Recorded 50 frames, last checkpoint at 30, size-0 mdat running to EOF.
    assert _check_mp4(clips / "cut1.mp4", 30) == 30
    assert _check_mp4(clips / "cut4.mp4", 50) == 50


def test_cut_mid_sample_and_mid_checkpoint(clips: Path) -> None:
    assert _check_mp4(clips / "cut2.mp4", 30) == 30  # cut inside sample 31
    assert _check_mp4(clips / "cut3.mp4", 30) == 30  # new moov written, selector not yet moved


def test_finalised_clip_has_exact_mdat(clips: Path) -> None:
    data = (clips / "final.mp4").read_bytes()
    assert struct.unpack(">I", data[MP4_FRONT : MP4_FRONT + 4])[0] == len(data) - MP4_FRONT
    assert _check_mp4(clips / "final.mp4", 60) == 60


def test_clip_cut_before_first_checkpoint_is_not_a_valid_mp4(clips: Path) -> None:
    with pytest.raises(AssertionError):
        _check_mp4(clips / "cut0.mp4")


def test_worst_case_moov_fits_a_slot(clips: Path) -> None:
    data = (clips / "worst.mp4").read_bytes()
    top = {k: (p, s) for k, p, s in _boxes(data, 0, len(data), top=True)}
    pos, size = top[b"moov"]
    assert pos == MP4_FRONT // 2 and size < MP4_FRONT // 2 - 8
    # 54,000 samples, every one a sync sample: the largest table the writer allows.
    moov = data[pos : pos + size]
    for kind in (b"stsz", b"stss"):
        at = moov.index(kind) - 4
        assert struct.unpack(">I", moov[at + 12 + 4 * (kind == b"stsz") : at + 16 + 4 * (kind == b"stsz")])[0] == MP4_MAX
    src = _source("n3_mp4.h")
    assert "#define MP4_MAX 54000u" in src and "stop + 8 > limit" in src


# ---- recorder and guard state machines, executed --------------------------

DVR_SCENARIOS = (
    "test_watchdog_rule_and_status_parser",
    "test_mp4_start_record_rollover_stop",
    "test_worker_crash_falls_back_to_avi",
    "test_worker_failure_causes",
    "test_spawn_failure_records_avi",
    "test_stop_while_the_worker_spawns",
    "test_user_stop_then_crash_is_not_restarted",
    "test_frozen_worker_is_killed_and_falls_back_to_avi",
    "test_silent_worker_is_stopped_after_the_first_status_wait",
    "test_capture_gap_up_to_the_limit_is_tolerated",
    "test_no_sd_card_and_avi_mode",
    "test_replay_open_failure_and_busy_service",
    "test_guard_attach_refresh_and_loss",
    "test_guard_lost_without_ack_or_lease",
    "test_guard_handoff_for_sparrow2_reset",
    "test_guard_lock_is_best_effort_and_follows_a_new_lease",
    "test_mtime_watch_is_monotonic",
    "test_watchdog_ignores_wall_clock_steps",
    "test_guard_ignores_wall_clock_steps",
    "test_clip_numbers_wrap_after_9999",
)


def test_dvr_state_machine_runs_on_host(tmp_path: Path) -> None:
    """The real n3_dvr.h, compiled for this host: MinGW gcc on Windows, gcc/clang on Linux."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / "test_n3_dvr.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()  # ASan/UBSan in CI
    subprocess.run([compiler, "-O2", *extra, "-I", str(SDR / "test_shim"),
                    "-I", str(ROOT / "device" / "pc-display" / "include"),
                    str(SDR / "test_n3_dvr.c"), "-lm", "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    assert re.findall(r"^PASS (\w+)$", run.stdout, re.M) == list(DVR_SCENARIOS)
    assert f"n3_dvr: {len(DVR_SCENARIOS)} scenarios passed" in run.stdout


def test_dvr_harness_compiles_the_real_header_and_no_analg3n_code() -> None:
    harness = _source("test_n3_dvr.c")
    assert harness.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    assert re.findall(r'^#include "([^"]+)"', harness, re.M) == ["n3_dvr.h"]  # not a copy of it
    for scenario in DVR_SCENARIOS:
        assert f"RUN({scenario});" in harness
    # n3_dvr.h -> n3_avc.h, n3_play.h, n3_mp4.h, n3_mjdec.h: none descends from AnalG3N.
    seen, todo = set(), ["test_n3_dvr.c"]
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        todo += [n for n in re.findall(r'^\s*#\s*include\s*"([^"]+)"', _source(name), re.M) if (SDR / n).is_file()]
    assert {"n3_dvr.h", "n3_avc.h", "n3_play.h", "n3_mp4.h"} <= seen
    assert not [n for n in seen if n.startswith(("s2_", "atan2_", "sdr/"))]


# ---- recorder policy (structural) -------------------------------------------


def test_partial_clips_are_never_unlinked_on_error() -> None:
    avc = _source("n3_avc.h")
    close = _function(avc, "avc_close")
    keep = close.index("avc_keep(enc.movie.count)")
    assert close.index("unlink(enc.path)") > keep
    # Write/encoder errors leave through avc_close, never a bare unlink.
    run, writer = _function(avc, "avc_run"), _function(avc, "avc_writer_main")
    assert "unlink(" not in run and "unlink(" not in writer
    assert "wr.kept = wr.file ? avc_close(wr.file, &wr.original) : 0;" in writer


def test_rollover_gap_tolerance_and_timing_in_worker() -> None:
    run = _function(_source("n3_avc.h"), "avc_run")
    writer = _function(_source("n3_avc.h"), "avc_writer_main")
    assert "avc_roll_due(" in writer and "avc_start_file(wr.internal, &wr.original, 1)" in writer
    assert "avc_segment++" in writer and '"rollover"' in writer
    assert "avc_stalled(" in run and "2000000" not in run  # no 2 s capture-gap abort
    assert "mp4_checkpoint(&enc.movie)" in writer and "AVC_CHECKPOINT_US" in writer
    assert "xFramerate = rate.q16" in run
    assert "avc_capture_us(ts, last_us)" in run
    assert "sl.ts_us" in _function(_source("n3_avc.h"), "avc_render")


def test_orphans_cleaned_only_when_unrecoverable() -> None:
    opener = _function(_source("n3_avc.h"), "avc_open")
    assert "avc_orphan(" in opener and "time(NULL) - st.st_mtime > 30" in opener


def test_display_thread_never_scans_opens_or_spawns() -> None:
    disp = _source("n3_analog_disp.c")
    dvr = _source("n3_dvr.h")
    menu = _function(disp, "run_action")
    bare_browse = re.compile(r"(?<!\w)browse\(\)")
    assert not bare_browse.search(menu) and "dvr_browse()" in menu and "svc_busy()" in menu
    assert "posix_spawn" not in disp
    # The low-battery beep starts a process too: only on the HUD reader's background thread.
    reader = _function(disp, "ui_reader_main")
    assert disp.count("buzzer_step(") == reader.count("buzzer_step(") == 1 and "background_thread();" in reader
    for name in ("start_replay", "record_control", "dvr_poll", "dvr_collect"):
        body = _function(dvr, name)
        for blocking in ("posix_spawn", "opendir", "replay_open(", "h264_open"):
            assert blocking not in body, (name, blocking)
        assert not bare_browse.search(body), name
    # Only the service thread (or its no-thread fallback) does the blocking work.
    assert "posix_spawn" in _function(dvr, "svc_spawn")
    assert "replay_open(" in _function(dvr, "svc_open")
    svc = _function(dvr, "svc_main")
    assert "background_thread();" in svc and "browse()" in svc and "svc_spawn()" in svc
    assert "SCHED_OTHER" in _function(dvr, "background_thread")


def test_recorder_watchdog_runs_continuously() -> None:
    dvr = _source("n3_dvr.h")
    poll = _function(dvr, "dvr_poll")
    assert "avc_watchdog_due(" in poll and "SIGTERM" in poll and "SIGKILL" in poll
    assert "watchdog_at = now + 1000000ULL" in poll
    due = _function(dvr, "avc_watchdog_due")
    assert "AVC_STATUS_STALE_S" in due and "AVC_FIRST_STATUS_US" in due
    # The worker keeps the heartbeat fresh even when no frames arrive.
    writer = _function(_source("n3_avc.h"), "avc_writer_main")
    assert 'avc_status(1, "recording")' in writer and "next_status = now + 1000000" in writer
    assert "now - wr.beat < 2000000u" in writer  # ...and lets it go stale when the encoder loop hangs


def test_osd_notice_for_stop_rollover_and_error() -> None:
    dvr = _source("n3_dvr.h")
    for text in ("REC NEW FILE", "REC SAVED", "REC STOPPED", "REC STALLED", "REC ERROR - AVI STOPPED",
                 "MP4 START FAILED"):
        assert text in dvr, text
    # The log keeps those; the pilot reads a sentence.
    for text in ("Saved ", "New file ", "Recording stopped", "Recording failed", "Recording stalled, restarting",
                 "MP4 failed, recording AVI", "Clip can't be opened", "No SD card, not recording"):
        assert f'"{text}' in dvr, text
    disp = _source("n3_analog_disp.c")
    view = _function(disp, "ui_now")
    assert "dvr_notice_text()" in view and "notice ? WARN_NOTICE" in view and "notice != NULL, now)" in view
    assert "avi_error = !!(shm->hud_meta & (1u << 28));" in disp


def test_a_refused_sd_card_asks_for_a_restart() -> None:
    """After an update the PC has started the menu helper, as su. SELinux keeps su off the SD card, so
    MP4 and AVI both failed with "storage" until the goggles were restarted (2026-12-16)."""
    run = _function(_source("n3_avc.h"), "avc_run")
    opened = run.index("avc_start_file(internal")
    assert run.rindex("errno = 0;", 0, opened) < opened
    assert 'errno == EACCES || errno == EPERM ? "error:no access" : "error:storage"' in run[opened:]
    assert run.index("errno == EACCES", opened) < run.index("AVC storage unavailable", opened)
    poll = _function(_source("n3_dvr.h"), "dvr_poll")
    assert 'int locked = cause && !strcmp(cause, "no access");' in poll
    assert "!locked && fallback &&" in poll and '"Restart the goggles to record"' in poll


def test_killed_worker_notice_does_not_echo_recording_state() -> None:
    """kill -9 on the worker showed "REC RECORDING - AVI NOW" (bench, 2026-12-14)."""
    poll = _function(_source("n3_dvr.h"), "dvr_poll")
    assert 'term_sent ? "STALLED" : !strncmp(state, "error:", 6) ? state : "STOPPED"' in poll
    assert "state[0] ? state" not in poll


def test_replay_leaves_the_realtime_class() -> None:
    """Software H.264 replay at FIFO 20 was RT-throttled every second (bench, 2026-12-14)."""
    dvr = _source("n3_dvr.h")
    collect, end = _function(dvr, "dvr_collect"), _function(dvr, "end_replay")
    assert collect.index("playing = 1;") < collect.index("display_thread_sched(0)")
    assert end.index("playing = 0;") < end.index("display_thread_sched(1)")
    sched = _function(dvr, "display_thread_sched")
    assert "live ? SCHED_FIFO : SCHED_OTHER" in sched
    disp = _source("n3_analog_disp.c")
    assert "int rt_rc = display_thread_sched(1);" in disp
    assert "playing = " not in disp.replace("was_playing = playing", "")  # only end_replay/dvr_collect switch it


def test_avi_writer_handles_errors_and_dropped_frames() -> None:
    daemon = _source("s2_sdr_daemon_n3.c")
    write_all = _function(daemon, "dvr_write_all")
    assert write_all.startswith("static int dvr_write_all") and "return -1" in write_all
    worker = _function(daemon, "dvr_worker_main")
    assert "dvr_grid_place(&grid, fps, ts)" in worker and "NULL, 0u, dvr_write_cb" in worker
    error = worker[worker.index("if (werr) {") :]
    error = error[: error.index("continue;")]
    assert "g_dvr_error, 1" in error and "sys_unlink(" not in error and "dvr_flush_clip(dfd, &grid, 1)" in error
    assert "j->ts_us       = now_us();" in daemon
    assert "<< 28);" in daemon  # hud_meta bit 28: AVI recording error
    assert "#define DVR_MAX_FRAMES 54000u" in (SDR / "sdr" / "dvr_mjpeg.h").read_text(encoding="utf-8")
    flush = _function(daemon, "dvr_flush_clip")
    assert "dvr_idx_flags(" in flush and "38u" not in flush


def test_mp4_worker_splits_scaling_across_background_helpers() -> None:
    """Bench, 2026-12-14: with the 4-tap scaler one thread recorded 41 of 59.94 fps."""
    run = _function(_source("n3_avc.h"), "avc_run")
    assert run.index("setpriority(PRIO_PROCESS, 0, -4)") < run.index("render_background = 1;")
    assert run.index("render_background = 1;") < run.index("render_helpers_start();") < run.index("shm_attach(")
    lower = _function(_source("n3_analog_disp.c"), "render_lower")
    skip = lower.index("if (render_background)")
    assert skip < lower.index("sched_setaffinity(") < lower.index("setpriority(") < lower.index("\nready:\n")


def test_dvr_start_waits_for_the_mp4_worker() -> None:
    """The worker reports after about a second of encoder start-up; a fixed 0.6 s check
    called a working recording a failure (bench, 2026-12-14)."""
    src = (ROOT / "src/openn3display/analog.py").read_text(encoding="utf-8")
    body = src[src.index("def set_dvr("):src.index("def list_dvr_clips(")]
    wait = body[body.index("while ! grep -q '^recording=1' avc.status analog.status"):]
    assert "-lt 50" in wait[:200] and 'if act == "start"' in wait[:400]
