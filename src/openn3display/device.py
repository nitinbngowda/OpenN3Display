"""Device control, ADB/RNDIS diagnostics, and safe stock-UI sequencing for DJI Goggles N3."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
from typing import Callable

from .config import StreamConfig
from .paths import bundled_launcher_sh, find_adb, find_ffmpeg

DEVICE_SCRATCH = "/data/local/tmp/odji"
DEVICE_LAUNCHER = f"{DEVICE_SCRATCH}/run_pcd_exp.sh"
DEVICE_STOCK_LAUNCHER = "/data/dji/run_pcd.sh"
DEVICE_LOCK = f"{DEVICE_SCRATCH}/pc-display.lock"
DEVICE_ARM = f"{DEVICE_SCRATCH}/pc-display-arm"
DEVICE_LOG = f"{DEVICE_SCRATCH}/pc-display.log"
DEVICE_UI_OUT = f"{DEVICE_SCRATCH}/ui.out"


@dataclass
class DeviceStatus:
    adb_ok: bool = False
    rndis_ok: bool = False
    glasses_service_prop: str = ""
    init_svc_state: str = ""
    mailbox_0x1c00: bool = False
    port_5572_listening: bool = False
    battery_percent: int | None = None
    vendor_mount: str = ""
    vendor_is_ro: bool = False
    stock_mod_md5: str = ""
    hook_mod_md5: str = ""
    exp_mod_md5: str = ""
    error: str = ""

    @property
    def stock_ui_up(self) -> bool:
        return self.glasses_service_prop == "1" and self.init_svc_state == "running" and self.mailbox_0x1c00


class DeviceController:
    """Manages ADB commands, RNDIS health, safe UI start/stop sequencing, and launcher execution."""

    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.adb_exe = find_adb(cfg.adb_path)
        self.on_log = on_log

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)

    def _run(self, cmd: list[str], timeout: float = 20.0) -> subprocess.CompletedProcess:
        flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, creationflags=flags)

    def adb(self, *args: str, timeout: float = 20.0) -> subprocess.CompletedProcess:
        return self._run([self.adb_exe, *args], timeout=timeout)

    def shell(self, command: str, timeout: float = 20.0) -> subprocess.CompletedProcess:
        return self.adb("shell", command, timeout=timeout)

    def ping_host(self, host: str | None = None) -> bool:
        target = host or self.cfg.host
        flag = "-n" if sys.platform == "win32" else "-c"
        wflag = "-w" if sys.platform == "win32" else "-W"
        wval = "500" if sys.platform == "win32" else "1"
        try:
            r = self._run(["ping", flag, "1", wflag, wval, target], timeout=5.0)
            return r.returncode == 0
        except Exception:
            return False

    def query_status(self) -> DeviceStatus:
        st = DeviceStatus()
        st.rndis_ok = self.ping_host()
        try:
            r = self.shell(
                "echo PROP=$(getprop dji.glasses_service); "
                "echo SVC=$(getprop init.svc.dji_glasses); "
                "grep -q 0x1c00 /proc/net/unix && echo MB=1 || echo MB=0; "
                f"grep -iq ':{self.cfg.port:04X} .* 0A ' /proc/net/tcp /proc/net/tcp6 2>/dev/null && echo LISTEN=1 || echo LISTEN=0; "
                "echo VMOUNT=$(mount | grep ' /vendor ' | head -n 1); "
                "echo MD5_EXP=$(md5sum /vendor/mod_pc_display_exp.so 2>/dev/null | cut -d' ' -f1); "
                "echo MD5_STOCK=$(md5sum /vendor/mod_pc_display.so 2>/dev/null | cut -d' ' -f1); "
                "echo MD5_HOOK=$(md5sum /vendor/mod_display_hook.so 2>/dev/null | cut -d' ' -f1); "
                "echo BAT=$(grep 'batteryPercent' /blackbox/system/system.log 2>/dev/null | tail -n 1)",
                timeout=15.0,
            )
        except Exception as exc:
            st.error = str(exc)
            return st

        if r.returncode != 0:
            st.error((r.stderr or r.stdout).strip())
            return st

        st.adb_ok = True
        for line in r.stdout.splitlines():
            line = line.strip()
            if line.startswith("PROP="):
                st.glasses_service_prop = line.split("=", 1)[1].strip()
            elif line.startswith("SVC="):
                st.init_svc_state = line.split("=", 1)[1].strip()
            elif line.startswith("MB="):
                st.mailbox_0x1c00 = line.endswith("1")
            elif line.startswith("LISTEN="):
                st.port_5572_listening = line.endswith("1")
            elif line.startswith("VMOUNT="):
                st.vendor_mount = line.split("=", 1)[1].strip()
                st.vendor_is_ro = bool(re.search(r"(?:^|[\s(,])ro(?:[,)\s]|$)", st.vendor_mount))
            elif line.startswith("MD5_EXP="):
                st.exp_mod_md5 = line.split("=", 1)[1].strip()
            elif line.startswith("MD5_STOCK="):
                st.stock_mod_md5 = line.split("=", 1)[1].strip()
            elif line.startswith("MD5_HOOK="):
                st.hook_mod_md5 = line.split("=", 1)[1].strip()
            elif line.startswith("BAT="):
                m = re.search(r'batteryPercent["\s,:]+(\d+)', line)
                if m:
                    st.battery_percent = int(m.group(1))
        return st

    def run_in_dji_services(self, command: str, timeout: float = 45.0) -> tuple[int, str]:
        """Execute a device shell command inside the `dji_services` domain via OpenDJI's USB helper."""
        tools_root = Path(self.cfg.opendji_root) / "tools" / "root"
        if not (tools_root / "vendor_push.py").is_file():
            return 1, f"OpenDJI tools/root/vendor_push.py not found under {self.cfg.opendji_root}"

        if str(tools_root) not in sys.path:
            sys.path.insert(0, str(tools_root))

        import libusb_package
        import usb.core
        import vendor_push as vp  # type: ignore

        backend = libusb_package.get_libusb1_backend()
        orig_find = usb.core.find
        usb.core.find = lambda *a, **kw: orig_find(*a, **{**kw, "backend": kw.get("backend") or backend})

        self.adb("kill-server", timeout=15.0)
        try:
            rc, _out, err = vp.rce_cmd(command, timeout=timeout)
        finally:
            usb.core.find = orig_find
            self.adb("start-server", timeout=20.0)
        return rc, err

    def sync_launcher_script(self) -> tuple[bool, str]:
        """Push LF-normalized `run_pcd_exp.sh` to `/data/local/tmp/odji/` and verify SHA-256."""
        src = bundled_launcher_sh()
        if not src.is_file():
            return False, f"Bundled launcher missing: {src}"
        data = src.read_bytes().replace(b"\r\n", b"\n")
        want = hashlib.sha256(data).hexdigest()

        r_dir = self.shell(f"mkdir -p {DEVICE_SCRATCH}")
        if r_dir.returncode != 0:
            return False, f"Failed creating {DEVICE_SCRATCH}: {r_dir.stderr or r_dir.stdout}"

        r_cur = self.shell(f"sha256sum {DEVICE_LAUNCHER} 2>/dev/null | cut -d' ' -f1")
        if r_cur.returncode == 0 and r_cur.stdout.strip() == want:
            return True, f"Launcher up to date ({want[:12]})"

        tmp_path: Path | None = None
        try:
            with tempfile.NamedTemporaryFile(delete=False, suffix=".sh") as tf:
                tf.write(data)
                tmp_path = Path(tf.name)
            r_push = self.adb("push", str(tmp_path), DEVICE_LAUNCHER, timeout=15.0)
        finally:
            if tmp_path and tmp_path.exists():
                try:
                    tmp_path.unlink()
                except OSError:
                    pass

        if r_push.returncode != 0:
            return False, f"adb push failed: {r_push.stderr or r_push.stdout}"
        r_ch = self.shell(f"chmod 755 {DEVICE_LAUNCHER} && sha256sum {DEVICE_LAUNCHER}")
        got = r_ch.stdout.strip().split()[0] if r_ch.stdout.strip() else ""
        if got != want:
            return False, f"Launcher SHA-256 mismatch: host={want} device={got}"
        return True, f"Synced {DEVICE_LAUNCHER} ({want[:12]})"

    def stop_stock_ui(self, timeout_sec: float = 15.0) -> tuple[bool, str]:
        """Sequencing fix: setprop 0 -> poll init.svc.dji_glasses==stopped -> sleep 1s -> clear lock/arm."""
        self._log("Stopping stock goggle UI (setprop dji.glasses_service 0)...")
        r = self.shell("setprop dji.glasses_service 0")
        if r.returncode != 0:
            return False, f"setprop 0 failed: {r.stderr or r.stdout}"

        t0 = time.monotonic()
        stopped = False
        while time.monotonic() - t0 < timeout_sec:
            st = self.shell("getprop init.svc.dji_glasses").stdout.strip()
            if st == "stopped":
                stopped = True
                self._log(f"init.svc.dji_glasses=stopped in {time.monotonic() - t0:.2f}s")
                break
            time.sleep(0.25)

        if not stopped:
            self.shell("setprop dji.glasses_service 1")
            return False, f"Timed out after {timeout_sec:.0f}s waiting for init.svc.dji_glasses==stopped"

        time.sleep(1.0)
        r_rm = self.shell(f"rm -f {DEVICE_LOCK} {DEVICE_ARM}")
        if r_rm.returncode != 0:
            self.shell("setprop dji.glasses_service 1")
            return False, f"Failed clearing lock/arm (stock UI restored): {r_rm.stderr or r_rm.stdout}"
        return True, "Stock UI stopped cleanly"

    def start_receiver(self) -> tuple[bool, str]:
        """Prepare device, launch pc-display receiver, arm it, and wait for port 5572 LISTEN."""
        if self.cfg.use_experimental_mod:
            ok, msg = self.sync_launcher_script()
            if not ok:
                return False, msg
            env_args = " ".join(self.cfg.omx.to_env_args())
            cmd = f"sh {DEVICE_LAUNCHER} {env_args}".strip()
        else:
            cmd = f"sh {DEVICE_STOCK_LAUNCHER}"

        ok, msg = self.stop_stock_ui()
        if not ok:
            return False, msg

        self._log(f"Launching receiver in dji_services: {cmd}")
        rc, err = self.run_in_dji_services(cmd)
        if rc != 0:
            self.restore_stock_ui(stability_sec=0.0)
            return False, f"Launcher failed (rc={rc}): {err}"

        # Wait until pc-display logs its arm prompt so line-2 rm -f has already run
        t_arm = time.monotonic()
        while time.monotonic() - t_arm < 5.0:
            chk = self.shell(f"grep -q 'waiting for {DEVICE_ARM}' {DEVICE_LOG} 2>/dev/null")
            if chk.returncode == 0:
                break
            time.sleep(0.2)

        r_arm = self.shell(f"touch {DEVICE_ARM}")
        if r_arm.returncode != 0:
            self.restore_stock_ui(stability_sec=0.0)
            return False, f"Failed creating arm file: {r_arm.stderr or r_arm.stdout}"

        port_hex = f"{self.cfg.port:04X}"
        deadline = time.monotonic() + self.cfg.listen_timeout_sec
        self._log(f"Waiting for port {self.cfg.port} LISTEN on {self.cfg.host}...")
        while time.monotonic() < deadline:
            hit = self.shell(f"grep -i ':{port_hex} .* 0A ' /proc/net/tcp /proc/net/tcp6 2>/dev/null")
            if hit.returncode == 0 and hit.stdout.strip():
                if self.ping_host():
                    self._log(f"Receiver listening on {self.cfg.host}:{self.cfg.port}")
                    return True, "Receiver ready"
            time.sleep(0.3)

        self.restore_stock_ui(stability_sec=0.0)
        return False, f"Timed out after {self.cfg.listen_timeout_sec}s waiting for port {self.cfg.port} LISTEN"

    def restore_stock_ui(self, timeout_sec: float = 30.0, stability_sec: float = 4.0) -> tuple[bool, str]:
        """Restore stock goggle UI and verify `dji.glasses_service==1`, `running`, and `0x1c00`."""
        self._log("Restoring stock goggle UI...")
        self.shell("setprop dji.glasses_service 1")
        t0 = time.monotonic()
        up = False
        while time.monotonic() - t0 < timeout_sec:
            p1 = self.shell("getprop dji.glasses_service").stdout.strip()
            p2 = self.shell("getprop init.svc.dji_glasses").stdout.strip()
            mb = self.shell("grep -q 0x1c00 /proc/net/unix 2>/dev/null").returncode == 0
            if p1 == "1" and p2 == "running" and mb:
                up = True
                break
            time.sleep(0.4)

        if not up:
            return False, "Stock UI did not return within timeout"

        if stability_sec > 0:
            end = time.monotonic() + stability_sec
            while time.monotonic() < end:
                time.sleep(1.5)
                p1 = self.shell("getprop dji.glasses_service").stdout.strip()
                p2 = self.shell("getprop init.svc.dji_glasses").stdout.strip()
                mb = self.shell("grep -q 0x1c00 /proc/net/unix 2>/dev/null").returncode == 0
                if p1 != "1" or p2 != "running" or not mb:
                    return False, f"Stock UI stability check failed (prop={p1}, svc={p2}, mb={mb})"

        self._log("Stock goggle UI verified running.")
        return True, "Stock UI running"

    def read_device_logs(self) -> tuple[str, str]:
        pc_log = self.shell(f"tail -n 60 {DEVICE_LOG} 2>&1").stdout.strip()
        ui_out = self.shell(f"tail -n 30 {DEVICE_UI_OUT} 2>&1").stdout.strip()
        return pc_log, ui_out

    def detect_usb_goggles(self) -> bool:
        """Read-only check for DJI Goggles N3 (VID 2CA3, PID 0020) on USB."""
        if sys.platform == "win32":
            r = self._run(
                [
                    "powershell",
                    "-NoProfile",
                    "-Command",
                    "(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match 'VID_2CA3&PID_0020' }).Count",
                ],
                timeout=8.0,
            )
            if r.returncode == 0:
                try:
                    return int(r.stdout.strip() or "0") > 0
                except ValueError:
                    return False
        return False

    def find_rndis_adapter_name(self) -> str | None:
        """Dynamically find the Windows Remote NDIS adapter name for the goggles."""
        if sys.platform != "win32":
            return None
        r = self._run(
            [
                "powershell",
                "-NoProfile",
                "-Command",
                "$a = Get-NetAdapter | Where-Object { $_.InterfaceDescription -match 'Remote NDIS' }; "
                "$up = $a | Where-Object { $_.Status -eq 'Up' } | Select-Object -First 1; "
                "if ($up) { $up.Name } elseif ($a) { ($a | Select-Object -First 1).Name }",
            ],
            timeout=8.0,
        )
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip().splitlines()[0].strip()
        return None

    def check_ffmpeg_nvenc(self) -> tuple[bool, bool, str]:
        """Check whether FFmpeg is reachable and exposes h264_nvenc."""
        ff = find_ffmpeg(self.cfg.ffmpeg_path)
        try:
            rv = self._run([ff, "-version"], timeout=8.0)
        except Exception as exc:
            return False, False, str(exc)
        if rv.returncode != 0:
            return False, False, (rv.stderr or rv.stdout or "ffmpeg failed").strip()
        first_line = (rv.stdout.splitlines() or ["ffmpeg ok"])[0].strip()
        re_enc = self._run([ff, "-hide_banner", "-encoders"], timeout=8.0)
        has_nvenc = re_enc.returncode == 0 and ("h264_nvenc" in re_enc.stdout)
        return True, has_nvenc, first_line

    def assign_windows_rndis_ip(
        self,
        adapter_name: str | None = None,
        ip: str = "192.168.60.1",
        elevate: bool = True,
    ) -> tuple[bool, str]:
        """Assign static RNDIS host IP on Windows (auto-detects adapter, supports UAC elevation)."""
        name = adapter_name or self.find_rndis_adapter_name()
        if not name:
            return False, "No Remote NDIS adapter found — connect powered-on goggles via USB first."

        if sys.platform == "win32" and elevate:
            import ctypes

            params = f'interface ip set address name="{name}" static {ip} 255.255.255.0'
            rc = ctypes.windll.shell32.ShellExecuteW(None, "runas", "netsh", params, None, 0)
            if rc <= 32:
                return False, f"UAC elevation cancelled or failed (code={rc}) for adapter '{name}'."
            time.sleep(1.5)
            ping_ok = self.ping_host()
            suffix = " (ping 192.168.60.2 OK)" if ping_ok else " (wait 2s and click Refresh)"
            return True, f"Requested {ip}/24 on '{name}'{suffix}"

        r = self._run(
            ["netsh", "interface", "ip", "set", "address", f"name={name}", "static", ip, "255.255.255.0"],
            timeout=10.0,
        )
        if r.returncode != 0:
            return False, (r.stderr or r.stdout or "Run as Administrator to assign static IP").strip()
        return True, f"Assigned {ip}/24 to '{name}'"
