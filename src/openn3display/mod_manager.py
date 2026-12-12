"""Safe pre-flight, backup verification, atomic install, and removal for `/vendor/mod_pc_display_exp.so`."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import sys
from typing import Callable

from .config import StreamConfig
from .device import DeviceController, DeviceStatus
from .elf_validate import ElfValidationError, validate_library
from .paths import bundled_mod_so, find_opendji_root

REMOTE_EXP_SO = "/vendor/mod_pc_display_exp.so"


@dataclass
class PreflightResult:
    ok: bool
    status: DeviceStatus
    local_mod_md5: str
    local_mod_bytes: int
    backups_ok: bool
    backup_details: str
    warnings: list[str]
    blockers: list[str]


def file_md5(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_vendor_backups(backup_dir: str) -> tuple[bool, str]:
    """Verify `vendor.img` and `vendor_2.img` against `manifest.json` SHA-256 digests."""
    bdir = Path(backup_dir)
    manifest_path = bdir / "manifest.json"
    if not manifest_path.is_file():
        return False, f"manifest.json not found in {bdir}"

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return False, f"Failed reading manifest.json: {exc}"
    if not isinstance(manifest, dict):
        return False, f"Invalid manifest.json: expected JSON object, got {type(manifest).__name__}"

    parts = manifest.get("partitions", manifest)
    checked: list[str] = []
    for name in ("vendor", "vendor_2"):
        img = bdir / f"{name}.img"
        if not img.is_file():
            return False, f"Missing backup image: {img}"
        expected = None
        if isinstance(parts, dict) and name in parts:
            entry = parts[name]
            expected = entry.get("sha256") if isinstance(entry, dict) else None
        elif isinstance(parts, list):
            for entry in parts:
                if isinstance(entry, dict) and entry.get("name") == name:
                    expected = entry.get("sha256")
                    break
        if not isinstance(expected, str) or not expected.strip():
            return False, f"Invalid or missing sha256 for '{name}' in manifest.json"
        expected = expected.strip()
        actual = file_sha256(img)
        if actual.lower() != expected.lower():
            return False, f"SHA-256 mismatch for {img.name}: expected {expected[:12]} got {actual[:12]}"
        checked.append(f"{img.name}=OK")
    return True, ", ".join(checked)


class ModManager:
    """Handles safe installation, verification, and removal of the experimental N3 display mod."""

    def __init__(self, cfg: StreamConfig, on_log: Callable[[str], None] | None = None) -> None:
        self.cfg = cfg
        self.dev = DeviceController(cfg, on_log=on_log)
        self.on_log = on_log

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)

    def preflight(self, require_battery_known: bool = False) -> PreflightResult:
        st = self.dev.query_status()
        local_so = bundled_mod_so()
        warnings: list[str] = []
        blockers: list[str] = []

        if not local_so.is_file():
            blockers.append(f"Bundled mod missing: {local_so}")
            l_md5, l_bytes = "", 0
        else:
            l_md5 = file_md5(local_so)
            l_bytes = local_so.stat().st_size
            try:
                validate_library(local_so, require_entry=True)
            except ElfValidationError as exc:
                blockers.append(f"Bundled mod ELF validation failed: {exc}")

        if not st.adb_ok:
            blockers.append(f"ADB not connected: {st.error or 'no device'}")
        if st.adb_ok and not st.stock_ui_up:
            blockers.append(
                f"Stock UI not up (prop={st.glasses_service_prop}, svc={st.init_svc_state}, mb={st.mailbox_0x1c00})"
            )
        if st.adb_ok and not st.vendor_is_ro:
            blockers.append(f"/vendor is not mounted ro: {st.vendor_mount}")
        if st.adb_ok:
            map_ok, mapped, map_err = self.dev.find_mapped_pids(REMOTE_EXP_SO)
            if not map_ok:
                blockers.append(f"Could not verify active mappings for {REMOTE_EXP_SO}: {map_err}")
            elif mapped:
                blockers.append(
                    f"{REMOTE_EXP_SO} is currently mapped by {', '.join(mapped)} — "
                    "stop stream / restore stock UI before modifying /vendor"
                )

        if st.battery_percent is None:
            msg = "Battery % not yet logged in system.log — verify >= 40% on the goggles display"
            (blockers if require_battery_known else warnings).append(msg)
        elif st.battery_percent < 40:
            blockers.append(f"Goggles battery too low ({st.battery_percent}% < 40%)")

        backups_ok, backup_details = verify_vendor_backups(self.cfg.backup_dir)
        if not backups_ok:
            blockers.append(f"Backup check failed: {backup_details}")

        opendji_root = find_opendji_root(self.cfg.opendji_root)
        vp = Path(opendji_root) / "tools" / "root" / "vendor_push.py"
        if not vp.is_file():
            blockers.append(f"OpenDJI vendor_push.py not found at {vp}")

        return PreflightResult(
            ok=len(blockers) == 0,
            status=st,
            local_mod_md5=l_md5,
            local_mod_bytes=l_bytes,
            backups_ok=backups_ok,
            backup_details=backup_details,
            warnings=warnings,
            blockers=blockers,
        )

    def backup_vendor_partitions(self, backup_dir: str | None = None) -> tuple[bool, str]:
        """Read-only dump of `/dev/block/by-name/vendor` and `vendor_2` with SHA-256 manifest."""
        bdir = Path(backup_dir or self.cfg.backup_dir)
        bdir.mkdir(parents=True, exist_ok=True)
        manifest_path = bdir / "manifest.json"
        if manifest_path.is_file():
            try:
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            except Exception:
                manifest = {"created_by": "OpenN3Display", "device_class": "e3t", "partitions": {}}
        else:
            manifest = {"created_by": "OpenN3Display", "device_class": "e3t", "partitions": {}}

        parts = manifest.setdefault("partitions", {})
        backed_up: list[str] = []

        for name in ("vendor", "vendor_2"):
            dev_node = f"/dev/block/by-name/{name}"
            self._log(f"Computing device SHA-256 for {dev_node} (read-only)...")
            r_sha = self.dev.shell(f"sha256sum {dev_node}", timeout=60.0)
            if r_sha.returncode != 0 or not r_sha.stdout.strip():
                return False, f"Failed reading {dev_node} SHA-256: {r_sha.stderr or r_sha.stdout}"
            dev_sha = r_sha.stdout.strip().split()[0].lower()

            out_img = bdir / f"{name}.img"
            tmp_img = bdir / f".{name}.img.tmp"
            self._log(f"Streaming {dev_node} -> {tmp_img.name} (zero writes to goggles)...")
            flags = 0x08000000 if sys.platform == "win32" else 0  # CREATE_NO_WINDOW
            import subprocess
            import threading

            proc: subprocess.Popen | None = None
            watchdog: threading.Timer | None = None
            timed_out = threading.Event()
            h = hashlib.sha256()
            total = 0
            err_b = b""
            try:
                proc = subprocess.Popen(
                    [self.dev.adb_exe, "exec-out", f"dd if={dev_node} bs=1048576 2>/dev/null"],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    creationflags=flags,
                )

                def _abort_stalled(p: subprocess.Popen = proc) -> None:
                    timed_out.set()
                    try:
                        p.kill()
                    except Exception:
                        pass

                watchdog = threading.Timer(180.0, _abort_stalled)
                watchdog.daemon = True
                watchdog.start()

                assert proc.stdout is not None
                with tmp_img.open("wb") as f:
                    while True:
                        chunk = proc.stdout.read(262144)
                        if not chunk:
                            break
                        f.write(chunk)
                        h.update(chunk)
                        total += len(chunk)
                    f.flush()
                _, err_b = proc.communicate(timeout=30.0)
                if timed_out.is_set():
                    raise TimeoutError("dd stream timed out after 180s")
            except Exception as exc:
                if proc is not None:
                    try:
                        proc.kill()
                        proc.communicate(timeout=5.0)
                    except Exception:
                        pass
                try:
                    if tmp_img.exists():
                        tmp_img.unlink()
                except OSError:
                    pass
                return False, f"Backup stream interrupted for {name}: {exc}"
            finally:
                if watchdog is not None:
                    watchdog.cancel()

            if proc.returncode != 0 or total == 0:
                try:
                    if tmp_img.exists():
                        tmp_img.unlink()
                except OSError:
                    pass
                return False, f"Backup dump failed for {name} (rc={proc.returncode}, bytes={total}): {err_b.decode('utf-8', 'replace')}"
            host_sha = h.hexdigest().lower()
            if host_sha != dev_sha:
                try:
                    if tmp_img.exists():
                        tmp_img.unlink()
                except OSError:
                    pass
                return False, f"Backup SHA-256 mismatch for {name}: device={dev_sha[:12]} host={host_sha[:12]}"

            tmp_img.replace(out_img)
            parts[name] = {"size": total, "sha256": host_sha}
            backed_up.append(f"{name}.img ({total // (1024 * 1024)} MiB, sha256={host_sha[:12]})")

        tmp_manifest = bdir / ".manifest.json.tmp"
        tmp_manifest.write_text(json.dumps(manifest, indent=1) + "\n", encoding="utf-8")
        tmp_manifest.replace(manifest_path)
        self._log(f"Saved verified vendor backup manifest: {manifest_path}")
        return True, "Backed up & verified: " + ", ".join(backed_up)

    def install_experimental_mod(self, force: bool = False, allow_unknown_battery: bool = False) -> tuple[bool, str]:
        """Atomically install `mod_pc_display_exp.so` to `/vendor/mod_pc_display_exp.so` and verify."""
        pf = self.preflight(require_battery_known=not allow_unknown_battery)
        if not pf.ok:
            return False, "Pre-flight blocked: " + "; ".join(pf.blockers)

        # Skip /vendor write completely if the exact same binary is already installed
        if pf.status.exp_mod_md5:
            if pf.status.exp_mod_md5.lower() == pf.local_mod_md5.lower():
                ok_sh, msg_sh = self.dev.sync_launcher_script()
                if not ok_sh:
                    return False, f"Mod already installed (md5={pf.local_mod_md5}), but launcher sync failed: {msg_sh}"
                self._log(
                    f"{REMOTE_EXP_SO} already exists with matching MD5 ({pf.local_mod_md5}); skipped /vendor write."
                )
                return True, f"Already installed & verified ({REMOTE_EXP_SO}, md5={pf.local_mod_md5}); skipped /vendor write"
            if not force:
                return (
                    False,
                    f"{REMOTE_EXP_SO} already exists with a different MD5 "
                    f"(device={pf.status.exp_mod_md5} vs bundled={pf.local_mod_md5}). "
                    "Remove the existing mod first or confirm overwrite.",
                )

        before_stock = pf.status.stock_mod_md5
        before_hook = pf.status.hook_mod_md5
        local_so = bundled_mod_so()

        tools_root = Path(find_opendji_root(self.cfg.opendji_root)) / "tools" / "root"
        if str(tools_root) not in sys.path:
            sys.path.insert(0, str(tools_root))

        import libusb_package
        import usb.core
        import vendor_push as vp  # type: ignore

        backend = libusb_package.get_libusb1_backend()
        orig_find = usb.core.find
        orig_rce = vp.rce_cmd
        usb.core.find = lambda *a, **kw: orig_find(*a, **{**kw, "backend": kw.get("backend") or backend})

        def _win_rce(cmd: str, serial=None, timeout=60):
            self.dev.adb("kill-server", timeout=15.0)
            try:
                return orig_rce(cmd, serial=serial, timeout=timeout)
            finally:
                self.dev.adb("start-server", timeout=20.0)

        vp.rce_cmd = _win_rce
        self._log(f"Pushing {local_so.name} ({pf.local_mod_bytes} B) -> {REMOTE_EXP_SO} via vendor_push.py...")
        try:
            vp.push(str(local_so), REMOTE_EXP_SO)
        except BaseException as exc:
            return False, f"vendor_push aborted: {exc}"
        finally:
            usb.core.find = orig_find
            vp.rce_cmd = orig_rce
            try:
                self.dev.shell("mount -o remount,ro /vendor")
            except Exception:
                pass

        # Post-push verification
        after = self.dev.query_status()
        if not after.vendor_is_ro:
            self.dev.shell("mount -o remount,ro /vendor")
            return False, f"Post-push FAIL: /vendor not ro ({after.vendor_mount})"
        if after.exp_mod_md5 != pf.local_mod_md5:
            return False, f"Post-push FAIL: MD5 mismatch device={after.exp_mod_md5} host={pf.local_mod_md5}"
        if before_stock and after.stock_mod_md5 != before_stock:
            return False, "Post-push FAIL: stock mod_pc_display.so MD5 changed!"
        if before_hook and after.hook_mod_md5 != before_hook:
            return False, "Post-push FAIL: stock mod_display_hook.so MD5 changed!"

        ok_sh, msg_sh = self.dev.sync_launcher_script()
        if not ok_sh:
            return False, f"Mod installed, but launcher sync failed: {msg_sh}"

        self._log(f"Verified {REMOTE_EXP_SO} (md5={after.exp_mod_md5}), /vendor ro, stock mods intact.")
        return True, f"Installed & verified {REMOTE_EXP_SO} (md5={after.exp_mod_md5})"

    def remove_experimental_mod(self) -> tuple[bool, str]:
        """Safely remove only `/vendor/mod_pc_display_exp.so` and remount `/vendor` read-only."""
        map_ok, mapped, map_err = self.dev.find_mapped_pids(REMOTE_EXP_SO)
        if not map_ok:
            return False, f"Refused removal: could not verify active mappings ({map_err})"
        if mapped:
            return (
                False,
                f"Refused removal: {REMOTE_EXP_SO} is currently mapped by {', '.join(mapped)} "
                "(would cause remount,ro EBUSY). Stop stream / restore stock UI first.",
            )

        self._log(f"Remounting /vendor rw to remove {REMOTE_EXP_SO}...")
        r_rw = self.dev.shell("mount -o remount,rw /vendor")
        if r_rw.returncode != 0:
            return False, f"Failed remount rw: {r_rw.stderr or r_rw.stdout}"

        try:
            rc, err = self.dev.run_in_dji_services(f"rm -f {REMOTE_EXP_SO} && sync")
            if rc != 0:
                return False, f"Removal failed (rc={rc}): {err}"
        finally:
            self.dev.shell("mount -o remount,ro /vendor")

        st = self.dev.query_status()
        if not st.vendor_is_ro:
            return False, f"/vendor failed to remount ro: {st.vendor_mount}"
        if st.exp_mod_md5:
            return False, f"{REMOTE_EXP_SO} still exists after removal"
        self._log(f"Removed {REMOTE_EXP_SO}; /vendor verified ro.")
        return True, f"Removed {REMOTE_EXP_SO} cleanly"
