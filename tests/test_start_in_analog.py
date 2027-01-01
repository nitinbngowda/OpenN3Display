# SPDX-License-Identifier: GPL-3.0-or-later
"""Start in Analog: goggles switched off during Analog start Analog again at the next boot.

The renderer keeps the empty marker /data/dji/analog/boot_analog while a session runs on a channel of the grid. Leave
Analog, a held BACK and the launcher's stop remove it. At a cold boot, with boot_analog=1 in analog.conf,
n3_menu_supervisor.sh uses the marker up and asks for a start on the channel in choice.conf through menu_trigger, as
Settings > Analog > Start Analog does. Holding BACK while the goggles start skips it once.
"""
import re
import subprocess
from pathlib import Path

import pytest

from test_wave4_lifecycle import _posix_shell

ROOT = Path(__file__).resolve().parents[1]
SDR = ROOT / "device" / "analog-sdr"
SUP = (SDR / "n3_menu_supervisor.sh").read_text(encoding="utf-8")
LAUNCHER = (SDR / "n3_analog_launcher.sh").read_text(encoding="utf-8")
DISP = (SDR / "n3_analog_disp.c").read_text(encoding="utf-8")
MENU = (SDR / "n3_menu.h").read_text(encoding="utf-8")
MOD = (SDR / "mod_n3_menu.c").read_text(encoding="utf-8")


def _c_code(text):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def _sh_code(text):
    """Shell text without comments: whole-line ones and ` # ...` after code."""
    return "\n".join(re.sub(r"(^|\s)#.*$", "", line) for line in text.splitlines())


DISP_CODE = _c_code(DISP)
LAUNCHER_CODE = _sh_code(LAUNCHER)
SUP_CODE = _sh_code(SUP)


def _shell_func(src, name):
    start = src.index(name + "() {")
    end = src.index("\n}\n", start) + 3
    return src[start:end]


def _boot(tmp_path, *, mark=True, choice="0 7\n", conf="boot_analog=1\n", bound=True, back_rc=1, old_renderer=False,
          ui_age="14", glob_bait=None):
    home = tmp_path / "analog"
    home.mkdir()
    fake = home / "n3_analog_disp"
    mode = "" if old_renderer else "--back-held\n"   # the string as it stands in the binary (after exit: never run)
    fake.write_text(f'#!/bin/sh\necho "$@" >> "{tmp_path}/disp_args"\nexit {back_rc}\n{mode}', newline="\n")
    fake.chmod(0o755)
    if mark:
        (home / "boot_analog").write_text("", newline="\n")
    if choice is not None:
        (home / "choice.conf").write_text(choice, newline="\n")
    if conf is not None:
        (home / "analog.conf").write_text("conf_v=4\nband=R\nch=8\n" + conf, newline="\n")
    unix = tmp_path / "unix"
    unix.write_text("00000000: 00000002 00000000 00010000 0001 01 1234 @/duss/mb/0x1c00\n" * int(bound), newline="\n")
    func = "".join(_shell_func(SUP, f) for f in ("back_window_ms", "has_back_check", "back_held", "boot_band", "boot_mhz"))
    func += _shell_func(SUP, "boot_analog_start").replace("/proc/net/unix", str(unix))
    consts = "\n".join(re.search(rf"^{k}=.*$", SUP, re.M).group(0)
                       for k in ("BOOT_MARK", "BACK_WINDOW_MS", "BACK_WINDOW_MAX_MS", "GLASSES_SETTLE_SEC"))
    script = (
        f'ANALOG_HOME="{home}"\nTRIGGER="{tmp_path}/menu_trigger"\n{consts}\n'
        f'glasses_bound_age() {{ echo "{ui_age}"; }}\n'
        f'log() {{ echo "$1" >> "{tmp_path}/log"; }}\n{func}\nboot_analog_start; echo "rc=$?"\n'
    )
    cwd = tmp_path / "cwd"
    cwd.mkdir()
    for name in glob_bait or ():
        (cwd / name).write_text("", newline="\n")   # what a pattern in the file would expand to
    out = subprocess.run([_posix_shell(), "-c", script], capture_output=True, text=True, check=True, cwd=cwd).stdout
    trig = tmp_path / "menu_trigger"
    log = tmp_path / "log"
    return {
        "rc": int(re.search(r"rc=(\d+)", out).group(1)),
        "trigger": trig.read_text() if trig.exists() else None,
        "mark_left": (home / "boot_analog").exists(),
        "used": (home / "boot_analog.used").exists(),
        "log": log.read_text() if log.exists() else "",
        "disp_args": (tmp_path / "disp_args").read_text() if (tmp_path / "disp_args").exists() else None,
    }


