# SPDX-License-Identifier: GPL-3.0-or-later
"""A start whose radio setup fails: the receiver tries again, gives up after three setups, and the
wait screen says so.

The code under test is cut out of s2_sdr_daemon_n3.c and n3_analog_disp.c and compiled with
stand-ins for the radio, the files and kill()."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")


DAEMON, DISP = _read("s2_sdr_daemon_n3.c"), _read("n3_analog_disp.c")


def _between(src: str, start: str, end: str, *, keep_end: bool = True) -> str:
    """From `start` up to the first `end` after it; `start` must be unique."""
    assert src.count(start) == 1, (src.count(start), start)
    at = src.index(start)
    stop = src.index(end, at + len(start))
    return src[at:stop + (len(end) if keep_end else 0)]


def _run(tmp_path: Path, code: str) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-Wall", "-Wno-unused", "-Wno-format-truncation",
                    "-Werror=implicit-function-declaration", src, "-o", exe], check=True, timeout=90)
    return subprocess.run([exe], cwd=tmp_path, check=True, timeout=30, capture_output=True, text=True).stdout


# ---- the receiver (s2_sdr_daemon_n3.c) ----

RADIO = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint32_t u32; typedef int32_t s32;
typedef unsigned long long u64; typedef long long s64;
#define ODJI_DIR "odji"
#define PATH_NO_DCFIT "no_dcfit"
#define PATH_RF_SWITCH "switch"
#define PATH_RF_SWITCH_V "vswitch"
#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT 64
#define O_TRUNC 512
#define SIGCHLD 17
enum { SYS_clone = 1, SYS_execve, SYS_exit_group, SYS_wait4, CMD_SET_BW, CMD_SCAN_CH };
struct odji_rsp { u32 status, len; };

/* The radio: what a setup returns, whether the hook answers afterwards, whether it delivers pictures. */
static int setup_rc, hook, streams, bound;
static int setups, resets, stops, tuned, tuned_bw, order_bw, order_run, order;
static char status_file[200];
static u64 clock_us = 10000000ULL;

static u64 now_us(void) { return clock_us; }
static void sleep_ms(u32 ms) { clock_us += ms * 1000ULL; }
static int ui_bound(void) { return bound; }
static char said[16384];
static void out_str(const char *s) { strncat(said, s, sizeof said - strlen(said) - 1); }
static char errors[4096];
static void err_str(const char *s) { strncat(errors, s, sizeof errors - strlen(errors) - 1); }
static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *buf_u64(char *p, u64 v) { return p + sprintf(p, "%llu", v); }
static char *buf_hex16(char *p, u32 v) { return p + sprintf(p, "%04x", v & 0xffffu); }
static int streq(const char *a, const char *b) { return !strcmp(a, b); }
static s64 sys_open(const char *p, int f, int m) { (void)f; (void)m; if (strstr(p, "disp_stop")) stops++; return -1; }
static void sys_close(int fd) { (void)fd; }
static s64 sys_unlink(const char *p) { if (strstr(p, "rf-popup.txt")) status_file[0] = 0; return 0; }
static int path_exists(const char *p) { (void)p; return 0; }
static int write_file_atomic(const char *tmp, const char *path, const void *b, size_t n)
{
    if (strcmp(tmp, path) && strstr(path, "odji/rf-popup.txt")) { memcpy(status_file, b, n); status_file[n] = 0; }
    return 0;
}
static const char *script_action;
static s64 sc6(int nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f)
{
    (void)a; (void)c; (void)d; (void)e; (void)f;
    if (nr == SYS_clone) return 77;
    if (nr == SYS_wait4) {
        setups++;
        if (!order_run) order_run = ++order;
        clock_us += 12000000ULL;
        status_file[0] = 0;                  /* s2_rf_switch.sh clears its own message at the end */
        hook = setup_rc == 0;
        *(int *)(uintptr_t)b = setup_rc << 8;
        return 77;
    }
    return -1;
}
static int probe_hook_live(int *fd) { *fd = hook ? 3 : -1; return hook; }
static void close_sparrow2_bulk10(int fd) { (void)fd; }
static int s2_cmd(int fd, u32 cmd, u32 a, u32 b, u32 c, u32 d, struct odji_rsp *r, void *p, u32 n, u32 t)
{
    (void)fd; (void)b; (void)c; (void)d; (void)r; (void)p; (void)n; (void)t;
    if (cmd == CMD_SET_BW) tuned_bw = (int)a;
    return 0;
}
static int tune_rc, traced_tunes;            /* tune_rc -3: L1C stops in the tune (issues 14-16) */
static int g_start_trace;
static u32 g_first_tune, g_tune_prearm;
static u32 pa_prearm_on(u32 a) { (void)a; return 0u; }   /* exp_pa_prearm: off */
static char first_tunes[256];                /* g_first_tune of every tune, e.g. "1 1 2 3 " */
static void start_trace(int fd, const char *s) { (void)fd; (void)s; }
static int n3_tune_and_clock(int fd, u32 nf)
{
    (void)fd; tuned = (int)nf; traced_tunes += g_start_trace;
    if (strlen(first_tunes) < sizeof first_tunes - 16) sprintf(first_tunes + strlen(first_tunes), "%u ", g_first_tune);
    return tune_rc;
}
static void mset(void *p, int v, size_t n) { memset(p, v, n); }
static u32 mhz_to_nf(u32 mhz) { return mhz == 5806u ? 0x0a3cu : 0u; }
static const char *BAND_NAMES[] = { "A", "B", "E", "F", "R" };
static void write_analog_status(int l, s32 d, u32 f, u32 s) { (void)l; (void)d; (void)f; (void)s; }
static int quick_scan_raceband(int fd, u32 *b, u32 *c, u32 *f) { (void)fd; (void)b; (void)c; (void)f; return 0; }
static void pipe_drain(void) {}
static void bb_pause_worker(void) {}
static void bb_signal_epoch(int r) { (void)r; }
static void reapply_rf_gain(int fd) { (void)fd; }
static u32 ant_in_use(u32 a) { return a; }
#define PUBLISH_TUNED_CH() ((void)0)
static u32 g_rf_bw = 9u, g_dcfit = 9u, g_nf_override, g_ant_probe_idx, g_ant_probe_rem, g_psd_peak[4];
static u32 g_pipe_frames, g_bb_active, g_stream_err_site;
static s32 g_finetune_nf;
static u64 g_probe_gap_us;
static int g_rf_hooked, g_usb_2k_framing, g_spec_disabled, g_dual_fallback, g_dual_crashed, g_rf_gain_mode;
static int g_rf_gain_idx = 12, g_dvr_want, g_cv_inited;
static void pick_startup_bw(void) { g_rf_bw = 4u; order_bw = ++order; }
'''


def _receiver() -> str:
    """The daemon's own start, recovery and first-picture code around a loop of 50 ms steps."""
    run = _between(DAEMON, "#define PATH_GUARD_RESET ", "static int probe_hook_live(", keep_end=False)
    ensure = _between(DAEMON, "static int ensure_analog_rf(int *fdp)", "\n}\n")
    state = _between(DAEMON, "    u32 last_tuned_nf = 0u;", "    shm_share_start();", keep_end=False)
    state = re.sub(r"^ +(load_analog_conf|PUBLISH_TUNED_CH|write_analog_status|g_pipe_t_start).*\n", "", state, flags=re.M)
    state = re.sub(r"^    (u32|s32|int|u64) ", r"static \1 ", state, flags=re.M)
    set_mode = _between(DAEMON, "int was_analog = (cur_mode == 1);",
                        '} else if (starts_with(line, "set-mode digital"))', keep_end=False)
    shown = _between(DAEMON, "frames  = g_pipe_frames;", "hsync   = g_pipe_hsync;", keep_end=False).replace(
        "cur_dbm = g_pipe_dbm;", "")
    lost = _between(DAEMON, "if (g_stream_err_site == 5u) g_ant_probe_rem = 0u;", "last_recov_us = 0ULL;\n")
    recover = _between(DAEMON, "} else if (cur_mode == 1 && fd < 0) {", "            sleep_ms(50);\n")[2:]
    return RADIO + run + ensure + f'''
static int cur_mode, fd = -1, worker_ok = 1;
static u32 cur_freq = 5806u, cur_band = 4u, cur_ch = 5u, cur_ant = 5u;
static u64 t_start;
static struct odji_rsp rsp;
{state}
static void set_mode_analog(void)
{{
    int had_freq = 1;
    {set_mode}
}}
static void step(void)
{{
    if (cur_mode == 1 && fd >= 0) {{
        sleep_ms(70);
        if (streams) {{
            g_pipe_frames += 4u;
            dead_streak = 0u;
            site5_reclock = 0;
            {shown}
        }} else {{
            g_stream_err_site = 5u;
            {lost}
        }}
    }}
    {recover}
    }} else sleep_ms(50);
}}
static void run_s(int s) {{ for (u64 end = clock_us + s * 1000000ULL; clock_us < end; ) step(); }}
'''


