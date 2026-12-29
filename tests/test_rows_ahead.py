# SPDX-License-Identifier: GPL-3.0-or-later
"""Rows drawn just ahead of the LCD's scan, at DJI's timings and in step with the camera: n3_scan.h and n3_scan_out.h run against a made-up camera, receiver and LCD
(device/analog-sdr/test_n3_scan_out.c), and the main loop hands VIDEO0 over cleanly. No hardware."""
from __future__ import annotations

import re
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _text(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8").replace("\r\n", "\n")


DISP, DAEMON, RULES, OUT = _text("n3_analog_disp.c"), _text("s2_sdr_daemon_n3.c"), _text("n3_scan.h"), _text("n3_scan_out.h")
CASES = _text("test_n3_scan_out.c").count("    PLAY((setup)")


def _build(tmp_path: Path, rules: str = RULES, out: str = OUT, test: str = "test_n3_scan_out.c", *flags: str) -> Path:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    (tmp_path / "n3_scan.h").write_text(rules, encoding="utf-8")
    (tmp_path / "n3_scan_out.h").write_text(out, encoding="utf-8")
    (tmp_path / "t.c").write_text(_text(test), encoding="utf-8")
    exe = tmp_path / "t.exe"
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wno-unused-function", *flags, "-I", str(tmp_path), "-I", str(ROOT), str(tmp_path / "t.c"),
                    "-lm", "-lpthread", "-o", str(exe)], check=True, timeout=120)
    return exe


def _play(exe: Path, cases: range | list[int]) -> str:
    """'' if every case passes."""
    def one(k: int) -> str:
        done = subprocess.run([str(exe), str(k)], timeout=240, capture_output=True, text=True)
        return "" if done.returncode == 0 else f"case {k}: {done.stdout}{done.stderr}"
    with ThreadPoolExecutor(4) as pool:
        return "".join(pool.map(one, cases))


def test_every_camera_against_the_lcd(tmp_path: Path) -> None:
    """0: the clock and the rules alone; the last one: VIDEO0 keeps every surface, and the program has to end as next_surface() does."""
    assert f"#define LAST {CASES} " in _text("test_n3_scan_out.c") and CASES == 46
    exe = _build(tmp_path)
    assert _play(exe, range(CASES)) == ""
    assert "VIDEO0 frame recycle timeout" in _play(exe, [CASES])


@pytest.mark.parametrize("lcd_us", [16667, 16683])
def test_the_thread_starts_and_stops(tmp_path: Path, lcd_us: int) -> None:
    """At both of DJI's timings: until 2026-12-27 no picture went out this way at 59.94 Hz, where an O4 drone leaves the LCD."""
    done = subprocess.run([str(_build(tmp_path, RULES, OUT, "test_n3_scan_thread.c", f"-DLCD_US={lcd_us}"))], timeout=100, capture_output=True, text=True)
    assert done.returncode == 0, done.stdout + done.stderr


@pytest.mark.parametrize("good, bad", [
    ("    while (scan_ctl.running) pthread_cond_wait(&scan_ctl.changed, &scan_ctl.lock);\n", ""),
    ("            scan_ctl.seq = o->seq;\n", ""),
    ("if (o->clock.late_n || o->clock.late_most > 0) {", "if (o->clock.late_n) {"),
], ids=["does_not_wait", "surface_number", "late_stamps"])
def test_the_thread_test_sees_a_fault(tmp_path: Path, good: str, bad: str) -> None:
    assert OUT.count(good) == 1
    done = subprocess.run([str(_build(tmp_path, out=OUT.replace(good, bad), test="test_n3_scan_thread.c"))], timeout=100, capture_output=True, text=True)
    assert "FAIL" in done.stdout


