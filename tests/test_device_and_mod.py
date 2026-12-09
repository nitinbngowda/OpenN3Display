"""Mocked unit tests for DeviceController, ModManager, and StreamWorker safety invariants."""

from __future__ import annotations

import hashlib
from pathlib import Path
import subprocess
import sys
import types
import pytest

from openn3display.config import StreamConfig
from openn3display.device import DEVICE_LAUNCHER, DEVICE_SCRATCH, DeviceController, DeviceStatus
from openn3display.mod_manager import ModManager, PreflightResult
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
    assert f"mkdir -p {DEVICE_SCRATCH}" in shell_cmds
    assert len(pushed_bytes) == 1
    assert b"\r\n" not in pushed_bytes[0]
    assert hashlib.sha256(pushed_bytes[0]).hexdigest() == want_hash


def test_mod_manager_remounts_ro_on_unexpected_exception(monkeypatch, tmp_path: Path):
    # Create fake OpenDJI tools/root/vendor_push.py
    tools_root = tmp_path / "tools" / "root"
    tools_root.mkdir(parents=True)
    (tools_root / "vendor_push.py").write_text("# stub\n", encoding="utf-8")

    cfg = StreamConfig(opendji_root=str(tmp_path))
    mgr = ModManager(cfg)

    fake_pf = PreflightResult(
        ok=True,
        status=DeviceStatus(adb_ok=True, vendor_is_ro=True),
        local_mod_md5="deadbeef",
        local_mod_bytes=123,
        backups_ok=True,
        backup_details="vendor.img=OK",
        warnings=[],
        blockers=[],
    )
    monkeypatch.setattr(mgr, "preflight", lambda require_battery_known=False: fake_pf)

    remount_cmds: list[str] = []
    monkeypatch.setattr(mgr.dev, "shell", lambda cmd, timeout=20.0: (remount_cmds.append(cmd), _cp(0))[1])
    monkeypatch.setattr(mgr.dev, "adb", lambda *args, timeout=20.0: _cp(0))

    fake_vp = types.ModuleType("vendor_push")
    fake_vp.rce_cmd = lambda *a, **kw: (0, "", "")

    def exploding_push(*a, **kw):
        raise RuntimeError("USB disconnect mid-push")

    fake_vp.push = exploding_push
    monkeypatch.setitem(sys.modules, "vendor_push", fake_vp)

    ok, msg = mgr.install_experimental_mod()
    assert ok is False
    assert "USB disconnect mid-push" in msg
    assert "mount -o remount,ro /vendor" in remount_cmds


def test_stream_worker_cleans_up_on_bad_csv_path(tmp_path: Path):
    # Passing a directory as csv_log_path triggers IsADirectoryError/PermissionError before socket/Popen
    cfg = StreamConfig(encoder_mode="testsrc2", csv_log_path=str(tmp_path), duration_sec=1.0)
    worker = StreamWorker(cfg, dry_run_enc=True)
    with pytest.raises(OSError):
        worker.run()
    assert worker._proc is None
    assert worker._sock is None


def test_find_rndis_adapter_and_assign_ip(monkeypatch):
    dev = DeviceController(StreamConfig())
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], timeout: float = 20.0):
        calls.append(cmd)
        if cmd[0] == "powershell":
            return _cp(0, "Ethernet 7\n")
        return _cp(0, "")

    monkeypatch.setattr(dev, "_run", fake_run)
    monkeypatch.setattr("sys.platform", "win32")

    assert dev.find_rndis_adapter_name() == "Ethernet 7"
    ok, msg = dev.assign_windows_rndis_ip(elevate=False)
    assert ok is True
    assert "Ethernet 7" in msg
    assert any("name=Ethernet 7" in arg for arg in calls[-1])


def test_check_ffmpeg_nvenc(monkeypatch):
    dev = DeviceController(StreamConfig())

    def fake_run(cmd: list[str], timeout: float = 8.0):
        if "-version" in cmd:
            return _cp(0, "ffmpeg version 9.1-full_build\n")
        return _cp(0, " V..... h264_nvenc NVIDIA NVENC H.264 encoder\n")

    monkeypatch.setattr(dev, "_run", fake_run)
    ff_ok, nvenc_ok, info = dev.check_ffmpeg_nvenc()
    assert ff_ok is True
    assert nvenc_ok is True
    assert "9.1" in info


def test_cli_rejects_invalid_stream_config():
    from openn3display.cli import main as cli_main

    assert cli_main(["stream", "--fps", "999", "--dry-run-enc"]) == 2
    assert cli_main(["stream", "--duration", "-5", "--dry-run-enc"]) == 2


def test_ping_host_handles_subprocess_error(monkeypatch):
    dev = DeviceController(StreamConfig())

    def boom(*a, **kw):
        raise subprocess.TimeoutExpired(cmd="ping", timeout=5)

    monkeypatch.setattr(dev, "_run", boom)
    assert dev.ping_host() is False


def test_preflight_blocks_unknown_battery_by_default(monkeypatch, tmp_path: Path):
    mgr = ModManager(StreamConfig(backup_dir=str(tmp_path), opendji_root=str(tmp_path)))
    monkeypatch.setattr(
        mgr.dev,
        "query_status",
        lambda: DeviceStatus(
            adb_ok=True,
            glasses_service_prop="1",
            init_svc_state="running",
            mailbox_0x1c00=True,
            vendor_is_ro=True,
            battery_percent=None,
        ),
    )
    pf = mgr.preflight()
    assert pf.ok is False
    assert any("Battery %" in b for b in pf.blockers)


def test_remove_mod_contains_exception_and_remounts_ro(monkeypatch):
    mgr = ModManager(StreamConfig())
    cmds: list[str] = []

    def fake_shell(cmd: str, timeout: float = 20.0):
        cmds.append(cmd)
        return _cp(0)

    monkeypatch.setattr(mgr.dev, "shell", fake_shell)
    monkeypatch.setattr(mgr.dev, "run_in_dji_services", lambda *a, **kw: (_ for _ in ()).throw(RuntimeError("USB lost")))

    ok, msg = mgr.remove_experimental_mod()
    assert ok is False
    assert "USB lost" in msg
    assert "mount -o remount,ro /vendor" in cmds
