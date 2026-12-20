# SPDX-License-Identifier: GPL-3.0-or-later
"""Faults the code review of 2026-12-16 found in the PC app and the packaging scripts."""

from __future__ import annotations

import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
from typing import Any, Callable
from unittest.mock import MagicMock, patch

import pytest

from fake_app import headless_app
from openn3display import app as app_mod
from openn3display.analog import AnalogController
from openn3display.config import StreamConfig
from openn3display.device import DeviceController
from openn3display.mod_manager import ModManager, verify_vendor_backups
from test_shared_picture import run_menu_buttons
from test_window import window  # noqa: F401  (fixture)

REPO = Path(__file__).resolve().parents[1]
windows_only = pytest.mark.skipif(sys.platform != "win32", reason="Windows only")


def adb_result(out: str = "", rc: int = 0) -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(["adb"], rc, out, "")


# ------------------------------------------------------------------ Ctrl+Alt+S (A1-02, A1-07)

@windows_only
def test_the_shortcut_arrives_while_the_window_runs(window: Any) -> None:  # noqa: F811
    """Tk's own loop used to take the message before the app looked for it."""
    from openn3display.hotkey import GlobalHotkey

    window._on_start_stream = MagicMock()
    # Not Ctrl+Alt+S, which a running copy of the app may hold: Ctrl+Alt+Shift+F24.
    window._hotkey = GlobalHotkey(key=0x87, modifiers=0x4007)
    if not window._hotkey.start():
        pytest.skip("Windows refused to register a shortcut here")
    try:
        ctypes.windll.user32.PostThreadMessageW(window._hotkey.thread_id, 0x0312, window._hotkey.ID, 0)
        end = time.monotonic() + 5.0
        while not window._on_start_stream.called and time.monotonic() < end:
            window.update()
            time.sleep(0.005)
    finally:
        window._hotkey.stop()
    window._on_start_stream.assert_called_once()
    assert not window._hotkey.running


@windows_only
def test_a_taken_shortcut_is_reported_and_freed_again() -> None:
    from openn3display.hotkey import GlobalHotkey

    first, second = (GlobalHotkey(key=0x86, modifiers=0x4007) for _ in range(2))
    if not first.start():
        pytest.skip("Windows refused to register a shortcut here")
    try:
        assert second.start() is False
    finally:
        first.stop()
    assert second.start() is True
    second.stop()


@windows_only
def test_only_our_own_shortcut_counts_and_user32_stays_untouched() -> None:
    from openn3display.hotkey import GlobalHotkey

    shared = ctypes.windll.user32
    names = ("RegisterHotKey", "UnregisterHotKey", "GetMessageW", "PostThreadMessageW")
    before = [(getattr(shared, n).argtypes, getattr(shared, n).restype) for n in names]
    hotkey = GlobalHotkey(key=0x85, modifiers=0x4007)  # Ctrl+Alt+Shift+F22
    if not hotkey.start():
        pytest.skip("Windows refused to register a shortcut here")

    def hit(shortcut: int, seconds: float) -> bool:
        shared.PostThreadMessageW(hotkey.thread_id, 0x0312, shortcut, 0)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if hotkey.pressed():
                return True
            time.sleep(0.005)
        return False

    try:
        assert not hit(hotkey.ID + 1, 0.3)
        assert hit(hotkey.ID, 5.0)
    finally:
        hotkey.stop()
    assert not hotkey.running
    assert [(getattr(shared, n).argtypes, getattr(shared, n).restype) for n in names] == before


def test_registering_again_gives_the_old_shortcut_back_first() -> None:
    app = headless_app()
    calls = MagicMock()
    app._hotkey = calls.old
    with patch.object(app_mod, "GlobalHotkey", calls.new):
        app._register_global_hotkey()
    assert [c[0] for c in calls.mock_calls[:3]] == ["old.stop", "new", "new().start"]
    assert app._hotkey is calls.new.return_value


