# SPDX-License-Identifier: GPL-3.0-or-later
"""Guided install, update and repair: what is offered, the order of steps, and going back."""

from __future__ import annotations

import hashlib
import os
from typing import Any

import pytest

from fake_goggles import FakeGoggles
from openn3display import bundle, install
from openn3display.bundle import Installed
from openn3display.compat import CompatibilityResult
from openn3display.config import StreamConfig
from openn3display.device import DEVICE_SCRATCH, PERSIST_HASH, PERSIST_RECORD
from openn3display.install import Goggles, Installer, steps
from openn3display.paths import bundled_analog_dir
from test_bundle import is_old, put_current_menu, put_old_install

OK = CompatibilityResult(True, "e3t_zv300", "01.00.0900", "")


def reading(data: Any = "same", menu: Any = "same", persist: Any = "on", **kw: Any) -> Goggles:
    return Goggles(OK, Installed(data, menu, **kw), persist)


@pytest.mark.parametrize(
    ("g", "action"),
    [
        (reading("none", "none", "off"), "install"),
        (reading("same", "none", "off"), "install"),  # files for this PC only
        (reading("older", "none", "off"), "install"),
        (reading("older", "older", "older"), "update"),
        (reading("same", "older"), "update"),
        (reading("same", "same", "older"), "update"),
        (reading("damaged", "older"), "repair"),
        (reading("none", "same"), "repair"),
        (reading("same", "same", "off"), "repair"),
        (reading("older", "older", interrupted=True), "repair"),
        (reading(), "current"),
        (reading(persist="restart"), "current"),
        (reading("older", "older", version="99.0.0"), "newer"),
    ],
)
def test_what_the_button_offers(g: Goggles, action: str) -> None:
    assert g.action == action


def test_steps_only_cover_what_is_needed() -> None:
    def keys(g: Goggles, **kw: Any) -> list[str]:
        return [s.key for s in steps(g, **kw)]

    files = ["backup", "copy", "check", "switch"]
    assert keys(reading("none", "none", "off")) == [*files, "persist"]
    assert keys(reading("older", "older", "older")) == [*files, "persist"]
    assert keys(reading("older", "older", "on")) == files
    assert keys(reading("same", "same", "older")) == ["persist"]
    assert keys(reading()) == []
    assert keys(reading(), reinstall=True) == files


def test_digital_files_without_the_menu_need_a_repair() -> None:
    g = Goggles(
        OK,
        Installed(
            data="same",
            menu="none",
            analog="same",
            digital="same",
            digital_menu="none",
            components=("analog", "digital"),
        ),
        "on",
    )
    assert g.component_action("analog") == "current"
    assert g.component_action("digital") == "repair"


def test_a_digital_only_install_repairs_its_missing_menu() -> None:
    g = reading("same", "same", **{
        "analog": "none",
        "digital": "same",
        "digital_menu": "none",
        "components": ("digital",),
    })
    assert g.component_action("digital") == "repair"
    assert "switch" in [step.key for step in steps(g, components=("digital",))]


def test_digital_only_install_includes_shared_boot_persistence() -> None:
    clean = Goggles(
        OK,
        Installed(
            data="none",
            menu="none",
            analog="none",
            digital="none",
            components=(),
        ),
        "off",
    )
    assert [s.key for s in steps(clean, components=("digital",))] == [
        "backup", "copy", "check", "switch", "persist",
    ]

    installed = Goggles(
        OK,
        Installed(
            data="same",
            menu="same",
            analog="none",
            digital="same",
            digital_menu="same",
            components=("digital",),
        ),
        "off",
    )
    assert installed.component_action("digital") == "repair"
    assert [s.key for s in steps(installed, components=("digital",))] == ["persist"]