@pytest.mark.parametrize("good, bad, case, name", [
    ("#define SCAN_SPARE_US 500 ", "#define SCAN_SPARE_US -1200 ", 10, "NTSC, slow strips"),                             # old rows after the scan
    ("    return v - SCAN_SPARE_US - SCAN_RESERVE_US - scan_extra(f) - (f->first + f->need);", "    return 1;", 8, "PAL"),    # a field that is too slow
    ("- (f->first + f->need);", "- f->first;", 8, "PAL"),                                                                # PAL's lines are slower
    ("    if (from < not_before + SCAN_PERIOD_US / 2) from = not_before + SCAN_PERIOD_US / 2;\n", "", 2, "NTSC"),         # two for one VSYNC
    ("#define SCAN_LATCH_US 1250 ", "#define SCAN_LATCH_US 100 ", 0, "clock"),
    ("    if (scan_newer(active, shown)) return active;\n", "", 0, "rules"),
    ("(k && !fits && ++c->odd < 8)", "(0)", 9, "NTSC, late stamps"),                                                     # late stamps move the clock
    ("dt > -SCAN_PERIOD_US / 2 && dt <", "dt > 0 && dt <", 9, "NTSC, late stamps"),                                      # and one after a very late one
    ("16683.273 / 1119, 19 }", "16683.273 / 1119, 80 }", 32, "59.94: late stamps, slow strips"),                         # where the rows are, at 59.94 Hz
    ("i < SCAN_OURS && (period <", "i < 1 && (period <", 0, "clock"),
    ("is < SCAN_LCDS && idle)", "is < SCAN_LCDS)", 0, "clock"),                                                         # while a picture is out
    ("off >= -1000;", "off >= -3000;", 0, "clock"),
    ("        if (scan_leave_out(&o->again, scan_slack_before(&o->feed, gen, v) + (scan_ours ? SCAN_GUESS_US : 0), scan_ours)) {", "        if (0) {", 5, "camera at 60.002"),
    ("a->good < SCAN_AGAIN && a->fair < (in_step ? SCAN_AGAIN_STEP : SCAN_AGAIN_FEW)", "a->good < SCAN_AGAIN", 18, "60.00, another phase"),
    ("SCAN_GUESS_US : 0), scan_ours)) {", "SCAN_GUESS_US : 0), 0)) {", 40, "in step, uneven strips, earliest"),
    ("    const int now = gen == f->gen && f->steps, then = gen == f->before;", "    const int now = 0, then = gen == f->before;", 23, "60.00, the next field not begun"),
    ("        if (dt >= -1000 && dt <= 3000) c->odd = 0;\n", "", 0, "clock"),
    ("    if (now <= v + scan_at(y)) return y;\n", "    return y;\n", 11, "NTSC, drawing stalls"),                        # goes on behind the scan
    ("o->cur.late || o->cur.behind;", "o->cur.late;", 16, "drawing slower than the LCD"),                                # nobody notices
    ("        if (active.gen == o->blame) scan_went(&o->feed, 1);\n", "        scan_went(&o->feed, 1);\n", 15, "NTSC, fades"), # more reserve for a fade
    ("                scan_took(&o->count, SCAN_IN_DRAW, (double)now_us() - now); /* it stood still until both fields were gone */\n", "", 24, "NTSC, a block hangs"),
    ("        cubic_cache_reset(&o->cache);\n        scan_take_ui(o);\n", "        scan_take_ui(o);\n", 1, "pictures"),
    ("if (to > y + SCAN_BLOCK) to = y + SCAN_BLOCK;", "if (to > y + SCAN_BLOCK) to = y + 2 * SCAN_BLOCK, y += 2;", 1, "pictures"),
    ("#define SCAN_GUESS_AT_US 5000 ", "#define SCAN_GUESS_AT_US 1400 ", 45, "in step, wakes late"),
], ids=["spare", "slack", "need", "one_a_refresh", "latch", "order", "stamps", "on_time_again", "rows_at_59", "no_59", "in_a_picture", "never_early", "catch_up", "catch_up_slowly", "catch_up_in_step", "not_begun", "on_time_between", "jump",
        "too_slow", "fades", "hang", "cache", "rows", "too_close"])
def test_it_sees_a_fault(tmp_path: Path, good: str, bad: str, case: int, name: str) -> None:
    assert RULES.count(good) + OUT.count(good) == 1, good
    assert f"FAIL {name}: " in _play(_build(tmp_path, RULES.replace(good, bad), OUT.replace(good, bad)), [case])


def test_only_the_watcher_changes_the_lcd() -> None:
    """n3_lcd_phase.h, n3_lcd_regs.h and n3_lcd_restore.h alone can change the LCD's timing, and only with rows ahead of the scan."""
    code = re.sub(r"/\*.*?\*/", "", RULES + OUT, flags=re.S)
    assert "ioctl" not in code and "/dev/" not in code and "timing" not in code
    for path in [*ROOT.glob("*.[ch]"), *ROOT.glob("film/*")]:
        if not re.match(r"(test_)?n3_lcd", path.name):
            assert not re.search(r"0xc4204423|timing_detail_set", path.read_text(encoding="utf-8")), path.name
    shown = re.sub(r"/\*.*?\*/", "", DISP, flags=re.S)
    assert "/dev/mem" not in shown and "ioctl(" not in shown
    main = DISP[DISP.index("\nint main("):]
    assert "const int rows_ahead = access(NO_ROWS_AHEAD_PATH, F_OK) != 0;" in main
    assert "const int lcd_step = rows_ahead && access(NO_LCD_STEP_PATH, F_OK) != 0;" in main and DISP.count("n3_lcd_start(") == 1
    assert "if (rows_ahead) scan_thread_start();" in main and DISP.count("scan_thread_start(") == 1


def test_receiver_and_renderer_read_the_same_file() -> None:
    assert '#define NO_ROWS_AHEAD_PATH "/data/local/tmp/odji/no_rows_ahead"' in DISP and '#define PATH_NO_ROWS_AHEAD     ODJI_DIR "/no_rows_ahead"' in DAEMON
    main = DAEMON[DAEMON.index("int c_main("):]
    assert main.index("g_rows_ahead = path_exists(PATH_NO_ROWS_AHEAD) ? 0 : 1;") < main.index("spawn_worker_thread(demod_worker_main")


