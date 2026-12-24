# SPDX-License-Identifier: GPL-3.0-or-later
"""The bar about this app's updates. It slides out from under the header and moves the page down."""

from __future__ import annotations

import ctypes
import sys
import time
import tkinter as tk
from typing import Callable

from ..flow import Banner
from .theme import BG, BLUE, RAISE, SOFT, SUB, Theme
from .widgets import Box, Button, Mark, Text, frame, small_button

SLIDE_SEC = 0.32
FRAME_MS = 15
GAP = 12  # between the bar and the page


def animations_on() -> bool:
    """Windows: Settings > Accessibility > Visual effects > Animation effects."""
    if sys.platform != "win32":
        return True
    on = ctypes.c_int(1)
    ctypes.windll.user32.SystemParametersInfoW(0x1042, 0, ctypes.byref(on), 0)  # SPI_GETCLIENTAREAANIMATION
    return bool(on.value)


class UpdateBanner(tk.Frame):
    """Takes no room while there is nothing to say."""

    def __init__(self, parent: tk.Misc, theme: Theme, act: Callable[[str], None], *, after: tk.Widget) -> None:
        super().__init__(parent, bg=BG, bd=0, highlightthickness=0, height=1)
        self.theme, self._act, self._after = theme, act, after
        self.card = Box(self, theme, bg=SOFT, radius=18)
        self.card.place(x=theme.px(16), y=0, relwidth=1, width=-2 * theme.px(16))
        self.card.bind("<Configure>", lambda _e: self._lay())
        self.buttons: list[Button] = []
        self._shape: object = None
        self._inner: tk.Frame | None = None
        self.track: tk.Frame | None = None  # the download's progress, along the lower edge
        self._out = 0.0  # 0: hidden, 1: all of it shows
        self._goal = 0.0
        self._from, self._since = 0.0, 0.0
        self._job = ""
        self.bind("<Destroy>", lambda _e: self._stop())

    @property
    def at_rest(self) -> bool:
        return not self._job

    def show(self, b: Banner | None, allowed: Callable[[str], bool]) -> None:
        if b is not None:
            self._fill(b)
            for button, (_text, action, _kind) in zip(self.buttons, b.buttons):
                button.update_button(enabled=allowed(action))
        goal = 0.0 if b is None else 1.0
        if goal == self._goal:
            return
        self._goal, self._from, self._since = goal, self._out, time.monotonic()
        if goal and not self.winfo_manager():
            self.pack(fill="x", after=self._after)
        self._stop()
        self._step()

    def _fill(self, b: Banner) -> None:
        shape = (b.buttons, b.progress is None)
        if shape != self._shape:
            self._shape = shape
            self._build(b)
        self.mark.show(b.mark)
        for label, text in ((self.title, b.title), (self.text, b.text)):
            if label["text"] != text:
                label.configure(text=text)
        if b.progress is not None:
            self.line.place(relwidth=max(0, min(100, b.progress)) / 100, relheight=1)

    def _build(self, b: Banner) -> None:
        t, px = self.theme, self.theme.px
        for old in (self._inner, self.track):
            if old is not None:
                old.destroy()
        self.track = None
        self._inner = inner = frame(self.card)
        inner.pack(fill="x", padx=(px(18), px(9)), pady=px(9))
        line = frame(inner)
        line.pack(fill="x")
        tk.Frame(line, bg=SOFT, width=0, height=px(40)).pack(side="left")  # as high with and without buttons
        self.buttons = []
        for text, action, kind in reversed(b.buttons):
            button = small_button(line, t, text, lambda a=action: self._act(a), kind)
            button.pack(side="right", padx=(px(8), 0))
            self.buttons.insert(0, button)
        for button in self.buttons:
            tk.Misc.tkraise(button)  # Tab goes from left to right (a canvas has its own lift)
        self.mark = Mark(line, t, b.mark)
        self.mark.pack(side="left", padx=(0, px(14)))
        words = frame(line)
        words.pack(side="left", fill="x", expand=True)
        self.title = Text(words, b.title, t.bold)
        self.title.pack(anchor="w")
        self.text = Text(words, b.text, t.small, fg=SUB, wrap=True)
        self.text.pack(anchor="w", fill="x")
        if b.progress is not None:
            self.track = tk.Frame(self.card, bg=RAISE, height=px(3))  # on the card: Tk cuts it off outside its parent
            self.track.place(x=px(18), rely=1, y=-px(3), relwidth=1, width=-2 * px(18), anchor="sw")
            self.line = tk.Frame(self.track, bg=BLUE)

    def _stop(self) -> None:
        if self._job:
            self.after_cancel(self._job)
            self._job = ""

    def _step(self) -> None:
        self._job = ""
        t = min(1.0, (time.monotonic() - self._since) / SLIDE_SEC) if animations_on() else 1.0
        self._out = self._from + (self._goal - self._from) * (1 - (1 - t) ** 3)
        self._lay()
        if t < 1.0:
            self._job = self.after(FRAME_MS, self._step)
        elif not self._goal:
            self.pack_forget()

    def _lay(self) -> None:
        full = self.card.winfo_reqheight() + self.theme.px(GAP)
        height = max(1, round(full * self._out))
        self.configure(height=height)
        self.card.place_configure(y=height - full)