class Bench:
    """An Installer on the fake goggles. The /vendor step is replaced by a plain copy."""

    def __init__(self, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, backup_dir: str) -> None:
        self.goggles = goggles
        self.seen: list[tuple[str, str]] = []
        self.menu_ok = True
        self.persist_ok = True
        self.persist_uninstalls = 0
        self.i = Installer(
            StreamConfig(backup_dir=backup_dir), on_step=lambda k, s, _t: self.seen.append((k, s))
        )
        monkeypatch.setattr(self.i.dev, "shell", goggles.shell)
        monkeypatch.setattr(self.i.dev, "adb", goggles.adb)
        monkeypatch.setattr(install, "goggles_on_usb", lambda: "ready")
        monkeypatch.setattr(self.i.analog, "_vendor_is_ro", lambda: True)
        monkeypatch.setattr(self.i.dev, "ping_host", lambda *_: True)
        monkeypatch.setattr(self.i.analog, "_change_menu", self.change_menu)
        monkeypatch.setattr(self.i.dev, "install_persistent_root", self.install_persist)
        monkeypatch.setattr(self.i.dev, "uninstall_persistent_root", self.uninstall_persist)
        monkeypatch.setattr("openn3display.mod_manager.verify_vendor_backups", lambda _d: (True, "ok"))

    def change_menu(self, _remove: bool, components: Any = None) -> tuple[bool, str]:
        if not self.menu_ok:
            return False, "menu failed"
        plan = self.i.analog._menu_plan
        if plan is not None and plan[0] == _remove:
            active = plan[2]
            added = plan[3]
            removed = plan[4]
            stamp_text = (
                plan[5]
                or bundle.component_stamp_text(active).encode("ascii").decode("ascii")
                if active
                else ""
            )
        else:
            enabled = bundle.normalize_components(components)
            active = () if _remove else enabled
            added = () if _remove else enabled
            removed = enabled if _remove else ()
            stamp_text = (
                bundle.component_stamp_text(active) if active else ""
            )
        if _remove:
            names = [
                dst
                for component in removed
                for dst in bundle.VENDOR_BY_COMPONENT[component].values()
            ]
            if not active:
                names.extend(bundle.VENDOR_BY_COMPONENT["common"].values())
                names.append(bundle.VENDOR_STAMP_NAME)
            for name in names:
                path = self.goggles.path(f"/vendor/{name}")
                if path.exists():
                    path.unlink()
            return True, "menu removed"
        for src, dst in bundle.vendor_for(added).items():
            self.goggles.path(f"/vendor/{dst}").write_bytes((bundled_analog_dir() / src).read_bytes())
        if active:
            self.goggles.path(f"/vendor/{bundle.VENDOR_STAMP_NAME}").write_bytes(
                stamp_text.encode("ascii")
            )
        return True, "menu installed"

    def install_persist(self) -> tuple[bool, str]:
        if not self.persist_ok:
            return False, "no answer from the USB helper"
        self.goggles.shell(f"echo {PERSIST_HASH} $(cat /proc/sys/kernel/random/boot_id) > {PERSIST_RECORD}")
        return True, "armed"

    def uninstall_persist(self) -> tuple[bool, str]:
        self.persist_uninstalls += 1
        self.goggles.shell(f"rm -f {PERSIST_RECORD}")
        return True, "removed"

    def failed(self) -> list[str]:
        return [k for k, s in self.seen if s == "fail"]


@pytest.fixture
def bench(goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, tmp_path) -> Bench:
    return Bench(goggles, monkeypatch, str(tmp_path / "backup"))


def test_first_install(bench: Bench) -> None:
    assert bench.i.read().action == "install"
    out = bench.i.run()
    assert out.ok and out.changed, out.message
    assert [k for k, s in bench.seen if s == "done"] == ["backup", "copy", "check", "switch", "persist"]
    g = bench.i.read()
    assert (g.action, g.persist, g.version) == ("current", "restart", bundle.__version__)
    assert (g.battery, g.compat.ok, g.boot_id) == (78, True, "boot-1")


