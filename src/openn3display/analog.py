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
    "s2_sdr_daemon",
    "n3_analog_disp",
    "s2_rf_switch.sh",
    "n3_analog_launcher.sh",
)

DEVICE_ANALOG_HOME = "/data/dji/analog"
DEVICE_LAUNCHER = f"{DEVICE_ANALOG_HOME}/n3_analog_launcher.sh"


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
            # Lightweight /data/dji/on_boot.sh sync so Persistent Root restores runtime copies after cold boot
            self.dev.shell(
                "cat > /data/dji/on_boot.sh << 'EOF'\n"
                "#!/system/bin/sh\n"
                "mkdir -p /data/local/tmp/odji\n"
                "for f in die_probe s2_usb3_ctl; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/$f && chmod 755 /data/local/tmp/$f; done\n"
                "for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/odji/$f && chmod 755 /data/local/tmp/odji/$f; done\n"
                "EOF\n"
                "chmod 755 /data/dji/on_boot.sh"
            )
        self.on_log("Analog bundle installed cleanly to /data/dji/analog/ (zero /vendor writes).")
        return True, "Analog bundle installed to /data/dji/analog/ (zero /vendor writes)."

    def uninstall_bundle(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping analog & removing /data/dji/analog/...")
        self.stop_analog()
        self.dev.shell(
            f"rm -rf {DEVICE_ANALOG_HOME} /data/dji/on_boot.sh "
            "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
            "/data/local/tmp/odji/s2_* /data/local/tmp/odji/n3_analog_disp "
            "/data/local/tmp/odji/analog.* /data/local/tmp/odji/sdr-shm.bin"
        )
        return True, "Analog bundle removed cleanly. Goggles restored to stock Digital O4."

    def is_installed(self) -> bool:
        if not self._has_adb():
            return False
        r = self.dev.shell(f"[ -x {DEVICE_LAUNCHER} ] && echo YES || echo NO", timeout=5.0)
        return "YES" in r.stdout

    def start_analog(self, band: str = "R", ch: int = 5) -> tuple[bool, str]:
        freq = channel_freq_mhz(band, ch)
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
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
