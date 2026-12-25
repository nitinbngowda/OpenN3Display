# SPDX-License-Identifier: GPL-3.0-or-later
"""Clean Feed on the PC: the relay, the page's wording, and the goggles' side through a POSIX shell.

Everything here runs on Windows. The sink inside the goggles has its own tests in test_usb_stream.py.
"""

from __future__ import annotations

import ast
import socket
import time
from pathlib import Path

import pytest
from fake_app import headless_app

from openn3display import analog, cleanfeed, flow
from openn3display.cleanfeed import FeedRelay, parameter_sets, split_units, unit_kinds
from openn3display.flow import Live, Model

ROOT = Path(__file__).resolve().parents[1]
AUD = b"\x00\x00\x00\x01\x09\xf0"
SPS = b"\x00\x00\x00\x01\x67\x64\x00\x1f"
PPS = b"\x00\x00\x00\x01\x68\xee\x3c\x80"


def picture(n: int, key: bool = False, size: int = 40) -> bytes:
    body = bytes([0x65 if key else 0x41]) + bytes([n & 0x7F | 0x80]) * size
    return (SPS + PPS if key else b"") + b"\x00\x00\x00\x01" + body + AUD


def test_units_are_cut_at_the_delimiter_however_the_bytes_arrive() -> None:
    stream = picture(0, True) + picture(1) + picture(2)
    for step in (1, 7, 50, len(stream)):
        units, rest = [], b""
        for at in range(0, len(stream), step):
            found, rest = split_units(rest + stream[at : at + step])
            units += found
        assert units == [picture(0, True), picture(1), picture(2)] and rest == b""
    assert unit_kinds(picture(0, True)) == {7, 8, 5, 9} and unit_kinds(picture(1)) == {1, 9}
    assert parameter_sets(picture(0, True)) == {7: SPS, 8: PPS}


class Goggles:
    """What adb forward gives the relay: a local port that sends the stream."""

    def __init__(self) -> None:
        self.server = socket.socket()
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(1)
        self.port = self.server.getsockname()[1]
        self.conn: socket.socket | None = None

    def accept(self) -> None:
        self.conn, _ = self.server.accept()

    def send(self, data: bytes) -> None:
        assert self.conn is not None
        self.conn.sendall(data)

    def close(self) -> None:
        for s in (self.conn, self.server):
            if s is not None:
                s.close()


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@pytest.fixture
def link():
    goggles = Goggles()
    relay = FeedRelay(link=goggles.port, port=free_port(), lag=200_000)
    ok, why = relay.start()
    assert ok, why
    goggles.accept()
    yield goggles, relay
    relay.stop()
    goggles.close()


def wait(done, seconds: float = 3.0) -> bool:
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if done():
            return True
        time.sleep(0.01)
    return False


def read(sock: socket.socket, size: int) -> bytes:
    sock.settimeout(3.0)
    got = b""
    while len(got) < size:
        chunk = sock.recv(size - len(got))
        if not chunk:
            break
        got += chunk
    return got


def test_a_player_that_joins_late_starts_at_a_key_picture(link) -> None:
    goggles, relay = link
    goggles.send(picture(0, True) + picture(1))
    assert wait(lambda: relay.stats().frames == 2)
    player = socket.create_connection(("127.0.0.1", relay._port))
    assert wait(lambda: relay.stats().viewers == 1)
    goggles.send(picture(2) + picture(3))  # not decodable without the key picture: held back
    goggles.send(picture(4, True) + picture(5))
    want = picture(4, True) + picture(5)
    assert read(player, len(want)) == want
    player.close()
    goggles.send(picture(6))
    assert wait(lambda: relay.stats().viewers == 0)
    assert relay.running  # a player leaving does not end the feed


def test_a_key_picture_without_its_own_headers_gets_the_last_ones(link) -> None:
    goggles, relay = link
    bare = b"\x00\x00\x00\x01\x65" + b"\x88" * 30 + AUD
    goggles.send(picture(0, True))
    assert wait(lambda: relay.stats().frames == 1)
    player = socket.create_connection(("127.0.0.1", relay._port))
    assert wait(lambda: relay.stats().viewers == 1)
    goggles.send(bare)
    assert read(player, len(SPS + PPS + bare)) == SPS + PPS + bare
    player.close()


