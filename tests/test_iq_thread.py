# SPDX-License-Identifier: GPL-3.0-or-later
"""The QUAD I/Q demodulator on its own thread (s2_sdr_daemon_n3.c: iq_spsc_push / iq_demod_main / iq_demod_flush).

The USB thread only copies I/Q bytes into a single-producer single-consumer ring; the I/Q thread runs the
stage of test_iq_mrc.py. Here: the thread's placement and priority, the hand-over points, no spinning in a
FIFO thread, and (compiled verbatim, host pthreads, futex replaced by a yield loop) the same FM bytes as the
synchronous stage for any USB split, plus overflow keeping the sample timeline. Offline only: whether the
ring snaps stop is a bench result."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
DAEMON = (ROOT / "s2_sdr_daemon_n3.c").read_text(encoding="utf-8").replace("\r\n", "\n")


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a)]


def _func(sig: str) -> str:
    return _between(DAEMON, sig, "\n}\n")


def test_thread_runs_on_core_0_below_usb_and_above_decoders() -> None:
    main = _func("static void iq_demod_main(void)")
    assert "set_cpu_affinity(0x1u);" in main and "set_rt_fifo(38);" in main and "rt_check(&rb, 38);" in main
    assert "set_cpu_affinity(1u); /* Core 0 dedicated to USB3 URB reaper */" in DAEMON
    assert "set_rt_fifo(45);" in DAEMON and _func("static void par_helper_loop(int id)").count("set_rt_fifo(30);") == 1
    spawn = DAEMON.index("g_iq_thread_ok = (spawn_worker_thread(iq_demod_main, g_iq_stack + sizeof(g_iq_stack), "
                         "CLONE_THREAD_FLAGS) > 0);")
    # started with the decode threads, before the main loop reads the first epoch
    assert DAEMON.index("spawn_worker_thread(demod_worker_main") < spawn < DAEMON.index("for (;;) {", spawn)


def test_usb_reader_only_copies_iq() -> None:
    rd = _func("static int bulk_read_stream_to_ring(int fd, u32 total, u32 timeout_ms, const struct odji_req *next)\n{")
    assert "bb_ring_push(" not in rd and rd.count("bb_stream_push(") == 3
    push = _func("static void bb_stream_push(const u8 *src, u32 n)")
    assert "if (g_stream_iq && g_iq_thread_ok) iq_spsc_push(src, n);" in push
    spsc = _func("static void iq_spsc_push(const u8 *src, u32 n)")
    assert "iq_ring_push" not in spsc and "n3_iq_demod_block" not in spsc and "bb_ring_put" not in spsc


def test_every_hand_over_flushes_first() -> None:
    epoch = _func("static int bb_read_epoch(")
    assert epoch.index("iq_demod_flush(0);") < epoch.index("g_iq_restart = 1;") < epoch.index("g_stream_iq = iq;")
    assert epoch.index("if (rc != 0) iq_demod_flush(1);") < epoch.index("if (rc != 0) g_iq_restart = 1;")
    sig = _func("static void bb_signal_epoch(int reset_demod)")
    assert sig.index("iq_demod_flush(0);") < sig.index("g_iq_restart = 1;") < sig.index("g_bb_wr")
    assert _func("static void bb_pause_worker(void)").split("\n")[2].strip().startswith("iq_demod_flush(0);")
    # the bbdump buffer is read by the main thread only with the I/Q thread idle
    assert DAEMON.index("if (g_dump_buf) iq_demod_flush(0);   /* the I/Q thread also writes the dump") < \
        DAEMON.index("if (g_dump_buf && g_dump_len >= g_dump_cap) {")


def test_no_spin_in_the_fifo_threads() -> None:
    main = _func("static void iq_demod_main(void)")
    flush = _func("static void iq_demod_flush(int reset)")
    assert "futex_wait(&g_iq_wake, seq);" in main and "futex_wake(&g_iq_flush_done, 1u);" in main
    assert "futex_wait(&g_iq_flush_done, d);" in flush
    for body in (main, flush, _func("static void iq_spsc_push(const u8 *src, u32 n)")):
        assert "sleep_ms" not in body and "yield" not in body and "dmb" not in body
        assert not re.search(r"while\s*\([^)]*\)\s*;", body)   # no empty busy loop
    # the producer never blocks: a full ring drops (and records) the push
    spsc = _func("static void iq_spsc_push(const u8 *src, u32 n)")
    assert "futex_wait" not in spsc and "g_iq_drops" in spsc
    assert "\" iqdrop=\"" in DAEMON and "\" iqpk_kb=\"" in DAEMON


HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
typedef unsigned char u8; typedef signed char s8; typedef unsigned int u32; typedef unsigned long long u64;
typedef long long s64;
#include "n3_iq_demod.h"
#include "n3_rt_budget.h"
static u8 *g_out; static volatile u32 g_out_n;
static void bb_ring_put(const u8 *src, u32 n) { for (u32 k = 0; k < n; k++) g_out[g_out_n++] = src[k]; }
static void out_str(const char *s) { (void)s; }
/* futex stand-ins: a wait returns once the word moved (the real one may also return early) */
static void futex_wait(volatile u32 *a, u32 e) { while (__atomic_load_n(a, __ATOMIC_ACQUIRE) == e) sched_yield(); }
static void futex_wake(volatile u32 *a, u32 n) { (void)a; (void)n; }
#define sc6(...) ((void)0)
#define SYS_setpriority 0
static void set_cpu_affinity(u64 m) { (void)m; }
static void set_rt_fifo(int p) { (void)p; }
static u64 now_us(void) { return 0; }
static u64 thread_cpu_us(void) { return 0; }
static void rt_check(n3_rt_budget *b, int p) { (void)b; (void)p; }
@STAGE@
@SPSC@
#define N 60000u
static u8 iq[2 * N];
static u8 ref[N], got[N];
static u32 rng = 7u;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static void *consumer(void *p) { (void)p; iq_demod_main(); return NULL; }
int main(void)
{
    n3_iq_demod_init(&g_iq_dem);
    g_iq_dem.use_click = 0;   /* exact bytes for any split (test_iq_mrc.py) */
    for (u32 k = 0; k < N; k++) {
        int i = (int)(50.0 * __builtin_cos(0.3 * k)) + (int)(rnd() % 9u) - 4;
        int q = (int)(50.0 * __builtin_sin(0.3 * k)) + (int)(rnd() % 9u) - 4;
        iq[2 * k] = (u8)(s8)i; iq[2 * k + 1] = (u8)(s8)q;
    }
    for (u32 k = 30000u; k < 31000u; k++) { iq[2 * k] = 0x7f; iq[2 * k + 1] = 0x80; }
    /* reference: the synchronous stage */
    g_out = ref; g_out_n = 0u; g_iq_restart = 1; g_stream_iq = 1; g_iq_thread_ok = 0;
    bb_stream_push(iq, 2u * N);
    const u32 nref = g_out_n;
    pthread_t th;
    if (pthread_create(&th, NULL, consumer, NULL)) return 1;
    g_iq_thread_ok = 1;
    int same = 1;
    for (int t = 0; t < 10; t++) {
        iq_demod_flush(0);
        g_out = got; g_out_n = 0u; g_iq_restart = 1;
        u32 off = 0u;
        while (off < 2u * N) {
            u32 len = (t & 1) ? (rnd() % 20000u) + 1u : ((rnd() % 8192u) + 1u) * 2u;
            if (len > 2u * N - off) len = 2u * N - off;
            bb_stream_push(iq + off, len);
            off += len;
        }
        iq_demod_flush(0);
        same &= (g_out_n == nref);
        for (u32 k = 0; k < nref && k < N; k++) same &= (got[k] == ref[k]);
    }
    /* reset: everything pushed is gone once it returns, and the next byte restarts the filter */
    bb_stream_push(iq, 2u * 20000u);
    iq_demod_flush(1);
    int reset_ok = (g_iq_rd == g_iq_wr) && g_iq_restart == 1 && g_iq_gap_tail == g_iq_gap_head;
    printf("%u %d %d %u\n", nref, same, reset_ok, g_iq_drops);
    return 0;
}
'''

OVERFLOW_MAIN = r'''
int main(void)
{
    n3_iq_demod_init(&g_iq_dem);
    static u8 buf[2 * 120000u], out[200000u];
    for (u32 k = 0; k < sizeof buf; k++) buf[k] = (u8)(rnd() % 100u);   /* never (+127, -128) */
    pthread_t th;
    if (pthread_create(&th, NULL, consumer, NULL)) return 1;
    g_iq_thread_ok = 1; g_stream_iq = 1;
    g_out = out; g_out_n = 0u; g_iq_restart = 1;
    u32 off = 0u, pushes = 0u;
    while (off < sizeof buf) {
        u32 len = (pushes & 1u) ? 6000u : 2000u;   /* 6000 never fits the 4 KiB test ring */
        if (len > sizeof buf - off) len = sizeof buf - off;
        bb_stream_push(buf + off, len);
        off += len;
        if ((++pushes & 3u) == 0u) iq_demod_flush(0);   /* keep the 16 overflow records from filling up */
    }
    iq_demod_flush(0);
    u32 marks = 0u;
    for (u32 k = 1u; k < g_out_n; k++) marks += (out[k] == 0x7f && out[k - 1u] == 0x80);
    printf("%u %u %u\n", g_out_n, g_iq_drops, marks);
    return 0;
}
'''


def _run(tmp_path: Path, code: str) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-variable", "-Werror",
                    "-I", ROOT / "sdr", src, "-lm", "-o", exe], check=True, timeout=90)
    return subprocess.run([exe], check=True, timeout=60, capture_output=True, text=True).stdout


STAGE = _between(DAEMON, "#define FM_FLG_IQ_OUT    (1u << 17)", "/* Read one epoch's samples")
SPSC = _between(DAEMON, "#define IQ_SPSC_SZ ", "static int bb_read_epoch(")


def test_thread_gives_the_synchronous_bytes_for_any_split(tmp_path: Path) -> None:
    out = _run(tmp_path, HARNESS.replace("@STAGE@", STAGE).replace("@SPSC@", SPSC)).split()
    n, same, reset_ok, drops = (int(v) for v in out)
    assert n == 60000 and same == 1 and reset_ok == 1 and drops == 0


def test_overflow_drops_but_keeps_the_sample_timeline(tmp_path: Path) -> None:
    small = re.sub(r"#define IQ_SPSC_SZ\s+\d+u", "#define IQ_SPSC_SZ     4096u", SPSC, count=1)
    assert small != SPSC
    code = HARNESS.replace("@STAGE@", STAGE).replace("@SPSC@", small)
    code = code[:code.index("int main(void)")] + OVERFLOW_MAIN
    total, drops, marks = (int(v) for v in _run(tmp_path, code).split())
    assert total == 120000          # one FM byte per I/Q sample, dropped ones as marker bytes
    assert drops >= 20              # every 6000 B push
    assert marks >= 1000            # the drops show up as FM marker runs (bb_hole_scan blanks them)