def test_the_log_says_when_the_shortcut_is_taken() -> None:
    app = headless_app()
    app._hotkey = MagicMock()
    with patch.object(app_mod, "GlobalHotkey") as hotkey:
        hotkey.return_value.start.return_value = False
        app._register_global_hotkey()
    assert any("Ctrl+Alt+S" in line for line in app.logged)


def test_one_error_does_not_end_the_log_and_the_statistics() -> None:
    import queue

    app = headless_app()
    again: list[Callable[[], object]] = []
    app._safe_after = lambda _ms, fn: again.append(fn)
    app._resizing_until = 0.0
    app._log_queue, app._stats_queue = queue.Queue(), queue.Queue()
    app._hotkey = MagicMock()
    app._hotkey.pressed.return_value = True
    app._on_start_stream = MagicMock(side_effect=OSError("boom"))
    with pytest.raises(OSError):
        app._drain_queues()
    assert again == [app._drain_queues]


def test_a_locked_settings_file_does_not_stop_the_stream_from_starting() -> None:
    app = headless_app()
    app._tasks = MagicMock()
    with patch.object(app_mod, "save_settings", side_effect=PermissionError("read-only")):
        app._on_start_stream()
    app._tasks.submit_exclusive.assert_called_once()
    assert any("read-only" in line for line in app.logged)


# ------------------------------------------------------------------ uninstall (A2-01)

def test_uninstall_does_not_mistake_its_own_command_for_a_running_session() -> None:
    """Only Persistent Root is installed. pgrep -f also sees the shell that runs the command."""
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    hits: list[str] = []

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        own = [p for p in re.findall(r"p(?:grep|kill) -f '([^']+)'", cmd) if re.search(p, cmd)]
        hits.extend(own)
        found = "RUN" if any("sdr_daemon" in p for p in own) else ""
        return adb_result("RUN=1\n" if found else "RUN=0\nMENU=0\nBUNDLE=0\nSCRATCH=0\n")

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    ctl.dev.check_persistent_root = MagicMock(return_value=(True, "ARMED"))  # type: ignore[method-assign]
    ctl.dev.uninstall_persistent_root = MagicMock(return_value=(True, "ok"))  # type: ignore[method-assign]
    ctl.dev.restore_stock_ui = MagicMock(return_value=(True, "ok"))  # type: ignore[method-assign]
    ctl.stop_analog = MagicMock(return_value=(False, "no launcher"))  # type: ignore[method-assign]

    ok, msg = ctl.uninstall_everything()
    assert hits == []
    assert ok, msg
    ctl.stop_analog.assert_not_called()
    ctl.dev.uninstall_persistent_root.assert_called_once()


def test_uninstall_removes_nothing_when_it_cannot_look_for_a_session() -> None:
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._has_adb = MagicMock(return_value=True)  # type: ignore[method-assign]
    calls: list[str] = []

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        calls.append(cmd)
        return adb_result(rc=1) if "pgrep" in cmd else adb_result("MENU=1\nBUNDLE=1\n")

    ctl.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    ctl.dev.check_persistent_root = MagicMock(return_value=(True, "ARMED"))  # type: ignore[method-assign]
    ctl.remove_native_menu = MagicMock()  # type: ignore[method-assign]
    assert ctl.uninstall_everything()[0] is False
    ctl.remove_native_menu.assert_not_called()
    assert not any("rm -rf" in c for c in calls)


# ------------------------------------------------------------------ compatibility (A2-04)

def identity(model: str, firmware: str) -> Callable[..., subprocess.CompletedProcess[str]]:
    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        return adb_result(f"DEV={model}\nFW0={firmware}\n" if "ro.product.device" in cmd else "IDLE\n")
    return shell


WRONG = [("e3t_zv300", "01.00.1000"), ("zv900", "01.00.0900"), ("e3t_zv300", "")]


