# SPDX-License-Identifier: GPL-3.0-or-later
"""Mocked unit tests for DeviceController and StreamWorker safety invariants."""

from __future__ import annotations

import hashlib
from pathlib import Path
import subprocess
import sys
import pytest

from openn3display.config import StreamConfig
from openn3display.device import DEVICE_LAUNCHER, DEVICE_SCRATCH, DeviceController
from openn3display.streamer import StreamWorker


def _cp(rc: int = 0, stdout: str = "", stderr: str = "") -> subprocess.CompletedProcess:
    return subprocess.CompletedProcess(args=["adb"], returncode=rc, stdout=stdout, stderr=stderr)


def test_stop_stock_ui_restores_on_rm_failure(monkeypatch):
    cfg = StreamConfig()
    dev = DeviceController(cfg)
    cmds: list[str] = []

    def fake_shell(cmd: str, timeout: float = 20.0):
        cmds.append(cmd)
        if cmd == "getprop init.svc.dji_glasses":
            return _cp(0, "stopped\n")
        if cmd.startswith("rm -f "):
            return _cp(1, "", "Permission denied")
        return _cp(0, "")

    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr("time.sleep", lambda _s: None)

    ok, msg = dev.stop_stock_ui()
    assert ok is False
    assert "stock UI restored" in msg
    assert "setprop dji.glasses_service 1" in cmds


@pytest.mark.parametrize(
    "mount_line,expected_ro",
    [
        ("/dev/block/mmcblk0p15 on /vendor type ext4 (ro,seclabel,relatime)", True),
        ("/dev/block/mmcblk0p15 /vendor ext4 ro,seclabel,relatime 0 0", True),
        ("/dev/block/mmcblk0p15 /vendor ext4 ro,relatime 0 0", True),
        ("/dev/block/mmcblk0p15 on /vendor type ext4 (rw,seclabel,relatime)", False),
        ("/dev/block/mmcblk0p15 /vendor ext4 rw,seclabel,relatime 0 0", False),
    ],
)
def test_vendor_ro_detection_variants(monkeypatch, mount_line: str, expected_ro: bool):
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "ping_host", lambda host=None: True)
    monkeypatch.setattr(
        dev,
        "shell",
        lambda cmd, timeout=15.0: _cp(0, f"PROP=1\nSVC=running\nMB=1\nLISTEN=0\nVMOUNT={mount_line}\n"),
    )
    st = dev.query_status()
    assert st.vendor_is_ro is expected_ro


def test_sync_launcher_creates_dir_and_pushes_lf(monkeypatch, tmp_path: Path):
    crlf_sh = tmp_path / "run_pcd_exp.sh"
    crlf_sh.write_bytes(b"#!/system/bin/sh\r\necho hi\r\n")
    want_hash = hashlib.sha256(b"#!/system/bin/sh\necho hi\n").hexdigest()

    dev = DeviceController(StreamConfig())
    monkeypatch.setattr("openn3display.device.bundled_launcher_sh", lambda: crlf_sh)

    shell_cmds: list[str] = []
    pushed_bytes: list[bytes] = []

    def fake_shell(cmd: str, timeout: float = 20.0):
        shell_cmds.append(cmd)
        if cmd.startswith("sha256sum "):
            return _cp(0, "")
        if cmd.startswith("chmod 755 "):
            return _cp(0, f"{want_hash}  {DEVICE_LAUNCHER}\n")
        return _cp(0, "")

    def fake_adb(*args: str, timeout: float = 20.0):
        if args and args[0] == "push":
            pushed_bytes.append(Path(args[1]).read_bytes())
        return _cp(0, "1 file pushed")

    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr(dev, "adb", fake_adb)

    ok, msg = dev.sync_launcher_script()
    assert ok is True, msg
    assert shell_cmds[0].startswith(f"mkdir -p {DEVICE_SCRATCH}")
    assert len(pushed_bytes) == 1
    assert b"\r\n" not in pushed_bytes[0]
    assert hashlib.sha256(pushed_bytes[0]).hexdigest() == want_hash


