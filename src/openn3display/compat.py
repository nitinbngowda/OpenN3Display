"""Explicit device & firmware compatibility verification for DJI Goggles N3."""

from __future__ import annotations

from dataclasses import dataclass
import json
from pathlib import Path
import re
from typing import Any

from .paths import resource_root

_FW_VER_RE = re.compile(r"\b(\d{2}\.\d{2}\.\d{2})\.?(\d{2})\b")


@dataclass(frozen=True)
class CompatibilityResult:
    ok: bool
    device_id: str
    firmware_version: str
    reason: str


def compatibility_manifest_path() -> Path:
    return resource_root() / "device" / "compatibility.json"


def load_compatibility_manifest(path: Path | None = None) -> dict[str, Any]:
    p = path or compatibility_manifest_path()
    data = json.loads(p.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not isinstance(data.get("targets"), dict):
        raise ValueError(f"Invalid compatibility manifest at {p}")
    return data


def extract_firmware_version(raw: str) -> str:
    """Extract and normalize a DJI `XX.XX.XXXX` (or `XX.XX.XX.XX`) firmware version string."""
    m = _FW_VER_RE.search(raw or "")
    return f"{m.group(1)}{m.group(2)}" if m else ""


def check_device_compatibility(
    dev: Any,
    *,
    manifest_path: Path | None = None,
    allow_unknown_firmware: bool = True,
) -> CompatibilityResult:
    """Verify connected goggles hardware ID and firmware version BEFORE modifying device state.

    Fails closed on:
    - ADB error or missing `ro.product.device`
    - Unsupported hardware ID (anything other than manifest targets, e.g. `e3t_zv300`)
    - Detected firmware version not in the target's `supported_firmware` list
    """
    try:
        manifest = load_compatibility_manifest(manifest_path)
    except Exception as exc:
        return CompatibilityResult(False, "", "", f"Compatibility manifest error: {exc}")

    targets = manifest["targets"]
    try:
        r = dev.shell(
            "echo DEV=$(getprop ro.product.device); "
            "echo FW0=$(getprop dji.prop.external_version); "
            "echo FW1=$(getprop ro.dji.version); "
            "echo FW2=$(getprop ro.build.display.id); "
            "echo FW3=$(getprop ro.build.version.incremental); "
            "echo FW4=$(cat /etc/dji_version 2>/dev/null | head -n 1)",
            timeout=6.0,
        )
    except Exception as exc:
        return CompatibilityResult(False, "", "", f"Failed querying device identity: {exc}")

    if r.returncode != 0:
        err = (r.stderr or r.stdout or "").strip()
        return CompatibilityResult(False, "", "", f"ADB device identity probe failed: {err or r.returncode}")

    dev_id = ""
    fw_candidates: list[str] = []
    for line in (r.stdout or "").splitlines():
        line = line.strip()
        if line.startswith("DEV="):
            dev_id = line[4:].strip()
        elif line.startswith(("FW0=", "FW1=", "FW2=", "FW3=", "FW4=")):
            val = line[4:].strip()
            if val:
                fw_candidates.append(val)

    if not dev_id:
        return CompatibilityResult(False, "", "", "Could not read ro.product.device from goggles")

    target = targets.get(dev_id)
    if not isinstance(target, dict):
        supported = ", ".join(sorted(targets.keys()))
        return CompatibilityResult(
            False,
            dev_id,
            "",
            f"Unsupported goggles hardware '{dev_id}' (supported: {supported}). Aborting before any device changes.",
        )

    supported_fw = [str(v) for v in target.get("supported_firmware", [])]
    detected_fw = ""
    for cand in fw_candidates:
        v = extract_firmware_version(cand)
        if v:
            detected_fw = v
            break

    if detected_fw:
        if supported_fw and detected_fw not in supported_fw:
            return CompatibilityResult(
                False,
                dev_id,
                detected_fw,
                f"Unsupported firmware {detected_fw} on {dev_id} "
                f"(verified: {', '.join(supported_fw)}). Aborting before any device or memory changes.",
            )
        return CompatibilityResult(True, dev_id, detected_fw, f"Verified {dev_id} fw {detected_fw}")

    if not allow_unknown_firmware:
        return CompatibilityResult(
            False,
            dev_id,
            "",
            f"Firmware version could not be confirmed on {dev_id} (verified: {', '.join(supported_fw)})",
        )
    return CompatibilityResult(
        True,
        dev_id,
        "unknown",
        f"Hardware {dev_id} verified (firmware string not exposed; in-memory LK signatures will still be verified)",
    )
