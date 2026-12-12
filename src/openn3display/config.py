"""Configuration models and empirically tested streaming presets."""

from __future__ import annotations

from dataclasses import asdict, dataclass, field
import json
import math
from pathlib import Path
import re
import sys
from typing import Callable, Literal

EncoderMode = Literal["auto", "dxgi-nvenc", "d3d11-nvenc", "nvenc-cpu", "qsv-zc", "amf-d3d11", "testsrc2"]
TimestampMode = Literal["real", "zero", "synthetic"]
ReceiverBackend = Literal["video0", "omx"]
TransportMode = Literal["usb-adb", "rndis-tcp"]
VALID_ENCODER_MODES = ("auto", "dxgi-nvenc", "d3d11-nvenc", "nvenc-cpu", "qsv-zc", "amf-d3d11", "testsrc2")
VALID_RECEIVER_BACKENDS = ("video0", "omx")
VALID_TRANSPORT_MODES = ("usb-adb", "rndis-tcp")
_HOST_RE = re.compile(r"\A[A-Za-z0-9._-]{1,253}\Z")
_RATE_RE = re.compile(r"\A[1-9]\d*[kKmM]\Z")


def _rate_to_bps(rate: str) -> int:
    s = rate.strip().upper()
    if s.endswith("M"):
        return int(s[:-1]) * 1_000_000
    if s.endswith("K"):
        return int(s[:-1]) * 1_000
    return int(s)


@dataclass
class OmxConfig:
    """Device-side OMX decoder/renderer toggles for mod_pc_display_exp.so."""

    disable_reorder: bool = True
    tcp_nodelay: bool = True
    in_buf: int = 4
    main_buf: int = 4
    skip_sub: bool = True
    ts_mode: TimestampMode = "real"

    def to_env_args(self) -> list[str]:
        """Build `KEY=VAL` arguments accepted by `run_pcd_exp.sh`."""
        args: list[str] = []
        if self.disable_reorder:
            args.append("ODJI_PC_DISABLE_REORDER=1")
        if self.tcp_nodelay:
            args.append("ODJI_PC_TCP_NODELAY=1")
        if 1 <= self.in_buf <= 16:
            args.append(f"ODJI_PC_IN_BUF={self.in_buf}")
        if 1 <= self.main_buf <= 16:
            args.append(f"ODJI_PC_MAIN_BUF={self.main_buf}")
        if self.skip_sub:
            args.append("ODJI_PC_SKIP_SUB=1")
        if self.ts_mode in ("real", "zero"):
            args.append(f"ODJI_PC_TS_MODE={self.ts_mode}")
        return args

    def validate(self) -> None:
        if not (3 <= self.in_buf <= 16):
            raise ValueError("in_buf must be between 3 (VC8000D nBufferCountMin) and 16")
        if not (3 <= self.main_buf <= 16):
            raise ValueError("main_buf must be between 3 (sink/decoder min) and 16")
        if self.ts_mode not in ("real", "zero", "synthetic"):
            raise ValueError(f"Unsupported ts_mode: {self.ts_mode}")


