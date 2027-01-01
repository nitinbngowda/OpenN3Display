# SPDX-License-Identifier: GPL-3.0-or-later
"""Native LK loader (n3_lk_load): the default on N3, fallback to the shell path, bundle plumbing.

The loader's own logic is covered by test_n3_lk_load.c (suite "lk_load" in test_analog_native.py)."""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from openn3display import analog as analog_mod
from openn3display.analog import ANALOG_FILES, MENU_BINARIES, AnalogController, bundled_analog_dir
from test_wave4_lifecycle import ROOT, _func, _read, _run_sh

HEADER = ROOT / "n3_lk_load.h"


BOOT = "11111111-2222-3333-4444-555555555555"


def _gate_script(ctx: str, prod: str, body: str, *, ui: int = 0) -> str:
    rf = _read("s2_rf_switch.sh")
    funcs = "".join(_func(rf, f) for f in ("native_loader_wanted", "native_lk_mark_failed", "lk_stage_native", "stage_radio"))
    return f"""set -u
LK_LOADER=./n3_lk_load
NATIVE_LK_OFF=./no_native_loader
NATIVE_LK_FAILED=./native_loader.failed
ANALOG_HOME=.
FW_BASE=/fw
CUR_CTX='{ctx}'
prod='{prod}'
resets=0
NATIVE_USED=0
popup_set() {{ :; }}
log_msg() {{ echo "LOG $1"; }}
fail_and_revert() {{ echo "REVERT $1"; return 1; }}
ui_bound() {{ [ {ui} = 1 ]; }}
enter_lk() {{ resets=$((resets + 1)); lk_node=/dev/bus/usb/001/00$resets; echo "RESET $lk_node"; }}
lk_stage_shell() {{ echo "SHELL $lk_node"; }}
chmod +x ./n3_lk_load 2>/dev/null
""" + funcs.replace("/proc/sys/kernel/random/boot_id", "./boot_id") + body


def _loader(tmp: Path, rc: int = 0) -> None:
    (tmp / "boot_id").write_bytes(f"{BOOT}\n".encode())
    (tmp / "n3_lk_load").write_bytes(
        f'#!/bin/sh\necho "$*" >> ./args\necho "line one"\necho "ERROR {rc}: why"\nexit {rc}\n'.encode())


@pytest.mark.parametrize(("ctx", "prod", "binary", "off", "failed", "native"), [
    ("u:r:su:s0", "e3t_zv300", True, False, None, True),                # PC start: the default
    ("u:r:su:s0", "e3t_zv300", True, True, None, False),                # opt-out file
    ("u:r:su:s0", "e3t_zv300", True, False, BOOT, False),               # failed since power-on
    ("u:r:su:s0", "e3t_zv300", True, False, "an-older-boot", True),
    ("u:r:su:s0", "e3t_zv300", False, False, None, False),
    ("u:r:su:s0", "e3t_zv902", True, False, None, False),
    ("u:r:start_dji_system:s0", "e3t_zv300", True, False, None, True),  # menu start after a power-on
    ("u:r:start_dji_system:s0", "e3t_zv300", False, False, None, False),  # menu installed before the copy existed
    ("u:r:start_dji_system:s0", "e3t_zv300", True, False, BOOT, False),
    ("u:r:dji_services:s0", "e3t_zv300", True, False, None, True),
])
def test_native_loader_is_the_default_on_n3(
        tmp_path: Path, ctx: str, prod: str, binary: bool, off: bool, failed: str | None, native: bool) -> None:
    _loader(tmp_path)
    if not binary:
        (tmp_path / "n3_lk_load").unlink()
    if off:
        (tmp_path / "no_native_loader").touch()
    if failed:
        (tmp_path / "native_loader.failed").write_bytes(f"{failed}\n".encode())
    out = _run_sh(_gate_script(ctx, prod, "stage_radio; echo RC=$?\n"), tmp_path).stdout.decode()
    assert (tmp_path / "args").exists() is native
    assert ("SHELL /dev/bus/usb/001/001" in out) is not native
    assert out.count("RESET") == 1 and "REVERT" not in out and out.endswith("RC=0\n")