def test_stream_worker_cleans_up_on_bad_csv_path(tmp_path: Path):
    # Passing a directory as csv_log_path triggers IsADirectoryError/PermissionError before socket/Popen
    cfg = StreamConfig(encoder_mode="testsrc2", csv_log_path=str(tmp_path), duration_sec=1.0)
    worker = StreamWorker(cfg, dry_run_enc=True)
    with pytest.raises(OSError):
        worker.run()
    assert worker._proc is None
    assert worker._sock is None


def test_enable_adb_session_already_active(monkeypatch):
    dev = DeviceController(StreamConfig())
    called_rce: list[str] = []
    monkeypatch.setattr(dev, "shell", lambda cmd, timeout=5.0: _cp(0, "uid=0(root) gid=0(root)\n"))
    monkeypatch.setattr(dev, "run_in_dji_services", lambda cmd, timeout=30.0: (called_rce.append(cmd), (0, ""))[1])
    ok, msg = dev.enable_adb_session()
    assert ok is True
    assert "already active" in msg
    assert called_rce == []


def test_enable_adb_session_cold_boot_triggers_and_polls(monkeypatch):
    dev = DeviceController(StreamConfig())
    calls = {"id": 0}
    rce_cmds: list[str] = []

    def fake_shell(cmd: str, timeout: float = 5.0):
        calls["id"] += 1
        # 1st call: not connected; 2nd call: still booting; 3rd call: uid=0 ready
        if calls["id"] < 3:
            return _cp(1, "", "error: no devices/emulators found")
        return _cp(0, "uid=0(root) gid=0(root)\n")

    def fake_rce(cmd: str, timeout: float = 20.0):
        rce_cmds.append(cmd)
        # Simulate expected USB disconnect (Errno 32) when sys.usb.config toggles through `none`
        raise RuntimeError("bulk IN 0x85: [Errno 32] Pipe error")

    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr(dev, "run_in_dji_services", fake_rce)
    monkeypatch.setattr("time.sleep", lambda _s: None)

    ok, msg = dev.enable_adb_session(timeout_sec=5.0)
    assert ok is True
    assert "session-only" in msg
    assert len(rce_cmds) == 1
    assert "sys.usb.config none" in rce_cmds[0]


def test_ping_host_swallows_timeout(monkeypatch):
    dev = DeviceController(StreamConfig())

    def raise_timeout(*a, **kw):
        raise subprocess.TimeoutExpired(cmd="ping", timeout=5)

    monkeypatch.setattr(dev, "_run", raise_timeout)
    assert dev.ping_host() is False


def test_restore_stock_ui_surfaces_setprop_failure(monkeypatch):
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "shell", lambda cmd, timeout=20.0: _cp(1, "", "adb offline"))
    ok, msg = dev.restore_stock_ui(timeout_sec=1.0, stability_sec=0.0)
    assert ok is False
    assert "setprop dji.glasses_service 1 failed" in msg


def test_cli_stream_validates_config():
    from openn3display.cli import main as cli_main

    rc = cli_main(["stream", "--port", "99999", "--dry-run-enc"])
    assert rc == 2


def test_elf_validate_bundled_mod_ok():
    from openn3display.elf_validate import EM_AARCH64, validate_library
    from openn3display.paths import bundled_mod_so

    rep = validate_library(bundled_mod_so(), require_entry=True)
    assert rep.machine == EM_AARCH64
    assert rep.entry_found is True
    assert rep.size_bytes > 0


def test_elf_validate_rejects_bad_inputs():
    import struct
    from openn3display.elf_validate import ElfValidationError, validate_bytes

    with pytest.raises(ElfValidationError, match="not an ELF"):
        validate_bytes(b"not an elf" + b"\x00" * 64)

    # ELF64 LE x86_64 (machine=62) ET_DYN should be rejected
    bad_arch = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01" + b"\x00" * 9,
        3,
        62,
        1,
        0,
        0,
        0,
        0,
        64,
        56,
        0,
        64,
        0,
        0,
    )
    with pytest.raises(ElfValidationError, match="AArch64"):
        validate_bytes(bad_arch)


