# SPDX-License-Identifier: GPL-3.0-or-later
"""Which screen to show, and its wording, for a given state. No Tk and no device access."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Literal

from . import __version__, package_check
from .cleanfeed import ADDRESS, FEED_NAME, PLAYER_OPTIONS
from .feedrecord import RecordStats
from .install import MIN_BATTERY, Goggles, Outcome, Step
from .stream_checks import ANALOG_IS_ON, CHECKS
from .update import version_key
from .usb_state import UsbState

# Shown above "Update now": what the goggles get, newest version first. Every release needs an entry
# (tests/test_flow.py checks it); () means there is nothing new on the goggles.
WHATS_NEW: dict[str, tuple[str, ...]] = {
    "0.7.0": (
        "Lower latency: under 30 ms on average in our test",
        "Four antennas at 20 MHz, now the default",
        "Records with DJI's own recorder",
        "The joystick's directions are the right way round",
    ),
    "0.6.3": (
        "Smoother picture with less delay",
        "Cleaner picture on a weak signal",
    ),
    "0.6.2": ("New, simpler goggles screen and menu", "Stronger colors by default"),
    "0.6.1": ("Fewer lines and color bands with four antennas",),
    "0.6.0": ("Receives with all four antennas", "20 MHz bandwidth can be chosen in the goggles menu"),
    "0.5.0": (
        "Less delay on fast motion",
        "Fixes starts that failed without a USB cable",
        "Brightness, contrast and sharpness in the goggles menu",
    ),
    "0.4.2": (),
    "0.4.1": ("Color stays on with a weaker signal", "Tries again by itself when the receiver doesn't start"),
    "0.4.0": (
        "New menu on the goggles that finds your channel",
        "Record to the SD card in the goggles",
        "Faster start and far fewer dashed lines",
    ),
}
MAX_NEWS = 4  # lines on the card
SUPPORTED_FIRMWARE = "01.00.0900"
LAST_WITH_OLD_SETTINGS = "0.6.3"  # what the goggles saved up to here is dropped once (n3_conf.h, conf_start_fresh)
KEPT = "The DJI screen stayed on. Nothing was changed on the goggles."
UNCHANGED = "Nothing has been changed on the goggles."
PENDING = "An earlier install or update is still unfinished on the goggles. The app sorts that out first."

Button = tuple[str, str, str]  # text, action, kind ("main", "ghost", "danger")


@dataclass(frozen=True)
class Row:
    mark: str  # done, now, todo, bad, warn
    title: str
    detail: str = ""
    right: str = ""
    button: tuple[str, str] | None = None


@dataclass(frozen=True)
class View:
    """One full-height card: heading, then whichever parts are set, then buttons."""

    title: str
    sub: str = ""
    step: int | None = None  # progress bar: 0 to 3, or 4 for "All done"
    rows: tuple[Row, ...] = ()
    numbers: tuple[str, ...] = ()
    numbers_title: str = ""
    columns: tuple[tuple[str, tuple[str, ...]], ...] = ()
    battery: int | None = None
    details: tuple[str, str] | None = None
    note: str = ""
    buttons: tuple[Button, ...] = ()


@dataclass(frozen=True)
class Side:
    """The goggles panel on the left."""

    picture: str
    name: str
    state: str
    tone: str = "sub"
    facts: tuple[str, str, str, str] | None = None  # firmware, battery, Persistent Root, Analog
    note: str = ""
    low_battery: bool = False


@dataclass(frozen=True)
class Strip:
    """A short message with up to two buttons."""

    title: str
    text: str
    buttons: tuple[tuple[str, str], ...] = ()


@dataclass(frozen=True)
class Banner:
    """The bar under the header about this app's own updates. The same on every page."""

    mark: str  # now, done, warn or update
    title: str
    text: str
    buttons: tuple[tuple[str, str, str], ...] = ()  # text, action, kind
    progress: int | None = None


@dataclass(frozen=True)
class Offer:
    title: str
    sub: str
    points: tuple[str, ...]
    button: tuple[str, str]
    note: str = ""


@dataclass(frozen=True)
class Live:
    """What Analog is doing on the goggles right now."""

    running: bool = False
    channel: str = ""
    mhz: int | None = None
    recording: bool = False
    signal_db: int | None = None


