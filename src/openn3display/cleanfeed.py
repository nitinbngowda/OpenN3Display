# SPDX-License-Identifier: GPL-3.0-or-later
"""The Analog picture of the goggles, live on this PC, for OBS or a player.

The goggles encode the received picture, without menu or HUD, as H.264 and offer it on their own
loopback (device/analog-sdr/n3_stream.h). ``adb forward`` brings that port to this PC, and the relay
here hands it to whoever connects to ``ADDRESS``. The relay is always connected, so the goggles know
somebody is there; players may come and go, and each one starts at a key picture. When the goggles' end goes
away (another video system, Analog closed, the cable out) the players stay connected and wait: ``connect`` gives
the relay the next stream, and each player goes on at its first key picture, whatever its size.

No Tk and no ADB in this file.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass
import re
import selectors
import socket
import threading
import time
from typing import Protocol

# What the feature is called in the app. Change it here only.
FEED_NAME = "Clean Feed"

DEVICE_PORT = 5573  # on the goggles, loopback only
LINK_PORT = 5574  # this PC's end of adb forward; only the relay connects to it
PC_PORT = 5573  # where OBS and players connect
ADDRESS = f"tcp://127.0.0.1:{PC_PORT}"
# For OBS's Media Source and for ffmpeg: do not wait, do not buffer. The same for NTSC and PAL: the pictures carry
# no times, and both programs take the rate from the stream's own headers. Without a framerate ffmpeg holds one
# picture more.
PLAYER_OPTIONS = "fflags=nobuffer flags=low_delay probesize=32 analyzeduration=0 framerate=60000/1001"

VIEWER_LAG = 1 << 20  # bytes a viewer may be behind before pictures are dropped for it
_START = re.compile(rb"\x00\x00\x01(.)", re.S)
_DELIMITER = b"\x00\x00\x01\x09"


def split_units(data: bytes) -> tuple[list[bytes], bytes]:
    """Cut a byte stream into access units. Each ends with a delimiter; the rest is not complete yet."""
    units, at = [], 0
    while True:
        hit = data.find(_DELIMITER, at)
        if hit < 0 or hit + 5 > len(data):
            return units, data[at:]
        units.append(data[at : hit + 5])
        at = hit + 5


def unit_kinds(unit: bytes) -> set[int]:
    """The NAL unit types in one access unit: 5 key picture, 1 picture, 7 SPS, 8 PPS."""
    return {m.group(1)[0] & 31 for m in _START.finditer(unit)}


def nal_units(unit: bytes) -> list[bytes]:
    """The NAL units of an access unit, without their start codes."""
    marks = [m.start() for m in _START.finditer(unit)]
    found = (unit[a + 3 : b].rstrip(b"\x00") for a, b in zip(marks, [*marks[1:], len(unit)]))
    return [n for n in found if n]


def parameter_sets(unit: bytes) -> dict[int, bytes]:
    """SPS (7) and PPS (8) of an access unit, each with its start code."""
    return {n[0] & 31: b"\x00\x00\x00\x01" + n for n in nal_units(unit) if n[0] & 31 in (7, 8)}


class Recorder(Protocol):
    """What the relay needs from feedrecord.py. No call may wait."""

    def add(self, unit: bytes, key: bool, sets: dict[int, bytes]) -> None: ...

    def pause(self) -> None: ...

    def stop(self) -> None: ...


@dataclass(frozen=True)
class FeedStats:
    fps: float = 0.0
    mbps: float = 0.0
    frames: int = 0
    viewers: int = 0


class _Viewer:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.queue: deque[bytes] = deque()
        self.queued = 0
        self.wait_key = True


class FeedRelay:
    """Reads the goggles' stream from ``link`` and serves it to players on ``port``."""

    def __init__(self, link: int = LINK_PORT, port: int = PC_PORT, lag: int = VIEWER_LAG) -> None:
        self._link, self._port, self._lag = link, port, lag
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._lock = threading.Lock()
        self._stats = FeedStats()
        self._recent: deque[tuple[float, int]] = deque()  # time and size of the pictures of the last second
        self._frames = 0
        self._viewers: list[_Viewer] = []
        self._sets: dict[int, bytes] = {}
        self._source: socket.socket | None = None
        self._next: socket.socket | None = None  # connected, and not yet taken over by the relay's thread
        self.dropped = 0  # pictures not given to a viewer that was behind
        self.recorder: Recorder | None = None  # set from the app's thread; ends with the relay

    # -- from the app's thread

    def start(self) -> tuple[bool, str]:
        """Open both ends. False with a reason when the port is taken or the goggles don't answer."""
        try:
            self._server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):  # Windows: SO_REUSEADDR would share the port
                self._server.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            else:
                self._server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self._server.bind(("127.0.0.1", self._port))
            self._server.listen(4)
            self._server.setblocking(False)
        except OSError:
            self._close(getattr(self, "_server", None))
            return False, f"Port {self._port} on this PC is in use. Close the program that uses it."
        if not self.connect():
            self._close(self._server)
            return False, "The goggles didn't answer over USB."
        self._thread = threading.Thread(target=self._run, name="clean-feed", daemon=True)
        self._thread.start()
        return True, ""

    def connect(self) -> bool:
        """Read from the goggles' stream: at the start, and again after it ended."""
        try:
            sock = socket.create_connection(("127.0.0.1", self._link), timeout=3.0)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.setblocking(False)
        except OSError:
            return False
        with self._lock:
            if self._stop.is_set():
                self._close(sock)
                return False
            self._close(self._next)
            self._next = sock
        return True

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None and self._thread is not threading.current_thread():
            self._thread.join(timeout=2.0)
        self._thread = None

    @property
    def running(self) -> bool:
        return self._thread is not None and self._thread.is_alive()

    @property
    def linked(self) -> bool:
        """Whether the goggles' stream is there. Without it the players wait."""
        with self._lock:
            return self._source is not None or self._next is not None

    def stats(self) -> FeedStats:
        with self._lock:
            return self._stats

    # -- the relay's thread

    @staticmethod
    def _close(sock: socket.socket | None) -> None:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass

    def _run(self) -> None:
        sel = selectors.DefaultSelector()
        sel.register(self._server, selectors.EVENT_READ, "server")
        rest = b""
        try:
            while not self._stop.is_set():
                if self._next is not None:
                    self._unlink(sel)
                    with self._lock:
                        self._source, self._next = self._next, None
                    sel.register(self._source, selectors.EVENT_READ, "source")
                    rest = b""
                for key, events in sel.select(timeout=0.2):
                    if key.data == "source":
                        try:
                            data = key.fileobj.recv(1 << 18)
                        except BlockingIOError:
                            continue
                        except OSError:
                            data = b""
                        units, rest = split_units(rest + data)
                        for unit in units:
                            self._unit(unit, sel)
                        if not data or len(rest) > 4 << 20:  # the end, or not a stream of ours
                            self._unlink(sel)
                    elif key.data == "server":
                        self._accept(sel)
                    elif events & selectors.EVENT_READ and self._left(key.data):
                        self._drop(key.data, sel)
                    elif events & selectors.EVENT_WRITE:
                        self._send(key.data, sel)
                self._count(0, 0)
        finally:
            if self.recorder is not None:
                self.recorder.stop()
            for v in self._viewers:
                self._close(v.sock)
            self._viewers = []
            with self._lock:
                self._stop.set()  # connect() must not leave a socket behind
                self._close(self._source)
                self._close(self._next)
                self._source = self._next = None
                self._stats = FeedStats(frames=self._frames)
            self._close(self._server)
            sel.close()

    def _unlink(self, sel: selectors.BaseSelector) -> None:
        """The goggles' stream ended. The next one starts with a key picture and its own headers."""
        if self._source is None:
            return
        sel.unregister(self._source)
        self._close(self._source)
        with self._lock:
            self._source = None
        self._sets = {}
        for viewer in self._viewers:
            viewer.wait_key = True
        if self.recorder is not None:
            self.recorder.pause()

    @staticmethod
    def _left(viewer: _Viewer) -> bool:
        """A player that left sends an end, or an error: both read as "no data"."""
        try:
            return viewer.sock.recv(4096) == b""
        except BlockingIOError:
            return False
        except OSError:
            return True

    def _accept(self, sel: selectors.BaseSelector) -> None:
        try:
            sock, _ = self._server.accept()
        except OSError:
            return
        sock.setblocking(False)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        viewer = _Viewer(sock)
        self._viewers.append(viewer)
        sel.register(sock, selectors.EVENT_READ, viewer)  # a read event is how a closed player shows

    def _drop(self, viewer: _Viewer, sel: selectors.BaseSelector) -> None:
        if viewer in self._viewers:
            self._viewers.remove(viewer)
            try:
                sel.unregister(viewer.sock)
            except (KeyError, ValueError):
                pass
            self._close(viewer.sock)

    def _send(self, viewer: _Viewer, sel: selectors.BaseSelector) -> None:
        try:
            while viewer.queue:
                chunk = viewer.queue[0]
                sent = viewer.sock.send(chunk)
                viewer.queued -= sent
                if sent < len(chunk):
                    viewer.queue[0] = chunk[sent:]
                    break
                viewer.queue.popleft()
        except BlockingIOError:
            pass
        except OSError:
            self._drop(viewer, sel)
            return
        want = selectors.EVENT_READ | (selectors.EVENT_WRITE if viewer.queue else 0)
        try:
            sel.modify(viewer.sock, want, viewer)
        except (KeyError, ValueError):
            pass

    def _unit(self, unit: bytes, sel: selectors.BaseSelector) -> None:
        kinds = unit_kinds(unit)
        if 7 in kinds or 8 in kinds:
            self._sets.update(parameter_sets(unit))
        if not kinds & {1, 5}:
            return
        self._count(1, len(unit))
        key = 5 in kinds
        recorder = self.recorder
        if recorder is not None:
            recorder.add(unit, key, self._sets)
        for viewer in list(self._viewers):
            if self._left(viewer):
                self._drop(viewer, sel)
                continue
            have_sets = 7 in kinds or (7 in self._sets and 8 in self._sets)
            if (viewer.wait_key and not (key and have_sets)) or viewer.queued > self._lag:
                if not viewer.wait_key or viewer.queued > self._lag:
                    self.dropped += 1
                viewer.wait_key = True
                continue
            if viewer.wait_key and 7 not in kinds:
                for kind in (7, 8):
                    viewer.queue.append(self._sets[kind])
                    viewer.queued += len(self._sets[kind])
            viewer.wait_key = False
            viewer.queue.append(unit)
            viewer.queued += len(unit)
            self._send(viewer, sel)

    def _count(self, frames: int, size: int) -> None:
        now = time.monotonic()
        if frames:
            self._frames += frames
            self._recent.append((now, size))
        while self._recent and now - self._recent[0][0] > 1.0:
            self._recent.popleft()
        stats = FeedStats(float(len(self._recent)), sum(s for _, s in self._recent) * 8 / 1e6, self._frames,
                          len(self._viewers))
        with self._lock:
            self._stats = stats


def player_command(ffplay: str, wide: bool, lines: int = 480) -> list[str]:
    """A window that shows the feed with as little delay as ffplay can."""
    # The picture is 640 wide as received: 4:3, or a 16:9 camera's picture squeezed into it.
    shape = "16/9" if wide else "4/3"
    return [ffplay, "-hide_banner", "-loglevel", "error", "-fflags", "nobuffer", "-flags", "low_delay",
            "-probesize", "32", "-analyzeduration", "0", "-framedrop", "-sync", "ext", "-f", "h264",
            "-vf", f"setpts=0,setdar={shape}", "-window_title", FEED_NAME, "-x", "960" if wide else "720",
            "-y", "540", ADDRESS]
