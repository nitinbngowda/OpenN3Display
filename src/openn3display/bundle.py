# SPDX-License-Identifier: GPL-3.0-or-later
"""Installable features on the goggles: stage, verify, swap, undo and compare.

The common menu bridge and the Analog and Digital feature files live in
separate directories. One transaction can install either feature or both,
without touching the unselected feature's files. Saved user settings in each
feature directory are left alone.
"""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
from pathlib import Path
import re
import tempfile
from typing import Any, Iterable, Literal

from . import __version__
from .paths import bundled_analog_dir
from .update import version_key

Component = Literal["analog", "digital"]

COMMON_FILES = (
    "mod_n3_menu.so",
    "n3_menu_supervisor.sh",
)
ANALOG_ONLY_FILES = (
    "die_probe",
    "s2_usb3_ctl",
    "s2_ap_hook.bin",
    "s2_cp_hook_n3.bin",
    "n3_cp_offsets.conf",
    "s2_sdr_daemon",
    "n3_analog_disp",
    "s2_rf_switch.sh",
    "n3_analog_launcher.sh",
    "n3_lk_load",
)
DIGITAL_ONLY_FILES = (
    "n3_openipc_launcher.sh",
    "n3_openipc_rx",
    "n3_wifilink_display",
    "odji_libsodium.so",
    "openipc_gs.key",
)
COMPONENT_FILES: dict[str, tuple[str, ...]] = {
    "common": COMMON_FILES,
    "analog": ANALOG_ONLY_FILES,
    "digital": DIGITAL_ONLY_FILES,
}
ANALOG_FILES = (*COMMON_FILES, *ANALOG_ONLY_FILES)
DIGITAL_FILES = (*COMMON_FILES, *DIGITAL_ONLY_FILES)
ALL_FILES = (*COMMON_FILES, *ANALOG_ONLY_FILES, *DIGITAL_ONLY_FILES)
BUNDLE_FILES = (*ALL_FILES, "analog.stamp")
# Kept for callers that used the old name when an install had one bundle.
CORE_FILES = ALL_FILES

VENDOR_BY_COMPONENT: dict[str, dict[str, str]] = {
    "common": {"mod_n3_menu.so": "mod_n3_menu.so"},
    "analog": {
        "die_probe": "odji_die_probe",
        "s2_usb3_ctl": "odji_s2_usb3_ctl",
        "s2_sdr_daemon": "odji_s2_sdr_daemon",
        "n3_analog_disp": "odji_n3_analog_disp",
        "n3_lk_load": "odji_n3_lk_load",
    },
    "digital": {
        "n3_openipc_rx": "odji_n3_openipc_rx",
        "n3_wifilink_display": "odji_n3_wifilink_display",
        "odji_libsodium.so": "odji_libsodium.so",
    },
}
VENDOR_FILES = {src: dst for group in VENDOR_BY_COMPONENT.values() for src, dst in group.items()}

# Pushed next to the bundle so n3_lk_load can check the radio hooks before it loads them.
SUMS_NAME = "SHA256SUMS.txt"
INFO_NAME = "install.info"
STAMP_NAME = "analog.stamp"
VENDOR_STAMP_NAME = "odji_analog.stamp"
GS_KEY_NAME = "openipc_gs.key"
GS_KEY_BYTES = 64
INSTALL_FILES: dict[str, tuple[str, ...]] = {
    "common": (*COMMON_FILES, INFO_NAME, STAMP_NAME),
    "analog": (*ANALOG_ONLY_FILES, SUMS_NAME),
    "digital": DIGITAL_ONLY_FILES,
}

DEVICE_ROOT = "/data/dji"
DEVICE_COMMON_HOME = f"{DEVICE_ROOT}/common"
DEVICE_ANALOG_HOME = "/data/dji/analog"
DEVICE_DIGITAL_HOME = "/data/dji/digital"
DEVICE_COMPONENT_HOME = {
    "common": DEVICE_COMMON_HOME,
    "analog": DEVICE_ANALOG_HOME,
    "digital": DEVICE_DIGITAL_HOME,
}
DIGITAL_RUN_DIR = "/data/local/tmp/odji/digital"
STAGE_DIR = "/data/dji/.components_new"
PREV_DIR = "/data/dji/.components_prev"
UNINSTALL_PREV_DIR = "/data/dji/.uninstall_prev"
UNINSTALL_STAGE_DIR = "/data/dji/.uninstall_new"
BOOT_HOOK = "/data/dji/on_boot.sh"
MIN_FREE_KIB = 8 * 1024

# Written to /vendor only after the transaction has passed its prechecks.  It
# lets a later recovery attribute an interrupted transaction to the component
# that was being changed, instead of treating every installed component as
# unfinished.
VENDOR_PLAN_NAME = ".odji_txn_plan"

BUNDLE_NAMES = (*BUNDLE_FILES, SUMS_NAME, INFO_NAME)


def normalize_components(components: str | Iterable[str] | None = None) -> tuple[str, ...]:
    """Return selected feature names in stable order. ``both`` selects both."""
    if components is None:
        return ("analog", "digital")
    if isinstance(components, str):
        values = {"analog", "digital"} if components == "both" else {components}
    else:
        values = set(components)
    bad = values - {"analog", "digital"}
    if bad:
        raise ValueError(f"Unknown component(s): {', '.join(sorted(bad))}")
    return tuple(name for name in ("analog", "digital") if name in values)


