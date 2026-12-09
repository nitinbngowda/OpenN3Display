"""Low-latency GPU capture, H.264 Annex-B AU framing, and TCP streamer."""

from __future__ import annotations

from collections import deque
import csv
from dataclasses import dataclass
import os
import socket
import struct
import subprocess
import sys
import threading
import time
from typing import Callable

from .config import StreamConfig
from .paths import find_ffmpeg

AUD = b"\x00\x00\x00\x01\x09"
MAX_PENDING_BUF_BYTES = 4 * 1024 * 1024


@dataclass
class StreamStats:
    frames: int = 0
    idr_frames: int = 0
    fps: float = 0.0
    bitrate_mbps: float = 0.0
    last_au_bytes: int = 0
    last_send_ms: float = 0.0
    elapsed_sec: float = 0.0


def analyze_au(au: bytes) -> tuple[int, int]:
    """Return `(primary_nal_type, is_idr)` by scanning Annex-B start codes."""
    first_non_aud = -1
    is_idr = 0
    i = 0
    n = len(au)
    while i + 3 < n:
        if i + 4 < n and au[i : i + 4] == b"\x00\x00\x00\x01":
            t = au[i + 4] & 0x1F
            i += 4
        elif au[i : i + 3] == b"\x00\x00\x01":
            t = au[i + 3] & 0x1F
            i += 3
        else:
            i += 1
            continue
        if t == 5:
            is_idr = 1
        if first_non_aud == -1 and t not in (9, 6):
            first_non_aud = t
        if 1 <= t <= 5:
            return (5 if is_idr else t), is_idr
    return first_non_aud, is_idr


def split_aus(buf: bytearray, flush: bool = False) -> list[bytes]:
    """Extract all complete AUD-delimited Annex-B access units in-place from `buf`.

    When `flush=True` (EOF), also emits the final trailing AU if present.
    Bounds junk bytes when no AUD start code is present so memory cannot grow unbounded.
    """
    aus: list[bytes] = []
    p0 = buf.find(AUD)
    if p0 < 0:
        if flush:
            buf.clear()
        elif len(buf) > len(AUD) - 1:
            # Keep only the last 4 bytes in case an AUD straddles the chunk boundary
            del buf[: -(len(AUD) - 1)]
        return aus
    while True:
        p1 = buf.find(AUD, p0 + 5)
        if p1 < 0:
            break
        aus.append(bytes(buf[p0:p1]))
        p0 = p1
    if flush and len(buf) > p0 + 5:
        aus.append(bytes(buf[p0:]))
        buf.clear()
    elif p0 > 0:
        del buf[:p0]
    if not flush and len(buf) > MAX_PENDING_BUF_BYTES:
        # Guard against malformed stream with one AUD followed by unbounded non-AUD bytes
        del buf[: -(len(AUD) - 1)]
    return aus