def test_switched_off_in_analog_with_the_setting_on_starts_the_saved_channel(tmp_path):
    r = _boot(tmp_path, choice="0 7\n")
    assert r["rc"] == 0 and r["trigger"] == "start R 8 5917\n"
    assert not r["mark_left"], "used up, so a start that fails is not tried at every boot"
    assert r["used"], "kept as boot_analog.used for the logs"
    assert "R8 (5917 MHz)" in r["log"]


@pytest.mark.parametrize("choice,trigger", [("0 0\n", "start R 1 5658\n"), ("1 3\n", "start F 4 5800\n"),
                                            ("2 4\n", "start E 5 5885\n"), ("3 7\n", "start B 8 5866\n"),
                                            ("4 0\n", "start A 1 5865\n"), ("4 7", "start A 8 5725\n")])
def test_every_band_maps_to_the_menus_letter_and_frequency(tmp_path, choice, trigger):
    assert _boot(tmp_path, choice=choice)["trigger"] == trigger


def test_the_scripts_table_is_the_menus_table():
    """The supervisor has its own copy of mod_n3_menu.c's bands and frequencies: they must never drift apart."""
    bands = re.search(r"static const char k_bands\[5\] = \{([^}]*)\};", MOD).group(1)
    letters = re.findall(r"'([A-Z])'", bands)
    rows = re.findall(r"\{ ((?:\d{4}, ){7}\d{4}) \}", MOD[MOD.index("static const uint16_t k_freqs[5][8]"):])[:5]
    band_fn = _shell_func(SUP, "boot_band")
    mhz_fn = _shell_func(SUP, "boot_mhz")
    for i, letter in enumerate(letters):
        assert f"{i}) echo {letter} ;;" in band_fn
        assert f"{i}) set -- {rows[i].replace(',', '')} ;;" in mhz_fn


@pytest.mark.parametrize("conf", ["boot_analog=0\n", "", None, "boot_analog=10\n", "xboot_analog=1\n",
                                  "boot_analog=1x\n", "#boot_analog=1\n"])
def test_with_the_setting_off_or_unset_the_boot_stays_in_djis_picture(tmp_path, conf):
    r = _boot(tmp_path, conf=conf)
    assert r["rc"] == 1 and r["trigger"] is None
    assert not r["mark_left"], "an old marker must not start Analog after the setting is turned on later"


@pytest.mark.parametrize("conf,started", [("boot_analog=1\nboot_analog=0\n", False),
                                          ("boot_analog=0\nboot_analog=1\n", True)])
def test_a_key_given_twice_counts_as_its_last_line_like_the_renderer_reads_it(tmp_path, conf, started):
    r = _boot(tmp_path, conf=conf)
    assert (r["trigger"] is not None) == started


def test_left_on_purpose_means_no_marker_and_no_start(tmp_path):
    r = _boot(tmp_path, mark=False)
    assert r["rc"] == 1 and r["trigger"] is None and r["disp_args"] is None


@pytest.mark.parametrize("choice", [None, "", "0\n", "5 0\n", "0 8\n", "-1 0\n", "0 -1\n", "00 7\n", "0 07\n",
                                    "0 7 x\n", "a b\n", "0 7\r\n", "0 7\n1 0\n", "$(reboot) 0\n", "0 ;\n",
                                    "0 " + "9" * 5000 + "\n", "x" * 70000 + "\n"])
def test_a_damaged_choice_never_reaches_the_trigger(tmp_path, choice):
    r = _boot(tmp_path, choice=choice)
    assert r["rc"] == 1 and r["trigger"] is None
    assert not r["mark_left"], "used up even when choice.conf is damaged"


@pytest.mark.parametrize("choice,bait", [("* 7\n", "0"), ("0 ?\n", "7"), ("[0] 7\n", "0"), ("? ?\n", "1")])
def test_a_pattern_in_choice_conf_is_never_expanded(tmp_path, choice, bait):
    """A file named like a valid field sits in the working directory: the pattern must stay a pattern."""
    r = _boot(tmp_path, choice=choice, glob_bait=(bait,))
    assert r["rc"] == 1 and r["trigger"] is None


@pytest.mark.parametrize("bound", [0, 2])
def test_no_start_without_exactly_one_bound_ui(tmp_path, bound):
    r = _boot(tmp_path, bound=bound)
    assert r["rc"] == 1 and r["trigger"] is None
    assert not r["mark_left"]