def vendor_for(components: str | Iterable[str] | None = None) -> dict[str, str]:
    enabled = normalize_components(components)
    out = dict(VENDOR_BY_COMPONENT["common"])
    for name in enabled:
        out.update(VENDOR_BY_COMPONENT[name])
    return out


def vendor_source_component(source: str) -> str:
    for component in ("common", "analog", "digital"):
        if source in VENDOR_BY_COMPONENT[component]:
            return component
    raise KeyError(source)

# Persistent Root runs this at boot. It restores runtime copies, clears stale pre-reboot
# PID/IPC files, and starts the Settings > Analog supervisor. glasses_bound_at and
# hook_live carry the boot ID, so a stale one is ignored and a valid one (the settle
# time of a UI that is already up) must survive.
# Use `[ -f ... ]` (not `-x`): u:r:start_dji_system:s0 may be denied the SELinux
# execute check on system_data_file, while `/system/bin/sh <script>` only needs read.
BOOT_HOOK_TEXT = (
    "#!/system/bin/sh\n"
    "BOOT_ID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)\n"
    "case \"$BOOT_ID\" in ''|*[!0-9a-f-]*) exit 0 ;; esac\n"
    "mkdir -p /data/local/tmp/odji /data/local/tmp/odji/digital || exit 1\n"
    "mkdir \"/data/local/tmp/odji/boot_${BOOT_ID}.done\" 2>/dev/null || exit 0\n"
    "rm -f /data/local/tmp/odji/menu_supervisor.pid /data/local/tmp/odji/menu_helper.pid "
    "/data/local/tmp/odji/glasses_stop /data/local/tmp/odji/glasses_start "
    "/data/local/tmp/odji/menu_trigger /data/local/tmp/odji/menu_guard "
    "/data/local/tmp/odji/analog-on /data/local/tmp/odji/analog-ack "
    "/data/local/tmp/odji/avc.status /data/local/tmp/odji/avc.request /data/local/tmp/odji/dvr.request\n"
    "rm -f /data/local/tmp/odji/sdr_daemon.pid /data/local/tmp/odji/disp.pid "
    "/data/local/tmp/odji/sdr_daemon.ready "
    "/data/local/tmp/odji/guard_reset /data/local/tmp/odji/guard_handoff "
    "/data/local/tmp/odji/openipc_rx.pid /data/local/tmp/odji/openipc_wfb.pid "
    "/data/local/tmp/odji/openipc_stop /data/local/tmp/odji/openipc-on "
    "/data/local/tmp/odji/openipc.cmd /data/local/tmp/odji/openipc.cmd.tmp "
    "/data/local/tmp/odji/openipc.wfb.status "
    "/data/local/tmp/odji/digital/openipc_rx.pid /data/local/tmp/odji/digital/openipc_wfb.pid "
    "/data/local/tmp/odji/digital/openipc_stop /data/local/tmp/odji/digital/openipc-on "
    "/data/local/tmp/odji/digital/openipc.cmd /data/local/tmp/odji/digital/openipc.cmd.tmp "
    "/data/local/tmp/odji/digital/openipc.wfb.status\n"
    "rm -rf /data/local/tmp/odji/vendor_txn /data/local/tmp/odji/rf-switch.lock "
    "/data/local/tmp/odji/start.lock\n"
    "for f in die_probe s2_usb3_ctl; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/$f && chmod 755 /data/local/tmp/$f; done\n"
    "for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do [ -f /data/dji/analog/$f ] && cp /data/dji/analog/$f /data/local/tmp/odji/$f && chmod 755 /data/local/tmp/odji/$f; done\n"
    "if [ -f /vendor/mod_n3_menu.so ] && [ -f /data/dji/common/n3_menu_supervisor.sh ]; then\n"
    "    nohup /system/bin/sh /data/dji/common/n3_menu_supervisor.sh </dev/null >/dev/null 2>&1 &\n"
    "elif [ -f /vendor/mod_n3_menu.so ] && [ -f /data/dji/analog/n3_menu_supervisor.sh ]; then\n"
    "    nohup /system/bin/sh /data/dji/analog/n3_menu_supervisor.sh </dev/null >/dev/null 2>&1 &\n"
    "fi\n"
)

_UNDO = """undo() {
    trap - EXIT HUP INT TERM
    rc=0
    for component in common analog digital; do
        [ -d ".components_prev/$component" ] || continue
        for previous in ".components_prev/$component"/*; do
            [ -e "$previous" ] || continue
            name=${previous##*/}
            mv -f "$previous" "$component/$name" || rc=1
        done
        for previous in ".components_prev/$component"/.absent_*; do
            [ -e "$previous" ] || continue
            name=${previous##*/}
            rm -f "$component/${name#.absent_}" || rc=1
        done
    done
    if [ -e .components_prev/.boot_hook ]; then
        mv -f .components_prev/.boot_hook on_boot.sh || rc=1
    elif [ -e .components_prev/.absent_boot_hook ]; then
        rm -f on_boot.sh || rc=1
    fi
    rm -rf .components_new
    [ "$rc" != 0 ] || rm -rf .components_prev
    rmdir common analog digital 2>/dev/null
    sync
    return "$rc"
}
"""