@dataclass
class Model:
    """Everything the window shows."""

    usb: UsbState = "unknown"
    zadig: bool = False  # the driver tool was opened; show what to pick in it
    goggles: Goggles | None = None
    connect: Literal["", "adb", "read", "failed"] = ""
    connect_error: str = ""
    adb_came_on: bool = False  # the failed connect got as far as reading the goggles

    setup: Literal["", "review", "battery", "install", "failed", "restart", "done"] = ""
    reinstall: bool = False
    steps: tuple[Step, ...] = ()
    marks: dict[str, str] = field(default_factory=dict)  # step key: run, done or fail
    outcome: Outcome | None = None
    old_version: str = ""
    first_time: bool = False
    restart: Literal["waiting", "starting", "ready", "no_menu"] = "waiting"
    restart_slow: bool = False
    log_tail: str = ""

    stream: Literal["", "checking", "failed", "live", "stopping"] = ""
    checks: dict[str, tuple[str, str]] = field(default_factory=dict)  # key: (run, done or fail; text)
    stream_error: str = ""
    analog_stopped: bool = False  # this start was asked to stop Analog first
    encoder: str = ""  # the one in use while streaming
    fast_ready: bool = False
    encoders: tuple[str, ...] | None = None  # None: not checked yet

    live: Live = Live()
    analog_busy: str = ""  # start, stop, bars, scan, copy, tune, record or feed
    feed: bool = False  # the Analog picture is being sent to this PC (cleanfeed.py)
    feed_wait: str | None = None  # the feed is on, but the goggles' end is gone: the last reason, or ""
    feed_wide: bool = False  # the camera is 16:9: the 640-wide picture is to be shown that wide
    feed_rec: RecordStats | None = None  # the recording of the feed on this PC, or how the last one ended
    ffplay: bool = False  # a player for the preview button was found on this PC
    pc_files: bool = False  # copying the files for use with this PC only
    uninstall: Literal["", "ask", "run"] = ""
    dji_screen: bool | None = None
    other_work: bool = False  # restoring the DJI screen, installing the driver, setting up the network
    notices: dict[str, Strip] = field(default_factory=dict)  # page: message

    # This PC app's own updates (update.py). They never touch the goggles.
    app_update: Literal["none", "checking", "available", "downloading", "ready", "failed"] = "none"
    app_new_version: str = ""
    app_notes: str = ""
    app_update_error: str = ""
    app_can_install: bool = False  # signed release for this kind of install; else only the releases page
    app_checked: bool = False  # a check found nothing newer
    app_progress: int = 0  # percent of the download
    app_later: str = ""  # Later was clicked for this version; the next start announces it again
    app_restarting: bool = False  # the helper is starting; the window closes next
    app_updated: bool = False  # this is the first start after an update

    @property
    def working(self) -> bool:
        """Something is talking to the goggles; buttons that would start more are off."""
        return bool(
            self.connect in ("adb", "read")
            or self.setup == "install"
            or self.stream in ("checking", "live", "stopping")
            or self.analog_busy
            or self.pc_files
            or self.uninstall == "run"
            or self.other_work
        )


def allowed(m: Model, action: str) -> bool:
    """Whether a button may be used now. Leaving, reading and stopping always work."""
    if action in ("home", "stream_back", "uninstall_no", "report", "stop_stream", "scan_close", "notice_close",
                  "open_logs", "open_clips", "clear_logs", "app_update_check", "app_update_later", "open_releases",
                  "feed_copy", "feed_preview", "feed_record", "feed_record_stop"):
        return True
    if action == "app_update" and (m.app_update in ("checking", "downloading") or m.app_restarting):
        return False
    if action == "app_update_stop":
        return m.stream in ("checking", "live") and not m.app_restarting
    if action == "restore":  # the way out of a hung stream or Analog session
        return not (m.setup == "install" or m.pc_files or m.uninstall == "run" or m.connect or m.other_work)
    return not m.working


def last_line(text: str, limit: int = 160) -> str:
    """The end of a tool's output usually says what went wrong. Keep one readable line."""
    lines = [ln.strip() for ln in (text or "").splitlines() if ln.strip()]
    line = lines[-1].removeprefix("• ") if lines else ""
    return line if len(line) <= limit else line[: limit - 1].rstrip() + "…"


def _is_number(version: str) -> bool:
    return version[:1].isdigit()


# ------------------------------------------------------------------ Connect


def zadig_view(*, step: int | None = None) -> View:
    return View(
        "Install the USB driver",
        "Zadig is open in its own window. Do this there:",
        step=step,
        numbers=(
            "In the Options menu, tick List All Devices.",
            "In the list, pick BULK Interface (Interface 4). Its USB ID is 2CA3 0020 04.",
            "Pick WinUSB on the right, then click Install Driver or Replace Driver.",
        ),
        rows=(Row("now", "Waiting for the driver", "The app carries on by itself."),),
        note="Leave the other interfaces alone. The goggles' network and ADB use them.",
        buttons=(("Open Zadig again", "driver", "ghost"), ("Back", "home", "ghost")),
    )


def _incomplete_app(*, step: int | None = None, note: str = "", back: str = "home") -> View:
    return View(
        "Check the PC app", package_check.INCOMPLETE, step=step, note=note,
        buttons=(("Open releases", "open_releases", "main"), ("Save report", "report", "ghost"),
                 ("Back", back, "ghost")),
    )