def test_digital_and_analog_install_independently_without_overwriting_each_other(bench: Bench) -> None:
    out = bench.i.run(components=("digital",))
    assert out.ok, out.message
    found = bench.i.read()
    assert found.installed.components == ("digital",)
    assert found.component_state("digital") == "same"
    assert found.component_state("analog") == "none"
    assert not bench.goggles.path(bundle.DEVICE_ANALOG_HOME).exists()
    digital_key = bench.goggles.path(bundle.DEVICE_DIGITAL_HOME) / bundle.GS_KEY_NAME
    before = digital_key.read_bytes()

    out = bench.i.run(components=("analog",))
    assert out.ok, out.message
    found = bench.i.read()
    assert found.installed.components == ("analog", "digital")
    assert found.component_state("analog") == "same" and found.component_state("digital") == "same"
    assert digital_key.read_bytes() == before
    assert (bench.goggles.path(bundle.DEVICE_ANALOG_HOME) / "n3_analog_disp").is_file()
    assert (bench.goggles.path(bundle.DEVICE_DIGITAL_HOME) / "n3_openipc_rx").is_file()


def test_installing_analog_keeps_a_custom_digital_gs_key_byte_for_byte(
    bench: Bench,
) -> None:
    assert bench.i.run(components=("digital",)).ok
    key = bench.goggles.path(bundle.DEVICE_DIGITAL_HOME) / bundle.GS_KEY_NAME
    custom = bytes(range(64))
    key.write_bytes(custom)
    assert bench.i.run(components=("analog",)).ok
    assert key.read_bytes() == custom


def test_digital_update_does_not_touch_analogs_files_or_vendor_binaries(
    bench: Bench,
) -> None:
    assert bench.i.run(components=("analog",)).ok
    analog = bench.goggles.path(bundle.DEVICE_ANALOG_HOME)
    analog_choice = analog / "choice.conf"
    analog_choice.write_text("band=R\nch=7\n")
    analog_files = {
        path.name: path.read_bytes() for path in analog.iterdir() if path.is_file()
    }
    vendor_analog = {
        name: bench.goggles.path(f"/vendor/{name}").read_bytes()
        for name in bundle.VENDOR_BY_COMPONENT["analog"].values()
    }

    out = bench.i.run(components=("digital",))
    assert out.ok, out.message
    assert {
        path.name: path.read_bytes() for path in analog.iterdir() if path.is_file()
    } == analog_files
    assert analog_choice.read_text() == "band=R\nch=7\n"
    assert {
        name: bench.goggles.path(f"/vendor/{name}").read_bytes()
        for name in bundle.VENDOR_BY_COMPONENT["analog"].values()
    } == vendor_analog


def test_analog_update_does_not_touch_digital_settings_or_vendor_binaries(
    bench: Bench,
) -> None:
    assert bench.i.run(components=("digital",)).ok
    digital = bench.goggles.path(bundle.DEVICE_DIGITAL_HOME)
    digital_choice = digital / "openipc.conf"
    digital_choice.write_text("channel=149\nvideo=analog\n")
    digital_files = {
        path.name: path.read_bytes() for path in digital.iterdir() if path.is_file()
    }
    vendor_digital = {
        name: bench.goggles.path(f"/vendor/{name}").read_bytes()
        for name in bundle.VENDOR_BY_COMPONENT["digital"].values()
    }

    out = bench.i.run(components=("analog",))
    assert out.ok, out.message
    assert {
        path.name: path.read_bytes() for path in digital.iterdir() if path.is_file()
    } == digital_files
    assert digital_choice.read_text() == "channel=149\nvideo=analog\n"
    assert {
        name: bench.goggles.path(f"/vendor/{name}").read_bytes()
        for name in bundle.VENDOR_BY_COMPONENT["digital"].values()
    } == vendor_digital


def test_a_newer_sibling_does_not_block_the_requested_component(
    bench: Bench,
) -> None:
    assert bench.i.run(components=("digital",)).ok
    info = bench.goggles.path(f"{bundle.DEVICE_COMMON_HOME}/{bundle.INFO_NAME}")
    info.write_text(
        bundle.install_info_text(
            analog=True,
            digital=True,
            analog_version="99.0.0",
            digital_version=bundle.__version__,
        )
    )
    g = bench.i.read()
    assert g.component_action("analog") == "newer"
    assert g.component_action("digital") == "current"
    assert bench.i.run(components=("digital",), reinstall=True).ok