def _swap_files(components: tuple[str, ...]) -> dict[str, tuple[str, ...]]:
    files: dict[str, tuple[str, ...]] = {"common": INSTALL_FILES["common"]}
    for component in components:
        files[component] = INSTALL_FILES[component]
    return files


def swap_script(components: str | Iterable[str] | None = None) -> str:
    enabled = normalize_components(components)
    files = _swap_files(enabled)
    dirs = " ".join(files)
    missing = " ".join(
        f".components_new/{component}/{name}"
        for component, names in files.items() for name in names
    )
    body = ["cd /data/dji || exit 1\n", _UNDO]
    body.append("[ ! -e .components_prev ] || { echo UNFINISHED; exit 3; }\n")
    body.append(f"for path in {missing}; do [ -f \"$path\" ] || {{ echo \"MISSING $path\"; exit 1; }}; done\n")
    body.append(f"mkdir -p {dirs} .components_prev || exit 1\n")
    body.append("trap 'undo; exit 1' EXIT HUP INT TERM\n")
    body.append(
        "if [ -f on_boot.sh ]; then cp -p on_boot.sh .components_prev/.boot_hook || exit 1\n"
        "else : > .components_prev/.absent_boot_hook || exit 1; fi\n"
    )
    for component, names in files.items():
        body.append(f"mkdir -p .components_prev/{component} || exit 1\n")
        for name in names:
            body.append(
                f'if [ -e "{component}/{name}" ]; then mv -f "{component}/{name}" '
                f'".components_prev/{component}/{name}" || exit 1; '
                f'else : > ".components_prev/{component}/.absent_{name}" || exit 1; fi\n'
                f'mv -f ".components_new/{component}/{name}" "{component}/{name}" || exit 1\n'
            )
    body.append(
        "sync\n"
        "trap - EXIT HUP INT TERM\n"
        "rm -rf .components_new\n"
        "echo SWAPPED\n"
    )
    return "".join(body)


# The trap undoes a half-done swap when the cable is pulled (SIGHUP) or a rename fails.
SWAP_SCRIPT = swap_script(("analog", "digital"))
UNDO_SCRIPT = (
    "cd /data/dji || exit 1\n"
    + _UNDO
    + "[ -d .components_prev ] || { rm -rf .components_new; echo NOTHING; exit 0; }\n"
    + "undo || exit 1\necho UNDONE\n"
)


def sums(text: str) -> dict[str, str]:
    """Parse `<sha256>  <path>` lines into {file name: hash}."""
    return {
        m[2].rsplit("/", 1)[-1]: m[1].lower()
        for m in re.finditer(r"^([0-9a-fA-F]{64})\s+\*?(\S+)\s*$", text, re.M)
    }


def read_gs_key(path: str | Path) -> bytes:
    """Read an OpenIPC/WFB gs.key. WFB-ng expects 64 raw bytes, never text/base64."""
    p = Path(path)
    try:
        with p.open("rb") as f:
            data = f.read(GS_KEY_BYTES + 1)
    except OSError as exc:
        raise ValueError(f"Could not read GS key {p.name}: {exc.strerror or exc}") from exc
    if len(data) != GS_KEY_BYTES:
        got = f"{len(data)}" if len(data) <= GS_KEY_BYTES else "more than 64"
        raise ValueError(
            f"GS key must be exactly {GS_KEY_BYTES} bytes (got {got}). "
            "Choose the gs.key generated by wfb_keygen."
        )
    return data


def bundled_gs_key() -> bytes:
    return read_gs_key(bundled_analog_dir() / GS_KEY_NAME)


def bundle_hashes(bundle_dir: Path | None = None, gs_key: bytes | None = None) -> dict[str, str]:
    """SHA-256 of every shipped file, read from the files themselves."""
    d = bundle_dir or bundled_analog_dir()
    hashes = {n: hashlib.sha256((d / n).read_bytes()).hexdigest() for n in (*BUNDLE_FILES, SUMS_NAME)}
    if gs_key is not None:
        if len(gs_key) != GS_KEY_BYTES:
            raise ValueError(f"GS key must be exactly {GS_KEY_BYTES} bytes")
        hashes[GS_KEY_NAME] = hashlib.sha256(gs_key).hexdigest()
    return hashes


def component_stamp_text(
    components: str | Iterable[str] | None = None,
    bundle_dir: Path | None = None,
) -> str:
    """The stamp for one selected feature set (common menu + selected features)."""
    d = bundle_dir or bundled_analog_dir()
    vendor = vendor_for(components)
    body = "".join(
        f"{name}={hashlib.sha256((d / name).read_bytes()).hexdigest()}\n"
        for name in sorted(vendor)
    )
    digest = hashlib.sha256(body.encode("ascii")).hexdigest()
    return f"format=1\nset={digest}\n{body}"