def connect_view(m: Model, *, guided: bool = True) -> View:
    step = 0 if guided else None
    if m.connect == "failed" and m.connect_error == package_check.INCOMPLETE:
        return _incomplete_app(step=step)
    if m.connect == "failed" and m.adb_came_on:
        return View(
            "Couldn't read the goggles",
            "Developer access is on, but the goggles stopped answering. Wait a few seconds, then try again.",
            step=step,
            note=f"{UNCHANGED} {last_line(m.connect_error)}".strip(),
            buttons=(("Try again", "connect", "main"), ("Save report", "report", "ghost")),
        )
    if m.connect == "failed":
        return View(
            "Couldn't turn on developer access",
            "The app can't read the goggles until this works. Check these on the goggles:",
            step=step,
            numbers=(
                f"Settings > About shows firmware {SUPPORTED_FIRMWARE}. Version 01.00.1000 and newer blocks access.",
                "OTG Wired Connection, on the same page, is off.",
                "Restart the goggles, wait for their menu, then plug in again.",
            ),
            note=f"{UNCHANGED} {last_line(m.connect_error)}".strip(),
            buttons=(("Try again", "connect", "main"), ("Save report", "report", "ghost")),
        )
    if m.zadig and m.usb == "needs_driver" and not m.connect:
        return zadig_view(step=step)
    found = m.usb not in ("absent", "unknown")
    driver_mark, driver_text = {
        "ready": ("done", "Ready"),
        "needs_driver": ("warn", "Missing. Opens Zadig, and the app shows what to pick."),
    }.get(m.usb, ("todo", "Checked once the goggles are found."))
    rows = [
        Row("done" if found else "now", "Find the goggles on USB", "DJI Goggles found" if found else "Looking for them"),
        Row(driver_mark, "USB driver", driver_text, "Needed" if driver_mark == "warn" else ""),
        Row("todo", "Turn on developer access (ADB)", "Starts when you click Connect."),
        Row("todo", "Read the goggles", "Firmware, battery and installed version."),
    ]
    title = "Connect your goggles"
    if m.connect:
        reading = m.connect == "read"
        rows[0] = Row("done", rows[0].title, "DJI Goggles found")
        if m.usb != "ready":
            rows[1] = Row("done", "USB driver", "Not needed while ADB is on.")
        rows[2] = Row(
            "done" if reading else "now",
            rows[2].title,
            "On" if reading else "USB disconnects for a moment. That's normal.",
        )
        rows[3] = Row("now" if reading else "todo", rows[3].title, rows[3].detail)
        return View(title, "Keep the cable plugged in.", step=step, rows=tuple(rows))
    if m.usb == "needs_driver":
        return View(
            title,
            "Windows needs a USB driver first. This is once per PC.",
            step=step,
            rows=tuple(rows),
            buttons=(("Install driver", "driver", "main"),),
        )
    if m.usb == "ready":
        return View(
            title,
            "Everything is ready on this PC. Connecting doesn't install anything.",
            step=step,
            rows=tuple(rows),
            note="ADB goes off again when the goggles restart.",
            buttons=(("Connect", "connect", "main"),),
        )
    if m.usb == "no_interface":
        rows[1] = Row("warn", "USB driver", "Turn off OTG Wired Connection in Settings > About first.", "Needed")
        return View(
            title,
            "The goggles are plugged in, but OTG Wired Connection keeps this PC from talking to them.",
            step=step,
            rows=tuple(rows),
        )
    return View(
        title,
        "Switch them on, wait for their menu, then plug them into this PC with a USB-C cable.",
        step=step,
        rows=tuple(rows),
        details=(
            "The goggles aren't found",
            "Wait until the goggles show their menu, then try another cable or port. On the goggles, "
            "OTG Wired Connection in Settings > About must be off.",
        ),
    )


# ------------------------------------------------------------------ Analog


def unsupported_view(g: Goggles) -> View:
    return View(
        "These goggles aren't supported yet",
        f"OpenN3Display needs DJI Goggles N3 with firmware {SUPPORTED_FIRMWARE}.",
        step=1,
        rows=(Row("bad", "Right goggles and firmware", last_line(g.compat.reason)),),
        note=UNCHANGED,
        buttons=(("Check again", "refresh", "main"), ("Save report", "report", "ghost")),
    )


def _install_rows(m: Model) -> tuple[Row, ...]:
    """Steps with their progress. After a failure, the reason and what never started."""
    failed = m.setup == "failed"
    rows = []
    for s in m.steps:
        mark = m.marks.get(s.key, "")
        if mark == "fail":
            rows.append(Row("bad", s.title, last_line(m.outcome.message if m.outcome else ""), "Stopped"))
        elif mark == "done":
            rows.append(Row("done", s.title, "" if failed else s.detail))
        elif mark == "run":
            rows.append(Row("now", s.title, s.detail))
        else:
            rows.append(Row("todo", s.title, "" if failed else s.detail, "Not started" if failed else ""))
    return tuple(rows)


def _failed_view(m: Model) -> View:
    out = m.outcome or Outcome(False, "")
    again = (("Try again", "install", "main"), ("Save report", "report", "ghost"), ("Back", "home", "ghost"))
    if not out.failed and out.message == package_check.INCOMPLETE:
        return _incomplete_app(step=1, note=PENDING if out.undo_pending else UNCHANGED)
    if not out.failed:
        note = PENDING if out.undo_pending else UNCHANGED
        return View("Can't start yet", last_line(out.message), step=1, note=note, buttons=again)
    if out.failed == "persist":
        title, sub = "Persistent Root wasn't changed", "Analog itself is fine and works as before."
        if out.changed:
            title = "Analog works, but Persistent Root isn't finished"
            sub = "The new Analog files are in place. Try again to finish, so Analog can start with the goggles."
    elif out.undo_pending:
        title = "The installation didn't finish" if m.first_time else "The update didn't finish"
        sub = "The goggles are between two versions. Plug them in and try again; the app sorts that out first."
    elif m.first_time:
        title, sub = "The installation didn't finish", "Your goggles are back to how they were."
    else:
        have = f"Analog {m.old_version}" if _is_number(m.old_version) else "the version they had"
        title, sub = "The update didn't finish", f"Your goggles are back on {have}."
        if out.failed == "switch":
            sub += " If Settings > Analog is missing there, restart them."
    return View(title, sub, step=2, rows=_install_rows(m), buttons=again)


