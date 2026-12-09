"""Hardware GPU encoder auto-detection for Windows (DXGI-NVENC, NVENC, QSV, AMF)."""

from __future__ import annotations

from dataclasses import dataclass, field
import os
import subprocess
import sys

from .paths import find_dxgi_nvenc, find_ffmpeg


@dataclass(frozen=True)
class EncoderProbeResult:
    selected_mode: str
    available_modes: tuple[str, ...]
    details: dict[str, str] = field(default_factory=dict)

    def summary(self) -> str:
        avail = ", ".join(self.available_modes) if self.available_modes else "none"
        return f"Recommended: {self.selected_mode} (available: {avail})"


def _run_probe(cmd: list[str], timeout: float = 5.0) -> tuple[bool, str]:
    kwargs: dict = {
        "capture_output": True,
        "text": True,
        "timeout": timeout,
        "encoding": "utf-8",
        "errors": "replace",
    }
    if sys.platform == "win32":
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    try:
        r = subprocess.run(cmd, **kwargs)
    except FileNotFoundError:
        return False, "binary not found"
    except subprocess.TimeoutExpired:
        return False, "probe timed out"
    except OSError as exc:
        return False, str(exc)
    out = (r.stderr or r.stdout or "").strip()
    first_line = out.splitlines()[-1] if out else f"rc={r.returncode}"
    return r.returncode == 0, ("OK" if r.returncode == 0 else first_line)


def probe_dxgi_nvenc(exe_path: str = "") -> tuple[bool, str]:
    """Verify native DXGI Desktop Duplication + D3D11 NVENC helper is present and working."""
    exe = exe_path or find_dxgi_nvenc()
    if not exe or not os.path.isfile(exe):
        return False, "native helper not found"
    return _run_probe([exe, "--probe"], timeout=5.0)


def probe_ffmpeg_encoder(ffmpeg_exe: str, codec: str, extra_args: list[str]) -> tuple[bool, str]:
    """Run a fast 1-frame null encode to prove the GPU encoder actually initializes."""
    cmd = [
        ffmpeg_exe,
        "-hide_banner",
        "-loglevel",
        "error",
        "-nostdin",
        "-f",
        "lavfi",
        "-i",
        "color=c=black:s=256x256:r=60:d=0.05",
        "-frames:v",
        "1",
        "-pix_fmt",
        "nv12",
        "-c:v",
        codec,
        *extra_args,
        "-f",
        "null",
        "-",
    ]
    return _run_probe(cmd, timeout=6.0)


def detect_best_encoder(
    ffmpeg_path: str = "",
    dxgi_nvenc_path: str = "",
    *,
    include_native: bool = True,
) -> EncoderProbeResult:
    """Probe hardware encoders in lowest-latency priority order and return the best working one."""
    ff = find_ffmpeg(ffmpeg_path)
    available: list[str] = []
    details: dict[str, str] = {}

    if include_native:
        ok, msg = probe_dxgi_nvenc(dxgi_nvenc_path)
        details["dxgi-nvenc"] = msg
        if ok:
            available.append("dxgi-nvenc")

    ffmpeg_probes: list[tuple[str, str, list[str]]] = [
        ("d3d11-nvenc", "h264_nvenc", ["-preset", "p1", "-tune", "ull", "-zerolatency", "1"]),
        ("qsv-zc", "h264_qsv", ["-preset", "veryfast", "-async_depth", "1"]),
        ("amf-d3d11", "h264_amf", ["-usage", "ultralowlatency", "-quality", "speed"]),
    ]
    for mode, codec, args in ffmpeg_probes:
        ok, msg = probe_ffmpeg_encoder(ff, codec, args)
        details[mode] = msg
        if ok:
            available.append(mode)

    selected = available[0] if available else "d3d11-nvenc"
    return EncoderProbeResult(
        selected_mode=selected,
        available_modes=tuple(available),
        details=details,
    )