def test_failed_first_setup_is_tried_again_with_the_chosen_settings(tmp_path: Path) -> None:
    """It used to fall back to mode 0 for good, so the renderer waited for a picture that never came."""
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    setup_rc = 1;
    set_mode_analog();
    /* recovery relies on all of these */
    printf("mode=%d fd=%d setups=%d bw=%u dcfit=%u nf=%x|%s", cur_mode, fd, setups, g_rf_bw, g_dcfit, last_tuned_nf, status_file);
    setup_rc = 0; streams = 1;
    run_s(20);
    printf("mode=%d setups=%d tuned=%x bw=%d frames=%d stops=%d tries=%u [%s]\n", cur_mode, setups, tuned, tuned_bw,
           frames > 0, stops, g_start_tries, status_file);
    return 0;
}''')
    first, second = out.splitlines()
    assert first == "mode=1 fd=-1 setups=1 bw=4 dcfit=1 nf=a3c|SETUP|0|Radio setup failed, trying again (2 of 3)|"
    assert second == "mode=1 setups=2 tuned=a3c bw=4 frames=1 stops=0 tries=0 []"


@pytest.mark.parametrize("radio", ["setup_rc = 1;", "setup_rc = 0; streams = 0;"], ids=["setup-fails", "never-streams"])
def test_gives_up_after_three_setups_without_a_picture(tmp_path: Path, radio: str) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    ''' + radio + r'''
    set_mode_analog();
    run_s(1500);
    printf("mode=%d fd=%d setups=%d stops=%d nf=%x %d|%s", cur_mode, fd, setups, stops, last_tuned_nf,
           !!strstr(errors, "ERROR: no picture after 3 radio setups"), status_file);
    /* the next start has three of its own */
    setup_rc = 0; streams = 1; hook = 0;
    set_mode_analog();
    run_s(5);
    printf("mode=%d setups=%d frames=%d stops=%d [%s]\n", cur_mode, setups, frames > 0, stops, status_file);
    return 0;
}''')
    first, second = out.splitlines()
    assert first == "mode=0 fd=-1 setups=3 stops=1 nf=0 1|ERROR|0|Radio did not start after 3 tries - returning to O4|"
    assert second == "mode=1 setups=4 frames=1 stops=1 []"