def _restart_view(m: Model) -> View:
    if m.restart == "no_menu":
        return View(
            "Settings > Analog is switched off",
            "The goggles turned their Analog page off after several quick restarts. Reinstall Analog to turn it on again.",
            step=3,
            buttons=(("Continue", "home", "main"), ("Save report", "report", "ghost")),
        )
    text = "The app carries on by itself."
    if m.restart_slow:
        text = (
            "Still nothing. Check that the goggles are on and plugged in. If they are, choose Restart later, "
            "connect again and choose Repair."
        )
    return View(
        "Restart your goggles",
        "Recording to the SD card only works after this restart. It also checks that Analog starts by itself.",
        step=3,
        # With the cable in, "off" is a restart into charging mode, which can cost the goggles Analog.
        numbers=("Unplug the USB cable.", "Switch the goggles off, then on again.", "Plug the cable back in."),
        rows=(
            Row(
                "warn" if m.restart_slow else "now",
                "Waiting for your goggles to come back"
                if m.restart == "waiting"
                else "Goggles are back, Analog is starting",
                text,
            ),
        ),
        buttons=(("Restart later", "home", "ghost"),),
    )


def _done_view(m: Model) -> View:
    title, sub = "Analog is up to date", f"Your goggles now run {__version__}."
    if m.first_time:
        title, sub = "Analog is ready", f"Version {__version__} is installed and starts with your goggles."
    return View(
        title,
        sub,
        step=4,
        numbers_title="On the goggles",
        numbers=(
            "Open Settings > Analog.",
            "Pick your band and channel.",
            "Press Start Analog. Hold Back to return to O4.",
        ),
        buttons=(("Open Analog controls", "home", "main"),),
    )


def analog_view(m: Model) -> View | None:
    """The full-height card for the Analog page, or None for its normal controls."""
    g = m.goggles
    if m.setup == "install":
        back = "how they were"
        if not m.first_time:
            back = m.old_version if _is_number(m.old_version) else "the version they have now"
        return View(
            "Installing Analog" if m.first_time else "Updating Analog",
            f"Keep the goggles plugged in and switched on. If something goes wrong, they go back to {back}.",
            step=2,
            rows=_install_rows(m),
            details=("Show details", m.log_tail or "Nothing logged yet."),
        )
    if m.setup == "failed":
        return _failed_view(m)
    if m.setup == "restart":
        return _restart_view(m)
    if m.setup == "done":
        return _done_view(m)
    if g is None:
        return connect_view(m)
    if not g.compat.ok:
        return unsupported_view(g)
    if m.setup == "battery":
        need = f"They need at least {MIN_BATTERY}%, so they can't switch off halfway."
        known = g.battery is not None
        return View(
            "Charge your goggles first" if known else "Battery level unknown",
            need if known else f"The goggles haven't reported it yet. Wait a minute, then check again. {need}",
            step=1,
            battery=g.battery,
            note=PENDING if g.installed.interrupted else UNCHANGED,
            buttons=(("Check again", "refresh", "main"), ("Back", "home", "ghost")),
        )
    if m.setup == "review" or (g.action == "install" and not g.pc_only):
        buttons: tuple[Button, ...] = (("Install Analog", "install", "main"),)
        note = "You can uninstall everything later."
        if g.pc_only:
            buttons += (("Back", "home", "ghost"),)
        else:
            buttons += (("Copying the files" if m.pc_files else "Use with this PC only", "pc_only", "ghost"),)
            note = "PC only skips Persistent Root and the goggles menu. " + note
        return View(
            "Set up Analog",
            "Watch 5.8 GHz analog video on the goggles, with no PC needed after setup.",
            step=1,
            rows=tuple(Row("todo", s.title, s.detail) for s in m.steps),
            note=note,
            buttons=buttons,
        )
    return None


def whats_new(installed: str) -> tuple[str, ...]:
    """What an update adds to goggles that have version ``installed``. "" is an install too old to say."""
    have = version_key(installed)
    return tuple(line for version, lines in WHATS_NEW.items() if version_key(version) > have for line in lines)[:MAX_NEWS]


def offer(m: Model) -> Offer | None:
    """The card above the controls when there is something to update or repair."""
    g = m.goggles
    if g is None or m.live.running:
        return None
    keeps = "Keeps your channel, picture settings and recordings"
    if version_key(g.installed.version) <= version_key(LAST_WITH_OLD_SETTINGS):
        keeps = "Keeps your recordings. Channel and picture settings start fresh, this one time."
    if g.action == "update":
        have = g.installed.version
        if g.installed.state == "same":
            return Offer(
                "Update Persistent Root",
                "Its start-up script has changed. Analog itself is up to date.",
                (),
                ("Update now", "install"),
            )
        title, sub = "Update Analog", "Your goggles have an older version. No need to uninstall first."
        if have and have != __version__:
            title, sub = f"Update to {__version__}", f"Your goggles have {have}. No need to uninstall first."
        return Offer(title, sub, whats_new(have), ("Update now", "install"), keeps)
    if g.action == "repair":
        sub = "Some Analog files on the goggles are missing or damaged."
        if g.installed.state == "same":
            sub = "Persistent Root is off, so Analog doesn't start with your goggles."
        elif g.installed.interrupted:
            sub = "An earlier install or update was cut off."
        return Offer("Repair Analog", sub, (), ("Repair now", "install"), keeps)
    return None


