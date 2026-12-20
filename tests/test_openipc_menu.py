# SPDX-License-Identifier: GPL-3.0-or-later
"""External RTL8812AU OpenIPC entry in the N3 system menu."""

from __future__ import annotations

from pathlib import Path

import pytest

from openn3display.elf_validate import validate_executable, validate_library
from openn3display.paths import bundled_analog_dir

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "device" / "analog-sdr"


def _text(name: str) -> str:
    return (SRC / name).read_text(encoding="utf-8")


def test_openipc_launcher_runs_the_external_rtl_stack() -> None:
    script = _text("n3_openipc_launcher.sh")
    for token in (
        'DIGITAL_HOME="/data/dji/digital"',
        'RUN_DIR="/data/local/tmp/odji/digital"',
        "/vendor/odji_n3_openipc_rx",
        "/vendor/odji_n3_wifilink_display",
        "/vendor/odji_libsodium.so",
        "--codec h265",
        "--width 1920",
        "--height 1080",
        "--exit-back-hold",
        "--openipc-menu",
        "--stop-file",
        "--no-restore-ui",
        "--control \"$CMD_FILE\"",
        "--status \"$STATUS_FILE\"",
        'LD_PRELOAD="$SODIUM"',
        '900 0 "$CH"',
        "OPENIPC_SESSION_ENDED",
        "OPENIPC_STOPPED",
        'GUARD_LEASE="/data/local/tmp/odji/analog-on"',
        'GUARD_ACK="/data/local/tmp/odji/analog-ack"',
        "guard_enter_menu",
        "guard_leave_menu",
    ):
        assert token in script, token
    assert "s2_rf_switch.sh" not in script
    assert "s2_ap_hook" not in script
    assert "trap cleanup EXIT" in script
    # The menu path never stops the stock UI or the media server.
    for forbidden in ("dji_media_server", "dji.glasses_service 0", "pkill -x dji_glasses"):
        assert forbidden not in script, forbidden


def test_menu_supervisor_handles_openipc_and_restores_ui() -> None:
    src = _text("n3_menu_supervisor.sh")
    at = src.index('if [ "$act" = "openipc" ]; then')
    branch = src[at:src.index("    fi\n    sleep", at)]
    assert '"$DIGITAL_HOME/n3_openipc_launcher.sh" start-menu "$op_ch' in branch
    assert "Digital is not installed" in branch
    assert "stop_glasses_clean" not in branch
    assert "dji.media_server" not in branch
    assert "CMD_STOP" not in branch and "CMD_START" not in branch
    assert "launch_glasses_with_menu_once" not in branch
    assert branch.rindex('rm -f "$MENU_SESSION"') > branch.index("start-menu")
    # The analog path remains intact and still restores through the same helper.
    assert 'log "Menu triggered Analog:' in src


@pytest.mark.parametrize("name", ["n3_openipc_rx", "n3_wifilink_display"])
def test_openipc_menu_binaries_are_valid_arm64_executables(name: str) -> None:
    report = validate_executable(bundled_analog_dir() / name)
    assert report.machine == 183 and report.size_bytes > 0


def test_openipc_libsodium_is_a_valid_shared_library() -> None:
    report = validate_library(bundled_analog_dir() / "odji_libsodium.so", require_entry=False)
    assert report.machine == 183 and report.size_bytes > 0


def test_video0_receiver_back_exit_is_opt_in() -> None:
    src = (ROOT / "device" / "video0-rx" / "n3_video0_rx.c").read_text(encoding="utf-8")
    assert '#define BACK_HOLD_US 1200000ULL' in src
    assert '"--exit-back-hold"' in src and '"--stop-file"' in src
    assert '"--openipc-menu"' in src
    assert "Back held >=1.2s: exiting OpenIPC/VIDEO0" in src
    assert "if (exit_back_hold && !openipc_menu)" in src
    # PC streaming defaults must not gain button handling.
    assert "int exit_back_hold = 0;" in src


def test_openipc_reuses_the_analog_menu_and_nv12_compositor() -> None:
    menu = _text("n3_menu.h")
    assert "MENU_ANALOG, MENU_OPENIPC" in menu
    assert "menu_init_openipc" in menu and "MENU_OPENIPC_CHANNELS" in menu
    ui = _text("n3_ui_draw.h")
    assert "static void ui_compose(" in ui and "ui_argb" not in ui
    assert "MENU_OPENIPC" in ui and '"Leave OpenIPC?"' in ui
    assert "char detail[OPENIPC_DETAIL_ROWS][48];" in ui
    rx = (ROOT / "device" / "video0-rx" / "n3_video0_rx.c").read_text(encoding="utf-8")
    for token in ("menu_init_openipc", "menu_stick", "ui_draw", "ui_compose",
                  "openipc_compose_nv12", "openipc_overlay_frame", "openipc_present_placeholder",
                  "OPENIPC_STATUS_PATH", "OPENIPC_CMD_PATH", "openipc_guard_tick",
                  "openipc_channel_set"):
        assert token in rx, token
    # N3's physical omc_keys directions are inverted; keep that mapping local
    # to the OpenIPC host so the shared Analog state machine stays unchanged.
    for case, target in (("KEY_UP", "MK_DOWN"), ("KEY_DOWN", "MK_UP"),
                         ("KEY_LEFT", "MK_RIGHT"), ("KEY_RIGHT", "MK_LEFT")):
        assert f"case {case}: *key = {target}; return 1;" in rx
