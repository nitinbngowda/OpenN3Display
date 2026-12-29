# SPDX-License-Identifier: GPL-3.0-or-later
"""The LCD in step with the camera, the renderer's side: what it asks of the watcher (n3_lcd_phase.h) and what it tells it."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _func(sig: str) -> str:
    a = DISP.index(sig)
    return DISP[a:DISP.index("\n}\n", a) + 3]


def _run(tmp_path: Path, code: str) -> subprocess.CompletedProcess[str]:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O1", "-w", "-I", str(ROOT), str(src), "-lm", "-o", str(exe)], check=True, timeout=90)
    return subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=60)


def test_which_fields_the_lcd_follows(tmp_path: Path) -> None:
    """A steady NTSC picture, a field or the whole frame the deinterlacer makes. PAL is another standard, noise is nothing."""
    field = re.search(r"const int lcd_field = [^;]*;", DISP)[0]
    video = re.search(r"n3_lcd_video\((!video_locked\(shm\)[^;]*)\);", DISP)[1]
    out = _run(tmp_path, r'''
#include <stdio.h>
#include <stdint.h>
#define SHM3_FMT_FIELD 2u
static int lock;
#define video_locked(s) lock
int main(void)
{
    static const struct { uint32_t sh, sfmt; } in[] = { { 240, 2 }, { 480, 0 }, { 288, 2 }, { 576, 0 }, { 480, 2 }, { 240, 0 } };
    for (lock = 0; lock < 2; lock++)
        for (int i = 0; i < 6; i++) {
            const uint32_t sh = in[i].sh, sfmt = in[i].sfmt;
            ''' + field + r'''
            printf("%d", ''' + video + r''');
        }
    return 0;
}
''')
    assert out.stdout == "000000" + "112222"


def test_the_lcd_step_is_decided_once_at_start() -> None:
    main = DISP[DISP.index("\nint main("):]
    start = main.index("const int lcd_step = rows_ahead && access(NO_LCD_STEP_PATH, F_OK) != 0;")
    assert start < main.index("n3_lcd_start(lcd_step);") < main.index("n3_lcd_want_rows();") < main.index("scan_thread_start();")
    assert '#define NO_LCD_STEP_PATH "/data/local/tmp/odji/no_lcd_step"' in DISP
    assert "n3_lcd_menu(ic.menu.page != MP_CLOSED);" in main and "n3_lcd_retuned();" in main


def test_the_drawing_thread_follows_a_change() -> None:
    out = (ROOT / "n3_scan_out.h").read_text(encoding="utf-8").replace("\r\n", "\n")
    follow = out[out.index("static void scan_follow("):out.index("static void scan_share(")]
    assert follow.index("scan_pause = n3_lcd_quiet();") < follow.index("scan_lcd_set(&o->clock, !scan_ours);") < follow.index("scan_stamp(")
    assert "want && !scan_pause && !o->next.from.gen" in out and "n3_lcd_rows_least(us);" in out
    # the fields of the pictures that go out over there are the watcher's as well
    main = DISP[DISP.index("\nint main("):]
    assert main.index("n3_lcd_submitted(0, sts);") < main.index("n3_lcd_submitted(pushed, sts);")


def test_every_end_without_a_fault_tells_the_watcher(tmp_path: Path) -> None:
    """The watcher keeps lcd_step_mark when the renderer just disappears. Two such starts in a row and the LCD stays at 60 Hz
    until the next install, so an end before the first picture must not look like that."""
    code = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define NBUFS 4
#define _exit(c) (printf("exit %d", c), exit(0))
static int g_stop = 1;
static uint32_t submitted[NBUFS], recycled;
static int usleep(unsigned us) { (void)us; return 0; }
static void n3_lcd_stop(void) { printf("watcher told, "); }
''' + _func("static _Noreturn void leave(void)") + _func("static int next_surface(") + "int main(void) { return next_surface(9); }"
    assert _run(tmp_path, code).stdout == "watcher told, exit 0"
    main = DISP[DISP.index("\nint main("):]
    waiting = main[main.index("/* Live SHM mode */"):main.index("sdr_shm3_t *shm = link.shm;")]
    assert "_exit(" not in waiting and waiting.count("leave();") == 3
    live = main[main.index("sdr_shm3_t *shm = link.shm;"):]
    assert live.count("_exit(0);") == 1 and live.index("n3_lcd_stop();") < live.index("_exit(0);")


def test_a_dead_watcher_is_noticed_and_the_shipped_renderer_can_restore() -> None:
    main = DISP[DISP.index("\nint main("):]
    # a dead watcher has given 60 Hz back before the line that says what the LCD does
    report = main[main.index("report:;"):]
    assert (report.index("n3_lcd_check();") < report.index("n3_lcd_say(&lcd);") < report.index('"state: timing='))
    assert report.index("t_report = now;") < report.index("n3_lcd_stop();")
    # n3_analog_launcher.sh asks only a binary with this name in it for 60 Hz
    shipped = (ROOT.parent / "prebuilt" / "analog" / "n3_analog_disp").read_bytes()
    assert b"lcd-restore-v1" in shipped and b"--lcd-restore" in shipped
