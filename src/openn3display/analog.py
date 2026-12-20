# SPDX-License-Identifier: GPL-3.0-or-later
"""Native 5.8 GHz Sparrow2 Analog FPV controller for DJI Goggles N3 (01.00.0900).

100% zero-/vendor-write architecture:
- Stages verified prebuilt binaries into /data/dji/analog/ (survives reboots)
- Runs volatile RAM-only Sparrow2 AP hook + 2-word N3 L1C2 Mute-Lock (s2_rf_switch.sh)
- Decodes NTSC/PAL video in four strips per field (s2_sdr_daemon)
- Renders full-screen 1080p NV12 directly on /dev/dji_display (n3_analog_disp)
  with 5D joystick channel/band tuning and Back-hold Digital O4 restore.
"""

from __future__ import annotations

import hashlib
import re
import subprocess
import tempfile
import time
import uuid
from pathlib import Path
from typing import Callable

from . import bundle as _bundle
from .bundle import ANALOG_FILES, BUNDLE_FILES, DEVICE_ANALOG_HOME, SUMS_NAME, Installed
from .compat import check_device_compatibility
from .config import StreamConfig
from .device import PERSIST_UNKNOWN, DeviceController
from .paths import bundled_analog_dir

FPV_BANDS: dict[str, list[int]] = {
    "R": [5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917],
    "F": [5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880],
    "E": [5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945],
    "B": [5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866],
    "A": [5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725],
}

# Bundle stamp (audit P2-3): identifies the set of binaries the native menu
# copies to /vendor. build_userspace.ps1 writes it next to the binaries; the
# launcher compares the /vendor copy with the /data one before every session.
STAMP_NAME = _bundle.STAMP_NAME
VENDOR_STAMP_NAME = _bundle.VENDOR_STAMP_NAME
STAMP_FORMAT = 1

DEVICE_LAUNCHER = f"{DEVICE_ANALOG_HOME}/n3_analog_launcher.sh"
START_LOG = "/data/local/tmp/odji/analog_start.log"
DEVICE_COMMON_HOME = _bundle.DEVICE_COMMON_HOME
DEVICE_DIGITAL_HOME = _bundle.DEVICE_DIGITAL_HOME
DEVICE_MENU_SUPERVISOR = f"{DEVICE_COMMON_HOME}/n3_menu_supervisor.sh"
DEVICE_MENU_SO = "/vendor/mod_n3_menu.so"
DVR_ROOTS = (
    "/mnt/media_rw/sdcard0/DCIM/100MEDIA",
    "/mnt/media_rw/sdcard0/DCIM/OpenN3Display",
    "/sdcard/DCIM/OpenN3Display",
    "/mnt/media_rw/emulated/DCIM/OpenN3Display",
    "/data/local/tmp/odji/dvr",
    "/mnt/media_rw/sdcard0/DCIM/AnalG3N",
    "/sdcard/DCIM/AnalG3N",
)


MENU_BINARIES = dict(_bundle.VENDOR_FILES)
# Everything the /vendor transaction stages, verifies, renames and removes.
MENU_FILES = {**MENU_BINARIES, STAMP_NAME: VENDOR_STAMP_NAME}


def _parse_stamp_hashes(text: str) -> dict[str, str]:
    return dict(re.findall(r"^([a-zA-Z0-9_.-]+)=([0-9a-f]{64})$", text, re.M))


def _parse_install_versions(text: str) -> dict[str, str]:
    values = dict(
        line.split("=", 1)
        for line in text.splitlines()
        if "=" in line
    )
    fallback = values.get("version", "")
    versions: dict[str, str] = {}
    for name in ("analog", "digital"):
        if values.get(name) != "1":
            continue
        key = f"{name}_version"
        versions[name] = values[key] if key in values else fallback
    return versions


def analog_stamp_text(bundle_dir: Path | None = None) -> str:
    """Return the full-package stamp (Analog + Digital + common menu)."""
    return _bundle.component_stamp_text(("analog", "digital"), bundle_dir)


MENU_COMMIT_SCRIPT = "/data/dji/.n3_menu_commit.sh"
# Written by the host only after the new /vendor state passed its SHA-256 and UI
# checks. Leftover backups with this marker are finished; without it, rolled back.
MENU_VERIFIED_MARK = "/data/dji/.n3_menu_verified"
VENDOR_GUARD_SCRIPT = "/data/dji/.n3_vendor_guard.sh"
VENDOR_TXN_LOCK = "/data/local/tmp/odji/vendor_txn"
VENDOR_RW_MAX_SEC = 180

# Analog/DVR must be idle before /vendor changes. Menu sessions run the flat
# /vendor/odji_* names (comm is cut to 15 chars, so `pgrep -x` misses them) and
# under dji_services, which su may not see in /proc (hidepid=2): also check the
# pid files and whether the daemon refreshed analog.status in the last 10 s.
MENU_IDLE_CHECK = (
    "cd /data/local/tmp/odji 2>/dev/null; busy=0; "
    "pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon|[n]3_avc' >/dev/null && busy=1; "
    "{ pgrep -x n3_openipc_rx >/dev/null || pgrep -x odji_n3_openipc >/dev/null || "
    "pgrep -x n3_wifilink_dis >/dev/null || pgrep -x odji_n3_wifilin >/dev/null; } && busy=1; "
    "[ -e analog-on ] && busy=1; "
    "[ -e openipc-on ] && busy=1; "
    "[ -e digital/openipc-on ] && busy=1; "
    "for f in disp.pid sdr_daemon.pid openipc_rx.pid openipc_wfb.pid "
    "digital/openipc_rx.pid digital/openipc_wfb.pid; do p=$(cat $f 2>/dev/null); "
    '[ -n "$p" ] && [ -d "/proc/$p" ] && busy=1; done; '
    "if [ -f analog.status ]; then "
    "ts=$(stat -c %Y analog.status 2>/dev/null || stat -f %m analog.status 2>/dev/null || echo 0); "
    "a=$(( $(date +%s) - $ts )); "
    '[ "$a" -lt 10 ] && busy=1; fi; '
    '[ "$busy" = 0 ] && echo IDLE'
)

# Does a session run right now? Menu sessions after a power-on are invisible to su
# and have other names, so their markers count too. analog.status is left out: it
# still looks fresh for 10 s after a stop.
ANALOG_LIVE_CHECK = (
    "{ pgrep -x n3_analog_disp || pgrep -f '/odji_[n]3_analog_disp' || [ -e /data/local/tmp/odji/analog-on ] || "
    "{ read -r s < /data/local/tmp/odji/menu_session && "
    '[ "${s%%:*}" = "$(cat /proc/sys/kernel/random/boot_id)" ]; }; } >/dev/null 2>&1'
)

# The goggles record to the SD card only. Without one the folder is missing, or is a plain
# folder on the parent file system (the same test as sd_card_present() in n3_avc.h).
SD_CARD_CHECK = (
    "{ sd=$(stat -c %d /mnt/media_rw/sdcard0 2>/dev/null) && [ -n \"$sd\" ] && "
    '[ "$sd" != "$(stat -c %d /mnt/media_rw 2>/dev/null)" ]; }'
)

# Device-owned /vendor rw window (runs as su). It takes a mkdir lock tagged with
# boot_id and pid, remounts rw, and remounts ro when the host writes "done", when
# the deadline passes, or on INT/TERM. It ignores SIGHUP so an adb kill-server,
# PC sleep or USB unplug cannot leave /vendor writable until the next reboot.
_VENDOR_GUARD = r"""#!/system/bin/sh
L=""" + VENDOR_TXN_LOCK + r"""
B=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
now=$(date +%s)
if ! mkdir "$L" 2>/dev/null; then
    ob=$(cat "$L/boot_id" 2>/dev/null); op=$(cat "$L/pid" 2>/dev/null)
    ts=$(stat -c %Y "$L" 2>/dev/null || stat -f %m "$L" 2>/dev/null || echo 0)
    age=$(( now - ts ))
    if [ "$ob" = "$B" ] && [ -n "$op" ] && kill -0 "$op" 2>/dev/null; then echo BUSY; exit 3; fi
    if [ "$ob" = "$B" ] && [ -z "$op" ] && [ "$age" -lt 30 ]; then echo BUSY; exit 3; fi
    rm -rf "$L"
    mkdir "$L" 2>/dev/null || { echo BUSY; exit 3; }
fi
echo "$B" > "$L/boot_id"
echo "$$" > "$L/pid"
close_ro() {
    trap - EXIT INT TERM
    i=0
    while [ "$i" -lt 3 ]; do
        mount -o remount,ro /vendor 2>/dev/null
        grep ' /vendor ' /proc/mounts | grep -q ' ro[ ,]' && break
        sleep 1; i=$((i + 1))
    done
    rm -rf "$L"
}
trap '' HUP
trap close_ro EXIT
trap 'exit 1' INT TERM
mount -o remount,rw /vendor || { echo FAIL; exit 1; }
: > "$L/ready"
i=0
while [ ! -e "$L/done" ] && [ "$i" -lt "${1:-""" + str(VENDOR_RW_MAX_SEC) + r"""}" ]; do sleep 1; i=$((i + 1)); done
exit 0
"""


def _menu_change_sets(
    remove: bool,
    components: str | tuple[str, ...] | list[str] | None,
    *,
    active_components: str | tuple[str, ...] | list[str] | None,
    added_components: str | tuple[str, ...] | list[str] | None,
    removed_components: str | tuple[str, ...] | list[str] | None,
) -> tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]]:
    """Return (final_active, added, removed), keeping the legacy defaults."""
    selected = _bundle.normalize_components(components)
    active = (
        _bundle.normalize_components(active_components)
        if active_components is not None
        else (() if remove else selected)
    )
    added = (
        _bundle.normalize_components(added_components)
        if added_components is not None
        else (() if remove else selected)
    )
    removed = (
        _bundle.normalize_components(removed_components)
        if removed_components is not None
        else (selected if remove else ())
    )
    if not set(added) <= set(active) or set(removed) & set(active) or set(removed) & set(added):
        raise ValueError("A component cannot be both added and removed in one transaction")
    return active, added, removed


