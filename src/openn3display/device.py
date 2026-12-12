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
import threading
import time
from typing import Callable

from .compat import check_device_compatibility
from .config import StreamConfig
from .elf_validate import ElfValidationError, validate_executable
from .paths import bundled_launcher_sh, bundled_video0_rx, find_adb, find_opendji_root, find_zadig

DEVICE_SCRATCH = "/data/local/tmp/odji"
DEVICE_LAUNCHER = f"{DEVICE_SCRATCH}/run_pcd_exp.sh"
DEVICE_VIDEO0_RX = f"{DEVICE_SCRATCH}/n3_video0_rx"
DEVICE_VIDEO0_LOG = f"{DEVICE_SCRATCH}/v0.log"
DEVICE_STOCK_LAUNCHER = "/data/dji/run_pcd.sh"
DEVICE_BOOT_ADB = "/data/dji/boot-adb.sh"
DEVICE_LOCK = f"{DEVICE_SCRATCH}/pc-display.lock"
DEVICE_ARM = f"{DEVICE_SCRATCH}/pc-display-arm"
DEVICE_LOG = f"{DEVICE_SCRATCH}/pc-display.log"
DEVICE_UI_OUT = f"{DEVICE_SCRATCH}/ui.out"
PERSIST_DIR = "/cache/upgrade_test"
PERSIST_ARMED_CMD = "/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"
PERSIST_SCRIPT = """#!/system/bin/sh
# OpenN3Display self-rearming boot persistence for DJI Goggles N3 (e3t_zv300, fw 01.00.0900)
# Triggered at boot by stock /system/bin/upgrade_test load_cmd via /cache/upgrade_test/upgrade_info.
# Zero /vendor writes, zero /system writes, zero devmem.

LOG=/cache/upgrade_test/persist.log
LOG2=/data/local/tmp/odji/persist.log
log() {
  echo "$1" >> "$LOG" 2>/dev/null
  echo "$1" >> "$LOG2" 2>/dev/null
}

BOOT=$(getprop persist.sys.boot_index)
CTX=$(id -Z 2>/dev/null)
log "persist_ran_boot_${BOOT}_$(date +%s) ctx=${CTX}"

# 1) Delayed self-rearm after upgrade_test removes UP_INFO_BLK_UP_TEST_SAVED_CMD
(
  sleep 8
  CMD="/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"
  LEN=$(printf '%s' "$CMD" | busybox wc -c)
  printf '%s' "$CMD" > /cache/upgrade_test/UP_INFO_BLK_UP_TEST_SAVED_CMD
  printf 'upgrade_tag:client_saved_cmd_size\\nvalue:0x%x\\n' "$LEN" > /cache/upgrade_test/upgrade_info
  sync
  log "rearmed_boot_${BOOT}_$(date +%s) len=${LEN}"
) >/dev/null 2>&1 </dev/null &

# 2) Persistent root ADB after setup_usb.sh completes
(
  sleep 6
  CUR=$(getprop sys.usb.config)
  case "$CUR" in
    *adb*)
      log "adb_already_on_boot_${BOOT} cfg=${CUR}"
      ;;
    *)
      setprop service.adb.root 1
      setprop sys.usb.config none
      sleep 1
      setprop sys.usb.config rndis,mass_storage,bulk,acm,adb
      sleep 1
      log "adb_enabled_boot_${BOOT} cfg=$(getprop sys.usb.config)"
      ;;
  esac
) >/dev/null 2>&1 </dev/null &

# 3) Optional standalone user boot hook (/data/dji/on_boot.sh)
(
  sleep 10
  if [ -f /data/dji/on_boot.sh ]; then
    log "on_boot_start_boot_${BOOT}"
    /system/bin/sh /data/dji/on_boot.sh >> "$LOG" 2>&1
    log "on_boot_rc_$?_boot_${BOOT}"
  fi
) >/dev/null 2>&1 </dev/null &
"""


