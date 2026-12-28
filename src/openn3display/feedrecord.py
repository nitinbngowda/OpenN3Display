# SPDX-License-Identifier: GPL-3.0-or-later
"""Saves the live feed of cleanfeed.py to an MP4 on this PC, as it comes: nothing is encoded again.

Three things decide how this is built:

- The stream has no clock and pictures can be missing, so each picture gets its time from when it
  arrived here (``Pacer``). A missing picture leaves the one before it on screen longer.
- The file is written in fragments of about half a second. Whatever ends the app, the part on disk
  plays. A normal end adds an ordinary index, and the file becomes a plain MP4 that editors open.
- The relay only puts pictures in a queue. The disk is used by a thread of its own.
- One file holds one stream. When the goggles' stream ends, or its size changes (NTSC, PAL), the file is
  completed, and the next picture starts another one.

No Tk and no ADB in this file.
"""

from __future__ import annotations

from array import array
from collections import deque
from dataclasses import dataclass, replace
from datetime import datetime
from fractions import Fraction
from io import FileIO
import math
import os
from pathlib import Path
import shutil
import statistics
import struct
import threading
import time
from typing import NamedTuple

from .cleanfeed import FEED_NAME, nal_units

QUEUE_BYTES = 64 << 20  # a minute at 8 Mbit/s: how long the disk may stall before pictures are lost
DISK_RESERVE = 200 << 20  # the recording ends by itself with this much left, while the index still fits
SETTLE = 0.3  # seconds of later pictures that a picture's time waits for
LONGEST = 240  # pictures in a fragment, should key pictures stop coming
SYNC_EVERY = 5.0  # seconds between requests to put the file on the disk itself


# ------------------------------------------------------------------ the picture's shape


@dataclass(frozen=True)
class Shape:
    """What the file has to say about the picture: its size, and how it is meant to be shown."""

    width: int
    height: int
    wide: bool

    @property
    def rate(self) -> tuple[int, int]:
        """Ticks a second and ticks a picture: 50 pictures for PAL's 576 lines, else 59.94."""
        return (50000, 1000) if self.height in (288, 576) else (60000, 1001)

    @property
    def pixel(self) -> Fraction:
        """How much wider than high one pixel is shown."""
        return Fraction(16 if self.wide else 4, 9 if self.wide else 3) * self.height / self.width


class _Bits:
    def __init__(self, data: bytes) -> None:
        data = data.replace(b"\x00\x00\x03", b"\x00\x00")
        self.value, self.left = int.from_bytes(data, "big"), len(data) * 8

    def take(self, n: int) -> int:
        self.left -= n
        if self.left < 0:
            raise ValueError("The parameter set is too short")
        return self.value >> self.left & (1 << n) - 1

    def ue(self) -> int:
        zeros = 0
        while not self.take(1):
            zeros += 1
        return (1 << zeros) - 1 + self.take(zeros)

    def se(self) -> int:
        k = self.ue()
        return (k + 1) // 2 if k & 1 else -(k // 2)


def picture_size(sps: bytes) -> tuple[int, int]:
    """Width and height from an H.264 sequence parameter set without its start code."""
    b = _Bits(sps[1:])
    profile = b.take(8)
    b.take(16)
    b.ue()
    chroma = 1
    if profile in (100, 110, 122, 244, 44, 83, 86, 118, 128):
        chroma = b.ue()
        if chroma == 3:
            b.take(1)
        b.ue(), b.ue(), b.take(1)
        if b.take(1):  # scaling lists: read past them
            for i in range(12 if chroma == 3 else 8):
                if b.take(1):
                    last = following = 8
                    for _ in range(16 if i < 6 else 64):
                        if following:
                            following = (last + b.se()) % 256
                        last = following or last
    b.ue()
    order = b.ue()
    if order == 0:
        b.ue()
    elif order == 1:
        b.take(1), b.se(), b.se()
        for _ in range(b.ue()):
            b.se()
    b.ue(), b.take(1)
    width, height = (b.ue() + 1) * 16, (b.ue() + 1) * 16
    frames_only = b.take(1)
    if not frames_only:
        height *= 2
        b.take(1)
    b.take(1)
    if b.take(1):
        left, right, top, bottom = b.ue(), b.ue(), b.ue(), b.ue()
        width -= (left + right) * (2 if chroma in (1, 2) else 1)
        height -= (top + bottom) * (2 if chroma == 1 else 1) * (1 if frames_only else 2)
    return width, height