def test_the_limit_ends_with_the_first_picture(tmp_path: Path) -> None:
    """In flight the receiver must never give up: it tries for as long as the session lives."""
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    streams = 1;
    set_mode_analog();
    run_s(2);
    printf("%d ", frames > 0);
    streams = 0; hook = 0; setup_rc = 1; fd = -1;
    run_s(600);
    printf("%d %d %d [%s] ", cur_mode, setups > 10, stops, status_file);
    setup_rc = 0; streams = 1;
    run_s(30);
    printf("%d %d\n", cur_mode, fd);
    return 0;
}''')
    assert out == "1 1 1 0 [] 1 3\n"


def test_a_tune_during_the_start_does_not_restart_the_count(tmp_path: Path) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    setup_rc = 1;
    set_mode_analog();
    set_mode_analog();                     /* the PC changes the channel meanwhile */
    printf("%d %d ", cur_mode, setups);
    run_s(600);
    printf("%d %d %d\n", cur_mode, setups, stops);
    return 0;
}''')
    assert out == "1 2 0 3 1\n"


def test_a_bound_ui_is_never_reset_under_and_is_not_a_failed_try(tmp_path: Path) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    bound = 1; streams = 1;
    set_mode_analog();
    run_s(20);
    printf("%d %d %u %d ", cur_mode, setups, g_start_tries, stops);
    bound = 0;                             /* the launcher has taken the UI down */
    run_s(20);
    printf("%d %d %d\n", cur_mode, setups, frames > 0);
    return 0;
}''')
    assert out == "1 0 0 0 1 1 1\n"


def test_bandwidth_is_picked_after_the_hook_was_asked(tmp_path: Path) -> None:
    """pick_startup_bw reads the capabilities that the first probe or setup brings."""
    out = _run(tmp_path, _receiver() + r'''
