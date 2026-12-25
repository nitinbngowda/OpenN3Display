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
    # L4 was rejected on the bench (W3/W4): the decoder's default 4-strip grid (NTSC in Low Latency Mode: 8), 8 strips otherwise only with the
    # exp_strips8 bench file since the parfor row-threshold fix (ANALOG_RESEARCH §40.2, tests/test_parfor_plan.py)
    assert re.search(r"c\.n_strips\s*= g_strips8 \|\| \(low_latency && g_locked_ntsc\) \? CVBS_STRIPS_MAX : CVBS_STRIPS;", cfg)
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


PERF_FIELDS = ["mode", "fp16", "std", "il", "clr", "di", "ant", "fps", "dec_us", "steps", "par", "par3", "ren_us",
               "di_us",
               "arr2buf_us", "q_us", "late", "conc%", "err", "clk", "burst%", "L", "reacq", "slips", "holes", "ovr",
               "dup", "txw", "m7lag_us", "pf", "cp", "dcfit", "bw5v2", "usb_ms", "rtdrop", "freezes", "freeze_max_ms",
               "restarts", "poll_ms", "majflt", "l2", "iqdrop", "iqpk_kb"]   # bw5v2 only while the opt-in 20 MHz rules are sent


def test_perf_line_keeps_its_fields_and_adds_di_us() -> None:
    worker = _function(DAEMON, "demod_worker_main")
    line = worker[worker.index('buf_str(pp, "[perf] mode=V10 vm="'):worker.index("log_write(1, pb,")]
    keys = re.findall(r'buf_str\(pp, "(?:\[perf\] )?\s*([\w%]+)=', line)
    assert keys == PERF_FIELDS
    assert "g_di_us_acc / p_fields" in line
    assert "g_di_us_acc = 0ULL;" in worker[worker.index("log_write(1, pb,"):]


def test_di_us_times_every_native_render() -> None:
    timed = _function(DAEMON, "render_native_timed")
    assert "cvbs_render_native_rows(g_cv, dst, (int)SHM3_MAX_W, r0, r1);" in timed and "g_di_us_acc +=" in timed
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
    """lat_us= measures from the end of the field, by the sample clock, to the VIDEO0 push."""
    commit = _function(DAEMON, "shm3_commit")
    assert "n3_lat_capture_us(cap_us, now_us())" in commit
    assert commit.index("n3_lat_capture_us(") < commit.index("sl->ts_us = t;") < commit.index("g_shm->frame_ts_us  = t;")
    worker = _function(DAEMON, "demod_worker_main")
    # the arrival is looked up before the commit, the sample clock evens it out and the commit gets that;
    # arr2buf_us is still measured from the arrival itself
    arr = worker.index("const u64 arr = (!late && step_need) ? bb_arrival_us(step_need) : 0ULL;")
    end = worker.index("const u64 field_end = n3_field_end(&field_clock, step_need, arr, g_cv_fs);")
    assert arr < end < worker.index("++g_shm_seq_counter, 1, NULL, 0u, field_end);") < worker.index("p_arr_us += r1 - arr;")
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
    assert "#define ANALOG_CONF_VERSION 3" in DISP
    init = _function(DISP, "input_init")
    assert "ic->brightness = ic->contrast = ic->gamma = 0;" in init and "ic->sharpness = 0;" in init
    assert "ic->despike = MENU_DESPIKE_DEFAULT;" in init and "ic->mono_comb = MENU_MONO_COMB_DEFAULT;" in init
    assert "send_picture_tuning(ic);" in _function(DISP, "load_and_apply_analog_conf")
    tuning = _function(DISP, "send_picture_tuning")
    assert "if (ic->despike != MENU_DESPIKE_DEFAULT)" in tuning
    assert "if (ic->mono_comb != MENU_MONO_COMB_DEFAULT)" in tuning


