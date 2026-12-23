# SPDX-License-Identifier: GPL-3.0-or-later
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
from typing import Callable, Literal

from . import package_check
from .compat import check_device_compatibility, load_compatibility_manifest
from .config import StreamConfig
from .elf_validate import ElfValidationError, validate_executable
from .paths import bundled_adb, bundled_launcher_sh, bundled_video0_rx, find_adb, find_opendji_root, find_zadig

DEVICE_SCRATCH = "/data/local/tmp/odji"
# The PC's address on the goggles' USB (RNDIS) network, and how its adapter is recognised:
# DJI's USB vendor ID in the adapter's PnP ID (USB\VID_2CA3&PID_0020&MI_00\...).
RNDIS_HOST_IP = "192.168.60.1"
DJI_USB_VID_MATCH = "VID_2CA3&"
_NM_CON_NAME = "openn3display"  # dedicated NetworkManager profile for the goggles' USB link
# Run by ensure_scratch(). -h: change a link itself, never what it points to. The three
# names inside are ours and may not be there yet. dji_mb_ctrl takes short commands only.
_UNLOCK_SCRATCH = (
    "cd /data/local/tmp && L=u:object_r:system_data_file:s0 && chcon -h $L . && "
    "{ chcon -hR $L odji die_probe s2_usb3_ctl 2>/dev/null; true; }"
)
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
BOOT_ID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
case "$BOOT_ID" in ''|*[!0-9a-f-]*) exit 0 ;; esac
mkdir -p /data/local/tmp/odji || exit 1
mkdir "/data/local/tmp/odji/persist_boot_${BOOT_ID}.done" 2>/dev/null || exit 0
# /data is small: drop the markers of earlier boots and keep both logs under 512 KiB.
for d in /data/local/tmp/odji/persist_boot_*.done; do
  [ "$d" = "/data/local/tmp/odji/persist_boot_${BOOT_ID}.done" ] || rmdir "$d" 2>/dev/null
done
for f in "$LOG" "$LOG2"; do
  [ -f "$f" ] && [ $(wc -c < "$f") -gt 524288 ] 2>/dev/null && T=$(tail -n 500 "$f") && printf '%s\\n' "$T" > "$f"
done
log "persist_ran_boot_${BOOT}_$(date +%s) ctx=${CTX}"

# 0) Boots in a row that ended within 60 s. Read once, then count this boot at once,
# so section 3 sees the value this boot started with and a boot that ends at any point
# still counts. Section 1's background job clears the count at 60 s.
EARLY=$(cat /cache/upgrade_test/early_boots 2>/dev/null)
case "$EARLY" in ''|*[!0-9]*) EARLY=0 ;; esac
echo $((EARLY + 1)) > /cache/upgrade_test/early_boots