int main(void) { set_mode_analog(); printf("%d %d\n", order_run, order_bw); return 0; }''')
    assert out == "1 2\n"


# ---- the wait screen (n3_analog_disp.c) ----

def _wait_code() -> str:
    return r'''
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static size_t read_tail(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return n;
}
static int kill_errno, killed;
static int fake_kill(int pid, int sig) { killed = pid * 10 + sig; errno = kill_errno; return kill_errno ? -1 : 0; }
#define kill fake_kill
static void put(const char *path, const char *text) { FILE *f = fopen(path, "wb"); fputs(text, f); fclose(f); }
''' + _between(DISP, "static int wait_status(", "\n}\n") + _between(
        DISP, "static int wait_menu_outdated(", "\n}\n") + _between(DISP, "static int wait_daemon_gone(", "\n}\n")


def test_wait_screen_reads_the_setup_messages(tmp_path: Path) -> None:
    out = _run(tmp_path, _wait_code() + r'''
static void show(const char *text) { char s[96] = "?"; put("p", text); int bad = wait_status("p", s, sizeof s); printf("%d:%s\n", bad, s); }
int main(void)
{
    char s[96] = "?";
    printf("%d:%s\n", wait_status("missing", s, sizeof s), s);
    show("");
    show("  \r\n");
    show("SETUP|40|SETTING UP ANALOG RF...|STAGING VOLATILE FIRMWARE (NATIVE)\n");
    show("SETUP|0|Radio setup failed, trying again (2 of 3)|\n");
    show("ERROR|0|Radio did not start after 3 tries - returning to O4|\n");
    show("ERROR|0|ANALOG RF SETUP FAILED|AUTO-REVERTING TO STOCK DIGITAL RF...\n");
    show("DONE|100|ANALOG SOURCE READY|VOLATILE RAM ONLY - REBOOT RESTORES STOCK\n");
    show("Waiting for the radio  \r\n");
    return 0;
}''')
    assert out.splitlines() == [
        "0:", "0:", "0:",
        "0:STAGING VOLATILE FIRMWARE (NATIVE) (40 %)",
        "0:Radio setup failed, trying again (2 of 3)",
        "1:Radio did not start after 3 tries - returning to O4",
        "1:ANALOG RF SETUP FAILED",
        "0:",
        "0:Waiting for the radio",
    ]


def test_receiver_script_and_wait_screen_use_one_file() -> None:
    """They share only its path and format: STATE|PCT|LINE1|LINE2, as s2_rf_switch.sh writes it."""
    assert "printf '%s|%s|%s|%s\\n' \"$1\" \"$2\" \"$3\" \"$4\"" in _read("s2_rf_switch.sh")
    for src, macro in ((DAEMON, "PATH_RF_STATUS"), (DISP, "RF_POPUP_PATH")):
        assert re.search(rf'^#define {macro}\s+(ODJI_DIR "|"/data/local/tmp/odji)/rf-popup\.txt"', src, re.M)


def test_only_a_missing_process_counts_as_a_dead_receiver(tmp_path: Path) -> None:
    """After a power-on the receiver runs in another SELinux domain, so kill() is refused while it lives."""
    out = _run(tmp_path, _wait_code() + r'''
static int gone(int err) { kill_errno = err; return wait_daemon_gone("pid"); }
int main(void)
{
    put("pid", "1234\n");
    printf("%d%d%d%d ", gone(0), gone(EPERM), gone(EACCES), gone(ESRCH));
    printf("%d|", killed);
    killed = 0;
    printf("%d", wait_daemon_gone("missing"));
    put("pid", "\n"); printf("%d", gone(ESRCH));
    put("pid", "0\n"); printf("%d", gone(ESRCH));
    put("pid", "-1\n"); printf("%d", gone(ESRCH));
    printf(" %d\n", killed);               /* no pid: nothing may be signalled, least of all a group */
    return 0;
}''')
    assert out == "0001 12340|0000 0\n"


def test_stamps_must_both_exist_to_differ(tmp_path: Path) -> None:
    out = _run(tmp_path, _wait_code() + r'''