def test_config_rejects_nan_and_inf_durations():
    for bad in (float("nan"), float("inf"), -float("inf")):
        with pytest.raises(ValueError, match="finite"):
            StreamConfig(duration_sec=bad).validate()
        with pytest.raises(ValueError, match="finite"):
            StreamConfig(listen_timeout_sec=bad).validate()


def test_split_aus_bounds_junk_without_aud():
    from openn3display.streamer import AUD, split_aus

    buf = bytearray(b"junk" * 10000)
    assert split_aus(buf, flush=False) == []
    assert len(buf) == len(AUD) - 1
    assert split_aus(buf, flush=True) == []
    assert len(buf) == 0


def test_validate_executable_accepts_prebuilt_video0_rx_and_rejects_junk():
    from openn3display.elf_validate import ElfValidationError, validate_executable, validate_executable_bytes
    from openn3display.paths import bundled_video0_rx

    rep = validate_executable(bundled_video0_rx())
    assert rep.machine == 183
    assert rep.size_bytes > 4096

    with pytest.raises(ElfValidationError):
        validate_executable_bytes(b"not an elf binary" * 8)


def test_sync_video0_binary_rejects_manifest_sha_mismatch(monkeypatch, tmp_path):
    from openn3display import device as device_mod
    from openn3display.paths import bundled_video0_rx

    fake_bin = tmp_path / "n3_video0_rx"
    fake_bin.write_bytes(bundled_video0_rx().read_bytes())
    (tmp_path / "SHA256SUMS.txt").write_text("0" * 64 + "  n3_video0_rx\n", encoding="utf-8")

    monkeypatch.setattr(device_mod, "bundled_video0_rx", lambda: fake_bin)
    dev = DeviceController(StreamConfig())
    ok, msg = dev.sync_video0_binary()
    assert ok is False
    assert "manifest SHA-256 mismatch" in msg


def test_stop_video0_receiver_verifies_exit_after_sigkill(monkeypatch):
    dev = DeviceController(StreamConfig())
    calls: list[str] = []

    def fake_shell(cmd: str, timeout: float = 15.0):
        calls.append(cmd)
        if "pgrep -x n3_video0_rx" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "1234\n", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr("openn3display.device.time.sleep", lambda _s: None)
    # Advance monotonic clock fast so both 2s deadlines expire quickly
    t = [0.0]

    def fast_mono():
        t[0] += 0.7
        return t[0]

    monkeypatch.setattr("openn3display.device.time.monotonic", fast_mono)
    assert dev._stop_video0_receiver() is False
    assert any("pkill -9 -x n3_video0_rx" in c for c in calls)


def test_start_receiver_video0_detects_early_process_exit(monkeypatch):
    cfg = StreamConfig(receiver_backend="video0", auto_enable_adb=False, listen_timeout_sec=20.0)
    dev = DeviceController(cfg)
    launches: list[str] = []
    monkeypatch.setattr(dev, "sync_video0_binary", lambda: (True, "ok"))
    monkeypatch.setattr(dev, "stop_stock_ui", lambda: (True, "stopped"))
    monkeypatch.setattr(dev, "_stop_video0_receiver", lambda: True)
    restored = []
    monkeypatch.setattr(dev, "restore_stock_ui", lambda stability_sec=0.0: (restored.append(True) or True, "up"))

    def fake_shell(cmd: str, timeout: float = 15.0):
        if "nohup" in cmd:
            launches.append(cmd)
            return subprocess.CompletedProcess(["adb"], 0, "", "")
        if "/proc/net/tcp" in cmd:
            return subprocess.CompletedProcess(["adb"], 1, "", "")
        if "pgrep -x n3_video0_rx" in cmd:
            return subprocess.CompletedProcess(["adb"], 1, "", "")
        if "tail -n 20" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "vdec open failed", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr("openn3display.device.time.sleep", lambda _s: None)
    t = [0.0]

    def fast_mono():
        t[0] += 1.0
        return t[0]

    monkeypatch.setattr("openn3display.device.time.monotonic", fast_mono)
    monkeypatch.setattr("openn3display.stream_checks.run_checks", lambda *_a: (True, ""))
    ok, msg = dev.start_receiver()
    assert ok is False
    assert "exited before LISTEN" in msg
    assert "vdec open failed" in msg
    assert restored == [True]
    assert len(launches) == 1
    assert "--codec h265" not in launches[0] and "--openipc-menu" not in launches[0]


