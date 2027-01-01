# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 1B / Phase 2: the Phase 1A decoder options reach the receiver, the timing fields exist, and the
defaults are the ones the live A/B bench promoted (ANALOG_RESEARCH.md section 36): ADAPTIVE deinterlacing, L2
epoch pipelining, Streak filter and Mono comb on, the four picture levels neutral. The rejected L3 (8 KiB reads)
and L4 (6 / 8 strips) options are gone. Offline checks only."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _source(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8")


def _function(src: str, name: str) -> str:
    start = re.search(rf"^(?:static )?[\w ]+\**\b{name}\([^;{{]*\)\s*\{{", src, re.M)
    assert start, name
    return src[start.start():src.index("\n}", start.start()) + 2]


DAEMON = _source("s2_sdr_daemon_n3.c")
DISP = _source("n3_analog_disp.c")
MENU = _source("n3_menu.h")


# ---------------------------------------------------------------- receiver (s2_sdr_daemon_n3.c)

def test_decoder_config_carries_the_tuning_fields_with_the_magic() -> None:
    cfg = _function(DAEMON, "demod_ensure_config")
    assert "c.ext_magic  = CVBS_CFG_EXT_MAGIC;" in cfg
    for field, source in (("despike", "g_despike"), ("mono_comb", "g_mono_comb"), ("contrast", "g_contrast"),
                          ("brightness", "g_brightness"), ("gamma", "g_gamma"), ("sharpness", "g_sharpness")):
        assert re.search(rf"c\.{field}\s*= .*{source}", cfg), field
    # L4 was rejected on the bench (W3/W4): the decoder's default 4-strip grid (NTSC: 6), 8 strips only with the
    # exp_strips8 bench file since the parfor row-threshold fix (ANALOG_RESEARCH §40.2, tests/test_parfor_plan.py)
    assert re.search(r"c\.n_strips\s*= g_strips8 \|\| \(g_rows_ahead && fast\) \? CVBS_STRIPS_MAX : fast \? CVBS_STRIPS_LOW : CVBS_STRIPS;", cfg)
    # The magic and the fields are set before either decoder call reads c.
    assert cfg.index("c.ext_magic") < cfg.index("cvbs_init(g_cv, &c)") < cfg.index("cvbs_config(g_cv, &c)")


def test_promoted_defaults() -> None:
    """The live A/B bench winners are on; the picture levels stay neutral."""
    for name, value in (("g_despike", "1"), ("g_mono_comb", "1"), ("g_contrast", "0"), ("g_brightness", "0"),
                        ("g_gamma", "0"), ("g_sharpness", "0"), ("g_pipe_epoch", "1")):
        assert re.search(rf"^static int {name}\s*= {value};", DAEMON, re.M), name
    assert re.search(r"^static volatile int g_deinterlace = 3;", DAEMON, re.M)   # ADAPTIVE, not WEAVE (2)


def test_receiver_and_menu_filter_defaults_agree() -> None:
    """The renderer sends only what differs from the receiver's defaults, so the two must match."""
    for menu, daemon in (("MENU_DESPIKE_DEFAULT", "g_despike"), ("MENU_MONO_COMB_DEFAULT", "g_mono_comb")):
        m = re.search(rf"^#define {menu} (\d+)$", MENU, re.M)
        d = re.search(rf"^static int {daemon}\s*= (\d+);", DAEMON, re.M)
        assert m and d and m[1] == d[1] == "1", menu


@pytest.mark.parametrize("gone", ["g_read_8k", "set-read-8k", "n3_read_8k", "PATH_READ_8K", " l3=",
                                  "g_n_strips", "set-strips", "strips_arg", " strips=",
                                  "n3_pipe_epoch", "PATH_PIPE_EPOCH "])
def test_rejected_bench_options_are_removed(gone: str) -> None:
    """L3 (8 KiB reads) and L4 (6 / 8 strips) lost the bench; L2's opt-in flag became the opt-out no_pipe_epoch."""
    assert gone not in DAEMON, gone


COMMANDS = {
    "set-despike ": "g_despike", "set-mono-comb ": "g_mono_comb", "set-contrast ": "g_contrast",
    "set-brightness ": "g_brightness", "set-gamma ": "g_gamma", "set-sharpness ": "g_sharpness",
    "set-pipe-epoch ": "g_pipe_epoch",
}