def version_strip(m: Model) -> Strip | None:
    g = m.goggles
    if g is None or m.live.running:
        return None
    if g.action == "newer":
        return Strip(
            f"The goggles have Analog {g.installed.version}",
            f"That is newer than this app ({__version__}). Get the newest app to change it.",
            (app_update_button(m),),
        )
    if g.pc_only:
        text = "Add Persistent Root and the goggles menu to use it without one."
        # No update card here: the next start replaces the files by itself.
        if g.installed.data == "older" and version_key(g.installed.version) <= version_key(LAST_WITH_OLD_SETTINGS):
            text = "The next start updates the goggles. Their Analog settings start fresh, this one time."
        return Strip(
            "Analog runs from this PC",
            text,
            (("Set up on goggles", "review"), ("Uninstall", "uninstall")),
        )
    if g.action == "current":
        return Strip(
            f"Analog {__version__} is up to date",
            "Restart the goggles once to finish." if g.persist == "restart" else "Starts with your goggles.",
            (("Reinstall", "reinstall"), ("Uninstall", "uninstall")),
        )
    return None


def tuner_note(m: Model) -> str:
    if m.analog_busy:
        return {
            "start": "Starting. This can take up to a minute.",
            "stop": "Stopping. The DJI screen comes back.",
            "bars": "Showing color bars for a few seconds.",
            "scan": "Listening on all eight channels.",
            "copy": "Copying the last clip to this PC.",
            "tune": "Changing channel.",
            "record": "Asking the recorder.",
            "feed": f"Switching {FEED_NAME}.",
        }[m.analog_busy]
    if m.live.running:
        signal = f"Signal {m.live.signal_db} dB. ".replace("-", "−") if m.live.signal_db is not None else ""
        return signal + "Pick a channel to switch right away."
    return "Analog is off"


# ------------------------------------------------------------------ Clean Feed

FEED_SUB = ("Sends the Analog picture to this PC while you fly, without the menu and the on-screen text. "
            "Use it in OBS or any player.")
# In OBS: Sources, +, Media Source. These are the fields to fill in.
FEED_OBS = (
    "Add a Media Source and clear Local File.",
    f"Input: {ADDRESS}",
    "Input Format: h264",
    f"FFmpeg Options: {PLAYER_OPTIONS}",
    "Reconnect Delay: 1 s. Clear Restart playback when source becomes active.",
)
FEED_OBS_NOTE = ("The same settings work for NTSC and PAL. A Media Source adds 0.1 to 1 s. For the shortest delay, open the "
                 "preview and capture its window in OBS instead.")


@dataclass(frozen=True)
class FeedHero:
    """The top card of the feed's page: wording and what its button does."""

    title: str
    sub: str
    button: str
    action: str
    enabled: bool


def feed_hero(m: Model) -> FeedHero:
    if m.analog_busy == "feed":
        return FeedHero("One moment", "The goggles are switching the feed.", f"Stop {FEED_NAME}" if m.feed else
                        f"Start {FEED_NAME}", "feed_stop" if m.feed else "feed", False)
    if m.feed and m.feed_wait is not None:
        why = ("The goggles are not connected." if m.goggles is None else "Analog is closed on the goggles."
               if not m.live.running else m.feed_wait or "The picture from the goggles stopped.")
        return FeedHero(f"{FEED_NAME} is waiting", f"{why} It goes on by itself, and players can stay connected.",
                        f"Stop {FEED_NAME}", "feed_stop", True)
    if m.feed:
        shape = "16:9" if m.feed_wide else "4:3"
        return FeedHero(f"{FEED_NAME} is on",
                        f"The picture is 640 wide, as received, and meant to be shown {shape}. "
                        "The goggles do not record while the USB cable is in; record here instead.",
                        f"Stop {FEED_NAME}", "feed_stop", True)
    if m.goggles is None:
        return FeedHero(FEED_NAME, "Connect the goggles first.", f"Start {FEED_NAME}", "feed", False)
    if not m.live.running:
        return FeedHero(FEED_NAME, "Start Analog first, on the Analog page. " + FEED_SUB, f"Start {FEED_NAME}", "feed",
                        False)
    return FeedHero(FEED_NAME, FEED_SUB, f"Start {FEED_NAME}", "feed", not m.working)


@dataclass(frozen=True)
class RecordCard:
    """The feed's recording on this PC: wording and what its button does."""

    title: str
    sub: str
    button: str
    action: str
    enabled: bool = True
    tone: str = ""  # "red" while it records, "amber" when something went wrong


def _clock(seconds: float) -> str:
    s = int(seconds)
    return f"{s // 3600}:{s // 60 % 60:02}:{s % 60:02}" if s >= 3600 else f"{s // 60}:{s % 60:02}"