@pytest.mark.parametrize("rc", [3, 4, 5, 6, 7, 8, 9, 137])
def test_loader_failure_falls_back_in_the_same_start(tmp_path: Path, rc: int) -> None:
    _loader(tmp_path, rc)
    res = _run_sh(_gate_script("u:r:su:s0", "e3t_zv300", "stage_radio; echo RC=$?\nstage_radio; echo RC=$?\n"), tmp_path)
    out = res.stdout.decode()
    # First start: loader, then a fresh reset and the shell path on the new node. Second start: shell only.
    assert [ln for ln in out.splitlines() if not ln.startswith("LOG")] == [
        "RESET /dev/bus/usb/001/001", "RESET /dev/bus/usb/001/002", "SHELL /dev/bus/usb/001/002", "RC=0",
        "RESET /dev/bus/usb/001/003", "SHELL /dev/bus/usb/001/003", "RC=0"]
    assert (tmp_path / "args").read_text().splitlines() == ["--node /dev/bus/usb/001/001 --home . --fw-base /fw"]
    assert (tmp_path / "native_loader.failed").read_text().strip() == BOOT
    assert "LOG lk_load: line one" in out and f"(exit {rc})" in out
    # The PC app reads "ERROR:" or "ABORT:" in the start log as a failed start (AnalogController.start_analog).
    assert not re.search(r"\b(?:ERROR|ABORT):", out)


def test_no_second_reset_while_the_ui_is_bound(tmp_path: Path) -> None:
    _loader(tmp_path, 3)
    out = _run_sh(_gate_script("u:r:su:s0", "e3t_zv300", "stage_radio; echo RC=$?\n", ui=1), tmp_path).stdout.decode()
    assert out.count("RESET") == 1 and "SHELL" not in out
    assert "REVERT" in out and out.endswith("RC=1\n")


def test_a_failed_bootrom_stage_ends_the_start(tmp_path: Path) -> None:
    _loader(tmp_path, 6)
    body = "enter_lk() { echo RESET; fail_and_revert brload; return 1; }\nstage_radio; echo RC=$?\n"
    out = _run_sh(_gate_script("u:r:su:s0", "e3t_zv300", body), tmp_path).stdout.decode()
    assert out == "RESET\nREVERT brload\nRC=1\n" and not (tmp_path / "args").exists()


@pytest.mark.parametrize(("native", "finish", "marked"), [(True, 0, False), (True, 1, True), (False, 1, False)])
def test_radio_that_never_comes_up_turns_the_loader_off(tmp_path: Path, native: bool, finish: int, marked: bool) -> None:
    """The loader reported success but the hooked AP did not answer: the next start uses the shell path."""
    _loader(tmp_path)
    if not native:
        (tmp_path / "no_native_loader").touch()
    setup = _func(_read("s2_rf_switch.sh"), "cmd_setup")
    tail = "cmd_tail() {\n" + setup[setup.index("    stage_radio || return 1"):]
    body = f"setup_finish() {{ echo FINISH; return {finish}; }}\n{tail}cmd_tail; echo RC=$?\n"
    out = _run_sh(_gate_script("u:r:su:s0", "e3t_zv300", body), tmp_path).stdout.decode()
    assert out.count("FINISH") == 1 and out.endswith(f"RC={finish}\n")
    assert (tmp_path / "native_loader.failed").exists() is marked


def test_setup_stages_then_runs_the_shared_finish() -> None:
    rf = _read("s2_rf_switch.sh")
    enter = _func(rf, "enter_lk")
    order = ["pulse_gpio0_reset", "find_usb_devnode 2ca3 0040 8000", "brload ", "find_usb_devnode 18d1 d00d 8000"]
    pos = [enter.index(tok) for tok in order]
    assert pos == sorted(pos)
    assert 'NATIVE_LK_OFF="$ODJI_DIR/no_native_loader"' in rf
    assert 'NATIVE_LK_FAILED="$ODJI_DIR/native_loader.failed"' in rf
    assert "use_native_loader" not in rf


def _shell_writes() -> list[tuple[int, int]]:
    """Every fixed `mw ADDR VALUE` of the N3 branch of lk_stage_shell."""
    stage = _func(_read("s2_rf_switch.sh"), "lk_stage_shell")
    n3 = stage[stage.index('lk_send_cmd "mw 0x71047e30'):]
    return [(int(a, 16), int(v, 16)) for a, v in re.findall(r'"mw (0x[0-9a-f]{8}) (0x[0-9a-f]{8})"', n3)]