@pytest.mark.parametrize("prefix", sorted(COMMANDS))
def test_analog_cmd_parses_each_new_command(prefix: str) -> None:
    """Each handler reads its number just after its own prefix, into its own variable."""
    m = re.search(rf'starts_with\(line, "{re.escape(prefix)}"\)\) \{{\s*{COMMANDS[prefix]} = (.*?);', DAEMON, re.S)
    assert m, prefix
    offset = re.search(r"parse_dec\(line \+ (\d+)\)", m[1])
    assert offset and int(offset[1]) == len(prefix), (prefix, m[1])
    assert DAEMON.count(f'"{prefix}"') == 1, prefix
    # next to the decoder commands that already existed
    assert DAEMON.index('"set-auto-level "') < DAEMON.index(f'"{prefix}"') < DAEMON.index('"set-bw "')


def test_tuning_commands_are_clamped_to_the_decoder_ranges() -> None:
    for prefix in ("set-contrast ", "set-brightness ", "set-gamma "):
        assert re.search(rf'"{prefix}"\)\) \{{\s*\w+ = clamp_int\(parse_dec\(line \+ \d+\), -CVBS_ADJ_MAX, CVBS_ADJ_MAX\);',
                         DAEMON), prefix
    assert re.search(r'"set-sharpness "\)\) \{\s*g_sharpness = clamp_int\(parse_dec\(line \+ 14\), 0, CVBS_SHARP_MAX\);',
                     DAEMON)


def test_pipe_epoch_opt_out_file_is_read_at_start() -> None:
    """Like no_dcfit / no_gain_v2: on unless ODJI_DIR/no_pipe_epoch exists."""
    assert '#define PATH_NO_PIPE_EPOCH ODJI_DIR "/no_pipe_epoch"' in DAEMON
    main = _function(DAEMON, "c_main")
    assert "g_pipe_epoch = path_exists(PATH_NO_PIPE_EPOCH) ? 0 : 1;" in main
    assert main.count("g_pipe_epoch = path_exists(") == 1
    # before the radio is opened, so the first stream read already has it
    assert main.index("path_exists(PATH_NO_PIPE_EPOCH)") < main.index("probe_hook_live(&fd)")


def _sync_path() -> str:
    read = _function(DAEMON, "bulk_read_stream_to_ring")
    return read[read.index("Fallback for non-2048 B USB framing"):]


def test_sync_path_always_reads_16k() -> None:
    sync = _sync_path()
    assert "static u8 s_fb_chunk[16384u]" in sync
    assert "const u32 fb_max = (u32)sizeof(s_fb_chunk);" in sync
    assert "8192u" not in sync
    assert "u32 chunk = rem > fb_max ? fb_max : rem;" in sync
    assert "bulk_xfer(fd, EP_IN, s_fb_chunk, chunk, timeout_ms)" in sync


def test_l2_pipelines_the_sync_path_and_falls_back() -> None:
    sync = _sync_path()
    assert "const int pipe = g_pipe_epoch && next;" in sync
    # queued before the epoch's last read, through the existing machinery (one request at most: spec_submit)
    assert sync.index("if (pipe && rem <= fb_max) spec_submit(fd, next);") < sync.index("bulk_xfer(fd, EP_IN, s_fb_chunk")
    assert "if (!next || g_spec_disabled || g_spec_pending || g_spec_urb_live) return;" in _function(DAEMON, "spec_submit")
    # both failed-read exits turn pipelining off; a fresh link turns it back on
    assert sync.count("if (pipe) pipe_epoch_fallback(); return -1;") == 2
    fallback = _function(DAEMON, "pipe_epoch_fallback")
    assert "g_spec_disabled = 1;" in fallback
    assert "g_spec_disabled = 0; /* fresh link: pipelining may work again */" in DAEMON
    # the 2 KiB (Goggles 3) path is as before
    read = _function(DAEMON, "bulk_read_stream_to_ring")
    assert read.count("spec_submit(fd, next)") == 3


PERF_FIELDS = ["mode", "fp16", "std", "il", "clr", "di", "ant", "fps", "dec_us", "steps", "par", "par3", "bal", "ren_us",
               "di_us",
               "arr2buf_us", "q_us", "late", "conc%", "err", "clk", "burst%", "L", "reacq", "slips", "holes", "ovr",
               "dup", "txw", "m7lag_us", "pf", "cp", "dcfit", "bw5v2", "usb_ms", "rtdrop", "rtd", "cpu%", "freezes", "freeze_max_ms",
               "restarts", "poll_ms", "majflt", "l2", "iqdrop", "iqpk_kb", "gi", "pk", "fix",
               "iqdc", "iqdcst", "iqdcfit"]   # bw5v2 only with the opt-in 20 MHz rules, iqdc* not with no_iq_dc at 10 MHz