def record_card(m: Model) -> RecordCard:
    r = m.feed_rec
    start = ("Record", "feed_record", m.feed)
    if r is None:
        return RecordCard("Record on this PC", "Saves the picture as an MP4 in your Videos folder, under OpenN3Display. "
                          "Players and OBS keep running.", *start)
    file = f"{r.path.name}, {r.size / 1e6:.0f} MB" if r.path else ""
    slow = " The disk was too slow at times, so pictures are missing." if r.lost else ""
    if r.state == "waiting" and r.files:
        return RecordCard("The recording waits for the picture", f"It goes on in a new file. Saved until now: {file}.",
                          "Stop recording", "feed_record_stop", tone="amber")
    if r.state == "waiting":
        return RecordCard("Recording starts in a moment", "Waiting for the next complete picture.", "Stop recording",
                          "feed_record_stop")
    if r.state == "recording":
        return RecordCard(f"Recording {_clock(r.seconds)}", file + slow if file else "Starting the file.",
                          "Stop recording", "feed_record_stop", tone="red")
    if r.state == "saving":
        return RecordCard("Saving the recording", file, "Stop recording", "feed_record_stop", False)
    if r.state == "empty":
        return RecordCard("Nothing was recorded", "No picture arrived from the goggles.", *start, "amber")
    if r.state == "failed":
        return RecordCard("The recording didn't work", r.why, *start, "amber")
    saved = f"{_clock(r.seconds)}, {file}."
    if r.files > 1:
        saved = f"{r.files} files. The last one: {saved}"
    if r.why:
        return RecordCard("The recording stopped early", f"{r.why} Saved until then: {saved}{slow}", *start, "amber")
    return RecordCard("Recording saved", saved + slow, *start, "amber" if slow else "")


# ------------------------------------------------------------------ Stream


def stream_view(m: Model) -> View | None:
    if m.stream == "checking":
        marks = {"run": "now", "done": "done", "fail": "bad"}
        return View(
            "Starting your stream",
            "The DJI screen stays on until every check has passed.",
            rows=tuple(Row(marks.get(m.checks.get(k, ("", ""))[0], "todo"), t) for k, t in CHECKS),
            buttons=(("Cancel", "stop_stream", "ghost"),),
        )
    if m.stream == "failed":
        return _stream_failed(m)
    if m.goggles is None and not m.stream:
        return connect_view(m, guided=False)
    return None


def _stream_failed(m: Model) -> View:
    bad = next((k for k, (state, _) in m.checks.items() if state == "fail"), "switch")
    why = last_line(m.checks.get(bad, ("", ""))[1] or m.stream_error)
    if bad == "adb" and why == package_check.INCOMPLETE:
        return _incomplete_app(back="stream_back")
    at = [k for k, _ in CHECKS].index(bad)
    rows = tuple(
        Row("done", t) if i < at else Row("bad", t, why, "Stopped") if i == at else Row("todo", t, "", "Not started")
        for i, (_, t) in enumerate(CHECKS)
    )
    main = ("Check again", "stream", "main")
    again = ("Try again", "stream", "ghost")
    report = ("Save report", "report", "ghost")
    back = ("Back", "stream_back", "ghost")
    encoder_sub = "Update your graphics card's driver, then check again."
    if m.encoders:
        encoder_sub = "Set Encoder to Automatic, then check again."
    kept = "Analog was stopped. The DJI screen is on." if m.analog_stopped else KEPT
    if m.analog_stopped:
        analog = ("Analog didn't stop cleanly", "Restart the goggles, then check again.", "", (main, report, back))
    elif why == ANALOG_IS_ON:
        analog = (
            "Analog is running on the goggles",
            "Only one of them can use the screen.",
            "Analog is still on. Nothing was changed on the goggles.",
            (("Stop Analog and stream", "swap_to_stream", "main"), ("Cancel", "stream_back", "ghost")),
        )
    else:
        analog = (
            "Couldn't check whether Analog is running",
            "The goggles didn't answer. Wait a few seconds, then check again.",
            KEPT,
            (main, report, back),
        )
    title, sub, note, buttons = {
        "usb": (
            "The goggles aren't connected",
            "Switch them on, wait for their menu, then plug them in.",
            kept,
            (main, back),
        ),
        "adb": (
            "Couldn't turn on developer access",
            "Restart the goggles, wait for their menu, then plug in again.",
            kept,
            (main, report, back),
        ),
        "compat": (
            "These goggles aren't supported yet",
            f"Streaming needs DJI Goggles N3 with firmware {SUPPORTED_FIRMWARE}.",
            kept,
            (main, report, back),
        ),
        "analog": analog,
        "encoder": ("The video encoder doesn't work", encoder_sub, kept, (main, report, back)),
        "network": (
            "The fast connection isn't answering",
            "Plug and play works right now and is about 10 ms slower.",
            kept,
            (("Use plug and play", "stream_plug", "main"), again, back),
        ),
        "switch": (
            "The stream stopped",
            "The app asked the goggles to show the DJI screen again.",
            "",
            (("Try again", "stream", "main"), report, back),
        ),
    }[bad]
    return View(title, sub, rows=rows, note=note, buttons=buttons)


# ------------------------------------------------------------------ Device

ENCODER_NAMES = {
    "dxgi-nvenc": "NVIDIA, direct capture",
    "d3d11-nvenc": "NVIDIA, D3D11",
    "nvenc-cpu": "NVIDIA, through the CPU",
    "qsv-zc": "Intel",
    "amf-d3d11": "AMD",
    "testsrc2": "Test picture",
}


def card_maker(m: Model) -> str:
    """Maker of the graphics card that encodes, or "" if none was found (or looked for)."""
    return ENCODER_NAMES[m.encoders[0]].split(",")[0] if m.encoders else ""


def mbps(rate: str) -> str:
    """ "12M" as "12", "6500K" as "6.5"."""
    number = float(rate[:-1]) / (1 if rate[-1] in "mM" else 1000)
    return f"{number:g}"