def test_a_player_that_stops_reading_loses_pictures_not_the_feed(link) -> None:
    goggles, relay = link
    slow = socket.socket()
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    slow.connect(("127.0.0.1", relay._port))
    quick = socket.create_connection(("127.0.0.1", relay._port))
    assert wait(lambda: relay.stats().viewers == 2)
    units = [picture(n, n % 30 == 0, size=20000) for n in range(240)]
    sent, got_quick = b"", bytearray()
    quick.settimeout(3.0)
    for unit in units:  # far more than the slow player's socket and its lag hold
        goggles.send(unit)
        sent += unit
        while len(got_quick) < len(sent):  # the quick player keeps up, picture by picture
            got_quick += quick.recv(1 << 16)
    assert bytes(got_quick) == sent  # it got every byte, in step
    assert relay.dropped > 0 and relay.running
    # What the slow one gets is whole units, and after a gap it starts again at a key picture.
    got = b""
    slow.settimeout(0.5)
    try:
        while True:
            chunk = slow.recv(1 << 20)
            if not chunk:
                break
            got += chunk
    except (TimeoutError, socket.timeout):
        pass
    units, _rest = split_units(got)
    numbers = [u[u.index(b"\x00\x00\x00\x01", 16 if 7 in unit_kinds(u) else 0) + 5] & 0x7F for u in units]
    assert numbers and numbers[0] == 0
    for before, after in zip(numbers, numbers[1:]):
        assert after == before + 1 or (after % 30 == 0 and after > before)
    slow.close()
    quick.close()


def test_players_stay_through_a_break_and_go_on_with_the_next_stream(link) -> None:
    goggles, relay = link
    player = socket.create_connection(("127.0.0.1", relay._port))
    leaver = socket.create_connection(("127.0.0.1", relay._port))
    assert wait(lambda: relay.stats().viewers == 2)
    goggles.send(picture(0, True) + picture(1) + b"\x00\x00\x00\x01\x41half a pic")
    want = picture(0, True) + picture(1)
    assert read(player, len(want)) == want
    assert relay.stats().fps == 2 and relay.stats().mbps > 0
    goggles.conn.close()
    assert wait(lambda: not relay.linked)
    leaver.close()
    assert wait(lambda: relay.stats().viewers == 1)  # noticed without pictures, too
    assert relay.running
    assert relay.connect() and relay.linked
    goggles.accept()
    pal = picture(3, True).replace(SPS, SPS[:-1] + b"\x28")  # another size
    goggles.send(picture(2) + pal + picture(4))
    want = pal + picture(4)
    assert read(player, len(want)) == want
    player.close()


def test_a_stopped_relay_takes_no_new_stream(link) -> None:
    goggles, relay = link
    port = relay._port
    relay.stop()
    assert not relay.connect() and not relay.linked and not relay.running
    with pytest.raises(OSError):  # the PC's port is free again
        socket.create_connection(("127.0.0.1", port), timeout=0.5)


def test_start_explains_a_busy_port_and_silent_goggles() -> None:
    taken = socket.socket()
    taken.bind(("127.0.0.1", 0))
    taken.listen(1)
    ok, why = FeedRelay(link=free_port(), port=taken.getsockname()[1]).start()
    assert not ok and "in use" in why
    taken.close()
    port = free_port()
    ok, why = FeedRelay(link=free_port(), port=port).start()
    assert not ok and "didn't answer" in why
    with socket.socket() as again:  # nothing was left listening
        again.bind(("127.0.0.1", port))


# ------------------------------------------------------------------ the page


def connected(**more) -> Model:
    m = Model()
    m.goggles = object()  # type: ignore[assignment]
    for key, value in more.items():
        setattr(m, key, value)
    return m


def test_the_button_says_what_is_missing() -> None:
    name = cleanfeed.FEED_NAME
    assert not flow.feed_hero(Model()).enabled and "Connect" in flow.feed_hero(Model()).sub
    off = flow.feed_hero(connected())
    assert not off.enabled and "Start Analog first" in off.sub
    ready = flow.feed_hero(connected(live=Live(True, "R1", 5658, False, -40)))
    assert ready.enabled and (ready.button, ready.action) == (f"Start {name}", "feed")
    on = flow.feed_hero(connected(live=Live(True, "R1", 5658, False, -40), feed=True, feed_wide=True))
    assert on.enabled and (on.button, on.action) == (f"Stop {name}", "feed_stop") and "16:9" in on.sub
    busy = flow.feed_hero(connected(live=Live(True, "R1", 5658, False, -40), analog_busy="feed"))
    assert not busy.enabled