def test_loader_carries_the_same_words_as_the_shell_path() -> None:
    header = HEADER.read_text(encoding="utf-8")
    words = {int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", header)}
    writes = _shell_writes()
    assert len(writes) >= 28
    stub = 0x73068000
    qstub = 0x73068040
    qlen = 4 * 15     # the 4R stub with its request-word gate and literal
    for addr, value in writes:
        if stub <= addr < stub + 48 or qstub <= addr < qstub + qlen:
            assert value in words, hex(addr)      # body table, addresses are computed
        else:
            assert addr in words and (value in words or value == 0), hex(addr)
    body = re.search(r"LK_STUB_BODY\[12\] = \{(.*?)\}", header, re.S)
    assert body
    assert [int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", body[1])] == \
        [v for a, v in writes if stub <= a < stub + 48]
    qbody = re.search(r"LK_QUAD_BODY\[LK_QUAD_WORDS\] = \{(.*?)\}", header, re.S)
    assert qbody and "#define LK_QUAD_WORDS    15u" in header
    qwords = [int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", qbody[1])]
    assert qwords == [v for a, v in writes if qstub <= a < qstub + qlen]
    assert [a for a, v in writes if qstub <= a < qstub + qlen] == [qstub + 4 * k for k in range(15)]
    assert qwords[-1] == 0x2004FFF4                     # the literal: L1C's view of the request word
    # The shell clears the request word (AP 0x7124fff4) before any stub word goes in, as the loader does.
    order = [a for a, _ in writes]
    assert (0x7124FFF4, 0) in writes and order.index(0x7124FFF4) < order.index(qstub)
    assert "#define LK_QUAD_FLAG     0x7124fff4u" in header


def test_quick_dc_word_only_clears_the_switch_bit() -> None:
    """Decodes both words: stock copies the switch into bit 29 of r3, ours clears the same bit of the same register."""
    header = HEADER.read_text(encoding="utf-8")

    def value(name: str) -> int:
        found = re.search(rf"#define {name}\s+0x([0-9a-f]{{8}})u", header)
        assert found
        return int(found[1], 16)

    def bitfield(word: int) -> tuple[int, int, int, int]:
        first, second = word & 0xFFFF, word >> 16
        assert first & 0xFFF0 == 0xF360 and second & 0x8020 == 0      # BFI, or BFC when Rn is 15
        return first & 15, second >> 8 & 15, second >> 12 << 2 | second >> 6 & 3, second & 31   # Rn, Rd, lsb, msb

    assert bitfield(value("LK_QUICK_DC_STOCK")) == (14, 3, 29, 29)
    assert bitfield(value("LK_QUICK_DC_OFF")) == (15, 3, 29, 29)

    # Same address, words, order and opt-out in the shell path: the stock word is checked before the write.
    stage = _func(_read("s2_rf_switch.sh"), "lk_stage_shell")
    part = stage[stage.index("no_quick_dc_off"):]
    at = [part.index(tok) for tok in ('"dw 0x710152c8 1"', '-qi "735df36e"', '"mw 0x710152c8 0x735df36f"', '-qi "735df36f"')]
    assert at == sorted(at) and value("LK_QUICK_DC") == 0x710152C8
    loader = (ROOT / "n3_lk_load.c").read_text(encoding="utf-8")
    assert '"/data/local/tmp/odji/no_quick_dc_off"' in loader


def _thumb(words: list[int]) -> list[int]:
    return [h for w in words for h in (w & 0xFFFF, w >> 16)]


def test_quad_stub_is_gated_on_the_request_word() -> None:
    """Decodes the 4R stub by hand: the RX/5.8 GHz checks as before, then the request word decides, and r0 and
    phy_ant are written only after it. Every path ends in the stock veneer to map_rx_ant_to_rxdfe (0x000264fd)."""
    header = HEADER.read_text(encoding="utf-8")
    qbody = re.search(r"LK_QUAD_BODY\[LK_QUAD_WORDS\] = \{(.*?)\}", header, re.S)
    h = _thumb([int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", qbody[1])])
    base = 0x73068040
    at = lambda a: (a - base) // 2                      # noqa: E731

    def b_target(addr: int, hw: int) -> int:           # 16-bit conditional branch (T1)
        off = hw & 0xFF
        return addr + 4 + 2 * (off - 256 if off & 0x80 else off)

    assert h[at(0x73068040)] == 0x2B02                  # cmp r3, #2
    assert h[at(0x73068042)] & 0xFF00 == 0xD100 and b_target(0x73068042, h[at(0x73068042)]) == 0x7306806C
    assert h[at(0x73068044):at(0x73068048)] == [0xF5B2, 0x6F00]   # cmp.w r2, #0x800
    assert h[at(0x73068048)] & 0xFF00 == 0xD300 and b_target(0x73068048, h[at(0x73068048)]) == 0x7306806C
    assert h[at(0x7306804A)] == 0xB430                  # push {r4, r5}
    ldr = h[at(0x7306804C)]                             # ldr r4, [pc, #imm8*4]
    assert ldr & 0xFF00 == 0x4C00 and ((0x7306804C + 4) & ~3) + 4 * (ldr & 0xFF) == 0x73068078
    assert h[at(0x7306804E)] == 0x6824                  # ldr r4, [r4]
    cbz = h[at(0x73068050)]                             # cbz r4, done
    assert cbz & 0xFD07 == 0xB104
    assert 0x73068050 + 4 + 2 * ((cbz >> 3) & 0x1F) + 64 * ((cbz >> 9) & 1) == 0x7306806A
    assert h[at(0x73068052)] == 0x9C02 and h[at(0x73068054)] == 0x2004   # ldr r4, [sp, #8]; movs r0, #4
    assert h[at(0x7306806A)] == 0xBC30                  # pop {r4, r5}
    assert h[at(0x7306806C):at(0x73068076)] == [0xF246, 0x4CFD, 0xF2C0, 0x0C02, 0x4760]   # ip = 0x000264fd; bx ip
    # nothing writes r0 or memory before the gate
    assert all(x not in h[:at(0x73068052)] for x in (0x2004, 0xF804))


def test_loader_stages_the_same_images_in_the_same_order() -> None:
    stage = _func(_read("s2_rf_switch.sh"), "lk_stage_shell")
    shell = re.findall(r'"(modem-[a-z0-9_-]+):([^"]+)"', stage)
    loader = re.findall(r'\{ "(modem-[a-z0-9_-]+)",\s+"([^"]+)",\s+(\d) \}', HEADER.read_text(encoding="utf-8"))
    assert len(shell) == len(loader) == 12
    place = {"$FW_BASE": "0", "$FW_SUB": "1", "/cali/sdr/nvram": "2"}
    assert [(p, f.rsplit("/", 1)[1], place[f.rsplit("/", 1)[0]]) for p, f in shell] == loader


def test_loader_matches_the_compatibility_profile() -> None:
    import json

    compat = json.loads((ROOT.parent / "compatibility.json").read_text(encoding="utf-8"))["targets"]["e3t_zv300"]
    sig, header = compat["memory_signatures"], HEADER.read_text(encoding="utf-8").lower()
    for key in ("omc_check", "l1c_band4_check", "l1c2_mute_lock_check", "l1c2_zero_seize_check"):
        assert f"{int(sig[key]['addr'], 16):08x}u" in header and sig[key]["expected"] + "u" in header, key
    main = _read("n3_lk_load.c")
    assert '"e3t_zv300"' in main and f'"{compat["supported_firmware"][0]}"' in main


def test_loader_never_writes_files_or_resets_the_radio() -> None:
    src = _read("n3_lk_load.c") + HEADER.read_text(encoding="utf-8")
    assert not re.search(r"O_WRONLY|O_CREAT|, \"w[be+]*\"|rename\(|unlink\(|system\(|popen\(|gpio/|setenforce|burn_otp", src)
    # The only things opened for writing are the console and the radio's USB node.
    assert re.findall(r"open\(([^,]+), O_RDWR", src) == ["node", '"/dev/ttyS1"']
    main = src[src.index("int main("):]
    order = ["check_profile()", "load_job(", "if (check)", "ui_bound()", "open_uart(", "open_fastboot(", "lk_run("]
    pos = [main.index(t) for t in order]
    assert pos == sorted(pos)


def _loader_path(ctx: str, tmp: Path) -> str:
    """LK_LOADER as the script sets it in this SELinux context."""
    rf = _read("s2_rf_switch.sh")
    head = rf[rf.index('ANALOG_HOME="/data/dji/analog"'):rf.index('POPUP_FILE=')]
    head = re.sub(r'CUR_CTX="\$\(.*?\)"', f"CUR_CTX='{ctx}'", head)
    return _run_sh(head + 'echo "$LK_LOADER"\n', tmp).stdout.decode().strip()


def test_loader_runs_from_where_the_context_may_execute(tmp_path: Path) -> None:
    # su may not execute /vendor/odji_*; after a power-on the menu's scripts may not execute /data.
    assert _loader_path("u:r:su:s0", tmp_path) == "/data/dji/analog/n3_lk_load"
    for ctx in ("u:r:start_dji_system:s0", "u:r:dji_services:s0"):
        assert _loader_path(ctx, tmp_path) == "/vendor/odji_n3_lk_load"


def test_loader_ships_in_the_bundle_and_in_the_menu_set() -> None:
    assert "n3_lk_load" in ANALOG_FILES and MENU_BINARIES["n3_lk_load"] == "odji_n3_lk_load"
    data = (bundled_analog_dir() / "n3_lk_load").read_bytes()
    assert data[:4] == b"\x7fELF" and data[18:20] == b"\xb7\x00"  # AArch64


def test_install_puts_the_checksum_list_next_to_the_loader(ctl: AnalogController, goggles) -> None:
    failed = goggles.path("/data/local/tmp/odji/native_loader.failed")
    failed.touch()
    assert ctl.install_bundle(enable_boot_sync=False)[0]
    home = goggles.path(analog_mod.DEVICE_ANALOG_HOME)
    for name in ("SHA256SUMS.txt", "n3_lk_load"):
        assert (home / name).read_bytes() == (bundled_analog_dir() / name).read_bytes()
    # A new bundle gets a new try with the native loader.
    assert not failed.exists()
