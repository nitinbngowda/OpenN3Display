# SPDX-License-Identifier: GPL-3.0-or-later
"""The preview's window: one at a time, and gone with the feed, with its player or by its own button."""

from __future__ import annotations

import sys
import time
import tkinter as tk

from fake_app import headless_app
import pytest

from openn3display import app as app_mod
from openn3display.feedwindow import FeedWindow


class _Window:
    made: list[_Window] = []

    def __init__(self, _master: object, command: list[str], size: tuple[int, int], _dress: object = None) -> None:
        self.open, self.raised, self.command, self.size = True, 0, command, size
        self.made.append(self)

    def deiconify(self) -> None:
        self.raised += 1

    def lift(self) -> None: ...

    def close(self) -> None:
        self.open = False


def test_one_preview_and_it_ends_with_the_feed(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(app_mod, "FeedWindow", _Window)
    monkeypatch.setattr(app_mod, "find_ffplay", lambda: "ffplay")
    monkeypatch.setattr(_Window, "made", [])
    app = headless_app()
    app._on_feed_preview()
    assert not _Window.made  # no feed
    app.m.feed, app.m.feed_wide = True, True
    app._on_feed_preview()
    app._on_feed_preview()
    (first,) = _Window.made
    assert first.raised == 1 and first.size == (960, 540)
    first.open = False  # closed by the user
    app._on_feed_preview()
    second = _Window.made[1]
    app._feed_drop()
    assert not second.open and app._feed_window is None


@pytest.fixture
def root():
    try:
        r = tk.Tk()
    except tk.TclError:
        pytest.skip("no display")
    r.withdraw()
    yield r
    r.destroy()


def _player(seconds: float) -> list[str]:
    return [sys.executable, "-c", f"import time; time.sleep({seconds})"]


def test_closing_ends_the_player(root: tk.Tk) -> None:
    window = FeedWindow(root, _player(60), (320, 240))
    root.update()
    assert window.open and window._player.poll() is None
    window.close()
    assert not window.open and window._player.poll() is not None
    window.close()


def test_the_window_goes_when_the_player_ends(root: tk.Tk) -> None:
    window = FeedWindow(root, _player(0), (320, 240))
    end = time.monotonic() + 20
    while window.open and time.monotonic() < end:
        root.update()
        time.sleep(0.01)
    assert not window.open


def test_a_missing_player_leaves_no_window(root: tk.Tk) -> None:
    with pytest.raises(OSError):
        FeedWindow(root, ["no-such-player-here"], (320, 240))
    assert not [w for w in root.winfo_children() if isinstance(w, tk.Toplevel)]