def test_only_one_of_the_two_uses_video0() -> None:
    """While the thread sends pictures the main loop takes no surface, draws none and pushes none; the receiver's memory stays mapped."""
    loop = DISP[DISP.index("    while (!g_stop) {\n        ic.scanning"):]
    loop = loop[:loop.index("n3_analog_disp: exiting cleanly")]
    assert "if (pending_slot < 0 && !scan_runs) pending_slot = next_surface(surf_seq++);" in loop
    assert "            if (!scan_runs) {\n                prestage_us += try_prestage_yuv(" in loop
    assert "if (!scan_runs && now - last_inode_check_us >= 500000ULL)" in loop
    # every push of the main loop comes after a stop, or after the way out for a running thread
    stops = [m.start() for m in re.finditer(r"scan_stop\(&surf_seq\)", loop)]
    assert len(stops) == 3
    assert "race_held = rows_ahead;" in DISP and loop.count("(g_race.on && !race_held)") == 2
    assert "const uint64_t pushed = sent_at = now_us();\n            rc = disp_push(" in loop and "scan_start(shm, sgen, sent_at, surf_seq" in loop
    stale, live = (m.start() for m in re.finditer(r"disp_push\(disp_inst", loop))
    assert loop.index("                    if (scan_runs) {\n                        scan_stop(&surf_seq);") < stale
    assert stale < loop.index("        if (scan_runs) {\n            scan_show(") < loop.index("goto report;") < live
    assert live < loop.index("scan_start(shm, sgen,") < loop.index("report:;")
    top = loop[loop.index("        if (scan_runs && ("):loop.index("        dvr_poll(&ic);")]
    for need in ("ic.menu.page != MP_CLOSED", "ic.scanning", "g_dl.cap", "g_race.on", "scan_whole.until", "&scan_ready"):
        assert need in top, need


def test_the_vsync_callback_comes_first() -> None:
    fifo = {k: int(v) for k, v in re.findall(r"#define (\w+_FIFO(?:_PRIO)?) (\d+)", DISP + _text("n3_dvr.h"))}
    assert "#define SCAN_FIFO (DISPLAY_FIFO_PRIO + 1)" in DISP
    assert fifo["VSYNC_FIFO"] > fifo["DISPLAY_FIFO_PRIO"] + 1


def test_the_vsyncs_are_stamped_and_followed(tmp_path: Path) -> None:
    """disp_vsync() and miss_follow() as they stand: the first stamp raises the callback's priority, and only new stamps count."""
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    a = DISP.index("static uint64_t vsync_at[16];")
    b = DISP.index("\n}\n", DISP.index("static void miss_follow(")) + 3
    (tmp_path / "t.c").write_text(r"""
#include <stdint.h>
#include <stdio.h>
#include "n3_lat_stats.h"
#include "n3_scan.h"
#define SCHED_FIFO 1
struct sched_param { int sched_priority; };
static int raised, prio;
static int sched_setscheduler(int who, int how, const struct sched_param *p) { raised++; prio = p->sched_priority; return who || how != SCHED_FIFO; }
static uint64_t now = 1000000;
static uint64_t now_us(void) { return now; }
static int n3_lcd_vsync(void *dev, void *event, void *user) { (void)dev; (void)event; (void)user; return 0; }
""" + DISP[a:b] + r"""
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void)
{
    for (int i = 1; i <= 100; i++, now = 1000000u + (uint64_t)(i * SCAN_PERIOD_US)) {
        CHECK(!disp_vsync(NULL, NULL, NULL));
        if (i % 3 == 0) miss_follow(1);
    }
    CHECK(raised == 1 && prio == VSYNC_FIFO && vsync_n == 100u);
    CHECK(miss.edges == N3_MISS_SURE && (miss.refresh == 1098 || miss.refresh == 1099) && miss.stamp_us < 2u);
    miss_follow(0);                          /* the hundredth is thrown away */
    CHECK(!miss.edges && miss.shown == -1);
    miss_follow(1);
    CHECK(!miss.edges);
    for (int i = 0; i < 40; i++) disp_vsync(NULL, NULL, NULL);
    miss_follow(1);                          /* the last eight at most */
    CHECK(miss.edges == 1u);
    return 0;
}
""", encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O1", "-Wall", "-Werror", "-Wno-unused-function", "-I", str(ROOT), str(tmp_path / "t.c"), "-lm", "-o", str(tmp_path / "t.exe")],
                   check=True, timeout=90)
    done = subprocess.run([str(tmp_path / "t.exe")], capture_output=True, text=True, timeout=30)
    assert done.returncode == 0, done.stdout


def test_a_clock_that_is_set_back_does_not_hold_the_thread() -> None:
    assert "CLOCK_REALTIME" not in OUT and "pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);" in OUT