def test_the_name_lives_in_one_place() -> None:
    from pathlib import Path

    src = Path(cleanfeed.__file__).parent
    for path in src.rglob("*.py"):
        if path.name != "cleanfeed.py":
            words = [n.value for n in ast.walk(ast.parse(path.read_text(encoding="utf-8")))
                     if isinstance(n, ast.Constant) and isinstance(n.value, str)]
            assert not [w for w in words if cleanfeed.FEED_NAME in w], path.name
    from openn3display import app

    assert cleanfeed.FEED_NAME in app.PAGES and app.PAGES.index(cleanfeed.FEED_NAME) == app.PAGES.index("Stream") + 1


def test_the_obs_steps_carry_the_address_the_relay_serves() -> None:
    text = " ".join(flow.FEED_OBS)
    assert f"tcp://127.0.0.1:{cleanfeed.PC_PORT}" in text and "h264" in text and cleanfeed.PLAYER_OPTIONS in text
    assert "Reconnect Delay" in text  # OBS waits 10 s by default after the feed ends or before it starts
    cmd = cleanfeed.player_command("ffplay", wide=True)
    assert cmd[-1] == cleanfeed.ADDRESS and "setpts=0,setdar=16/9" in cmd
    assert "setpts=0,setdar=4/3" in cleanfeed.player_command("ffplay", wide=False)


# ------------------------------------------------------------------ the goggles' side

# The worker in a shell: it reports like n3_feed does. /proc/<pid>/comm is answered from a file.
WORKER = """#!/bin/sh
[ "$1" = --avc-stream ] || exit 2
cd "$(dirname "$0")/../../local/tmp/odji" || exit 3
printf 'feed_pid=%s\\nfeed_state=%s\\n' 4242 "$(cat will 2>/dev/null || echo live)" > feed.status
echo "$@" > asked
"""
STUBS = """
pgrep() {{ {session}; }}
kill() {{ echo "$@" >> killed; rm -f comm; }}
cat() {{ case "$1" in /proc/4242/comm) command cat comm 2>/dev/null ;; *) command cat "$@" ;; esac; }}
"""


@pytest.fixture
def feed(ctl, goggles, monkeypatch):
    run = goggles.path("/data/local/tmp/odji")
    home = goggles.path("/data/dji/analog")
    home.mkdir(parents=True, exist_ok=True)
    (home / "n3_analog_disp").write_bytes(WORKER.encode())
    (home / "n3_analog_disp").chmod(0o755)
    (home / "n3_analog_launcher.sh").write_bytes((ROOT / "device/prebuilt/analog/n3_analog_launcher.sh").read_bytes())
    (home / "analog.conf").write_bytes(b"aspect169=1\n")
    state = {"session": "return 0", "forwards": []}

    def shell(cmd: str, timeout: float = 20.0):
        return goggles.shell(STUBS.format(session=state["session"]) + cmd, timeout)

    monkeypatch.setattr(ctl, "_has_adb", lambda: True)
    monkeypatch.setattr(ctl.dev, "shell", shell)
    monkeypatch.setattr(ctl.dev, "setup_usb_forward", lambda a, b: (state["forwards"].append((a, b)), (True, ""))[1])
    monkeypatch.setattr(ctl.dev, "remove_usb_forward", lambda a: state["forwards"].append(("remove", a)))
    return ctl, run, state


def test_start_runs_the_worker_and_brings_its_port_to_the_pc(feed) -> None:
    ctl, run, state = feed
    ok, msg = ctl.start_feed()
    assert ok and msg == "wide"  # analog.conf says the camera is 16:9
    assert (run / "asked").read_text().split() == ["--avc-stream", "1", str(cleanfeed.DEVICE_PORT)]
    assert state["forwards"] == [(cleanfeed.LINK_PORT, cleanfeed.DEVICE_PORT)]