def _menu_transaction(
    remove: bool = False,
    components: str | tuple[str, ...] | list[str] | None = None,
    *,
    active_components: str | tuple[str, ...] | list[str] | None = None,
    added_components: str | tuple[str, ...] | list[str] | None = None,
    removed_components: str | tuple[str, ...] | list[str] | None = None,
    stamp_text: str | None = None,
) -> str:
    """Stage changed /vendor files and preserve untouched component binaries."""
    active, added, removed = _menu_change_sets(
        remove,
        components,
        active_components=active_components,
        added_components=added_components,
        removed_components=removed_components,
    )
    staged: dict[str, str] = {}
    if added:
        staged.update(_bundle.VENDOR_BY_COMPONENT["common"])
        for name in added:
            staged.update(_bundle.VENDOR_BY_COMPONENT[name])
    deleted = {
        dst
        for name in removed
        for dst in _bundle.VENDOR_BY_COMPONENT[name].values()
    }
    if not active:
        deleted.update(_bundle.VENDOR_BY_COMPONENT["common"].values())
    targets = [*staged.values(), *sorted(deleted - set(staged.values()))]
    if active or deleted:
        targets.append(VENDOR_STAMP_NAME)
    targets = list(dict.fromkeys(targets))
    names = " ".join(targets)
    final_stamp = (
        stamp_text
        if stamp_text is not None
        else (_bundle.component_stamp_text(active) if active else "")
    )
    plan_text = (
        "active=" + ",".join(active) + "\n"
        + "added=" + ",".join(added) + "\n"
        + "removed=" + ",".join(removed) + "\n"
    )
    script = """#!/system/bin/sh
cd /vendor || exit 1
names='""" + names + """'
rollback() {
    trap - EXIT HUP INT TERM
    rc=0
    for name in $names; do
        if [ -f ".odji_prev_$name" ]; then
            mv -f ".odji_prev_$name" "$name" || rc=1
        elif [ -f ".odji_absent_$name" ]; then
            rm -f "$name" || rc=1
        fi
        rm -f ".odji_stage_$name" ".odji_absent_$name" || rc=1
    done
    rm -f """ + _bundle.VENDOR_PLAN_NAME + """ || rc=1
    sync
    return "$rc"
}
case "$1" in
    rollback) rollback; exit $? ;;
    finish)
        for name in $names; do
            rm -f ".odji_prev_$name" ".odji_absent_$name" ".odji_stage_$name" || exit 1
        done
        rm -f """ + _bundle.VENDOR_PLAN_NAME + """ || exit 1
        sync
        exit $? ;;
    apply) ;;
    *) exit 1 ;;
esac
[ ! -e """ + _bundle.VENDOR_PLAN_NAME + """ ] || exit 1
for name in $names; do
    for f in "$name" ".odji_prev_$name" ".odji_absent_$name" ".odji_stage_$name"; do
        [ ! -L "$f" ] || exit 1
        [ ! -e "$f" ] || { [ "$f" = "$name" ] && [ -f "$f" ]; } || exit 1
    done
done
trap 'rollback; exit 1' EXIT HUP INT TERM
"""
    if (active or deleted) and plan_text:
        script += (
            f"rm -f {_bundle.VENDOR_PLAN_NAME} || exit 1\n"
            f"cat > {_bundle.VENDOR_PLAN_NAME} << 'ODJI_PLAN'\n{plan_text}ODJI_PLAN\n"
        )
    checks = []
    for asset, name in staged.items():
        digest = hashlib.sha256((bundled_analog_dir() / asset).read_bytes()).hexdigest()
        component = _bundle.vendor_source_component(asset)
        source = f"{_bundle.DEVICE_COMPONENT_HOME[component]}/{asset}"
        script += f"cp {source} .odji_stage_{name} && chmod 755 .odji_stage_{name} || exit 1\n"
        script += f'[ "$(sha256sum .odji_stage_{name} | cut -d " " -f1)" = {digest} ] || exit 1\n'
        checks.append(f'[ "$(sha256sum {name} | cut -d " " -f1)" = {digest} ] || exit 1\n')
    if active:
        stamp_block = final_stamp if final_stamp.endswith("\n") else final_stamp + "\n"
        stamp_digest = hashlib.sha256(stamp_block.encode("ascii")).hexdigest()
        script += (
            f"cat > .odji_stage_{VENDOR_STAMP_NAME} << 'ODJI_STAMP'\n"
            f"{stamp_block}ODJI_STAMP\n"
            f"chmod 644 .odji_stage_{VENDOR_STAMP_NAME} || exit 1\n"
            f'[ "$(sha256sum .odji_stage_{VENDOR_STAMP_NAME} | cut -d " " -f1)" = {stamp_digest} ] || exit 1\n'
        )
        checks.append(
            f'[ "$(sha256sum {VENDOR_STAMP_NAME} | cut -d " " -f1)" = {stamp_digest} ] || exit 1\n'
        )
    if deleted:
        checks.append(
            "for name in " + " ".join(sorted(deleted)) + "; do [ ! -e \"$name\" ] || exit 1; done\n"
        )
    script += """sync || exit 1
for name in $names; do
    if [ -e "$name" ]; then
        mv "$name" ".odji_prev_$name" || exit 1
    else
        : > ".odji_absent_$name" || exit 1
    fi
    if [ -f ".odji_stage_$name" ]; then
    mv ".odji_stage_$name" "$name" || exit 1
    fi
"""
    return script + "done\n" + "".join(checks) + "sync || exit 1\ntrap - EXIT HUP INT TERM\n"


def _clip_path(path: str) -> bool:
    root, _, name = path.rpartition("/")
    return root in DVR_ROOTS and bool(re.fullmatch(r"(?:N3|DJI)_[0-9]{4}\.(?:avi|mp4|mov)", name, re.I))



def channel_freq_mhz(band: str, ch: int) -> int:
    b = band.upper().strip()
    if b not in FPV_BANDS:
        raise ValueError(f"Invalid FPV band {band!r} (expected one of {', '.join(FPV_BANDS)})")
    if not (1 <= ch <= 8):
        raise ValueError(f"Invalid FPV channel {ch} (expected 1..8)")
    return FPV_BANDS[b][ch - 1]


def verify_analog_bundle(bundle_dir: Path | None = None) -> tuple[bool, str]:
    """Verify all bundled N3 feature files and the full-package stamp."""
    d = bundle_dir or bundled_analog_dir()
    sums_file = d / SUMS_NAME
    if not sums_file.is_file():
        return False, f"Analog SHA256SUMS.txt missing at {sums_file}"
    expected: dict[str, str] = {}
    for line in sums_file.read_text(encoding="utf-8").splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1]] = parts[0].lower()
    for name in _bundle.BUNDLE_FILES:
        fp = d / name
        if not fp.is_file():
            return False, f"Missing gadget asset: {fp}"
        exp = expected.get(name)
        if not exp:
            return False, f"Missing SHA-256 entry for {name}"
        got = hashlib.sha256(fp.read_bytes()).hexdigest().lower()
        if got != exp:
            return False, f"SHA-256 mismatch for {name}: expected {exp[:12]}, got {got[:12]}"
    if (d / STAMP_NAME).read_bytes() != analog_stamp_text(d).encode("ascii"):
        return False, f"{STAMP_NAME} does not describe the bundled binaries; rerun build_userspace.ps1"
    return True, f"All {len(_bundle.BUNDLE_FILES)} N3 assets verified"