def _boot(tmp_path, *, ends_after=None, clears_at=(0,), uninstall_at=None):
    """Run the trigger part of persist.sh. upgrade_test clears its files at the given seconds.

    ends_after: the power goes off after this many seconds. Returns True if the next boot is armed.
    """
    import re

    from openn3display.device import PERSIST_SCRIPT
    from test_wave4_lifecycle import _run_sh

    up = tmp_path / "up"
    up.mkdir(exist_ok=True)
    (up / "persist.sh").touch()
    part = PERSIST_SCRIPT[PERSIST_SCRIPT.index("# 1)"):PERSIST_SCRIPT.index("# 2)")]
    part = part.replace("/cache/upgrade_test/", "./up/").replace(">/dev/null 2>&1 </dev/null &", "")
    # The stored command has to keep its real path.
    part = re.sub(r'CMD="[^"]*"', 'CMD="/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"', part)
    clear = "rm -f ./up/UP_INFO_BLK_UP_TEST_SAVED_CMD; : > ./up/upgrade_info"
    script = f"""BOOT=1; T=0
log() {{ echo "$1" >> ./log; }}
sync() {{ :; }}
busybox() {{ "$@"; }}
tick() {{
    case " {' '.join(map(str, clears_at))} " in *" $T "*) {clear} ;; esac
    [ "$T" != "{uninstall_at}" ] || rm -f ./up/*
    [ "$T" != "{ends_after}" ] || exit 9
}}
sleep() {{ n=$1; while [ $n -gt 0 ]; do T=$((T + 1)); tick; n=$((n - 1)); done; }}
tick
""" + part
    _run_sh(script, tmp_path)
    cmd, info = up / "UP_INFO_BLK_UP_TEST_SAVED_CMD", up / "upgrade_info"
    return (
        cmd.is_file() and cmd.read_bytes() == b"/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"
        and info.read_bytes() == b"upgrade_tag:client_saved_cmd_size\nvalue:0x3c\n"
    )


def test_persist_trigger_survives_a_short_boot(tmp_path):
    # 2026-12-15: boot 313 ended before the 8 s wait was over, so boot 314 had no ADB and no menu.
    assert _boot(tmp_path, ends_after=2)
    assert _boot(tmp_path)


@pytest.mark.parametrize("clears_at", [(0,), (1,), (3,), (9,), (0, 2, 5)])
def test_persist_trigger_is_set_again_whenever_it_is_cleared(tmp_path, clears_at):
    assert _boot(tmp_path, clears_at=clears_at)


def test_persist_gives_up_after_repeated_short_boots(tmp_path):
    # A start that keeps failing has to end in a stock boot, as with the 8 s wait.
    assert [_boot(tmp_path, ends_after=3) for _ in range(4)] == [True, True, True, False]


def test_persist_full_boot_resets_the_short_boot_count(tmp_path):
    for _ in range(3):
        assert _boot(tmp_path, ends_after=3) and _boot(tmp_path)


def test_persist_does_not_come_back_after_an_uninstall(tmp_path):
    assert not _boot(tmp_path, uninstall_at=4)


