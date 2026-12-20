# SPDX-License-Identifier: GPL-3.0-or-later
"""Analog menu, HUD and Settings > Analog page on the goggles."""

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
    start = re.search(rf"^(?:static )?[\w ]+\**{name}\([^;{{]*\)\s*\{{", src, re.M)
    assert start, name
    return src[start.start():src.index("\n}", start.start())]


@pytest.fixture(scope="module")
def ui_test(tmp_path_factory: pytest.TempPathFactory) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path_factory.mktemp("ui") / "ui.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", *extra,
                    ROOT / "test_n3_ui.c", "-o", exe], check=True, timeout=90)
    return exe


@pytest.mark.parametrize("suite", ["conf", "menu", "hud", "draw", "readings", "channel", "search"])
def test_native(ui_test: Path, tmp_path: Path, suite: str) -> None:
    out = subprocess.run([ui_test, suite], cwd=tmp_path, capture_output=True, text=True, timeout=120)
    assert out.returncode == 0, out.stdout + out.stderr


# ---------------------------------------------------------------- Settings > Analog

def test_settings_rows_in_order() -> None:
    define = _function(_source("mod_n3_menu.c"), "hook_define_menu")
    titles = ["Start Analog", "Band", "Channel", "Before you fly", "Picture shape", "Recording",
              "Status line", "Test picture"]
    at = [define.index(f'"{t}"') for t in titles]
    assert at == sorted(at)


def test_settings_write_one_conf_key_each() -> None:
    src = _source("mod_n3_menu.c")
    assert sorted(re.findall(r'conf_set_int\(PATH_ANALOG_CONF, "(\w+)"', src)) == ["aspect169", "dvr_mode", "osd"]
    assert '#define PATH_ANALOG_CONF  "/data/dji/analog/analog.conf"' in src
    for forbidden in ("fopen(", "fscanf(", "fprintf("):
        assert forbidden not in _source("n3_conf.h")


def test_settings_stand_down_row_by_row() -> None:
    """A missing row type never takes the whole page, or Start Analog, with it."""
    src = _source("mod_n3_menu.c")
    init = _function(src, "mod_n3_menu_init")
    required = init[init.index("if (!g_ew_new_obj"):]
    required = required[:required.index("{")]
    for name in ("g_action4", "g_switch4", "g_label4"):
        assert name in init and name not in required
    define = _function(src, "hook_define_menu")
    assert define.index("if (g_action4)") < define.index('"Start Analog"') < define.index('"Analog Mode"')
    assert "if (g_label4)" in define


def test_settings_start_requests_are_unchanged() -> None:
    src = _source("mod_n3_menu.c")
    assert '"start %c %d %u\\n"' in _function(src, "start_analog")
    assert '"synth 6\\n"' in _function(src, "start_test")
    mode = _function(src, "set_mode")  # the fallback list asks for the same things
    assert "start_analog(" in mode and "start_test(" in mode


def test_settings_follow_a_channel_changed_in_flight() -> None:
    src = _source("mod_n3_menu.c")
    load = _function(src, "load_choice")
    assert "st_mtim" in load
    for getter in ("get_band", "get_ch", "start_title"):
        assert "load_choice();" in _function(src, getter), getter


def test_external_openipc_menu_and_trigger() -> None:
    src = _source("mod_n3_menu.c")
    define = _function(src, "hook_define_menu")
    for title in ('"External OpenIPC"', '"Start External OpenIPC"', '"WiFi channel"',
                  '"H.265 / RTL8812AU USB"'):
        assert title in define, title
    assert define.index('"Analog"') < define.index('"External OpenIPC"')
    assert '#define PATH_OPENIPC_CONF "/data/dji/digital/openipc.conf"' in src
    assert '#define PATH_ANALOG_MARKER "/data/dji/analog/n3_analog_disp"' in src
    assert '#define PATH_DIGITAL_MARKER "/data/dji/digital/n3_openipc_rx"' in src
    assert '"openipc %d\\n"' in _function(src, "start_openipc")
    assert "k_openipc_channels" in _function(src, "openipc_channel_index")
    setter = _function(src, "set_openipc_ch")
    assert 'conf_set_int(PATH_OPENIPC_CONF, "channel"' in setter
    # Without Action4 the OpenIPC entry still has a callable fallback list.
    assert 'add_list(sub_openipc, "OpenIPC Mode", ID_OPENIPC_MODE)' in define


# ---------------------------------------------------------------- font licence