def build_ffmpeg_cmd(cfg: StreamConfig, ffmpeg_exe: str | None = None) -> list[str]:
    """Build the empirically verified low-latency FFmpeg command line."""
    cfg.validate()
    ff = ffmpeg_exe or find_ffmpeg(cfg.ffmpeg_path)
    dup = 1 if cfg.dup_frames else 0

    common_in = [
        ff,
        "-hide_banner",
        "-loglevel",
        "error",
        "-nostdin",
        "-fflags",
        "+nobuffer+flush_packets",
        "-flags",
        "low_delay",
        "-max_delay",
        "0",
    ]
    nvenc_args = [
        "-c:v",
        "h264_nvenc",
        "-preset",
        "p1",
        "-tune",
        "ull",
        "-zerolatency",
        "1",
        "-delay",
        "0",
        "-bf",
        "0",
        "-rc",
        "cbr",
        "-b:v",
        cfg.bitrate,
        "-maxrate",
        cfg.bitrate,
        "-bufsize",
        cfg.bufsize,
        "-g",
        str(cfg.gop),
        "-aud",
        "1",
    ]
    qsv_args = [
        "-c:v",
        "h264_qsv",
        "-preset",
        "veryfast",
        "-async_depth",
        "1",
        "-bf",
        "0",
        "-low_delay_brc",
        "1",
        "-look_ahead",
        "0",
        "-b:v",
        cfg.bitrate,
        "-maxrate",
        cfg.bitrate,
        "-bufsize",
        cfg.bufsize,
        "-g",
        str(cfg.gop),
        "-aud",
        "1",
    ]
    common_out = [
        "-an",
        "-fps_mode",
        "vfr",
        "-flush_packets",
        "1",
        "-f",
        "h264",
        "pipe:1",
    ]

    if cfg.encoder_mode == "d3d11-nvenc":
        return [
            *common_in,
            "-f",
            "lavfi",
            "-i",
            f"ddagrab=framerate={cfg.fps}:draw_mouse=1:dup_frames={dup},hwdownload,format=bgra",
            "-vf",
            f"hwupload_cuda,scale_cuda={cfg.width}:{cfg.height}:format=nv12",
            *nvenc_args,
            *common_out,
        ]
    if cfg.encoder_mode == "nvenc-cpu":
        return [
            *common_in,
            "-f",
            "lavfi",
            "-i",
            f"ddagrab=framerate={cfg.fps}:draw_mouse=1:dup_frames={dup},hwdownload,format=bgra,scale={cfg.width}:{cfg.height}",
            "-pix_fmt",
            "yuv420p",
            *nvenc_args,
            *common_out,
        ]
    if cfg.encoder_mode == "qsv-zc":
        return [
            *common_in,
            "-f",
            "lavfi",
            "-i",
            (
                f"ddagrab=framerate={cfg.fps}:draw_mouse=1:dup_frames={dup},"
                f"hwmap=derive_device=qsv:extra_hw_frames=16,"
                f"vpp_qsv=w={cfg.width}:h={cfg.height}:format=nv12"
            ),
            *qsv_args,
            *common_out,
        ]
    if cfg.encoder_mode == "testsrc2":
        return [
            *common_in,
            "-f",
            "lavfi",
            "-i",
            f"testsrc2=size={cfg.width}x{cfg.height}:rate={cfg.fps},format=nv12",
            *nvenc_args,
            *common_out,
        ]
    raise ValueError(f"Unsupported encoder_mode: {cfg.encoder_mode}")


