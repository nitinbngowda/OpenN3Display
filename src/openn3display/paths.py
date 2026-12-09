"""Resource and external binary path discovery (source tree + PyInstaller .exe)."""

from __future__ import annotations

import glob
import os
from pathlib import Path
import shutil
import sys


def resource_root() -> Path:
    """Return the root directory containing bundled `device/` assets."""
    meipass = getattr(sys, "_MEIPASS", None)
    if meipass:
        return Path(meipass)
    # src/openn3display/paths.py -> repo root is 2 levels up from src/
    here = Path(__file__).resolve()
    for candidate in (here.parents[2], here.parents[1], Path.cwd()):
        if (candidate / "device").is_dir():
            return candidate
    return here.parents[2]


def bundled_mod_so() -> Path:
    return resource_root() / "device" / "prebuilt" / "mod_pc_display_exp.so"


def bundled_launcher_sh() -> Path:
    return resource_root() / "device" / "scripts" / "run_pcd_exp.sh"


def find_ffmpeg(preferred: str = "") -> str:
    """Locate ffmpeg.exe from preferred override, PATH, or WinGet Gyan.FFmpeg install."""
    if preferred and Path(preferred).is_file():
        return str(Path(preferred))
    found = shutil.which("ffmpeg")
    if found:
        return found
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        patterns = [
            os.path.join(
                local_app,
                "Microsoft",
                "WinGet",
                "Packages",
                "Gyan.FFmpeg*",
                "*",
                "bin",
                "ffmpeg.exe",
            ),
            os.path.join(
                local_app,
                "Microsoft",
                "WinGet",
                "Links",
                "ffmpeg.exe",
            ),
        ]
        for pat in patterns:
            matches = sorted(glob.glob(pat), reverse=True)
            if matches:
                return matches[0]
    return "ffmpeg"


def find_adb(preferred: str = "") -> str:
    """Locate adb.exe from preferred override, PATH, or Android SDK platform-tools."""
    if preferred and Path(preferred).is_file():
        return str(Path(preferred))
    found = shutil.which("adb")
    if found:
        return found
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        sdk_adb = Path(local_app) / "Android" / "Sdk" / "platform-tools" / "adb.exe"
        if sdk_adb.is_file():
            return str(sdk_adb)
    return "adb"