def test_perf_line_keeps_its_fields_and_adds_di_us() -> None:
    worker = _function(DAEMON, "demod_worker_main")
    line = worker[worker.index('buf_str(pp, "[perf] mode=V10 vm="'):worker.index("log_write(1, pb,")]
    keys = re.findall(r'buf_str\(pp, "(?:\[perf\] )?\s*([\w%]+)=', line)
    assert keys == PERF_FIELDS
    assert "g_di_us_acc / p_fields" in line
    assert "g_di_us_acc = 0ULL;" in worker[worker.index("log_write(1, pb,"):]


def test_fix_off_restarts_the_gain_when_its_rules_change() -> None:
    """The old gain rules accept every level the new ones rest at: without a restart set-fix-off 16 shows nothing."""
    handler = DAEMON[DAEMON.index('starts_with(line, "set-fix-off ")'):DAEMON.index('starts_with(line, "set-contrast ")')]
    guard = ("if (((fix_was ^ g_fix_off) & FIX_OFF_GAIN) && g_rf_gain_mode == 0 && cur_mode == 1 && fd >= 0) {")
    assert handler.index("const u32 fix_was = g_fix_off;") < handler.index("g_fix_off = (u32)clamp_int(") < handler.index(guard)
    body = handler[handler.index(guard):]
    assert body.index("apply_rf_gain_idx(fd, FIX_OFF_GAIN_START);") < body.index("n3_agc_reset_streaks(&g_agc);")


def test_di_us_times_every_native_render() -> None:
    timed = _function(DAEMON, "render_native_timed")
    slice_ = _function(DAEMON, "native_slice")
    assert "cvbs_render_native_rows(g_cv, j->dst, (int)SHM3_MAX_W, j->r0 + i0, j->r0 + i1);" in slice_
    # NTSC: over the decode threads; otherwise all rows here, in one call. Timed either way.
    assert "if (g_di_par && r1 > r0) parfor_dispatch(r1 - r0, native_slice, &j);" in timed
    assert timed.index("else                     native_slice(0, r1 - r0, 0, &j);") < timed.index("g_di_us_acc +=")
    assert DAEMON.count("cvbs_render_native_rows(") == 1            # only there
    assert DAEMON.count("render_native_timed(") == 4                # its definition and the three callers
    assert "render_native_timed(" in _function(DAEMON, "video_stage_rows")
    assert "render_native_timed(" in _function(DAEMON, "video_tail_rows")
    assert "render_native_timed(" in _function(DAEMON, "render_live_video_band")


# ---------------------------------------------------------------- renderer (n3_analog_disp.c)

