# SPDX-License-Identifier: GPL-3.0-or-later
"""Recording Clean Feed to an MP4 on the PC. The files are read back here with a small reader of its own."""

from __future__ import annotations

import random
import shutil
import socket
import struct
import threading
import time
from pathlib import Path

import pytest

from fake_app import headless_app
from openn3display import cleanfeed, feedrecord, flow
from openn3display.cleanfeed import nal_units, parameter_sets, unit_kinds
from openn3display.feedrecord import FeedRecorder, Mp4File, Pacer, RecordStats, Sample, Shape, picture_size
from openn3display.flow import Live, Model
from test_clean_feed import AUD, connected, link, read, wait  # noqa: F401

# As the goggles' encoder sent them for an NTSC camera (N3, 2026-12-22).
SPS = bytes.fromhex("67640034ac4d01407b4d4040405000003e90001d4c00f1c32a")
PPS = bytes.fromhex("68ee3cb0")
CODE = b"\x00\x00\x00\x01"
STEP = 1001 / 60000


def picture(n: int, key: bool = False, size: int = 400) -> bytes:
    body = bytes([0x65 if key else 0x41]) + bytes((0x80 | n >> 7, 0x80 | n & 0x7F)) + b"\x99" * size
    return (CODE + SPS + CODE + PPS if key else b"") + CODE + body + AUD


def number(sample: bytes) -> int:
    """Which picture a sample of the file is. A sample is one NAL unit with its length in front."""
    assert struct.unpack(">I", sample[:4])[0] == len(sample) - 4 and sample[4] in (0x65, 0x41)
    return (sample[5] & 0x7F) << 7 | sample[6] & 0x7F


# ------------------------------------------------------------------ a reader for the tests


def boxes(data: bytes) -> list[tuple[bytes, int, int]]:
    """Kind, start of the contents and end of each whole box."""
    found, at = [], 0
    while at + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[at : at + 8])
        head = 8
        if size == 1:
            size, head = struct.unpack(">Q", data[at + 8 : at + 16])[0], 16
        if at + size > len(data):
            break
        found.append((kind, at + head, at + size))
        at += size
    return found


def inside(data: bytes, *path: bytes) -> bytes:
    for kind in path:
        data = next(data[a:b] for k, a, b in boxes(data) if k == kind)
    return data