@dataclass
class StreamConfig:
    """End-to-end host capture, encoding, transport, and device configuration."""

    host: str = "192.168.60.2"
    port: int = 5572
    transport_mode: TransportMode = "rndis-tcp"
    encoder_mode: EncoderMode = "auto"
    output_idx: int = 0
    fps: int = 60
    width: int = 1920
    height: int = 1080
    bitrate: str = "12M"
    bufsize: str = "400K"
    gop: int = 120
    dup_frames: bool = True
    duration_sec: float = 0.0  # 0 = stream until stopped
    listen_timeout_sec: int = 60
    use_experimental_mod: bool = True
    receiver_backend: ReceiverBackend = "video0"
    video0_max_queued: int = 3
    auto_start_device: bool = True
    auto_enable_adb: bool = True
    show_hud: bool = True
    ffmpeg_path: str = ""
    adb_path: str = ""
    opendji_root: str = ""
    backup_dir: str = r"C:\n3-backup"
    csv_log_path: str = ""
    omx: OmxConfig = field(default_factory=OmxConfig)

    def effective_host(self) -> str:
        """Return target TCP host (`127.0.0.1` for driverless USB ADB forward, else RNDIS host)."""
        return "127.0.0.1" if self.transport_mode == "usb-adb" else self.host

    def validate(self) -> None:
        if not _HOST_RE.fullmatch(self.host):
            raise ValueError(f"Invalid host: {self.host!r}")
        if not (1 <= self.port <= 65535):
            raise ValueError(f"Invalid port: {self.port}")
        if self.transport_mode not in VALID_TRANSPORT_MODES:
            raise ValueError(f"Unsupported transport_mode: {self.transport_mode!r}")
        if self.encoder_mode not in VALID_ENCODER_MODES:
            raise ValueError(f"Unsupported encoder_mode: {self.encoder_mode!r}")
        if not (0 <= self.output_idx <= 7):
            raise ValueError("output_idx must be between 0 and 7")
        if self.receiver_backend not in VALID_RECEIVER_BACKENDS:
            raise ValueError(f"Unsupported receiver_backend: {self.receiver_backend!r}")
        if not (0 <= self.video0_max_queued <= 8):
            raise ValueError("video0_max_queued must be between 0 and 8")
        if not (15 <= self.fps <= 240):
            raise ValueError(f"Invalid fps: {self.fps}")
        if not (320 <= self.width <= 3840) or (self.width % 2):
            raise ValueError("Width must be an even integer between 320 and 3840")
        if not (240 <= self.height <= 2160) or (self.height % 2):
            raise ValueError("Height must be an even integer between 240 and 2160")
        if not _RATE_RE.fullmatch(self.bitrate):
            raise ValueError(f"Invalid bitrate format: {self.bitrate!r} (expected e.g. '12M' or '6000K')")
        bps = _rate_to_bps(self.bitrate)
        if not (500_000 <= bps <= 100_000_000):
            raise ValueError(f"Bitrate out of range (500K..100M): {self.bitrate!r}")
        if not _RATE_RE.fullmatch(self.bufsize):
            raise ValueError(f"Invalid bufsize format: {self.bufsize!r} (expected e.g. '400K')")
        buf_bps = _rate_to_bps(self.bufsize)
        if not (50_000 <= buf_bps <= 50_000_000):
            raise ValueError(f"Bufsize out of range (50K..50M): {self.bufsize!r}")
        if self.gop < 1 or self.gop > 600:
            raise ValueError("GOP must be between 1 and 600")
        if not math.isfinite(self.duration_sec) or self.duration_sec < 0:
            raise ValueError("duration_sec must be a finite number >= 0")
        if not math.isfinite(self.listen_timeout_sec) or not (5 <= self.listen_timeout_sec <= 300):
            raise ValueError("listen_timeout_sec must be a finite number between 5 and 300")
        self.omx.validate()

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, data: dict) -> "StreamConfig":
        raw = dict(data)
        omx_raw = raw.pop("omx", {}) or {}
        omx = OmxConfig(**{k: v for k, v in omx_raw.items() if k in OmxConfig.__dataclass_fields__})
        valid = {k: v for k, v in raw.items() if k in cls.__dataclass_fields__}
        return cls(**valid, omx=omx)