class AnalogController:
    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.dev = DeviceController(cfg, on_log=on_log)
        self.on_log = on_log or (lambda _m: None)
        self._menu_plan: tuple[
            bool,
            tuple[str, ...],
            tuple[str, ...],
            tuple[str, ...],
            tuple[str, ...],
            str | None,
        ] | None = None

    def _has_adb(self) -> bool:
        try:
            r = self.dev.adb("get-state", timeout=4.0)
            if r.returncode == 0 and "device" in r.stdout:
                return True
            from . import device as _devmod

            if (time.monotonic() - _devmod._LAST_ADB_RESTART_AT) < 5.0:
                return self.dev.wait_for_adb_ready(timeout=3.0)
            return False
        except Exception:
            return False

    def _ensure_adb(self) -> tuple[bool, str]:
        if self._has_adb():
            return True, "ADB connected"
        if self.cfg.auto_enable_adb:
            return self.dev.enable_adb_session()
        return False, "ADB not connected. Enable ADB or install Persistent Root first."

    def install_bundle(
        self,
        *,
        components: str | tuple[str, ...] | list[str] | None = None,
        enable_boot_sync: bool = True,
    ) -> tuple[bool, str]:
        """Stage verified feature files into their own /data directories."""
        enabled = _bundle.normalize_components(components)
        if not enabled:
            return False, "Choose Analog or Digital."
        ok, msg = verify_analog_bundle()
        if not ok:
            return False, msg
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        if not self.is_idle():
            return False, "Stop Analog and recording before changing its files."

        ok, msg = self.undo_unfinished_install()
        if not ok:
            return False, msg
        active = self._active_components(enabled)
        try:
            gs_key = self._configured_gs_key() if "digital" in enabled else None
        except ValueError as exc:
            return False, str(exc)
        self.on_log("Copying the selected feature files next to the installed ones (zero /vendor writes)...")
        ok, msg = _bundle.stage_bundle(
            self.dev,
            components=enabled,
            active_components=active,
            gs_key=gs_key,
            installed_hashes=self._vendor_hashes(active),
            installed_versions=self._installed_versions(),
        )
        if ok:
            ok, msg = _bundle.verify_stage(
                self.dev,
                components=enabled,
                active_components=active,
                gs_key=gs_key,
                installed_hashes=self._vendor_hashes(active),
                installed_versions=self._installed_versions(),
            )
        if not ok:
            return False, msg
        ok, msg = self.swap_bundle(
            components=enabled, active_components=active, enable_boot_sync=enable_boot_sync
        )
        if not ok:
            return False, msg
        _bundle.finish_swap(self.dev)
        label = "Digital" if enabled == ("digital",) else "Analog" if enabled == ("analog",) else "Analog + Digital"
        self.on_log(f"{label} installed cleanly (zero /vendor writes).")
        return True, f"{label} installed cleanly (zero /vendor writes)."

    def _configured_gs_key(self) -> bytes | None:
        """The custom GS key selected on this PC, or None for the bundled default."""
        path = (self.cfg.gs_key_path or "").strip()
        return _bundle.read_gs_key(path) if path else None

    def _active_components(self, components: tuple[str, ...]) -> tuple[str, ...]:
        """Return the final active set without adding other files to this transaction."""
        try:
            present = set(self.inspect().components)
        except Exception:
            present = set()
        wanted = present | set(components)
        return tuple(name for name in ("analog", "digital") if name in wanted)

    def install_gs_key(self, gs_key: bytes | None = None) -> tuple[bool, str]:
        """Atomically replace the OpenIPC GS key without touching the rest of the bundle."""
        if gs_key is None:
            try:
                gs_key = _bundle.bundled_gs_key()
            except ValueError as exc:
                return False, str(exc)
        if len(gs_key) != _bundle.GS_KEY_BYTES:
            return False, f"GS key must be exactly {_bundle.GS_KEY_BYTES} bytes"
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        if not self.is_idle():
            return False, "Leave OpenIPC and stop Analog before changing the GS key."
        target = f"{DEVICE_DIGITAL_HOME}/{_bundle.GS_KEY_NAME}"
        tmp = f"{DEVICE_DIGITAL_HOME}/.{_bundle.GS_KEY_NAME}.new"
        if not self.dev.shell(f"[ -d {DEVICE_DIGITAL_HOME} ] && echo OK").stdout.strip().endswith("OK"):
            return False, "Install Digital before applying a GS key."
        digest = hashlib.sha256(gs_key).hexdigest()
        with tempfile.TemporaryDirectory() as local_dir:
            local = Path(local_dir) / _bundle.GS_KEY_NAME
            local.write_bytes(gs_key)
            pushed = self.dev.adb("push", str(local), tmp, timeout=25.0)
        if pushed.returncode:
            return False, f"The GS key was not copied: {(pushed.stderr or pushed.stdout).strip()}"
        script = (
            "set -e; "
            f"T='{tmp}'; K='{target}'; "
            "trap 'rm -f \"$T\"' EXIT; "
            "[ -f \"$T\" ]; "
            "n=$(wc -c < \"$T\" | tr -d ' '); [ \"$n\" = 64 ]; "
            f"h='{digest}'; "
            "[ \"$(sha256sum \"$T\" | cut -d ' ' -f1)\" = \"$h\" ]; "
            "chmod 600 \"$T\"; "
            "mv -f \"$T\" \"$K\"; "
            "chmod 600 \"$K\"; "
            "sync; "
            "[ \"$(sha256sum \"$K\" | cut -d ' ' -f1)\" = \"$h\" ]; "
            "echo KEY_OK"
        )
        r = self.dev.shell(script, timeout=20.0)
        if r.returncode or "KEY_OK" not in (r.stdout or ""):
            return False, f"The GS key was not changed: {(r.stderr or r.stdout or '').strip()}"
        self.on_log("OpenIPC GS key updated on the goggles.")
        return True, "GS key updated. Start OpenIPC to use the new key."

    def _uninstall_target_metadata(
        self, remaining: tuple[str, ...]
    ) -> tuple[bytes, bytes]:
        """Snapshot the final metadata before any installed file moves."""
        if not remaining:
            return b"", b""
        live_versions = self._installed_versions()
        info = _bundle.install_info_text(
            analog="analog" in remaining,
            digital="digital" in remaining,
            analog_version=(
                live_versions.get("analog", "") if "analog" in remaining else ""
            ),
            digital_version=(
                live_versions.get("digital", "") if "digital" in remaining else ""
            ),
        ).encode("ascii")
        stamp = _bundle.component_stamp_text_from_hashes(
            remaining, self._vendor_hashes(remaining)
        ).encode("ascii")
        return info, stamp

    def _stage_uninstall_target(
        self, remaining: tuple[str, ...], backup: str, info: bytes, stamp: bytes
    ) -> tuple[bool, str]:
        """Prepare final metadata without placing it in the live common folder.

        The vendor transaction is the commit point. Until it is verified, the
        live metadata must continue to describe the old installation so an
        interrupted removal restores the old component cleanly.
        """
        r = self.dev.shell(f"rm -rf '{backup}' && mkdir -p '{backup}/common'")
        if r.returncode:
            return False, f"Could not prepare the uninstall: {(r.stderr or r.stdout).strip()}"
        if not remaining:
            return True, ""
        with tempfile.TemporaryDirectory() as tmp:
            files = (
                (Path(tmp) / "target.info", info, "target.install.info"),
                (Path(tmp) / "target.stamp", stamp, "target.analog.stamp"),
            )
            for local, data, name in files:
                local.write_bytes(data)
                pushed = self.dev.adb(
                    "push", str(local), f"{backup}/{name}", timeout=20.0
                )
                if pushed.returncode:
                    self.dev.shell(f"rm -rf '{backup}'")
                    return False, (
                        "The uninstall metadata was not copied: "
                        f"{(pushed.stderr or pushed.stdout).strip()}"
                    )
        checks = [
            f"[ -f '{backup}/target.install.info' ]",
            f"[ -f '{backup}/target.analog.stamp' ]",
            (
                f'[ "$(sha256sum {backup}/target.install.info | cut -d " " -f1)" '
                f'= {hashlib.sha256(info).hexdigest()} ]'
            ),
            (
                f'[ "$(sha256sum {backup}/target.analog.stamp | cut -d " " -f1)" '
                f'= {hashlib.sha256(stamp).hexdigest()} ]'
            ),
        ]
        r = self.dev.shell("set -e; " + "; ".join(checks))
        if r.returncode:
            self.dev.shell(f"rm -rf '{backup}'")
            return False, "The saved uninstall metadata did not verify."
        return True, ""

    def _apply_uninstall_target(
        self, remaining: tuple[str, ...], backup: str
    ) -> tuple[bool, str]:
        """Make the already-verified target metadata live after vendor commits."""
        if not remaining:
            return self._remove_common_metadata()
        r = self.dev.shell(
            "set -e; "
            f"mkdir -p '{DEVICE_COMMON_HOME}'; "
            f"cp -p '{backup}/target.install.info' '{DEVICE_COMMON_HOME}/.uninstall-install.info'; "
            f"cp -p '{backup}/target.analog.stamp' '{DEVICE_COMMON_HOME}/.uninstall-analog.stamp'; "
            f"chmod 644 '{DEVICE_COMMON_HOME}/.uninstall-install.info' "
            f"'{DEVICE_COMMON_HOME}/.uninstall-analog.stamp'; "
            f"mv -f '{DEVICE_COMMON_HOME}/.uninstall-install.info' "
            f"'{DEVICE_COMMON_HOME}/{_bundle.INFO_NAME}'; "
            f"mv -f '{DEVICE_COMMON_HOME}/.uninstall-analog.stamp' "
            f"'{DEVICE_COMMON_HOME}/{_bundle.STAMP_NAME}'; sync"
        )
        if r.returncode:
            return False, f"Common metadata was not updated: {(r.stderr or r.stdout).strip()}"
        return True, ""

    def _installed_versions(self) -> dict[str, str]:
        """Read each component's own version from the separated common metadata."""
        r = self.dev.shell(f"cat '{DEVICE_COMMON_HOME}/{_bundle.INFO_NAME}' 2>/dev/null")
        if r.returncode or not r.stdout:
            return {}
        return _parse_install_versions(r.stdout)

    def _vendor_hashes(self, components: tuple[str, ...] | None = None) -> dict[str, str]:
        """Read hashes for the live /vendor copies without modifying them."""
        wanted = _bundle.vendor_for(components)
        paths = " ".join(f"/vendor/{dst}" for dst in wanted.values())
        if not paths:
            return {}
        r = self.dev.shell(f"sha256sum {paths} 2>/dev/null")
        if r.returncode:
            return {}
        reverse = {dst: src for src, dst in wanted.items()}
        out: dict[str, str] = {}
        for line in (r.stdout or "").splitlines():
            parts = line.split()
            if len(parts) >= 2 and parts[0].isalnum():
                path = parts[-1].rsplit("/", 1)[-1]
                source = reverse.get(path)
                if source and re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
                    out[source] = parts[0].lower()
        return out

    def _planned_common_stamp(
        self,
        components: tuple[str, ...],
        *,
        bump: tuple[str, ...],
        installed_hashes: dict[str, str] | None = None,
    ) -> str:
        """Build the stamp that the transaction is about to put in /vendor.

        On an install the changed component comes from the data file we are
        about to copy.  On an update the component is already replaced in
        /data, so its package hash is the target.  For a component that was
        not changed, use the live /vendor hash and keep its version intact.
        """
        d = bundled_analog_dir()
        changed = set(_bundle.normalize_components(bump))
        hashes = dict(installed_hashes or self._vendor_hashes(components))
        for source, _dst in _bundle.vendor_for(components).items():
            owner = _bundle.vendor_source_component(source)
            if owner in changed or owner == "common":
                hashes[source] = hashlib.sha256((d / source).read_bytes()).hexdigest()
        return _bundle.component_stamp_text_from_hashes(components, hashes, d)

    def _uninstall_backup_dir(self) -> str | None:
        """Return the existing uninstall transaction directory, if any."""
        for backup in (_bundle.UNINSTALL_STAGE_DIR, _bundle.UNINSTALL_PREV_DIR):
            r = self.dev.shell(f"[ -d '{backup}' ] && echo PRESENT")
            if r.returncode == 0 and (r.stdout or "").strip().endswith("PRESENT"):
                return backup
        return None

    def _uninstall_plan(self, backup: str) -> dict[str, str] | None:
        """Read the final component set saved before an uninstall changed /vendor."""
        r = self.dev.shell(f"cat '{backup}/remaining' 2>/dev/null")
        if r.returncode:
            return None
        text = (r.stdout or "").strip()
        if not text:
            return None
        lines = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
        remaining = _bundle.normalize_components(
            tuple(name for name in lines.get("remaining", "").split(",") if name)
        )
        removed = _bundle.normalize_components(
            tuple(name for name in lines.get("removed", "").split(",") if name)
        )
        if len(removed) != 1 or (remaining and removed[0] in remaining):
            return None
        return {"remaining": ",".join(remaining), "removed": removed[0]}

    @staticmethod
    def _uninstall_marker(remaining: tuple[str, ...], name: str) -> str:
        return (
            f"remaining={','.join(remaining)}\n"
            f"removed={name}\n"
        )

    def _restore_uninstall_backup(self, component: str, backup: str) -> bool:
        home = _bundle.DEVICE_COMPONENT_HOME[component]
        r = self.dev.shell(
            f"set -e; "
            f"if [ -d '{backup}/component' ]; then rm -rf '{home}'; mv '{backup}/component' '{home}'; fi; "
            f"for f in {_bundle.INFO_NAME} {_bundle.STAMP_NAME}; do "
            f"  if [ -f '{backup}/common/$f' ]; then mkdir -p '{DEVICE_COMMON_HOME}'; "
            f"    cp -p '{backup}/common/$f' '{DEVICE_COMMON_HOME}/$f'; "
            f"  else rm -f '{DEVICE_COMMON_HOME}/$f'; fi; "
            f"done; rm -rf '{backup}'; sync"
        )
        return r.returncode == 0

    def _vendor_components_match(
        self, components: tuple[str, ...], backup: str
    ) -> bool:
        """Check /vendor against the metadata saved before this removal."""
        expected: dict[str, str] = {}
        checks = ["cd /vendor || exit 1"]
        if components:
            r = self.dev.shell(
                f"cat '{backup}/target.analog.stamp' 2>/dev/null"
            )
            text = r.stdout or ""
            match = re.fullmatch(
                r"format=1\nset=([0-9a-f]{64})\n((?:[a-zA-Z0-9_.-]+=[0-9a-f]{64}\n)+)",
                text,
            )
            if r.returncode or match is None:
                return False
            body = match.group(2)
            if hashlib.sha256(body.encode("ascii")).hexdigest() != match.group(1):
                return False
            expected = dict(
                line.split("=", 1) for line in body.splitlines() if "=" in line
            )
            if set(expected) != set(_bundle.vendor_for(components)):
                return False
            checks.append(
                f'[ -f {VENDOR_STAMP_NAME} ] && '
                f'[ "$(sha256sum {VENDOR_STAMP_NAME} | cut -d " " -f1)" '
                f'= "$(sha256sum {backup}/target.analog.stamp | cut -d " " -f1)" ] || exit 1;'
            )
        else:
            checks.append(f"[ ! -e {VENDOR_STAMP_NAME} ] || exit 1;")
        for source, destination in _bundle.VENDOR_FILES.items():
            if source in expected:
                checks.append(
                    f'[ -f {destination} ] && '
                    f'[ "$(sha256sum {destination} | cut -d " " -f1)" = '
                    f'{expected[source]} ] || exit 1;'
                )
            else:
                checks.append(f"[ ! -e {destination} ] || exit 1;")
        checks.append("echo VENDOR_MATCH")
        r = self.dev.shell(" ".join(checks))
        return r.returncode == 0 and "VENDOR_MATCH" in (r.stdout or "")

    def _recover_uninstall_backup(
        self, name: str | None = None, *, phase: str | None = None
    ) -> tuple[bool, str]:
        """Recover an uninstall after its /vendor transaction is resolved.

        The data backup is deliberately left until the host has finished, or
        rolled back, the /vendor half.  Restoring it first can turn a verified
        removal back into a half-uninstalled pair.
        """
        backup = self._uninstall_backup_dir()
        if backup is None:
            return True, ""
        pending_name = self.dev.shell(f"cat '{backup}/name' 2>/dev/null").stdout.strip() or name
        if pending_name not in ("analog", "digital"):
            # A cut while building .uninstall_new happens before the component
            # folder is moved.  There is nothing to restore in that case.
            has_component = self.dev.shell(f"[ -d '{backup}/component' ] && echo PRESENT")
            if backup == _bundle.UNINSTALL_STAGE_DIR and "PRESENT" not in (has_component.stdout or ""):
                self.dev.shell(f"rm -rf '{backup}'")
                return True, "Discarded an unfinished uninstall before any file changed."
            return False, "An earlier uninstall is unfinished and its component record is unreadable."
        plan = self._uninstall_plan(backup)
        if plan is None:
            return False, "An earlier uninstall is unfinished and its final component record is unreadable."
        if phase is None:
            try:
                phase = self._pending_menu_transaction()
            except Exception as exc:
                return False, str(exc)
        final = _bundle.normalize_components(
            tuple(name for name in plan["remaining"].split(",") if name)
        )
        committed = phase == "finish" or (
            phase is None and self._vendor_components_match(final, backup)
        )
        if committed:
            ok, msg = self._apply_uninstall_target(final, backup)
            if not ok:
                # /vendor has passed its commit point. Keep the backup and
                # retry metadata instead of restoring the removed component.
                return False, msg
            self.dev.shell(
                f"rm -rf '{backup}'"
                + (
                    f" {DEVICE_COMMON_HOME} {_bundle.BOOT_HOOK}"
                    if not final else ""
                )
            )
            self.dev.shell(self._runtime_cleanup(pending_name))
            return True, f"Finished removing {pending_name}."
        self.on_log(f"Restoring {pending_name} from an unfinished uninstall...")
        if not self._restore_uninstall_backup(pending_name, backup):
            return False, "Could not restore the feature from an unfinished uninstall."
        return True, f"Restored {pending_name} from an unfinished uninstall."

    def _remove_common_metadata(self) -> tuple[bool, str]:
        r = self.dev.shell(
            f"rm -rf {DEVICE_COMMON_HOME} {_bundle.BOOT_HOOK} "
            f"{_bundle.DIGITAL_RUN_DIR} /data/local/tmp/odji/openipc* "
            "/data/local/tmp/odji/n3_menu_supervisor.sh "
            "/data/local/tmp/odji/mod_n3_menu.so"
        )
        if r.returncode:
            return False, f"Common metadata could not be removed: {(r.stderr or r.stdout).strip()}"
        return True, ""

    @staticmethod
    def _runtime_cleanup(name: str) -> str:
        if name == "digital":
            return "rm -rf /data/local/tmp/odji/digital /data/local/tmp/odji/openipc*"
        return (
            "rm -rf /data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
            "/data/local/tmp/odji/s2_* /data/local/tmp/odji/n3_analog_disp "
            "/data/local/tmp/odji/analog.* /data/local/tmp/odji/sdr-shm.bin"
        )

    def uninstall_component(self, component: str) -> tuple[bool, str]:
        """Remove one feature without touching the other feature or the common menu."""
        enabled = _bundle.normalize_components(component)
        if len(enabled) != 1:
            return False, "Choose one component to uninstall."
        name = enabled[0]
        label = "Digital" if name == "digital" else "Analog"
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        if not self.is_idle():
            return False, "Leave OpenIPC and stop Analog before uninstalling."
        ok, msg = self.undo_unfinished_install()
        if not ok:
            return False, msg
        found = self.inspect()
        if name not in found.components:
            return True, f"{label} is already not installed."
        home = _bundle.DEVICE_COMPONENT_HOME[name]
        if not self.dev.shell(f"[ -d '{home}' ] && echo OK").stdout.strip().endswith("OK"):
            return False, f"{label} is in the old combined layout. Run Update first."
        remaining = tuple(c for c in ("analog", "digital") if c in found.components and c != name)
        backup = _bundle.UNINSTALL_PREV_DIR
        target_info, target_stamp = self._uninstall_target_metadata(remaining)
        ok, msg = self._stage_uninstall_target(
            remaining, backup, target_info, target_stamp
        )
        if not ok:
            return False, msg
        marker = self._uninstall_marker(remaining, name)
        backup_script = (
            f"set -e; mkdir -p '{backup}/common'; "
            f"cat > '{backup}/name' << 'ODJI_NAME'\n{name}\nODJI_NAME\n"
            f"cat > '{backup}/remaining' << 'ODJI_REMAINING'\n{marker}ODJI_REMAINING\n"
            f"mv '{home}' '{backup}/component'; "
            f"for f in {_bundle.INFO_NAME} {_bundle.STAMP_NAME}; do "
            f"  if [ -f '{DEVICE_COMMON_HOME}/$f' ]; then cp -p '{DEVICE_COMMON_HOME}/$f' '{backup}/common/$f'; "
            f"  else : > '{backup}/absent_$f'; fi; "
            f"done; sync"
        )
        r = self.dev.shell(backup_script, timeout=20.0)
        if r.returncode:
            return False, f"Could not stage the uninstall: {(r.stderr or r.stdout).strip()}"
        r = self.dev.shell(
            "set -e; "
            f"mv -f '{backup}' '{_bundle.UNINSTALL_STAGE_DIR}'; sync"
        )
        if r.returncode:
            self._restore_uninstall_backup(name, backup)
            return False, "Could not record the uninstall state; the feature was restored."
        backup = _bundle.UNINSTALL_STAGE_DIR
        try:
            ok, msg = self._change_menu_for(
                True,
                remaining or ("analog", "digital"),
                active=remaining,
                added=(),
                removed=(name,),
                stamp_text=target_stamp.decode("ascii") if target_stamp else None,
            )
        except Exception as exc:
            ok, msg = False, str(exc) or type(exc).__name__
        if not ok:
            try:
                phase = self._pending_menu_transaction()
            except Exception as exc:
                return False, f"{msg} Could not inspect the menu transaction: {exc}"
            if phase == "finish":
                # /vendor was verified and committed before cleanup failed.
                # Finish the cleanup instead of putting /data back under it.
                committed, commit_msg = self._recover_uninstall_backup(
                    name, phase="finish"
                )
                return committed, commit_msg or msg
            else:
                restored = self._restore_uninstall_backup(name, backup)
                return False, msg if restored else f"{msg} Could not restore the previous files."
        committed, commit_msg = self._recover_uninstall_backup(name, phase="finish")
        if not committed:
            return False, commit_msg
        if not remaining:
            persist_ok, persist_msg = self.dev.uninstall_persistent_root()
            if not persist_ok:
                self.on_log(
                    f"{label} was uninstalled, but Persistent Root cleanup was not finished: {persist_msg}"
                )
                return (
                    True,
                    f"{label} uninstalled, but Persistent Root cleanup was not finished. "
                    "Use Uninstall everything to finish cleaning it up.",
                )
        self.on_log(f"{label} uninstalled.")
        return True, f"{label} uninstalled."

    def swap_bundle(
        self,
        *,
        components: str | tuple[str, ...] | list[str] | None = None,
        active_components: str | tuple[str, ...] | list[str] | None = None,
        enable_boot_sync: bool = True,
    ) -> tuple[bool, str]:
        """Switch to the staged files. undo_bundle() goes back until finish_swap()."""
        enabled = _bundle.normalize_components(components)
        ok, msg = _bundle.swap_bundle(
            self.dev, components=enabled, active_components=active_components
        )
        if not ok:
            return False, msg
        active = enabled if active_components is None else _bundle.normalize_components(active_components)
        if enable_boot_sync:
            r = self.dev.shell(
                f"cat > {_bundle.BOOT_HOOK} << 'EOF'\n{_bundle.BOOT_HOOK_TEXT}EOF\nchmod 755 {_bundle.BOOT_HOOK}"
            )
            if r.returncode:
                _ok, why = self.undo_bundle()
                return False, f"Could not write the boot hook: {(r.stderr or r.stdout).strip()} {why}".strip()
        self._sync_runtime_copies(active)
        return True, msg

    def _sync_runtime_copies(
        self, components: str | tuple[str, ...] | list[str] | None = None
    ) -> None:
        enabled = _bundle.normalize_components(components)
        if "analog" not in enabled:
            return
        self.dev.shell("mkdir -p /data/local/tmp/odji")
        self.dev.shell(
            f"[ -f {DEVICE_ANALOG_HOME}/s2_sdr_daemon ] || exit 0; "
            f"cp {DEVICE_ANALOG_HOME}/die_probe /data/local/tmp/die_probe; "
            f"cp {DEVICE_ANALOG_HOME}/s2_usb3_ctl /data/local/tmp/s2_usb3_ctl; "
            f"for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do "
            f"cp {DEVICE_ANALOG_HOME}/$f /data/local/tmp/odji/$f; done; "
            f"chmod 755 /data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl /data/local/tmp/odji/*; "
            # A new bundle gets a new try with n3_lk_load (s2_rf_switch.sh).
            "rm -f /data/local/tmp/odji/native_loader.failed"
        )

    def undo_bundle(self) -> tuple[bool, str]:
        """Put the previous /data files and boot hook back."""
        return _bundle.undo_swap(self.dev)

    def inspect(self) -> Installed:
        """Compare the installed files with this app's. Raises if the goggles can't be read."""
        r = self.dev.shell(_bundle.probe_script(tuple(MENU_FILES.values()), VENDOR_STAMP_NAME), timeout=20.0)
        if r.returncode or "PROBED=1" not in (r.stdout or ""):
            raise RuntimeError(f"Could not read the installed files: {(r.stderr or r.stdout or '').strip()}")
        return _bundle.classify(r.stdout, MENU_FILES, VENDOR_STAMP_NAME)

    def undo_unfinished_install(self) -> tuple[bool, str]:
        """Undo an install that was cut off, or tidy up one that only missed its last step."""
        probe = self.dev.shell(
            "{ [ -e " + _bundle.PREV_DIR + " ] || "
            f"[ -e {_bundle.UNINSTALL_STAGE_DIR} ] || [ -e {_bundle.UNINSTALL_PREV_DIR} ]; }} "
            "&& echo STATE=1; "
            f"[ -e {MENU_VERIFIED_MARK} ] && echo STATE=1; "
            "cd /vendor 2>/dev/null || exit 0; "
            'for f in .odji_prev_* .odji_absent_* .odji_stage_* '
            + _bundle.VENDOR_PLAN_NAME
            + '; do [ ! -e "$f" ] || { echo STATE=1; break; }; done; true'
        )
        if probe.returncode:
            return False, f"Could not look for an unfinished operation: {(probe.stderr or probe.stdout or '').strip()}"
        if "STATE=1" not in (probe.stdout or ""):
            return True, ""

        phase = self._pending_menu_transaction()
        if phase is not None:
            # /vendor first: both halves have to end up with the same version.
            ok, msg = self.menu_preflight(check_backup=False)
            if ok:
                ok, msg = self._recover_menu_transaction()
            if not ok:
                return False, msg
        ok, msg = self._recover_uninstall_backup(phase=phase)
        if not ok:
            return False, msg or "Could not recover an unfinished uninstall."
        pending_after = self.inspect()
        cut = any(pending_after.pending_for(component) for component in pending_after.components)
        if not cut:
            return True, ""
        if phase != "rollback" and pending_after.data == "same" and pending_after.menu in ("same", "none"):
            _bundle.finish_swap(self.dev)
            return True, "Finished an earlier install."
        self.on_log("An earlier install was cut off; putting the previous files back first...")
        return self.undo_bundle()

    def _stop_glasses_clean(self) -> None:
        """Stop dji_glasses cleanly: setprop 0 FIRST, then graceful SIGTERM, escalate to SIGKILL only if needed."""
        import time

        self.dev.shell(
            "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null; "
            "rm -f /data/local/tmp/odji/menu_supervisor.pid /data/local/tmp/odji/menu_helper.pid "
            "/data/local/tmp/odji/glasses_stop /data/local/tmp/odji/glasses_start; true"
        )
        self.dev.shell("setprop dji.glasses_service 0")
        for _ in range(25):
            prop = self.dev.shell("getprop init.svc.dji_glasses").stdout.strip()
            sockets = self.dev.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip()
            if prop == "stopped" and sockets == "0":
                return
            time.sleep(0.2)
        # su cannot see dji_services/start_dji_system processes (hidepid=2).
        # Old helpers and supervisors also retire once their pid file is gone.
        # Only use the USB helper when the stock process actually outlived
        # init's clean stop; restarting ADB here can drop the session during a
        # /vendor transaction.
        self.dev.run_in_dji_services(
            "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null; "
            "pkill -x dji_glasses 2>/dev/null; killall dji_glasses 2>/dev/null"
        )
        for _ in range(15):
            if self.dev.shell("grep -c 0x1c00 /proc/net/unix 2>/dev/null").stdout.strip() == "0":
                return
            time.sleep(0.2)
        self.dev.run_in_dji_services("pkill -9 -x dji_glasses 2>/dev/null; killall -9 dji_glasses 2>/dev/null")
        time.sleep(0.5)

    def _vendor_is_ro(self) -> bool:
        out = self.dev.shell("grep ' /vendor ' /proc/mounts 2>/dev/null").stdout
        return any(" ro," in line or "(ro," in line or " ro " in line for line in out.splitlines())

    def _open_vendor_window(self) -> tuple[bool, str]:
        """Start the device-side guard that owns the /vendor rw window and wait until rw."""
        ok, msg = self.dev.ensure_scratch()
        if not ok:
            return False, msg
        stage = self.dev.shell(
            f"cat > {VENDOR_GUARD_SCRIPT} << 'EOF'\n{_VENDOR_GUARD}EOF\nchmod 700 {VENDOR_GUARD_SCRIPT}"
        )
        if stage.returncode:
            return False, "Failed staging the /vendor guard."
        log = "/data/local/tmp/odji/vendor_txn.log"
        r = self.dev.shell(
            f"rm -f {log}; "
            f"nohup /system/bin/sh {VENDOR_GUARD_SCRIPT} {VENDOR_RW_MAX_SEC} </dev/null >{log} 2>&1 & "
            "i=0; while [ $i -lt 50 ]; do "
            f"[ -e {VENDOR_TXN_LOCK}/ready ] && {{ echo VENDOR_RW_READY; exit 0; }}; "
            f"grep -q -e BUSY -e FAIL {log} 2>/dev/null && {{ cat {log}; exit 1; }}; "
            "usleep 100000 2>/dev/null || sleep 1; i=$((i + 1)); done; echo TIMEOUT; exit 1",
            timeout=20.0,
        )
        if r.returncode == 0 and "VENDOR_RW_READY" in (r.stdout or ""):
            return True, ""
        why = (r.stdout or r.stderr or "").strip()
        if "BUSY" in why:
            return False, "Another /vendor transaction is still active on the goggles."
        return False, f"Failed remounting /vendor read-write ({why or 'no answer'})."

    def _close_vendor_window(self) -> bool:
        """Tell the device guard to remount ro, then verify; fall back to a direct remount."""
        try:
            self.dev.shell(
                f"[ -d {VENDOR_TXN_LOCK} ] && : > {VENDOR_TXN_LOCK}/done; "
                f"i=0; while [ -d {VENDOR_TXN_LOCK} ] && [ $i -lt 40 ]; do usleep 100000 2>/dev/null || sleep 1; "
                "i=$((i + 1)); done; true",
                timeout=15.0,
            )
        except Exception:
            pass
        for _ in range(3):
            try:
                if self._vendor_is_ro():
                    return True
                self.dev.shell("mount -o remount,ro /vendor")
            except Exception:
                continue
        try:
            return self._vendor_is_ro()
        except Exception:
            return False

    def _menu_phase(self, phase: str) -> tuple[bool, str]:
        if phase not in ("apply", "finish", "rollback") or not self._vendor_is_ro():
            return False, "Unsafe transaction phase or /vendor not read-only."
        ok, detail = False, ""
        try:
            opened, detail = self._open_vendor_window()
            if opened:
                rc, error = self.dev.run_in_dji_services(f"/system/bin/sh {MENU_COMMIT_SCRIPT} {phase}")
                ok = rc == 0
                if not ok:
                    detail = f"Transactional /vendor menu commit failed ({phase}, rc={rc}): {error}"
        except Exception as exc:
            detail = f"Menu {phase} interrupted: {exc}"
        finally:
            if not self._close_vendor_window():
                ok = False
                detail += " Could not verify /vendor read-only."
        return ok, detail

    def _pending_menu_transaction(self) -> str | None:
        """Return "finish", "rollback" or None for leftovers of an interrupted /vendor transaction."""
        r = self.dev.shell(
            "cd /vendor || exit 1; for f in .odji_prev_* .odji_absent_* .odji_stage_* "
            + _bundle.VENDOR_PLAN_NAME
            + "; do "
            '[ -e "$f" ] && { echo TXN_PENDING; break; }; done; '
            f"[ -e {MENU_VERIFIED_MARK} ] && echo TXN_VERIFIED; true"
        )
        if r.returncode:
            raise RuntimeError("Could not inspect /vendor for an interrupted menu transaction.")
        out = r.stdout or ""
        if "TXN_PENDING" not in out:
            if "TXN_VERIFIED" in out:
                self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
            return None
        return "finish" if "TXN_VERIFIED" in out else "rollback"

    def _stage_commit_script(
        self,
        remove: bool,
        components: str | tuple[str, ...] | list[str] | None = None,
        *,
        active_components: str | tuple[str, ...] | list[str] | None = None,
        added_components: str | tuple[str, ...] | list[str] | None = None,
        removed_components: str | tuple[str, ...] | list[str] | None = None,
        stamp_text: str | None = None,
    ) -> bool:
        stage = self.dev.shell(
            f"cat > {MENU_COMMIT_SCRIPT} << 'EOF'\n"
            + _menu_transaction(
                remove,
                components,
                active_components=active_components,
                added_components=added_components,
                removed_components=removed_components,
                stamp_text=stamp_text,
            )
            +
            f"EOF\nchmod 700 {MENU_COMMIT_SCRIPT}"
        )
        return stage.returncode == 0

    def _recover_menu_transaction(self) -> tuple[bool, str]:
        """Finish a verified, or roll back an unverified, interrupted /vendor menu transaction.

        Without this, leftover .odji_prev_* backups make the apply precheck refuse
        every later install and removal. The commit script is regenerated: its
        finish and rollback phases do not depend on the bundle.
        """
        phase = self._pending_menu_transaction()
        if phase is None:
            return True, ""
        self.on_log(f"Found an interrupted /vendor menu transaction; running {phase}...")
        plan = self.dev.shell(f"sed 's/^/P /' /vendor/{_bundle.VENDOR_PLAN_NAME} 2>/dev/null")
        plan_text = plan.stdout or ""
        plan_values = dict(
            line[2:].split("=", 1)
            for line in plan_text.splitlines()
            if line.startswith("P ") and "=" in line
        )
        if plan_values:
            active = _bundle.normalize_components(
                tuple(name for name in plan_values.get("active", "").split(",") if name)
            )
            added = _bundle.normalize_components(
                tuple(name for name in plan_values.get("added", "").split(",") if name)
            )
            removed = _bundle.normalize_components(
                tuple(name for name in plan_values.get("removed", "").split(",") if name)
            )
            staged = self._stage_commit_script(
                remove=bool(removed),
                components=active,
                active_components=active,
                added_components=added,
                removed_components=removed,
            )
        else:
            # A transaction from before component plans existed always carried
            # every menu file together.
            staged = self._stage_commit_script(
                remove=True, components=("analog", "digital")
            )
        if not staged:
            return False, "Failed staging the menu recovery script."
        if phase == "rollback":
            # The old files come back under their live names; keep no UI mapped to them.
            self._stop_glasses_clean()
        ok, detail = self._menu_phase(phase)
        if ok:
            self.dev.shell(f"rm -f {MENU_VERIFIED_MARK} {MENU_COMMIT_SCRIPT}")
        if phase == "rollback":
            self.dev.restore_stock_ui()
        if not ok:
            return False, f"Interrupted menu transaction could not be {phase}ed. {detail}".strip()
        return True, f"Interrupted menu transaction {phase}ed."

    def recover_menu_transaction(self) -> tuple[bool, str]:
        ok, msg = self._ensure_adb()
        if not ok:
            return False, msg
        if not self._vendor_is_ro():
            return False, "/vendor is not mounted read-only."
        try:
            ok, msg = self._recover_menu_transaction()
        except Exception as exc:
            return False, str(exc)
        return ok, msg or "No interrupted menu transaction found."

    def menu_preflight(self, remove: bool = False, *, check_backup: bool = True) -> tuple[bool, str]:
        """Everything that must be true before a menu install or removal. Changes nothing."""
        compat = check_device_compatibility(self.dev, allow_unknown_firmware=False)
        if not compat.ok:
            return False, compat.reason
        from .mod_manager import verify_vendor_backups

        # Removal stays available without backups; it is the recovery path.
        backups_ok, backup_detail = (True, "") if remove or not check_backup else verify_vendor_backups(self.cfg.backup_dir)
        if not backups_ok:
            return False, f"Verified vendor backups are required before a /vendor write: {backup_detail}"
        st = self.dev.query_status()
        if st.battery_percent is None or st.battery_percent < 40:
            return False, "Menu changes require a verified charge of at least 40%."
        if not self._vendor_is_ro():
            return False, "/vendor is not mounted read-only."
        if not self.is_idle():
            return False, "Stop Analog and recording before changing the menu."
        return True, ""

    def is_idle(self) -> bool:
        """True when no Analog session or recording runs, wherever it was started."""
        idle = self.dev.shell(MENU_IDLE_CHECK)
        return not idle.returncode and idle.stdout.strip() == "IDLE"

    def _change_menu(
        self,
        remove: bool,
        components: str | tuple[str, ...] | list[str] | None = None,
        *,
        active_components: str | tuple[str, ...] | list[str] | None = None,
        added_components: str | tuple[str, ...] | list[str] | None = None,
        removed_components: str | tuple[str, ...] | list[str] | None = None,
        stamp_text: str | None = None,
    ) -> tuple[bool, str]:
        plan = self._menu_plan
        selected = _bundle.normalize_components(components)
        if plan is not None and plan[0] == remove:
            active_components = plan[2]
            added_components = plan[3]
            removed_components = plan[4]
            if stamp_text is None:
                stamp_text = plan[5]
        active = (
            _bundle.normalize_components(active_components)
            if active_components is not None
            else (() if remove else selected)
        )
        ok, msg = self.menu_preflight(remove)
        if not ok:
            return False, msg
        try:
            recovered, recover_msg = self._recover_menu_transaction()
        except Exception as exc:
            recovered, recover_msg = False, str(exc)
        if not recovered:
            return False, recover_msg
        if not self._stage_commit_script(
            remove,
            selected,
            active_components=active,
            added_components=added_components,
            removed_components=removed_components,
            stamp_text=stamp_text,
        ):
            return False, "Failed staging menu transaction."
        self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
        applied = verified = success = False
        error = ""
        try:
            self._stop_glasses_clean()
            map_ok, mapped, err = self.dev.find_mapped_pids(DEVICE_MENU_SO)
            if not map_ok or mapped:
                raise RuntimeError(f"Could not confirm menu is unmapped: {mapped} {err}")
            applied, detail = self._menu_phase("apply")
            if not applied:
                # A lost transport acknowledgement can follow successful renames.
                # Leftovers are rolled back automatically by the next menu change.
                pending = self.dev.shell(
                    "for f in /vendor/.odji_prev_* /vendor/.odji_absent_*; do "
                    '[ ! -e "$f" ] || exit 1; done; echo CLEAR'
                )
                if pending.returncode or pending.stdout.strip() != "CLEAR":
                    detail += " Rollback incomplete; it will be retried before the next menu change."
                raise RuntimeError(detail)
            if remove:
                removed = (
                    _bundle.normalize_components(removed_components)
                    if removed_components is not None
                    else (selected if active_components is None else selected)
                )
                gone = [
                    dst
                    for name in removed
                    for dst in _bundle.VENDOR_BY_COMPONENT[name].values()
                ]
                if not active:
                    gone.extend(
                        dst
                        for group in (_bundle.VENDOR_BY_COMPONENT["common"],)
                        for dst in group.values()
                    )
                paths = " ".join(f"/vendor/{n}" for n in gone if n)
                check = self.dev.shell(f'for f in {paths}; do [ ! -e "$f" ] || exit 1; done; echo GONE')
                if check.returncode or check.stdout.strip() != "GONE":
                    raise RuntimeError("Menu removal verification failed.")
                stamp_check = self.dev.shell(
                    f'if [ -e /vendor/{VENDOR_STAMP_NAME} ]; then '
                    f'sha256sum /vendor/{VENDOR_STAMP_NAME}; else echo GONE; fi'
                )
                stamp_got = (stamp_check.stdout or "").split()[:1]
                if stamp_got == ["GONE"]:
                    stamp_got = []
                if active:
                    expected_stamp = stamp_text or self._planned_common_stamp(
                        active, bump=tuple(removed) if removed else ()
                    )
                    stamp_want = hashlib.sha256(
                        (
                            expected_stamp
                            if expected_stamp.endswith("\n")
                            else expected_stamp + "\n"
                        ).encode("ascii")
                    ).hexdigest()
                    if stamp_got != [stamp_want]:
                        raise RuntimeError("Remaining menu stamp verification failed.")
                elif stamp_got:
                    raise RuntimeError("Menu stamp was not removed.")
                if not active:
                    ok, msg = self.dev.restore_stock_ui()
                    if not ok:
                        raise RuntimeError(msg)
            else:
                added = (
                    _bundle.normalize_components(added_components)
                    if added_components is not None
                    else active
                )
                vendor = _bundle.vendor_for(added)
                vendor_targets = (*vendor.values(), VENDOR_STAMP_NAME)
                paths = " ".join(f"/vendor/{n}" for n in vendor_targets)
                check = self.dev.shell(f"sha256sum {paths}")
                expected = [
                    [hashlib.sha256((bundled_analog_dir() / src).read_bytes()).hexdigest(), f"/vendor/{dst}"]
                    for src, dst in vendor.items()
                ]
                expected.append([
                    hashlib.sha256(
                        (
                            (
                                stamp_text
                                or self._planned_common_stamp(
                                    active, bump=tuple(added)
                                )
                            )
                            .removesuffix("\n")
                            + "\n"
                        ).encode("ascii")
                    ).hexdigest(),
                    f"/vendor/{VENDOR_STAMP_NAME}",
                ])
                if check.returncode or [line.split() for line in check.stdout.splitlines()] != expected:
                    raise RuntimeError("Menu SHA-256 verification failed.")
                self._start_single_menu_ui()
            # From here the new state is the one to keep: a failed cleanup is
            # finished (never rolled back) by the next menu change or Recover.
            if self.dev.shell(f": > {MENU_VERIFIED_MARK}").returncode:
                raise RuntimeError("Could not record the verified menu state.")
            verified = True
            ok, detail = self._menu_phase("finish")
            if not ok:
                error = (
                    "Menu change verified and active, but backup cleanup failed; it will be "
                    f"finished automatically before the next menu change. {detail}"
                ).strip()
            else:
                self.dev.shell(f"rm -f {MENU_VERIFIED_MARK}")
                success = True
        except Exception as exc:
            error = str(exc) or "Menu change failed."
            if applied and not verified:
                self._stop_glasses_clean()
                rolled, detail = self._menu_phase("rollback")
                if not rolled:
                    error += f" Rollback incomplete; it will be retried before the next menu change. {detail}"
        finally:
            if not verified:
                self.dev.restore_stock_ui()
            self.dev.shell(f"rm -f {MENU_COMMIT_SCRIPT} /data/dji/.n3_menu_stage")
        if error or not success:
            return False, error or "Menu change failed."
        if remove and not active:
            return True, "Removed Analog menu and restored stock UI."
        if remove:
            whose = " + ".join(name.title() for name in removed)
            return True, f"Removed {whose} from the /vendor menu; the remaining feature was kept."
        return True, "Native Settings > Analog menu installed."

    def _change_menu_for(
        self,
        remove: bool,
        components: str | tuple[str, ...] | list[str] | None,
        *,
        active: str | tuple[str, ...] | list[str] | None = None,
        added: tuple[str, ...],
        removed: tuple[str, ...],
        stamp_text: str | None = None,
    ) -> tuple[bool, str]:
        """Use a component-specific plan while keeping the two-argument hook for tests."""
        previous = self._menu_plan
        self._menu_plan = (
            remove,
            _bundle.normalize_components(components),
            _bundle.normalize_components(active) if active is not None else (),
            _bundle.normalize_components(added),
            _bundle.normalize_components(removed),
            stamp_text,
        )
        try:
            return self._change_menu(remove, components)
        finally:
            self._menu_plan = previous

    def _menu_ui_counts(self) -> tuple[int, int, int]:
        """Return (0x1c00 sockets, 'N3 guard ready' lines, 'initialized cleanly' lines)."""
        out = self.dev.shell(
            "cd /data/local/tmp/odji && echo $(grep -c 0x1c00 /proc/net/unix) "
            "$(grep -o 'N3 guard ready' n3_menu.log 2>/dev/null | wc -l) "
            "$(grep -o 'initialized cleanly' n3_menu.log 2>/dev/null | wc -l)"
        ).stdout.split()
        try:
            sockets, guards, inits = (int(v) for v in out[:3])
        except ValueError:
            return -1, -1, -1
        return sockets, guards, inits

    def _start_single_menu_ui(self) -> None:
        """Start exactly one dji_glasses with the menu library and prove it.

        A command sent through run_in_dji_services can execute twice: on
        2026-12-13 a direct launch started two dji_glasses within 1 ms, which
        fought over GRAP0. The helper is singleton-locked on the device, and
        dji_glasses is only ever started by it under an O_EXCL launch lock.
        """
        run = "/data/local/tmp/odji"
        self.dev.shell(
            f"cd {run} && rm -f n3_menu.log menu_guard menu_trigger analog-on analog-ack "
            "glasses_start glasses_stop glasses_launch.lock menu_helper.lock"
        )
        rc, err = self.dev.run_in_dji_services(f"/system/bin/sh {DEVICE_MENU_SUPERVISOR} helper >/dev/null 2>&1 &")
        if rc:
            raise RuntimeError(err)
        for _ in range(30):
            if self.dev.shell(f"cat {run}/menu_helper.pid 2>/dev/null").stdout.strip():
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Menu helper did not come online.")
        if self.dev.shell(f"nohup /system/bin/sh {DEVICE_MENU_SUPERVISOR} >/dev/null 2>&1 </dev/null &").returncode:
            raise RuntimeError("Menu supervisor failed to launch.")
        if self.dev.shell(f"echo 1 > {run}/glasses_start").returncode:
            raise RuntimeError("Could not request the menu UI start.")
        counts = (0, 0, 0)
        for _ in range(40):
            time.sleep(0.5)
            counts = self._menu_ui_counts()
            if counts == (1, 1, 1):
                break
        else:
            raise RuntimeError(f"Menu UI did not start exactly once (sockets, guards, inits = {counts}).")
        # A late duplicate would log a second guard line or bind a second socket.
        time.sleep(2.0)
        counts = self._menu_ui_counts()
        if counts != (1, 1, 1):
            raise RuntimeError(f"More than one menu UI instance detected (sockets, guards, inits = {counts}).")

    def install_native_menu(
        self, components: str | tuple[str, ...] | list[str] | None = None
    ) -> tuple[bool, str]:
        """Install the selected features and the goggles menu together, or change neither."""
        enabled = _bundle.normalize_components(components)
        if not enabled:
            return False, "Choose Analog or Digital."
        ok, msg = self.validate_menu_binaries()
        if not ok:
            return False, msg
        ok, msg = verify_analog_bundle()
        if not ok:
            return False, msg
        if ok:
            ok, msg = self._ensure_adb()
        if ok:
            ok, msg = self.menu_preflight()
        if ok:
            ok, msg = self.undo_unfinished_install()
        if ok:
            active = self._active_components(enabled)
        gs_key: bytes | None = None
        if ok and "digital" in enabled:
            try:
                gs_key = self._configured_gs_key()
            except ValueError as exc:
                ok, msg = False, str(exc)
        if ok:
            ok, msg = _bundle.stage_bundle(
                self.dev,
                components=enabled,
                active_components=active,
                gs_key=gs_key,
                installed_hashes=self._vendor_hashes(active),
                installed_versions=self._installed_versions(),
            )
        if ok:
            ok, msg = _bundle.verify_stage(
                    self.dev,
                    components=enabled,
                    active_components=active,
                    gs_key=gs_key,
                    installed_hashes=self._vendor_hashes(active),
                    installed_versions=self._installed_versions(),
            )
        return (
            self.switch_version(components=enabled, active_components=active)
            if ok else (False, msg)
        )

    def validate_menu_binaries(self) -> tuple[bool, str]:
        from .elf_validate import validate_executable, validate_library

        try:
            for asset in MENU_BINARIES:
                path = bundled_analog_dir() / asset
                if asset == "odji_libsodium.so":
                    validate_library(path, require_entry=False)
                elif asset.endswith(".so"):
                    validate_library(path)
                else:
                    validate_executable(path)
        except Exception as exc:
            return False, f"ELF64 validation failed before /vendor write: {exc}"
        return True, ""

    def switch_version(
        self,
        components: str | tuple[str, ...] | list[str] | None = None,
        *,
        active_components: str | tuple[str, ...] | list[str] | None = None,
        installed_hashes: dict[str, str] | None = None,
        installed_versions: dict[str, str] | None = None,
    ) -> tuple[bool, str]:
        """Swap the staged files in and install the menu. Undo both if either fails."""
        enabled = _bundle.normalize_components(components)
        active = enabled if active_components is None else _bundle.normalize_components(active_components)
        ok, msg = self.swap_bundle(
            components=enabled, active_components=active
        )
        if not ok:
            return False, msg
        try:
            # The goggles leave this behind when they switch the Analog page off after quick restarts.
            self.dev.shell("rm -f /data/local/tmp/odji/no_menu", timeout=8.0)
            ok, msg = self._change_menu_for(
                False,
                active,
                active=active,
                added=enabled,
                removed=(),
                stamp_text=self._planned_common_stamp(
                    active,
                    bump=enabled,
                    installed_hashes=installed_hashes,
                ),
            )
        except Exception as exc:
            ok, msg = False, str(exc) or type(exc).__name__
        if ok:
            _bundle.finish_swap(self.dev)
            return True, msg
        later = "The next install sorts this out first."
        try:
            phase = self._pending_menu_transaction()
            if phase == "rollback":
                # The new menu is still in /vendor, unproven. Keep its files in /data until both go back.
                return False, f"{msg} {later}"
            if phase == "finish" or self.inspect().menu == "same":
                # A menu that is verified and active stays, even if its cleanup must be finished later.
                _bundle.finish_swap(self.dev)
                return False, msg
            undone, why = self.undo_bundle()
        except Exception as exc:
            undone, why = False, str(exc)
        return False, msg if undone else f"{msg} {later} {why}".strip()

    def remove_native_menu(self) -> tuple[bool, str]:
        ok, msg = self._ensure_adb()
        return (
            self._change_menu_for(
                True,
                ("analog", "digital"),
                active=(),
                added=(),
                removed=("analog", "digital"),
            )
            if ok else (False, msg)
        )

    def uninstall_bundle(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping Analog & removing installed feature files...")
        stop_ok, stop_msg = self.stop_analog()
        if not stop_ok:
            return False, f"Failed stopping Analog / restoring stock UI before uninstall: {stop_msg}"
        r = self.dev.shell(
            f"rm -rf {DEVICE_ANALOG_HOME} {DEVICE_DIGITAL_HOME} {DEVICE_COMMON_HOME} "
            f"{_bundle.PREV_DIR} {_bundle.STAGE_DIR} /data/dji/on_boot.sh "
            "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
            "/data/local/tmp/odji/s2_* /data/local/tmp/odji/n3_analog_disp /data/local/tmp/odji/openipc* "
            "/data/local/tmp/odji/digital "
            "/data/local/tmp/odji/analog.* /data/local/tmp/odji/sdr-shm.bin"
        )
        if r.returncode != 0:
            return False, f"Failed removing Analog bundle: {(r.stderr or r.stdout).strip()}"
        return True, "Analog bundle removed cleanly. Goggles restored to stock Digital O4."

    def uninstall_everything(self) -> tuple[bool, str]:
        """Auto-detect and cleanly remove ALL OpenN3Display files from the goggles.

        Automatically enables session-only ADB if needed, inspects /vendor, /data/dji,
        /cache/upgrade_test, and /data/local/tmp, removes every installed component in
        safe order, verifies stock UI, and instructs the user to disconnect & reboot.
        """
        if not self._has_adb():
            self.on_log("ADB not active — enabling session-only ADB to inspect and clean goggles...")
            adb_ok, adb_msg = self.dev.enable_adb_session()
            if not adb_ok:
                return False, f"Could not enable session ADB: {adb_msg}"

        self.on_log("Scanning goggles for all installed OpenN3Display components...")
        # pgrep -f also sees the shell that runs this command, so the file names below, such as
        # /vendor/odji_s2_sdr_daemon, must not be in the same command.
        running = self.dev.shell(
            "(pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon|[s]2_rf_switch' >/dev/null 2>&1 "
            "|| /data/dji/analog/s2_usb3_ctl ping >/dev/null 2>&1 "
            "|| /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) && echo RUN=1 || echo RUN=0; "
            "pgrep -f '[n]3_video0_rx' >/dev/null 2>&1 && echo V0=1 || echo V0=0; "
            "{ pgrep -x n3_openipc_rx >/dev/null 2>&1 || pgrep -x odji_n3_openipc >/dev/null 2>&1 || "
            "pgrep -x n3_wifilink_dis >/dev/null 2>&1 || pgrep -x odji_n3_wifilin >/dev/null 2>&1; } "
            "&& echo OPENIPC=1 || echo OPENIPC=0; "
            "[ -e /data/local/tmp/odji/digital/openipc-on ] && echo OPENIPC=1; "
            "pgrep -f '[n]3_menu_supervisor.sh' >/dev/null 2>&1 && echo SUP=1 || echo SUP=0",
            timeout=12.0,
        )
        probe = running if running.returncode else self.dev.shell(
            "[ -e /vendor/mod_n3_menu.so ] && echo MENU=1 || echo MENU=0; "
            "for f in "
            + " ".join(f"/vendor/{n}" for n in MENU_FILES.values() if n != "mod_n3_menu.so")
            + ' /vendor/.odji_stage_* /vendor/.odji_prev_* /vendor/.odji_absent_*; do [ ! -e "$f" ] || echo ODJI_V=1; done; '
            "[ -e /vendor/mod_pc_display_exp.so ] && echo EXP=1 || echo EXP=0; "
            "([ -d /data/dji/analog ] || [ -d /data/dji/digital ] || [ -d /data/dji/common ] "
            "|| [ -f /data/dji/on_boot.sh ] || [ -f /data/dji/.n3_menu_commit.sh ] "
            "|| [ -f /data/dji/.n3_menu_stage ] || [ -f /data/dji/glasses_menu.log ] "
            f"|| [ -e {_bundle.PREV_DIR} ] || [ -e {_bundle.STAGE_DIR} ]) && echo BUNDLE=1 || echo BUNDLE=0; "
            "([ -d /data/local/tmp/odji ] || [ -e /data/local/tmp/die_probe ] || [ -e /data/local/tmp/s2_usb3_ctl ] "
            "|| [ -e /data/local/tmp/run_pcd_exp.sh ] "
            "|| ls /data/local/tmp/sdr-* /data/local/tmp/s2_* /data/local/tmp/n3_* /data/local/tmp/pc-display* >/dev/null 2>&1) "
            "&& echo SCRATCH=1 || echo SCRATCH=0",
            timeout=12.0,
        )
        if probe.returncode != 0:
            err_scan = (probe.stderr or probe.stdout or f"exit code {probe.returncode}").strip()
            return False, f"Failed scanning goggles for installed components: {err_scan}"

        out = (running.stdout or "") + (probe.stdout or "")
        has_run = "RUN=1" in out
        has_v0 = "V0=1" in out
        has_openipc = "OPENIPC=1" in out
        has_sup = "SUP=1" in out
        has_menu = ("MENU=1" in out) or ("ODJI_V=1" in out)
        has_exp = "EXP=1" in out
        has_bundle = "BUNDLE=1" in out
        has_scratch = "SCRATCH=1" in out
        has_persist, persist_detail = self.dev.check_persistent_root()
        if persist_detail.startswith(PERSIST_UNKNOWN):
            return False, (
                "Nothing was removed, because the app couldn't ask the goggles about Persistent Root. "
                f"Check the USB driver on the Device page, then try again. ({persist_detail})"
            )

        removed: list[str] = []
        errors: list[str] = []

        if has_run:
            self.on_log("Active Analog session detected — stopping Analog & restoring Digital O4 before uninstall...")
            ok_s, msg_s = self.stop_analog()
            still_active = self.dev.shell(
                "(pgrep -f '[n]3_analog_disp|[s]2_sdr_daemon' >/dev/null 2>&1 "
                "|| /data/dji/analog/s2_usb3_ctl ping >/dev/null 2>&1 "
                "|| /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) && echo ACTIVE || echo STOPPED",
                timeout=8.0,
            )
            if not ok_s or "ACTIVE" in (still_active.stdout or ""):
                return (
                    False,
                    "Safety abort: could not cleanly stop active Analog session before removing files "
                    f"({msg_s}). Please click 'Stop & Restore O4' first, confirm stock Digital O4 is back, and retry.",
                )
            removed.append("Active Analog session stopped & Digital O4 restored")

        if has_v0:
            self.on_log("Active PC VIDEO0 receiver detected — stopping before uninstall...")
            self.dev.shell("pkill -f '[n]3_video0_rx' 2>/dev/null || true", timeout=8.0)
            ok_v0, msg_v0 = self.dev.restore_stock_ui()
            if not ok_v0:
                return (
                    False,
                    "Safety abort: could not stop active PC VIDEO0 receiver before removing files "
                    f"({msg_v0}). Click 'Restore Stock UI' first, then retry.",
                )
            removed.append("Active PC VIDEO0 receiver stopped")

        if has_openipc:
            self.on_log("Active External OpenIPC session detected — stopping before uninstall...")
            self.dev.shell(
                "mkdir -p /data/local/tmp/odji /data/local/tmp/odji/digital 2>/dev/null; "
                ": > /data/local/tmp/odji/openipc_stop; "
                ": > /data/local/tmp/odji/digital/openipc_stop; "
                "p=$(cat /data/local/tmp/odji/openipc_rx.pid 2>/dev/null); [ -z \"$p\" ] || kill \"$p\" 2>/dev/null; "
                "p=$(cat /data/local/tmp/odji/openipc_wfb.pid 2>/dev/null); [ -z \"$p\" ] || kill \"$p\" 2>/dev/null; "
                "p=$(cat /data/local/tmp/odji/digital/openipc_rx.pid 2>/dev/null); [ -z \"$p\" ] || kill \"$p\" 2>/dev/null; "
                "p=$(cat /data/local/tmp/odji/digital/openipc_wfb.pid 2>/dev/null); [ -z \"$p\" ] || kill \"$p\" 2>/dev/null; true",
                timeout=8.0,
            )
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                chk = self.dev.shell(
                    "{ pgrep -x n3_openipc_rx >/dev/null 2>&1 || pgrep -x odji_n3_openipc >/dev/null 2>&1 || "
                    "pgrep -x n3_wifilink_dis >/dev/null 2>&1 || pgrep -x odji_n3_wifilin >/dev/null 2>&1; } "
                    "&& echo ACTIVE || echo STOPPED",
                    timeout=4.0,
                )
                if "ACTIVE" not in (chk.stdout or ""):
                    break
                time.sleep(0.2)
            else:
                return False, "Safety abort: could not stop the External OpenIPC session before removing files."
            removed.append("Active External OpenIPC session stopped")

        if has_menu:
            self.on_log("Removing native Settings > Analog menu (/vendor/mod_n3_menu.so + /vendor/odji_*)...")
            ok_m, msg_m = self.remove_native_menu()
            if ok_m:
                removed.append("Native Settings > Analog menu (/vendor/mod_n3_menu.so & /vendor/odji_*)")
            else:
                return False, f"Remove Menu: {msg_m}"

        if has_exp:
            self.on_log("Removing legacy /vendor/mod_pc_display_exp.so...")
            self._stop_glasses_clean()
            opened_e, why_e = self._open_vendor_window()
            if not opened_e:
                self._close_vendor_window()
                errors.append(f"Remove legacy OMX mod: {why_e}")
            else:
                rc_e, err_e = 1, "interrupted"
                try:
                    rc_e, err_e = self.dev.run_in_dji_services("rm -f /vendor/mod_pc_display_exp.so && sync")
                finally:
                    self._close_vendor_window()
                still_exp = self.dev.shell("[ -e /vendor/mod_pc_display_exp.so ] && echo EXISTS || echo GONE").stdout
                if rc_e == 0 and "EXISTS" not in still_exp and self._vendor_is_ro():
                    removed.append("Legacy OMX mod (/vendor/mod_pc_display_exp.so)")
                else:
                    errors.append(f"Remove legacy OMX mod: rc={rc_e} {err_e}".strip())

        # Uninstall Persistent Root BEFORE wiping /data/local/tmp/odji (uninstall_persistent_root uses pchk)
        if has_persist:
            self.on_log("Removing Persistent Root (/cache/upgrade_test/)...")
            ok_p, msg_p = self.dev.uninstall_persistent_root()
            if ok_p:
                removed.append("Persistent Root (/cache/upgrade_test/)")
            else:
                errors.append(f"Remove Persistent Root: {msg_p}")

        if has_bundle or has_scratch or has_persist or has_menu or has_exp or has_sup:
            self.on_log("Removing installed feature files, boot hook and scratch files...")
            r_rm = self.dev.shell(
                "pkill -f '[n]3_menu_supervisor.sh' 2>/dev/null || true; "
                "pkill -f '[n]3_video0_rx' 2>/dev/null || true; "
                "pkill -x n3_openipc_rx 2>/dev/null || true; "
                "pkill -x odji_n3_openipc 2>/dev/null || true; "
                "pkill -x n3_wifilink_dis 2>/dev/null || true; "
                "pkill -x odji_n3_wifilin 2>/dev/null || true; "
                f"rm -rf {DEVICE_ANALOG_HOME} {DEVICE_DIGITAL_HOME} {DEVICE_COMMON_HOME} "
                "/data/dji/on_boot.sh /data/dji/glasses_menu.log "
                "/data/dji/.n3_menu_stage /data/dji/.n3_menu_commit.sh "
                f"{MENU_VERIFIED_MARK} {VENDOR_GUARD_SCRIPT} {_bundle.PREV_DIR} {_bundle.STAGE_DIR} "
                "/data/local/tmp/die_probe /data/local/tmp/s2_usb3_ctl "
                "/data/local/tmp/run_pcd_exp.sh /data/local/tmp/pc-display* /data/local/tmp/ui.out "
                "/data/local/tmp/v0.log /data/local/tmp/sdr-* /data/local/tmp/s2_* /data/local/tmp/n3_* || exit 1; "
                "[ ! -L /data/local/tmp/odji ] || exit 1; "
                "[ -d /data/local/tmp/odji ] || exit 0; cd /data/local/tmp/odji || exit 1; "
                'for f in ./* ./.[!.]* ./..?*; do [ "$f" = ./dvr ] || rm -rf "$f" || exit 1; done; '
                "cd .. && { rmdir odji 2>/dev/null || test -d odji/dvr; }",
                timeout=15.0,
            )
            if r_rm.returncode == 0:
                if has_bundle:
                    removed.append("Feature files & boot hook (/data/dji, /data/dji/on_boot.sh)")
                if has_scratch:
                    removed.append("Temporary runtime files (/data/local/tmp/odji)")
            else:
                detail = (r_rm.stderr or r_rm.stdout or f"exit code {r_rm.returncode}").strip()
                errors.append(f"Remove /data files: {detail}")

        restored, restore_msg = self.dev.restore_stock_ui()
        if not restored:
            errors.append(f"Restore stock UI: {restore_msg}")

        if errors:
            summary = "Partial uninstall — some items failed."
            if removed:
                summary += "\n\nRemoved:\n• " + "\n• ".join(removed)
            return False, summary + "\n\nNot finished:\n• " + "\n• ".join(errors)  # the app shows the last line

        if not removed:
            return (
                True,
                "Your goggles are already 100% stock — no OpenN3Display files were found.\n\n"
                "You can safely disconnect USB and reboot your goggles to clear the temporary ADB session.",
            )

        items_txt = "\n".join(f"• {x}" for x in removed)
        self.on_log("Uninstall Everything complete — goggles restored to 100% stock.")
        return (
            True,
            f"Successfully removed all OpenN3Display components:\n\n{items_txt}\n\n"
            "Next step: Disconnect USB and reboot your goggles to complete restoration to 100% stock.",
        )

    def is_installed(self) -> bool:
        if not self._has_adb():
            return False
        r = self.dev.shell(f"[ -x {DEVICE_LAUNCHER} ] && echo YES || echo NO", timeout=5.0)
        return "YES" in r.stdout

    def refresh_bundle(self) -> tuple[bool, str]:
        """Make sure the files for a start from the PC are there and up to date.

        With the goggles' menu installed only a full update may change them, because
        the menu's own copies in /vendor have to match.
        """
        ok, msg = self.dev.ensure_scratch()
        if not ok:
            return False, msg
        try:
            found = self.inspect()
        except RuntimeError as exc:
            return False, str(exc)
        if found.menu == "none":
            if found.state in ("same", "newer"):
                return True, ""
            if found.state != "none":
                self.on_log("Updating the Analog files on the goggles first...")
            return self.install_bundle()
        if found.data in ("none", "damaged"):
            return False, "Analog on the goggles is damaged. Choose Repair first (or run: openn3display analog-update)."
        return True, ""

    def query_analog_status(self, *, persist_armed: bool | None = None) -> dict[str, object]:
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
            "recording": False,
            "dvr_frames": 0,
            "dvr_file": None,
            "freq_mhz": None,
            "rssi_db": None,
        }
        if not self._has_adb():
            return res
        res["adb_ok"] = True
        r = self.dev.shell(
            f"[ -x {DEVICE_LAUNCHER} ] && echo BUNDLE=1 || echo BUNDLE=0; "
            f"[ -f {DEVICE_MENU_SO} ] && echo MENU=1 || echo MENU=0; "
            "(grep -q n3_menu_supervisor /data/dji/on_boot.sh 2>/dev/null && [ ! -f /data/local/tmp/odji/no_menu ]) "
            "&& echo BOOTMENU=1 || echo BOOTMENU=0; "
            f"{ANALOG_LIVE_CHECK} && echo DISP=1 || echo DISP=0; "
            f"({DEVICE_ANALOG_HOME}/s2_usb3_ctl ping >/dev/null 2>&1 || /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1) "
            "&& echo HOOK=1 || echo HOOK=0; "
            "cat /data/local/tmp/odji/avc.status /data/local/tmp/odji/analog.status 2>/dev/null",
            timeout=6.0,
        )
        out = r.stdout or ""
        if persist_armed is None:
            persist_armed, _ = self.dev.check_persistent_root()
        res["bundle_installed"] = "BUNDLE=1" in out
        res["menu_installed"] = "MENU=1" in out
        res["persist_armed"] = bool(persist_armed)
        res["on_boot_menu_ok"] = "BOOTMENU=1" in out
        res["menu_persistent"] = bool(res["menu_installed"] and res["persist_armed"] and res["on_boot_menu_ok"])
        res["analog_running"] = "DISP=1" in out
        # The streaming daemon owns the bulk interface, so a separate
        # ping may fail while the live session is healthy.
        res["sparrow2_hook"] = "HOOK=1" in out or (
            res["analog_running"] and "die=Sparrow2-Analog-RX" in out
        )
        res.update(self._parse_live(out, bool(res["analog_running"])))
        return res

    def read_live(self) -> dict[str, object] | None:
        """What Analog and the DJI screen are doing, in one short command. None without ADB."""
        try:
            r = self.dev.shell(
                f"{ANALOG_LIVE_CHECK} && echo DISP=1; "
                # Not init's service state: it says "stopped" while the UI with the Analog menu runs.
                "[ \"$(grep -c 0x1c00 /proc/net/unix)\" != 0 ] && echo UI=1; "
                "cat /data/local/tmp/odji/avc.status /data/local/tmp/odji/analog.status 2>/dev/null; true",
                timeout=5.0,
            )
        except (OSError, subprocess.SubprocessError):
            return None
        if r.returncode:
            return None
        lines = (r.stdout or "").splitlines()
        running = "DISP=1" in lines
        return {"analog_running": running, "dji_screen": "UI=1" in lines, **self._parse_live(r.stdout or "", running)}

    @staticmethod
    def _parse_live(out: str, running: bool) -> dict[str, object]:
        """Channel, signal and recording from the status files. They outlive a session."""
        res: dict[str, object] = {}
        m_f = re.search(r"freq[=:]\s*(\d{4})", out)
        if m_f:
            res["freq_mhz"] = int(m_f.group(1))
        band = re.search(r"tuned_band=([0-4])\b", out)
        channel = re.search(r"tuned_ch=([1-8])\b", out)
        if running and band and channel:
            res["channel"] = f"{'ABEFR'[int(band[1])]}{channel[1]}"
            if not m_f:
                res["freq_mhz"] = channel_freq_mhz("ABEFR"[int(band[1])], int(channel[1]))
        m_r = re.search(r"(?:rssi|signal_db)[=:]\s*(-?\d+)", out)
        if m_r:
            res["rssi_db"] = int(m_r.group(1))
        m_rec = re.search(r"^recording=([01])\b", out, re.M)
        if m_rec:
            res["recording"] = running and m_rec.group(1) == "1"
        m_df = re.search(r"^dvr_frames=(\d+)\b", out, re.M)
        if m_df:
            res["dvr_frames"] = int(m_df.group(1))
        m_dp = re.search(r"^dvr_file=(/\S+)", out, re.M)
        if m_dp:
            res["dvr_file"] = m_dp.group(1)
        return res

    def start_analog(self, band: str = "R", ch: int = 5) -> tuple[bool, str]:
        band = band.strip().upper()
        freq = channel_freq_mhz(band, ch)
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, compat.reason
        ok, msg = self.refresh_bundle()
        if not ok:
            return False, msg
        self.on_log(f"Starting native 5.8 GHz Analog on {band}{ch} ({freq} MHz). Allow up to 60s for Sparrow2.")
        # A USB reset may lose even the launch acknowledgement. Never dispatch
        # twice, and never accept a previous session's log in that case.
        session = uuid.uuid4().hex
        launch = (
            f"mkdir -p /data/local/tmp/odji || exit 1; : >{START_LOG} || exit 1; "
            f"echo {session} >{START_LOG}.id || exit 1; "
            f"nohup /system/bin/sh {DEVICE_LAUNCHER} start {band} {ch} {freq} 0 "
            f">{START_LOG} 2>&1 </dev/null &"
        )
        probe = (
            f'[ "$(cat {START_LOG}.id)" = {session} ] || exit 1; '
            f"cat {START_LOG}; echo; "
            "if pgrep -x n3_analog_disp >/dev/null 2>&1 && [ -s /data/local/tmp/odji/sdr-shm.bin ]; then echo DISP=1; fi"
        )
        deadline = time.monotonic() + 60.0
        try:
            r = self.dev.shell(launch, timeout=5.0)
            last = r.stderr.strip()
        except subprocess.TimeoutExpired:
            last = "ADB launch acknowledgement timed out"
        while (remaining := deadline - time.monotonic()) > 0:
            time.sleep(min(1.5, remaining))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            try:
                r = self.dev.shell(probe, timeout=min(4.0, remaining))
            except subprocess.TimeoutExpired:
                continue
            if r.returncode:
                last = r.stderr.strip() or last
                continue
            out = r.stdout.strip()
            if re.search(r"\b(?:ERROR|ABORT):", out):
                return False, out
            if "ANALOG_STARTED" in out or ("SETUP OK" in out and "DISP=1" in out.splitlines()):
                msg = f"Live Analog active on {band}{ch} ({freq} MHz)"
                self.on_log(f"{msg}. Press OK for controls or hold Back to exit.")
                return True, msg
            last = out or last
        return False, f"Analog start unconfirmed after 60s. Check {START_LOG}.\n{last[-1000:]}"

    def stop_analog(self) -> tuple[bool, str]:
        adb_ok, adb_msg = self._ensure_adb()
        if not adb_ok:
            return False, adb_msg
        self.on_log("Stopping Analog mode & restoring stock Digital O4 UI...")
        r = self.dev.shell(f"/system/bin/sh {DEVICE_LAUNCHER} stop 2>&1", timeout=150.0)
        if not r.returncode and "ANALOG_RESTARTED" in (r.stdout or ""):
            return False, "Analog was started again on the goggles, so it is still running."
        state = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            "for f in analog-on analog-ack gfsk.saved media_server.saved sys_perf_log.saved avc.request; "
            'do [ ! -e "$f" ] || exit 1; done; '
            "grep -c 0x1c00 /proc/net/unix"
        )
        if not r.returncode and not state.returncode and state.stdout.strip() == "1":
            return True, "Analog stopped and Digital O4 UI restored."
        if state.stdout.strip() == "0":
            self.dev.restore_stock_ui()
        return False, f"Analog recovery could not be verified. {(r.stdout or r.stderr).strip()}"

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
        ok, msg = self.refresh_bundle()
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
        compat = check_device_compatibility(self.dev)
        if not compat.ok:
            return False, [], compat.reason
        ok, msg = self.refresh_bundle()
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

    def set_dvr(self, action: str = "toggle", preset: str = "auto") -> tuple[bool, str]:
        """Start, stop, or toggle on-goggles AVC or MJPEG DVR recording during Analog."""
        act = action.strip().lower()
        if act not in ("start", "stop", "toggle"):
            return False, f"Invalid DVR action {action!r} (expected start, stop, or toggle)"
        if preset not in ("auto", "avi", "mp4", "mp4-osd"):
            return False, f"Invalid DVR preset {preset!r}"
        if not self._has_adb():
            return False, "ADB not connected"
        r = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            f"pgrep -x s2_sdr_daemon >/dev/null 2>&1 || {ANALOG_LIVE_CHECK} || {{ echo NO_DAEMON; exit 0; }}; "
            + (
                "" if act == "stop"
                else "grep -q '^recording=1' avc.status analog.status 2>/dev/null || "
                f"{SD_CARD_CHECK} || {{ echo NO_SD_CARD; exit 0; }}; "
            )
            + f"if grep -q dvr.request {DEVICE_LAUNCHER}; then "
            f"echo '{act} {preset}' > dvr.request.tmp && mv dvr.request.tmp dvr.request || exit 1; "
            "i=0; while [ -e dvr.request ] && [ $i -lt 20 ]; do sleep 0.1; i=$((i+1)); done; "
            "[ ! -e dvr.request ] || { rm -f dvr.request; exit 1; }; "
            f"else echo 'record-{act}' >> analog.cmd || exit 1; fi; "
            "sleep 0.6; i=0; "
            + (
                # The MP4 worker reports only once the encoder is up, about a second in.
                "while ! grep -q '^recording=1' avc.status analog.status 2>/dev/null "
                "&& [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; "
                if act == "start"
                else "while [ ! -f avc.request ] && grep -q '^recording=1' avc.status 2>/dev/null "
                "&& [ $i -lt 25 ]; do sleep 0.1; i=$((i+1)); done; "
            )
            +
            "if [ -f avc.status ]; then cat avc.status; else cat analog.status; fi",
            timeout=9.0,
        )
        if r.returncode:
            return False, "DVR control failed or the renderer did not acknowledge the request."
        out = r.stdout or ""
        if "NO_DAEMON" in out:
            return False, "Analog mode is not running. Start Analog first before recording."
        if "NO_SD_CARD" in out:
            return False, "No SD card in the goggles. Put one in to record."
        rec = re.search(r"^recording=([01])\b", out, re.M)
        fpath = re.search(r"^dvr_file=(/\S+)", out, re.M)
        frames = re.search(r"^dvr_frames=(\d+)\b", out, re.M)
        is_rec = bool(rec and rec.group(1) == "1")
        clip = fpath.group(1) if fpath else ""
        nfr = frames.group(1) if frames else "0"
        if not rec or (act == "start" and not is_rec) or (act == "stop" and is_rec):
            return False, "DVR state not confirmed. Check available storage and the renderer log."
        if is_rec:
            msg = f"DVR recording active ({clip or 'opening clip...'}, frames={nfr})"
        else:
            msg = f"DVR stopped{f' — saved {clip} ({nfr} frames)' if clip else ''}"
        self.on_log(msg)
        return True, msg

    def list_dvr_clips(self) -> tuple[bool, list[dict[str, object]], str]:
        """List finalized clips by modification time across all supported roots."""
        if not self._has_adb():
            return False, [], "ADB not connected"
        result = self.dev.shell(
            "cd /data/local/tmp/odji || exit 1; "
            "active=$(if [ -f avc.status ]; then cat avc.status; else cat analog.status 2>/dev/null; fi); "
            "busy=$(echo \"$active\" | grep -q '^recording=1' && echo \"$active\" | sed -n 's/^dvr_file=//p'); "
            f"for d in {' '.join(DVR_ROOTS)}; do "
            '[ -d "$d" ] || continue; for f in "$d"/*.[aA][vV][iI] "$d"/*.[mM][pP]4 "$d"/*.[mM][oO][vV]; do '
            '[ -f "$f" ] && [ ! -L "$f" ] && [ "$f" != "$busy" ] || continue; '
            'case "$f" in */100MEDIA/DJI_*) '
            '[ "$(dd if="$f" bs=1 skip=44 count=13 2>/dev/null)" = OpenN3Display ] || continue;; esac; '
            "stat -c '%Y %s %n' \"$f\" 2>/dev/null; done; done",
            timeout=15.0,
        )
        if result.returncode:
            return False, [], "Unable to read DVR directories"
        files: dict[str, tuple[int, int]] = {}
        for line in result.stdout.splitlines():
            match = re.fullmatch(r"(?:(\d+) )?(\d+) (/\S+)", line.strip())
            if match and _clip_path(match[3]) and int(match[2]) > 0:
                files[match[3]] = (int(match[1] or 0), int(match[2]))
        clips = [
            {"path": path, "name": Path(path).name, "size_bytes": files[path][1]}
            for path in sorted(files, key=lambda key: files[key][0], reverse=True)
        ]
        return True, clips, f"Found {len(clips)} DVR clip(s)" if clips else "No DVR clips found on goggles"

    def pull_dvr_clip(
        self, remote_path: str | None = None, local_dir: Path | None = None
    ) -> tuple[bool, Path | None, str]:
        """Pull an AVI, MOV or MP4 DVR clip from the goggles to the local PC."""
        if not self._has_adb():
            return False, None, "ADB not connected"
        target = remote_path
        if not target:
            ok, clips, msg = self.list_dvr_clips()
            if not ok:
                return False, None, msg
            if not clips:
                return False, None, "No DVR clips found on goggles to pull."
            target = str(clips[0]["path"])
        if not _clip_path(target):
            return False, None, f"Invalid DVR clip path: {target!r}"
        dest_dir = local_dir or (Path.home() / "Videos" / "OpenN3Display")
        dest_dir.mkdir(parents=True, exist_ok=True)
        dest_file = dest_dir / Path(target).name
        if dest_file.exists():
            dest_file = dest_dir / f"{dest_file.stem}-{uuid.uuid4().hex[:8]}{dest_file.suffix}"
        r = self.dev.adb("pull", target, str(dest_file), timeout=120.0)
        if r.returncode == 0 and dest_file.is_file():
            sz_mb = dest_file.stat().st_size / (1024 * 1024)
            msg = f"Pulled {dest_file.name} ({sz_mb:.2f} MiB) -> {dest_file}"
            self.on_log(msg)
            return True, dest_file, msg
        return False, None, (r.stderr or r.stdout).strip() or f"Failed to pull {target}"