@pytest.mark.parametrize("state_word,says", [
    ("error:recording", "recording to MP4"), ("error:encoder", "encoder didn't start"),
    ("error:no session", "Start Analog first"), ("ended:no picture", "stopped sending pictures"),
    ("something new", "didn't start the feed"),
])
def test_start_says_why_the_goggles_refused(feed, state_word, says) -> None:
    ctl, run, state = feed
    (run / "will").write_bytes(state_word.encode())
    ok, msg = ctl.start_feed()
    assert not ok and says in msg
    assert state["forwards"] == []  # no port is opened for a feed that isn't there


def test_start_needs_analog_and_files_that_know_the_feed(feed, goggles) -> None:
    ctl, run, state = feed
    state["session"] = "return 1"
    ok, msg = ctl.start_feed()
    assert not ok and msg == "Analog isn't running. Start Analog first." and not (run / "asked").exists()
    state["session"] = "return 0"
    goggles.path("/data/dji/analog/n3_analog_launcher.sh").write_bytes(b"# an older launcher\n")
    ok, msg = ctl.start_feed()
    assert not ok and "older than this app" in msg and not (run / "feed.status").exists()


def test_a_second_start_uses_the_worker_that_is_running(feed) -> None:
    ctl, run, _state = feed
    assert ctl.start_feed()[0]
    (run / "comm").write_bytes(b"n3_feed\n")
    (run / "asked").unlink()
    assert ctl.start_feed()[0] and not (run / "asked").exists()


def test_stop_ends_only_the_feed_worker_and_reports_how_it_ended(feed) -> None:
    ctl, run, state = feed
    assert ctl.start_feed()[0]
    (run / "comm").write_bytes(b"n3_feed\n")
    ok, why = ctl.stop_feed()
    assert ok and why == "" and (run / "killed").read_text().split() == ["4242"]
    assert not (run / "feed.status").exists() and ("remove", cleanfeed.LINK_PORT) in state["forwards"]
    # The pid in an old status file may belong to another program by now: it is left alone.
    (run / "killed").unlink()
    (run / "feed.status").write_bytes(b"feed_pid=4242\nfeed_state=ended:no picture\n")
    (run / "comm").write_bytes(b"dji_glasses\n")
    ok, why = ctl.stop_feed()
    assert ok and why == analog.FEED_PROBLEMS["ended:no picture"] and not (run / "killed").exists()


@pytest.mark.parametrize("preset,refused", [("auto", True), ("mp4", True), ("mp4-osd", True), ("avi", False)])
def test_mp4_recording_waits_for_the_feed_and_avi_does_not(feed, goggles, preset, refused) -> None:
    ctl, run, _state = feed
    launcher = goggles.path("/data/dji/analog/n3_analog_launcher.sh")
    launcher.write_bytes(b"# dvr.request\n")
    (run / "avc.status").write_bytes(b"recording=0\n")
    (run / "feed.status").write_bytes(b"feed_pid=4242\nfeed_state=live\n")
    (run / "comm").write_bytes(b"n3_feed\n")
    card = ("stat() { case \"$3\" in */sdcard0) echo 12 ;; */media_rw) echo 7 ;; esac; }\n"
            "sleep() { [ ! -e dvr.request ] || { rm -f dvr.request; echo recording=1 > avc.status; }; }\n")
    inner = ctl.dev.shell
    ctl.dev.shell = lambda cmd, timeout=20.0: inner(card + cmd, timeout)
    ok, msg = ctl.set_dvr("start", preset)
    if refused:
        assert not ok and msg == f"{cleanfeed.FEED_NAME} is using the goggles' encoder. Stop it to record."
        assert not (run / "dvr.request").exists() and (run / "avc.status").read_bytes() == b"recording=0\n"
    else:
        assert ok, msg
    # Stopping a recording is never refused.
    (run / "avc.status").write_bytes(b"recording=1\n")
    ok, msg = ctl.set_dvr("stop", preset)
    assert "encoder" not in msg


# ------------------------------------------------------------------ the window's logic


class Relay:
    """A relay whose goggles' end the test takes away and gives back."""

    running, linked, recorder, stopped = True, True, None, False

    def stats(self):
        return cleanfeed.FeedStats()

    def connect(self) -> bool:
        self.linked = True
        return True

    def stop(self) -> None:
        self.stopped = True


