# SPDX-License-Identifier: GPL-3.0-or-later
"""The preview of the feed: ffplay's picture inside a window of this app.

ffplay moves its window and draws on one thread, and Windows holds that thread while a title bar is dragged or an edge is
pulled: the picture stops. Here the frame belongs to the app and ffplay's own window is a child of it, so ffplay goes on
drawing. Its window takes no input; double click, F11 and Esc work on the frame.
"""

from __future__ import annotations

from collections.abc import Callable
import ctypes
from ctypes import wintypes
import subprocess
import sys
import tkinter as tk

from .cleanfeed import FEED_NAME

FIT_MS = 100  # ffplay places and sizes its window itself when the first picture comes
_GWL_STYLE = -16
_WS_CHILD, _WS_VISIBLE, _WS_CLIPSIBLINGS = 0x40000000, 0x10000000, 0x04000000
_SW_SHOWNA = 8
_SWP = 0x0004 | 0x0010 | 0x4000  # no z order, no activation, do not wait for ffplay


def _user32() -> ctypes.WinDLL:
    u = ctypes.WinDLL("user32")
    u.SetParent.argtypes = [wintypes.HWND, wintypes.HWND]
    u.SetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_long]
    u.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
    u.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, *[ctypes.c_int] * 4, wintypes.UINT]
    u.EnableWindow.argtypes = [wintypes.HWND, wintypes.BOOL]
    u.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    return u


class FeedWindow(tk.Toplevel):
    def __init__(self, master: tk.Misc, command: list[str], size: tuple[int, int],
                 dress: Callable[[tk.Toplevel], None] | None = None) -> None:
        """Starts the player; OSError if it can't."""
        self._player = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        super().__init__(master, bg="black")
        self.title(FEED_NAME)
        self.geometry(f"{size[0]}x{size[1]}")
        self.minsize(size[0] // 4, size[1] // 4)
        if dress is not None:
            dress(self)
        self._box = tk.Frame(self, bg="black")
        self._box.pack(fill="both", expand=True)
        self._child = 0
        self._api = _user32() if sys.platform == "win32" else None
        self.protocol("WM_DELETE_WINDOW", self.close)
        self.bind("<Configure>", lambda _e: self._fit())
        self.bind("<Double-Button-1>", lambda _e: self._full(not self.attributes("-fullscreen")))
        self.bind("<F11>", lambda _e: self._full(not self.attributes("-fullscreen")))
        self.bind("<Escape>", lambda _e: self._full(False))
        self._watch()

    @property
    def open(self) -> bool:
        try:
            return bool(self.winfo_exists())
        except tk.TclError:  # the whole app is gone
            return False

    def close(self) -> None:
        """Also after the player ended by itself; twice is fine."""
        if self._player.poll() is None:
            self._player.terminate()
            try:
                self._player.wait(timeout=1.0)
            except subprocess.TimeoutExpired:
                pass
        if self.open:
            self.destroy()

    def _full(self, on: bool) -> None:
        if bool(self.attributes("-fullscreen")) != on:  # setting it again would rebuild the frame
            self.attributes("-fullscreen", on)

    def _watch(self) -> None:
        if not self.open:
            return
        if self._player.poll() is not None:
            self.close()
            return
        if not self._child:
            self._adopt()
        self._fit()
        self.after(FIT_MS if self._child else 15, self._watch)

    def _adopt(self) -> None:
        """Take ffplay's window as soon as it exists; it is hidden until the first picture."""
        api = self._api
        if api is None:
            return
        found: list[int] = []

        @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        def each(hwnd: int, _arg: int) -> bool:
            pid = wintypes.DWORD()
            api.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            name = ctypes.create_unicode_buffer(32)
            api.GetClassNameW(wintypes.HWND(hwnd), name, 32)
            if pid.value == self._player.pid and name.value == "SDL_app":
                found.append(hwnd)
            return True

        api.EnumWindows(each, 0)
        if not found:
            return
        self._child = found[0]
        shown = api.GetWindowLongW(self._child, _GWL_STYLE) & _WS_VISIBLE
        api.SetWindowLongW(self._child, _GWL_STYLE, _WS_CHILD | _WS_CLIPSIBLINGS | shown)
        api.SetParent(self._child, self._box.winfo_id())
        api.EnableWindow(self._child, False)

    def _fit(self) -> None:
        if not self._child or self._api is None:
            return
        have, want = wintypes.RECT(), (self._box.winfo_rootx(), self._box.winfo_rooty(), self._box.winfo_width(), self._box.winfo_height())
        self._api.GetWindowRect(self._child, ctypes.byref(have))
        if (have.left, have.top, have.right - have.left, have.bottom - have.top) != want:
            self._api.SetWindowPos(self._child, None, 0, 0, want[2], want[3], _SWP)
        if not self._api.GetWindowLongW(self._child, _GWL_STYLE) & _WS_VISIBLE:  # ffplay doesn't show a child window
            self._api.ShowWindowAsync(wintypes.HWND(self._child), _SW_SHOWNA)