# 1) Arm the next boot. upgrade_test clears the trigger just before it starts this
# script, so a boot that ends before the trigger is written again loses ADB and the
# menu (2026-12-15, boot 313; v0.6.2 field report after reboot,sysmode, where the
# background job had not run yet). So the trigger is written here in the foreground,
# before any background job starts, and then checked once a second for 20 s. After 3
# boots in a row that ended within 60 s, wait 8 s first and skip on_boot.sh (section
# 3): a start that keeps failing then ends in a stock boot. The count is cleared only
# at 60 s, so a boot that ends while the menu attaches (15-30 s after boot) still counts.
CMD="/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test"
LEN=$(printf '%s' "$CMD" | busybox wc -c)
arm() {
  [ -f /cache/upgrade_test/persist.sh ] || return 1
  if [ "$(cat /cache/upgrade_test/UP_INFO_BLK_UP_TEST_SAVED_CMD 2>/dev/null)" != "$CMD" ] ||
     ! grep -q client_saved_cmd_size /cache/upgrade_test/upgrade_info 2>/dev/null; then
    printf '%s' "$CMD" > /cache/upgrade_test/UP_INFO_BLK_UP_TEST_SAVED_CMD
    printf 'upgrade_tag:client_saved_cmd_size\\nvalue:0x%x\\n' "$LEN" > /cache/upgrade_test/upgrade_info
    log "rearmed_boot_${BOOT}_$(date +%s) len=${LEN}"
    sync
  fi
}
[ "$EARLY" -ge 3 ] || arm
sync
(
  WAITED=0
  if [ "$EARLY" -ge 3 ]; then
    log "rearm_delayed_boot_${BOOT} early_boots=${EARLY}"
    sleep 8
    WAITED=8
  fi
  I=0
  while [ $I -lt 20 ]; do
    arm || exit 0
    sleep 1
    I=$((I + 1))
  done
  sleep $((60 - 20 - WAITED))
  [ -f /cache/upgrade_test/persist.sh ] || exit 0
  echo 0 > /cache/upgrade_test/early_boots
  sync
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
  if [ "$EARLY" -ge 3 ]; then
    log "on_boot_skipped_boot_${BOOT} early_boots=${EARLY}"
  elif [ -f /data/dji/on_boot.sh ]; then
    log "on_boot_start_boot_${BOOT}"
    /system/bin/sh /data/dji/on_boot.sh >> "$LOG" 2>&1
    log "on_boot_rc_$?_boot_${BOOT}"
  fi
) >/dev/null 2>&1 </dev/null &
"""

# What install_persistent_root put on the goggles. su may not read /cache/upgrade_test,
# and asking the USB helper restarts ADB, so the script's hash is kept here as well.
PERSIST_RECORD = "/data/dji/.n3_persist.sha256"
PERSIST_HASH = hashlib.sha256(PERSIST_SCRIPT.encode("utf-8")).hexdigest()

PersistState = Literal["on", "older", "restart", "off"]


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


def is_admin() -> bool:
    import ctypes

    return bool(ctypes.windll.shell32.IsUserAnAdmin())


def run_as_admin(tool: str, args: list[str], timeout: float = 60.0) -> tuple[bool, str]:
    """Run one Windows system tool after Windows has asked the user for permission."""
    import ctypes
    from ctypes import wintypes

    class Info(ctypes.Structure):  # SHELLEXECUTEINFOW
        _fields_ = [
            ("cbSize", wintypes.DWORD), ("fMask", wintypes.ULONG), ("hwnd", wintypes.HWND),
            ("lpVerb", wintypes.LPCWSTR), ("lpFile", wintypes.LPCWSTR), ("lpParameters", wintypes.LPCWSTR),
            ("lpDirectory", wintypes.LPCWSTR), ("nShow", ctypes.c_int), ("hInstApp", wintypes.HINSTANCE),
            ("lpIDList", ctypes.c_void_p), ("lpClass", wintypes.LPCWSTR), ("hkeyClass", wintypes.HKEY),
            ("dwHotKey", wintypes.DWORD), ("hIcon", wintypes.HANDLE), ("hProcess", wintypes.HANDLE),
        ]

    system = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32"
    info = Info(cbSize=ctypes.sizeof(Info), fMask=0x40, lpVerb="runas", lpFile=str(system / tool),
                lpParameters=subprocess.list2cmdline(args), lpDirectory=str(system), nShow=0)
    shell32 = ctypes.WinDLL("shell32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32")
    kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    if not shell32.ShellExecuteExW(ctypes.byref(info)):
        if ctypes.get_last_error() == 1223:  # ERROR_CANCELLED
            return False, "Windows permission wasn't given."
        return False, f"Windows couldn't start {tool} (error {ctypes.get_last_error()})."
    try:
        if kernel32.WaitForSingleObject(info.hProcess, int(timeout * 1000)):
            return False, f"{tool} did not finish in {timeout:.0f} s."
        code = wintypes.DWORD()
        kernel32.GetExitCodeProcess(info.hProcess, ctypes.byref(code))
        return (True, "") if code.value == 0 else (False, f"{tool} failed (code {code.value}).")
    finally:
        kernel32.CloseHandle(info.hProcess)


# Ask the menu supervisor for the DJI screen, so that it returns with Settings > Analog;
# `setprop dji.glasses_service 1` starts it without. Fails when there is no menu, no
# supervisor of this boot, no answer (it may first have to let a UI settle for 15 s), or
# the screen goes away again within 3 s. The caller then starts the plain screen.
# n3_video0_rx.c holds the same text for when the PC is gone.
MENU_UI_SH = r'''sock() { grep -c 0x1c00 /proc/net/unix; }
menu_ui() {
cd /data/local/tmp/odji 2>/dev/null && [ -f /vendor/mod_n3_menu.so ] && [ ! -e no_menu ] || return 1
[ "$(getprop init.svc.dji_glasses)" != running ] || return 1
b=$(cat /proc/sys/kernel/random/boot_id); hb=
[ ! -e menu_helper.lock ] || read hb _ < menu_helper.lock
{ [ -s menu_helper.pid ] && [ "$hb" = "$b" ]; } || { [ -s menu_supervisor.pid ] && [ -e "boot_$b.done" ]; } || return 1
i=0
while [ "$(sock)" != 0 ]; do
[ $i -lt 25 ] || { [ "$(sock)" = 1 ]; return; }
sleep 0.2; i=$((i+1))
done
[ -e glasses_start ] || [ -e glasses_launch.lock ] || echo 1 > glasses_start
i=0
while [ $i -lt 110 ]; do
sleep 0.2; i=$((i+1))
[ ! -e glasses_start ] && [ "$(sock)" = 1 ] || continue
sleep 3; break
done
rm -f glasses_start
[ "$(sock)" = 1 ]
}
'''

PERSIST_UNKNOWN = "Status check failed"  # check_persistent_root() got no answer: neither yes nor no
_DJI_SERVICES_LOCK = threading.RLock()
_LAST_ADB_RESTART_AT = 0.0
# The blackbox RCE replies before its injected shell command finishes; off Windows, where no
# adb-server cycle spaces them, wait this long so back-to-back DUML calls don't race.
_DUML_SETTLE_SEC = 2.0
_goggles_serial = ""  # stays empty while the goggles are the only device on adb
_NAME_SH = "echo DEV=$(getprop ro.product.device)"


class AdbTimeout(subprocess.TimeoutExpired):
    """The normal text is the whole command line, with the reason behind it."""

    def __str__(self) -> str:
        return f"The goggles didn't answer within {self.timeout:g} s."


def _device_name(out: str | None) -> str:
    """The device name in the output of _NAME_SH, or "" if it isn't there."""
    m = re.search(r"^DEV=(\S+)", out or "", re.M)
    return m.group(1) if m else ""


def _is_another_device(name: str) -> bool:
    """True for a phone or an emulator. No name is no proof: the goggles may still be starting."""
    return bool(name) and name not in load_compatibility_manifest()["targets"]


