# SPDX-License-Identifier: GPL-3.0-or-later
"""MP4 worker behind on whole pictures: every other row, with the pixels of the same rows sent as a field."""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

SDR = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
AVC = (SDR / "n3_avc.h").read_text(encoding="utf-8").replace("\r\n", "\n")

CODE = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_scale_yuv.h"
#define AVC_RAW_N 8u
#define SHM3_FMT_FIELD 1u
@HALF@
static uint8_t whole[576 * 1280], field[288 * 1280], a[1920 * 1620], b[1920 * 1620];
int main(void)
{
    /* on at four waiting, stays on when the queue is short again, off with another picture size */
    if (avc_half_rows(480, 16, 3) || !avc_half_rows(480, 16, 4) || !avc_half_rows(480, 16, 1)) return 1;
    if (avc_half_rows(240, 17, 8) || avc_half_rows(240, 19, 8) || avc_half_rows(480, 16, 1)) return 2;
    if (!avc_half_rows(576, 16, 5) || avc_half.count != 3) return 3;
    for (size_t i = 0; i < sizeof whole; i++) whole[i] = (uint8_t)(rand() >> 7);
    for (int h = 480; h <= 576; h += 96) for (int wide = 0; wide < 2; wide++) {
        static cubic_geometry g, f;
        static cubic_rows c;
        g.vlinear = f.vlinear = 1;
        for (int y = 0; y < h / 2; y++) memcpy(field + y * 1280, whole + 2 * y * 1280, 1280);
        cubic_setup(&g, h, wide, 0, 0);        /* the same geometry was in use for whole pictures */
        cubic_setup(&g, h >> 1, wide, 1, 0);
        cubic_setup(&f, h / 2, wide, 1, 0);
        cubic_cache_reset(&c);
        cubic_render_rows(&g, &c, whole, 2 * (640 << 1), a, 1920, 0, 1080, NULL, NULL);
        cubic_cache_reset(&c);
        cubic_render_rows(&f, &c, field, 1280, b, 1920, 0, 1080, NULL, NULL);
        if (memcmp(a, b, sizeof a)) return 4;
    }
    puts("ok");
    return 0;
}
"""


def test_every_other_row_when_behind(tmp_path: Path) -> None:
    gcc = shutil.which("gcc")
    if not gcc or sys.platform == "win32":
        pytest.skip("Host C compiler unavailable")
    start = AVC.index("static struct {\n    unsigned h, fmt, count;")
    code = CODE.replace("@HALF@", AVC[start : AVC.index("static void avc_render(", start)])
    src, exe = tmp_path / "t.c", tmp_path / "t"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-O2", "-Wall", "-Werror", "-Wno-unused-function", "-I", SDR, src, "-lm", "-o", exe], check=True)
    assert subprocess.run([exe], timeout=60).returncode == 0
    assert "sl.h >> half, sl.stride << half, sl.fmt | (half ? SHM3_FMT_FIELD : 0u)" in AVC
