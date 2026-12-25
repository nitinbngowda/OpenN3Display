# SPDX-License-Identifier: GPL-3.0-or-later
"""Analog CPU / threading latency work of ANALOG_RESEARCH §40 (offline checks only; the dec_us / lat_us effect of
each change is a goggles bench result, AGENT_KT §7.2):

1. Decode CPU mask and I/Q hand-over: the decode thread and both parfor helpers stay on Cores 0-2 (7u) by default;
   exp_dec_cores12 moves them to Cores 1-2 (6u) and parfor then splits in two, never three (§11.5: three FIFO
   threads on two cores took dec_us from 7.5 to 45.5 ms). IQ_SPSC_CHUNK is 8 KiB in the unchanged 1 MiB ring.
2. parfor_dispatch: three threads from 24 rows on (was 45), so the 30- and 36-row strips of an 8-strip field use
   all three; 8 strips only with the exp_strips8 file (not byte-identical to 4 strips).
3. exp_prestage_par: try_prestage_yuv splits its chunks like render_yuv_finish (render_yuv_split); the pixels are
   checked in test_n3_scale_yuv.c (suite scale_yuv of test_analog_native.py, case prestage-par).

The parfor pool itself (par_helper_loop + parfor_dispatch) is compiled verbatim on host pthreads, futex replaced by
a yield loop, and run for every row count."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
SDR = ROOT / "sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")
DISP = (ROOT / "n3_analog_disp.c").read_text(encoding="utf-8").replace("\r\n", "\n")
PLAN = (SDR / "n3_parfor_plan.h").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a)]


def _func(src: str, sig: str) -> str:
    return _between(src, sig, "\n}\n")


def _run(tmp_path: Path, code: str, name: str, defines: tuple[str, ...] = ()) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src = tmp_path / f"{name}.c"
    exe = tmp_path / f"{name}.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function", "-Werror", *defines,
                    "-I", str(SDR), "-I", str(SDR / "cvbs"), str(src), "-o", str(exe), "-lpthread"],
                   check=True, timeout=90)
    return subprocess.run([str(exe)], check=True, timeout=60, capture_output=True, text=True).stdout


# ------------------------------------------------------------------------------------------- n3_parfor_plan.h

PLAN_MAIN = r'''
#include <stdio.h>
#include "n3_parfor_plan.h"
int main(void)
{
    const unsigned masks[] = { 0x7u, 0x6u, 0x1u, 0xfu };
    int bad = 0;
    for (unsigned m = 0; m < 4; m++) {
        for (int rows = 0; rows <= 600; rows++) {
            const unsigned nh = n3_parfor_helpers(rows, masks[m]);
            int prev = 0, minw = 1 << 30;
            for (unsigned t = 0; t <= nh; t++) {
                int y0, y1;
                n3_parfor_slice(rows, nh, t, &y0, &y1);
                bad += (y0 != prev) || (y1 < y0);
                if (y1 - y0 < minw) minw = y1 - y0;
                prev = y1;
            }
            bad += prev != rows;
            if (nh == 2u) bad += minw < 8;
            /* the slices of v0.6.3 (caller first third / half, helpers the rest) */
            if (nh == 1u) { int a, b; n3_parfor_slice(rows, 1u, 1u, &a, &b); bad += a != rows / 2 || b != rows; }
            if (nh == 2u) {
                int a, b, c, d;
                n3_parfor_slice(rows, 2u, 1u, &a, &b); n3_parfor_slice(rows, 2u, 2u, &c, &d);
                bad += a != rows / 3 || b != (rows * 2) / 3 || c != (rows * 2) / 3 || d != rows;
            }
        }
    }
    printf("%d", bad);
    const int probe[] = { 8, 23, 24, 30, 36, 40, 44, 45, 60, 72, 288 };
    for (unsigned m = 0; m < 3; m++)
        for (unsigned i = 0; i < sizeof probe / sizeof probe[0]; i++)
            printf(" %u", n3_parfor_helpers(probe[i], masks[m]));
    printf(" %u %u\n", n3_parfor_cores(0x7u), n3_parfor_cores(0xeu));
    return 0;
}
'''


def test_plan_helpers_and_slices(tmp_path: Path) -> None:
    out = [int(v) for v in _run(tmp_path, PLAN_MAIN, "plan").split()]
    assert out[0] == 0   # contiguous slices covering [0, rows), >= 8 rows each on three threads, v0.6.3 slice edges
    probe = (8, 23, 24, 30, 36, 40, 44, 45, 60, 72, 288)
    n = len(probe)
    by_mask = {m: dict(zip(probe, out[1 + i * n:1 + (i + 1) * n])) for i, m in enumerate(("7u", "6u", "1u"))}
    # default mask: nothing below 24 rows, two helpers from 24 on (NTSC 8 strips = 30 rows, PAL = 36, 6 strips = 40)
    assert by_mask["7u"] == {8: 0, 23: 0, 24: 2, 30: 2, 36: 2, 40: 2, 44: 2, 45: 2, 60: 2, 72: 2, 288: 2}
    # two cores: never three FIFO threads on them (§11.5)
    assert set(by_mask["6u"].values()) == {0, 1} and by_mask["6u"][30] == 1 and by_mask["6u"][23] == 0
    assert set(by_mask["1u"].values()) == {0}
    assert out[-2:] == [3, 2]   # Core 3 never counts: it belongs to n3_analog_disp


def test_plan_constants() -> None:
    assert "#define N3_DEC_CPUS_DEFAULT 0x7u" in PLAN and "#define N3_DEC_CPUS_CORES12 0x6u" in PLAN
    assert "#define N3_PARFOR_MIN_ROWS  24" in PLAN
    assert PLAN.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")


# --------------------------------------------------------------------------------- the pool, compiled verbatim

POOL_GLOBALS = _between(DAEMON, "static u8                       g_par_stack[2]", "static void futex_wait(volatile u32")
POOL = _between(DAEMON, "static void par_helper_loop(int id)", "/* Wait with < 133 us precision")

POOL_HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long long u64; typedef long long s64;
typedef void (*cvbs_slice_fn)(int i0, int i1, int slice, void *ctx);
#include "n3_parfor_plan.h"
#include "n3_rt_budget.h"
static void futex_wait(volatile u32 *a, u32 e) { while (__atomic_load_n(a, __ATOMIC_ACQUIRE) == e) sched_yield(); }
static void futex_wake(volatile u32 *a, u32 n) { (void)a; (void)n; }
#define sc6(...) ((void)0)
#define SYS_setpriority 0
static u32 g_dec_cpus = DEC_CPUS;
static volatile u32 g_aff[2];
static __thread int t_helper = -1;
static void set_cpu_affinity(u64 m) { if (t_helper >= 0) g_aff[t_helper] = (u32)m; }
static void set_rt_fifo(int p) { (void)p; }
static u64 now_us(void) { return 0; }
static u64 thread_cpu_us(void) { return 0; }
static void rt_check(n3_rt_budget *b, int p) { (void)b; (void)p; }
@GLOBALS@
@POOL@
static int cover[1200];
static volatile u32 ids;
static void work(int y0, int y1, int id, void *ctx)
{
    (void)ctx;
    for (int y = y0; y < y1; y++) __atomic_add_fetch(&cover[y], 1, __ATOMIC_RELAXED);
    if (y1 > y0) __atomic_or_fetch(&ids, 1u << id, __ATOMIC_RELAXED);
}
static void *h0(void *p) { (void)p; t_helper = 0; par_helper_0(); return NULL; }
static void *h1(void *p) { (void)p; t_helper = 1; par_helper_1(); return NULL; }
int main(void)
{
    pthread_t a, b;
    (void)g_par_stack;   /* the daemon's clone() stacks; pthreads bring their own */
    if (pthread_create(&a, NULL, h0, NULL) || pthread_create(&b, NULL, h1, NULL)) return 1;
    g_par_ok = 1;
    int bad = 0;
    const int probe[] = { 23, 24, 30, 36, 44, 45, 72 };
    unsigned used[sizeof probe / sizeof probe[0]];
    for (int rep = 0; rep < 3; rep++)
        for (int rows = 0; rows <= 1080; rows++) {
            for (int y = 0; y < rows; y++) cover[y] = 0;
            ids = 0u;
            parfor_dispatch(rows, work, NULL);
            for (int y = 0; y < rows; y++) bad += cover[y] != 1;
            for (unsigned i = 0; i < sizeof probe / sizeof probe[0]; i++)
                if (rows == probe[i]) used[i] = (unsigned)__builtin_popcount(ids);
        }
    while (!g_aff[0] || !g_aff[1]) sched_yield();
    printf("%d %u %u %u %u", bad, g_par_calls, g_par_disp, g_par_disp3, g_aff[0] | (g_aff[1] << 8));
    for (unsigned i = 0; i < sizeof probe / sizeof probe[0]; i++) printf(" %u", used[i]);
    printf("\n");
    return 0;
}
'''


def _pool_code() -> str:
    pool = POOL.replace('__asm__ volatile("yield" ::: "memory");', "sched_yield();")
    pool = pool.replace('__asm__ volatile("dmb ish" ::: "memory");', "__atomic_thread_fence(__ATOMIC_SEQ_CST);")
    assert "__asm__" not in pool
    return POOL_HARNESS.replace("@GLOBALS@", POOL_GLOBALS).replace("@POOL@", pool)


@pytest.mark.parametrize("mask,threads", [("0x7u", (1, 3, 3, 3, 3, 3, 3)), ("0x6u", (1, 2, 2, 2, 2, 2, 2))])
def test_pool_covers_every_row_once_on_the_planned_threads(tmp_path: Path, mask: str, threads: tuple) -> None:
    out = [int(v) for v in _run(tmp_path, _pool_code(), "pool", (f"-DDEC_CPUS={mask}",)).split()]
    bad, calls, disp, disp3, aff = out[:5]
    assert bad == 0                                  # every row exactly once, every row count 0 .. 1080
    assert calls == 3 * 1081 and disp == 3 * (1081 - 24)
    assert disp3 == (disp if mask == "0x7u" else 0)
    m = int(mask.rstrip("u"), 16)
    assert aff == m | (m << 8)                       # both helpers on the decode mask
    assert tuple(out[5:]) == threads                 # rows 23, 24, 30, 36, 44, 45, 72


# ------------------------------------------------------------------------------------------- daemon wiring

def test_dispatch_and_helpers_use_the_plan() -> None:
    disp = _func(DAEMON, "static void parfor_dispatch(int total_rows, cvbs_slice_fn fn, void *ctx)")
    assert "n3_parfor_helpers(total_rows, g_dec_cpus)" in disp and ">= 45" not in disp
    assert "n3_parfor_slice(total_rows, nhelp, 0u, &c0, &c1);" in disp
    helper = _func(DAEMON, "static void par_helper_loop(int id)")
    assert "n3_parfor_slice(total, nhelp, (u32)id + 1u, &y0, &y1);" in helper
    assert '#include "n3_parfor_plan.h"' in DAEMON
    assert '" par3="' in DAEMON


def test_decode_threads_follow_the_decode_mask_and_the_io_threads_stay_on_core_0() -> None:
    assert "set_cpu_affinity(g_dec_cpus);" in _func(DAEMON, "static void par_helper_loop(int id)")
    worker = DAEMON[DAEMON.index("static void demod_worker_main(void)"):]
    worker = worker[:worker.index("for (;;) {")]
    assert "set_cpu_affinity(g_dec_cpus);" in worker and "set_rt_fifo(30);" in worker
    assert "set_cpu_affinity(7u)" not in DAEMON   # the mask has one source
    assert "set_cpu_affinity(0x1u);" in _func(DAEMON, "static void iq_demod_main(void)")
    assert "set_cpu_affinity(1u); /* Core 0 dedicated to USB3 URB reaper */" in DAEMON


def test_bench_flags_are_opt_in_and_read_before_the_threads_start() -> None:
    assert '#define PATH_EXP_STRIPS8       ODJI_DIR "/exp_strips8"' in DAEMON
    assert '#define PATH_EXP_DEC_CORES12   ODJI_DIR "/exp_dec_cores12"' in DAEMON
    assert re.search(r"^static int g_strips8\s*= 0;", DAEMON, re.M)
    assert re.search(r"^static u32 g_dec_cpus\s*= N3_DEC_CPUS_DEFAULT;", DAEMON, re.M)
    main = _func(DAEMON, "int c_main(")
    a = main.index("g_strips8 = path_exists(PATH_EXP_STRIPS8) ? 1 : 0;")
    b = main.index("g_dec_cpus = path_exists(PATH_EXP_DEC_CORES12) ? N3_DEC_CPUS_CORES12 : N3_DEC_CPUS_DEFAULT;")
    assert max(a, b) < main.index("spawn_worker_thread(par_helper_0") < main.index("spawn_worker_thread(demod_worker_main")
    cfg = _func(DAEMON, "static void demod_ensure_config(u32 vmode, int reset_demod, u32 ant_sel, int low_latency)")
    assert "c.n_strips   = g_strips8 || (low_latency && g_locked_ntsc) ? CVBS_STRIPS_MAX : CVBS_STRIPS;" in cfg
    # no analog.cmd command for either: thread placement and the strip grid are fixed for a daemon run
    assert '"set-strips' not in DAEMON and '"set-dec-cores' not in DAEMON


def test_iq_hand_over_chunk_is_8_kib_in_the_same_ring() -> None:
    assert re.search(r"^#define IQ_SPSC_SZ\s+1048576u", DAEMON, re.M)
    assert re.search(r"^#define IQ_SPSC_CHUNK\s+8192u", DAEMON, re.M)
    chunk = _func(DAEMON, "static u32 iq_chunk(u64 rd, u64 wr)")
    assert "if (n > IQ_SPSC_CHUNK) n = IQ_SPSC_CHUNK;" in chunk
    # 8 KiB is a whole number of 256-sample demod tiles of 2-byte I/Q samples, and divides the ring
    assert 8192 % (256 * 2) == 0 and 1048576 % 8192 == 0


# ------------------------------------------------------------------------------------------- renderer wiring

def test_prestage_par_is_opt_in_and_shares_the_finish_split() -> None:
    assert '#define N3_PRESTAGE_PAR_FLAG "/data/local/tmp/odji/exp_prestage_par"' in DISP
    assert re.search(r"^static int g_prestage_par;", DISP, re.M)
    assert "#define PRESTAGE_PAR_CHUNK (3 * PRESTAGE_CHUNK)" in DISP
    stage = _func(DISP, "static uint64_t try_prestage_yuv(")
    assert "const int chunk = g_prestage_par && parallel_count == 2 ? PRESTAGE_PAR_CHUNK : PRESTAGE_CHUNK;" in stage
    assert "render_yuv_split(g, par, shm->pixels[b], (int)(2u * sl->stride), dst, y, y1, NULL, NULL, 0);" in stage
    assert "!= commit0) break;" in stage   # still looks at commit_seq after every chunk
    finish = _func(DISP, "static void render_yuv_finish(")
    assert "render_yuv_split(g, par, src, pitch, dst, y_from, DISP_H, ov_fn, overlay, share);" in finish
    assert "pthread_cond_signal" not in finish   # one split routine for both callers
    split = _between(DISP, "/* Output rows [y0, y1) of the YUV picture", "\n}\n")
    # the thresholds and cut points that test_n3_scale_yuv.c (render_split_like_disp) mirrors
    for frag in ("rem >= 180", "rem >= 120", "(rem * 42) / 100", "(rem * 71) / 100", "(rem * 62) / 100",
                 "if (mid2 >= y1) mid2 = y1 - 2;", "if (mid >= y1) mid = y1 - 2;"):
        assert frag in split, frag
    # both barriers wait for every helper before returning: no helper still writes when the caller goes on
    assert split.count("while (jobs[i].busy) pthread_cond_wait") == 1 and split.count("while (j->busy)") == 1
    main = _func(DISP, "int main(int argc, char **argv)")
    assert main.index("prestage_par_read();") < main.index("render_helpers_start()")
    scale = (ROOT / "test_n3_scale_yuv.c").read_text(encoding="utf-8")
    assert '"prestage-par"' in scale and "render_split_like_disp(&g, &c, poison, pitch, got, done, y1);" in scale