def test_persistent_root_install_check_and_uninstall(monkeypatch, tmp_path):
    cfg = StreamConfig(auto_enable_adb=False)
    dev = DeviceController(cfg)
    armed_state = {"armed": False}
    dji_cmds: list[str] = []

    def fake_adb(*args: str, timeout: float = 15.0):
        return subprocess.CompletedProcess(["adb", *args], 0, "", "")

    def fake_shell(cmd: str, timeout: float = 15.0):
        if "ro.product.device" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "DEV=e3t_zv300\nFW1=01.00.0900\n", "")
        if "cat /data/local/tmp/odji/pchk_" in cmd:
            txt = "ARMED\n" if armed_state["armed"] else "NO\n"
            return subprocess.CompletedProcess(["adb"], 0, txt, "")
        if "tail -n 3 /data/local/tmp/odji/persist.log" in cmd:
            return subprocess.CompletedProcess(["adb"], 0, "persist_ran_boot_225\n", "")
        return subprocess.CompletedProcess(["adb"], 0, "", "")

    def fake_dji(cmd: str, timeout: float = 15.0):
        dji_cmds.append(cmd)
        if "UP_INFO_BLK_UP_TEST_SAVED_CMD" in cmd and "cp " in cmd:
            armed_state["armed"] = True
        if "rm -f" in cmd:
            armed_state["armed"] = False
        return 0, ""

    monkeypatch.setattr(dev, "adb", fake_adb)
    monkeypatch.setattr(dev, "shell", fake_shell)
    monkeypatch.setattr(dev, "run_in_dji_services", fake_dji)
    monkeypatch.setattr(dev, "backup_persistent_root_state", lambda backup_root=None: tmp_path / "bkp")

    ok_i, msg_i = dev.install_persistent_root()
    assert ok_i is True
    assert "zero /vendor writes" in msg_i

    armed, detail = dev.check_persistent_root()
    assert armed is True
    assert "ARMED" in detail

    ok_u, msg_u = dev.uninstall_persistent_root()
    assert ok_u is True
    assert "100% stock" in msg_u
    assert any("early_boots" in c for c in dji_cmds) and all(len(c) < 250 for c in dji_cmds)
    armed2, _ = dev.check_persistent_root()
    assert armed2 is False


def test_read_telemetry_parses_battery_voltage_and_soc_temp(monkeypatch):
    dev = DeviceController(StreamConfig())
    out = (
        "BAT=12-09 18:33:28.246 1036 1036 I DUSS7F : cur_vol:8314,soc_warning:0,capacity:96,bat_charge:2\n"
        "TEMP=64333 62333 65100 63250 62000\n"
    )
    monkeypatch.setattr(dev, "shell", lambda _cmd, timeout=3.0: subprocess.CompletedProcess(["adb"], 0, out, ""))
    tel = dev.read_telemetry()
    assert tel.battery_percent == 96
    assert tel.battery_mv == 8314
    assert tel.soc_temp_c == pytest.approx(65.1, abs=0.05)


@pytest.fixture
def chinese_windows(monkeypatch):
    """Programs' text is read as GBK unless the caller names an encoding, as on a Chinese PC."""
    real = subprocess.run

    def run(cmd, **kw):
        if kw.get("text") and not kw.get("encoding"):
            kw["encoding"] = "gbk"
        return real(cmd, **kw)

    monkeypatch.setattr(subprocess, "run", run)


def _prints(text: bytes) -> list[str]:
    return ["-c", f"import sys; sys.stdout.buffer.write({text!r})"]


def test_goggles_text_is_read_as_utf8_on_every_pc(chinese_windows):
    # The daemon's log has a dash that GBK cannot read. stdout was None then, and the app
    # said: unsupported operand type(s) for +: 'NoneType' and 'str'.
    dev = DeviceController(StreamConfig())
    dev.adb_exe = sys.executable
    log = "USB error \u2014 reconnecting"
    assert dev.adb(*_prints(log.encode("utf-8"))).stdout == log
    assert dev.adb(*_prints(b"cut \xe2\x80")).stdout.startswith("cut ")  # half a character at the end


def test_windows_tools_keep_the_pcs_own_encoding(chinese_windows):
    # PowerShell names the network adapter in the PC's encoding. Read as UTF-8 it would be
    # garbled, and netsh would not find it.
    name = "\u4ee5\u592a\u7f51 2"
    dev = DeviceController(StreamConfig())
    assert dev._run([sys.executable, *_prints(name.encode("gbk"))]).stdout == name
