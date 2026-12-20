# SPDX-License-Identifier: GPL-3.0-or-later
"""Guided install, update and repair of Analog on the goggles (no UI code)."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Literal

from . import __version__
from . import bundle as _bundle
from .analog import AnalogController, verify_analog_bundle
from .bundle import Installed
from .compat import CompatibilityResult, check_device_compatibility
from .config import StreamConfig
from .device import PersistState
from .usb_state import goggles_on_usb

Action = Literal["install", "update", "repair", "current", "newer"]
MIN_BATTERY = 40


@dataclass(frozen=True)
class Goggles:
    """One reading of the goggles. Reading changes nothing on them."""

    compat: CompatibilityResult
    installed: Installed
    persist: PersistState
    battery: int | None = None
    running: bool = False  # an Analog session or recording
    boot_id: str = ""

    @property
    def action(self) -> Action:
        """What the main button offers."""
        state = self.installed.state
        if state == "newer":
            return "newer"
        if state == "none" or (self.installed.menu == "none" and state != "damaged"):
            return "install"  # nothing there, or only the files for use with this PC
        if state == "damaged" or self.persist == "off":
            return "repair"
        return "update" if state == "older" or self.persist == "older" else "current"

    def component_state(self, component: str) -> str:
        """The state of one feature, with compatibility for old combined readings."""
        state = getattr(self.installed, component, "none")
        if state == "none" and not self.installed.components and self.installed.data != "none":
            return self.installed.data
        return state

    def component_menu_state(self, component: str) -> str:
        """The /vendor state for one feature, never inferred from its sibling."""
        return self.installed.component_menu_state(component)

    def component_pending(self, component: str) -> bool:
        """Whether this feature has an unfinished install, update or removal."""
        return self.installed.pending_for(component)

    def component_action(self, component: str) -> Action:
        if self.component_pending(component):
            return "repair"
        state = self.component_state(component)
        if self.installed.component_newer(component) or state == "newer":
            return "newer"
        if (
            not self.installed.components
            and self.component_state(component) != "none"
            and self.installed.newer
        ):
            return "newer"
        if state == "none":
            return "install"
        if state == "damaged":
            return "repair"
        menu = self.component_menu_state(component)
        if menu == "none":
            # Analog may deliberately run with files on this PC only. Digital
            # has no such mode, so existing Digital files without their menu
            # binary need a repair instead of being reported as current.
            if component == "analog" and self.pc_only:
                if self.persist == "off":
                    return "repair"
                if self.persist == "older":
                    return "update"
                return "current"
            return "repair"
        if menu == "damaged":
            return "repair"
        if menu == "older":
            return "update"
        if state == "older":
            return "update"
        if not self.component_pending(component):
            if self.persist == "off":
                return "repair"
            if self.persist == "older":
                return "update"
        return "current"

    @property
    def components(self) -> tuple[str, ...]:
        if self.installed.components:
            return self.installed.components
        return tuple(name for name in ("analog", "digital") if self.component_state(name) != "none")

    @property
    def pc_only(self) -> bool:
        return (
            self.installed.menu == "none"
            and self.component_state("analog") in ("same", "older")
        )

    @property
    def version(self) -> str:
        """Version text for the goggles panel. Empty when nothing is installed."""
        if self.installed.data == "none" and self.installed.menu == "none":
            return ""
        if self.installed.state == "damaged":
            return "Unfinished" if self.installed.interrupted else "Damaged"
        if self.installed.data == "same":
            return __version__
        return self.installed.version or "Older version"


@dataclass(frozen=True)
class Step:
    key: Literal["backup", "copy", "check", "switch", "persist"]
    title: str
    detail: str


def steps(
    g: Goggles,
    *,
    components: str | tuple[str, ...] | list[str] | None = None,
    reinstall: bool = False,
) -> tuple[Step, ...]:
    """The steps an install, update or repair will take, in order."""
    enabled = _bundle.normalize_components(components)
    out: list[Step] = []
    first = all(g.component_state(name) == "none" for name in enabled)
    need_files = (
        reinstall
        or any(
            g.component_menu_state(name) not in ("same", "none")
            for name in enabled
        )
        or any(g.component_pending(name) for name in enabled)
        or any(g.component_state(name) != "same" for name in enabled)
        or any(
            g.component_menu_state(name) == "none"
            and g.component_state(name) != "none"
            and not (name == "analog" and g.pc_only)
            for name in enabled
        )
    )
    if need_files:
        out.append(Step("backup", "Back up your goggles", "Keeps a checked copy of their vendor files on this PC."))
        if first:
            label = "Digital" if enabled == ("digital",) else "Analog"
            out.append(Step("copy", f"Copy {label} {__version__}", "The selected receiver and its controls."))
        else:
            out.append(Step("copy", "Copy the new files next to the old ones",
                            "The installed version stays as it is until the switch."))
        out.append(Step("check", "Check the new files", "Every file is compared with this app's copy."))
        if g.installed.menu == "none":
            out.append(Step("switch", "Add the goggles Settings menu",
                            "A new page in the goggles' own menu. The menu restarts once."))
        else:
            out.append(Step("switch", f"Switch to {__version__}", "The goggles' menu restarts once."))
    # Persistent Root is the shared boot path for either feature's goggles menu.
    # Installing one feature must make that feature available again after a
    # cold restart without asking the user to patch the device separately.
    if enabled and g.persist == "off":
        out.append(Step("persist", "Install Persistent Root",
                        "Keeps ADB and the goggles menu available after a restart."))
    elif enabled and g.persist == "older":
        out.append(Step("persist", "Update Persistent Root", "Its start-up script has changed."))
    return tuple(out)


@dataclass(frozen=True)
class Outcome:
    ok: bool
    message: str
    failed: str = ""  # key of the step that failed, "" if nothing was started
    changed: bool = False  # the new Analog files are on the goggles
    undo_pending: bool = False  # going back did not finish; the next install does it first


class Installer:
    """Runs the steps in order. Reports each as (key, "run" | "done" | "fail", text)."""

    def __init__(
        self,
        cfg: StreamConfig,
        on_log: Callable[[str], None] | None = None,
        on_step: Callable[[str, str, str], None] | None = None,
    ) -> None:
        self.cfg = cfg
        self.analog = AnalogController(cfg, on_log=on_log)
        self.dev = self.analog.dev
        self.on_step = on_step or (lambda *_: None)
        self._gs_key: bytes | None = None
        self._components: tuple[str, ...] = ("analog",)
        self._active_components: tuple[str, ...] = ("analog",)
        self._installed_hashes: dict[str, str] = {}
        self._installed_versions: dict[str, str] = {}

    def read(self) -> Goggles:
        """Read everything the app needs to know. Needs ADB; raises RuntimeError without it."""
        boot = self.dev.shell("cat /proc/sys/kernel/random/boot_id", timeout=8.0)
        if boot.returncode:
            raise RuntimeError((boot.stderr or boot.stdout or "ADB is not answering").strip())
        return Goggles(
            compat=check_device_compatibility(self.dev, allow_unknown_firmware=False),
            installed=self.analog.inspect(),
            persist=self.dev.persistent_root_state(),
            battery=self.dev.read_telemetry().battery_percent,
            running=not self.analog.is_idle(),
            boot_id=boot.stdout.strip(),
        )

    def preflight(self) -> tuple[bool, str]:
        """Everything that can be known before the first change."""
        for check in (verify_analog_bundle, self.analog.validate_menu_binaries):
            ok, msg = check()
            if not ok:
                return False, msg
        if goggles_on_usb() == "needs_driver":
            return False, "This PC needs the USB driver before the goggles' menu can be changed."
        return self.analog.menu_preflight(check_backup=False)

    def run(
        self,
        *,
        components: str | tuple[str, ...] | list[str] | None = None,
        reinstall: bool = False,
    ) -> Outcome:
        try:
            g = self.read()
        except Exception as exc:
            return Outcome(False, str(exc))
        requested = _bundle.normalize_components(components)
        if not requested:
            return Outcome(False, "Choose Analog or Digital.")
        newer = [
            name for name in requested
            if g.installed.component_newer(name)
            or g.component_state(name) == "newer"
        ]
        if newer:
            return Outcome(
                False,
                "The goggles have a newer version of "
                + " and ".join(name.title() for name in newer)
                + " than this app. Get the newest app first.",
            )
        # Only files for the requested component are staged and swapped. Existing
        # components participate in metadata and the final vendor stamp, but
        # their files are never included in this transaction.
        active_set = set(g.components) | set(requested)
        active = tuple(name for name in ("analog", "digital") if name in active_set)
        self._components = requested
        self._active_components = active
        self._installed_hashes = self.analog._vendor_hashes(active)
        self._installed_versions = self.analog._installed_versions()
        try:
            self._gs_key = self.analog._configured_gs_key() if "digital" in requested else None
        except ValueError as exc:
            return Outcome(False, str(exc))
        todo = steps(g, components=requested, reinstall=reinstall)
        if not todo:
            return Outcome(True, "Already up to date.")
        try:
            ok, msg = self.preflight()
        except Exception as exc:
            ok, msg = False, str(exc)
        if not ok:
            return Outcome(False, msg, undo_pending=self._pending_for(g, requested))

        changed = False
        for step in todo:
            self.on_step(step.key, "run", "")
            try:
                ok, msg = self._do(step.key, g)
            except Exception as exc:
                ok, msg = False, str(exc) or type(exc).__name__
            if not ok:
                self.on_step(step.key, "fail", msg)
                return Outcome(False, msg, step.key, changed, self._undo_pending())
            self.on_step(step.key, "done", msg)
            changed = changed or step.key == "switch"
        return Outcome(True, msg, changed=changed)

    def _do(self, key: str, g: Goggles) -> tuple[bool, str]:
        if key == "backup":
            return self._backup(g)
        if key == "copy":
            ok, msg = self.analog.undo_unfinished_install()
            return (
                _bundle.stage_bundle(
                    self.dev,
                    components=self._components,
                    active_components=self._active_components,
                    gs_key=self._gs_key,
                    installed_hashes=self._installed_hashes,
                    installed_versions=self._installed_versions,
                )
                if ok else (False, msg)
            )
        if key == "check":
            return _bundle.verify_stage(
                self.dev,
                components=self._components,
                active_components=self._active_components,
                gs_key=self._gs_key,
                installed_hashes=self._installed_hashes,
                installed_versions=self._installed_versions,
            )
        if key == "switch":
            return self.analog.switch_version(
                components=self._components,
                active_components=self._active_components,
                installed_hashes=self._installed_hashes,
                installed_versions=self._installed_versions,
            )
        return self.dev.install_persistent_root()

    def _backup(self, g: Goggles) -> tuple[bool, str]:
        from .mod_manager import ModManager, verify_vendor_backups

        ok, msg = verify_vendor_backups(self.cfg.backup_dir)
        if ok:
            return True, "Your earlier backup is complete."
        if g.installed.menu != "none" and (Path(self.cfg.backup_dir) / "vendor.img").exists():
            # A new copy would hold the changed menu and replace the one made before it.
            return False, f"The backup in {self.cfg.backup_dir} is damaged ({msg}). Move it away, then try again."
        return ModManager(self.cfg, on_log=self.analog.on_log).backup_vendor_partitions()

    def _undo_pending(self) -> bool:
        try:
            return self.analog.inspect().interrupted
        except Exception:
            return True  # can't tell: the cable may be out

    @staticmethod
    def _pending_for(g: Goggles, components: tuple[str, ...]) -> bool:
        return any(g.component_pending(name) for name in components)

    def after_restart(self, old_boot_id: str) -> Literal["waiting", "starting", "ready", "no_menu"]:
        """Where the goggles are after being switched off and on."""
        try:
            r = self.dev.shell(
                "b=$(cat /proc/sys/kernel/random/boot_id); echo BOOT=$b; cd /data/local/tmp/odji || exit 0; "
                '[ ! -e "boot_$b.done" ] || echo HOOK=1; [ ! -e no_menu ] || echo OFF=1; '
                'p=$(cat menu_supervisor.pid 2>/dev/null); [ -z "$p" ] || echo SUP=1',
                timeout=6.0,
            )
        except Exception:
            return "waiting"
        lines = (r.stdout or "").split()
        boot = next((ln[5:] for ln in lines if ln.startswith("BOOT=")), "")
        if r.returncode or not boot or boot == old_boot_id:
            return "waiting"
        if "OFF=1" in lines:
            return "no_menu"
        return "ready" if "HOOK=1" in lines and "SUP=1" in lines else "starting"