# ------------------------------------------------------------------ the picture's time


class Pacer:
    """Turns arrival times into picture times.

    The camera sends at an even pace and the way here adds an uneven delay. So the times lie on an even
    grid. After a hold-up several pictures arrive together: they belong to the grid places before that
    moment, not after it. The grid follows this PC's clock in quarter steps, because the camera's clock
    is never exactly the same.
    """

    def __init__(self, scale: int, step: int) -> None:
        self.scale, self.step = scale, step
        self._zero = 0.0  # this PC's time at tick 0
        self._shift = 0  # where the grid lies, in ticks
        self._next: int | None = None  # time already given to the next picture

    def times(self, arrivals: list[float], count: int) -> list[int]:
        """When to show the first ``count`` pictures and, as one more time, when the last of them ends.
        The arrivals after those only help to place them; the next call starts with them."""
        step = self.step
        if self._next is None:
            turns = [2 * math.pi * ((a - arrivals[0]) * self.scale / step % 1) for a in arrivals]
            middle = math.atan2(sum(map(math.sin, turns)), sum(map(math.cos, turns))) / (2 * math.pi)
            self._zero = arrivals[0] + middle * step / self.scale
        ticks = [(a - self._zero) * self.scale for a in arrivals]
        middle = statistics.median((t - self._shift + step / 2) % step - step / 2 for t in ticks)
        if abs(middle) > step / 4:
            self._shift += int(math.copysign(step // 4, middle))
        places = [self._shift + step * math.floor((t - self._shift) / step + 0.5) for t in ticks]
        for i in range(len(places) - 2, -1, -1):
            places[i] = min(places[i], places[i + 1] - step)
        if self._next is None:  # the file starts with its first picture
            self._zero += places[0] / self.scale
            places = [p - places[0] for p in places]
        else:
            places[0] = self._next
        if count == len(places):
            places.append(places[-1] + step)
        for i in range(1, count + 1):  # never back, however odd the arrivals were
            places[i] = max(places[i], places[i - 1] + step // 4)
        self._next = places[count]
        return places[: count + 1]


# ------------------------------------------------------------------ the file


class Sample(NamedTuple):
    data: bytes
    ticks: int  # how long it is shown
    key: bool


def _box(kind: bytes, *parts: bytes) -> bytes:
    body = b"".join(parts)
    return struct.pack(">I4s", len(body) + 8, kind) + body


def _full(kind: bytes, version_flags: int, *parts: bytes) -> bytes:
    return _box(kind, struct.pack(">I", version_flags), *parts)


class Mp4File:
    """One H.264 track. It grows by whole fragments; ``finish`` turns it into an ordinary MP4.

    On disk: ``ftyp``, 16 spare bytes, an index without pictures, then fragments. ``finish`` appends the
    full index and then uses the spare bytes as the head of one ``mdat`` over everything in between. That
    last write is what makes the switch, so the file plays before it and after it.
    """

    def __init__(self, path: Path, sps: bytes, pps: bytes, shape: Shape) -> None:
        self._sps, self._pps, self._shape = sps, pps, shape
        self.scale = shape.rate[0]
        self.ticks = 0
        self._born = int(time.time()) + 2082844800  # MP4 counts from 1904
        self._sizes, self._shown, self._keys = array("I"), array("I"), array("I")
        self._chunks: list[tuple[int, int]] = []  # offset and pictures of each fragment
        ftyp = _box(b"ftyp", b"isom", struct.pack(">I", 512), b"isomiso2iso5avc1mp41")
        self._spare = len(ftyp)
        self._out = FileIO(path, "xb")
        self.size = 0
        try:
            self._append(ftyp + _box(b"free", bytes(8)) + self._index(final=False))
        except OSError:
            self._out.close()
            path.unlink(missing_ok=True)
            raise

    @property
    def seconds(self) -> float:
        return self.ticks / self.scale

    def _append(self, data: bytes) -> None:
        """All of it or, when the disk refuses, nothing: a cut-off fragment is taken away again."""
        view, at = memoryview(data), 0
        try:
            while at < len(view):
                n = self._out.write(view[at:])
                if not n:
                    raise OSError("The disk took no data")
                at += n
        except OSError:
            try:
                self._out.truncate(self.size)
                self._out.seek(self.size)
            except OSError:
                pass  # players skip a cut-off fragment at the end
            raise
        self.size += len(data)

    def add(self, samples: list[Sample]) -> None:
        """Write one fragment."""
        runs = b"".join(struct.pack(">III", s.ticks, len(s.data), 0x02000000 if s.key else 0x01010000)
                        for s in samples)

        def head(offset: int) -> bytes:
            return _box(
                b"moof",
                _full(b"mfhd", 0, struct.pack(">I", len(self._chunks) + 1)),
                _box(b"traf", _full(b"tfhd", 0x020000, struct.pack(">I", 1)),
                     _full(b"tfdt", 1 << 24, struct.pack(">Q", self.ticks)),
                     _full(b"trun", 0x000701, struct.pack(">Ii", len(samples), offset), runs)),
            )

        offset = len(head(0)) + 8
        at = self.size + offset
        self._append(head(offset) + _box(b"mdat", *(s.data for s in samples)))
        self._chunks.append((at, len(samples)))
        for s in samples:
            self._sizes.append(len(s.data))
            self._shown.append(s.ticks)
            if s.key:
                self._keys.append(len(self._sizes))
            self.ticks += s.ticks

    def sync(self) -> None:
        os.fsync(self._out.fileno())

    def finish(self) -> None:
        """Add the index. If that fails the file stays as it was: fragments that play."""
        try:
            if self._sizes:
                covered = self.size - self._spare
                self._append(self._index(final=True))
                self.sync()  # the index must be there before the head that hides the fragments
                self._out.seek(self._spare)
                self._out.write(struct.pack(">I4sQ", 1, b"mdat", covered))
                self.sync()
        finally:
            self._out.close()

    # -- the index

    def _tables(self) -> bytes:
        def packed(values: array) -> bytes:
            out = array("I", values)
            if out.itemsize != 4:
                return struct.pack(f">{len(out)}I", *out)
            if struct.pack("=I", 1) != struct.pack(">I", 1):
                out.byteswap()
            return out.tobytes()

        def table(kind: bytes, rows: array, columns: int, *before: bytes) -> bytes:
            return _full(kind, 0, *before, struct.pack(">I", len(rows) // columns), packed(rows))

        times, groups = array("I"), array("I")
        for ticks in self._shown:
            if times and times[-1] == ticks:
                times[-2] += 1
            else:
                times.extend((1, ticks))
        for i, (_, count) in enumerate(self._chunks):
            if not groups or groups[-2] != count:
                groups.extend((i + 1, count, 1))
        far = bool(self._chunks) and self._chunks[-1][0] >> 32
        places = struct.pack(f">{len(self._chunks)}{'Q' if far else 'I'}", *(at for at, _ in self._chunks))
        return b"".join((
            table(b"stts", times, 2),
            table(b"stss", self._keys, 1) if self._sizes else b"",
            table(b"stsc", groups, 3),
            table(b"stsz", self._sizes, 1, bytes(4)),
            _full(b"co64" if far else b"stco", 0, struct.pack(">I", len(self._chunks)), places),
        ))

    def _index(self, final: bool) -> bytes:
        shape, sps, pps = self._shape, self._sps, self._pps
        unity = struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000)
        ms = self.ticks * 1000 // self.scale
        pixel = shape.pixel
        config = (bytes((1, sps[1], sps[2], sps[3], 0xFF, 0xE1)) + struct.pack(">H", len(sps)) + sps + b"\x01"
                  + struct.pack(">H", len(pps)) + pps)
        if sps[1] in (100, 110, 122, 144):
            config += b"\xfd\xf8\xf8\x00"  # 4:2:0, 8 bits
        entry = _box(
            b"avc1", bytes(6), struct.pack(">H", 1), bytes(16), struct.pack(">HH", shape.width, shape.height),
            struct.pack(">III", 72 << 16, 72 << 16, 0), struct.pack(">H", 1), bytes(32), struct.pack(">Hh", 24, -1),
            _box(b"avcC", config), _box(b"pasp", struct.pack(">II", pixel.numerator, pixel.denominator)),
        )
        track = _box(
            b"trak",
            _full(b"tkhd", 3, struct.pack(">IIIII", self._born, self._born, 1, 0, ms), bytes(16), unity,
                  struct.pack(">II", round(shape.width * pixel * 65536), shape.height << 16)),
            _box(
                b"mdia",
                _full(b"mdhd", 1 << 24, struct.pack(">QQIQHH", self._born, self._born, self.scale, self.ticks, 0x55C4, 0)),
                _full(b"hdlr", 0, bytes(4), b"vide", bytes(12), b"Video\x00"),
                _box(
                    b"minf", _full(b"vmhd", 1, bytes(8)),
                    _box(b"dinf", _full(b"dref", 0, struct.pack(">I", 1), _full(b"url ", 1))),
                    _box(b"stbl", _full(b"stsd", 0, struct.pack(">I", 1), entry), self._tables()),
                ),
            ),
        )
        more = b"" if final else _box(b"mvex", _full(b"trex", 0, struct.pack(">IIIII", 1, 1, 0, 0, 0)))
        return _box(
            b"moov",
            _full(b"mvhd", 0, struct.pack(">IIIIIHH", self._born, self._born, 1000, ms, 0x10000, 0x100, 0), bytes(8),
                  unity, bytes(24), struct.pack(">I", 2)),
            track, more,
        )


# ------------------------------------------------------------------ the recording


@dataclass(frozen=True)
class RecordStats:
    state: str = "waiting"  # waiting for a key picture, recording, saving, then saved, failed or empty
    seconds: float = 0.0
    size: int = 0
    path: Path | None = None
    why: str = ""  # what went wrong, for the user
    lost: int = 0  # pictures the disk was too slow for
    files: int = 0  # completed so far; path, size and seconds are those of the last one

    @property
    def over(self) -> bool:
        return self.state in ("saved", "failed", "empty")


class _Picture(NamedTuple):
    at: float
    data: bytes  # NAL units with their lengths in front, as MP4 wants them
    key: bool
    sets: tuple[bytes, bytes]


def _why(exc: OSError) -> str:
    if exc.errno == 28 or getattr(exc, "winerror", None) in (39, 112):
        return "The disk is full."
    return f"The file couldn't be written: {exc.strerror or exc}."


class FeedRecorder:
    """Takes pictures from the relay and writes them. ``add``, ``pause`` and ``stop`` never wait."""

    def __init__(self, folder: Path, wide: bool) -> None:
        self._folder, self._wide = folder, wide
        self._cond = threading.Condition()
        self._queue: deque[_Picture | None] = deque()  # None: the file ends here
        self._queued = 0
        self._wait_key = True
        self._sets: tuple[bytes, bytes] | None = None  # of the last picture taken
        self._stopping = False
        self._stats = RecordStats()
        self._began = 0.0
        self._file: Mp4File | None = None
        self._pacer = Pacer(1, 1)
        self._pending: list[_Picture] = []
        self._thread = threading.Thread(target=self._run, name="feed-record", daemon=True)

    def start(self) -> tuple[bool, str]:
        """Check the folder and get ready. The file starts with the next key picture."""
        try:
            self._folder.mkdir(parents=True, exist_ok=True)
            if shutil.disk_usage(self._folder).free <= DISK_RESERVE:
                return False, f"The disk with {self._folder} is almost full. Free some space first."
        except OSError as exc:
            return False, f"The folder {self._folder} can't be used: {exc.strerror or exc}."
        self._thread.start()
        return True, ""

    # -- from the relay's thread

    def add(self, unit: bytes, key: bool, sets: dict[int, bytes]) -> None:
        """One picture as it came from the goggles, with the last parameter sets."""
        now = time.perf_counter()  # time.monotonic() moves in steps of 16 ms on Windows
        if self._stopping or (self._wait_key and not (key and 7 in sets and 8 in sets)):
            return
        data = b"".join(struct.pack(">I", len(n)) + n for n in nal_units(unit) if n[0] & 31 not in (7, 8, 9))
        both = (sets[7][4:], sets[8][4:])  # without their start codes
        if self._sets not in (None, both):
            self.pause()
        with self._cond:
            if self._queued > QUEUE_BYTES:  # later pictures need this one, so go on at the next key picture
                self._wait_key = True
                self._change(lost=self._stats.lost + 1)
                return
            if self._stats.state == "waiting":
                self._began = now
                self._change(state="recording")
            self._wait_key, self._sets = False, both
            self._queue.append(_Picture(now, data, key, both))
            self._queued += len(data)
            self._cond.notify()

    def pause(self) -> None:
        """The stream ended. Complete the file; the next stream gets a new one."""
        with self._cond:
            if self._sets is not None and not self._stopping:
                self._wait_key, self._sets = True, None
                self._change(state="waiting", seconds=self._elapsed())
                self._queue.append(None)
                self._cond.notify()

    # -- from any thread

    def stop(self) -> None:
        """Ask for the end. The file is complete once ``stats().over``."""
        with self._cond:
            if not self._stopping:
                self._stopping = True
                if not self._stats.over:
                    self._change(state="saving", seconds=self._elapsed())
                self._cond.notify()

    def join(self, seconds: float) -> bool:
        if self._thread.is_alive():
            self._thread.join(seconds)
        return not self._thread.is_alive()

    def stats(self) -> RecordStats:
        with self._cond:
            s = self._stats
            return replace(s, seconds=self._elapsed())

    def _elapsed(self) -> float:
        return time.perf_counter() - self._began if self._stats.state == "recording" else self._stats.seconds

    def _change(self, **new: object) -> None:
        self._stats = replace(self._stats, **new)  # type: ignore[arg-type]

    # -- the writer's thread

    def _run(self) -> None:
        why, synced = "", time.monotonic()
        try:
            while True:
                with self._cond:
                    while not self._queue and not self._stopping:
                        self._cond.wait()
                    fresh, last = list(self._queue), self._stopping
                    self._queue.clear()
                    self._queued = 0
                for picture in fresh:
                    if picture is None:
                        self._write(len(self._pending))
                        self._close()
                        continue
                    self._pending.append(picture)
                    self._write_ready()
                if last:
                    break
                if self._file is not None and time.monotonic() - synced > SYNC_EVERY:
                    synced = time.monotonic()
                    self._file.sync()
                    if shutil.disk_usage(self._folder).free <= DISK_RESERVE:
                        why = "The disk is almost full."
                        break
            self._write(len(self._pending))
        except OSError as exc:
            why = _why(exc)
        except Exception as exc:  # the thread's end: the page must not show "recording" for ever
            why = f"The picture couldn't be saved: {exc or type(exc).__name__}."
        self._end(why)

    def _close(self) -> None:
        """Complete the open file, if there is one."""
        out, self._file = self._file, None
        if out is None:
            return
        self._pending.clear()
        try:
            out.finish()
        finally:  # without its index the file still plays
            with self._cond:
                self._change(seconds=out.seconds, size=out.size, files=self._stats.files + 1)

    def _end(self, why: str) -> None:
        self._stopping = True
        try:
            self._close()
        except OSError as exc:
            why = why or _why(exc)
        with self._cond:
            self._queue.clear()
            self._change(state="saved" if self._stats.files else "failed" if why else "empty", why=why)

    def _write_ready(self) -> None:
        """Write up to the last key picture that has been here for a moment."""
        p = self._pending
        if len(p) > LONGEST:
            self._write(len(p) - LONGEST // 8)
            return
        for i in range(len(p) - 1, 0, -1):
            if p[i].key and p[-1].at - p[i].at >= SETTLE:
                self._write(i)
                return

    def _write(self, count: int) -> None:
        """Write the first ``count`` pending pictures as one fragment."""
        p = self._pending
        if not count:
            return
        if self._file is None:
            sps, pps = p[0].sets
            shape = Shape(*picture_size(sps), self._wide)
            self._pacer = Pacer(*shape.rate)
            self._file, path = self._open(sps, pps, shape)
            with self._cond:
                self._change(path=path)
        times = self._pacer.times([x.at for x in p], count)
        self._file.add([Sample(p[i].data, times[i + 1] - times[i], p[i].key) for i in range(count)])
        del p[:count]
        with self._cond:
            self._change(size=self._file.size)

    def _open(self, sps: bytes, pps: bytes, shape: Shape) -> tuple[Mp4File, Path]:
        name = f"{FEED_NAME.replace(' ', '')}-{datetime.now():%Y%m%d-%H%M%S}"
        for i in range(1, 100):
            path = self._folder / (f"{name}.mp4" if i == 1 else f"{name}-{i}.mp4")
            try:
                return Mp4File(path, sps, pps, shape), path
            except FileExistsError:
                continue
        raise FileExistsError(17, "Too many files with this name")