def running_images(exe_name: str) -> list[str]:
    """Full paths of the running processes called ``exe_name`` (Windows; [] elsewhere or on error)."""
    if sys.platform != "win32":
        return []
    try:
        import ctypes
        from ctypes import wintypes

        class _Entry(ctypes.Structure):  # PROCESSENTRY32W
            _fields_ = [
                ("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ProcessID", wintypes.DWORD),
                ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wintypes.DWORD),
                ("cntThreads", wintypes.DWORD), ("th32ParentProcessID", wintypes.DWORD),
                ("pcPriClassBase", ctypes.c_long), ("dwFlags", wintypes.DWORD), ("szExeFile", ctypes.c_wchar * 260),
            ]

        k32 = ctypes.WinDLL("kernel32", use_last_error=True)  # type: ignore[attr-defined]
        k32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
        k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
        k32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Entry)]
        k32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Entry)]
        k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        k32.OpenProcess.restype = wintypes.HANDLE
        k32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                   ctypes.POINTER(wintypes.DWORD)]
        k32.CloseHandle.argtypes = [wintypes.HANDLE]
        snap = k32.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
        if not snap or snap == wintypes.HANDLE(-1).value:
            return []
        found: list[str] = []
        try:
            entry = _Entry()
            entry.dwSize = ctypes.sizeof(_Entry)
            more = k32.Process32FirstW(snap, ctypes.byref(entry))
            while more:
                if entry.szExeFile.lower() == exe_name.lower():
                    h = k32.OpenProcess(0x1000, False, entry.th32ProcessID)  # QUERY_LIMITED_INFORMATION
                    if h:
                        try:
                            buf = ctypes.create_unicode_buffer(32768)
                            size = wintypes.DWORD(len(buf))
                            if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
                                found.append(buf.value)
                        finally:
                            k32.CloseHandle(h)
                more = k32.Process32NextW(snap, ctypes.byref(entry))
        finally:
            k32.CloseHandle(snap)
        return found
    except (AttributeError, OSError, ValueError):
        return []


def _same_file(a: str | Path, b: str | Path) -> bool:
    return os.path.normcase(os.path.realpath(a)) == os.path.normcase(os.path.realpath(b))


def stop_bundled_adb_server(
    *,
    images: Callable[[str], list[str]] = running_images,
    run: Callable[..., object] = subprocess.run,
    wait_sec: float = 3.0,
) -> bool:
    """Stop the adb server if it runs from this app's own bin\\adb.exe. True if one was stopped.

    That server outlives the app and keeps bin\\adb.exe open, so Windows can't replace the
    app folder (in-app update) or delete it. A server started from another adb (Android
    Studio, platform-tools on PATH) belongs to the user and is left alone.
    """
    ours = bundled_adb()
    if ours is None or not any(_same_file(p, ours) for p in images("adb.exe")):
        return False
    flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
    try:
        run([str(ours), "kill-server"], capture_output=True, timeout=10.0, creationflags=flags)
    except (OSError, subprocess.SubprocessError):
        return False
    deadline = time.monotonic() + wait_sec  # the server exits a moment after it answers
    while time.monotonic() < deadline and any(_same_file(p, ours) for p in images("adb.exe")):
        time.sleep(0.1)
    return True


def _linux_rndis_iface() -> str:
    """The Linux network interface backed by the goggles' USB device (2ca3:0020), or "".

    Matched on the USB vendor/product behind the netdev, not a name, so a phone's USB tether
    or a dock is never picked up.
    """
    import glob

    for dev_link in glob.glob("/sys/class/net/*/device"):
        usb_dir = Path(dev_link).resolve().parent  # .../usbN/<bus-port> holds idVendor/idProduct
        try:
            vid = (usb_dir / "idVendor").read_text().strip().lower()
            pid = (usb_dir / "idProduct").read_text().strip().lower()
        except OSError:
            continue
        if vid == "2ca3" and pid == "0020":
            return Path(dev_link).parent.name
    return ""


