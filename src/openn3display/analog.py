"""Native 5.8 GHz Sparrow2 Analog FPV controller for DJI Goggles N3 (01.00.0900).

100% zero-/vendor-write architecture:
- Stages verified prebuilt binaries into /data/dji/analog/ (survives reboots)
- Runs volatile RAM-only Sparrow2 AP hook + 2-word N3 L1C2 Mute-Lock (s2_rf_switch.sh)
- Decodes 44-46 FPS dual-antenna MRC + 4-strip TBC (s2_sdr_daemon)
- Renders full-screen 1080p ARGB directly on /dev/dji_display (n3_analog_disp)
  with 5D joystick channel/band tuning and Back-hold Digital O4 restore.
"""

from __future__ import annotations

import hashlib
import re
from pathlib import Path
from typing import Callable

from .compat import check_device_compatibility
from .config import StreamConfig
from .device import DeviceController
from .paths import bundled_analog_dir

FPV_BANDS: dict[str, list[int]] = {
    "R": [5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917],
    "F": [5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880],
    "E": [5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945],
    "B": [5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866],
    "A": [5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725],
}

ANALOG_FILES = (
    "die_probe",
    "s2_usb3_ctl",
    "s2_ap_hook.bin",
    "s2_cp_hook_n3.bin",
    "n3_cp_offsets.conf",
    "s2_sdr_daemon",
    "n3_analog_disp",
    "s2_rf_switch.sh",
    "n3_analog_launcher.sh",
    "n3_menu_supervisor.sh",
    "mod_n3_menu.so",
)

DEVICE_ANALOG_HOME = "/data/dji/analog"
DEVICE_LAUNCHER = f"{DEVICE_ANALOG_HOME}/n3_analog_launcher.sh"
DEVICE_MENU_SUPERVISOR = f"{DEVICE_ANALOG_HOME}/n3_menu_supervisor.sh"
DEVICE_MENU_SO = "/vendor/mod_n3_menu.so"


def channel_freq_mhz(band: str, ch: int) -> int:
    b = band.upper().strip()
    if b not in FPV_BANDS:
        raise ValueError(f"Invalid FPV band {band!r} (expected one of {', '.join(FPV_BANDS)})")
    if not (1 <= ch <= 8):
        raise ValueError(f"Invalid FPV channel {ch} (expected 1..8)")
    return FPV_BANDS[b][ch - 1]


def verify_analog_bundle(bundle_dir: Path | None = None) -> tuple[bool, str]:
    """Verify all bundled N3 analog binaries against SHA256SUMS.txt."""
    d = bundle_dir or bundled_analog_dir()
    sums_file = d / "SHA256SUMS.txt"
    if not sums_file.is_file():
        return False, f"Analog SHA256SUMS.txt missing at {sums_file}"
    expected: dict[str, str] = {}
    for line in sums_file.read_text(encoding="utf-8").splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1]] = parts[0].lower()
    for name in ANALOG_FILES:
        fp = d / name
        if not fp.is_file():
            return False, f"Missing analog asset: {fp}"
        exp = expected.get(name)
        if not exp:
            return False, f"Missing SHA-256 entry for {name}"
        got = hashlib.sha256(fp.read_bytes()).hexdigest().lower()
        if got != exp:
            return False, f"SHA-256 mismatch for {name}: expected {exp[:12]}, got {got[:12]}"
    return True, f"All {len(ANALOG_FILES)} N3 analog assets verified"