def test_a_start_in_analog_boot_skips_the_menu_attach_and_attaches_it_if_the_start_did_not_run():
    cold = SUP[SUP.index('    *start_dji_system*)'):SUP.index("# Main trigger watch loop")]
    assert re.search(r"wait_stock_ui\n\s+if boot_analog_start; then\n\s+MENU_PENDING=1\n\s+else\n\s+log \"Cold-boot attaching",
                     cold)
    assert cold.index("charge_only_boot") < cold.index("boot_analog_start")
    loop = SUP[SUP.index("# Main trigger watch loop"):]
    still_bound = loop[loop.index('log "Analog session ended with UI still bound"'):]
    still_bound = still_bound[:still_bound.index("continue")]
    assert 'if [ "$MENU_PENDING" = 1 ]; then' in still_bound and "launch_glasses_with_menu_once" in still_bound
    code_loop = SUP_CODE[SUP_CODE.index('    log "Analog session ended with UI still bound"'):]
    code_loop = code_loop[:code_loop.index("continue")]
    pending = code_loop[code_loop.index('if [ "$MENU_PENDING" = 1 ]; then'):]
    assert "launch_glasses_with_menu_once" in pending and "MENU_PENDING=0" in pending, "attached once, then cleared"


def test_leave_analog_a_held_back_and_the_launchers_stop_remove_the_marker():
    leave = DISP_CODE[DISP_CODE.index("    case ACT_LEAVE:"):]
    leave = leave[:leave.index("break;")]
    assert "unlink(BOOT_MARK_PATH);" in leave
    stop = LAUNCHER_CODE[LAUNCHER_CODE.index("    stop)\n"):]
    stop = stop[:stop.index("\n        ;;")]
    # Last, once the renderer is gone (it could make the marker again), and not for a newer session.
    assert stop.rstrip().endswith('[ "$keep_mark" = 1 ] || rm -f "$ANALOG_HOME/boot_analog"')
    assert stop.count("keep_mark=1") == 2 and "end_menu_session" in stop and "do_stop" in stop
    # Holding BACK 1.2 s is the other way to leave on purpose (the banners say "Hold Back to leave").
    held = DISP_CODE[DISP_CODE.index('"n3_analog_disp: Back held >=1.2s -> exiting Analog to O4\\n"'):]
    held = held[:held.index("return;")]
    assert "unlink(BOOT_MARK_PATH);" in held and held.index("unlink(BOOT_MARK_PATH);") < held.index("g_stop = 1;")
    # A channel outside the grid (H band, a custom frequency) is not in choice.conf: no marker, rather than the last one.
    outside = DISP_CODE[DISP_CODE.index("static void channel_set(input_ctl_t *ic"):]
    outside = outside[outside.index("if (at.band < 0)"):]
    outside = outside[:outside.index("return;")]
    assert "unlink(BOOT_MARK_PATH);" in outside
    # And when choice.conf could not be written: it may hold another channel.
    save = DISP_CODE[DISP_CODE.index("static void save_channel(const input_ctl_t *ic)"):]
    save = save[:save.index("\n}\n")]
    failed = save[save.index("rename(tmp, CHOICE_CONF_PATH)"):]
    failed = failed[:failed.index("return;")]
    assert "unlink(BOOT_MARK_PATH);" in failed
    # nothing else removes it: a power-off, a crash or a signal keep it for the next boot
    assert DISP_CODE.count("unlink(BOOT_MARK_PATH)") == 4
    assert LAUNCHER_CODE.count("/boot_analog") == 2, "stop, and the end of a timed bench run"


def test_the_marker_is_made_only_after_choice_conf_holds_the_channel():
    assert '#define BOOT_MARK_PATH "/data/dji/analog/boot_analog"' in DISP
    mark = DISP_CODE[DISP_CODE.index("static void boot_mark_set(void)"):]
    mark = mark[:mark.index("\n}\n")]
    assert "open(BOOT_MARK_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600)" in mark
    assert "write(" not in mark, "an empty marker: the channel is in choice.conf"
    save = DISP_CODE[DISP_CODE.index("static void save_channel(const input_ctl_t *ic)"):]
    save = save[:save.index("\n}\n")]
    assert save.index("rename(tmp, CHOICE_CONF_PATH)") < save.index("boot_mark_set();")
    assert DISP_CODE.count("boot_mark_set(") == 2, "the definition and save_channel only"
    # Not at the start: a start that fails before the receiver's picture is mapped leaves none behind.
    main = DISP_CODE[DISP_CODE.index("\nint main("):]
    mapped = main.index("if (g_stop || !link.shm) _exit(0);")
    first = main.index("channel_set_grid(&ic, ic.band_idx, ic.ch_idx, now_us());")
    assert mapped < first < main.index("    while (!g_stop) {\n        ic.scanning")
    assert "/resume" not in DISP_CODE, "the receiver's --resume is something else"


