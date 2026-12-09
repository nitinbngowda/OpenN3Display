"""Translucent, click-through Win32 HUD overlay pill for Goggles Battery % & SoC Temp."""

from __future__ import annotations

import ctypes
from dataclasses import dataclass
import sys
import tkinter as tk


@dataclass(frozen=True)
class GogglesTelemetry:
    battery_percent: int | None = None
    battery_mv: int | None = None
    soc_temp_c: float | None = None


def _monitor_work_rect(output_idx: int) -> tuple[int, int, int, int]:
    """Return `(left, top, right, bottom)` for monitor `output_idx` on Windows, or primary screen."""
    if sys.platform != "win32":
        return (0, 0, 1920, 1080)
    try:
        from ctypes import wintypes

        monitors: list[tuple[int, int, int, int]] = []
        MONITORENUMPROC = ctypes.WINFUNCTYPE(
            wintypes.BOOL,
            wintypes.HMONITOR,
            wintypes.HDC,
            ctypes.POINTER(wintypes.RECT),
            wintypes.LPARAM,
        )

        def _cb(_hmon, _hdc, lprect, _lparam):
            r = lprect.contents
            monitors.append((r.left, r.top, r.right, r.bottom))
            return True

        ctypes.windll.user32.EnumDisplayMonitors(None, None, MONITORENUMPROC(_cb), 0)
        if monitors:
            idx = output_idx if 0 <= output_idx < len(monitors) else 0
            return monitors[idx]
    except Exception:
        pass
    try:
        u32 = ctypes.windll.user32
        return (0, 0, int(u32.GetSystemMetrics(0)), int(u32.GetSystemMetrics(1)))
    except Exception:
        return (0, 0, 1920, 1080)


class TelemetryHud:
    """Borderless, always-on-top, click-through Win32 HUD pill rendered into the captured desktop."""

    def __init__(self, master: tk.Misc, output_idx: int = 0) -> None:
        self._master = master
        self._output_idx = output_idx
        self._win: tk.Toplevel | None = None
        self._lbl: tk.Label | None = None

    def show(self, output_idx: int | None = None) -> None:
        if output_idx is not None:
            self._output_idx = output_idx
        if self._win is not None:
            try:
                self._win.deiconify()
                self._reposition()
                return
            except tk.TclError:
                self._win = None

        win = tk.Toplevel(self._master)
        win.overrideredirect(True)
        win.configure(bg="#0d1117")
        try:
            win.attributes("-topmost", True)
            win.attributes("-alpha", 0.84)
        except tk.TclError:
            pass

        frame = tk.Frame(win, bg="#0d1117", highlightthickness=1, highlightbackground="#30363d", bd=0)
        frame.pack(fill="both", expand=True)

        lbl = tk.Label(
            frame,
            text="N3  BAT --%  ·  SoC --°C",
            bg="#0d1117",
            fg="#e6edf3",
            font=("Consolas", 11, "bold"),
            padx=12,
            pady=5,
        )
        lbl.pack()

        win.update_idletasks()
        self._win = win
        self._lbl = lbl
        self._reposition()
        self._apply_click_through()

    def _reposition(self) -> None:
        if self._win is None:
            return
        self._win.update_idletasks()
        w = max(self._win.winfo_reqwidth(), 220)
        h = max(self._win.winfo_reqheight(), 30)
        left, top, right, bottom = _monitor_work_rect(self._output_idx)
        x = right - w - 22
        y = bottom - h - 54
        if x < left:
            x = left + 16
        if y < top:
            y = top + 16
        self._win.geometry(f"{w}x{h}+{x}+{y}")

    def _apply_click_through(self) -> None:
        if sys.platform != "win32" or self._win is None:
            return
        try:
            u32 = ctypes.windll.user32
            hwnd = u32.GetParent(self._win.winfo_id()) or self._win.winfo_id()
            GWL_EXSTYLE = -20
            WS_EX_LAYERED = 0x00080000
            WS_EX_TRANSPARENT = 0x00000020
            WS_EX_TOOLWINDOW = 0x00000080
            WS_EX_NOACTIVATE = 0x08000000
            style = u32.GetWindowLongW(hwnd, GWL_EXSTYLE)
            u32.SetWindowLongW(
                hwnd,
                GWL_EXSTYLE,
                style | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            )
        except Exception:
            pass

    def update_telemetry(self, tel: GogglesTelemetry) -> None:
        if self._win is None or self._lbl is None:
            return
        bat_txt = f"{tel.battery_percent}%" if tel.battery_percent is not None else "--%"
        if tel.battery_mv is not None and tel.battery_mv > 0:
            bat_txt = f"{bat_txt} ({tel.battery_mv / 1000.0:.2f}V)"
        temp_txt = f"{tel.soc_temp_c:.0f}°C" if tel.soc_temp_c is not None else "--°C"

        fg = "#e6edf3"
        if (tel.battery_percent is not None and tel.battery_percent <= 15) or (
            tel.soc_temp_c is not None and tel.soc_temp_c >= 85.0
        ):
            fg = "#f85149"
        elif (tel.battery_percent is not None and tel.battery_percent <= 25) or (
            tel.soc_temp_c is not None and tel.soc_temp_c >= 75.0
        ):
            fg = "#d29922"

        try:
            self._lbl.configure(text=f"N3  BAT {bat_txt}  ·  SoC {temp_txt}", fg=fg)
            self._reposition()
        except tk.TclError:
            pass

    def hide(self) -> None:
        if self._win is not None:
            try:
                self._win.destroy()
            except tk.TclError:
                pass
            self._win = None
            self._lbl = None
