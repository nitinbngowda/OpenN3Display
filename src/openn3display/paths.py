# SPDX-License-Identifier: GPL-3.0-or-later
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


def bundled_video0_rx() -> Path:
    return resource_root() / "device" / "prebuilt" / "n3_video0_rx"


def bundled_analog_dir() -> Path:
    return resource_root() / "device" / "prebuilt" / "analog"


def bundled_launcher_sh() -> Path:
    return resource_root() / "device" / "scripts" / "run_pcd_exp.sh"


def _portable_bin_candidates(exe_name: str) -> list[Path]:
    """Return candidate paths for bundled binaries next to the exe or inside `_MEIPASS`."""
    candidates: list[Path] = []
    if getattr(sys, "frozen", False):
        exe_dir = Path(sys.executable).resolve().parent
        candidates.append(exe_dir / "bin" / exe_name)
        candidates.append(exe_dir / exe_name)
    root = resource_root()
    candidates.append(root / "bin" / exe_name)
    return candidates


def bundled_adb() -> Path | None:
    """The adb.exe shipped in this app's own bin\\ folder, if there is one."""
    for cand in _portable_bin_candidates("adb.exe"):
        if cand.is_file():
            return cand
    return None


def find_ffmpeg(preferred: str = "") -> str:
    """Locate ffmpeg.exe from preferred override, bundled portable bin/, PATH, or WinGet."""
    if preferred and Path(preferred).is_file():
        return str(Path(preferred))
    for cand in _portable_bin_candidates("ffmpeg.exe"):
        if cand.is_file():
            return str(cand)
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


def find_ffplay() -> str:
    """ffplay next to the bundled or installed ffmpeg, or "" when this PC has none."""
    for cand in _portable_bin_candidates("ffplay.exe"):
        if cand.is_file():
            return str(cand)
    found = shutil.which("ffplay")
    if found:
        return found
    beside = Path(find_ffmpeg()).with_name("ffplay.exe")
    return str(beside) if beside.is_file() else ""


def find_adb(preferred: str = "") -> str:
    """Locate adb.exe from preferred override, bundled portable bin/, PATH, Android SDK or WinGet."""
    if preferred and Path(preferred).is_file():
        return str(Path(preferred))
    for cand in _portable_bin_candidates("adb.exe"):
        if cand.is_file():
            return str(cand)
    found = shutil.which("adb")
    if found:
        return found
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        sdk_adb = Path(local_app) / "Android" / "Sdk" / "platform-tools" / "adb.exe"
        if sdk_adb.is_file():
            return str(sdk_adb)
        winget = Path(local_app) / "Microsoft" / "WinGet" / "Packages"
        matches = sorted(winget.glob("Google.PlatformTools*/platform-tools/adb.exe"), reverse=True)
        if matches:
            return str(matches[0])
    return "adb"


def find_dxgi_nvenc(preferred: str = "") -> str:
    """Locate native `n3_dxgi_nvenc.exe` from override, bundled portable bin/, or host/prebuilt."""
    if preferred and Path(preferred).is_file():
        return str(Path(preferred))
    for cand in _portable_bin_candidates("n3_dxgi_nvenc.exe"):
        if cand.is_file():
            return str(cand)
    repo_cand = resource_root() / "host" / "dxgi-nvenc-sender" / "n3_dxgi_nvenc.exe"
    if repo_cand.is_file():
        return str(repo_cand)
    return ""


def find_zadig() -> str:
    """Locate bundled `zadig-2.9.exe` for one-click MI_04 WinUSB driver setup."""
    for cand in _portable_bin_candidates("zadig-2.9.exe"):
        if cand.is_file():
            return str(cand)
    repo_cand = resource_root() / "host" / "tools" / "zadig-2.9.exe"
    if repo_cand.is_file():
        return str(repo_cand)
    return ""


def find_opendji_root(preferred: str = "") -> str:
    """Locate OpenDJI root containing `tools/root/vendor_push.py`.

    The copy next to the .exe comes first: the Portable app accepts no other one (package_check.complete).
    """
    if getattr(sys, "frozen", False):
        own = Path(sys.executable).resolve().parent / "opendji"
        if (own / "tools" / "root" / "vendor_push.py").is_file():
            return str(own)
    if preferred and (Path(preferred) / "tools" / "root" / "vendor_push.py").is_file():
        return str(Path(preferred))
    env_root = os.environ.get("OPENDJI_ROOT", "").strip()
    if env_root and (Path(env_root) / "tools" / "root" / "vendor_push.py").is_file():
        return str(Path(env_root))
    for cand in (resource_root() / "opendji", resource_root().parent / "OpenDJI"):
        if (cand / "tools" / "root" / "vendor_push.py").is_file():
            return str(cand)
    return preferred or ""