def component_stamp_text_from_hashes(
    components: str | Iterable[str] | None,
    hashes: dict[str, str],
    bundle_dir: Path | None = None,
) -> str:
    """Build a stamp from the hashes that should exist in ``/vendor``.

    A stamp can describe a mixed-version device.  The changed component comes
    from the new package while an untouched older component keeps the hashes
    already present in ``/vendor``.  Keeping that information in the stamp lets
    the two components be updated or removed independently.
    """
    enabled = normalize_components(components)
    d = bundle_dir or bundled_analog_dir()
    vendor = vendor_for(enabled)
    body = []
    for source in sorted(vendor):
        digest = hashes.get(source)
        if digest is None:
            digest = hashlib.sha256((d / source).read_bytes()).hexdigest()
        body.append(f"{source}={digest.lower()}\n")
    text = "".join(body)
    digest = hashlib.sha256(text.encode("ascii")).hexdigest()
    return f"format=1\nset={digest}\n{text}"


def planned_stamp_text(
    components: str | Iterable[str] | None,
    changed: str | Iterable[str] | None,
    installed_hashes: dict[str, str] | None = None,
    bundle_dir: Path | None = None,
) -> str:
    """Return the final stamp for an install that changes only ``changed``.

    Common menu files and changed feature files come from this package.
    Untouched feature files keep the hashes currently installed on the device.
    """
    active = normalize_components(components)
    changed_set = set(normalize_components(changed))
    hashes = dict(installed_hashes or {})
    d = bundle_dir or bundled_analog_dir()
    for source in vendor_for(active):
        owner = vendor_source_component(source)
        if owner == "common" or owner in changed_set or source not in hashes:
            hashes[source] = hashlib.sha256((d / source).read_bytes()).hexdigest()
    return component_stamp_text_from_hashes(active, hashes, d)


def install_info_text(
    version: str = __version__,
    *,
    analog: bool = True,
    digital: bool = True,
    analog_version: str | None = None,
    digital_version: str | None = None,
) -> str:
    lines = [f"version={version}", f"analog={int(analog)}", f"digital={int(digital)}"]
    if analog_version is not None:
        lines.append(
            f"analog_version={analog_version if analog and analog_version else ''}"
        )
    if digital_version is not None:
        lines.append(
            f"digital_version={digital_version if digital and digital_version else ''}"
        )
    return "\n".join(lines) + "\n"


def _stage_content(
    components: tuple[str, ...],
    active_components: tuple[str, ...] | None = None,
    *,
    gs_key: bytes | None = None,
    bundle_dir: Path | None = None,
    installed_hashes: dict[str, str] | None = None,
    installed_versions: dict[str, str] | None = None,
) -> dict[str, dict[str, bytes]]:
    """Bytes for the changed components, with metadata for the final active set.

    ``components`` are copied and swapped in this transaction. Any already
    installed component in ``active_components`` only contributes to the common
    install.info and stamp; its files are deliberately absent here so a stage or
    swap can never rewrite it.
    """
    if gs_key is not None and len(gs_key) != GS_KEY_BYTES:
        raise ValueError(f"GS key must be exactly {GS_KEY_BYTES} bytes")
    d = bundle_dir or bundled_analog_dir()
    enabled = normalize_components(components)
    active = enabled if active_components is None else normalize_components(active_components)
    if not set(enabled) <= set(active):
        raise ValueError("Components being changed must also be active after the operation")
    content: dict[str, dict[str, bytes]] = {}
    content["common"] = {name: (d / name).read_bytes() for name in COMMON_FILES}
    content["common"][INFO_NAME] = install_info_text(
        analog="analog" in active,
        digital="digital" in active,
        analog_version=(installed_versions or {}).get("analog", "")
        if "analog" not in enabled else __version__,
        digital_version=(installed_versions or {}).get("digital", "")
        if "digital" not in enabled else __version__,
    ).encode("ascii")
    content["common"][STAMP_NAME] = planned_stamp_text(
        active, enabled, installed_hashes, d
    ).encode("ascii")
    for component in enabled:
        content[component] = {name: (d / name).read_bytes() for name in COMPONENT_FILES[component]}
    if "analog" in enabled:
        content["analog"][SUMS_NAME] = (d / SUMS_NAME).read_bytes()
    if "digital" in enabled and gs_key is not None:
        content["digital"][GS_KEY_NAME] = gs_key
    return content