def test_uninstall_one_feature_preserves_the_other_and_last_uninstall_removes_the_menu(bench: Bench) -> None:
    assert bench.i.run().ok
    ok, msg = bench.i.analog.uninstall_component("digital")
    assert ok, msg
    assert bench.persist_uninstalls == 0
    found = bench.i.read()
    assert found.installed.components == ("analog",)
    assert found.component_state("analog") == "same"
    assert not bench.goggles.path(bundle.DEVICE_DIGITAL_HOME).exists()
    assert bench.goggles.path(bundle.DEVICE_ANALOG_HOME).is_dir()

    ok, msg = bench.i.analog.uninstall_component("analog")
    assert ok, msg
    assert bench.persist_uninstalls == 1
    found = bench.i.read()
    assert found.installed.components == ()
    assert found.installed.state == "none"
    assert not bench.goggles.path(bundle.DEVICE_COMMON_HOME).exists()
    assert not bench.goggles.path(bundle.BOOT_HOOK).exists()


def test_uninstall_uses_the_saved_target_stamp_on_a_mixed_version_device(
    bench: Bench,
) -> None:
    assert bench.i.run().ok
    analog_home = bench.goggles.path(bundle.DEVICE_ANALOG_HOME)
    (analog_home / "n3_analog_disp").write_bytes(b"older analog binary")
    (analog_home / bundle.INFO_NAME).write_text("version=0.4.0\n")
    installed = bench.goggles.path(f"{bundle.DEVICE_COMMON_HOME}/{bundle.INFO_NAME}")
    installed.write_text(
        bundle.install_info_text(
            version="0.4.0",
            analog=True,
            digital=True,
            analog_version="0.4.0",
            digital_version=bundle.__version__,
        )
    )
    base_before = installed.read_text()
    ok, msg = bench.i.analog.uninstall_component("digital")
    assert ok, msg
    found = bench.i.read()
    assert found.installed.components == ("analog",)
    assert found.installed.component_version("analog") == "0.4.0"
    assert found.component_state("analog") == "older"
    assert installed.read_text() != base_before
    assert not bench.goggles.path(bundle.DEVICE_DIGITAL_HOME).exists()
    assert not bench.goggles.path(f"/vendor/odji_n3_openipc_rx").exists()
    assert bench.goggles.path(f"/vendor/{bundle.VENDOR_STAMP_NAME}").is_file()


def test_uninstall_commit_cleanup_failure_never_restores_the_removed_component(
    bench: Bench, monkeypatch: pytest.MonkeyPatch
) -> None:
    assert bench.i.run().ok
    ctl = bench.i.analog
    original = ctl._change_menu_for

    def committed_but_failed(*args: Any, **kwargs: Any) -> tuple[bool, str]:
        ok, msg = original(*args, **kwargs)
        assert ok
        return False, "cleanup failed after commit"

    monkeypatch.setattr(ctl, "_change_menu_for", committed_but_failed)
    monkeypatch.setattr(ctl, "_pending_menu_transaction", lambda: "finish")
    ok, _msg = ctl.uninstall_component("digital")
    assert ok
    found = bench.i.read()
    assert found.installed.components == ("analog",)
    assert not bench.goggles.path(bundle.DEVICE_DIGITAL_HOME).exists()


def test_first_install_uses_the_selected_gs_key(bench: Bench, tmp_path: Any) -> None:
    key = tmp_path / "custom-gs.key"
    key.write_bytes(bytes(range(64)))
    bench.i.cfg.gs_key_path = str(key)
    out = bench.i.run()
    assert out.ok, out.message
    installed = bench.goggles.path(f"{bundle.DEVICE_DIGITAL_HOME}/{bundle.GS_KEY_NAME}")
    assert installed.read_bytes() == bytes(range(64))
    if os.name != "nt":
        assert (installed.stat().st_mode & 0o777) == 0o600
    assert bench.i.read().action == "current"


