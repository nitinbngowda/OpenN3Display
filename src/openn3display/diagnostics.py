from __future__ import annotations

import platform
import threading
import zipfile
from datetime import datetime
from pathlib import Path
from typing import Any

from . import __version__
from .config import settings_file_path


DEFAULT_MAX_LOG_BYTES = 2 * 1024 * 1024  # 2 MiB per log file (current + .1 backup)

GOGGLES_LOG_FILES: tuple[tuple[str, str], ...] = (
    ("/data/local/tmp/odji/sdr_daemon.log", "goggles/sdr_daemon.log"),
    ("/data/local/tmp/odji/analog_disp.log", "goggles/analog_disp.log"),
    ("/data/local/tmp/odji/analog_launcher.log", "goggles/analog_launcher.log"),
    ("/data/local/tmp/odji/analog.status", "goggles/analog.status"),
    ("/data/local/tmp/odji/rf_switch.log", "goggles/rf_switch.log"),
    ("/data/local/tmp/odji/menu_supervisor.log", "goggles/menu_supervisor.log"),
    ("/data/local/tmp/odji/menu_helper.log", "goggles/menu_helper.log"),
    ("/data/local/tmp/odji/video0_rx.log", "goggles/video0_rx.log"),
    ("/data/dji/glasses_menu.log", "goggles/glasses_menu.log"),
    ("/data/dji/on_boot.sh", "goggles/on_boot.sh"),
)


def app_data_dir() -> Path:
    base = Path.home() / ".openn3display"
    base.mkdir(parents=True, exist_ok=True)
    return base


def log_file_path() -> Path:
    return app_data_dir() / "openn3display.log"


class RotatingLogWriter:
    """Thread-safe size-rotating UTF-8 line logger for PC session diagnostics."""

    def __init__(self, path: Path | None = None, max_bytes: int = DEFAULT_MAX_LOG_BYTES) -> None:
        self.path = path or log_file_path()
        self.max_bytes = max(1024, int(max_bytes))
        self._lock = threading.Lock()

    @property
    def backup_path(self) -> Path:
        return self.path.with_name(self.path.name + ".1")

    def _rotate_if_needed(self) -> None:
        try:
            if self.path.is_file() and self.path.stat().st_size >= self.max_bytes:
                bak = self.backup_path
                if bak.exists():
                    bak.unlink()
                self.path.replace(bak)
        except OSError:
            pass

    def write(self, msg: str) -> None:
        ts = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        line = f"[{ts}] {msg}\n"
        with self._lock:
            try:
                self.path.parent.mkdir(parents=True, exist_ok=True)
                self._rotate_if_needed()
                with self.path.open("a", encoding="utf-8", errors="replace") as fh:
                    fh.write(line)
            except OSError:
                pass


def export_support_bundle(
    device: Any | None = None,
    *,
    status_text: str = "",
    out_dir: Path | None = None,
    log_path: Path | None = None,
    settings_path: Path | None = None,
) -> tuple[Path, list[str]]:
    """Collect PC logs, settings, and (if connected) goggles logs into a support ZIP.

    Returns ``(zip_path, included_entries)``.
    """
    target_dir = out_dir or app_data_dir()
    target_dir.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    zip_path = target_dir / f"openn3display-support-{stamp}.zip"
    suffix = 1
    while zip_path.exists():
        zip_path = target_dir / f"openn3display-support-{stamp}-{suffix}.zip"
        suffix += 1

    pc_log = log_path or log_file_path()
    pc_log_bak = pc_log.with_name(pc_log.name + ".1")
    cfg_path = settings_path or settings_file_path()

    included: list[str] = []
    goggles_connected = False
    goggles_notes: list[str] = []

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        if pc_log.is_file():
            zf.write(pc_log, arcname="pc/openn3display.log")
            included.append("pc/openn3display.log")
        if pc_log_bak.is_file():
            zf.write(pc_log_bak, arcname="pc/openn3display.log.1")
            included.append("pc/openn3display.log.1")
        if cfg_path.is_file():
            zf.write(cfg_path, arcname="pc/settings.json")
            included.append("pc/settings.json")

        if device is not None:
            try:
                probe = device.shell("id", timeout=3.0)
                goggles_connected = probe.returncode == 0
            except Exception as exc:
                goggles_notes.append(f"ADB check failed: {exc}")

        if goggles_connected and device is not None:
            # Capture compact system snapshot on goggles
            try:
                res = device.shell(
                    "echo '=== PROPS ==='; "
                    "getprop ro.product.model; getprop ro.build.display.id; "
                    "getprop dji.glasses_service; getprop init.svc.dji_glasses; "
                    "echo '=== PROCS ==='; "
                    "ps -A 2>/dev/null | grep -E 'dji_glasses|s2_sdr|n3_analog|n3_video0|menu_sup' || true; "
                    "echo '=== FILES ==='; "
                    "ls -la /data/dji/analog /data/local/tmp/odji /vendor/mod_n3_menu.so /vendor/odji_* 2>&1 || true",
                    timeout=6.0,
                )
                sys_out = (res.stdout or "") + ("\n" + res.stderr if res.stderr else "")
                zf.writestr("goggles/system_info.txt", sys_out)
                included.append("goggles/system_info.txt")
            except Exception as exc:
                goggles_notes.append(f"system_info capture failed: {exc}")

            for remote_path, arcname in GOGGLES_LOG_FILES:
                try:
                    # Tail last 256 KiB per remote log so a huge log never stalls export
                    res = device.shell(
                        f"if [ -f '{remote_path}' ]; then tail -c 262144 '{remote_path}'; fi",
                        timeout=4.0,
                    )
                    if res.returncode == 0 and res.stdout:
                        zf.writestr(arcname, res.stdout)
                        included.append(arcname)
                except Exception as exc:
                    goggles_notes.append(f"{remote_path}: {exc}")

        summary_lines = [
            f"OpenN3Display Support Bundle",
            f"Generated: {datetime.now().isoformat(timespec='seconds')}",
            f"App Version: {__version__}",
            f"Platform: {platform.platform()} (Python {platform.python_version()})",
            f"Goggles ADB Connected: {goggles_connected}",
            f"Included Files ({len(included)}):",
            *(f"  - {name}" for name in included),
        ]
        if goggles_notes:
            summary_lines.append("")
            summary_lines.append("Collection Notes:")
            summary_lines.extend(f"  - {n}" for n in goggles_notes)
        if status_text.strip():
            summary_lines.append("")
            summary_lines.append("=== Last Device Status ===")
            summary_lines.append(status_text.strip())

        zf.writestr("summary.txt", "\n".join(summary_lines) + "\n")
        included.insert(0, "summary.txt")

    return zip_path, included