def stage_bundle(
    dev: Any,
    *,
    components: str | Iterable[str] | None = None,
    active_components: str | Iterable[str] | None = None,
    gs_key: bytes | None = None,
    installed_hashes: dict[str, str] | None = None,
    installed_versions: dict[str, str] | None = None,
) -> tuple[bool, str]:
    """Push the changed feature files to the staging folder.

    Existing components that are not being changed may be listed in
    ``active_components``. They are recorded in metadata but never staged or
    replaced.
    """
    enabled = normalize_components(components)
    if not enabled:
        return False, "Choose Analog or Digital."
    active = enabled if active_components is None else normalize_components(active_components)
    if not set(enabled) <= set(active):
        return False, "The component selection changed while preparing the install."
    if gs_key is not None and len(gs_key) != GS_KEY_BYTES:
        return False, f"GS key must be exactly {GS_KEY_BYTES} bytes"
    r = dev.shell("df -k /data 2>/dev/null | tail -n 1", timeout=8.0)
    cols = (r.stdout or "").split()
    if len(cols) >= 4 and cols[3].isdigit() and int(cols[3]) < MIN_FREE_KIB:
        return False, f"Not enough free space on the goggles ({int(cols[3]) // 1024} MB left, 8 MB needed)."
    ok, msg = dev.ensure_scratch()
    if not ok:
        return False, msg
    directories = " ".join(f"{STAGE_DIR}/{name}" for name in ("common", *enabled))
    r = dev.shell(f"rm -rf {STAGE_DIR} && mkdir -p {directories}")
    if r.returncode:
        return False, f"Could not create {STAGE_DIR}: {(r.stderr or r.stdout).strip()}"
    content = _stage_content(
        enabled,
        active,
        gs_key=gs_key,
        installed_hashes=installed_hashes,
        installed_versions=installed_versions,
    )
    with tempfile.TemporaryDirectory() as tmp:
        for component, files in content.items():
            for name, data in files.items():
                local = Path(tmp) / component / name
                local.parent.mkdir(parents=True, exist_ok=True)
                local.write_bytes(data)
                r = dev.adb("push", str(local), f"{STAGE_DIR}/{component}/{name}", timeout=25.0)
                if r.returncode != 0:
                    return False, f"Copying {component}/{name} failed: {(r.stderr or r.stdout).strip()}"
    exec_files = [
        f"{STAGE_DIR}/common/{name}" for name in COMMON_FILES
    ] + [
        f"{STAGE_DIR}/{component}/{name}"
        for component in enabled for name in COMPONENT_FILES[component]
        if name != GS_KEY_NAME
    ]
    r = dev.shell("chmod 755 " + " ".join(exec_files))
    if r.returncode:
        return False, f"Could not set permissions: {(r.stderr or r.stdout).strip()}"
    r = dev.shell(
        f"chmod 644 {STAGE_DIR}/common/{INFO_NAME} {STAGE_DIR}/common/{STAMP_NAME}"
    )
    if r.returncode:
        return False, f"Could not set permissions: {(r.stderr or r.stdout).strip()}"
    if "digital" in enabled:
        r = dev.shell(f"chmod 600 {STAGE_DIR}/digital/{GS_KEY_NAME}")
        if r.returncode:
            return False, f"Could not secure the GS key: {(r.stderr or r.stdout).strip()}"
    return True, "Selected files copied."


def verify_stage(
    dev: Any,
    *,
    components: str | Iterable[str] | None = None,
    active_components: str | Iterable[str] | None = None,
    gs_key: bytes | None = None,
    installed_hashes: dict[str, str] | None = None,
    installed_versions: dict[str, str] | None = None,
) -> tuple[bool, str]:
    """Compare every changed staged file with the expected bytes."""
    enabled = normalize_components(components)
    active = enabled if active_components is None else normalize_components(active_components)
    if not set(enabled) <= set(active):
        return False, "The component selection changed while checking the install."
    content = _stage_content(
        enabled,
        active,
        gs_key=gs_key,
        installed_hashes=installed_hashes,
        installed_versions=installed_versions,
    )
    commands = []
    for component, files in content.items():
        names = " ".join(files)
        exists = " ".join(f'"{name}"' for name in files)
        commands.append(
            f"(cd {STAGE_DIR}/{component} && for f in {exists}; do [ -f \"$f\" ] || exit 1; done "
            f"&& sha256sum {names} | sed 's/^/{component} /') || exit 1"
        )
    script = f"cd {STAGE_DIR} || exit 1\n" + "\n".join(commands)
    r = dev.shell(script, timeout=20.0)
    if r.returncode:
        return False, f"Staged files are missing: {(r.stderr or r.stdout or '').strip()}"
    got: dict[str, dict[str, str]] = {}
    for component in content:
        prefix = component + " "
        got[component] = sums("\n".join(ln[len(prefix):] for ln in (r.stdout or "").splitlines()
                                         if ln.startswith(prefix)))
    bad: list[str] = []
    for component, files in content.items():
        for name, data in files.items():
            if got.get(component, {}).get(name) != hashlib.sha256(data).hexdigest():
                bad.append(f"{component}/{name}")
    if bad:
        return False, f"These files did not arrive intact: {', '.join(bad)}"
    return True, "Every file matches."


def swap_bundle(
    dev: Any,
    *,
    components: str | Iterable[str] | None = None,
    active_components: str | Iterable[str] | None = None,
) -> tuple[bool, str]:
    """Rename the staged files into place and keep the old ones for undo_swap."""
    enabled = normalize_components(components)
    active = enabled if active_components is None else normalize_components(active_components)
    r = dev.shell(swap_script(enabled), timeout=20.0)
    if r.returncode == 0 and "SWAPPED" in (r.stdout or ""):
        return True, "New files are in place."
    return False, f"Could not switch to the new files: {(r.stdout or r.stderr or '').strip() or 'no answer'}"


def undo_swap(dev: Any) -> tuple[bool, str]:
    """Put the previous files back. Safe to run when there is nothing to undo."""
    r = dev.shell(UNDO_SCRIPT, timeout=20.0)
    out = (r.stdout or "").strip()
    if r.returncode == 0 and ("UNDONE" in out or "NOTHING" in out):
        return True, out
    return False, f"Could not put the previous Analog files back: {out or (r.stderr or '').strip()}"