def test_an_invalid_gs_key_stops_before_anything_is_copied(bench: Bench, tmp_path: Any) -> None:
    key = tmp_path / "short.key"
    key.write_bytes(b"not a wfb key")
    bench.i.cfg.gs_key_path = str(key)
    out = bench.i.run()
    assert not out.ok and "64 bytes" in out.message
    assert not bench.seen and not bench.goggles.pushed


def test_update_keeps_settings_and_reinstalls_nothing_twice(bench: Bench) -> None:
    put_old_install(bench.goggles, menu=True)
    assert bench.i.read().action == "update" or bench.i.read().persist == "off"
    out = bench.i.run()
    assert out.ok, out.message
    assert (bench.goggles.path(bundle.DEVICE_ANALOG_HOME) / "choice.conf").read_text() == "band=F\nch=4\n"
    bench.seen.clear()
    assert bench.i.run().message == "Already up to date." and not bench.seen


def test_a_failed_menu_step_puts_the_old_version_back(bench: Bench) -> None:
    old = put_old_install(bench.goggles, menu=True)
    bench.menu_ok = False
    out = bench.i.run()
    assert (out.ok, out.failed, out.changed, out.undo_pending) == (False, "switch", False, False)
    assert is_old(bench.goggles, old)


def test_a_cable_pulled_during_the_switch_is_reported_and_undone_next_time(bench: Bench) -> None:
    put_old_install(bench.goggles, menu=True)

    def drop(_remove: bool, components: Any = None) -> tuple[bool, str]:
        bench.goggles.online = False
        raise RuntimeError("adb: no devices/emulators found")

    bench.i.analog._change_menu = drop  # type: ignore[method-assign]
    out = bench.i.run()
    assert not out.ok and out.failed == "switch" and out.undo_pending
    bench.goggles.online = True
    assert bench.i.read().action == "repair"
    bench.i.analog._change_menu = bench.change_menu  # type: ignore[method-assign]
    assert bench.i.run().ok
    assert bench.i.read().action == "current"


def test_persistent_root_failure_does_not_undo_analog(bench: Bench) -> None:
    bench.persist_ok = False
    out = bench.i.run()
    assert (out.ok, out.failed, out.changed) == (False, "persist", True)
    g = bench.i.read()
    assert g.installed.state == "same" and g.action == "repair"
    assert [s.key for s in steps(g)] == ["persist"]


