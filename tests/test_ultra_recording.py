# SPDX-License-Identifier: GPL-3.0-or-later
"""Recording while Low Latency Ultra stays on.

Ultra hands a surface to the LCD before its lower rows exist, so no recorder may read that surface. The AVI
recorder does not: the receiver queues a copy of the field after it is complete. Its queue and worker are cut
out of s2_sdr_daemon_n3.c and run here on host threads, with a picture store that is reused as on the goggles
and an SD card that stops. The test must fail when the queue hands a buffer out while the worker reads it."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8").replace("\r\n", "\n")


DAEMON, DISP = _read("s2_sdr_daemon_n3.c"), _read("n3_analog_disp.c")


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a) + len(end)]


def _build(tmp_path: Path, name: str, code: str, *flags: str) -> subprocess.CompletedProcess[str]:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / f"{name}.c", tmp_path / f"{name}.exe"
    src.write_text(code, encoding="utf-8")
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Wno-unused", *extra, *flags, "-I", str(ROOT / "sdr"),
                    str(src), "-pthread", "-o", str(exe)], check=True, timeout=120)
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)


HARNESS = r"""
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "dvr_mjpeg.h"
typedef uint8_t u8; typedef uint32_t u32; typedef int32_t s32; typedef int64_t s64; typedef unsigned long long u64;
#define SHM3_MAX_W 640u
#define SHM3_MAX_H 576u
#define SHM3_FMT_YUV 1u
#define SHM3_FMT_FIELD 2u
#define CANVAS_W 640u
#define CANVAS_H 360u
#define DVR_MIN_FREE_MIB 256ULL
#define SYS_futex 0
#define SYS_setpriority 0
#define FUTEX_WAKE_PRIVATE 0
static u64 clock_us = 1000000;
static u64 now_us(void) { return __atomic_load_n(&clock_us, __ATOMIC_ACQUIRE); }
static s64 sc6(int n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) { (void)n; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
static volatile int over, card_stuck, compose_waits;
static u32 submits, in_compose, passed_at;
static void sleep_ms(u32 ms) { (void)ms; if (over) pthread_exit(NULL); usleep(100); }
static void set_cpu_affinity(u64 m) { (void)m; }
static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static void log_write(int f, const char *m, size_t n) { (void)f; (void)m; (void)n; }
static void err_str(const char *s) { (void)s; }
static void sys_close(int f) { (void)f; }
static u64 dvr_free_mib(const char *p) { (void)p; return 1000; }
static int g_aspect_16_9;
/*QUEUE*/
static dvr_grid_t closed;               /* the last clip, when it was closed */
static u32 clips, seen[4000], n_seen, torn, partial;
static int dvr_open_clip(char *p) { buf_str(p, "clip"); clips++; return 3; }
static int dvr_flush_clip(int fd, const dvr_grid_t *g, int last) { (void)fd; if (last) closed = *g; return 0; }
static void dvr_log_clip(const char *a, const char *b, const dvr_grid_t *g) { (void)a; (void)b; (void)g; }
static int dvr_write_cb(void *c, const void *b, dvr_u32 n)
{
    (void)c; (void)b; (void)n;
    while (card_stuck && !over) usleep(100); /* an SD card that takes no data */
    return 0;
}
/* Reads a queued field in two halves, with six more fields offered in between when compose_waits is set.
 * Every 32-bit word of a field holds its number, also below the row where Ultra cuts. */
static void dvr_compose_canvas(const u8 *raw, const dvr_job_t *j, u32 *dst)
{
    const u32 words = j->rows * SHM3_MAX_W / 2u, from = __atomic_load_n(&submits, __ATOMIC_ACQUIRE);
    u32 first, w;
    memcpy(&first, raw, 4);
    __atomic_store_n(&in_compose, 1u, __ATOMIC_RELEASE);
    for (u32 i = 0; i < words; i++) {
        if (i == words / 2u)
            while (compose_waits && !over && __atomic_load_n(&submits, __ATOMIC_ACQUIRE) - from < 6u) usleep(50);
        w = __atomic_load_n((const u32 *)raw + i, __ATOMIC_RELAXED);
        if (w != first) { torn++; break; }
    }
    __atomic_store_n(&in_compose, 0u, __ATOMIC_RELEASE);
    if (first == 0xffffffffu) partial++;
    if (n_seen < 4000) seen[n_seen++] = first;
    dst[0] = first;
}
#define dvr_encode_jpeg_argb(c, w, h, out, cap) ((out)[0] = 1, (dvr_u32)101)
/*WORKER*/
static void *worker(void *a) { (void)a; dvr_worker_main(); return NULL; }

/* The receiver: three stores used in turn. The upper rows are out first (Ultra shows them), then the others,
 * and only then is the field offered to the recorder. */
static u32 store[3][SHM3_MAX_W * SHM3_MAX_H], gen;
static void field(void)
{
    u32 *s = store[++gen % 3u];
    const u32 rows = 240, words = rows * SHM3_MAX_W / 2u;
    for (u32 i = 0; i < words; i++) s[i] = 0xffffffffu;      /* not decoded yet */
    for (u32 i = 0; i < words; i++) s[i] = gen;
    __atomic_add_fetch(&clock_us, 16683, __ATOMIC_ACQ_REL);
    dvr_submit_shm_video(s, rows, SHM3_FMT_YUV | SHM3_FMT_FIELD, 1, "R", 1, 5658, -50, 0, 0, 1, 0);
    __atomic_add_fetch(&submits, 1u, __ATOMIC_ACQ_REL);
}
#define CHECK(c) do { if (!(c)) { printf("FAILED %s line %d: gen=%u seen=%u torn=%u partial=%u frames=%u holes=%u\n", #c, __LINE__, gen, n_seen, torn, partial, closed.nframes, closed.placeholders); fflush(stdout); _exit(1); } } while (0)
static void until(volatile int *v, int want) { for (int i = 0; i < 100000 && *v != want; i++) usleep(100); CHECK(*v == want); }

int main(void)
{
    pthread_t t;
#ifndef _WIN32                                               /* there the timeout of _build() ends it */
    alarm(100);
#endif
    g_dvr_thread_ok = 1;
    pthread_create(&t, NULL, worker, NULL);
    for (int i = 0; i < 5; i++) field();                     /* not recording: nothing is copied */
    CHECK(g_dvr_wr == 0);

    /* 1. a good card */
    g_dvr_want = 1; until(&g_dvr_recording, 1);
    const u32 start = gen;
    for (int i = 0; i < 200; i++) { field(); usleep(1500); }
    /* 2. the worker is slower than the video: it never sees a buffer change under it */
    compose_waits = 1;
    for (int i = 0; i < 400; i++) { field(); usleep(200); }
    compose_waits = 0;
    /* 3. the card takes no data for 100 fields: every call comes back, or this never ends */
    card_stuck = 1;
    for (int i = 0; i < 100; i++) field();
    card_stuck = 0;
    for (int i = 0; i < 100; i++) { field(); usleep(1500); }
    /* 4. stopped and started between two fields */
    g_dvr_want = 0; until(&g_dvr_recording, 0);
    const u32 stop = gen, had = n_seen, wr = g_dvr_wr;
    for (int i = 0; i < 20; i++) field();
    CHECK(g_dvr_wr == wr);
    CHECK(closed.placeholders > 90 && closed.nframes > 700 && closed.nframes <= stop - start + 3); /* the clip keeps its length */
    g_dvr_want = 1; until(&g_dvr_recording, 1);
    for (int i = 0; i < 50; i++) { field(); usleep(1500); }
    g_dvr_want = 0; until(&g_dvr_recording, 0);
    over = 1; pthread_join(t, NULL);
    CHECK(clips == 2 && n_seen > had && seen[had] > stop);   /* nothing left over from the first clip */
    CHECK(torn == 0 && partial == 0);
    for (u32 i = 1; i < n_seen; i++) CHECK(seen[i] > seen[i - 1]);
    printf("ok: %u fields, %u recorded, %u holes in the first clip\n", gen, n_seen, closed.placeholders);
    return 0;
}
"""


def _recorder(submit: str, worker: str) -> str:
    state = _between(DAEMON, "typedef struct {\n    u32  rows;", "static char             g_dvr_clip_dir[96] = {0};")
    return HARNESS.replace("/*QUEUE*/", state + "\n" + submit).replace("/*WORKER*/", worker)


SUBMIT = _between(DAEMON, "static void dvr_submit_shm_video(", "\n}\n")
WORKER = _between(DAEMON, "static void dvr_worker_main(void)", "\n}\n")


def test_avi_queue_keeps_whole_fields_and_never_waits_for_the_card(tmp_path: Path) -> None:
    run = _build(tmp_path, "recorder", _recorder(SUBMIT, WORKER))
    assert run.returncode == 0, run.stdout + run.stderr


@pytest.mark.parametrize("broken", ["third field into two buffers", "buffer returned before it was read"])
def test_the_ownership_check_sees_a_broken_queue(tmp_path: Path, broken: str) -> None:
    submit, worker = SUBMIT, WORKER
    if broken.startswith("third"):
        submit = submit.replace("(wr - rd) >= 2u", "(wr - rd) >= 3u")
    else:
        free = "        __atomic_store_n(&g_dvr_rd, rd + 1u, __ATOMIC_RELEASE);\n"
        read = "        dvr_compose_canvas(g_dvr_raw[slot_idx], job, g_dvr_canvas);\n"
        assert read + free in worker
        worker = worker.replace(read + free, free + read)
    assert (submit, worker) != (SUBMIT, WORKER)
    run = _build(tmp_path, "broken", _recorder(submit, worker), "-fno-sanitize=all")
    assert run.returncode and "torn" in run.stdout, run.stdout + run.stderr


def test_the_recorder_gets_a_field_only_after_it_is_complete() -> None:
    body = _between(DAEMON, "static void render_live_video_band(", "\n}\n")
    last = body[body.index("g_stage_open = 0;\n\n    {"):]
    assert last.index("shm3_commit(slot,") < last.index("dvr_submit_shm_video(g_shm->pixels[slot]")
    # one thread writes the stores and copies them, so none is reused during the copy
    assert "dvr_submit" not in _between(DAEMON, "static void shm3_stage(", "\n}\n")
    # the MP4 worker checks the field's number around its copy (test_n3_avc_writer.c)
    copy = _between(_read("n3_avc_queue.h"), "static int avc_raw_copy(", "\n}\n")
    assert copy.index("memcpy(q->pixels") < copy.rindex("!= gen)")


def test_recording_does_not_end_ultra(tmp_path: Path) -> None:
    """The renderer's own two conditions, compiled as they stand."""
    early = re.search(r"const int early = [^;]*;", DISP)
    strip = re.search(r"const uint32_t \*strip = [^;]*;", DISP)
    only = re.search(r"picture_only = beam_on &&[^;]*;", DISP)
    assert early and strip and only
    code = r"""
#include <stdint.h>
#include <stdio.h>
#define SHM3_NSLOTS 3u
enum { MP_CLOSED, MP_MAIN };
typedef struct { uint32_t mode, hsync_score, flags, hud_meta, build_slot, ovl[4]; struct { uint32_t gen; } slot[3]; } sdr_shm3_t;
static sdr_shm3_t mem, *shm = &mem;
LOCKED
static struct { struct { int page; } menu; int scanning; } ic;
static struct { int cap; } g_dl;
static struct { int surf; } g_rc;
static struct { uint32_t decided; int poor; } beam;
#define beam_sync(b, locked) ((locked) || (b)->poor)   /* n3_beam.h: test_n3_beam.c */
static struct { int areas; } ui;
static int beam_on, picture_only, ready, avi_active;
static uint64_t now_us(void) { return 1; }
static int n3_lcd_beam_ready(uint64_t t) { (void)t; return ready; }
static int strip_visible(const uint32_t *s) { return s && s[0]; }
static int goes_early(void) { avi_active = !!(shm->hud_meta & (1u << 10)); EARLY return early; }
static void drew(void) { STRIP picture_only = 0; ONLY }
#define CHECK(c) do { if (!(c)) { printf("FAILED %s\n", #c); return 1; } } while (0)
int main(void)
{
    beam_on = ready = 1; mem.mode = 1; mem.hsync_score = 95; mem.flags = 1u << 20; mem.slot[0].gen = 7; g_rc.surf = -1;
    drew(); CHECK(goes_early());
    mem.hud_meta = 1u << 10; mem.ovl[0] = 0xff000000u;   /* AVI recording: the receiver draws its red mark */
    drew(); CHECK(picture_only && goes_early());
    mem.hud_meta = 0; drew(); CHECK(!goes_early());      /* a banner of the receiver, not recording */
    mem.hud_meta = 1u << 10;
    ui.areas = 1; drew(); CHECK(!goes_early()); ui.areas = 0; drew();   /* "Recording stopped" and other messages */
    ic.menu.page = MP_MAIN; CHECK(!goes_early()); ic.menu.page = MP_CLOSED;
    ic.scanning = 1; CHECK(!goes_early()); ic.scanning = 0;
    mem.hsync_score = 80; CHECK(!goes_early());
    beam.poor = 1; CHECK(goes_early()); mem.mode = 2; CHECK(!goes_early()); mem.mode = 1; beam.poor = 0; mem.hsync_score = 95;
    mem.flags = 0; CHECK(!goes_early()); mem.flags = 1u << 20;   /* noise: the score alone stays at 100 */
    ready = 0; CHECK(!goes_early()); ready = 1;
    beam.decided = 7; CHECK(!goes_early()); beam.decided = 0;
    beam_on = 0; CHECK(!goes_early());                   /* Off and Standard */
    return 0;
}
""".replace("EARLY", early[0]).replace("STRIP", strip[0]).replace("ONLY", only[0]).replace("LOCKED", _between(DISP, "static int video_locked(", "\n}\n"))
    run = _build(tmp_path, "gate", code)
    assert run.returncode == 0, run.stdout


def test_noise_does_not_hold_the_lcd_timing() -> None:
    """Without a transmitter hsync_score is 100: the receiver says apart whether sync pulses arrive."""
    assert "__atomic_load_n(&g_st_on_time, __ATOMIC_RELAXED) >= 50u ? (1u << 20) : 0u" in _between(DAEMON, "static void render_live_video_band(", "\n}\n")
    assert "const int lcd_field = live_low_latency && video_locked(shm) &&" in DISP