int main(void)
{
    put("a", "format=1\nset=aa\n"); put("b", "format=1\nset=aa\n"); put("c", "format=1\nset=bb\n"); put("e", "");
    printf("%d%d%d%d%d\n", wait_menu_outdated("a", "b"), wait_menu_outdated("a", "c"), wait_menu_outdated("missing", "c"),
           wait_menu_outdated("a", "missing"), wait_menu_outdated("e", "c"));
    return 0;
}''')
    assert out == "01000\n"


def test_wait_loop_shows_the_reason_and_ends() -> None:
    loop = _between(DISP, "/* Live SHM mode */", "sdr_shm3_t *shm = link.shm;")
    assert "wait_menu_outdated(VENDOR_STAMP_PATH, DATA_STAMP_PATH)" in loop
    assert '"Menu files out of date - run Update in PC app"' in loop
    assert '#define VENDOR_STAMP_PATH "/vendor/odji_analog.stamp"' in DISP
    assert '#define DATA_STAMP_PATH "/data/dji/common/analog.stamp"' in DISP
    # A dead receiver counts only after the grace period and without a picture.
    dead = loop[loop.index("WAIT_DAEMON_GRACE_US"):loop.index('"Receiver stopped - returning to O4"')]
    assert "wait_daemon_gone(DAEMON_PID_PATH)" in dead and "access(shm_path, F_OK)" in dead
    grace = re.search(r"#define WAIT_DAEMON_GRACE_US (\d+)ULL", DISP)
    assert grace and 2_000_000 <= int(grace[1]) <= 3_000_000
    # disp_stop sets g_stop, and next_surface() leaves at once then: clear it first, unless it was a signal.
    assert loop.index("!g_signal") < loop.index("g_stop = 0;") < loop.index("next_surface(") < loop.index("WAIT_LAST_WORD_US")
    assert "g_signal = 1;" in _between(DISP, "static void on_sig(int sig)", "\n}\n")
    # The stop request of the launcher or the PC has no error message: no delay.
    assert re.search(r"access\(PATH_DISP_STOP, F_OK\) == 0 && wait_status\(", loop)


def test_a_radio_that_stops_in_every_first_tune_is_reset_and_given_up(tmp_path: Path) -> None:
    """Issues 14-16: L1C stopped during the first tune after each setup. The receiver re-armed
    in place, said "auto-recovered", and only reset after a second failure. Now every stop
    leads straight to the next setup, and the start ends after three."""
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    hook = 1; tune_rc = -3;
    set_mode_analog();
    u64 t0 = clock_us;
    while (cur_mode == 1 && clock_us - t0 < 600000000ULL) step();
    printf("mode=%d setups=%d traced=%d tuned=%d recovered=%d stopped=%d first=%s/%u s=%llu|%s\n", cur_mode, setups,
           traced_tunes, tuned != 0, !!strstr(said, "auto-recovered"),
           !!strstr(said, "L1C stopped in the first tune"), first_tunes, g_first_tune,
           (clock_us - t0) / 1000000ULL, status_file);
    return 0;
}''')
    m = re.fullmatch(r"mode=0 setups=3 traced=4 tuned=1 recovered=0 stopped=1 first=1 1 2 3 /0 s=(\d+)\|ERROR\|0\|Radio did not start after 3 tries - returning to O4\|\s*", out)
    assert m, out
    assert int(m[1]) < 60          # three setups of 12 s each, no in-place rounds in between
    # "first=1 1 2 3": the radio answered at once (no setup: 1), then setups 1-3, each its own
    # first tune, so each waits for its own window of DJI's schedule (first_tune_wait_ms).


def test_only_the_first_tune_after_a_setup_waits_for_djis_schedule(tmp_path: Path) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    streams = 1;
    set_mode_analog();                       /* setup 1, then its first tune */
    run_s(2);
    printf("setups=%d first=%s/%u\n", setups, first_tunes, g_first_tune);
    return 0;
}''')
    assert out == "setups=1 first=1 /0\n"


def test_one_stop_then_a_good_setup_brings_the_picture(tmp_path: Path) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    hook = 1; tune_rc = -3; streams = 1;
    set_mode_analog();
    tune_rc = 0;
    run_s(30);
    printf("mode=%d fd=%d setups=%d frames=%d recovered=%d\n", cur_mode, fd, setups, frames > 0,
           !!strstr(said, "Analog RF auto-recovered!"));
    return 0;
}''')
    assert out == "mode=1 fd=3 setups=1 frames=1 recovered=1\n"


def test_an_unconfirmed_tune_is_not_called_recovered(tmp_path: Path) -> None:
    out = _run(tmp_path, _receiver() + r'''
int main(void)
{
    hook = 1; tune_rc = -3; streams = 1;
    set_mode_analog();
    tune_rc = -2;
    run_s(30);
    printf("mode=%d setups=%d recovered=%d unconfirmed=%d\n", cur_mode, setups,
           !!strstr(said, "auto-recovered"), !!strstr(said, "channel switch not confirmed"));
    return 0;
}''')
    assert out == "mode=1 setups=1 recovered=0 unconfirmed=1\n"