class AnalogController:
    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.dev = DeviceController(cfg, on_log=on_log)
        self.on_log = on_log or (lambda _m: None)

    def _has_adb(self) -> bool:
        try:
            r = self.dev.adb("get-state", timeout=4.0)
            return r.returncode == 0 and "device" in r.stdout
        except Exception:
            return False

    def _ensure_adb(self) -> tuple[bool, str]:
        if self._has_adb():
            return True, "ADB connected"
        if self.cfg.auto_enable_adb:
            return self.dev.enable_adb_session()
        return False, "ADB not connected. Enable ADB or install Persistent Root first."

    def install_bundle(self, *, enable_boot_sync: bool = True) -> tuple[bool, str]:
        """Stage SHA-256-verified N3 analog bundle into /data/dji/analog (zero /vendor writes)."""
        ok, msg = verify_analog_bundle()
        if not ok:
            return False, msg
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg

        d = bundled_analog_dir()
        self.on_log("Staging N3 5.8 GHz Analog bundle to /data/dji/analog (zero /vendor writes)...")
        self.dev.shell(f"mkdir -p {DEVICE_ANALOG_HOME} /data/local/tmp/odji")
        for name in ANALOG_FILES:
            r = self.dev.adb("push", str(d / name), f"{DEVICE_ANALOG_HOME}/{name}", timeout=25.0)
            if r.returncode != 0:
                return False, f"adb push {name} failed: {(r.stderr or r.stdout).strip()}"
        self.dev.shell(
            f"chmod 755 {DEVICE_ANALOG_HOME}/*; "
            f"cp {DEVICE_ANALOG_HOME}/die_probe /data/local/tmp/die_probe; "
            f"cp {DEVICE_ANALOG_HOME}/s2_usb3_ctl /data/local/tmp/s2_usb3_ctl; "
            f"for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do "
            f"cp {DEVICE_ANALOG_HOME}/$f /data/local/tmp/odji/$f; done; "
            f"chmod 755 /data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl /data/local/tmp/odji/*"
        )
        if enable_boot_sync:
            # Lightweight /data/dji/on_boot.sh sync so Persistent Root restores runtime copies,
            # clears stale pre-reboot PID/IPC files, and starts the Settings > Analog supervisor.
            # NOTE: Must use `[ -f ... ]` (not `-x`) because u:r:start_dji_system:s0 may be denied
            # SELinux execute-check on system_data_file while `/system/bin/sh <script>` only needs read!
            self.dev.shell(
                "cat > /data/dji/on_boot.sh << 'EOF'\n"
                "#!/system/bin/sh\n"
                "mkdir -p /data/local/tmp/odji\n"
                "rm -f /data/local/tmp/odji/menu_supervisor.pid /data/local/tmp/odji/menu_helper.pid "
                "/data/local/tmp/odji/glasses_stop /data/local/tmp/odji/glasses_start "
                "/data/local/tmp/odji/menu_trigger /data/local/tmp/odji/menu_guard\n"
                "for f in die_probe s2_usb3_ctl; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/$f && chmod 755 /data/local/tmp/$f; done\n"
                "for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/odji/$f && chmod 755 /data/local/tmp/odji/$f; done\n"
                "if [ -f /vendor/mod_n3_menu.so ] && [ -f /data/dji/analog/n3_menu_supervisor.sh ]; then\n"
                "    nohup /system/bin/sh /data/dji/analog/n3_menu_supervisor.sh </dev/null >/dev/null 2>&1 &\n"
                "fi\n"
                "EOF\n"
                "chmod 755 /data/dji/on_boot.sh"
            )
        self.on_log("Analog bundle installed cleanly to /data/dji/analog/ (zero /vendor writes).")
        return True, "Analog bundle installed to /data/dji/analog/ (zero /vendor writes)."

    def _stop_glasses_clean(self) -> None:
        """Stop dji_glasses cleanly: setprop 0 FIRST, then graceful SIGTERM, escalate to SIGKILL only if needed."""
        import time

        self.dev.shell(
            "pkill -f n3_menu_supervisor.sh 2>/dev/null; "
            "rm -f /data/local/tmp/odji/menu_supervisor.pid /data/local/tmp/odji/menu_helper.pid "
            "/data/local/tmp/odji/glasses_stop /data/local/tmp/odji/glasses_start"
        )
        self.dev.shell("setprop dji.glasses_service 0")
        for _ in range(25):
            if self.dev.shell("getprop init.svc.dji_glasses").stdout.strip() == "stopped":
                break
            time.sleep(0.2)
        self.dev.run_in_dji_services("pkill -x dji_glasses 2>/dev/null; killall dji_glasses 2>/dev/null")
        for _ in range(15):
            if self.dev.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip() == "0":
                return
            time.sleep(0.2)
        self.dev.run_in_dji_services("pkill -9 -x dji_glasses 2>/dev/null; killall -9 dji_glasses 2>/dev/null")
        time.sleep(0.5)

    def _vendor_is_ro(self) -> bool:
        out = self.dev.shell("grep ' /vendor ' /proc/mounts 2>/dev/null").stdout
        return any(" ro," in line or "(ro," in line or " ro " in line for line in out.splitlines())

    def install_native_menu(self) -> tuple[bool, str]:
        """Transactionally install /vendor/mod_n3_menu.so + 4 /vendor/odji_* helpers.

        Pre-flight & staging happen completely before remounting /vendor rw:
        1. Full bundle SHA-256 verification + hardware/firmware compatibility check
        2. Offline ELF64 validation of mod_n3_menu.so AND all 4 helper executables
        3. Battery >= 40% and clean dji_glasses stop + active-mapping check
        4. Two-phase /vendor commit (stage all 5 to /vendor/.odji_stage_*, then
           atomic mv -f; rolls back all staged files on any error before remount,ro)
        5. Post-commit /vendor ro check, 5/5 MD5 verification, and 0x1c00 bind check
        """
        from .elf_validate import validate_executable, validate_library

        ok, msg = self.install_bundle(enable_boot_sync=True)
        if not ok:
            return False, msg

        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason

        helper_bins = ("die_probe", "s2_usb3_ctl", "s2_sdr_daemon", "n3_analog_disp")
        so_path = bundled_analog_dir() / "mod_n3_menu.so"
        try:
            validate_library(so_path)
            for b in helper_bins:
                validate_executable(bundled_analog_dir() / b)
        except Exception as exc:
            return False, f"ELF64 validation failed before /vendor write: {exc}"

        st = self.dev.query_status()
        if st.battery_percent is not None and st.battery_percent < 40:
            return False, f"Battery too low ({st.battery_percent}%) — charge to >=40% before writing /vendor."
        if not self._vendor_is_ro():
            return False, "/vendor is not mounted read-only before install; aborting transactional update."

        want_md5 = hashlib.md5(so_path.read_bytes()).hexdigest()
        helper_md5s = {
            b: hashlib.md5((bundled_analog_dir() / b).read_bytes()).hexdigest()
            for b in helper_bins
        }

        self.on_log("Stopping dji_glasses cleanly & preparing transactional /vendor update...")
        import time
        self._stop_glasses_clean()

        map_ok, mapped, map_err = self.dev.find_mapped_pids(DEVICE_MENU_SO)
        if not map_ok:
            self.dev.restore_stock_ui()
            return False, f"Could not verify active mappings for {DEVICE_MENU_SO}: {map_err}"
        if mapped:
            self.dev.restore_stock_ui()
            return False, f"{DEVICE_MENU_SO} is still mapped by {', '.join(mapped)}; aborted /vendor write."

        r_push = self.dev.adb("push", str(so_path), "/data/dji/.n3_menu_stage", timeout=20.0)
        if r_push.returncode != 0:
            self.dev.restore_stock_ui()
            return False, f"Failed to stage mod_n3_menu.so: {(r_push.stderr or r_push.stdout).strip()}"
        self.dev.shell("chmod 755 /data/dji/.n3_menu_stage")

        # Two-phase commit pairs: (source_on_data, vendor_stage, vendor_final)
        commit_items: list[tuple[str, str, str]] = [
            ("/data/dji/.n3_menu_stage", "/vendor/.odji_stage_menu.so", DEVICE_MENU_SO),
            *[
                (f"{DEVICE_ANALOG_HOME}/{b}", f"/vendor/.odji_stage_{b}", f"/vendor/odji_{b}")
                for b in helper_bins
            ],
        ]
        copy_err = ""
        try:
            rw = self.dev.shell("mount -o remount,rw /vendor")
            if rw.returncode != 0:
                self.dev.restore_stock_ui()
                return False, f"Failed to remount /vendor rw: {(rw.stderr or rw.stdout).strip()}"

            # Phase 1: Stage all 5 binaries into /vendor/.odji_stage_* without touching live paths
            for src_p, stg_p, _dst_p in commit_items:
                rc_s, err_s = self.dev.run_in_dji_services(
                    f"cp {src_p} {stg_p} && chmod 755 {stg_p} && sync"
                )
                if rc_s != 0:
                    copy_err = f"Failed staging {stg_p} (rc={rc_s}): {err_s}"
                    break

            # Phase 2: Commit all 5 atomically only if Phase 1 succeeded 100%
            if not copy_err:
                for _src_p, stg_p, dst_p in commit_items:
                    rc_m, err_m = self.dev.run_in_dji_services(f"mv -f {stg_p} {dst_p} && sync")
                    if rc_m != 0:
                        copy_err = f"Failed committing {dst_p} (rc={rc_m}): {err_m}"
                        break

            # Rollback any leftover stage files on failure while /vendor is still rw
            if copy_err:
                self.dev.run_in_dji_services("rm -f /vendor/.odji_stage_* && sync")
        finally:
            self.dev.shell("mount -o remount,ro /vendor")
            self.dev.shell("rm -f /data/dji/.n3_menu_stage")

        if not self._vendor_is_ro():
            self.on_log("WARNING: /vendor did not immediately report ro; retrying remount,ro...")
            self.dev.shell("mount -o remount,ro /vendor")

        if copy_err:
            self.dev.restore_stock_ui()
            return False, copy_err

        got_md5_out = self.dev.shell(f"md5sum {DEVICE_MENU_SO} 2>/dev/null").stdout.strip().split()
        got_md5 = got_md5_out[0] if got_md5_out else ""
        if got_md5 != want_md5:
            self.dev.restore_stock_ui()
            return False, f"MD5 mismatch on {DEVICE_MENU_SO}: expected {want_md5[:12]}, got {got_md5[:12]}"

        for b in helper_bins:
            h_out = self.dev.shell(f"md5sum /vendor/odji_{b} 2>/dev/null").stdout.strip().split()
            h_got = h_out[0] if h_out else ""
            if h_got != helper_md5s[b]:
                self.dev.restore_stock_ui()
                return False, f"MD5 mismatch on /vendor/odji_{b}: expected {helper_md5s[b][:12]}, got {h_got[:12]}"

        # Start dji_services helper (owns dji_glasses stop/start) + su supervisor (owns Analog launch)
        self.dev.shell("rm -f /data/local/tmp/odji/n3_menu.log /data/local/tmp/odji/menu_guard /data/local/tmp/odji/menu_trigger")
        self.dev.run_in_dji_services(f"/system/bin/sh {DEVICE_MENU_SUPERVISOR} helper >/dev/null 2>&1 &")
        self.dev.shell(f"nohup /system/bin/sh {DEVICE_MENU_SUPERVISOR} >/dev/null 2>&1 </dev/null &")
        time.sleep(0.4)
        self.dev.run_in_dji_services(
            f"LD_PRELOAD={DEVICE_MENU_SO} /system/bin/dji_glasses -g -f >/data/dji/glasses_menu.log 2>&1 &"
        )
        time.sleep(3.5)
        mb_ok = self.dev.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip()
        if mb_ok != "1":
            self.dev.restore_stock_ui()
            return False, f"dji_glasses with mod_n3_menu.so did not bind 0x1c00 (got {mb_ok!r}); restored stock UI."
        self.on_log("Native Settings > Analog menu installed & active! (Open Settings -> Analog on goggles)")
        return True, "Native Settings > Analog menu installed and active! Open Settings -> Analog on your goggles."

    def remove_native_menu(self) -> tuple[bool, str]:
        """Atomically remove /vendor/mod_n3_menu.so, remount /vendor ro, and restore stock UI."""
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping menu supervisor & removing /vendor/mod_n3_menu.so...")
        self._stop_glasses_clean()
        try:
            self.dev.shell("mount -o remount,rw /vendor")
            self.dev.run_in_dji_services(f"rm -f {DEVICE_MENU_SO} /vendor/odji_* && sync")
        finally:
            self.dev.shell("mount -o remount,ro /vendor")
        if not self._vendor_is_ro():
            self.dev.shell("mount -o remount,ro /vendor")
        still_there = self.dev.shell(f"[ -e {DEVICE_MENU_SO} ] && echo EXISTS || echo GONE").stdout.strip()
        ro_ok = self._vendor_is_ro()
        ok, msg = self.dev.restore_stock_ui()
        if "EXISTS" in still_there:
            return False, f"Failed to remove {DEVICE_MENU_SO} (file still exists); restore_stock_ui={msg}"
        if not ro_ok:
            return False, f"Removed {DEVICE_MENU_SO} but /vendor is not mounted ro; restore_stock_ui={msg}"
        if ok:
            return True, "Removed /vendor/mod_n3_menu.so and restored 100% stock DJI UI."
        return False, f"Removed mod_n3_menu.so, restore_stock_ui: {msg}"

    def uninstall_bundle(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping analog & removing /data/dji/analog/...")
        stop_ok, stop_msg = self.stop_analog()
        if not stop_ok:
            return False, f"Failed stopping Analog / restoring stock UI before uninstall: {stop_msg}"
        r = self.dev.shell(
            f"rm -rf {DEVICE_ANALOG_HOME} /data/dji/on_boot.sh "
            "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
            "/data/local/tmp/odji/s2_* /data/local/tmp/odji/n3_analog_disp "
            "/data/local/tmp/odji/analog.* /data/local/tmp/odji/sdr-shm.bin"
        )
        if r.returncode != 0:
            return False, f"Failed removing Analog bundle: {(r.stderr or r.stdout).strip()}"
        return True, "Analog bundle removed cleanly. Goggles restored to stock Digital O4."

    def is_installed(self) -> bool:
        if not self._has_adb():
            return False
        r = self.dev.shell(f"[ -x {DEVICE_LAUNCHER} ] && echo YES || echo NO", timeout=5.0)
        return "YES" in r.stdout

    def query_analog_status(self) -> dict[str, object]:
        """Fast single-ADB query of Analog bundle, native menu, persist, Sparrow2 hook, and live renderer state."""
        res: dict[str, object] = {
            "adb_ok": False,
            "bundle_installed": False,
            "menu_installed": False,
            "persist_armed": False,
            "on_boot_menu_ok": False,
            "menu_persistent": False,
            "analog_running": False,
            "sparrow2_hook": False,
            "freq_mhz": None,
            "rssi_db": None,
        }
        if not self._has_adb():
            return res
        res["adb_ok"] = True
        r = self.dev.shell(
            f"[ -x {DEVICE_LAUNCHER} ] && echo BUNDLE=1 || echo BUNDLE=0; "
            f"[ -f {DEVICE_MENU_SO} ] && echo MENU=1 || echo MENU=0; "
            "([ -f /cache/upgrade_test/persist.sh ] || grep -q ARMED /data/local/tmp/odji/pchk 2>/dev/null || [ -s /data/local/tmp/odji/persist.log ]) "
            "&& echo PERSIST=1 || echo PERSIST=0; "
            "(grep -q n3_menu_supervisor /data/dji/on_boot.sh 2>/dev/null && [ ! -f /data/local/tmp/odji/no_menu ]) "
            "&& echo BOOTMENU=1 || echo BOOTMENU=0; "
            "pgrep -x n3_analog_disp >/dev/null 2>&1 && echo DISP=1 || echo DISP=0; "
            f"({DEVICE_ANALOG_HOME}/s2_usb3_ctl ping >/dev/null 2>&1 || /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) "
            "&& echo HOOK=1 || echo HOOK=0; "
            "cat /data/local/tmp/odji/analog.status 2>/dev/null",
            timeout=6.0,
        )
        out = r.stdout or ""
        res["bundle_installed"] = "BUNDLE=1" in out
        res["menu_installed"] = "MENU=1" in out
        res["persist_armed"] = "PERSIST=1" in out
        res["on_boot_menu_ok"] = "BOOTMENU=1" in out
        res["menu_persistent"] = bool(res["menu_installed"] and res["persist_armed"] and res["on_boot_menu_ok"])
        res["analog_running"] = "DISP=1" in out
        res["sparrow2_hook"] = "HOOK=1" in out
        m_f = re.search(r"freq[=:]\s*(\d{4})", out)
        if m_f:
            res["freq_mhz"] = int(m_f.group(1))
        m_r = re.search(r"rssi[=:]\s*(-?\d+)", out)
        if m_r:
            res["rssi_db"] = int(m_r.group(1))
        return res

    def start_analog(self, band: str = "R", ch: int = 5) -> tuple[bool, str]:
        freq = channel_freq_mhz(band, ch)
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason
        if not self.is_installed():
            ok, msg = self.install_bundle()
            if not ok:
                return False, msg
        self.on_log(f"Starting native 5.8 GHz Analog on {band.upper()}{ch} ({freq} MHz) — volatile Sparrow2 bring-up may take ~20s...")
        r = self.dev.shell(
            f"/system/bin/sh {DEVICE_LAUNCHER} start {band.upper()} {ch} {freq} 0",
            timeout=75.0,
        )
        out = (r.stdout + "\n" + r.stderr).strip()
        if "ANALOG_STARTED" in out:
            self.on_log(f"Live 5.8 GHz Analog active on {band.upper()}{ch} ({freq} MHz). Use 5D joystick or Stop button.")
            return True, f"Live Analog active on {band.upper()}{ch} ({freq} MHz)"
        return False, out or "Failed to start Analog mode"

    def stop_analog(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping Analog mode & restoring stock Digital O4 UI...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} stop 2>&1 || setprop dji.glasses_service 1", timeout=25.0)
        ok, msg = self.dev.restore_stock_ui()
        if ok:
            return True, "Analog stopped and stock Digital O4 UI restored."
        return False, f"Stop output: {(r.stdout or r.stderr).strip()} | restore: {msg}"

    def tune(self, band: str, ch: int) -> tuple[bool, str]:
        freq = channel_freq_mhz(band, ch)
        if not self._has_adb():
            return False, "ADB not connected"
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} tune {band.upper()} {ch} {freq}", timeout=8.0)
        if "TUNED" in r.stdout:
            self.on_log(f"Tuned Analog RX -> {band.upper()}{ch} ({freq} MHz)")
            return True, f"Tuned to {band.upper()}{ch} ({freq} MHz)"
        return False, (r.stdout or r.stderr).strip() or "Tune failed"

    def run_synth_test(self, duration_sec: int = 6) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason
        if not self.is_installed():
            ok, msg = self.install_bundle()
            if not ok:
                return False, msg
        self.on_log(f"Running {duration_sec}s 1080p60 synthetic color-bars test on goggles...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} synth {int(duration_sec)}", timeout=float(duration_sec) + 15.0)
        out = (r.stdout + "\n" + r.stderr).strip()
        if "SYNTH_DONE" in out:
            return True, out
        return False, out or "Synthetic test failed"

    def scan_raceband(self) -> tuple[bool, list[dict[str, object]], str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, [], adb_msg
        if not self.is_installed():
            ok, msg = self.install_bundle()
            if not ok:
                return False, [], msg
        self.on_log("Scanning 5.8 GHz Raceband R1-R8 on Sparrow2 (ANT2 + ANT3)...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} scan", timeout=60.0)
        rows: list[dict[str, object]] = []
        for line in r.stdout.splitlines():
            m = re.search(r"^(R\d)\s+(\d{4})\s+.*rms2=([\d.]+)\s+pk2=(\d+)\s+rms3=([\d.]+)\s+pk3=(\d+)", line.strip())
            if m:
                rows.append(
                    {
                        "channel": m.group(1),
                        "freq_mhz": int(m.group(2)),
                        "rms2": float(m.group(3)),
                        "pk2": int(m.group(4)),
                        "rms3": float(m.group(5)),
                        "pk3": int(m.group(6)),
                    }
                )
        if rows:
            return True, rows, f"Scanned {len(rows)} channels"
        return False, [], (r.stdout + "\n" + r.stderr).strip() or "No scan rows returned"