@dataclass(frozen=True)
class GogglesTelemetry:
    battery_percent: int | None = None
    battery_mv: int | None = None
    soc_temp_c: float | None = None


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

    def find_mapped_pids(self, remote_path: str) -> tuple[bool, list[str], str]:
        """Inspect live device processes mapping ``remote_path``.

        Returns ``(ok, pid_comms, err)``. Fails closed (``ok=False``) if ADB or the
        shell check fails so callers never proceed blindly with ``/vendor`` writes.
        """
        cmd = (
            f'for m in /proc/[0-9]*/maps; do '
            f'if grep -Fq "{remote_path}" "$m" 2>/dev/null; then '
            f'p="${{m#/proc/}}"; p="${{p%/maps}}"; '
            f'c=$(cat "/proc/$p/comm" 2>/dev/null || echo "?"); '
            f'echo "$p:$c"; fi; done'
        )
        try:
            res = self.shell(cmd, timeout=10.0)
        except Exception as exc:
            return False, [], f"failed checking active mappings: {exc}"
        if res.returncode != 0:
            return False, [], f"mapping check failed (rc={res.returncode}): {res.stderr or res.stdout}".strip()
        return True, [line.strip() for line in res.stdout.splitlines() if line.strip()], ""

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
                "echo BAT=$(tail -c 4194304 /blackbox/system/system.log 2>/dev/null | grep cur_vol: | tail -n 1)",
                timeout=15.0,
            )
        except Exception as exc:
            st.error = str(exc)
            return st

        if r.returncode != 0:
            st.error = (r.stderr or r.stdout).strip()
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
                m = re.search(r'(?:capacity|batteryPercent)["\s,:=]+(\d+)', line)
                if m:
                    st.battery_percent = int(m.group(1))
        return st

    def run_in_dji_services(self, command: str, timeout: float = 45.0) -> tuple[int, str]:
        """Execute a device shell command inside the `dji_services` domain via OpenDJI's USB helper."""
        opendji_root = find_opendji_root(self.cfg.opendji_root)
        tools_root = Path(opendji_root) / "tools" / "root"
        if not (tools_root / "vendor_push.py").is_file():
            return 1, f"OpenDJI tools/root/vendor_push.py not found under {opendji_root}"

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
        """Sequencing fix: setprop 0 (+ signal menu helper/supervisor if active) -> poll stopped & 0x1c00==0 -> sleep 1s -> clear lock/arm."""
        self._log("Stopping stock goggle UI (setprop dji.glasses_service 0)...")
        r = self.shell(
            "setprop dji.glasses_service 0; "
            "([ -f /data/local/tmp/odji/menu_helper.pid ] || [ -f /data/local/tmp/odji/menu_supervisor.pid ]) && "
            "echo 1 > /data/local/tmp/odji/glasses_stop; true"
        )
        if r.returncode != 0:
            return False, f"setprop 0 failed: {r.stderr or r.stdout}"

        t0 = time.monotonic()
        stopped = False
        escalated_dji = False
        while time.monotonic() - t0 < timeout_sec:
            st = self.shell("getprop init.svc.dji_glasses").stdout.strip()
            mb = self.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip()
            if st == "stopped" and (mb == "0" or mb == ""):
                stopped = True
                self._log(f"init.svc.dji_glasses=stopped in {time.monotonic() - t0:.2f}s")
                break
            # If init stopped but a custom LD_PRELOAD dji_glasses still holds 0x1c00 after 2.5s, stop it via dji_services
            if st == "stopped" and not escalated_dji and (time.monotonic() - t0) >= 2.5:
                escalated_dji = True
                self._log("Stopping custom menu dji_glasses instance via dji_services...")
                self.run_in_dji_services("pkill -x dji_glasses 2>/dev/null; killall dji_glasses 2>/dev/null")
            time.sleep(0.25)

        if not stopped:
            self.shell(f"rm -f {DEVICE_LOCK} {DEVICE_ARM}")
            self.shell("setprop dji.glasses_service 1")
            return False, f"Timed out after {timeout_sec:.0f}s waiting for init.svc.dji_glasses==stopped"

        time.sleep(1.0)
        r_rm = self.shell(f"rm -f {DEVICE_LOCK} {DEVICE_ARM}")
        if r_rm.returncode != 0:
            self.shell("setprop dji.glasses_service 1")
            return False, f"Failed clearing lock/arm (stock UI restored): {r_rm.stderr or r_rm.stdout}"
        return True, "Stock UI stopped cleanly"

    def enable_adb_session(self, timeout_sec: float = 20.0) -> tuple[bool, str]:
        """Enable session-only root ADB on freshly booted N3 (01.00.0900).

        Uses `/data/dji/boot-adb.sh` if present, otherwise toggles `sys.usb.config`
        through `none` -> `rndis,mass_storage,bulk,acm,adb` with `service.adb.root=1`.
        Leaves boot partitions untouched; a reboot always returns the goggles to stock.
        """
        try:
            chk = self.shell("id", timeout=5.0)
            if chk.returncode == 0 and "uid=0" in chk.stdout:
                return True, "ADB root session already active"
        except Exception:
            pass

        self._log("ADB not connected — toggling USB gadget for session ADB...")
        cmd = (
            f"sh {DEVICE_BOOT_ADB} 2>/dev/null || "
            "(/system/bin/adb kill-server 2>/dev/null; setprop service.adb.root 1; "
            "setprop sys.usb.config none; sleep 1; "
            "setprop sys.usb.config rndis,mass_storage,bulk,acm,adb)"
        )
        try:
            rc, err = self.run_in_dji_services(cmd, timeout=20.0)
            if rc != 0:
                self._log(f"USB trigger returned rc={rc} ({err}); polling for ADB re-enumeration...")
        except Exception as exc:
            # Expected when `sys.usb.config none` drops USB bulk IN mid-request (Errno 32 Pipe error)
            self._log(f"USB re-enumerating after ADB toggle ({exc}); waiting for ADB...")

        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            try:
                chk = self.shell("id", timeout=5.0)
                if chk.returncode == 0 and "uid=0" in chk.stdout:
                    self._log("ADB root session active (uid=0).")
                    return True, "ADB root session enabled (session-only; resets on reboot)"
            except Exception:
                pass
            time.sleep(0.5)

        return False, f"Timed out after {timeout_sec:.0f}s waiting for ADB root session"

    def sync_video0_binary(self) -> tuple[bool, str]:
        """Validate and push standalone `n3_video0_rx` to `/data/local/tmp/odji/` (zero /vendor writes)."""
        src = bundled_video0_rx()
        if not src.is_file():
            return False, f"Bundled VIDEO0 receiver missing: {src}"
        try:
            validate_executable(src)
        except ElfValidationError as exc:
            return False, f"Invalid VIDEO0 receiver ELF ({src}): {exc}"

        want = hashlib.sha256(src.read_bytes()).hexdigest()
        manifest = src.parent / "SHA256SUMS.txt"
        if not manifest.is_file():
            return False, f"VIDEO0 binary manifest missing: {manifest}"
        expected_hash = ""
        for line in manifest.read_text(encoding="utf-8").splitlines():
            parts = line.strip().split()
            if len(parts) >= 2 and parts[-1] == src.name:
                expected_hash = parts[0].lower()
                break
        if not expected_hash:
            return False, f"VIDEO0 binary entry '{src.name}' missing from {manifest}"
        if expected_hash != want.lower():
            return False, (
                f"VIDEO0 binary manifest SHA-256 mismatch: "
                f"file={want[:12]} manifest={expected_hash[:12]}"
            )

        r_dir = self.shell(f"mkdir -p {DEVICE_SCRATCH}")
        if r_dir.returncode != 0:
            return False, f"Failed creating {DEVICE_SCRATCH}: {r_dir.stderr or r_dir.stdout}"

        r_cur = self.shell(f"sha256sum {DEVICE_VIDEO0_RX} 2>/dev/null | cut -d' ' -f1")
        if r_cur.returncode == 0 and r_cur.stdout.strip() == want:
            return True, f"VIDEO0 receiver up to date ({want[:12]})"

        r_push = self.adb("push", str(src), DEVICE_VIDEO0_RX, timeout=20.0)
        if r_push.returncode != 0:
            return False, f"adb push failed: {r_push.stderr or r_push.stdout}"
        r_ch = self.shell(f"chmod 755 {DEVICE_VIDEO0_RX} && sha256sum {DEVICE_VIDEO0_RX}")
        got = r_ch.stdout.strip().split()[0] if r_ch.stdout.strip() else ""
        if got != want:
            return False, f"VIDEO0 binary SHA-256 mismatch: host={want} device={got}"
        return True, f"Synced {DEVICE_VIDEO0_RX} ({want[:12]})"

    def setup_usb_forward(self, local_port: int, remote_port: int) -> tuple[bool, str]:
        """Forward localhost TCP port over driverless USB ADB bulk transport (no static IP)."""
        r = self.adb("forward", f"tcp:{local_port}", f"tcp:{remote_port}", timeout=10.0)
        if r.returncode != 0:
            return False, f"adb forward tcp:{local_port} tcp:{remote_port} failed: {(r.stderr or r.stdout).strip()}"
        self._log(f"USB ADB forward active: 127.0.0.1:{local_port} -> goggles:{remote_port} (no RNDIS IP required)")
        return True, f"Forwarded tcp:{local_port} -> tcp:{remote_port}"

    def remove_usb_forward(self, local_port: int) -> None:
        """Best-effort cleanup of an ADB TCP forward rule."""
        try:
            self.adb("forward", "--remove", f"tcp:{local_port}", timeout=5.0)
        except Exception:
            pass

    def start_receiver(self, cancel_event: threading.Event | None = None) -> tuple[bool, str]:
        """Prepare device, launch receiver (`video0` or `omx`), and wait for port 5572 LISTEN."""
        if cancel_event is not None and cancel_event.is_set():
            return False, "Cancelled before start"
        if self.cfg.auto_enable_adb:
            ok_adb, msg_adb = self.enable_adb_session()
            if not ok_adb:
                return False, msg_adb
            if cancel_event is not None and cancel_event.is_set():
                return False, "Cancelled during ADB setup"

        if self.cfg.receiver_backend == "video0":
            ok, msg = self.sync_video0_binary()
            if not ok:
                return False, msg
            ok, msg = self.stop_stock_ui()
            if not ok:
                return False, msg
            if not self._stop_video0_receiver():
                self.restore_stock_ui(stability_sec=0.0)
                return False, "Existing n3_video0_rx process did not terminate after SIGKILL"
            hud_flag = " --hud" if self.cfg.show_hud else ""
            launch = (
                f"nohup {DEVICE_VIDEO0_RX} --port {self.cfg.port} "
                f"--width {self.cfg.width} --height {self.cfg.height} "
                f"--nframes 8 --max-queued {self.cfg.video0_max_queued}{hud_flag} "
                f"> {DEVICE_VIDEO0_LOG} 2>&1 </dev/null &"
            )
            self._log(f"Launching VIDEO0 zero-copy receiver (zero /vendor writes): {DEVICE_VIDEO0_RX}")
            r_go = self.shell(launch, timeout=10.0)
            if r_go.returncode != 0:
                self.restore_stock_ui(stability_sec=0.0)
                return False, f"VIDEO0 launch failed (rc={r_go.returncode}): {r_go.stderr or r_go.stdout}"
        else:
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

            self._log(f"Launching OMX receiver in dji_services: {cmd}")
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
        start_wait = time.monotonic()
        deadline = start_wait + self.cfg.listen_timeout_sec
        self._log(f"Waiting for port {self.cfg.port} LISTEN on {self.cfg.host}...")
        while time.monotonic() < deadline:
            if cancel_event is not None and cancel_event.is_set():
                self.restore_stock_ui(stability_sec=0.0)
                return False, "Cancelled while waiting for receiver"
            hit = self.shell(f"grep -i ':{port_hex} .* 0A ' /proc/net/tcp /proc/net/tcp6 2>/dev/null")
            if hit.returncode == 0 and hit.stdout.strip():
                if self.cfg.transport_mode == "usb-adb":
                    ok_fwd, msg_fwd = self.setup_usb_forward(self.cfg.port, self.cfg.port)
                    if ok_fwd:
                        self._log(f"Receiver listening via driverless USB bulk (127.0.0.1:{self.cfg.port})")
                        return True, "Receiver ready (USB bulk)"
                    self.restore_stock_ui(stability_sec=0.0)
                    return False, msg_fwd
                if self.ping_host():
                    self._log(f"Receiver listening on {self.cfg.host}:{self.cfg.port}")
                    return True, "Receiver ready"
            if self.cfg.receiver_backend == "video0" and (time.monotonic() - start_wait) >= 1.5:
                alive = self.shell("pgrep -x n3_video0_rx 2>/dev/null")
                if not alive.stdout.strip():
                    tail = self.shell(f"tail -n 20 {DEVICE_VIDEO0_LOG} 2>&1").stdout.strip()
                    self.restore_stock_ui(stability_sec=0.0)
                    return False, f"n3_video0_rx exited before LISTEN: {tail or 'no log output'}"
            time.sleep(0.3)

        self.restore_stock_ui(stability_sec=0.0)
        return False, f"Timed out after {self.cfg.listen_timeout_sec}s waiting for port {self.cfg.port} LISTEN"

    def _stop_video0_receiver(self) -> bool:
        """Terminate any running `n3_video0_rx` process and verify exit (escalating to SIGKILL)."""
        self.shell("pkill -x n3_video0_rx 2>/dev/null || true")
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            chk = self.shell("pgrep -x n3_video0_rx 2>/dev/null")
            if not chk.stdout.strip():
                return True
            time.sleep(0.15)
        self.shell("pkill -9 -x n3_video0_rx 2>/dev/null || true")
        kill_deadline = time.monotonic() + 2.0
        while time.monotonic() < kill_deadline:
            chk = self.shell("pgrep -x n3_video0_rx 2>/dev/null")
            if not chk.stdout.strip():
                return True
            time.sleep(0.15)
        return False

    def restore_stock_ui(self, timeout_sec: float = 30.0, stability_sec: float = 4.0) -> tuple[bool, str]:
        """Restore stock goggle UI and verify `dji.glasses_service==1`, `running`, and `0x1c00`."""
        self._log("Restoring stock goggle UI...")
        v0_stopped = self._stop_video0_receiver()
        if not v0_stopped:
            self._log("WARNING: n3_video0_rx did not terminate cleanly after SIGTERM/SIGKILL.")
        if self.cfg.transport_mode == "usb-adb":
            self.remove_usb_forward(self.cfg.port)
        r_set = self.shell("setprop dji.glasses_service 1")
        if r_set.returncode != 0:
            return False, f"setprop dji.glasses_service 1 failed (rc={r_set.returncode}): {(r_set.stderr or r_set.stdout).strip()}"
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

        if not v0_stopped:
            return False, "Stock UI running, but n3_video0_rx did not terminate cleanly"
        self._log("Stock goggle UI verified running.")
        return True, "Stock UI running"

    def read_telemetry(self) -> GogglesTelemetry:
        """Fast read of live N3 battery %, voltage (mV), and max SoC die temp (°C) over ADB."""
        cmd = (
            "echo BAT=$(tail -c 4194304 /blackbox/system/system.log 2>/dev/null | grep cur_vol: | tail -n 1); "
            "echo TEMP=$(cat /sys/devices/platform/soc/f8100000.apb/f8046000.omc/temp* 2>/dev/null | tr '\\n' ' ')"
        )
        try:
            r = self.shell(cmd, timeout=3.0)
        except Exception:
            return GogglesTelemetry()
        if r.returncode != 0:
            return GogglesTelemetry()

        bat_pct: int | None = None
        bat_mv: int | None = None
        soc_c: float | None = None
        for line in r.stdout.splitlines():
            line = line.strip()
            if line.startswith("BAT="):
                m_cap = re.search(r'(?:capacity|batteryPercent)["\s,:=]+(\d+)', line)
                if m_cap:
                    bat_pct = int(m_cap.group(1))
                m_vol = re.search(r"cur_vol:(\d+)", line)
                if m_vol:
                    bat_mv = int(m_vol.group(1))
            elif line.startswith("TEMP="):
                vals: list[float] = []
                for tok in line[5:].split():
                    if tok.isdigit():
                        v = int(tok)
                        vals.append(v / 1000.0 if v > 1000 else float(v))
                if vals:
                    soc_c = max(vals)
        return GogglesTelemetry(battery_percent=bat_pct, battery_mv=bat_mv, soc_temp_c=soc_c)

    def read_device_logs(self) -> tuple[str, str]:
        if self.cfg.receiver_backend == "video0":
            v0_log = self.shell(f"tail -n 60 {DEVICE_VIDEO0_LOG} 2>&1").stdout.strip()
            pc_log = self.shell(f"tail -n 30 {DEVICE_LOG} 2>&1").stdout.strip()
            return v0_log, pc_log
        pc_log = self.shell(f"tail -n 60 {DEVICE_LOG} 2>&1").stdout.strip()
        ui_out = self.shell(f"tail -n 30 {DEVICE_UI_OUT} 2>&1").stdout.strip()
        return pc_log, ui_out

    def detect_windows_rndis_adapter(self) -> str:
        """Auto-detect the Windows network interface name for DJI Goggles N3 RNDIS."""
        if sys.platform != "win32":
            return ""
        ps_cmd = (
            "Get-NetAdapter -ErrorAction SilentlyContinue | "
            "Where-Object { $_.InterfaceDescription -match 'RNDIS|DJI' -or $_.PnPDeviceID -match 'VID_2CA3' } | "
            "Select-Object -First 1 -ExpandProperty Name"
        )
        try:
            r = self._run(["powershell", "-NoProfile", "-Command", ps_cmd], timeout=8.0)
            name = (r.stdout or "").strip()
            if r.returncode == 0 and name:
                return name
        except Exception:
            pass
        return ""

    def assign_windows_rndis_ip(self, adapter_name: str = "", ip: str = "192.168.60.1") -> tuple[bool, str]:
        """Assign static RNDIS host IP on Windows (auto-detects DJI RNDIS adapter if omitted)."""
        target = adapter_name.strip() or self.detect_windows_rndis_adapter()
        if not target:
            return False, "No DJI/RNDIS network adapter found. Connect goggles over USB first."
        r = self._run(
            ["netsh", "interface", "ip", "set", "address", f"name={target}", "static", ip, "255.255.255.0"],
            timeout=10.0,
        )
        if r.returncode != 0:
            return False, (r.stderr or r.stdout or f"Run as Administrator to assign static IP on '{target}'").strip()
        return True, f"Assigned {ip}/24 to '{target}'"

    def check_mi04_driver(self) -> tuple[str, str]:
        """Check whether DJI Goggles N3 USB interface MI_04 has WinUSB bound on Windows."""
        if sys.platform != "win32":
            return "unsupported", "Windows only"
        ps_cmd = (
            "$d = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | "
            "Where-Object { $_.InstanceId -match 'VID_2CA3&PID_0020&MI_04' } | Select-Object -First 1; "
            "if (-not $d) { Write-Output 'DISCONNECTED'; exit 0 }; "
            "$svc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_Service' -ErrorAction SilentlyContinue).Data; "
            "$prv = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_DriverProvider' -ErrorAction SilentlyContinue).Data; "
            "Write-Output \"FOUND|$svc|$prv|$($d.Status)\""
        )
        try:
            r = self._run(["powershell", "-NoProfile", "-Command", ps_cmd], timeout=8.0)
        except Exception as exc:
            return "needs_driver", f"Check failed: {exc}"
        out = (r.stdout or "").strip()
        if not out or out == "DISCONNECTED":
            return "disconnected", "N3 not connected over USB (ensure OTG Wired Connection is OFF)"
        if out.startswith("FOUND|"):
            parts = out.split("|")
            svc = parts[1] if len(parts) > 1 else ""
            prv = parts[2] if len(parts) > 2 else ""
            if svc.lower() == "winusb":
                return "ok", f"WinUSB ready (provider={prv or 'Windows'})"
            return "needs_driver", f"MI_04 bound to '{svc or 'none'}' (needs WinUSB for session ADB trigger)"
        return "needs_driver", out

    def launch_mi04_driver_installer(self) -> tuple[bool, str]:
        """Verify MI_04 WinUSB status or launch verified Zadig 2.9 elevated for MI_04 setup."""
        state, detail = self.check_mi04_driver()
        if state == "ok":
            return True, f"Already configured: {detail}"
        if state == "disconnected":
            return False, detail
        if state == "unsupported":
            return False, detail

        expected_sha = "4ecaa95df3da3621486a043aef8b3050b8bafe7c901402871e816229ef82039b"
        zadig_exe = find_zadig()
        if zadig_exe:
            z_path = Path(zadig_exe)
            got_sha = hashlib.sha256(z_path.read_bytes()).hexdigest().lower()
            if got_sha != expected_sha:
                return False, (
                    f"Bundled Zadig SHA-256 mismatch at {z_path}: "
                    f"expected {expected_sha[:12]}, got {got_sha[:12]}"
                )
        else:
            import urllib.request

            tools_dir = Path.home() / ".openn3display" / "tools"
            tools_dir.mkdir(parents=True, exist_ok=True)
            dst = tools_dir / "zadig-2.9.exe"
            if not dst.is_file() or hashlib.sha256(dst.read_bytes()).hexdigest().lower() != expected_sha:
                self._log("Downloading official Zadig 2.9 (pbatard/libwdi v1.5.1)...")
                url = "https://github.com/pbatard/libwdi/releases/download/v1.5.1/zadig-2.9.exe"
                tmp_dst = tools_dir / f".zadig-2.9.{os.getpid()}.tmp"
                try:
                    urllib.request.urlretrieve(url, tmp_dst)
                    got_sha = hashlib.sha256(tmp_dst.read_bytes()).hexdigest().lower()
                    if got_sha != expected_sha:
                        tmp_dst.unlink(missing_ok=True)
                        return False, f"Zadig SHA-256 mismatch: expected {expected_sha[:12]}, got {got_sha[:12]}"
                    tmp_dst.replace(dst)
                except Exception:
                    tmp_dst.unlink(missing_ok=True)
                    raise
            zadig_exe = str(dst)

        # Re-verify SHA-256 immediately before elevated launch to minimize TOCTOU window
        final_sha = hashlib.sha256(Path(zadig_exe).read_bytes()).hexdigest().lower()
        if final_sha != expected_sha:
            return False, f"Zadig SHA-256 verification failed right before launch: got {final_sha[:12]}"

        import ctypes

        ret = ctypes.windll.shell32.ShellExecuteW(None, "runas", zadig_exe, None, None, 1)
        if ret <= 32:
            return False, f"Failed to launch Zadig elevated (ShellExecute code {ret})"
        return True, (
            "Launched Zadig 2.9.\n\n"
            "1. Click Options -> List All Devices\n"
            "2. Select ONLY 'Interface 4' / 'BULK Interface (Interface 4)' (VID 2CA3, PID 0020, MI_04)\n"
            "3. Choose 'WinUSB' and click Install / Replace Driver\n\n"
            "Do NOT modify MI_00 (RNDIS) or MI_08 (ADB)."
        )

    def check_persistent_root(self) -> tuple[bool, str]:
        """Check whether `/cache/upgrade_test/persist.sh` boot persistence is armed."""
        probe_out = f"{DEVICE_SCRATCH}/pchk"
        # Keep command compact (<160 bytes) for dji_mb_ctrl payload size limit
        cmd = (
            f"P={PERSIST_DIR}; [ -f $P/persist.sh ] && [ -f $P/UP_INFO_BLK_UP_TEST_SAVED_CMD ] && "
            f"[ -s $P/upgrade_info ] && echo ARMED > {probe_out} || echo NO > {probe_out}"
        )
        rc, err = self.run_in_dji_services(cmd)
        if rc != 0:
            return False, f"Status check failed (rc={rc}): {err}"
        raw = self.shell(f"cat {probe_out} 2>/dev/null").stdout.strip()
        if raw.startswith("ARMED"):
            tail = self.shell(f"tail -n 3 {DEVICE_SCRATCH}/persist.log 2>/dev/null").stdout.strip()
            summary = " | ".join(ln.strip() for ln in tail.splitlines() if ln.strip())
            return True, f"ARMED (zero /vendor writes){(': ' + summary) if summary else ''}"
        return False, "NOT INSTALLED"

    def backup_persistent_root_state(self, backup_root: Path | None = None) -> Path:
        """Snapshot any existing `/cache/upgrade_test/` trigger files locally before modification."""
        import json
        from datetime import datetime

        root = backup_root or (Path.home() / ".openn3display" / "persist-backups")
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        dest = root / stamp
        suffix = 1
        while dest.exists():
            dest = root / f"{stamp}-{suffix}"
            suffix += 1
        dest.mkdir(parents=True, exist_ok=True)

        entries: dict[str, dict[str, object]] = {}
        for fname in ("persist.sh", "UP_INFO_BLK_UP_TEST_SAVED_CMD", "upgrade_info"):
            remote = f"{PERSIST_DIR}/{fname}"
            r = self.shell(
                f'if [ -f "{remote}" ]; then echo EXISTS; cat "{remote}"; else echo ABSENT; fi',
                timeout=8.0,
            )
            out = r.stdout or ""
            if out.startswith("EXISTS"):
                body = out[len("EXISTS"):].lstrip("\r\n").encode("utf-8", errors="replace")
                out_f = dest / fname
                out_f.write_bytes(body)
                entries[fname] = {
                    "existed": True,
                    "size": len(body),
                    "sha256": hashlib.sha256(body).hexdigest(),
                }
            else:
                entries[fname] = {"existed": False}

        (dest / "manifest.json").write_text(
            json.dumps({"created_at": stamp, "persist_dir": PERSIST_DIR, "files": entries}, indent=2) + "\n",
            encoding="utf-8",
        )
        (dest / "RECOVERY.txt").write_text(
            "OpenN3Display Persistent Root Recovery Notes\n"
            "============================================\n"
            "To remove Persistent Root and boot 100% stock:\n"
            "  openn3display uninstall-persist\n"
            "Or manually in ADB (via dji_services):\n"
            "  rm -f /cache/upgrade_test/UP_INFO_BLK_UP_TEST_SAVED_CMD "
            "/cache/upgrade_test/upgrade_info /cache/upgrade_test/persist.sh\n"
            "If /cache is formatted or DJI firmware updates, goggles simply boot stock;\n"
            "re-enable Session ADB via MI_04 USB trigger when needed.\n",
            encoding="utf-8",
        )
        return dest

    def install_persistent_root(self) -> tuple[bool, str]:
        """Install self-rearming `/cache/upgrade_test/persist.sh` (zero /vendor writes, zero devmem)."""
        if self.cfg.auto_enable_adb:
            ok_adb, msg_adb = self.enable_adb_session()
            if not ok_adb:
                return False, msg_adb

        compat = check_device_compatibility(self)
        if not compat.ok:
            return False, compat.reason

        try:
            backup_dir = self.backup_persistent_root_state()
            self._log(f"Backed up existing /cache/upgrade_test state to {backup_dir}")
        except Exception as exc:
            self._log(f"Warning: pre-install /cache/upgrade_test backup skipped ({exc})")
            backup_dir = None

        r_dir = self.shell(f"mkdir -p {DEVICE_SCRATCH}")
        if r_dir.returncode != 0:
            return False, f"Failed creating {DEVICE_SCRATCH}: {r_dir.stderr or r_dir.stdout}"

        cmd_bytes = PERSIST_ARMED_CMD.encode("ascii")
        tag_bytes = f"upgrade_tag:client_saved_cmd_size\nvalue:0x{len(cmd_bytes):x}\n".encode("ascii")
        sh_bytes = PERSIST_SCRIPT.replace("\r\n", "\n").encode("utf-8")

        stage_pairs = (
            ("persist.sh.stage", sh_bytes),
            ("blk.stage", cmd_bytes),
            ("tag.stage", tag_bytes),
        )
        tmp_files: list[Path] = []
        try:
            for name, payload in stage_pairs:
                with tempfile.NamedTemporaryFile(delete=False) as tf:
                    tf.write(payload)
                    local_p = Path(tf.name)
                tmp_files.append(local_p)
                r_push = self.adb("push", str(local_p), f"{DEVICE_SCRATCH}/{name}", timeout=15.0)
                if r_push.returncode != 0:
                    return False, f"adb push {name} failed: {r_push.stderr or r_push.stdout}"
        finally:
            for p in tmp_files:
                try:
                    p.unlink(missing_ok=True)
                except OSError:
                    pass

        # Split across two short dji_services commands to stay well under dji_mb_ctrl's ~256B limit
        self._log("Installing /cache/upgrade_test/persist.sh via dji_services (zero /vendor writes)...")
        rc1, err1 = self.run_in_dji_services(
            f"mkdir -p {PERSIST_DIR}; "
            f"cp {DEVICE_SCRATCH}/persist.sh.stage {PERSIST_DIR}/persist.sh; "
            f"chmod 755 {PERSIST_DIR}/persist.sh"
        )
        if rc1 != 0:
            return False, f"Failed installing persist.sh (rc={rc1}): {err1}"

        rc2, err2 = self.run_in_dji_services(
            f"cp {DEVICE_SCRATCH}/blk.stage {PERSIST_DIR}/UP_INFO_BLK_UP_TEST_SAVED_CMD; "
            f"cp {DEVICE_SCRATCH}/tag.stage {PERSIST_DIR}/upgrade_info; sync"
        )
        if rc2 != 0:
            return False, f"Failed arming upgrade_test trigger (rc={rc2}): {err2}"

        armed, detail = self.check_persistent_root()
        if not armed:
            return False, f"Post-install verification failed: {detail}"
        self._log(f"Persistent root installed and verified: {detail}")
        b_note = f" Pre-install backup saved to {backup_dir}." if backup_dir else ""
        return (
            True,
            f"Persistent root armed in {PERSIST_DIR} (zero /vendor writes).{b_note}\n"
            "Next step: reboot goggles once and click Refresh Status to verify untethered boot re-arm.",
        )

    def uninstall_persistent_root(self) -> tuple[bool, str]:
        """Remove `/cache/upgrade_test/persist.sh` and trigger files so goggles boot 100% stock."""
        if self.cfg.auto_enable_adb:
            ok_adb, msg_adb = self.enable_adb_session()
            if not ok_adb:
                return False, msg_adb

        self._log("Removing /cache/upgrade_test persistence files...")
        rc, err = self.run_in_dji_services(
            f"rm -f {PERSIST_DIR}/UP_INFO_BLK_UP_TEST_SAVED_CMD "
            f"{PERSIST_DIR}/upgrade_info {PERSIST_DIR}/persist.sh {PERSIST_DIR}/persist.log; sync"
        )
        if rc != 0:
            return False, f"Failed removing persistence files (rc={rc}): {err}"
        self.shell(
            f"rm -f {DEVICE_SCRATCH}/persist.sh.stage {DEVICE_SCRATCH}/blk.stage "
            f"{DEVICE_SCRATCH}/tag.stage {DEVICE_SCRATCH}/pchk {DEVICE_SCRATCH}/persist.log 2>/dev/null || true"
        )

        armed, detail = self.check_persistent_root()
        if armed:
            return False, f"Persistence still appears armed after removal: {detail}"
        self._log("Persistent root uninstalled; goggles will boot 100% stock.")
        return True, "Persistent root removed (goggles will boot 100% stock on next reboot)"