# A host build of the renderer's own conf code (copied out of n3_analog_disp.c, unchanged), with doubles for
# what it calls. n3_analog_disp.c itself needs the goggles' libraries.
HARNESS = r"""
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
#define ANALOG_CONF_PATH "analog.conf"
#define ANALOG_CONF_VERSION 3
@DEFINES@
enum { ANT_MODES = 5, ANT_DUAL = 3, ANT_QUAD = 4 };
static const char k_band_names[5] = { 'R', 'F', 'E', 'B', 'A' };
static const char *k_ant_names[ANT_MODES] = { "AUTO", "ANT2", "ANT3", "DUAL", "QUAD" };
static const char *k_ant_cmds[ANT_MODES] = { "set-antenna auto\n", "set-antenna ant2\n", "set-antenna ant3\n",
                                             "set-antenna dual\n", "set-antenna quad\n" };
static int dvr_mode;
typedef struct { int low_latency; } n3_menu;
typedef struct {
    int band_idx, ch_idx, std_mode, fast_bw, preset, auto_level, ant_mode, vsign_pos, aspect_16_9, show_osd;
    int saturation, brightness, contrast, gamma, sharpness, despike, mono_comb;
    int chroma_smooth, weak_adapt, rf_bw;
    n3_menu menu;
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
    input_ctl_t ic = { .ch_idx = 0, .preset = 1, .ant_mode = ANT_DUAL, .vsign_pos = 1, .aspect_16_9 = 1,
                       .saturation = 100, .despike = MENU_DESPIKE_DEFAULT, .mono_comb = MENU_MONO_COMB_DEFAULT,
                       .chroma_smooth = MENU_CHROMA_SMOOTH_DEFAULT, .weak_adapt = MENU_WEAK_ADAPT_DEFAULT,
                       .rf_bw = MENU_RF_BW_DEFAULT, .cmd_path = "analog.cmd" };
    sent[0] = 0;
    return ic;
}
static void put(const char *text)
{
    remove(ANALOG_CONF_PATH);
    if (!text) return;
    FILE *f = fopen(ANALOG_CONF_PATH, "w");
    fputs(text, f);
    fclose(f);
}
/* The receiver's defaults: levels neutral, despike/mono_comb/weak_adapt on, chroma_smooth off. */
static int neutral(const input_ctl_t *ic)
{
    return !ic->brightness && !ic->contrast && !ic->gamma && !ic->sharpness && ic->despike == 1 &&
           ic->mono_comb == 1 && ic->chroma_smooth == 0 && ic->weak_adapt == 1;
}
static int sent_tuning(void)
{
    static const char *const cmds[] = { "set-brightness", "set-contrast", "set-gamma", "set-sharpness",
                                        "set-despike", "set-mono-comb", "set-chroma-smooth", "set-weak-adapt",
                                        "set-bw" };
    for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++) if (strstr(sent, cmds[i])) return 1;
    return 0;
}
int main(void)
{
    /* A conf saved before Phase 1B: levels neutral, both filters on, and nothing new is sent. */
    input_ctl_t ic = fresh();
    put("conf_v=2\nband=F\nch=4\nstd=1\nfast_bw=0\npreset=1\nauto_level=1\nvsign=1\naspect169=0\nosd=1\n"
        "saturation=90\ndvr_mode=2\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.band_idx == 1 && ic.ch_idx == 3 && ic.std_mode == 1 && ic.auto_level == 1 && ic.saturation == 90);
    CHECK(neutral(&ic) && !sent_tuning());
    CHECK(strstr(sent, "set-sat 90\n") && strstr(sent, "set-auto-level 1\n") && strstr(sent, "renderer-yuv 1\n"));
    /* conf_v=1 and no conf at all: the same */
    ic = fresh();
    put("conf_v=1\npreset=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(neutral(&ic) && !sent_tuning() && ic.preset == 1);
    /* A saved QUALITY (the older decoder: 36 fps, lat_us ~40 ms) is never restored at start. */
    ic = fresh();
    put("conf_v=3\npreset=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.preset == 1 && strstr(sent, "set-preset 1\n"));
    ic = fresh();
    ic.preset = 0;   /* whatever the caller had: a saved HYBRID is HYBRID */
    put("conf_v=3\npreset=1\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.preset == 1);
    ic = fresh();
    put(NULL);
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(neutral(&ic) && !sent_tuning() && strstr(sent, "set-sat 100\n"));
    /* Saved choices are loaded and sent; a saved filter off is a choice too. */
    ic = fresh();
    put("conf_v=2\nbrightness=5\ncontrast=-10\ngamma=20\nsharpness=2\ndespike=0\nmono_comb=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.brightness == 5 && ic.contrast == -10 && ic.gamma == 20 && ic.sharpness == 2);
    CHECK(ic.despike == 0 && ic.mono_comb == 0);
    CHECK(strstr(sent, "set-brightness 5\nset-contrast -10\nset-gamma 20\nset-sharpness 2\nset-despike 0\n"
                       "set-mono-comb 0\n") != NULL);
    /* Defaults are not sent, others are: one filter left on, the other off. */
    ic = fresh();
    put("conf_v=2\nbrightness=0\ncontrast=15\ngamma=0\nsharpness=0\ndespike=1\nmono_comb=0\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.despike == 1 && ic.mono_comb == 0);
    CHECK(strstr(sent, "set-contrast 15\n") && !strstr(sent, "set-brightness") && !strstr(sent, "set-despike"));
    CHECK(strstr(sent, "set-mono-comb 0\n") != NULL);
    /* The weak-signal filters: conf_v=2 chroma_smooth=1 migrates to off (v0.6.0 default); conf_v=3 keeps choice. */
    ic = fresh();
    put("conf_v=2\nchroma_smooth=1\nweak_adapt=1\nrf_bw=5\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.chroma_smooth == 0 && ic.weak_adapt == 1 && ic.rf_bw == 5);
    CHECK(!strstr(sent, "set-chroma-smooth") && !strstr(sent, "set-weak-adapt") && !strstr(sent, "set-bw"));
    ic = fresh();
    put("conf_v=3\nchroma_smooth=1\nweak_adapt=1\nrf_bw=5\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.chroma_smooth == 1 && ic.weak_adapt == 1 && ic.rf_bw == 5);
    CHECK(strstr(sent, "set-chroma-smooth 1\n") && !strstr(sent, "set-weak-adapt") && !strstr(sent, "set-bw"));
    ic = fresh();
    put("conf_v=3\nchroma_smooth=0\nweak_adapt=0\nrf_bw=4\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.chroma_smooth == 0 && ic.weak_adapt == 0 && ic.rf_bw == 4);
    CHECK(strstr(sent, "set-weak-adapt 0\n") && !strstr(sent, "set-chroma-smooth"));
    /* rf_bw is a choice only in a conf_v >= 2 conf (older ones saved the bandwidth of the moment), and only 4 or 5. */
    ic = fresh();
    put("rf_bw=5\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.rf_bw == 4 && !sent_tuning());
    ic = fresh();
    put("conf_v=1\nrf_bw=5\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.rf_bw == 4);
    ic = fresh();
    put("conf_v=2\nrf_bw=7\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.rf_bw == 4);
    /* Values off the menu's grid or out of range are ignored. */
    ic = fresh();
    put("conf_v=2\nbrightness=25\ncontrast=3\ngamma=-25\nsharpness=7\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(neutral(&ic) && !sent_tuning());
    /* Saved and read back. */
    ic = fresh();
    ic.brightness = -20; ic.contrast = 20; ic.gamma = -5; ic.sharpness = 3; ic.despike = 0; ic.mono_comb = 0;
    ic.chroma_smooth = 0; ic.weak_adapt = 0; ic.rf_bw = 5;
    save_analog_conf(&ic);
    input_ctl_t back = fresh();
    load_and_apply_analog_conf(&back, 0, 0);
    CHECK(back.brightness == -20 && back.contrast == 20 && back.gamma == -5 && back.sharpness == 3);
    CHECK(back.despike == 0 && back.mono_comb == 0 && back.chroma_smooth == 0 && back.weak_adapt == 0);
    CHECK(back.rf_bw == 5 && !strstr(sent, "set-bw"));
    FILE *f = fopen(ANALOG_CONF_PATH, "r");
    char text[1024] = { 0 };
    CHECK(f && fread(text, 1, sizeof text - 1, f) > 0);
    if (f) fclose(f);
    CHECK(strncmp(text, "conf_v=3\n", 9) == 0);
    /* Low Latency: Off for a conf without the key (v0.6.3 and older), each mode saved and read back, a value from a
     * later version is Standard. The receiver only hears on or off. */
    ic = fresh();
    put("conf_v=3\nrf_bw=4\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.menu.low_latency == LOW_LATENCY_OFF && strstr(sent, "set-low-latency 0\n"));
    for (int mode = 0; mode < LOW_LATENCY_MODES; mode++) {
        ic = fresh();
        ic.menu.low_latency = mode;
        save_analog_conf(&ic);
        back = fresh();
        load_and_apply_analog_conf(&back, 0, 0);
        CHECK(back.menu.low_latency == mode && strstr(sent, mode ? "set-low-latency 1\n" : "set-low-latency 0\n"));
    }
    /* Ultra runs on Dual, and the antenna that was chosen stays for the other modes. */
    ic = fresh();
    ic.menu.low_latency = LOW_LATENCY_ULTRA;
    save_analog_conf(&ic);
    back = fresh();
    back.ant_mode = 1;
    load_and_apply_analog_conf(&back, 0, 0);
    CHECK(back.ant_mode == 1 && strstr(sent, "set-antenna dual\n") && !strstr(sent, "set-antenna ant2\n"));
    ic = fresh();
    put("conf_v=3\nlow_latency=9\n");
    load_and_apply_analog_conf(&ic, 0, 0);
    CHECK(ic.menu.low_latency == LOW_LATENCY_STANDARD);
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
                                for n in ("MENU_DESPIKE_DEFAULT", "MENU_MONO_COMB_DEFAULT", "MENU_CHROMA_SMOOTH_DEFAULT",
                                          "MENU_WEAK_ADAPT_DEFAULT", "MENU_RF_BW_DEFAULT"))
    defines += "\n" + re.search(r"^enum \{ LOW_LATENCY_OFF.*$", MENU, re.M)[0]
    functions = _function(MENU, "menu_antenna") + "\n\n" + "\n\n".join(_function(DISP, n) for n in (
        "picture_adj_load", "picture_adj_step", "picture_adj_text", "send_picture_tuning", "save_analog_conf",
        "load_and_apply_analog_conf"))
    work = tmp_path_factory.mktemp("conf")
    src = work / "conf_harness.c"
    src.write_text(HARNESS.replace("@DEFINES@", defines).replace("@FUNCTIONS@", functions), encoding="utf-8")
    exe = work / "conf_harness.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", *extra, src, "-o", exe],
                   check=True, timeout=90)
    return exe


def test_analog_conf_is_backward_compatible(conf_harness: Path, tmp_path: Path) -> None:
    out = subprocess.run([conf_harness], cwd=tmp_path, capture_output=True, text=True, timeout=60)
    assert out.returncode == 0, out.stdout + out.stderr