def encoder_options(m: Model, chosen: str) -> list[tuple[str, str]]:
    """Automatic, then what works on this PC, and the chosen one even if it doesn't."""
    maker = card_maker(m)
    options = [("auto", f"Automatic ({maker} found)" if maker else "Automatic")]
    modes = list(m.encoders or ())
    if chosen != "auto" and chosen not in modes:
        modes.append(chosen)
    return options + [(mode, ENCODER_NAMES[mode]) for mode in modes]


def device_rows(m: Model) -> tuple[Row, ...]:
    g = m.goggles
    wait = "Checked when the goggles are plugged in." if m.usb in ("absent", "unknown") else "Checked once ADB is on."
    usb = {
        "ready": Row("done", "USB driver", "Ready on this PC."),
        "needs_driver": Row("warn", "USB driver", "Missing on this PC.", button=("Install", "driver")),
        "no_interface": Row("warn", "USB driver", "Turn off OTG Wired Connection on the goggles, in Settings > About."),
    }.get(m.usb, Row("todo", "USB driver", "Checked when the goggles are plugged in."))
    if g:
        adb = Row("done", "Developer access (ADB)", "On.")
    else:
        button = ("Turn on", "connect") if m.usb == "ready" else None
        adb = Row("todo", "Developer access (ADB)", "Off.", button=button)
    if m.fast_ready:
        net = Row("done", "Fast network for streaming", "Ready on this PC.")
    elif g:
        net = Row("warn", "Fast network for streaming", "Not set up on this PC.", button=("Set up", "network"))
    else:
        net = Row("todo", "Fast network for streaming", wait)
    if g is None:
        persist = Row("todo", "Persistent Root", wait)
    else:
        persist = {
            "on": Row("done", "Persistent Root", "On. Keeps ADB on after a restart."),
            "older": Row("warn", "Persistent Root", "On, but an older version. Updating Analog updates it too."),
            "restart": Row("done", "Persistent Root", "Installed. Starts working at the next restart."),
            "off": Row("todo", "Persistent Root", "Off. It is installed together with Analog."),
        }[g.persist]
    if m.encoders is None:
        card = Row("now", "Graphics card", "Checking.")
    elif m.encoders:
        card = Row("done", "Graphics card", f"{card_maker(m)} found. It encodes the stream.")
    else:
        card = Row("warn", "Graphics card", "No video encoder found. Update its driver.")
    restore = ("Restore", "restore")
    if g is None or m.dji_screen is None:
        screen = Row("todo", "DJI screen", wait)
    elif m.dji_screen:
        screen = Row("done", "DJI screen", "Running.", button=restore)
    elif m.live.running or m.stream == "live":
        screen = Row("done", "DJI screen", "Off while Analog or your PC is showing.", button=restore)
    else:
        screen = Row("warn", "DJI screen", "Not running.", button=restore)
    return usb, adb, net, persist, card, screen, app_version_row(m)


# ------------------------------------------------------------------ This app's updates

APP_ROW = "App version"


def app_update_button(m: Model) -> tuple[str, str]:
    """What gets this PC app newer. Never "Update now": that button updates the goggles."""
    if m.app_update in ("available", "ready"):
        return ("Update app", "app_update") if m.app_can_install else ("Open releases", "open_releases")
    return ("Check for updates", "app_update_check")


def app_version_row(m: Model) -> Row:
    new = m.app_new_version
    if m.app_update == "checking":
        return Row("now", APP_ROW, f"{__version__}. Looking for a newer one.")
    if m.app_update == "downloading":
        return Row("now", APP_ROW, f"Downloading {new} ({m.app_progress}%). It is checked before anything changes.")
    if m.app_update == "ready":
        return Row("warn", APP_ROW, f"{new} is downloaded and checked. The app restarts to finish.",
                   button=app_update_button(m))
    if m.app_update == "available":
        how = "" if m.app_can_install else " Get it from the releases page."
        return Row("warn", APP_ROW, f"{__version__}. Version {new} is available.{how}", button=app_update_button(m))
    if m.app_update == "failed":
        return Row("warn", APP_ROW, f"{__version__}. The update didn't finish: {last_line(m.app_update_error, 120)}",
                   button=app_update_button(m))
    return Row("done", APP_ROW, f"{__version__}." + (" Up to date." if m.app_checked else ""),
               button=app_update_button(m))


def _notes_sentence(notes: str) -> str:
    """The first line of the release notes, if it is a short plain sentence and not a heading, list, table or link."""
    first = next((ln.strip() for ln in notes.splitlines() if ln.strip()), "")
    plain = first.replace("**", "").replace("`", "")
    if not plain[:1].isalnum() or first.startswith("*") and not first.startswith("**") or "http" in plain:
        return ""
    return "" if len(plain) > 75 else plain if plain[-1] in ".!?" else plain + "."