def test_the_setting_is_saved_off_by_default_and_sits_next_to_back():
    assert "#define MENU_BOOT_ANALOG_DEFAULT 0" in MENU
    init = DISP_CODE[DISP_CODE.index("static void input_init("):]
    init = init[:init.index("\n}\n")]
    assert "ic->boot_analog = MENU_BOOT_ANALOG_DEFAULT;" in init
    assert "{ TILE_BACK, SET_BOOT_ANALOG } };" in MENU
    assert 'boot_analog=%d\\n' in DISP and 'strcmp(k, "boot_analog") == 0' in DISP
    assert re.search(r"case SET_BOOT_ANALOG:[^}]*?ic->boot_analog = !ic->boot_analog;", DISP, re.S)
    # The toggle is saved: its case only breaks out to the save that ends apply_setting (the supervisor reads the file)
    apply = DISP_CODE[DISP_CODE.index("static void apply_setting("):]
    apply = apply[:apply.index("\n}\n") + 3]
    case = apply[apply.index("    case SET_BOOT_ANALOG:"):]
    case = case[:case.index("    case ", 5)]
    assert "break;" in case and "return" not in case
    assert apply.rstrip().endswith("save_analog_conf(ic);\n}")
    conf = (SDR / "n3_conf.h").read_text(encoding="utf-8")
    assert re.search(r"#define ANALOG_CONF_VERSION 4\b", conf), "a new key with an off default needs no new version"


# ---- Hold BACK while starting: skip Start in Analog once ----

def test_held_back_skips_the_start_once(tmp_path):
    r = _boot(tmp_path, back_rc=0)
    assert r["rc"] == 1 and r["trigger"] is None
    assert not r["mark_left"], "used up, so the boot after this one starts in DJI's picture too"
    assert "BACK held" in r["log"]


def test_back_check_asks_the_renderer_for_at_least_3_s(tmp_path):
    r = _boot(tmp_path)
    assert r["disp_args"] == "--back-held 3000\n"
    assert r["rc"] == 0 and r["trigger"] == "start R 8 5917\n"
    assert "BACK not held" in r["log"] and "checking BACK for 3000 ms (UI up 14s)" in r["log"]


@pytest.mark.parametrize("age,ms", [("0", 15000), ("2", 13000), ("10", 5000), ("12", 3000), ("15", 3000),
                                    ("40", 3000), ("", 3000), ("x", 3000)])
def test_back_check_runs_until_the_ui_has_settled(tmp_path, age, ms):
    """The start waits for DJI's UI to be up 15 s anyway, so the check reads BACK until then."""
    r = _boot(tmp_path, ui_age=age)
    assert r["disp_args"] == f"--back-held {ms}\n"


def test_back_check_never_runs_longer_than_15_s(tmp_path):
    assert re.search(r"^BACK_WINDOW_MAX_MS=15000$", SUP, re.M) and re.search(r"^GLASSES_SETTLE_SEC=15$", SUP, re.M)
    r = _boot(tmp_path, ui_age="-20")
    assert r["disp_args"] == "--back-held 3000\n", "a clock that went back gets the short window"


def test_capability_check_uses_busybox_grep_first():
    func = _shell_func(SUP, "has_back_check")
    assert func.index("busybox grep -qaF -e '--back-held'") < func.index("tr '\\0' '\\n'")


def test_a_failed_check_is_logged_and_does_not_skip(tmp_path):
    r = _boot(tmp_path, back_rc=126)
    assert r["rc"] == 0 and "rc=126" in r["log"]


def test_unreadable_buttons_still_start_and_say_so(tmp_path):
    r = _boot(tmp_path, back_rc=2)
    assert r["rc"] == 0 and r["trigger"] == "start R 8 5917\n"
    assert "could not read the buttons" in r["log"]


@pytest.mark.parametrize("kw", [{"conf": "boot_analog=0\n"}, {"conf": None}, {"choice": "9 9\n"}])
def test_back_is_not_checked_when_there_is_nothing_to_skip(tmp_path, kw):
    r = _boot(tmp_path, **kw)
    assert r["disp_args"] is None