@pytest.mark.parametrize("model, firmware", WRONG)
def test_bundle_install_writes_nothing_to_other_goggles(model: str, firmware: str) -> None:
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._ensure_adb = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(side_effect=identity(model, firmware))  # type: ignore[method-assign]
    ctl.undo_unfinished_install = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    with patch("openn3display.analog._bundle.stage_bundle", return_value=(False, "staged")) as stage:
        ok, msg = ctl.install_bundle()
    assert not ok and msg != "staged"
    stage.assert_not_called()
    ctl.undo_unfinished_install.assert_not_called()


def test_bundle_install_refuses_while_analog_runs() -> None:
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._ensure_adb = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(side_effect=identity("e3t_zv300", "01.00.0900"))  # type: ignore[method-assign]
    ctl.is_idle = MagicMock(return_value=False)  # type: ignore[method-assign]
    with patch("openn3display.analog._bundle.stage_bundle", return_value=(False, "staged")) as stage:
        ok, msg = ctl.install_bundle()
    assert not ok and "Stop Analog" in msg
    stage.assert_not_called()


@pytest.mark.parametrize("model, firmware", WRONG[:2])
def test_scan_does_not_touch_the_radio_of_other_goggles(model: str, firmware: str) -> None:
    ctl = AnalogController(StreamConfig(), on_log=lambda _m: None)
    ctl._ensure_adb = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ctl.dev.shell = MagicMock(side_effect=identity(model, firmware))  # type: ignore[method-assign]
    ctl.refresh_bundle = MagicMock(return_value=(True, ""))  # type: ignore[method-assign]
    ok, rows, _msg = ctl.scan_raceband()
    assert not ok and rows == []
    ctl.refresh_bundle.assert_not_called()
    assert not any(" scan" in c.args[0] for c in ctl.dev.shell.call_args_list)


@pytest.mark.parametrize("model, firmware", WRONG)
def test_persistent_root_needs_a_known_firmware(model: str, firmware: str) -> None:
    dev = DeviceController(StreamConfig(auto_enable_adb=False))
    dev.shell = MagicMock(side_effect=identity(model, firmware))  # type: ignore[method-assign]
    dev.backup_persistent_root_state = MagicMock()  # type: ignore[method-assign]
    dev.ensure_scratch = MagicMock(return_value=(False, "went on"))  # type: ignore[method-assign]
    ok, msg = dev.install_persistent_root()
    assert not ok and msg != "went on"
    dev.backup_persistent_root_state.assert_not_called()


# ------------------------------------------------------------------ /vendor backup (A2-20)

class FakeDump:
    """adb exec-out dd for one partition."""

    def __init__(self, data: bytes) -> None:
        import io

        self.stdout, self.returncode = io.BytesIO(data), 0

    def communicate(self, timeout: float = 0) -> tuple[bytes, bytes]:
        return b"", b""

    def kill(self) -> None:
        pass