def words(data: bytes) -> list[int]:
    return list(struct.unpack(f">{len(data) // 4}I", data[: len(data) // 4 * 4]))


def by_fragments(data: bytes) -> list[tuple[int, int, bool, bytes]]:
    """Time, length, key and bytes of every picture, as a player reads a file without its last index."""
    out, starts = [], [(k, a - 8, a, b) for k, a, b in boxes(data)]
    for i, (kind, start, a, b) in enumerate(starts):
        if kind != b"moof" or i + 1 == len(starts):
            continue
        traf = inside(data[a:b], b"traf")
        now = struct.unpack(">Q", inside(traf, b"tfdt")[4:])[0]
        flags, count, offset, *rows = words(inside(traf, b"trun"))
        assert flags == 0x701 and len(rows) == 3 * count
        at = start + offset
        assert starts[i + 1][0] == b"mdat" and at == starts[i + 1][2]
        for ticks, size, sync in zip(rows[::3], rows[1::3], rows[2::3]):
            out.append((now, ticks, sync == 0x02000000, data[at : at + size]))
            now, at = now + ticks, at + size
    return out


def by_index(data: bytes) -> list[tuple[int, int, bool, bytes]]:
    """The same from the index of a finished file."""
    assert [k for k, _, _ in boxes(data)] == [b"ftyp", b"mdat", b"moov"]
    table = inside(data, b"moov", b"trak", b"mdia", b"minf", b"stbl")
    times = words(inside(table, b"stts"))[2:]
    shown = [t for n, t in zip(times[::2], times[1::2]) for _ in range(n)]
    keys, sizes = set(words(inside(table, b"stss"))[2:]), words(inside(table, b"stsz"))[3:]
    offsets, groups = words(inside(table, b"stco"))[2:], words(inside(table, b"stsc"))[2:]
    per_chunk: list[int] = []
    for first, count, after in zip(groups[::3], groups[1::3], [*groups[3::3], len(offsets) + 1]):
        per_chunk += [count] * (after - first)
    out, now = [], 0
    for at, count in zip(offsets, per_chunk):
        for _ in range(count):
            n = len(out)
            out.append((now, shown[n], n + 1 in keys, data[at : at + sizes[n]]))
            now, at = now + shown[n], at + sizes[n]
    assert len(out) == len(sizes) == len(shown)
    assert struct.unpack(">Q", inside(data, b"moov", b"trak", b"mdia", b"mdhd")[24:32])[0] == now
    return out


# ------------------------------------------------------------------ the picture's shape


def sps(width: int, height: int, *, interlaced: bool = False, crop: int = 0) -> bytes:
    """A High profile parameter set, written bit by bit."""
    def ue(v: int) -> str:
        return bin(v + 1)[2:].rjust(2 * (v + 1).bit_length() - 1, "0")

    rows = height // 16 // (2 if interlaced else 1)
    bits = (f"{100:08b}{0:08b}{40:08b}" + ue(0) + ue(1) + ue(0) + ue(0) + "0" + "0" + ue(0) + ue(2) + ue(1) + "0"
            + ue(width // 16 - 1) + ue(rows - 1) + ("00" if interlaced else "1") + "1"
            + ("1" + ue(0) + ue(0) + ue(0) + ue(crop) if crop else "0") + "01")
    bits = bits.ljust(-(-len(bits) // 8) * 8, "0")
    return b"\x67" + int(bits, 2).to_bytes(len(bits) // 8, "big")


def test_the_size_is_read_from_the_encoders_own_header() -> None:
    assert picture_size(SPS) == (640, 480)
    assert picture_size(sps(640, 576)) == (640, 576)
    assert picture_size(sps(640, 576, interlaced=True)) == (640, 576)
    assert picture_size(sps(1920, 1088, crop=4)) == (1920, 1080)
    with pytest.raises(ValueError):
        picture_size(SPS[:6])


@pytest.mark.parametrize("header,wide,pixel,shown,scale", [
    (SPS, False, (1, 1), 640, 60000), (SPS, True, (4, 3), 640 * 4 / 3, 60000),
    (sps(640, 576), False, (6, 5), 768, 50000), (sps(640, 576), True, (8, 5), 1024, 50000),
])
def test_the_file_says_how_the_picture_is_meant_to_be_shown(tmp_path: Path, header, wide, pixel, shown, scale) -> None:
    size = picture_size(header)
    out = Mp4File(tmp_path / "a.mp4", header, PPS, Shape(*size, wide))
    out.add([Sample(b"\x00\x00\x00\x01\x65", 1, True)])
    for data in ((tmp_path / "a.mp4").read_bytes(), (out.finish(), (tmp_path / "a.mp4").read_bytes())[1]):
        track = inside(data, b"moov", b"trak")
        assert [v / 65536 for v in words(inside(track, b"tkhd"))[-2:]] == pytest.approx([shown, size[1]], abs=1e-4)
        assert words(inside(track, b"mdia", b"mdhd"))[5] == scale
        entry = inside(track, b"mdia", b"minf", b"stbl", b"stsd")[16:]
        assert struct.unpack(">HH", entry[24:28]) == size  # the picture itself is not scaled
        assert tuple(words(inside(entry[78:], b"pasp"))) == pixel
        assert header in inside(entry[78:], b"avcC") and PPS in inside(entry[78:], b"avcC")


# ------------------------------------------------------------------ the picture's time


def paced(arrivals: list[float], scale: int = 60000, step: int = 1001) -> list[int]:
    """Times for a whole recording, given out half a second at a time as the recorder does."""
    pacer, out, rest = Pacer(scale, step), [], list(arrivals)
    while rest:
        count = min(30, len(rest))
        out += pacer.times(rest[:48], count)[:count]
        del rest[:count]
    assert all(b > a for a, b in zip(out, out[1:]))
    return out


def test_an_uneven_way_here_does_not_show_in_the_file() -> None:
    noise = random.Random(1)
    times = paced([5.0 + n * STEP + noise.uniform(0, 0.012) for n in range(600)])
    assert times == [n * 1001 for n in range(600)]


def test_missing_pictures_keep_their_time() -> None:
    """Low Latency Off sends 48 to 57 of 60 pictures: at an even 60 the file would run too fast."""
    noise = random.Random(2)
    slots = [n for n in range(1200) if noise.random() < 0.8 and not 300 <= n < 480]
    times = paced([9.0 + n * STEP + noise.uniform(0, 0.01) for n in slots])
    assert times == [(n - slots[0]) * 1001 for n in slots]


def test_pictures_that_arrive_together_go_back_to_their_places() -> None:
    held = [n if n % 100 < 90 else n // 100 * 100 + 99 for n in range(400)]  # ten at a time after a hold-up
    assert paced([1.0 + n * STEP for n in held]) == [n * 1001 for n in range(400)]


@pytest.mark.parametrize("rate", [0.997, 0.99995, 1.00005, 1.003])
def test_the_file_follows_this_pcs_clock_when_the_cameras_differs(rate: float) -> None:
    times = paced([n * STEP * rate for n in range(20000)])
    worst = max(abs(t / 60000 - n * STEP * rate) for n, t in enumerate(times))
    assert worst < STEP


def test_a_rate_nobody_expects_does_not_run_away() -> None:
    for count in (3000, 6000):
        times = paced([n / 90 for n in range(count)])
        assert abs(times[-1] / 60000 - (count - 1) / 90) < 0.3


# ------------------------------------------------------------------ the file


def samples(first: int, count: int) -> list[Sample]:
    return [Sample(nal(picture(n, n == first)), 1001 if n % 7 else 2002, n == first) for n in range(first, first + count)]


def nal(unit: bytes) -> bytes:
    body = next(n for n in nal_units(unit) if n[0] in (0x65, 0x41))
    return struct.pack(">I", len(body)) + body


def test_a_finished_file_has_an_ordinary_index_of_the_same_pictures(tmp_path: Path) -> None:
    path = tmp_path / "a.mp4"
    out = Mp4File(path, SPS, PPS, Shape(640, 480, False))
    for first, count in ((0, 30), (30, 30), (60, 11)):
        out.add(samples(first, count))
    before = by_fragments(path.read_bytes())
    out.finish()
    after = by_index(path.read_bytes())
    assert after == before and [number(d) for *_, d in after] == list(range(71))
    assert [n for n, (_, _, key, _) in enumerate(after) if key] == [0, 30, 60]


def test_a_file_cut_off_anywhere_keeps_every_whole_fragment(tmp_path: Path) -> None:
    path = tmp_path / "a.mp4"
    out = Mp4File(path, SPS, PPS, Shape(640, 480, False))
    ends = []
    for first in (0, 30, 60):
        out.add(samples(first, 30))
        ends.append(out.size)
    whole = path.read_bytes()
    for cut in range(ends[0], len(whole) + 1, 37):
        assert len(by_fragments(whole[:cut])) == 30 * sum(cut >= e for e in ends)
    # The app ends between the two steps of finish(): the index is there and the fragments still count.
    half = whole + out._index(final=True)
    out.finish()
    assert len(by_fragments(half)) == 90 and path.read_bytes()[60:] == half[60:]


def test_a_file_over_4_gb_gets_long_offsets(tmp_path: Path) -> None:
    out = Mp4File(tmp_path / "a.mp4", SPS, PPS, Shape(640, 480, False))
    out.add(samples(0, 2))
    out._chunks.append((5 << 30, 2))
    table = inside(out._index(final=True), b"moov", b"trak", b"mdia", b"minf", b"stbl")
    assert struct.unpack(">2Q", inside(table, b"co64")[8:])[1] == 5 << 30
    out.finish()


# ------------------------------------------------------------------ the recording


def send(recorder: FeedRecorder, count: int, first: int = 0, every: int = 30, size: int = 400) -> None:
    for n in range(first, first + count):
        unit = picture(n, n % every == 0, size)
        recorder.add(unit, 5 in unit_kinds(unit), parameter_sets(picture(0, True)))


@pytest.fixture
def clock(monkeypatch):
    """Arrival times one picture apart, without waiting for them."""
    now = [100.0]

    def tick() -> float:
        now[0] += STEP
        return now[0]

    monkeypatch.setattr(feedrecord.time, "perf_counter", tick)
    return now


def test_recording_runs_beside_a_player_and_starts_at_a_key_picture(link, tmp_path: Path) -> None:  # noqa: F811
    goggles, relay = link
    player = socket.create_connection(("127.0.0.1", relay._port))
    assert wait(lambda: relay.stats().viewers == 1)
    recorder = FeedRecorder(tmp_path / "new folder", wide=True)
    assert recorder.start() == (True, "")
    relay.recorder = recorder
    goggles.send(picture(1) + picture(2))
    assert wait(lambda: relay.stats().frames == 2) and recorder.stats().state == "waiting"
    sent = b""
    for n in range(30, 100):
        unit = picture(n, n % 30 == 0)
        goggles.send(unit)
        sent += unit
        time.sleep(0.005)
    assert read(player, len(sent)) == sent
    goggles.conn.close()  # the cable: nobody has to press Stop for the file to be complete
    assert wait(lambda: recorder.stats().files == 1)
    first = recorder.stats()
    assert first.state == "waiting" and by_index(first.path.read_bytes())
    recorder.stop()
    assert recorder.join(3.0)
    end = recorder.stats()
    assert (end.state, end.why, end.lost, end.files) == ("saved", "", 0, 1) and end.over
    assert (end.path, end.size) == (first.path, first.size) and end.seconds > 1
    assert [p.name for p in (tmp_path / "new folder").iterdir()] == [end.path.name]
    assert end.path.name.startswith("CleanFeed-") and end.path.suffix == ".mp4"
    got = by_index(end.path.read_bytes())
    assert [number(d) for *_, d in got] == list(range(30, 100)) and got[0][2]
    player.close()


def test_a_change_of_size_goes_on_in_a_new_file(clock, tmp_path: Path) -> None:
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    recorder.pause()  # nothing was taken yet
    ntsc, pal = ({7: CODE + sps(640, lines), 8: CODE + PPS} for lines in (480, 576))
    for n in range(100):
        unit = picture(n, n % 30 == 0, 400)
        recorder.add(unit, n % 30 == 0, ntsc if n < 60 else pal)
    recorder.stop()
    assert recorder.join(3.0)
    end = recorder.stats()
    assert (end.state, end.why, end.files) == ("saved", "", 2)
    assert "2 files" in flow.record_card(Model(feed_rec=end)).sub
    files = sorted(tmp_path.iterdir(), key=lambda p: p.stat().st_mtime_ns)
    assert files[-1] == end.path
    assert [[number(d) for *_, d in by_index(f.read_bytes())] for f in files] == [list(range(60)), list(range(60, 100))]


def test_the_file_on_disk_plays_while_it_is_recorded(clock, tmp_path: Path) -> None:
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    send(recorder, 100)
    assert wait(lambda: recorder.stats().size > 0 and len(by_fragments(recorder.stats().path.read_bytes())) == 60)
    recorder.stop()
    assert recorder.join(3.0) and len(by_index(recorder.stats().path.read_bytes())) == 100
    assert recorder.stats().seconds == pytest.approx(100 * STEP)


def test_two_recordings_in_one_second_are_two_files(clock, tmp_path: Path, monkeypatch) -> None:
    monkeypatch.setattr(feedrecord, "datetime", type("T", (), {"now": staticmethod(lambda: __import__("datetime").datetime(2026, 1, 2))}))
    for _ in range(2):
        recorder = FeedRecorder(tmp_path, wide=False)
        assert recorder.start()[0]
        send(recorder, 3)
        recorder.stop()
        assert recorder.join(3.0)
    assert sorted(p.name for p in tmp_path.iterdir()) == ["CleanFeed-20260102-000000-2.mp4", "CleanFeed-20260102-000000.mp4"]


def test_nothing_arrives_nothing_is_written(tmp_path: Path) -> None:
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    recorder.stop()
    assert recorder.join(3.0) and recorder.stats().state == "empty" and not list(tmp_path.iterdir())


class Disk(feedrecord.FileIO):
    """A disk that can stall or fill up."""

    go = threading.Event()
    room = 1 << 40

    def write(self, data) -> int:
        self.go.wait(10)
        left = self.room - self.tell()
        if left <= 0:
            raise OSError(28, "No space left on device")
        return super().write(data[:left] if len(data) > left else data)


def test_a_stalled_disk_costs_pictures_of_the_file_only(clock, tmp_path: Path, monkeypatch) -> None:
    monkeypatch.setattr(Disk, "go", threading.Event())
    monkeypatch.setattr(feedrecord, "FileIO", Disk)
    monkeypatch.setattr(feedrecord, "QUEUE_BYTES", 100_000)
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    send(recorder, 60)
    assert wait(lambda: not recorder._queue)  # the writer has them, and hangs on the disk
    began = time.monotonic()
    send(recorder, 400, first=60)
    assert time.monotonic() - began < 1.0  # the relay's thread did not wait
    assert recorder.stats().lost > 0
    Disk.go.set()
    assert wait(lambda: not recorder._queue)
    send(recorder, 60, first=480)
    recorder.stop()
    assert recorder.join(3.0) and recorder.stats().state == "saved"
    got = by_index(recorder.stats().path.read_bytes())
    numbers = [number(d) for *_, d in got]
    gaps = [(a, b) for a, b in zip(numbers, numbers[1:]) if b != a + 1]
    assert gaps == [(gaps[0][0], 480)] and [k for _, _, k, d in got if number(d) == 480] == [True]
    lost = 480 - gaps[0][0]
    assert got[numbers.index(480)][0] - got[numbers.index(480) - 1][0] > 1001  # the gap takes time in the file
    assert lost > 100


@pytest.mark.parametrize("room", [40_000, 40_007, 55_000])
def test_a_full_disk_ends_the_recording_and_leaves_what_plays(clock, tmp_path: Path, monkeypatch, room: int) -> None:
    Disk.go.set()
    monkeypatch.setattr(Disk, "room", room)
    monkeypatch.setattr(feedrecord, "FileIO", Disk)
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    send(recorder, 300)
    assert recorder.join(3.0)
    end = recorder.stats()
    assert (end.state, end.why) == ("saved", "The disk is full.") and end.size <= room
    data = end.path.read_bytes()
    got = by_index(data) if boxes(data)[1][0] == b"mdat" else by_fragments(data)
    assert len(got) >= 60 and [number(d) for *_, d in got] == list(range(len(got)))
    assert boxes(data)[-1][2] == len(data) == end.size  # no half fragment is left behind
    assert end.seconds == pytest.approx(len(got) * STEP)


def test_the_recording_ends_while_there_is_room_for_the_index(clock, tmp_path: Path, monkeypatch) -> None:
    free = [feedrecord.DISK_RESERVE + 1]
    monkeypatch.setattr(feedrecord.shutil, "disk_usage", lambda _p: shutil._ntuple_diskusage(1, 1, free[0]))
    monkeypatch.setattr(feedrecord, "SYNC_EVERY", -1.0)
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    send(recorder, 100)
    assert wait(lambda: recorder.stats().size > 0)
    free[0] = feedrecord.DISK_RESERVE
    send(recorder, 60, first=120)
    assert recorder.join(3.0) and recorder.stats().why == "The disk is almost full."
    assert by_index(recorder.stats().path.read_bytes())
    ok, why = FeedRecorder(tmp_path, wide=False).start()
    assert not ok and "almost full" in why


def test_a_folder_that_cannot_be_used_is_named(tmp_path: Path) -> None:
    (tmp_path / "file").write_bytes(b"")
    ok, why = FeedRecorder(tmp_path / "file" / "x", wide=False).start()
    assert not ok and str(tmp_path / "file" / "x") in why


def test_a_header_the_app_cannot_read_ends_the_recording_with_a_reason(clock, tmp_path: Path) -> None:
    recorder = FeedRecorder(tmp_path, wide=False)
    assert recorder.start()[0]
    recorder.add(picture(0, True), True, {7: CODE + b"\x67\x64", 8: CODE + PPS})
    recorder.stop()
    assert recorder.join(3.0) and recorder.stats().state == "failed" and recorder.stats().why


# ------------------------------------------------------------------ the page


def test_the_card_says_what_the_recording_does() -> None:
    m = connected(feed=True)
    assert flow.record_card(m).action == "feed_record" and flow.record_card(m).enabled
    assert not flow.record_card(connected(feed_rec=RecordStats("saved", path=Path("a.mp4")))).enabled  # the feed is off
    m.feed_rec = RecordStats("recording", 3723.9, 84_000_000, Path("x/a.mp4"))
    card = flow.record_card(m)
    assert (card.title, card.sub, card.action) == ("Recording 1:02:03", "a.mp4, 84 MB", "feed_record_stop")
    m.feed_rec = RecordStats("saving", 3, 1, Path("a.mp4"))
    assert not flow.record_card(m).enabled
    m.feed_rec = RecordStats("saved", 65, 84_000_000, Path("a.mp4"), "The disk is full.")
    assert "stopped early" in flow.record_card(m).title and "The disk is full." in flow.record_card(m).sub
    m.feed_rec = RecordStats("saved", 65, 84_000_000, Path("a.mp4"), lost=4)
    assert "too slow" in flow.record_card(m).sub and "1:05" in flow.record_card(m).sub
    for state in ("waiting", "empty", "failed"):
        m.feed_rec = RecordStats(state, why="Because.")
        assert flow.record_card(m).title
    m.stream = "live"
    assert flow.allowed(m, "feed_record") and flow.allowed(m, "feed_record_stop")


class Relay:
    running, recorder = True, None

    def stats(self):
        return cleanfeed.FeedStats()

    def stop(self) -> None:
        if self.recorder is not None:
            self.recorder.stop()


@pytest.fixture
def app(monkeypatch, tmp_path: Path, clock):
    from openn3display import app as app_mod

    monkeypatch.setattr(app_mod, "CLIPS_DIR", tmp_path)
    fake = headless_app()
    fake._feed_relay = Relay()
    fake.m.feed, fake.m.live = True, Live(True, "R1", 5658, False, -40)
    return fake


def test_the_button_records_and_the_result_stays_on_the_page(app, tmp_path: Path) -> None:
    app._on_feed_record()
    recorder = app._feed_relay.recorder
    assert recorder is app._feed_recorder and app.m.feed_rec.state == "waiting"
    app._on_feed_record()  # a second click
    assert app._feed_recorder is recorder
    send(recorder, 40)
    app._show_recording()
    assert app.m.feed_rec.state == "recording"
    app._on_feed_record_stop()
    assert recorder.join(3.0)
    app._show_recording()
    assert app.m.feed_rec.state == "saved" and app._feed_recorder is None and app._feed_relay.recorder is None
    assert app.m.feed and len(list(tmp_path.iterdir())) == 1  # the feed goes on


def test_a_feed_that_ends_completes_the_recording(app) -> None:
    app._on_feed_record()
    recorder = app._feed_recorder
    send(recorder, 40)
    app._feed_drop()
    assert recorder.join(3.0)
    app._show_recording()
    assert app.m.feed_rec.state == "saved" and by_index(app.m.feed_rec.path.read_bytes())


def test_a_relay_that_has_just_ended_does_not_leave_a_recording_waiting(app) -> None:
    app._feed_relay.running = False
    app._on_feed_record()
    assert app._feed_recorder.join(3.0)


def test_closing_the_app_waits_for_the_file(app) -> None:
    steps = []
    app.after = lambda _ms, _fn: steps.append("wait")
    app.destroy = lambda: steps.append("closed")
    app._close_by = time.monotonic() + 45
    app._on_feed_record()
    app._wait_closed()
    recorder = app._feed_recorder
    recorder.stop()
    assert recorder.join(3.0)
    app._wait_closed()
    assert steps == ["wait", "closed"]