class StreamWorker:
    """Runs FFmpeg -> Annex-B AU framing -> TCP [u32 LE len][AU] with clean stop."""

    def __init__(
        self,
        cfg: StreamConfig,
        on_stats: Callable[[StreamStats], None] | None = None,
        on_log: Callable[[str], None] | None = None,
        dry_run_enc: bool = False,
    ) -> None:
        self.cfg = cfg
        self.on_stats = on_stats
        self.on_log = on_log
        self.dry_run_enc = dry_run_enc
        self._stop = threading.Event()
        self._proc: subprocess.Popen | None = None
        self._sock: socket.socket | None = None

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)

    def stop(self) -> None:
        self._stop.set()
        proc = self._proc
        if proc and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
        sock = self._sock
        if sock:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def run(self) -> StreamStats:
        cmd = build_ffmpeg_cmd(self.cfg)
        self._log(
            f"Starting stream mode={self.cfg.encoder_mode} "
            f"{self.cfg.width}x{self.cfg.height}@{self.cfg.fps}fps "
            f"bitrate={self.cfg.bitrate} bufsize={self.cfg.bufsize}"
        )

        sock: socket.socket | None = None
        proc: subprocess.Popen | None = None
        stderr_lines: deque[str] = deque(maxlen=32)
        stderr_thread: threading.Thread | None = None
        csv_f = None
        stats = StreamStats()
        buf = bytearray()
        t0_ns = time.perf_counter_ns()
        win_t0 = t0_ns
        win_frames = 0
        win_bytes = 0

        try:
            if self.cfg.csv_log_path:
                csv_f = open(self.cfg.csv_log_path, "w", newline="", encoding="utf-8")
                writer = csv.writer(csv_f)
                writer.writerow(["frame_idx", "t_enc_out_ms", "send_dur_ms", "au_bytes", "nal_type", "is_idr"])
            else:
                writer = None

            if not self.dry_run_enc:
                sock = socket.create_connection((self.cfg.host, self.cfg.port), timeout=6)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self._sock = sock

            creationflags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
                creationflags=creationflags,
            )
            self._proc = proc
            assert proc.stdout is not None
            if proc.stderr is not None:
                def _drain_stderr(stream=proc.stderr) -> None:
                    try:
                        for raw in iter(stream.readline, b""):
                            line = raw.decode("utf-8", "replace").strip()
                            if line:
                                stderr_lines.append(line)
                    except OSError:
                        pass

                stderr_thread = threading.Thread(target=_drain_stderr, daemon=True)
                stderr_thread.start()
            fd = proc.stdout.fileno()

            while not self._stop.is_set():
                if self.cfg.duration_sec > 0 and (time.perf_counter_ns() - t0_ns) >= self.cfg.duration_sec * 1e9:
                    break
                try:
                    chunk = os.read(fd, 8192)
                except OSError:
                    break
                if not chunk:
                    # Flush final trailing AU at natural EOF (skip if user clicked Stop)
                    if not self._stop.is_set():
                        for au in split_aus(buf, flush=True):
                            t_enc = time.perf_counter_ns()
                            if sock is not None:
                                try:
                                    sock.sendall(struct.pack("<I", len(au)) + au)
                                except OSError:
                                    if self._stop.is_set():
                                        break
                                    raise
                            t_done = time.perf_counter_ns()
                            nal_type, is_idr = analyze_au(au)
                            send_ms = (t_done - t_enc) / 1e6
                            if writer:
                                writer.writerow(
                                    [stats.frames, f"{(t_enc - t0_ns) / 1e6:.3f}", f"{send_ms:.3f}", len(au), nal_type, is_idr]
                                )
                            stats.frames += 1
                            stats.idr_frames += is_idr
                            stats.last_au_bytes = len(au)
                            stats.last_send_ms = send_ms
                            stats.elapsed_sec = (t_done - t0_ns) / 1e9
                    break
                buf.extend(chunk)
                for au in split_aus(buf):
                    if self._stop.is_set():
                        break
                    t_enc = time.perf_counter_ns()
                    if sock is not None:
                        try:
                            sock.sendall(struct.pack("<I", len(au)) + au)
                        except OSError:
                            if self._stop.is_set():
                                break
                            raise
                    t_done = time.perf_counter_ns()
                    nal_type, is_idr = analyze_au(au)
                    send_ms = (t_done - t_enc) / 1e6

                    if writer:
                        writer.writerow(
                            [stats.frames, f"{(t_enc - t0_ns) / 1e6:.3f}", f"{send_ms:.3f}", len(au), nal_type, is_idr]
                        )

                    stats.frames += 1
                    stats.idr_frames += is_idr
                    stats.last_au_bytes = len(au)
                    stats.last_send_ms = send_ms
                    stats.elapsed_sec = (t_done - t0_ns) / 1e9

                    win_frames += 1
                    win_bytes += len(au)
                    dt_win = (t_done - win_t0) / 1e9
                    if dt_win >= 0.5:
                        stats.fps = win_frames / dt_win
                        stats.bitrate_mbps = (win_bytes * 8.0) / (dt_win * 1e6)
                        win_t0 = t_done
                        win_frames = 0
                        win_bytes = 0
                        if self.on_stats:
                            self.on_stats(StreamStats(**stats.__dict__))
        finally:
            if csv_f is not None:
                try:
                    csv_f.close()
                except OSError:
                    pass
            if proc is not None:
                if proc.poll() is None:
                    proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)
                for pipe in (proc.stdout, proc.stderr):
                    if pipe is not None:
                        try:
                            pipe.close()
                        except OSError:
                            pass
            if stderr_thread is not None:
                stderr_thread.join(timeout=1.0)
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
            self._sock = None
            self._proc = None
            if stderr_lines:
                self._log("ffmpeg stderr: " + " | ".join(stderr_lines))

        if self.on_stats:
            self.on_stats(StreamStats(**stats.__dict__))
        self._log(f"Stream ended after {stats.frames} frames ({stats.elapsed_sec:.1f}s).")
        return stats