def test_renderer_never_includes_receiver_code() -> None:
    includes = re.findall(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', DISP, re.M)
    assert not [i for i in includes if "cvbs" in i or i.startswith(("sdr/", "s2_"))]
    assert "CVBS_CFG_EXT_MAGIC" not in DISP and "cvbs_cfg_t" not in DISP


def test_shm3_line_keeps_its_fields_and_adds_the_timing() -> None:
    fmt = DISP[DISP.index('"shm3: frames=%u'):]
    fmt = fmt[:fmt.index("\\n\"")]
    keys = re.findall(r"([\w]+)=", fmt)
    assert keys == ["frames", "fps", "freq", "rssi", "hsync", "mode", "blit_us", "fmt", "scale_us", "work_us",
                    "blit_max_us", "work_max_us", "inflight", "recyc_us", "recyc_n", "recyc_min_us", "lat_us",
                    "restage"]
    assert "lat_us=%u/%u" in fmt  # p50/p95 of push - slot ts_us over the 2 s window
    assert "restage=%u%s%s" in fmt  # frames scaled from row 0 at commit; then the two opt-in experiment strings


def test_latency_is_field_arrival_to_push() -> None:
    """lat_us= measures from when the field's last samples arrived at the receiver to the VIDEO0 push."""
    commit = _function(DAEMON, "shm3_commit")
    assert "n3_lat_capture_us(cap_us, now_us())" in commit
    assert commit.index("n3_lat_capture_us(") < commit.index("sl->ts_us = t;") < commit.index("g_shm->frame_ts_us  = t;")
    worker = _function(DAEMON, "demod_worker_main")
    # the arrival is looked up before the commit and handed to it; arr2buf_us keeps the same origin
    arr = worker.index("const u64 arr = (!late && step_need) ? bb_arrival_us(step_need) : 0ULL;")
    assert arr < worker.index("++g_shm_seq_counter, 1, NULL, 0u, arr);") < worker.index("p_arr_us += r1 - arr;")
    assert "shm3_commit(slot, 1u, freq_mhz, sig_db, ant_sel, hsync_score, sflags, hud_meta, cap_us);" in DAEMON
    assert "shm3_commit(slot, mode, freq_mhz, sig_db, ant_sel, hsync_score, 0u, 0u, 0ULL);" in DAEMON  # UI screens
    main = _function(DISP, "main")
    assert main.index("const uint64_t sts = sl->ts_us;") < main.index("rc = disp_push(disp_inst, plane, desc[slot]);")
    assert main.index("rc = disp_push(disp_inst, plane, desc[slot]);") < main.index("n3_lat_add(&g_lat, sts, now_us());")
    assert main.index("n3_lat_add(&g_lat, sts, now_us());") < main.index("n3_lat_report(&g_lat, &lat50, &lat95);")


def test_exp_disp_latest_is_opt_in_and_leaves_the_default_untouched() -> None:
    """The bounded VOP queue runs only with /data/local/tmp/odji/exp_disp_latest; without it nothing changes."""
    policy = _source("n3_disp_policy.h")
    assert '#define N3_DP_FLAG_PATH        "/data/local/tmp/odji/exp_disp_latest"' in policy
    assert "if (!present) return c;" in _function(policy, "n3_dp_parse")          # no file: cap 0
    assert _function(policy, "n3_dp_decide").index("if (c.cap == 0u) return N3_DP_PUSH;") < \
        _function(policy, "n3_dp_decide").index("N3_DP_DROP")
    read = _function(DISP, "exp_disp_latest_read")
    assert "if (fd < 0) return n3_dp_parse(0, NULL, 0);" in read
    main = _function(DISP, "main")
    gate = main.index("if (g_dl.cap) {")
    push = main.index("rc = disp_push(disp_inst, plane, desc[slot]);")
    assert main.index("exp_disp_latest_update();") < gate < push
    block = main[gate:push]
    # a dropped frame was never pushed: its surface takes the next field, and drops never run twice in a row
    assert "pending_slot = slot;" in block and "g_dl_consec++;" in block and "continue;" in block
    assert "n3_dp_decide(g_dl, depth, newer, now_us() - w0, g_dl_consec)" in block
    # drop_late= etc. only reach the shm3: line through the %s filled when the experiment is on
    report = main[main.index("char dl[96] = \"\";"):main.index('"shm3: frames=%u')]
    assert report.index("if (g_dl.cap)") < report.index("drop_late=%u")


def test_push_and_recycle_are_counted() -> None:
    recycle = _function(DISP, "recycle_frame")
    assert "__atomic_exchange_n(&push_us[i], 0," in recycle and "__atomic_fetch_add(&recyc_n, 1u," in recycle
    # recyc_min_us: a lock-free minimum (DJI's callback thread), taken and reset by the 2 s report
    assert recycle.index("__atomic_fetch_add(&recyc_n, 1u,") < recycle.index("__atomic_compare_exchange_n(&recyc_min_us,")
    assert "__atomic_exchange_n(&recyc_min_us, UINT64_MAX, __ATOMIC_RELAXED);" in _function(DISP, "main")
    push = _function(DISP, "disp_push_counted")
    assert push.index("__atomic_store_n(&push_us[i], now_us()") < push.index("real_disp_push(inst, plane, fb)")
    assert "return rc;" in push
    main = _function(DISP, "main")
    assert main.index("!disp_push)") < main.index("real_disp_push = disp_push;") < main.index("disp_push = disp_push_counted;")
    assert main.index("disp_push = disp_push_counted;") < main.index("reg_cb(disp_inst, plane, (void *)recycle_frame")


def test_new_settings_defaults_and_conf_version_stays() -> None:
    assert "#define ANALOG_CONF_VERSION 4" in (ROOT / "n3_conf.h").read_text(encoding="utf-8")
    init = _function(DISP, "input_init")
    assert "ic->brightness = ic->contrast = ic->gamma = 0;" in init and "ic->sharpness = 0;" in init
    assert "ic->despike = MENU_DESPIKE_DEFAULT;" in init and "ic->mono_comb = MENU_MONO_COMB_DEFAULT;" in init
    assert "send_receiver_settings(ic);" in _function(DISP, "load_and_apply_analog_conf")
    assert "send_picture_tuning(ic);" in _function(DISP, "send_receiver_settings")
    tuning = _function(DISP, "send_picture_tuning")
    assert "if (ic->despike != MENU_DESPIKE_DEFAULT)" in tuning
    assert "if (ic->mono_comb != MENU_MONO_COMB_DEFAULT)" in tuning


# A host build of the renderer's own conf code (copied out of n3_analog_disp.c, unchanged), with doubles for
# what it calls. n3_analog_disp.c itself needs the goggles' libraries.
HARNESS = r"""
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
/* Failures save_analog_conf must survive (issue #27): a write error, a failed close, a failed rename. */
static int fail_write, fail_close, fail_rename;
static int test_ferror(FILE *f) { return fail_write || (ferror)(f); }
static int test_fclose(FILE *f) { int r = (fclose)(f); return fail_close ? EOF : r; }
static int test_rename(const char *from, const char *to)
{
    if (fail_rename) return -1;
#ifdef _WIN32
    remove(to);
#endif
    return (rename)(from, to);
}
#define ferror(f) test_ferror(f)
#define fclose(f) test_fclose(f)
#define rename(a, b) test_rename(a, b)
#ifdef _WIN32
#include <fcntl.h>
#define O_NOFOLLOW 0
#define O_CLOEXEC _O_BINARY
#endif
#include "n3_conf.h"
#define ANALOG_CONF_PATH "analog.conf"
#define CHOICE_CONF_PATH "choice.conf"
@DEFINES@
enum { ANT_MODES = 5, ANT_DUAL = 3, ANT_QUAD = 4 };
static const char k_band_names[5] = { 'R', 'F', 'E', 'B', 'A' };
static const char *k_ant_names[ANT_MODES] = { "AUTO", "ANT2", "ANT3", "DUAL", "QUAD" };
static const char *k_ant_cmds[ANT_MODES] = { "set-antenna auto\n", "set-antenna ant2\n", "set-antenna ant3\n",
                                             "set-antenna dual\n", "set-antenna quad\n" };
typedef struct {
    int band_idx, ch_idx, std_mode, fast_bw, auto_level, ant_mode, vsign_pos, aspect_16_9, show_osd;
    int saturation, brightness, contrast, gamma, sharpness, despike, mono_comb;
    int chroma_smooth, weak_adapt, boot_analog, rf_bw;
    const char *cmd_path;
} input_ctl_t;
static char sent[4096];
static void send_analog_cmd(const char *path, const char *line)
{
    (void)path;
    strncat(sent, line, sizeof sent - strlen(sent) - 1);
}
@FUNCTIONS@
static int failures;
#define CHECK(x) do { if (!(x)) { failures++; printf("line %d: %s\n", __LINE__, #x); } } while (0)
static input_ctl_t fresh(void)
{
    input_ctl_t ic = { .ch_idx = 0, .ant_mode = ANT_DUAL, .vsign_pos = 1, .aspect_16_9 = CONF_ASPECT169_DEFAULT,
                       .auto_level = MENU_AUTO_LEVEL_DEFAULT, .saturation = 100, .despike = MENU_DESPIKE_DEFAULT, .mono_comb = MENU_MONO_COMB_DEFAULT,
                       .chroma_smooth = MENU_CHROMA_SMOOTH_DEFAULT, .weak_adapt = MENU_WEAK_ADAPT_DEFAULT,
                       .rf_bw = MENU_RF_BW_DEFAULT, .cmd_path = "analog.cmd" };
    sent[0] = 0;
    return ic;
}
/* Every setting; the bytes between the last one and the pointer are not set. */
static int same(const input_ctl_t *a, const input_ctl_t *b)
{
    return !memcmp(a, b, offsetof(input_ctl_t, rf_bw) + sizeof a->rf_bw);
}
static void put(const char *text)
{
    remove(ANALOG_CONF_PATH);
    if (!text) return;
    FILE *f = fopen(ANALOG_CONF_PATH, "w");
    fputs(text, f);
    fclose(f);
}
/* The defaults: levels neutral, all four filters on. */
static int neutral(const input_ctl_t *ic)
{
    return !ic->brightness && !ic->contrast && !ic->gamma && !ic->sharpness && ic->despike == 1 &&
           ic->mono_comb == 1 && ic->chroma_smooth == 1 && ic->weak_adapt == 1;
}
static int sent_tuning(void)
{
    static const char *const cmds[] = { "set-brightness", "set-contrast", "set-gamma", "set-sharpness",
                                        "set-despike", "set-mono-comb", "set-weak-adapt",
                                        "set-bw" };
    for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++) if (strstr(sent, cmds[i])) return 1;
    return 0;
}
int main(void)
{
    /* What v0.5.0, v0.6.0, v0.6.1, v0.6.2 and v0.6.3 wrote, every setting off its default then, and a file without a version:
     * all of it is dropped, with the channel, and this version's defaults are sent. Then the same from the file left behind. */
    input_ctl_t ic, defaults = fresh();
    char want[sizeof sent];
    put(NULL);
    load_and_apply_analog_conf(&defaults, 0, 0);
    strcpy(want, sent);
    CHECK(neutral(&defaults) && !sent_tuning() && defaults.auto_level == 1 && defaults.aspect_16_9 == 0 && defaults.rf_bw == 5);
    CHECK(defaults.saturation == 100 && defaults.show_osd == fresh().show_osd && defaults.std_mode == 0 && defaults.fast_bw == 0);
    CHECK(!strcmp(want, "renderer-yuv 1\nset-standard 0\nset-vmode quality\nset-preset 1\nset-auto-level 1\nset-antenna dual\n"
                        "set-ntsc-vflip 1\nset-aspect 4:3\nset-sat 100\nset-chroma-smooth 1\n"));
    static const char *const versions[] = { "", "conf_v=1\n", "conf_v=2\n", "conf_v=3\n" };
    static const char *const extra[] = { "", "chroma_smooth=0\nweak_adapt=0\nrf_bw=4\n", "chroma_smooth=1\nweak_adapt=1\nrf_bw=5\nlow_latency=1\n" };
    for (unsigned i = 0; i < 12; i++) {
        char conf[512];
        snprintf(conf, sizeof conf, "%sband=F\nch=4\nstd=2\nfast_bw=1\npreset=0\nauto_level=0\nvsign=0\naspect169=1\nosd=0\nsaturation=60\n"
                 "dvr_mode=2\nbrightness=5\ncontrast=-10\ngamma=15\nsharpness=2\ndespike=0\nmono_comb=0\n%s", versions[i % 4], extra[i / 4]);
        put(conf);
        FILE *f = fopen(CHOICE_CONF_PATH, "w");
        fputs("1 3\n", f);
        fclose(f);
        for (int again = 0; again < 2; again++) {
            ic = fresh();
            load_and_apply_analog_conf(&ic, 0, 0);
            CHECK(same(&ic, &defaults) && !strcmp(sent, want));
            CHECK(access(CHOICE_CONF_PATH, F_OK) != 0);
        }
    }
    /* The new file can't be written (a full /data): the defaults all the same, and the next start tries again. */
    put("conf_v=3\nband=F\nch=4\nbrightness=5\nrf_bw=4\n");
    fail_rename = 1;
    ic = fresh();
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(same(&ic, &defaults) && !strcmp(sent, want));
    fail_rename = 0;
    ic = fresh();
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(same(&ic, &defaults) && conf_get_int(ANALOG_CONF_PATH, "conf_v", 0) == 4);
    /* A channel given at the start stays through a reset. */
    ic = fresh();
    ic.band_idx = 4; ic.ch_idx = 0;
    put("conf_v=3\nband=F\nch=4\n");
    load_and_apply_analog_conf(&ic, 1, 1);
    CHECK(ic.band_idx == 4 && ic.ch_idx == 0);
    /* What is saved from now on stays, all of it, over any number of starts. */
    ic = defaults;
    ic.band_idx = 1; ic.ch_idx = 3; ic.std_mode = 2; ic.fast_bw = 1; ic.auto_level = 0; ic.vsign_pos = 0; ic.aspect_16_9 = 1;
    ic.show_osd = !ic.show_osd; ic.saturation = 60; ic.brightness = 5; ic.contrast = -10; ic.gamma = 15; ic.sharpness = 2;
    ic.despike = ic.mono_comb = ic.chroma_smooth = ic.weak_adapt = 0; ic.rf_bw = 4;
    save_analog_conf(&ic);
    for (int again = 0; again < 3; again++) {
        input_ctl_t kept = fresh();
        load_and_apply_analog_conf(&kept, 0, 0);
        CHECK(same(&kept, &ic));
        CHECK(strstr(sent, "set-auto-level 0\n") && strstr(sent, "set-aspect 16:9\n") && !strstr(sent, "set-chroma-smooth"));
        save_analog_conf(&kept);
    }
    /* A saved QUALITY (the older decoder: 36 fps, lat_us ~40 ms) is never restored at start. */
    ic = fresh();
    put("conf_v=4\npreset=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(strstr(sent, "set-preset 1\n") && !strstr(sent, "set-preset 0"));
    /* Saved choices are loaded and sent; a saved filter off is a choice too. */
    ic = fresh();
    put("conf_v=4\nbrightness=5\ncontrast=-10\ngamma=20\nsharpness=2\ndespike=0\nmono_comb=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.brightness == 5 && ic.contrast == -10 && ic.gamma == 20 && ic.sharpness == 2);
    CHECK(ic.despike == 0 && ic.mono_comb == 0);
    CHECK(strstr(sent, "set-brightness 5\nset-contrast -10\nset-gamma 20\nset-sharpness 2\nset-despike 0\n"
                       "set-mono-comb 0\n") != NULL);
    /* Defaults are not sent, others are: one filter left on, the other off. */
    ic = fresh();
    put("conf_v=4\nbrightness=0\ncontrast=15\ngamma=0\nsharpness=0\ndespike=1\nmono_comb=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.despike == 1 && ic.mono_comb == 0);
    CHECK(strstr(sent, "set-contrast 15\n") && !strstr(sent, "set-brightness") && !strstr(sent, "set-despike"));
    CHECK(strstr(sent, "set-mono-comb 0\n") != NULL);
    /* The weak-signal filters: each saved value counts; Chroma smooth is sent when on, the receiver starts without it. */
    for (int on = 0; on < 2; on++) {
        ic = fresh();
        put(on ? "conf_v=4\nchroma_smooth=1\nweak_adapt=1\n" : "conf_v=4\nchroma_smooth=0\nweak_adapt=0\n");
        load_and_apply_analog_conf(&ic, 0, 0);
        CHECK(ic.chroma_smooth == on && ic.weak_adapt == on && !strstr(sent, "set-bw"));
        CHECK((strstr(sent, "set-chroma-smooth 1\n") != NULL) == on && (strstr(sent, "set-weak-adapt 0\n") == NULL) == on);
    }
    /* 10 MHz is a choice only from conf_v=4 on: up to v0.6.3 it was the default and saved as such. Everything else is 20. */
    static const struct { const char *conf; int bw; } widths[] = {
        { NULL, 5 }, { "rf_bw=4\n", 5 }, { "conf_v=1\nrf_bw=5\n", 5 }, { "conf_v=2\nrf_bw=4\n", 5 }, { "conf_v=3\nrf_bw=4\n", 5 },
        { "conf_v=4\nrf_bw=4\n", 4 }, { "conf_v=4\nrf_bw=5\n", 5 }, { "conf_v=4\nrf_bw=7\n", 5 }, { "conf_v=4\n", 5 } };
    for (unsigned i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        ic = fresh();
        put(widths[i].conf);
        load_and_apply_analog_conf(&ic, 0, 0);
        CHECK(ic.rf_bw == widths[i].bw && !sent_tuning() && !strstr(sent, "set-bw"));
    }
    /* Values off the menu's grid or out of range are ignored. */
    ic = fresh();
    put("conf_v=4\nbrightness=25\ncontrast=3\ngamma=-25\nsharpness=7\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(neutral(&ic) && !sent_tuning());
    /* Saved and read back. */
    ic = fresh();
    ic.brightness = -20; ic.contrast = 20; ic.gamma = -5; ic.sharpness = 3; ic.despike = 0; ic.mono_comb = 0;
    ic.chroma_smooth = 0; ic.weak_adapt = 0; ic.rf_bw = 4; ic.boot_analog = 1;
    save_analog_conf(&ic);
    input_ctl_t back = fresh();
    load_and_apply_analog_conf(&back, 0, 0);
    CHECK(back.brightness == -20 && back.contrast == 20 && back.gamma == -5 && back.sharpness == 3);
    CHECK(back.despike == 0 && back.mono_comb == 0 && back.chroma_smooth == 0 && back.weak_adapt == 0);
    CHECK(back.rf_bw == 4 && !strstr(sent, "set-bw"));
    CHECK(back.boot_analog == 1 && !strstr(sent, "boot"));   /* Start in Analog round-trips; nothing is sent */
    FILE *f = fopen(ANALOG_CONF_PATH, "r");
    char text[1024] = { 0 };
    CHECK(f && fread(text, 1, sizeof text - 1, f) > 0);
    if (f) fclose(f);
    CHECK(strncmp(text, "conf_v=4\n", 9) == 0);
    CHECK(!strstr(text, "low_latency") && !strstr(text, "preset") && !strstr(text, "dvr_mode")); /* settings there are no more */
    /* low_latency= of an earlier version, whatever it says, changes nothing: the same settings, the same commands, and it
     * is not saved again. The saved Chroma smooth and filters stay, which the old mode had turned off. */
    static const char *const said_before[] = { "", "low_latency=0\n", "low_latency=1\n", "low_latency=2\n",
                                               "low_latency=9\n", "low_latency=\n", "low_latency=x\n" };
    input_ctl_t first = fresh();
    for (unsigned i = 0; i < sizeof said_before / sizeof said_before[0]; i++) {
        char conf[256];
        snprintf(conf, sizeof conf, "conf_v=4\n%schroma_smooth=1\ndespike=0\nmono_comb=0\nweak_adapt=0\nosd=1\n", said_before[i]);
        ic = fresh();
        put(conf);
        load_and_apply_analog_conf(&ic, 0, 0);
        if (!i) { first = ic; strcpy(want, sent); }
        CHECK(same(&ic, &first) && !strcmp(sent, want));
        CHECK(ic.chroma_smooth == 1 && !ic.despike && !ic.mono_comb && !ic.weak_adapt && ic.show_osd);
        CHECK(strstr(sent, "set-chroma-smooth 1\n") && !strstr(sent, "low-latency"));
        save_analog_conf(&ic);
        f = fopen(ANALOG_CONF_PATH, "r");
        memset(text, 0, sizeof text);
        CHECK(f && fread(text, 1, sizeof text - 1, f) > 0);
        if (f) fclose(f);
        CHECK(!strstr(text, "low_latency") && strstr(text, "chroma_smooth=1\n") && strstr(text, "despike=0\n"));
    }
    /* A failed write, close or rename leaves the last good analog.conf and no .tmp behind. */
    for (int how = 0; how < 3; how++) {
        put("conf_v=3\nbrightness=5\n");
        ic = fresh();
        ic.brightness = -15;
        fail_write = how == 0;
        fail_close = how == 1;
        fail_rename = how == 2;
        save_analog_conf(&ic);
        fail_write = fail_close = fail_rename = 0;
        FILE *g = fopen(ANALOG_CONF_PATH, "r");
        char kept[256] = { 0 };
        CHECK(g && fread(kept, 1, sizeof kept - 1, g) > 0);
        if (g) fclose(g);
        CHECK(strcmp(kept, "conf_v=3\nbrightness=5\n") == 0);
        CHECK(access(ANALOG_CONF_PATH ".tmp", F_OK) != 0);
    }
    ic = fresh();
    ic.brightness = -15;
    save_analog_conf(&ic); /* and the next good save replaces it */
    back = fresh();
    load_and_apply_analog_conf(&back, 0, 0);
    CHECK(back.brightness == -15 && access(ANALOG_CONF_PATH ".tmp", F_OK) != 0);
    /* One menu step, round at the ends; the text the menu shows */
    CHECK(picture_adj_step(0, 1) == 5 && picture_adj_step(0, -1) == -5);
    CHECK(picture_adj_step(20, 1) == -20 && picture_adj_step(-20, -1) == 20);
    char t[8];
    picture_adj_text(t, sizeof t, 0);   CHECK(!strcmp(t, "0"));
    picture_adj_text(t, sizeof t, 5);   CHECK(!strcmp(t, "+5"));
    picture_adj_text(t, sizeof t, -20); CHECK(!strcmp(t, "-20"));
    remove(ANALOG_CONF_PATH);
    printf("%d failures\n", failures);
    return failures != 0;
}
"""


@pytest.fixture(scope="module")
def conf_harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    names = ("PICTURE_ADJ_MAX", "PICTURE_ADJ_STEP", "SHARPNESS_MAX", "SATURATION_MIN", "SATURATION_MAX",
             "SATURATION_STEP")
    defines = "\n".join(re.search(rf"^#define {n} .*$", DISP, re.M)[0] for n in names)
    defines += "\n" + "\n".join(re.search(rf"^#define {n} .*$", MENU, re.M)[0]
                                for n in ("MENU_DESPIKE_DEFAULT", "MENU_MONO_COMB_DEFAULT", "MENU_CHROMA_SMOOTH_DEFAULT", "MENU_AUTO_LEVEL_DEFAULT",
                                          "MENU_WEAK_ADAPT_DEFAULT", "MENU_RF_BW_DEFAULT"))
    functions = "\n\n".join(_function(DISP, n) for n in (
        "picture_adj_load", "picture_adj_step", "picture_adj_text", "send_picture_tuning", "save_analog_conf",
        "send_receiver_settings", "load_and_apply_analog_conf"))
    work = tmp_path_factory.mktemp("conf")
    src = work / "conf_harness.c"
    src.write_text(HARNESS.replace("@DEFINES@", defines).replace("@FUNCTIONS@", functions), encoding="utf-8")
    exe = work / "conf_harness.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", *extra, "-I", ROOT, src, "-o", exe],
                   check=True, timeout=90)
    return exe


def test_analog_conf_is_backward_compatible(conf_harness: Path, tmp_path: Path) -> None:
    out = subprocess.run([conf_harness], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert out.returncode == 0, out.stdout + out.stderr