def test_back_check_runs_after_validation_and_before_the_trigger():
    func = _shell_func(SUP, "boot_analog_start")
    assert func.index("bad channel") < func.index("UI not bound") < func.index("back_held") < func.index('> "$TRIGGER"')


def test_cold_boot_supervisor_runs_the_vendor_renderer():
    func = _shell_func(SUP, "back_held")
    assert "/vendor/odji_n3_analog_disp" in func and '*":su:"*' in func


def test_the_mode_passes_the_window_and_returns_the_verdict_unchanged():
    assert re.search(r'if \(argc == 3 && !strcmp\(argv\[1\], "--back-held"\)\)\n\s+'
                     r'_exit\(n3_back_hold_wait\(back_down_now, NULL, back_sleep_ms, atoi\(argv\[2\]\), BACK_HOLD_MS\)\);',
                     DISP_CODE)
    hdr = _c_code((SDR / "n3_back_hold.h").read_text(encoding="utf-8"))
    assert re.search(r"#define BACK_HOLD_STEP_MS 100\b", hdr) and re.search(r"#define BACK_HOLD_MS\s+600\b", hdr)
    assert "usleep((useconds_t)ms * 1000u)" in hdr


def test_the_keys_are_back_and_esc_as_the_menu_maps_them():
    hdr = _c_code((SDR / "n3_back_hold.h").read_text(encoding="utf-8"))
    assert "(keys[KEY_BACK / 8] >> (KEY_BACK % 8)) & 1 || (keys[KEY_ESC / 8] >> (KEY_ESC % 8)) & 1" in hdr
    assert "case 158: case 1: *key = MK_BACK;" in MENU   # KEY_BACK = 158, KEY_ESC = 1
    assert "for (int i = 0; i < 4; i++)" in hdr and "return opened ? 0 : -1;" in hdr


def test_renderer_has_the_back_held_mode():
    assert '!strcmp(argv[1], "--back-held")' in DISP
    assert '#include "n3_back_hold.h"' in DISP and "back_down_now, NULL, back_sleep_ms" in DISP
    # the mode runs before any of the renderer's own start-up
    assert DISP.index('"--back-held"') < DISP.index("const char *shm_path = DEFAULT_SHM_PATH;")


HOLD_HARNESS = r"""
#include <stdio.h>
#include <string.h>
#include "n3_back_hold.h"
static const char *g_seq; static int g_i, g_slept;
static int down(void *c) { (void)c; char ch = g_seq[g_i < (int)strlen(g_seq) ? g_i : (int)strlen(g_seq) - 1]; g_i++;
                           return ch == '1' ? 1 : ch == '0' ? 0 : -1; }
static void nap(int ms) { g_slept += ms; }
int main(int argc, char **argv) { g_seq = argv[1]; int w = argc > 2 ? atoi(argv[2]) : 3000;
    int rc = n3_back_hold_wait(down, 0, nap, w, BACK_HOLD_MS); printf("%d %d %d\n", rc, g_i, g_slept); return 0; }
"""


@pytest.fixture(scope="module")
def hold_bin(tmp_path_factory):
    import shutil
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    d = tmp_path_factory.mktemp("hold")
    src = d / "h.c"
    src.write_text("#define N3_BACK_HOLD_NO_DEVICE\n#include <stdlib.h>\n" + HOLD_HARNESS, newline="\n")
    out = d / "h"
    subprocess.run([cc, "-std=c99", "-Wall", "-Werror", "-I", str(SDR), str(src), "-o", str(out)], check=True)
    return out


def _hold(hold_bin, seq, window=3000):
    rc, samples, slept = subprocess.run([str(hold_bin), seq, str(window)], capture_output=True, text=True,
                                        check=True).stdout.split()
    return int(rc), int(samples), int(slept)


def test_hold_of_0_6_s_counts(hold_bin):
    rc, samples, _ = _hold(hold_bin, "1111111")
    assert rc == 0 and samples == 7


def test_a_tap_does_not_count(hold_bin):
    assert _hold(hold_bin, "0110000")[0] == 1
    assert _hold(hold_bin, "111111" + "0")[0] == 1, "0.5 s is still a tap"


def test_a_release_starts_the_count_again(hold_bin):
    assert _hold(hold_bin, "11111011111" + "0")[0] == 1
    assert _hold(hold_bin, "111110" + "1111111")[0] == 0