def update_banner(m: Model) -> Banner | None:
    """What the bar under the header says about this app's update, or None for no bar."""
    new = m.app_new_version
    later = ("Later", "app_update_later", "ghost")
    streaming = m.stream in ("checking", "live", "stopping")
    if m.app_restarting:
        return Banner("now", f"Restarting to finish {new}", "The app closes and opens again by itself.")
    if m.app_update == "downloading":
        return Banner("update", f"Downloading {new}, {m.app_progress}%",
                      "It is checked first. The app restarts when it is done.", progress=m.app_progress)
    if m.app_update in ("available", "ready", "failed") and m.app_later != new:
        if m.app_update == "ready":
            title, end = f"{new} is ready to install", "The app restarts to finish."
            if streaming:
                return Banner("update", title, f"Stop streaming first. {end}",
                              (later, ("Stop and update", "app_update_stop", "main")))
            wait = "Wait until the goggles are free. " if m.working else ""
            return Banner("update", title, wait + end, (later, ("Update app", "app_update", "main")))
        if m.app_update == "failed":
            return Banner("warn", "The update didn't finish", f"{last_line(m.app_update_error, 120)} Nothing was changed.".strip(),
                          (later, ("Try again", "app_update", "main")))
        if not (streaming or m.setup == "install" or m.uninstall == "run"):
            title = f"OpenN3Display {new} is available"
            if not m.app_can_install:
                return Banner("update", title, "This copy can't update itself. Get it from the releases page.",
                              (later, ("Open releases", "open_releases", "main")))
            news = _notes_sentence(m.app_notes)
            text = "Your settings are kept. The app restarts once."
            if news:
                text = f"{news} Your settings are kept." if len(news) <= 50 else news
            return Banner("update", title, text, (("What's new", "open_releases", "ghost"), later,
                                                  ("Update app", "app_update", "main")))
        return None
    if m.app_updated and not (streaming or m.setup == "install" or m.uninstall == "run"):
        return Banner("done", f"Updated to {__version__}",
                      "The app's settings were kept. If the goggles need new files, the Analog page offers Update now.",
                      (("Close", "app_update_later", "ghost"),))
    return None


def device_view(m: Model) -> View | None:
    """The full-height card for the Device page, or None for its list."""
    if m.uninstall:
        return uninstall_view(m)
    if m.zadig and m.usb == "needs_driver":
        return zadig_view()
    return None


def uninstall_view(m: Model) -> View:
    if m.uninstall == "run":
        return View(
            "Uninstalling",
            "Keep the goggles plugged in until this is done.",
            rows=(Row("now", "Putting the goggles back to stock", last_line(m.log_tail)),),
        )
    return View(
        "Uninstall everything?",
        "Your goggles go back to stock. Analog and streaming are stopped first.",
        columns=(
            ("Removed", ("Analog and its saved settings", "Settings > Analog on the goggles", "Persistent Root")),
            ("Kept", ("Recordings on the goggles", "Your backup on this PC", "Clips you copied to this PC")),
        ),
        note="Keep the goggles plugged in. ADB goes off when they restart.",
        buttons=(("Uninstall everything", "uninstall_yes", "danger"), ("Cancel", "uninstall_no", "ghost")),
    )


# ------------------------------------------------------------------ Goggles panel

_PERSIST = {"on": "On", "older": "Older version", "restart": "After a restart", "off": "Not installed"}


def side(m: Model) -> Side:
    g, n3 = m.goggles, "DJI Goggles N3"
    if m.setup == "restart":
        return Side("find", n3, "Restarting", "blue", note="Filled in again after the restart.")
    if g is None:
        note = "Filled in once ADB is on."
        if m.connect == "failed":
            return Side("warn", "DJI Goggles", "Plugged in, no answer", "amber", note=note)
        if m.connect or m.stream == "checking":
            return Side("find", "DJI Goggles", "Reading" if m.connect == "read" else "Connecting", "blue", note=note)
        if m.usb == "needs_driver":
            return Side("usb", "DJI Goggles", "Plugged in, driver missing", "amber", note=note)
        if m.usb in ("ready", "no_interface"):
            return Side("usb", "DJI Goggles", "Plugged in", note=note)
        return Side("none", "No goggles yet", "Not plugged in", note=note)
    facts = (
        g.compat.firmware_version or "Unknown",
        f"{g.battery}%" if g.battery is not None else "Unknown",
        _PERSIST[g.persist],
        g.version or "Not installed",
    )
    low = g.battery is not None and g.battery < MIN_BATTERY
    picture, state, tone = "home", "Connected", "ok"
    if m.setup == "install":
        total = max(1, len(m.steps))
        done = sum(v == "done" for v in m.marks.values())
        picture = f"load{min(10, round(10 * (done + 0.5) / total))}"
        state, tone = f"Step {min(done + 1, total)} of {total}", "blue"
    elif m.setup == "failed":
        picture, state, tone = "warn", "Needs attention", "amber"
    elif m.setup == "battery":
        picture, state, tone = "warn", "Battery too low" if low else "Battery unknown", "amber"
    elif m.setup == "done":
        picture, state = "bars", "Ready"
    elif m.stream == "checking":
        state, tone = "Checking", "blue"
    elif m.stream == "stopping":
        picture, state, tone = "find", "Bringing the DJI screen back", "blue"
    elif m.stream == "live":
        picture, state, tone = "pc", "Showing your PC", "blue"
    elif m.analog_busy == "bars":
        picture, state = "bars", "Showing color bars"
    elif m.analog_busy in ("scan", "start"):
        picture, state, tone = "find", "Scanning" if m.analog_busy == "scan" else "Starting Analog", "blue"
    elif m.live.running:
        picture, tone = "fpv", "red" if m.live.recording else "ok"
        state = f"{'Recording' if m.live.recording else 'Live on'} {m.live.channel}".strip()
        if not m.live.channel and not m.live.recording:
            state = "Analog is on"
    elif not g.compat.ok:
        picture, state, tone = "warn", "Not supported", "amber"
    return Side(picture, n3, state, tone, facts, low_battery=low)