def test_font_licence_travels_with_the_font() -> None:
    repo = ROOT.parents[1]
    header = _source("n3_ui_font.h")
    assert "SPDX-License-Identifier: Apache-2.0" in header and "Roboto Medium" in header
    assert "Version 2.0, January 2004" in _source("LICENSE-Roboto.txt")
    notices = (repo / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8")
    assert "n3_ui_font.h" in notices and "Roboto" in notices
    assert "ls-files" in (repo / "build_exe.ps1").read_text(encoding="utf-8")  # the ZIP holds every tracked file
    assert "device/analog-sdr/LICENSE-Roboto.txt" in (repo / ".github/workflows/ci.yml").read_text(encoding="utf-8")


# ---------------------------------------------------------------- live renderer

def test_readings_come_from_a_background_thread() -> None:
    disp, dvr = _source("n3_analog_disp.c"), _source("n3_dvr.h")
    reader = _function(disp, "ui_reader_main")
    for path in ("SYSTEM_LOG_PATH", "STATUS_PATH", "SCAN_RESULTS_PATH", "BW5_ACTIVE_PATH"):
        assert path in reader and disp.count(path) == 1 + reader.count(path), path  # its #define and the reader
    assert '#define SYSTEM_LOG_PATH "/blackbox/system/system.log"' in disp
    assert "background_thread();" in reader and "background_thread();" in _function(dvr, "svc_main")
    low = _function(dvr, "background_thread")
    assert "SCHED_OTHER" in low and "setpriority(" in low and "sched_setaffinity(" in low
    # The real-time display thread never waits for the low-priority reader.
    assert "pthread_mutex_trylock(&reader.lock)" in _function(disp, "ui_readings_get")


def test_log_tail_holds_a_voltage_line() -> None:
    """Saved log, 2026-12-14: the last 64 KiB lack one in 15 % of reads, 256 KiB in 3 %."""
    disp = _source("n3_analog_disp.c")
    assert "#define LOG_TAIL (256u << 10)" in disp


def test_settings_send_what_the_old_menu_sent() -> None:
    disp = _source("n3_analog_disp.c")
    setting = _function(disp, "apply_setting")
    assert set(re.findall(r'"(set-[^"]+)\\n"', setting)) == {
        "set-standard %d", "set-vmode fast", "set-vmode quality", "set-preset %d", "set-auto-level %d",
        "set-ntsc-vflip %d", "set-aspect 16:9", "set-aspect 4:3", "set-sat %d",
        # Phase 1B picture tuning (levels neutral, Streak and Mono comb filter on, until changed in the menu)
        "set-brightness %d", "set-contrast %d", "set-gamma %d", "set-sharpness %d", "set-despike %d",
        "set-mono-comb %d",
        # Advanced: the two weak-signal filters (live) and the Bandwidth for the next start
        "set-chroma-smooth %d", "set-weak-adapt %d", "set-bw %d"}
    assert "k_ant_cmds[ic->ant_mode]" in setting and "save_analog_conf(ic);" in setting
    assert re.search(r"if \(!worker && !avi_active\) dvr_mode = ", setting)
    for kind in ("SET_ASPECT", "SET_SATURATION", "SET_BW", "SET_STANDARD", "SET_STATUS_LINE", "SET_FORMAT",
                 "SET_DECODER", "SET_AUTOLEVEL", "SET_ANTENNA", "SET_VSIGN", "SET_BRIGHTNESS", "SET_CONTRAST",
                 "SET_SHARPNESS", "SET_GAMMA", "SET_DESPIKE", "SET_MONO_COMB", "SET_RF_BW", "SET_CHROMA_SMOOTH",
                 "SET_WEAK_ADAPT"):
        assert f"case {kind}:" in setting, kind
    action = _function(disp, "run_action")
    assert r'"search common\n"' in action and "record_control(ic, !worker && !avi_active, dvr_mode)" in action
    assert r'"set-mode analog band %c ch %c freq %u\n"' in _function(disp, "send_tune")


def test_no_key_tunes_or_leaves_by_accident() -> None:
    disp = _source("n3_analog_disp.c")
    poll = _function(disp, "input_poll")
    assert "send_tune(" not in poll and "last_back_tap_us" not in disp
    assert "(now - ic->back_down_us) >= 1200000ULL" in poll
    assert "menu_stick(&ic->menu, guard_on && ic->fds[3] >= 0, now);" in poll
    # A key during a clip ends it and does nothing else.
    assert poll.index("if (playing && ev.value == 1)") < poll.index("menu_key(")
    # Nothing is drawn before the live picture, so nothing may act there either.
    assert poll.index("if (!ic->live)") < poll.index("run_action(")


def test_channel_is_remembered_only_when_it_is_real() -> None:
    disp = _source("n3_analog_disp.c")
    own = _function(disp, "channel_set")
    assert "menu_tuned(" in own and "hud_tuned(" in own and "if (at.band < 0) return;" in own
    assert own.index("if (at.band < 0) return;") < own.index("save_channel(ic);")
    save = _function(disp, "save_channel")
    assert "save_analog_conf(ic);" in save and '"%d %d\\n"' in save and "rename(" in save
    assert '#define CHOICE_CONF_PATH "/data/dji/analog/choice.conf"' in disp
    back = disp[disp.index("case CHAN_BACK:"):]
    back = back[:back.index("break;")]
    assert "send_tune(ic, ic->chan.name, ic->chan.mhz);" in back and "save_" not in back and '"No channel found"' in back


def test_nothing_is_changed_during_a_scan() -> None:
    """The receiver throws away every command sent during a scan: the menu would show what is not so."""
    disp = _source("n3_analog_disp.c")
    poll = _function(disp, "input_poll")
    refuse = poll.index("if (ic->scanning || chan_busy(&ic->chan))", poll.index("if (!ic->live)"))
    assert poll.index("ic->back_down_us = ev.value ? now : 0;") < refuse < poll.index("run_action(")
    assert '"Still searching"' in poll[refuse:poll.index("run_action(")]
    assert "if (ic->scanning || ic->chan.n_tries) ic->menu.page = MP_CLOSED;" in poll
    # A receiver that hangs during a scan must not take the menu away for good.
    assert "ic.scanning = shm->mode == 2u && now_us() - last_frame_us < SCAN_STEP_US;" in disp


def test_receiver_strip_is_hidden_while_it_records() -> None:
    """The strip holds the receiver's own red time; the HUD shows it already."""
    disp = _source("n3_analog_disp.c")
    assert "const uint32_t *strip = (shm->hud_meta & (1u << 10)) ? NULL : shm->ovl;" in disp
    live = disp[disp.index("const uint32_t *strip"):]
    live = live[:live.index("rc = disp_push(")]
    assert live.count("shm->ovl") == 1


def test_menu_and_hud_are_drawn_at_display_resolution_on_every_path() -> None:
    """User, 2026-12-15: "The text looks a bit pixelated": it was drawn at 640x360 and enlarged."""
    disp = _source("n3_analog_disp.c")
    live = disp[disp.index("static ui_list ui;"):]
    assert "draw_osd_banner(" not in disp and "draw_text(" not in disp
    assert len(re.findall(r"ui_(?:draw|banner)\(&ui", live)) == 5  # test picture, start-up, clip, no picture, live
    calls = re.findall(r"render_nv12\(([^;]*)\);", live)
    assert len(calls) == 7 and all(", &ui, ion_va[" in call for call in calls) and ".ui = &ui }" in live
    assert "ui_compose(out, y, chroma, overlay->ui);" in _function(disp, "compose_live_row")


def test_menu_is_never_blended_in_display_memory() -> None:
    """That memory is not cached: reading it back cost 46 of 59 fps (bench, 2026-12-10)."""
    disp = _source("n3_analog_disp.c")
    rows = _function(disp, "render_rows")
    assert re.findall(r"ui_compose\((\S+),", rows) == ["out.y", "out.uv"]
    assert disp.count("ui_compose(") == 3  # and compose_live_row, on the scaler's own row
    assert "ui_compose(" not in _source("n3_avc.h")


def test_a_search_ends_on_a_channel_with_a_picture() -> None:
    """Bench, 2026-12-15: the scan took B8 for A1 twice, and interference on A6 with the drone off."""
    disp = _source("n3_analog_disp.c")
    reader = _function(disp, "ui_reader_main")
    assert "r.sync = status_sync(text);" in reader and "r.n_hits = scan_hits(text, r.hits);" in reader
    follow = _function(disp, "channel_follow")
    tried = follow[follow.index("case CHAN_TRY:"):follow.index("case CHAN_FOUND:")]
    assert "send_tune(ic, tried->name, tried->mhz);" in tried and "channel_set(" not in tried  # not remembered yet
    found = follow[follow.index("case CHAN_FOUND:"):follow.index("case CHAN_BACK:")]
    assert found.index("channel_set(ic, tried->name,") < found.index("send_tune(ic, tried->name,")
    assert "r.has_offset = status_offset(text, &r.offset_khz);" in reader
    # The number the choice is based on comes from the decoder, and only with a picture.
    daemon = _source("s2_sdr_daemon_n3.c")
    assert re.search(r'if \(on_time\) \{\s*p = buf_str\(p, "carrier_khz="\);', daemon)
    assert "cvbs_carrier_khz(g_cv) + (g_nf_override ? 0 : 1000 * g_finetune_nf)" in daemon
    assert '"carrier_khz="' in _source("n3_hud.h")


def test_old_menu_is_gone() -> None:
    both = _source("n3_analog_disp.c") + _source("n3_dvr.h")
    for old in ("draw_quick_menu", "MENU_ROWS", "menu_cursor", "menu_open", "replay_label", "k_band_freqs"):
        assert old not in both, old
