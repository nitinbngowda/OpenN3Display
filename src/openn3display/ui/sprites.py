# SPDX-License-Identifier: GPL-3.0-or-later
"""Names and positions of the pictures in assets/sheet-<percent>.png.

tools/render_ui_assets.py draws the sheets from the same table.
"""

from __future__ import annotations

SCALES = (100, 125, 150, 200)  # display scaling, percent
GOGGLES = (208, 126)
ICON = (22, 22)
COLUMNS = 4
LOAD_STEPS = 10
SPIN_FRAMES = 12

PICTURES = (
    "none", "usb", "warn", "home", "bars", "pc", "fpv", "find0", "find1", "find2",
    *(f"load{i}" for i in range(LOAD_STEPS + 1)),
)
ICONS = ("done", "todo", "bad", "warning", *(f"spin{i}" for i in range(SPIN_FRAMES)), "update")

_ROWS = -(-len(PICTURES) // COLUMNS)
SHEET = (GOGGLES[0] * COLUMNS, GOGGLES[1] * _ROWS + ICON[1])


def box(name: str) -> tuple[int, int, int, int]:
    """Left, top, width and height of a picture at 100 %."""
    if name in PICTURES:
        i = PICTURES.index(name)
        return (i % COLUMNS) * GOGGLES[0], (i // COLUMNS) * GOGGLES[1], *GOGGLES
    return ICONS.index(name) * ICON[0], _ROWS * GOGGLES[1], *ICON