@pytest.mark.parametrize("problem", ["battery", "firmware", "running", "driver"])
def test_nothing_changes_when_a_check_fails_first(
    bench: Bench, problem: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    old = put_old_install(bench.goggles, menu=True)
    if problem == "battery":
        bench.goggles.set_battery(22)
    elif problem == "firmware":
        bench.goggles.firmware = "01.00.0800"
    elif problem == "running":
        bench.goggles.path(f"{DEVICE_SCRATCH}/analog-on").touch()
    else:
        monkeypatch.setattr(install, "goggles_on_usb", lambda: "needs_driver")
    out = bench.i.run()
    assert not out.ok and out.failed == "" and not bench.seen and not bench.goggles.pushed
    assert is_old(bench.goggles, old)


def test_a_newer_version_is_never_replaced(bench: Bench) -> None:
    put_old_install(bench.goggles, menu=True)
    info = bench.goggles.path(bundle.DEVICE_COMMON_HOME) / bundle.INFO_NAME
    info.write_text(bundle.install_info_text("99.0.0"))
    out = bench.i.run(reinstall=True)
    assert not out.ok and "newer" in out.message and not bench.goggles.pushed


def test_backup_is_made_once_and_never_replaces_the_stock_copy(
    bench: Bench, monkeypatch: pytest.MonkeyPatch, tmp_path
) -> None:
    made: list[int] = []
    monkeypatch.setattr("openn3display.mod_manager.verify_vendor_backups", lambda _d: (False, "missing"))
    monkeypatch.setattr(
        "openn3display.mod_manager.ModManager.backup_vendor_partitions",
        lambda _self: (made.append(1), (True, "made"))[1],
    )
    assert bench.i.run().ok and made == [1]
    (tmp_path / "backup").mkdir()
    (tmp_path / "backup" / "vendor.img").write_bytes(b"stock")
    out = bench.i.run(reinstall=True)
    assert out.failed == "backup" and "Move it away" in out.message and made == [1]


def test_goggles_without_adb_are_an_error_not_an_empty_install(bench: Bench) -> None:
    bench.goggles.online = False
    with pytest.raises(RuntimeError):
        bench.i.read()
    assert not bench.i.run().ok


# --------------------------------------------------------------- Persistent Root and restart


def test_persistent_root_state_is_read_over_adb_only(bench: Bench, monkeypatch: pytest.MonkeyPatch) -> None:
    dev, g = bench.i.dev, bench.goggles
    monkeypatch.setattr(dev, "run_in_dji_services", lambda *_a, **_k: pytest.fail("restarts ADB"))
    assert dev.persistent_root_state() == "off"
    bench.install_persist()
    assert dev.persistent_root_state() == "restart"
    g.boot("boot-2")
    assert dev.persistent_root_state() == "off"  # it should have run
    scratch = g.path(DEVICE_SCRATCH)
    (scratch / "persist_boot_boot-2.done").mkdir()
    (scratch / "persist.log").touch()
    assert dev.persistent_root_state() == "on"
    g.path(PERSIST_RECORD).unlink()
    assert dev.persistent_root_state() == "older"  # v0.3.4 left no record
    (scratch / "persist.log").unlink()  # uninstalled since
    assert dev.persistent_root_state() == "off"


def test_after_restart_follows_the_goggles(bench: Bench) -> None:
    i, g = bench.i, bench.goggles
    assert i.after_restart("boot-1") == "waiting"
    g.online = False
    assert i.after_restart("boot-1") == "waiting"
    g.online = True
    g.boot("boot-2")
    assert i.after_restart("boot-1") == "starting"
    scratch = g.path(DEVICE_SCRATCH)
    (scratch / "boot_boot-2.done").mkdir()
    (scratch / "menu_supervisor.pid").write_bytes(b"42\n")
    assert i.after_restart("boot-1") == "ready"
    (scratch / "no_menu").touch()
    assert i.after_restart("boot-1") == "no_menu"


# --------------------------------------------------------------- Starts from this PC


def test_a_start_from_the_pc_refreshes_older_files(ctl, goggles: FakeGoggles) -> None:
    put_old_install(goggles)
    assert ctl.refresh_bundle()[0] and ctl.inspect().state == "same"
    goggles.pushed.clear()
    assert ctl.refresh_bundle()[0] and not goggles.pushed


def test_a_start_from_the_pc_leaves_a_menu_install_alone(ctl, goggles: FakeGoggles) -> None:
    put_old_install(goggles, menu=True)
    assert ctl.refresh_bundle()[0] and not goggles.pushed
    (goggles.path(bundle.DEVICE_ANALOG_HOME) / "n3_analog_disp").unlink()
    ok, msg = ctl.refresh_bundle()
    assert not ok and "Repair" in msg


# --------------------------------------------------------------- Command line


def test_cli_shows_the_version_and_updates(
    bench: Bench, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    from openn3display import cli

    put_old_install(bench.goggles, menu=True)
    monkeypatch.setattr(bench.i.dev, "enable_adb_session", lambda: (True, "on"))

    def installer(_cfg: Any, on_log: Any = None, on_step: Any = None) -> Installer:
        bench.i.on_step = on_step
        return bench.i

    monkeypatch.setattr(cli, "Installer", installer)
    monkeypatch.setattr(cli, "load_settings", lambda: StreamConfig())
    assert cli.main(["analog-status"]) == 0
    assert "Older version" in capsys.readouterr().out and not bench.goggles.pushed
    assert cli.main(["analog-update"]) == 0
    out = capsys.readouterr().out
    assert "Check the new files..." in out and "OK: " in out
    assert bench.i.read().action == "current"


def test_every_cli_command_is_reachable_from_the_packaged_app() -> None:
    import re
    from pathlib import Path

    src = Path(install.__file__).parent
    commands = set(re.findall(r'add_parser\("([a-z-]+)"', (src / "cli.py").read_text("utf-8")))
    listed = set(re.findall(r'^\s+"([a-z-]+)",$', (src / "__main__.py").read_text("utf-8"), re.M))
    assert commands <= listed


def test_reinstall_brings_back_a_menu_the_goggles_switched_off(
    goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch, tmp_path: Any
) -> None:
    b = Bench(goggles, monkeypatch, str(tmp_path / "backup"))
    put_old_install(goggles)
    flag = goggles.path("/data/local/tmp/odji/no_menu")
    flag.touch()
    assert b.i.run().ok
    assert not flag.exists()


def _cut_after_vendor_rename(b: Bench) -> None:
    """The new menu is in /vendor, its backups are too, and nobody saw it work."""
    def change(_remove: bool, components: Any = None) -> tuple[bool, str]:
        vendor = b.goggles.path("/vendor")
        for f in list(vendor.iterdir()):
            f.rename(vendor / f".odji_prev_{f.name}")
        put_current_menu(b.goggles)
        return False, "no answer from the USB helper"

    b.i.analog._change_menu = change  # type: ignore[method-assign]


def test_an_update_nobody_saw_work_is_rolled_back_as_a_pair_then_repeated(bench: Bench) -> None:
    old = put_old_install(bench.goggles, menu=True)
    _cut_after_vendor_rename(bench)
    out = bench.i.run()
    assert (out.ok, out.failed, out.undo_pending) == (False, "switch", True)
    g = bench.i.read()
    assert (g.installed.data, g.installed.menu) == ("same", "same")  # still a matching pair
    assert g.action == "repair" and steps(g)

    order: list[str] = []

    def recover() -> tuple[bool, str]:
        vendor = bench.goggles.path("/vendor")
        for f in list(vendor.glob(".odji_prev_*")):
            f.replace(vendor / f.name.removeprefix(".odji_prev_"))
        order.append("vendor back")
        return True, ""

    def change(_remove: bool, components: Any = None) -> tuple[bool, str]:
        order.append("menu")
        return bench.change_menu(False)

    bench.i.analog._recover_menu_transaction = recover  # type: ignore[method-assign]
    stage = bundle.stage_bundle

    def stage_after_undo(dev: Any, **kwargs: Any) -> tuple[bool, str]:
        assert is_old(bench.goggles, old)
        order.append("copy")
        return stage(dev, **kwargs)

    bundle.stage_bundle, undo = stage_after_undo, bundle.stage_bundle
    bench.i.analog._change_menu = change  # type: ignore[method-assign]
    try:
        out = bench.i.run()
    finally:
        bundle.stage_bundle = undo
    assert out.ok, out.message
    assert order == ["vendor back", "copy", "menu"]
    assert bench.i.read().action == "current"


def test_a_verified_menu_stays_when_only_its_cleanup_failed(bench: Bench) -> None:
    from openn3display.analog import MENU_VERIFIED_MARK

    put_old_install(bench.goggles, menu=True)
    _cut_after_vendor_rename(bench)
    cut = bench.i.analog._change_menu

    def verified(remove: bool, components: Any = None) -> tuple[bool, str]:
        bench.goggles.path(MENU_VERIFIED_MARK).touch()
        return cut(remove, components)

    bench.i.analog._change_menu = verified  # type: ignore[method-assign]
    assert not bench.i.run().ok
    assert not bench.goggles.path(bundle.PREV_DIR).exists()
    assert bench.i.read().installed.data == "same"