@pytest.fixture
def window(monkeypatch):
    from openn3display import app as app_mod

    app = headless_app()
    app._feed_relay = Relay()
    app._analog = type("Page", (), {"choose": lambda *a: None})()
    app.m.feed, app.m.goggles, app.m.live = True, object(), Live(True, "R1", 5658, False, -40)
    app.calls, app.answers, app.clock = [], [], [100.0]

    class Ctl:
        def __init__(self, cfg, on_log=None) -> None: ...

        def stop_feed(self):
            app.calls.append("stop")
            return True, "The camera changed between NTSC and PAL."

        def start_feed(self):
            app.calls.append("start")
            return app.answers.pop(0) if app.answers else (True, "wide")

    def now(self, name, work):
        work()
        return True

    monkeypatch.setattr(app_mod, "AnalogController", Ctl)
    monkeypatch.setattr(app_mod, "last_line", lambda text: text)
    monkeypatch.setattr(app_mod.DeviceTaskRunner, "submit_background", now)
    monkeypatch.setattr(app_mod.time, "monotonic", lambda: app.clock[0])

    def look(seconds: float = 0.0) -> None:
        app.clock[0] += seconds
        app._follow_feed(app._feed_relay)

    app.look = look
    return app


def test_a_change_of_video_system_starts_the_goggles_end_again(window) -> None:
    window.look()
    assert window.calls == [] and window.m.feed_wait is None
    window._feed_relay.linked = False
    window.look()
    assert window.calls == ["stop", "start"] and window._feed_relay.linked and window.m.feed_wide
    window.look()
    assert window.m.feed and window.m.feed_wait is None and not window.m.notices


def test_the_feed_waits_for_analog_and_for_the_cable(window) -> None:
    relay, live, goggles = window._feed_relay, window.m.live, window.m.goggles
    for lose in ("analog", "cable"):
        relay.linked = False
        window._show_live(Live(), True) if lose == "analog" else window._forget_goggles()
        window.look(10)
        assert window.calls == [] and window.m.feed and not relay.stopped
        hero = flow.feed_hero(window.m)
        assert "waiting" in hero.title and hero.action == "feed_stop" and hero.enabled
        assert ("Analog is closed" if lose == "analog" else "not connected") in hero.sub
        window.m.goggles, window.m.live = goggles, live
        window.look()
        window.look()
        assert window.calls == ["stop", "start"] and window.m.feed_wait is None
        window.calls.clear()


def test_a_pulled_cable_is_no_fault(window) -> None:
    """The page may still count the goggles as connected while ADB is already gone."""
    window._feed_relay.linked = False
    window.answers = [(False, analog.FEED_NO_ADB)] * 5
    for _ in range(5):
        window.look(analog_retry())
    assert window.m.feed and not window._feed_relay.stopped and not window.m.notices


def test_no_camera_is_asked_again_and_a_real_fault_is_not_for_ever(window) -> None:
    relay = window._feed_relay
    relay.linked = False
    no_camera = analog.FEED_PROBLEMS["error:no picture"]
    window.answers = [(False, no_camera)] * 5
    for _ in range(5):
        window.look(analog_retry())
    window.look(1)  # not before its time
    assert window.calls.count("start") == 5 and window.m.feed and no_camera in flow.feed_hero(window.m).sub
    window.answers = [(False, "The encoder is broken.")] * 9
    for _ in range(3):
        window.look(analog_retry())
    assert not window.m.feed and relay.stopped and window._feed_relay is None
    assert window.m.notices[cleanfeed.FEED_NAME].text == "The encoder is broken."


def test_a_relay_that_died_ends_the_feed(window) -> None:
    window._feed_relay.running = window._feed_relay.linked = False
    window.look()
    assert not window.m.feed and window.calls == [] and "Start it again" in window.m.notices[cleanfeed.FEED_NAME].text


def analog_retry() -> float:
    from openn3display.app import FEED_RETRY_S

    return FEED_RETRY_S + 0.1


def test_stop_while_waiting_needs_no_goggles(window) -> None:
    relay = window._feed_relay
    relay.linked = False
    window._forget_goggles()
    window._on_feed_stop()
    assert not window.m.feed and relay.stopped and window.calls == [] and not window.m.notices


def test_stop_during_a_new_start_leaves_nothing_on_the_goggles(window) -> None:
    window._feed_relay.linked = False

    class Answers(list):
        def pop(self, _i):
            window._feed_drop()  # the click comes while the goggles are starting it
            return True, ""

    window.answers = Answers([1])
    window.look()
    assert window.calls == ["stop", "start", "stop"] and not window.m.feed
