# SPDX-License-Identifier: GPL-3.0-or-later
"""Live H.264 for a PC over USB (device/analog-sdr/n3_stream.h): the picture as on the goggles, in a player.

The sink is plain sockets, so it runs here as it does on the goggles. What only the goggles can show
(the encoder, adb forward, the cost next to Ultra) is not tested here.
"""

from __future__ import annotations

import os
import re
import shutil
import socket
import subprocess
import time
from pathlib import Path

import pytest

SDR = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _build(tmp_path: Path, source: str = "test_n3_stream.c", sockets: bool = True) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler or (sockets and not hasattr(socket, "MSG_DONTWAIT")):
        pytest.skip("Host C compiler with POSIX sockets unavailable")
    exe = tmp_path / source[:-2]
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", *os.environ.get("N3_TEST_CFLAGS", "").split(),
                    str(SDR / source), "-o", str(exe)], check=True, timeout=120)
    return exe


def test_feed_picture_is_the_receivers_own(tmp_path: Path) -> None:
    """640 columns as received, fields made into frames, 4:2:2 into NV12 (n3_feed.h)."""
    run = subprocess.run([str(_build(tmp_path, "test_n3_feed.c", sockets=False))], capture_output=True, text=True,
                         timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip().endswith("ALL OK")


def test_feed_worker_follows_the_camera(tmp_path: Path) -> None:
    """avc_run with a fake encoder: NTSC and PAL, a change between them, no camera, a channel scan."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler or not hasattr(socket, "MSG_DONTWAIT"):
        pytest.skip("Host C compiler with POSIX sockets unavailable")
    exe = tmp_path / "feed_worker"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-cpp",
                    *os.environ.get("N3_TEST_CFLAGS", "").split(),
                    "-I", str(SDR.parent / "pc-display" / "include"), str(SDR / "test_n3_feed_worker.c"),
                    "-pthread", "-o", str(exe)], check=True, timeout=120)
    run = subprocess.run([str(exe), str(tmp_path)], capture_output=True, text=True, timeout=180)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip().endswith("ALL OK")


def test_sink_rules(tmp_path: Path) -> None:
    run = subprocess.run([str(_build(tmp_path))], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip().endswith("ALL OK")


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def test_a_player_decodes_what_the_sink_sends(tmp_path: Path) -> None:
    """1080p at 59.94 pictures/s and 12 Mbit/s with an IDR every 30, like the goggles' encoder, into ffmpeg."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        pytest.skip("ffmpeg unavailable")
    exe, clip, port = _build(tmp_path), tmp_path / "clip.h264", _free_port()
    subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=1920x1080:rate=60000/1001", "-t", "3", "-c:v", "libx264", "-preset", "ultrafast",
                    "-bf", "0", "-g", "30", "-keyint_min", "30", "-sc_threshold", "0", "-b:v", "12M", "-x264-params",
                    "aud=0:repeat-headers=1", "-pix_fmt", "yuv420p", "-f", "h264", str(clip)], check=True, timeout=120)
    sender = subprocess.Popen([str(exe), "send", str(clip), str(port), "59.94", "8"], stderr=subprocess.PIPE, text=True)
    try:
        time.sleep(0.7)  # the player joins in the middle of a group of pictures
        play = subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "warning", "-fflags", "nobuffer", "-flags",
                               "low_delay", "-probesize", "32", "-analyzeduration", "0", "-f", "h264", "-i",
                               f"tcp://127.0.0.1:{port}", "-frames:v", "150", "-f", "null", "-"],
                              capture_output=True, text=True, timeout=60)
    finally:
        sender.terminate()
        report = sender.communicate(timeout=20)[1]
    assert play.returncode == 0, play.stderr
    # joined at an IDR with its parameter sets: no "non-existing PPS", no missing reference, no concealment
    assert not re.search(r"non-existing|missing|conceal|error|Invalid", play.stderr), play.stderr
    numbers = dict(re.findall(r"(\w+)=(\d+)", report))
    assert int(numbers["readers"]) == 1 and int(numbers["sent"]) >= 150 and int(numbers["dropped"]) < 30, report
    assert int(numbers["worst_push_us"]) < 20000, report


def _function(src: str, name: str) -> str:
    match = re.search(rf"^static [^\n;]*\b{name}\([^;{{]*\{{", src, re.M)
    assert match, name
    depth = 0
    for i in range(match.end() - 1, len(src)):
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        if depth == 0:
            return src[match.start() : i + 1]
    raise AssertionError(name)


def test_sink_never_waits_for_the_pc() -> None:
    sink = (SDR / "n3_stream.h").read_text(encoding="utf-8")
    assert "SOCK_NONBLOCK" in _function(sink, "stream_open")
    assert "O_NONBLOCK" in _function(sink, "stream_poll")
    assert "MSG_DONTWAIT | MSG_NOSIGNAL" in _function(sink, "stream_flush")
    for call in ("poll(", "select(", "sleep(", "recv(", "read("):
        assert call not in sink.replace("stream_poll(", ""), call
    assert "INADDR_LOOPBACK" in sink


def test_stream_mode_leaves_recording_alone() -> None:
    """The live stream is a mode of its own, started by hand: it writes no file and no recorder status."""
    avc = (SDR / "n3_avc.h").read_text(encoding="utf-8")
    disp = (SDR / "n3_analog_disp.c").read_text(encoding="utf-8")
    run = _function(avc, "avc_run")
    assert "port ? NULL : avc_start_file(" in run
    assert "!port && pthread_create(&wr.thread" in run
    # every recorder status in the worker is the recorder's own: the feed reports in feed.status
    statuses = [m.start() for m in re.finditer(r"avc_status\(", run)]
    assert statuses and all("!port" in run[run.rfind("if (", 0, at):at] for at in statuses)
    assert "feed_status(" in run and "flock(" in _function(avc, "avc_claim")
    assert "avc_run(1, 1, 0, 0)" in disp and "avc_run(0, atoi(argv[2]), 0, 0)" in disp
    # one encoder: whoever comes second is told so, the recorder in words the goggles show
    assert 'feed_end = "error:recording"' in run and '"error:live feed on"' in run
    # DJI's recorder is asked only when the encoder is free, and its recording may outlive its worker
    djirec = _function((SDR / "n3_djirec.h").read_text(encoding="utf-8"), "djirec_run")
    assert djirec.index("avc_claim()") < djirec.index("pthread_create(") and "port && !access(DJIREC_ACTIVE, F_OK)" in run
    # the renderer itself never opens the sink: only the worker process does
    assert "stream_open(" not in disp and "stream_push(" not in disp
    assert "stream_" not in (SDR / "n3_dvr.h").read_text(encoding="utf-8")