def test_a_hold_that_starts_late_in_the_window_still_counts(hold_bin):
    assert _hold(hold_bin, "0" * 24 + "1")[0] == 0
    assert _hold(hold_bin, "0" * 25 + "1")[0] == 1, "too late to reach 0.6 s inside 3 s"


def test_the_window_bounds_the_wait(hold_bin):
    rc, samples, slept = _hold(hold_bin, "0")
    assert rc == 1 and samples == 31 and slept == 3000


def test_unreadable_buttons_report_2(hold_bin):
    assert _hold(hold_bin, "x")[0] == 2
    assert _hold(hold_bin, "x0")[0] == 1, "one readable sample is enough to say not held"


def test_a_huge_window_is_capped(hold_bin):
    rc, samples, slept = _hold(hold_bin, "0", window=2147483600)
    assert rc == 1 and slept == 60000


def test_key_read_only_asks_for_the_key_state():
    """The one ioctl is EVIOCGKEY on an input device opened read-only: it changes nothing (and never the LCD)."""
    hdr = re.sub(r"/\*.*?\*/", "", (SDR / "n3_back_hold.h").read_text(encoding="utf-8"), flags=re.S)
    assert hdr.count("ioctl(") == 1 and "ioctl(fd, EVIOCGKEY(sizeof keys), keys)" in hdr
    assert '"/dev/input/event%d"' in hdr and hdr.count("open(") == 1 and "O_RDONLY | O_NONBLOCK | O_CLOEXEC" in hdr
    assert "O_RDWR" not in hdr and "O_WRONLY" not in hdr and "write(" not in hdr


def test_an_older_renderer_is_never_run_for_the_check(tmp_path):
    """An older renderer would take --back-held as an unknown option and start in full at boot."""
    r = _boot(tmp_path, old_renderer=True)
    assert r["disp_args"] is None
    assert r["rc"] == 0 and r["trigger"] == "start R 8 5917\n"
    assert "no BACK check" in r["log"]


# ---- Sessions that end while the goggles stay on (blind review 2026-12-30) ----

def _drop(tmp_path, *, mark=True):
    home = tmp_path / "analog"
    home.mkdir()
    if mark:
        (home / "boot_analog").write_text("", newline="\n")
    script = (f'ANALOG_HOME="{home}"\nBOOT_MARK="$ANALOG_HOME/boot_analog"\n'
              f'log() {{ echo "$1" >> "{tmp_path}/log"; }}\n' + _shell_func(SUP, "boot_mark_drop") +
              'boot_mark_drop "the receiver gave up"\n')
    subprocess.run([_posix_shell(), "-c", script], check=True)
    log = tmp_path / "log"
    return (home / "boot_analog").exists(), (home / "boot_analog.used").exists(), log.read_text() if log.exists() else ""


def test_a_session_that_ends_with_djis_picture_back_drops_the_marker(tmp_path):
    left, used, log = _drop(tmp_path)
    assert not left and used and "the receiver gave up; the next boot starts in DJI's picture" in log


def test_dropping_no_marker_says_nothing(tmp_path):
    assert _drop(tmp_path, mark=False) == (False, False, "")


def test_the_supervisor_drops_the_marker_only_once_djis_ui_is_back():
    loop = SUP_CODE[SUP_CODE.index("SUP_BOOT_ID="):]
    # A start that ended with the UI still up (it may never have stopped it)
    still = loop[loop.index('    log "Analog session ended with UI still bound"'):]
    still = still[:still.index("continue")]
    assert 'boot_mark_drop "session ended with DJI\'s UI still up"' in still
    # The ordinary end: only when the UI is bound again, which it never is at a power-off
    tail = loop[loop.rindex('rm -f "$MENU_SESSION"'):]
    tail = tail[:tail.index("sleep 0.4")]
    assert re.search(r'if \[ "\$\(grep -c 0x1c00 /proc/net/unix 2>/dev/null\)" = 1 \]; then\s+'
                     r'boot_mark_drop "session ended and DJI\'s picture is back"', tail)
    assert SUP_CODE.count("boot_mark_drop ") == 3


def test_a_timed_bench_run_leaves_no_marker():
    start = LAUNCHER_CODE[LAUNCHER_CODE.index('        if [ "$DUR" -gt 0 ] 2>/dev/null; then'):]
    start = start[:start.index("        else\n")]
    after = start[start.index('wait "$!"'):]
    assert after.index("do_stop") < after.index('rm -f "$ANALOG_HOME/boot_analog"')