PRESETS: dict[str, dict] = {
    "FPV Sim Ultra-Low Latency (<30 ms, DXGI-NVENC + RNDIS + VIDEO0)": {
        "transport_mode": "rndis-tcp",
        "receiver_backend": "video0",
        "video0_max_queued": 3,
        "encoder_mode": "auto",
        "fps": 60,
        "bitrate": "12M",
        "bufsize": "400K",
        "gop": 120,
        "use_experimental_mod": True,
        "omx": {
            "disable_reorder": True,
            "tcp_nodelay": True,
            "in_buf": 4,
            "main_buf": 4,
            "skip_sub": True,
            "ts_mode": "real",
        },
    },
    "Plug-and-Play USB Bulk (No Static IP, VIDEO0 Zero-Copy)": {
        "transport_mode": "usb-adb",
        "receiver_backend": "video0",
        "video0_max_queued": 3,
        "encoder_mode": "auto",
        "fps": 60,
        "bitrate": "12M",
        "bufsize": "400K",
        "gop": 120,
        "use_experimental_mod": True,
        "omx": {
            "disable_reorder": True,
            "tcp_nodelay": True,
            "in_buf": 4,
            "main_buf": 4,
            "skip_sub": True,
            "ts_mode": "real",
        },
    },
    "FPV Sim Low-Latency (OMX /vendor Mod, 38-52 ms)": {
        "receiver_backend": "omx",
        "encoder_mode": "d3d11-nvenc",
        "fps": 60,
        "bitrate": "12M",
        "bufsize": "400K",
        "gop": 120,
        "use_experimental_mod": True,
        "omx": {
            "disable_reorder": True,
            "tcp_nodelay": True,
            "in_buf": 4,
            "main_buf": 4,
            "skip_sub": True,
            "ts_mode": "real",
        },
    },
    "FPV Sim Ultra-Low Buffer (MAIN_BUF=3)": {
        "encoder_mode": "d3d11-nvenc",
        "fps": 60,
        "bitrate": "10M",
        "bufsize": "300K",
        "gop": 120,
        "use_experimental_mod": True,
        "omx": {
            "disable_reorder": True,
            "tcp_nodelay": True,
            "in_buf": 3,
            "main_buf": 3,
            "skip_sub": True,
            "ts_mode": "real",
        },
    },
    "High Quality Desktop (20 Mbps)": {
        "encoder_mode": "d3d11-nvenc",
        "fps": 60,
        "bitrate": "20M",
        "bufsize": "700K",
        "gop": 120,
        "use_experimental_mod": True,
        "omx": {
            "disable_reorder": True,
            "tcp_nodelay": True,
            "in_buf": 4,
            "main_buf": 4,
            "skip_sub": True,
            "ts_mode": "real",
        },
    },
    "Stock OpenDJI Mod (Control)": {
        "encoder_mode": "d3d11-nvenc",
        "fps": 60,
        "bitrate": "6M",
        "bufsize": "300K",
        "gop": 120,
        "use_experimental_mod": False,
        "omx": {
            "disable_reorder": False,
            "tcp_nodelay": False,
            "in_buf": 16,
            "main_buf": 7,
            "skip_sub": False,
            "ts_mode": "synthetic",
        },
    },
}


def settings_file_path() -> Path:
    base = Path.home() / ".openn3display"
    base.mkdir(parents=True, exist_ok=True)
    return base / "settings.json"


def save_settings(cfg: StreamConfig, path: Path | None = None) -> Path:
    target = path or settings_file_path()
    target.parent.mkdir(parents=True, exist_ok=True)
    tmp = target.with_suffix(target.suffix + ".tmp")
    tmp.write_text(json.dumps(cfg.to_dict(), indent=2), encoding="utf-8")
    tmp.replace(target)
    return target


def load_settings(
    path: Path | None = None,
    on_warn: Callable[[str], None] | None = None,
) -> StreamConfig:
    target = path or settings_file_path()
    if not target.is_file():
        return StreamConfig()
    try:
        data = json.loads(target.read_text(encoding="utf-8"))
        if not isinstance(data, dict):
            raise ValueError(f"Expected JSON object in {target}, got {type(data).__name__}")
        cfg = StreamConfig.from_dict(data)
        cfg.validate()
        return cfg
    except Exception as exc:
        msg = f"Failed to load settings from {target} ({exc}); falling back to defaults."
        if on_warn is not None:
            on_warn(msg)
        else:
            print(f"WARNING: {msg}", file=sys.stderr)
        return StreamConfig()
