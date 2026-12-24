# SPDX-License-Identifier: GPL-3.0-or-later
"""Draw src/openn3display/ui/assets/sheet-*.png. Needs a Python with Tk 9 (it can read SVG).

Run after changing a picture or sprites.py:  python tools/render_ui_assets.py
"""

from __future__ import annotations

import math
from pathlib import Path
import sys
import tkinter as tk

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src"))
from openn3display.ui import sprites  # noqa: E402

CARD, BODY = "#17181b", "#32353b"
BLUE, OK, AMBER, RED = "#6aa9ff", "#4cc38a", "#f0b64a", "#ff7b72"
BARS = ("#c9ccd1", "#c8bd4f", "#4fb9bd", "#4fae5f", "#b45bb0", "#c2524e", "#4a63c4")
SHAPE = "M46 20H174C201 20 211 41 211 68C211 100 196 115 170 115C147 115 138 96 110 96C82 96 73 115 50 115C24 115 9 100 9 68C9 41 19 20 46 20Z"
SCREEN = "M50 32H170C190 32 199 46 199 67C199 91 188 103 170 103C151 103 142 83 110 83C78 83 69 103 50 103C32 103 21 91 21 67C21 46 30 32 50 32Z"


def rect(x: float, y: float, w: float, h: float, fill: str, rx: float = 0, extra: str = "") -> str:
    return f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{rx}" fill="{fill}" {extra}/>'


def screen(name: str) -> tuple[str, str]:
    """What the goggles show: (colour of the screen, drawing on it)."""
    dark, lit = "#131417", "#172131"
    if name in ("none", "usb"):
        return dark, ""
    if name == "warn":
        return "#221d14", f'<path d="M110 44V60M110 68V69" stroke="{AMBER}" stroke-width="5" stroke-linecap="round" fill="none"/>'
    if name == "home":
        return lit, "".join(rect(x, 48, 34, 22, "#3d5578", 5) for x in (50, 93, 136))
    if name.startswith("find"):
        on = int(name[4:])
        return lit, "".join(
            f'<circle cx="{94 + 16 * i}" cy="58" r="4" fill="{BLUE if i == on else "#35507a"}"/>' for i in range(3)
        )
    if name.startswith("load"):
        return lit, rect(21, 30, 178 * int(name[4:]) / sprites.LOAD_STEPS, 76, "#2f5b94")
    if name == "bars":
        return dark, "".join(rect(21 + i * 25.5, 30, 26, 76, c) for i, c in enumerate(BARS))
    if name == "pc":
        return lit, (rect(21, 30, 180, 76, "#24476f") + rect(58, 42, 72, 34, "#dfe5ee", 3)
                     + rect(58, 42, 72, 8, "#9fb4cf", 3) + rect(138, 42, 34, 22, "#86a3c7", 3))
    assert name == "fpv"
    return lit, (rect(21, 30, 180, 76, "#7fa3bd")
                 + '<path d="M21 66L60 60L104 68L150 58L201 64V106H21Z" fill="#4f6a48"/>'
                 + '<path d="M96 106L108 66H112L128 106Z" fill="#8d8a78"/>'
                 + "".join(rect(21, y, 180, 2, "#101113", 0, 'opacity="0.18"') for y in range(36, 100, 10)))


def goggles(name: str) -> str:
    colour, art = screen(name)
    cable = {"none": "#4a4e56", "warn": AMBER, "usb": "#767b85"}.get(
        name, BLUE if name.startswith(("find", "load")) else OK
    )
    dash = 'stroke-dasharray="3 6"' if name == "none" else ""
    # No clip paths here: the art is drawn first, then everything around the screen over it.
    return (
        '<svg xmlns="http://www.w3.org/2000/svg" width="208" height="126" viewBox="0 0 220 134">'
        + f'<path d="{SCREEN}" fill="{colour}"/>{art}'
        + f'<path d="M-10 -10H230V144H-10Z{SHAPE}" fill="{CARD}" fill-rule="evenodd"/>'
        + rect(0, 50, 20, 36, "#24262b", 7) + rect(200, 50, 20, 36, "#24262b", 7)
        + f'<path d="{SHAPE}{SCREEN}" fill="{BODY}" fill-rule="evenodd"/>'
        + f'<path d="M110 97V132" stroke="{cable}" stroke-width="3" stroke-linecap="round" fill="none" {dash}/></svg>'
    )


def icon(name: str) -> str:
    if name.startswith("spin"):
        a = 2 * math.pi * int(name[4:]) / sprites.SPIN_FRAMES
        x0, y0 = 11 + 9 * math.sin(a), 11 - 9 * math.cos(a)
        x1, y1 = 11 + 9 * math.cos(a), 11 + 9 * math.sin(a)
        art = (f'<circle cx="11" cy="11" r="9" fill="none" stroke="#3a3e45" stroke-width="3"/>'
               f'<path d="M{x0:.3f} {y0:.3f}A9 9 0 0 1 {x1:.3f} {y1:.3f}" fill="none" stroke="{BLUE}" stroke-width="3" stroke-linecap="round"/>')
    elif name == "todo":
        art = '<circle cx="11" cy="11" r="9.2" fill="none" stroke="#6b707a" stroke-width="1.6"/>'
    else:
        colour, d = {
            "done": (OK, "M6.5 11.400L9.5 14.400L15.5 8"),
            "bad": (RED, "M7.5 7.500L14.5 14.500M14.5 7.500L7.5 14.5"),
            "warning": (AMBER, "M11 6V11.600M11 15.400V15.6"),
            "update": (BLUE, "M11 5V12.800M7.600 9.600L11 13L14.400 9.600M7 16.600H15"),
        }[name]
        art = (f'<circle cx="11" cy="11" r="11" fill="{colour}"/>'
               f'<path d="{d}" fill="none" stroke="{CARD}" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/>')
    return f'<svg xmlns="http://www.w3.org/2000/svg" width="22" height="22" viewBox="0 0 22 22">{art}</svg>'


def main() -> int:
    root = tk.Tk()
    root.withdraw()
    out = ROOT / "src" / "openn3display" / "ui" / "assets"
    for percent in sprites.SCALES:
        k = percent / 100
        sheet = tk.PhotoImage(width=round(sprites.SHEET[0] * k), height=round(sprites.SHEET[1] * k))
        for name in (*sprites.PICTURES, *sprites.ICONS):
            svg = goggles(name) if name in sprites.PICTURES else icon(name)
            img = tk.PhotoImage(data=svg, format=f"svg -scale {k}")
            x, y, w, h = (round(v * k) for v in sprites.box(name))
            w, h = min(w, img.width()), min(h, img.height())
            sheet.tk.call(sheet, "copy", img, "-from", 0, 0, w, h, "-to", x, y)
        path = out / f"sheet-{percent}.png"
        sheet.write(str(path), format="png")
        print(f"{path.name}: {sheet.width()}x{sheet.height()}, {path.stat().st_size // 1024} KB")
    root.destroy()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