class DeviceController:
    """Manages ADB commands, RNDIS health, safe UI start/stop sequencing, and launcher execution."""

    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.adb_exe = find_adb(cfg.adb_path)
        self.on_log = on_log
        self.encoder = ""  # the working encoder found by the checks before a stream

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)

    def _run(self, cmd: list[str], timeout: float = 20.0, **text: str) -> subprocess.CompletedProcess:
        flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, creationflags=flags, **text)

    def adb_command(self, *args: str) -> list[str]:
        return [self.adb_exe, *(("-s", _goggles_serial) if _goggles_serial else ()), *args]

    def adb(self, *args: str, timeout: float = 20.0) -> subprocess.CompletedProcess:
        """Run one adb command. With several devices on adb it goes to the goggles only."""
        if args[0] in ("kill-server", "start-server", "devices"):
            return self._adb([self.adb_exe, *args], timeout)
        used = _goggles_serial
        r = self._adb(self.adb_command(*args), timeout)
        # With both of these adb ran nothing, so the command can safely be sent again.
        wrong = f"device '{used}' not found" if used else "more than one device"
        if r.returncode and wrong in (r.stderr or ""):
            why = self._find_goggles()
            if why:
                r.stderr = why
            elif _goggles_serial != used:
                r = self._adb(self.adb_command(*args), timeout)
        return r

    def _find_goggles(self) -> str:
        """Find the goggles among several devices. Returns what is wrong, or ""."""
        global _goggles_serial
        rows = [ln.split() for ln in self._adb([self.adb_exe, "devices"], 10.0).stdout.splitlines()[1:]]
        found = []
        for serial in [row[0] for row in rows if row[1:2] == ["device"]]:
            try:
                name = _device_name(self._adb([self.adb_exe, "-s", serial, "shell", _NAME_SH], 5.0).stdout)
            except subprocess.TimeoutExpired:
                continue
            if name and not _is_another_device(name):
                found.append(serial)
        if len(found) > 1:
            return "More than one pair of goggles is connected. Unplug all but one."
        if found:
            _goggles_serial = found[0]
        return ""

    def _adb(self, cmd: list[str], timeout: float) -> subprocess.CompletedProcess:
        # The goggles send UTF-8 on every PC. Read in the encoding of a Chinese Windows, a dash in
        # a log raises and stdout is None. PowerShell and netsh do use the PC's encoding: not in _run.
        try:
            return self._run(cmd, timeout=timeout, encoding="utf-8", errors="replace")
        except subprocess.TimeoutExpired as exc:
            raise AdbTimeout(exc.cmd, exc.timeout) from exc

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

    def adb_answers(self) -> bool:
        """One `adb get-state`: True if the goggles answer now. A phone doesn't count.

        The idle watch calls this once per tick; every call starts an adb.exe process.
        """
        try:
            st_r = self.adb("get-state", timeout=2.0)
            if st_r.returncode == 0 and "device" in (st_r.stdout or "").lower():
                if _goggles_serial or not _is_another_device(_device_name(self.shell(_NAME_SH, timeout=2.0).stdout)):
                    return True
        except Exception:
            pass
        return False

    def wait_for_adb_ready(self, timeout: float = 4.0) -> bool:
        """Poll `adb get-state` briefly until the goggles answer. A phone doesn't count.

        A transport left `offline` by a DUML USB toggle won't clear on a bare get-state, so kick
        it once with `adb reconnect offline`.
        """
        deadline = time.monotonic() + timeout
        kicked = False
        while time.monotonic() < deadline:
            if self.adb_answers():
                return True
            if not kicked:
                kicked = True
                try:
                    self.adb("reconnect", "offline", timeout=5.0)
                except Exception:
                    pass
            time.sleep(0.2)
        return False

    def query_status(self) -> DeviceStatus:
        st = DeviceStatus()
        st.rndis_ok = self.ping_host()
        status_cmd = (
            "echo PROP=$(getprop dji.glasses_service); "
            "echo SVC=$(getprop init.svc.dji_glasses); "
            "grep -q 0x1c00 /proc/net/unix && echo MB=1 || echo MB=0; "
            f"grep -iq ':{self.cfg.port:04X} .* 0A ' /proc/net/tcp /proc/net/tcp6 2>/dev/null && echo LISTEN=1 || echo LISTEN=0; "
            "echo VMOUNT=$(mount | grep ' /vendor ' | head -n 1); "
            "echo MD5_EXP=$(md5sum /vendor/mod_pc_display_exp.so 2>/dev/null | cut -d' ' -f1); "
            "echo MD5_STOCK=$(md5sum /vendor/mod_pc_display.so 2>/dev/null | cut -d' ' -f1); "
            "echo MD5_HOOK=$(md5sum /vendor/mod_display_hook.so 2>/dev/null | cut -d' ' -f1); "
            "echo BAT=$(tail -c 4194304 /blackbox/system/system.log 2>/dev/null | grep cur_vol: | tail -n 1)"
        )
        r: subprocess.CompletedProcess | None = None
        for attempt in range(2):
            try:
                r = self.shell(status_cmd, timeout=15.0)
            except Exception as exc:
                if attempt == 0 and (time.monotonic() - _LAST_ADB_RESTART_AT) < 5.0:
                    self.wait_for_adb_ready(timeout=3.0)
                    continue
                st.error = str(exc)
                return st
            if r.returncode == 0:
                break
            err_txt = (r.stderr or r.stdout or "").lower()
            if attempt == 0 and (
                (time.monotonic() - _LAST_ADB_RESTART_AT) < 5.0
                or "offline" in err_txt
                or "authorizing" in err_txt
            ):
                self.wait_for_adb_ready(timeout=3.0)
                continue
            st.error = (r.stderr or r.stdout).strip()
            return st
        if r is None or r.returncode != 0:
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
        global _LAST_ADB_RESTART_AT
        opendji_root = find_opendji_root(self.cfg.opendji_root)
        tools_root = Path(opendji_root) / "tools" / "root"
        if not package_check.complete(opendji_root):
            return 1, package_check.INCOMPLETE

        if str(tools_root) not in sys.path:
            sys.path.insert(0, str(tools_root))

        import libusb_package
        import usb.core
        import vendor_push as vp  # type: ignore

        with _DJI_SERVICES_LOCK:
            had_adb = False
            try:
                st_r = self.adb("get-state", timeout=2.0)
                had_adb = st_r.returncode == 0 and "device" in (st_r.stdout or "").lower()
            except Exception:
                had_adb = False

            backend = libusb_package.get_libusb1_backend()
            orig_find = usb.core.find
            usb.core.find = lambda *a, **kw: orig_find(*a, **{**kw, "backend": kw.get("backend") or backend})

            # WinUSB is exclusive: on Windows adb must release the device before the DUML helper can
            # claim it. On Linux adb (ff/42/01) and DUML (MI_04, ff/43/01) are separate USB interfaces
            # and coexist; cycling the adb server there wedges the transport `offline` instead.
            cycle = sys.platform == "win32"
            if cycle:
                self.adb("kill-server", timeout=15.0)
            try:
                rc, _out, err = vp.rce_cmd(command, timeout=timeout)
            finally:
                usb.core.find = orig_find
                if cycle:
                    self.adb("start-server", timeout=20.0)
                    _LAST_ADB_RESTART_AT = time.monotonic()
                else:
                    time.sleep(_DUML_SETTLE_SEC)  # the adb cycle used to supply this spacing
            if had_adb:
                self.wait_for_adb_ready(timeout=30.0)
            return rc, err

    def ensure_scratch(self) -> tuple[bool, str]:
        """Create the app's folder on the goggles, and unlock it if the security policy blocks it.

        On some goggles /data/local/tmp has Android's usual label, shell_data_file. The N3's
        policy gives root over ADB (u:r:su:s0) no rights on that label, so even mkdir fails.
        dji_services may change it to system_data_file, the label of the rest of /data. No DJI
        program loses access by that.
        """
        create = f"mkdir -p {DEVICE_SCRATCH} && [ -w {DEVICE_SCRATCH} ] && [ -x {DEVICE_SCRATCH} ]"
        r = self.shell(create)
        if r.returncode == 0:
            return True, ""
        why = (r.stderr or r.stdout or "Permission denied").strip()
        failed = f"Failed creating {DEVICE_SCRATCH}: {why}"
        if "Permission denied" not in why or "uid=0" not in (self.shell("id").stdout or ""):
            return False, failed
        compat = check_device_compatibility(self)
        if not compat.ok:
            return False, compat.reason

        self._log(f"The goggles block {DEVICE_SCRATCH}; unlocking it...")
        try:
            rc, err = self.run_in_dji_services(_UNLOCK_SCRATCH)
        except Exception as exc:
            rc, err = 1, str(exc) or type(exc).__name__
        if rc != 0:
            return False, f"The goggles block {DEVICE_SCRATCH}, and unlocking it failed: {err or f'rc={rc}'}"
        r = self.shell(create)
        if r.returncode != 0:
            why = (r.stderr or r.stdout or "Permission denied").strip()
            return False, f"The goggles still block {DEVICE_SCRATCH} after unlocking it: {why}"
        return True, ""

    def sync_launcher_script(self) -> tuple[bool, str]:
        """Push LF-normalized `run_pcd_exp.sh` to `/data/local/tmp/odji/` and verify SHA-256."""
        src = bundled_launcher_sh()
        if not src.is_file():
            return False, f"Bundled launcher missing: {src}"
        data = src.read_bytes().replace(b"\r\n", b"\n")
        want = hashlib.sha256(data).hexdigest()

        ok, msg = self.ensure_scratch()
        if not ok:
            return False, msg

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
            # A request left by the last stream would open the DJI screen on top of this one.
            "rm -f /data/local/tmp/odji/glasses_start; "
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
            if not self._menu_ui_is_up():  # it refused to stop, so it is still there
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
        def root() -> bool:
            chk = self.shell(f"id; {_NAME_SH}", timeout=5.0)
            # An emulator has root too.
            return chk.returncode == 0 and "uid=0" in chk.stdout and not _is_another_device(_device_name(chk.stdout))

        try:
            if root():
                return True, "ADB root session already active"
        except FileNotFoundError:
            return False, "adb.exe wasn't found on this PC. Use the portable version of the app, or install adb."
        except Exception:
            pass

        self._log("ADB not connected — toggling USB gadget for session ADB...")
        cmd = (
            f"sh {DEVICE_BOOT_ADB} 2>/dev/null || "
            "(/system/bin/adb kill-server 2>/dev/null; setprop service.adb.root 1; "
            "setprop sys.usb.config none; sleep 1; "
            "setprop sys.usb.config rndis,mass_storage,bulk,acm,adb)"
        )
        why = ""  # set when the goggles never got the command
        try:
            rc, err = self.run_in_dji_services(cmd, timeout=20.0)
            if rc != 0:
                self._log(f"USB trigger returned rc={rc} ({err}); polling for ADB re-enumeration...")
            if err == package_check.INCOMPLETE:
                why = err  # keep the normal grace period for ADB that is already starting
            elif rc in (1, 4):  # the helper is missing, or it can't open the goggles on USB
                why = f"The app couldn't reach the goggles over USB: {err or f'code {rc}'}"
        except ImportError as exc:
            why = f"A part of the app is missing: {exc}"
            self._log(why)
        except Exception as exc:
            # Expected when `sys.usb.config none` drops USB bulk IN mid-request (Errno 32 Pipe error)
            self._log(f"USB re-enumerating after ADB toggle ({exc}); waiting for ADB...")

        # Without the command only Persistent Root can still bring ADB up, right after a start.
        deadline = time.monotonic() + (min(timeout_sec, 5.0) if why else timeout_sec)
        while time.monotonic() < deadline:
            try:
                if root():
                    self._log("ADB root session active (uid=0).")
                    return True, "ADB root session enabled (session-only; resets on reboot)"
            except Exception:
                pass
            time.sleep(0.5)

        return False, why or f"Timed out after {timeout_sec:.0f}s waiting for ADB root session"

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

        ok, msg = self.ensure_scratch()
        if not ok:
            return False, msg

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

    def start_receiver(
        self,
        cancel_event: threading.Event | None = None,
        on_check: Callable[[str, str, str], None] | None = None,
    ) -> tuple[bool, str]:
        """Prepare device, launch receiver (`video0` or `omx`), and wait for port 5572 LISTEN.

        Every check that can fail runs first, while the DJI screen is still on
        (stream_checks.py). ``on_check`` hears about each one.

        Any exception (adb timeout, Ctrl+C, a lost USB link) after the stock UI may
        have been stopped brings the stock UI back before it propagates, so the
        goggles are never left without a UI by a failed start.
        """
        from .stream_checks import run_checks

        ok, msg = run_checks(self, cancel_event, on_check)
        if not ok:
            return False, msg
        try:
            return self._start_receiver_impl(cancel_event)
        except BaseException:
            try:
                self.restore_stock_ui(stability_sec=0.0)
            except Exception as exc:
                self._log(f"Stock UI restore after failed start raised: {exc}")
            raise

    def _start_receiver_impl(self, cancel_event: threading.Event | None = None) -> tuple[bool, str]:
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
            # Stop any old receiver (and its pending stock-UI restore helper) first,
            # so nothing can bring the stock UI back after we stop it below.
            if not self._stop_video0_receiver():
                return False, "Existing n3_video0_rx process did not terminate after SIGKILL"
            ok, msg = self.stop_stock_ui()
            if not ok:
                return False, msg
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
        """Terminate any running `n3_video0_rx` process and verify exit (escalating to SIGKILL).

        Also cancels a pending self-restore helper (`n3_v0_restore`) left by a
        receiver whose client vanished, so it cannot bring the stock UI back in the
        middle of a new start.
        """
        self.shell("pkill -f '[n]3_v0_restore' 2>/dev/null; pkill -x n3_video0_rx 2>/dev/null || true")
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

    def _menu_ui_is_up(self) -> bool:
        """Is the UI running that the menu supervisor started itself, which init knows nothing about?

        Asked twice, because a UI that is just being stopped looks the same for a moment.
        """
        ask = (
            "[ \"$(getprop init.svc.dji_glasses)\" = stopped ] && "
            "[ \"$(grep -c 0x1c00 /proc/net/unix)\" = 1 ] && echo MENU_UI"
        )
        for wait in (0.0, 1.5):
            time.sleep(wait)
            if (self.shell(ask).stdout or "").strip() != "MENU_UI":
                return False
        return True

    def _start_menu_ui(self) -> bool:
        """Bring the DJI screen back with Settings > Analog. False if that menu isn't there or didn't answer."""
        try:
            r = self.shell(f"{MENU_UI_SH}menu_ui && echo MENU_BACK; true", timeout=60.0)
        except subprocess.TimeoutExpired:
            return False
        return "MENU_BACK" in (r.stdout or "")

    def restore_stock_ui(self, timeout_sec: float = 30.0, stability_sec: float = 4.0) -> tuple[bool, str]:
        """Bring the DJI screen back: with Settings > Analog if installed, else the plain one, and verify it."""
        self._log("Restoring stock goggle UI...")
        v0_stopped = self._stop_video0_receiver()
        if not v0_stopped:
            self._log("WARNING: n3_video0_rx did not terminate cleanly after SIGTERM/SIGKILL.")
        if self.cfg.transport_mode == "usb-adb":
            self.remove_usb_forward(self.cfg.port)
        if self._menu_ui_is_up():
            # Starting the stock UI as well would leave two fighting over the display.
            self._log("The goggles' UI is already running, with the Analog menu.")
            if not v0_stopped:
                return False, "The goggles' UI is running, but n3_video0_rx did not terminate cleanly"
            return True, "The goggles' UI is already running"
        if self._start_menu_ui():
            if not v0_stopped:
                return False, "The goggles' UI is running, but n3_video0_rx did not terminate cleanly"
            self._log("The DJI screen is back, with Settings > Analog.")
            return True, "The DJI screen is back, with Settings > Analog"
        r_lock = self.shell(
            'b=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null); '
            'l=$(cat /data/local/tmp/odji/rf-switch.lock/boot_id 2>/dev/null); '
            '[ -n "$b" ] && [ "$b" = "$l" ] && echo LOCKED || echo FREE'
        )
        if r_lock.returncode == 0 and "LOCKED" in (r_lock.stdout or ""):
            return False, "Radio reset is still running; refusing to start dji_glasses"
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
        """The Windows name of the goggles' USB network adapter, or "".

        Matched on DJI's USB vendor ID only. A description match ('RNDIS') would also take a
        phone's USB tethering or a dock, and the app would then change that adapter's address.
        """
        if sys.platform != "win32":
            return _linux_rndis_iface()
        ps_cmd = (
            "Get-NetAdapter -ErrorAction SilentlyContinue | "
            f"Where-Object {{ $_.PnPDeviceID -match '{DJI_USB_VID_MATCH}' }} | "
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

    def _netsh_ip(self, target: str, args: list[str]) -> tuple[bool, str]:
        """Run ``netsh interface ip set address ...``. Asks Windows for permission if it has to."""
        r = self._run(["netsh", *args], timeout=10.0)
        if r.returncode != 0:
            if sys.platform != "win32" or is_admin():
                return False, (r.stderr or r.stdout or f"netsh failed on '{target}'").strip()
            ok, msg = run_as_admin("netsh.exe", args)
            if not ok:
                return False, msg
        return True, ""

    def _linux_set_static_ip(self, iface: str, ip: str) -> tuple[bool, str]:
        """Give this PC a fixed address on the goggles' USB network through a dedicated NetworkManager
        profile, which works even when the link never activates (the goggles serve no DHCP, so
        `nmcli device modify` fails with "Device is not activated"). Falls back to `ip addr add`.
        """
        try:
            self._run(["nmcli", "connection", "delete", _NM_CON_NAME], timeout=8.0)  # drop a stale one
            r = self._run(["nmcli", "-w", "10", "connection", "add", "type", "ethernet",
                           "con-name", _NM_CON_NAME, "ifname", iface, "autoconnect", "no",
                           "ipv4.method", "manual", "ipv4.addresses", f"{ip}/24",
                           "ipv4.never-default", "yes", "ipv6.method", "disabled"], timeout=12.0)
            if r.returncode == 0:
                up = self._run(["nmcli", "-w", "15", "connection", "up", _NM_CON_NAME, "ifname", iface],
                               timeout=20.0)
                if up.returncode == 0:
                    for _ in range(15):  # the address lands a moment after nmcli returns
                        if self.windows_rndis_has_static_ip(iface, ip):
                            break
                        time.sleep(0.2)
                    return True, f"Assigned {ip}/24 to '{iface}'"
                err = (up.stderr or up.stdout or "").strip()
            else:
                err = (r.stderr or r.stdout or "").strip()
        except FileNotFoundError:
            err = "nmcli not found"
        # shortcut: direct fallback needs CAP_NET_ADMIN; add a polkit helper if nmcli is ever absent.
        r2 = self._run(["ip", "addr", "add", f"{ip}/24", "dev", iface], timeout=8.0)
        if r2.returncode == 0:
            self._run(["ip", "link", "set", iface, "up"], timeout=5.0)
            return True, f"Assigned {ip}/24 to '{iface}'"
        return False, f"Couldn't assign {ip} to '{iface}': {err or (r2.stderr or r2.stdout or '').strip()}"

    def _linux_restore_dhcp(self, iface: str) -> tuple[bool, str]:
        """Undo _linux_set_static_ip: delete our profile so NetworkManager/DHCP takes the link back."""
        try:
            self._run(["nmcli", "connection", "down", _NM_CON_NAME], timeout=10.0)
            r = self._run(["nmcli", "connection", "delete", _NM_CON_NAME], timeout=10.0)
            if r.returncode == 0:
                return True, f"'{iface}' is back on DHCP."
            err = (r.stderr or r.stdout or "").strip()
        except FileNotFoundError:
            err = "nmcli not found"
        r2 = self._run(["ip", "addr", "del", f"{RNDIS_HOST_IP}/24", "dev", iface], timeout=8.0)
        if r2.returncode == 0:
            return True, f"Removed the fixed address from '{iface}'."
        return False, f"Couldn't restore '{iface}' to DHCP: {err}"

    def assign_windows_rndis_ip(self, adapter_name: str = "", ip: str = RNDIS_HOST_IP) -> tuple[bool, str]:
        """Give this PC a fixed address on the goggles' USB network. Asks for permission if it has to."""
        target = adapter_name.strip() or self.detect_windows_rndis_adapter()
        if not target:
            return False, "No DJI/RNDIS network adapter found. Connect goggles over USB first."
        if sys.platform != "win32":
            return self._linux_set_static_ip(target, ip)
        args = ["interface", "ip", "set", "address", f"name={target}", "static", ip, "255.255.255.0"]
        ok, msg = self._netsh_ip(target, args)
        if not ok:
            return False, msg
        return True, f"Assigned {ip}/24 to '{target}'"

    def windows_rndis_has_static_ip(self, adapter_name: str, ip: str = RNDIS_HOST_IP) -> bool:
        """True if ``adapter_name`` still carries the fixed address set by assign_windows_rndis_ip."""
        if not adapter_name:
            return False
        if sys.platform != "win32":
            try:
                r = self._run(["ip", "-4", "-o", "addr", "show", "dev", adapter_name], timeout=5.0)
            except Exception:
                return False
            return r.returncode == 0 and f"{ip}/" in (r.stdout or "")
        name = adapter_name.replace("'", "''")
        ps_cmd = (
            f"$a = Get-NetIPAddress -InterfaceAlias '{name}' -AddressFamily IPv4 -IPAddress '{ip}' "
            "-ErrorAction SilentlyContinue | Where-Object { $_.PrefixOrigin -eq 'Manual' }; "
            "if ($a) { 'STATIC' } else { 'NO' }"
        )
        try:
            r = self._run(["powershell", "-NoProfile", "-Command", ps_cmd], timeout=8.0)
        except Exception:
            return False
        return r.returncode == 0 and (r.stdout or "").strip() == "STATIC"

    def restore_windows_rndis_dhcp(self, adapter_name: str = "", ip: str = RNDIS_HOST_IP) -> tuple[bool, str]:
        """Undo assign_windows_rndis_ip: put the goggles' USB adapter back on DHCP.

        Does nothing (and asks for no permission) when the adapter is absent or doesn't carry
        the app's fixed address. Windows keeps that address with the adapter while the goggles
        are unplugged, so it can only be undone while they are connected.
        """
        target = adapter_name.strip() or self.detect_windows_rndis_adapter()
        if not target:
            return True, "The goggles' USB network adapter isn't present; its address was left as it is."
        if not self.windows_rndis_has_static_ip(target, ip):
            return True, f"'{target}' has no fixed address from this app."
        if sys.platform != "win32":
            return self._linux_restore_dhcp(target)
        ok, msg = self._netsh_ip(target, ["interface", "ip", "set", "address", f"name={target}", "dhcp"])
        if not ok:
            return False, f"Couldn't put '{target}' back on DHCP: {msg}"
        return True, f"'{target}' is back on DHCP."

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

    def _probe_persistent_root(self) -> tuple[bool, str, str]:
        """Ask dji_services whether the trigger is armed. Returns (armed, persist.sh SHA-256, detail).

        su may not read /cache/upgrade_test, so dji_services writes the result to a file in the
        app's folder. The hash is empty if sha256sum printed none (an older probe or a failure).
        """
        probe_out = f"{DEVICE_SCRATCH}/pchk"
        # Keep the command well under dji_mb_ctrl's ~256-byte payload limit.
        cmd = (
            f"P={PERSIST_DIR}; [ -f $P/persist.sh ] && [ -f $P/UP_INFO_BLK_UP_TEST_SAVED_CMD ] && "
            f"[ -s $P/upgrade_info ] && sha256sum $P/persist.sh > {probe_out} || echo NO > {probe_out}"
        )
        rc, err = self.run_in_dji_services(cmd)
        if rc != 0:
            return False, "", f"{PERSIST_UNKNOWN} (rc={rc}): {err}"
        raw = self.shell(f"cat {probe_out} 2>/dev/null").stdout.strip()
        m = re.match(r"([0-9a-fA-F]{64})\b", raw)
        if not m and not raw.startswith("ARMED"):
            return False, "", "NOT INSTALLED"
        tail = self.shell(f"tail -n 3 {DEVICE_SCRATCH}/persist.log 2>/dev/null").stdout.strip()
        summary = " | ".join(ln.strip() for ln in tail.splitlines() if ln.strip())
        return True, m[1].lower() if m else "", f"ARMED (zero /vendor writes){(': ' + summary) if summary else ''}"

    def check_persistent_root(self) -> tuple[bool, str]:
        """Check whether `/cache/upgrade_test/persist.sh` boot persistence is armed."""
        armed, _digest, detail = self._probe_persistent_root()
        return armed, detail

    def persistent_root_state(self) -> PersistState:
        """Read Persistent Root's state over ADB only.

        "on": this app's script ran at this boot. "older": another version ran.
        "restart": installed, but it has not run since the goggles were switched on.
        "off": no sign of it, or it did not run when the goggles were switched on.
        """
        r = self.shell(
            "b=$(cat /proc/sys/kernel/random/boot_id); "
            f"cd {DEVICE_SCRATCH} 2>/dev/null && "
            '[ -e "persist_boot_$b.done" ] && [ -e persist.log ] && echo RAN=1; '
            f"read -r h at < {PERSIST_RECORD}; echo SUM=$h; "
            '[ -z "$at" ] || [ "$at" != "$b" ] || echo NEW=1',
            timeout=8.0,
        )
        out = (r.stdout or "").split()
        if r.returncode or not any(x.startswith("SUM=") for x in out):
            raise RuntimeError(f"Could not read Persistent Root's state: {(r.stderr or '').strip()}")
        current = f"SUM={PERSIST_HASH}" in out
        if "RAN=1" in out:
            return "on" if current else "older"
        # Installed since the last start: it has had no chance to run yet.
        return "restart" if current and "NEW=1" in out else "off"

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

        # su may not read /cache/upgrade_test (SELinux). dji_services copies the files into a
        # scratch folder su can read; if that fails, try reading them directly as before.
        names = ("persist.sh", "UP_INFO_BLK_UP_TEST_SAVED_CMD", "upgrade_info")
        scratch = f"{DEVICE_SCRATCH}/pbak"
        try:
            rc, err = self.run_in_dji_services(
                f"S={scratch}; rm -rf $S; mkdir -p $S && cd {PERSIST_DIR} && "
                f"for f in {' '.join(names)}; do [ ! -f $f ] || cp $f $S/; done; chmod -R 755 $S"
            )
        except Exception as exc:  # noqa: BLE001 - a backup must never stop the install
            rc, err = 1, str(exc)
        source = scratch if rc == 0 else PERSIST_DIR
        if rc != 0:
            self._log(f"Warning: dji_services could not copy {PERSIST_DIR} for the backup ({err}); reading it as su")

        entries: dict[str, dict[str, object]] = {}
        try:
            for fname in names:
                remote = f"{source}/{fname}"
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
        finally:
            if rc == 0:
                self.shell(f"rm -rf {scratch}", timeout=8.0)

        (dest / "manifest.json").write_text(
            json.dumps({"created_at": stamp, "persist_dir": PERSIST_DIR, "read_from": source, "files": entries}, indent=2) + "\n",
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

        compat = check_device_compatibility(self, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason

        try:
            backup_dir = self.backup_persistent_root_state()
            self._log(f"Backed up existing /cache/upgrade_test state to {backup_dir}")
        except Exception as exc:
            self._log(f"Warning: pre-install /cache/upgrade_test backup skipped ({exc})")
            backup_dir = None

        ok, msg = self.ensure_scratch()
        if not ok:
            return False, msg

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
            f"mkdir -p {PERSIST_DIR} && "
            f"cp {DEVICE_SCRATCH}/persist.sh.stage {PERSIST_DIR}/persist.sh && "
            f"chmod 755 {PERSIST_DIR}/persist.sh"
        )
        if rc1 != 0:
            return False, f"Failed installing persist.sh (rc={rc1}): {err1}"

        rc2, err2 = self.run_in_dji_services(
            f"cp {DEVICE_SCRATCH}/blk.stage {PERSIST_DIR}/UP_INFO_BLK_UP_TEST_SAVED_CMD && "
            f"cp {DEVICE_SCRATCH}/tag.stage {PERSIST_DIR}/upgrade_info && sync"
        )
        if rc2 != 0:
            return False, f"Failed arming upgrade_test trigger (rc={rc2}): {err2}"

        armed, digest, detail = self._probe_persistent_root()
        if not armed:
            return False, f"Post-install verification failed: {detail}"
        if digest != PERSIST_HASH:
            got = digest or "no hash"
            return False, (
                f"Post-install verification failed: {PERSIST_DIR}/persist.sh SHA-256 is {got}, "
                f"expected {PERSIST_HASH}. Click Install again, or Remove to boot stock."
            )
        self.shell(f"echo {PERSIST_HASH} $(cat /proc/sys/kernel/random/boot_id) > {PERSIST_RECORD}")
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
            # persist.sh goes first: its re-arm loop stops when the file is gone.
            f"cd {PERSIST_DIR} || exit 0; rm -f persist.sh; "
            "rm -f UP_INFO_BLK_UP_TEST_SAVED_CMD upgrade_info persist.log early_boots; sync"
        )
        if rc != 0:
            return False, f"Failed removing persistence files (rc={rc}): {err}"
        self.shell(
            f"rm -f {DEVICE_SCRATCH}/persist.sh.stage {DEVICE_SCRATCH}/blk.stage "
            f"{DEVICE_SCRATCH}/tag.stage {DEVICE_SCRATCH}/pchk {DEVICE_SCRATCH}/persist.log {PERSIST_RECORD} 2>/dev/null || true"
        )

        armed, detail = self.check_persistent_root()
        if armed:
            return False, f"Persistence still appears armed after removal: {detail}"
        if detail.startswith(PERSIST_UNKNOWN):
            return False, f"Could not confirm that Persistent Root is gone: {detail}"
        self._log("Persistent root uninstalled; goggles will boot 100% stock.")
        return True, "Persistent root removed (goggles will boot 100% stock on next reboot)"