def finish_swap(dev: Any) -> bool:
    return dev.shell(f"rm -rf {PREV_DIR} {STAGE_DIR}").returncode == 0


def finish_component_swap(dev: Any, component: str) -> bool:
    """Discard backups for one changed feature without affecting the other."""
    name = normalize_components(component)
    if len(name) != 1:
        return False
    return dev.shell(f"rm -rf '{PREV_DIR}/{name[0]}'").returncode == 0


# ------------------------------------------------------------- What is installed

FileState = Literal["none", "same", "older", "damaged"]


@dataclass(frozen=True)
class Installed:
    """What the goggles hold, compared with the files in this app."""

    data: FileState = "none"
    menu: FileState = "none"
    version: str = ""  # recorded by installs that write install.info
    interrupted: bool = False  # an earlier install or update was cut off
    hook_current: bool = True  # the boot hook is the one this app writes
    detail: tuple[str, ...] = field(default=())
    analog: FileState = "none"
    digital: FileState = "none"
    common: FileState = "none"
    analog_version: str = ""
    digital_version: str = ""
    analog_menu: FileState | None = None
    digital_menu: FileState | None = None
    components: tuple[str, ...] = ()
    # Components whose last /data, uninstall or /vendor transaction was cut
    # off.  ``interrupted`` below remains as the legacy aggregate used by old
    # combined readings and by whole-device operations.
    pending_components: tuple[str, ...] = ()

    @property
    def newer(self) -> bool:
        return self.data != "same" and version_key(self.version) > version_key(__version__)

    @property
    def state(self) -> Literal["none", "same", "older", "damaged", "newer"]:
        if self.data == "none" and self.menu == "none":
            return "damaged" if self.interrupted else "none"
        if self.newer:
            return "newer"
        if self.interrupted and self.menu != "none":
            return "damaged"  # the files may match, but nobody saw the new menu work
        if "damaged" in (self.data, self.menu) or self.data == "none":
            return "damaged"
        if self.data == "same" and self.menu in ("same", "none"):
            return "same" if self.hook_current or self.menu == "none" else "older"
        return "older"

    def pending_for(self, component: str) -> bool:
        """Whether this feature has an unfinished operation.

        A pre-component reading has no way to identify which feature was being
        changed, so its aggregate flag applies to both for backwards
        compatibility.  Separated readings never lend one feature's pending
        state to the other.
        """
        if component in self.pending_components:
            return True
        return self.interrupted and not self.components and not self.pending_components

    def component_menu_state(self, component: str) -> FileState:
        """Return that component's /vendor state, without borrowing the other's."""
        explicit = getattr(self, f"{component}_menu", None)
        if explicit is not None:
            return explicit
        if not self.components:
            return self.menu
        return "none" if getattr(self, component, "none") == "none" else self.menu

    def component_version(self, component: str) -> str:
        """The version recorded for one component, falling back to legacy metadata."""
        own = getattr(self, f"{component}_version", "")
        if own:
            return own
        if component in self.components and self.version:
            return self.version
        return ""

    def component_newer(self, component: str) -> bool:
        own = self.component_version(component)
        return bool(own) and version_key(own) > version_key(__version__)


def probe_script(vendor_names: tuple[str, ...], stamp: str) -> str:
    common_names = " ".join(COMMON_FILES)
    analog_names = " ".join((*ANALOG_ONLY_FILES, SUMS_NAME))
    digital_names = " ".join(DIGITAL_ONLY_FILES)
    all_vendor = tuple(dict.fromkeys((*vendor_names, *VENDOR_FILES.values())))
    return (
        f"if cd {DEVICE_COMMON_HOME} 2>/dev/null; then "
        f"sha256sum {common_names} 2>/dev/null | sed 's/^/C /'; fi; "
        f"sed 's/^/IC /' {DEVICE_COMMON_HOME}/{INFO_NAME} 2>/dev/null; "
        f"if cd {DEVICE_ANALOG_HOME} 2>/dev/null; then "
        f"sha256sum {analog_names} 2>/dev/null | sed 's/^/A /'; "
        f"sha256sum {digital_names} 2>/dev/null | sed 's/^/L /'; "
        f"sed 's/^/IL /' {INFO_NAME} 2>/dev/null; fi; "
        f"if cd {DEVICE_DIGITAL_HOME} 2>/dev/null; then "
        f"sha256sum {digital_names} 2>/dev/null | sed 's/^/D /'; fi; "
        f"if [ -d {PREV_DIR} ]; then "
        f"  for component in common analog digital; do "
        f"    [ ! -d {PREV_DIR}/$component ] || echo P $component; "
        f"  done; "
        f"fi; "
        f"for uninstall_dir in {UNINSTALL_STAGE_DIR} {UNINSTALL_PREV_DIR}; do "
        f"  [ -d \"$uninstall_dir\" ] || continue; "
        f"  uninstall_component=$(cat \"$uninstall_dir/name\" 2>/dev/null); "
        f"  case \"$uninstall_component\" in analog|digital) echo PU $uninstall_component ;; "
        f"  *) echo CUT=1 ;; esac; "
        f"done; "
        f"sha256sum {BOOT_HOOK} 2>/dev/null | sed 's/^/H /'; "
        "cd /vendor || exit 1; "
        f"sed 's/^/VP /' {VENDOR_PLAN_NAME} 2>/dev/null; "
        f"sha256sum {' '.join(all_vendor)} 2>/dev/null | sed 's/^/V /'; "
        f"sha256sum {stamp} 2>/dev/null | sed 's/^/W /'; "
        f"sed 's/^/T /' {stamp} 2>/dev/null; "
        f'for f in .odji_prev_* .odji_absent_* .odji_stage_* {VENDOR_PLAN_NAME}; do '
        '[ ! -e "$f" ] || echo "VX $f"; done; '
        "echo PROBED=1"
    )