def backup(folder: Path, images: dict[str, bytes], fail: str = "") -> tuple[bool, str]:
    mm = ModManager(StreamConfig(), on_log=lambda _m: None)

    def shell(cmd: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
        name = cmd.rsplit("/", 1)[1]
        return adb_result(rc=1) if name == fail else adb_result(hashlib.sha256(images[name]).hexdigest() + "  x\n")

    def dump(argv: list[str], **_kw: Any) -> FakeDump:
        return FakeDump(images[re.search(r"by-name/(\w+)", argv[2]).group(1)])  # type: ignore[union-attr]

    mm.dev.shell = MagicMock(side_effect=shell)  # type: ignore[method-assign]
    with patch.object(subprocess, "Popen", side_effect=dump):
        return mm.backup_vendor_partitions(str(folder))


STOCK = {"vendor": b"stock a", "vendor_2": b"stock b"}
CHANGED = {"vendor": b"with menu a", "vendor_2": b"with menu b"}


def test_a_good_backup_is_never_replaced(tmp_path: Path) -> None:
    assert backup(tmp_path, STOCK)[0]
    ok, msg = backup(tmp_path, CHANGED)
    assert ok and "kept" in msg
    assert (tmp_path / "vendor.img").read_bytes() == b"stock a"
    assert verify_vendor_backups(str(tmp_path))[0]


def test_a_backup_that_fails_halfway_leaves_the_old_files_alone(tmp_path: Path) -> None:
    (tmp_path / "vendor.img").write_bytes(b"older")
    ok, _msg = backup(tmp_path, STOCK, fail="vendor_2")
    assert not ok
    assert [p.name for p in tmp_path.iterdir()] == ["vendor.img"]
    assert (tmp_path / "vendor.img").read_bytes() == b"older"


def test_a_manifest_in_another_format_does_not_break_the_backup(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text(json.dumps({"partitions": [{"name": "vendor"}]}), encoding="utf-8")
    ok, msg = backup(tmp_path, STOCK)
    assert ok, msg
    assert verify_vendor_backups(str(tmp_path))[0]


# ------------------------------------------------------------------ sender and app (A3-02)

APP_THAT_DIES = """
import os, sys, threading, time
from pathlib import Path
from unittest.mock import patch
from openn3display import streamer
from openn3display.config import StreamConfig

mode, pid_file = sys.argv[1], Path(sys.argv[2])
child = [sys.executable, "-c", "import os, sys, time; open(sys.argv[1] + '.tmp', 'w').write(str(os.getpid()));"
         "os.replace(sys.argv[1] + '.tmp', sys.argv[1]); time.sleep(60)", str(pid_file)]
streamer.find_dxgi_nvenc = lambda: "x"
streamer.build_native_sender_cmd = streamer.build_ffmpeg_cmd = lambda *a, **k: child
worker = streamer.StreamWorker(StreamConfig(encoder_mode=mode), dry_run_enc=True)
threading.Thread(target=worker.run, daemon=True).start()
while not pid_file.exists():
    time.sleep(0.02)
os._exit(1)
"""


def process_runs(pid: int) -> bool:
    k = ctypes.windll.kernel32
    handle = k.OpenProcess(0x00100000, False, pid)  # SYNCHRONIZE
    if not handle:
        return False
    try:
        return k.WaitForSingleObject(handle, 0) == 0x102  # WAIT_TIMEOUT
    finally:
        k.CloseHandle(handle)


@windows_only
@pytest.mark.parametrize("mode", ["dxgi-nvenc", "d3d11-nvenc"])
def test_the_sender_ends_when_the_app_dies(tmp_path: Path, mode: str) -> None:
    """Left alone it keeps the PC picture on the goggles and fights the next stream."""
    pid_file = tmp_path / "pid"
    env = {**os.environ, "PYTHONPATH": str(REPO / "src")}
    r = subprocess.run([sys.executable, "-c", APP_THAT_DIES, mode, str(pid_file)], env=env, timeout=30,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    assert r.returncode == 1
    pid = int(pid_file.read_text())
    end = time.monotonic() + 5.0
    while process_runs(pid) and time.monotonic() < end:
        time.sleep(0.05)
    alive = process_runs(pid)
    if alive:
        subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)
    assert not alive


# ------------------------------------------------------------------ packaging (A10-01, A10-03)

def powershell(*args: str, env: dict[str, str] | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    exe = shutil.which("powershell")
    if not exe:
        pytest.skip("No Windows PowerShell")
    return subprocess.run([exe, "-NoProfile", "-ExecutionPolicy", "Bypass", *args], capture_output=True, text=True,
                          env=env, cwd=cwd, timeout=60)


@windows_only
def test_building_the_sender_leaves_the_caller_in_its_folder(tmp_path: Path) -> None:
    """build_exe.ps1 -RebuildSender uses relative paths after this call."""
    sender, tools, start = (tmp_path / n for n in ("sender", "tools", "start"))
    for d in (sender, tools, start):
        d.mkdir()
    shutil.copy(REPO / "host/dxgi-nvenc-sender/build.ps1", sender)
    # Any program that fails on these arguments will do as the compiler.
    shutil.copy(Path(os.environ["SystemRoot"]) / "System32/where.exe", tools / "x86_64-w64-mingw32-clang++.exe")
    env = {**os.environ, "PATH": f"{tools};{os.environ['PATH']}"}
    r = powershell("-Command", f"& '{sender / 'build.ps1'}' 2>&1 | Out-Null; \"AT=$((Get-Location).Path) RC=$LASTEXITCODE\"",
                   env=env, cwd=start)
    assert f"AT={start}" in r.stdout, r.stdout + r.stderr
    assert "RC=0" not in r.stdout


def tool_folders(tmp_path: Path) -> tuple[Path, Path]:
    ff, adb = tmp_path / "ffmpeg-9/bin/ffmpeg.cmd", tmp_path / "platform-tools/adb.cmd"
    for exe, says in ((ff, "ffmpeg version 9-test"), (adb, "Version 37-test")):
        exe.parent.mkdir(parents=True)
        exe.write_text(f"@echo {says}\r\n", encoding="ascii")
    (tmp_path / "ffmpeg-9/LICENSE").write_text("GPL text", encoding="ascii")
    (tmp_path / "ffmpeg-9/README.txt").write_text("Source Code: https://example.org/commit/1", encoding="ascii")
    (adb.parent / "NOTICE.txt").write_text("adb notice", encoding="ascii")
    return ff, adb


def copy_licenses(ff: Path, adb: Path, out: Path, *staged: Path) -> subprocess.CompletedProcess[str]:
    return powershell("-File", str(REPO / "tools/copy_tool_licenses.ps1"), "-Ffmpeg", str(ff), "-Adb", str(adb),
                      "-Out", str(out), *(x for s in staged for x in ("-Staged", str(s))))


@windows_only
def test_the_package_gets_the_licences_of_ffmpeg_and_adb(tmp_path: Path) -> None:
    ff, adb = tool_folders(tmp_path)
    out = tmp_path / "licenses"
    r = copy_licenses(ff, adb, out)
    assert r.returncode == 0, r.stdout + r.stderr
    assert "9-test" in (out / "ffmpeg-version.txt").read_text()
    assert (out / "ffmpeg-LICENSE.txt").read_text() == "GPL text"
    assert "commit/1" in (out / "ffmpeg-README.txt").read_text()
    assert "37-test" in (out / "adb-version.txt").read_text()
    assert (out / "platform-tools-NOTICE.txt").read_text() == "adb notice"


@windows_only
@pytest.mark.parametrize("missing", ["ffmpeg-9/LICENSE", "ffmpeg-9/README.txt", "platform-tools/NOTICE.txt"])
def test_packaging_stops_without_a_licence(tmp_path: Path, missing: str) -> None:
    ff, adb = tool_folders(tmp_path)
    (tmp_path / missing).unlink()
    assert copy_licenses(ff, adb, tmp_path / "licenses").returncode != 0


@windows_only
@pytest.mark.parametrize("missing", ["ffmpeg-9/LICENSE", "ffmpeg-9/README.txt", "platform-tools/NOTICE.txt"])
def test_licences_of_an_earlier_package_count_for_the_same_version_only(tmp_path: Path, missing: str) -> None:
    ff, adb = tool_folders(tmp_path)
    earlier, out = tmp_path / "earlier", tmp_path / "licenses"
    assert copy_licenses(ff, adb, earlier).returncode == 0
    (tmp_path / missing).unlink()
    r = copy_licenses(ff, adb, out, earlier)
    assert r.returncode == 0, r.stdout + r.stderr
    assert {p.name: p.read_bytes() for p in out.iterdir()} == {p.name: p.read_bytes() for p in earlier.iterdir()}

    shutil.rmtree(out)
    changed = ff if missing.startswith("ffmpeg") else adb
    changed.write_text("@echo version 10-test\r\n", encoding="ascii")
    assert copy_licenses(ff, adb, out, earlier).returncode != 0
    assert not out.exists()


@windows_only
def test_our_own_licence_is_not_taken_for_the_one_of_ffmpeg(tmp_path: Path) -> None:
    """<repo>/bin/ffmpeg.exe: the LICENSE one folder up is ours."""
    ff, adb = tool_folders(tmp_path)
    earlier, out = tmp_path / "earlier", tmp_path / "licenses"
    assert copy_licenses(ff, adb, earlier).returncode == 0
    (tmp_path / "ffmpeg-9/LICENSE").write_text("ours", encoding="ascii")
    (tmp_path / "ffmpeg-9/README.txt").unlink()
    assert copy_licenses(ff, adb, out, earlier).returncode == 0
    assert (out / "ffmpeg-LICENSE.txt").read_text() == "GPL text"


def test_the_portable_build_copies_the_licences() -> None:
    build = (REPO / "build_exe.ps1").read_text(encoding="utf-8")
    assert r"tools\copy_tool_licenses.ps1" in build and "-Staged $Staged" in build
    # kept before the last package is deleted
    assert build.index("Copy-Item $OldLicenses $KeptLicenses") < build.index("Remove-Item $TargetDir -Recurse")


def test_both_windows_packages_include_the_opendji_install_helper() -> None:
    build = (REPO / "build_exe.ps1").read_text(encoding="utf-8")
    ci = (REPO / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    assert 'Join-Path $Root "OpenDJI"' in build
    assert "$OdjiRootSrc;opendji\\tools\\root" in build
    assert "$OdjiDumlSrc;opendji\\tools\\duml\\duml" in build
    assert "cannot install the goggles menu or Persistent Root" in build
    assert "LAP87/OpenDJI.git" in ci and "-StrictRelease" in ci


@windows_only
@pytest.mark.parametrize("script", ["build_exe.ps1", "tools/copy_tool_licenses.ps1"])
def test_the_packaging_scripts_parse(script: str) -> None:
    r = powershell("-Command", "$e = $null; [void][Management.Automation.Language.Parser]::ParseFile("
                   f"'{REPO / script}', [ref]$null, [ref]$e); $e | Out-String; exit $e.Count")
    assert r.returncode == 0, r.stdout + r.stderr


# ------------------------------------------------------------------ checksums and the goggles' menu

@pytest.mark.parametrize("folder", ["device/prebuilt", "device/prebuilt/analog", "host/dxgi-nvenc-sender"])
def test_checksum_lists_have_unix_line_ends_and_are_right(folder: str) -> None:
    """With CRLF, sha256sum looks for files whose names end in a carriage return."""
    assert "SHA256SUMS.txt text eol=lf" in (REPO / ".gitattributes").read_text(encoding="utf-8").splitlines()
    data = (REPO / folder / "SHA256SUMS.txt").read_bytes()
    assert b"\r" not in data
    for line in data.decode("ascii").splitlines():
        sha, name = line.split("  ")
        assert hashlib.sha256((REPO / folder / name).read_bytes()).hexdigest() == sha, name


def test_the_test_picture_does_not_hold_start_analog_after_it_ended(tmp_path: Path) -> None:
    """The page outlives the test with the guarded UI. Start Analog was dead for 14 s after it."""
    run_menu_buttons(tmp_path, r"""
    start_test(NULL, button);
    CHECK(writes == 1 && !strcmp(last, "synth 6\n"));
    CHECK(captions == 0);             /* nobody would change the text back */
    now_s += 3;                       /* still running */
    start_test(NULL, other);
    start_analog(NULL, button);
    CHECK(writes == 1);
    now_s += 5;                       /* over */
    start_analog(NULL, button);
    CHECK(writes == 2 && !strcmp(last, "start A 1 5865\n"));
    CHECK(captions == 1 && !strcmp(caption, "Starting Analog..."));
    now_s += 19;                      /* a start still holds both for 20 s */
    start_test(NULL, button);
    start_analog(NULL, button);
    CHECK(writes == 2);
    now_s += 1;
    start_test(NULL, button);
    CHECK(writes == 3);
""")