def _compare(
    got: dict[str, str], want: dict[str, str], claimed: dict[str, str], core: tuple[str, ...]
) -> tuple[FileState, tuple[str, ...]]:
    """Judge one set of files. ``claimed`` is the installed version's own checksum list."""
    if not got:
        return "none", ()
    if all(got.get(n) == h for n, h in want.items()):
        return "same", ()
    missing = [n for n in core if n not in got]
    changed = [n for n in got if n in claimed and claimed[n] != got[n]]
    lost = [n for n in claimed if n in want and n not in got and n not in missing]
    bad = tuple(sorted({*missing, *changed, *lost}))
    return ("damaged", bad) if bad else ("older", ())


def classify(out: str, menu_files: dict[str, str], stamp: str) -> Installed:
    """Turn probe_script output into an Installed with per-feature states."""
    d = bundled_analog_dir()

    def part(tag: str) -> str:
        prefix = f"{tag} "
        return "\n".join(ln[len(prefix):] for ln in out.splitlines() if ln.startswith(prefix))

    def tags(name: str) -> list[str]:
        prefix = f"{name} "
        return [ln[len(prefix):].strip() for ln in out.splitlines() if ln.startswith(prefix)]

    def info_state(text: str) -> tuple[str, bool, bool]:
        version = re.search(r"^version=([0-9][0-9A-Za-z.]*)$", text, re.M)
        analog = bool(re.search(r"^analog=1\s*$", text, re.M))
        digital = bool(re.search(r"^digital=1\s*$", text, re.M))
        return (version[1] if version else "", analog, digital)

    def info_versions(text: str) -> dict[str, str]:
        values = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
        base = values.get("version", "")
        versions: dict[str, str] = {}
        for name in ("analog", "digital"):
            if values.get(name) != "1":
                continue
            key = f"{name}_version"
            versions[name] = values[key] if key in values else base
        return versions

    common_got = sums(part("C"))
    analog_got = sums(part("A"))
    digital_got = sums(part("D"))
    legacy_digital_got = sums(part("L"))
    common_info = part("IC")
    legacy_info = part("IL")
    info_text = common_info or legacy_info
    version, info_analog, info_digital = info_state(info_text)
    versions = info_versions(info_text)
    has_flags = bool(re.search(r"^(?:analog|digital)=", info_text, re.M))
    if has_flags:
        components = [name for name, on in (("analog", info_analog), ("digital", info_digital)) if on]
    else:
        components = []
        if analog_got:
            components.append("analog")
        if digital_got or legacy_digital_got:
            components.append("digital")
    components = tuple(name for name in ("analog", "digital") if name in components)
    pending = set(tags("P")) & {"common", "analog", "digital"}
    pending.update(tags("PU"))
    # Old swaps always put common next to the changed feature.  A common-only
    # leftover has no component of its own, so it is resolved after the active
    # feature set is known.
    common_pending = "common" in pending
    pending.discard("common")

    pending_vendor = {
        name.removeprefix(".odji_prev_")
        .removeprefix(".odji_absent_")
        .removeprefix(".odji_stage_")
        for name in tags("VX")
    }
    plan_lines = tags("VP")
    plan_pending = bool(plan_lines)
    if VENDOR_PLAN_NAME in pending_vendor:
        plan_pending = True
    for line in plan_lines:
        key, _, value = line.partition("=")
        if key in ("added", "removed"):
            pending.update(name for name in value.split(",") if name in ("analog", "digital"))
    for destination in pending_vendor:
        for component in ("analog", "digital"):
            if destination in VENDOR_BY_COMPONENT[component].values():
                pending.add(component)

    older_version = True if not version else version_key(version) < version_key(__version__)
    digital_used = digital_got or legacy_digital_got
    legacy_layout = not common_info and not common_got and bool(analog_got or legacy_digital_got)

    def expected(name: str) -> dict[str, str]:
        return {file: hashlib.sha256((d / file).read_bytes()).hexdigest() for file in COMPONENT_FILES[name]}

    def compare_component(name: str, got: dict[str, str]) -> tuple[FileState, list[str]]:
        if name not in components:
            return "none", []
        want = expected(name)
        required = list(COMPONENT_FILES[name])
        missing = [file for file in required if file not in got]
        changed = [
            file for file, digest in want.items()
            if file != GS_KEY_NAME and file in got and got[file] != digest
        ]
        bad = sorted({*missing, *changed})
        if missing:
            return "damaged", bad
        component_older = (
            not versions.get(name)
            or version_key(versions[name]) < version_key(__version__)
        ) if versions else older_version
        if changed:
            return ("older" if legacy_layout or component_older else "damaged"), bad
        if legacy_layout:
            return "older", []
        return "same", []

    common_missing = [
        name for name in COMMON_FILES
        if common_got and name not in common_got
    ]
    common_changed = [
        name for name in COMMON_FILES
        if name in common_got
        and common_got[name] != hashlib.sha256((d / name).read_bytes()).hexdigest()
    ]
    if common_got:
        if common_missing:
            common_state: FileState = "damaged"
        elif common_changed:
            common_state = "older" if older_version else "damaged"
        else:
            common_state = "same"
    elif components:
        common_state = "older" if legacy_layout else "damaged"
        common_missing = list(COMMON_FILES)
    else:
        common_state = "none"

    analog_state, analog_bad = compare_component("analog", analog_got)
    digital_state, digital_bad = compare_component("digital", digital_used)
    states = [common_state] + [state for name, state in (("analog", analog_state), ("digital", digital_state))
                               if name in components]
    if not components:
        data_state: FileState = "none" if not common_got else "damaged"
    elif "damaged" in states:
        data_state = "damaged"
    elif all(state == "same" for state in states):
        data_state = "same"
    else:
        data_state = "older"

    vendor_got = sums(part("V"))
    stamp_got = sums(part("W")).get(stamp, "")
    stamped = dict(re.findall(r"^(\S+)=([0-9a-f]{64})$", part("T"), re.M))
    menu_bad: list[str] = []
    present_any = [dst for dst in VENDOR_FILES.values() if dst in vendor_got]

    def vendor_component_state(name: str) -> tuple[FileState, list[str]]:
        if name not in components:
            return "none", []
        vendor_map = {
            src: dst for src, dst in VENDOR_BY_COMPONENT[name].items()
        }
        present = [dst for dst in vendor_map.values() if dst in vendor_got]
        if not present:
            return "none", []
        current = {
            src: hashlib.sha256((d / src).read_bytes()).hexdigest()
            for src in vendor_map
        }
        old_claimed = {
            src: stamped[src] for src in vendor_map if src in stamped
        }
        bad: list[str] = []
        for src, dst in vendor_map.items():
            if dst not in vendor_got:
                bad.append(dst)
            elif vendor_got[dst] != current[src] and vendor_got[dst] != old_claimed.get(src):
                bad.append(dst)
        if bad:
            return "damaged", bad
        if any(vendor_got[dst] != current[src] for src, dst in vendor_map.items()):
            return "older", []
        return "same", []

    vendor_states = {
        name: vendor_component_state(name) for name in ("analog", "digital")
    }
    if not present_any and components:
        menu_state: FileState = "none"
    elif not components:
        menu_state = "none" if not present_any else "damaged"
        menu_bad = present_any
    else:
        per_component = [
            state for name, (state, _bad) in vendor_states.items()
            if state != "none"
        ]
        for name, (_state, bad) in vendor_states.items():
            menu_bad.extend(bad)
        # The common menu is required whenever a feature is present.
        common_src = "mod_n3_menu.so"
        common_dst = VENDOR_BY_COMPONENT["common"][common_src]
        common_expected = hashlib.sha256((d / common_src).read_bytes()).hexdigest()
        if common_dst not in vendor_got:
            menu_bad.append(common_dst)
            menu_state = "damaged"
        elif (
            vendor_got[common_dst] != common_expected
            and vendor_got[common_dst] != stamped.get(common_src)
        ):
            menu_bad.append(common_dst)
            menu_state = "older" if older_version else "damaged"
        elif vendor_got[common_dst] != common_expected:
            menu_state = "older"
        elif "damaged" in per_component:
            menu_state = "damaged"
        elif "older" in per_component:
            menu_state = "older"
        else:
            # The stamp is a commit record. A component can be older than this
            # app, but its live binary must agree with the hash recorded for it.
            stamped_mismatch = [
                dst for name in components
                for src, dst in VENDOR_BY_COMPONENT[name].items()
                if src in stamped
                and dst in vendor_got
                and stamped[src] != vendor_got[dst]
            ]
            if stamped_mismatch:
                menu_bad.extend(stamped_mismatch)
                menu_state = "damaged"
            else:
                menu_state = "same" if stamped and stamp_got else "older"

    hook = sums(part("H")).get(BOOT_HOOK.rsplit("/", 1)[-1], "")
    hook_current = hook == hashlib.sha256(BOOT_HOOK_TEXT.encode("ascii")).hexdigest()
    detail = tuple(dict.fromkeys((*common_missing, *common_changed, *analog_bad, *digital_bad, *menu_bad)))
    pending_components = tuple(name for name in ("analog", "digital") if name in pending)
    if not pending_components and (common_pending or pending_vendor or plan_pending):
        pending_components = components or ("analog", "digital")
    return Installed(
        data=data_state,
        menu=menu_state,
        version=version,
        interrupted=bool(pending_components) or "CUT=1" in out,
        hook_current=hook_current or menu_state == "none",
        detail=detail,
        analog=analog_state,
        digital=digital_state,
        common=common_state,
        analog_version=versions.get("analog", ""),
        digital_version=versions.get("digital", ""),
        analog_menu=vendor_states["analog"][0],
        digital_menu=vendor_states["digital"][0],
        components=components,
        pending_components=pending_components,
    )
