# SPDX-License-Identifier: GPL-3.0-or-later
"""Safe install and update of the Analog files: staging, swap, undo and comparison."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import stat
import shutil

import pytest

from fake_goggles import FakeGoggles
from openn3display import analog as analog_mod
from openn3display import bundle
from openn3display.analog import MENU_FILES, VENDOR_STAMP_NAME, AnalogController, analog_stamp_text
from openn3display.config import StreamConfig
from openn3display.paths import bundled_analog_dir

HOME = bundle.DEVICE_ANALOG_HOME
COMMON_HOME = bundle.DEVICE_COMMON_HOME
DIGITAL_HOME = bundle.DEVICE_DIGITAL_HOME


def put_old_install(goggles: FakeGoggles, *, menu: bool = False) -> dict[str, bytes]:
    """An older version in the separated component layout."""
    old: dict[str, bytes] = {}
    for component, names in bundle.COMPONENT_FILES.items():
        home = goggles.path(bundle.DEVICE_COMPONENT_HOME[component])
        home.mkdir(parents=True, exist_ok=True)
        for name in names:
            data = f"old {component}/{name}".encode()
            (home / name).write_bytes(data)
            old[f"{component}/{name}"] = data
    (goggles.path(HOME) / "choice.conf").write_text("band=F\nch=4\n")
    (goggles.path(HOME) / "analog.conf").write_text("preset=1\n")
    goggles.path(bundle.BOOT_HOOK).write_bytes(b"old hook\n")
    if menu:
        body_parts = []
        for src, dst in bundle.VENDOR_FILES.items():
            component = bundle.vendor_source_component(src)
            data = old[f"{component}/{src}"]
            goggles.path(f"/vendor/{dst}").write_bytes(data)
            body_parts.append(f"{src}={hashlib.sha256(data).hexdigest()}\n")
        body = "".join(body_parts)
        stamp = f"format=1\nset={hashlib.sha256(body.encode()).hexdigest()}\n{body}"
        goggles.path(f"/vendor/{VENDOR_STAMP_NAME}").write_bytes(stamp.encode())
    return old


def put_current_menu(goggles: FakeGoggles) -> None:
    for src, dst in bundle.VENDOR_FILES.items():
        shutil.copyfile(bundled_analog_dir() / src, goggles.path(f"/vendor/{dst}"))
    goggles.path(f"/vendor/{VENDOR_STAMP_NAME}").write_bytes(analog_stamp_text().encode("ascii"))


def is_old(goggles: FakeGoggles, old: dict[str, bytes]) -> bool:
    return (
        all(goggles.path(f"/data/dji/{name}").read_bytes() == data for name, data in old.items())
        and goggles.path(bundle.BOOT_HOOK).read_bytes() == b"old hook\n"
        and not goggles.path(bundle.PREV_DIR).exists()
    )


def test_first_install_puts_every_file_in_place(ctl: AnalogController, goggles: FakeGoggles) -> None:
    assert ctl.inspect().state == "none"
    ok, msg = ctl.install_bundle()
    assert ok, msg
    found = ctl.inspect()
    assert (found.state, found.data, found.menu) == ("same", "same", "none")
    assert found.version == bundle.__version__
    assert not goggles.path(bundle.PREV_DIR).exists() and not goggles.path(bundle.STAGE_DIR).exists()
    assert goggles.path("/data/local/tmp/odji/s2_sdr_daemon").is_file()


def test_update_replaces_files_and_keeps_the_saved_settings(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_old_install(goggles)
    assert ctl.inspect().state == "older"
    ok, msg = ctl.install_bundle()
    assert ok, msg
    assert ctl.inspect().state == "same"
    assert (goggles.path(HOME) / "choice.conf").read_text() == "band=F\nch=4\n"
    assert (goggles.path(HOME) / "analog.conf").read_text() == "preset=1\n"


def test_files_are_never_pushed_over_the_installed_version(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_old_install(goggles)
    assert ctl.install_bundle()[0]
    assert goggles.pushed and all(p.startswith(f"{bundle.STAGE_DIR}/") for p in goggles.pushed)


@pytest.mark.parametrize("moment", ["push", "sha256sum die_probe", "trap 'undo; exit 1'"])
def test_a_cut_before_the_swap_leaves_the_old_version_alone(
    ctl: AnalogController, goggles: FakeGoggles, moment: str
) -> None:
    old = put_old_install(goggles)
    goggles.cut_on = lambda c: moment in c
    assert not ctl.install_bundle()[0]
    assert is_old(goggles, old)


def test_a_file_that_arrives_damaged_stops_the_update(
    ctl: AnalogController, goggles: FakeGoggles, monkeypatch: pytest.MonkeyPatch
) -> None:
    old = put_old_install(goggles)

    def adb(*args: str, timeout: float = 20.0):
        r = goggles.adb(*args, timeout=timeout)
        if args[0] == "push" and args[2].endswith("/s2_sdr_daemon"):
            goggles.path(args[2]).write_bytes(b"cut short")
        return r

    monkeypatch.setattr(ctl.dev, "adb", adb)
    ok, msg = ctl.install_bundle()
    assert not ok and "s2_sdr_daemon" in msg
    assert is_old(goggles, old)


def test_undo_restores_the_old_version_after_the_swap(ctl: AnalogController, goggles: FakeGoggles) -> None:
    old = put_old_install(goggles)
    assert bundle.stage_bundle(ctl.dev)[0]
    assert ctl.swap_bundle()[0]
    (goggles.path(HOME) / "choice.conf").write_text("band=R\n")  # changed on the goggles meanwhile
    assert ctl.undo_bundle()[0]
    assert is_old(goggles, old)
    assert (goggles.path(HOME) / "choice.conf").read_text() == "band=R\n"


def test_undo_of_a_first_install_leaves_nothing_behind(ctl: AnalogController, goggles: FakeGoggles) -> None:
    assert bundle.stage_bundle(ctl.dev)[0]
    assert ctl.swap_bundle()[0]
    assert ctl.undo_bundle()[0]
    assert not any(goggles.path(p).exists() for p in (HOME, COMMON_HOME, DIGITAL_HOME))
    assert not goggles.path(bundle.BOOT_HOOK).exists()
    assert ctl.undo_bundle()[0]  # nothing to undo is fine


def test_a_rename_that_fails_halfway_is_undone_on_the_goggles(goggles: FakeGoggles) -> None:
    old = put_old_install(goggles)
    assert bundle.stage_bundle(goggles)[0]
    needle = 'mv -f ".components_new/analog/n3_analog_disp" "analog/n3_analog_disp" || exit 1\n'
    broken = bundle.SWAP_SCRIPT.replace(needle, "exit 1\n" + needle)
    assert broken != bundle.SWAP_SCRIPT
    assert goggles.shell(broken).returncode == 1
    assert is_old(goggles, old)


def test_the_next_install_undoes_an_unfinished_one_first(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_old_install(goggles, menu=True)
    assert bundle.stage_bundle(ctl.dev)[0]
    assert ctl.swap_bundle()[0]  # the cable goes out here: new /data files, old menu
    found = ctl.inspect()
    assert found.interrupted and found.state == "damaged"
    assert ctl.install_bundle()[0]
    assert not ctl.inspect().interrupted
    assert (goggles.path(HOME) / "choice.conf").read_text() == "band=F\nch=4\n"


def test_an_install_that_only_missed_its_cleanup_is_kept(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_old_install(goggles, menu=True)
    assert bundle.stage_bundle(ctl.dev)[0]
    assert ctl.swap_bundle()[0]
    put_current_menu(goggles)
    found = ctl.inspect()
    assert (found.data, found.menu, found.interrupted) == ("same", "same", True)
    assert ctl.undo_unfinished_install()[0]
    assert ctl.inspect().data == "same" and not goggles.path(bundle.PREV_DIR).exists()


def test_a_full_goggles_storage_is_refused(ctl: AnalogController, monkeypatch: pytest.MonkeyPatch) -> None:
    real = ctl.dev.shell
    monkeypatch.setattr(
        ctl.dev, "shell",
        lambda c, timeout=20.0: real("echo fs 100 95 4096 99% /data") if c.startswith("df ") else real(c, timeout),
    )
    ok, msg = ctl.install_bundle()
    assert not ok and "free space" in msg


# ------------------------------------------------------------------- what is installed


def test_missing_core_file_means_damaged(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_old_install(goggles)
    (goggles.path(HOME) / "n3_analog_disp").unlink()
    found = ctl.inspect()
    assert found.state == "damaged" and "n3_analog_disp" in found.detail


def test_changed_file_is_damaged_only_if_the_installed_version_disagrees(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    assert ctl.install_bundle()[0]
    (goggles.path(HOME) / "s2_rf_switch.sh").write_bytes(b"half a file")
    assert ctl.inspect().state == "damaged"


def test_older_menu_asks_for_an_update(ctl: AnalogController, goggles: FakeGoggles) -> None:
    assert ctl.install_bundle()[0]
    put_old_install(goggles, menu=True)
    assert ctl.install_bundle()[0]
    found = ctl.inspect()
    assert (found.data, found.menu, found.state) == ("same", "older", "older")


def test_menu_without_the_analog_files_is_damaged(ctl: AnalogController, goggles: FakeGoggles) -> None:
    put_current_menu(goggles)
    assert ctl.inspect().state == "damaged"


def test_older_boot_hook_counts_only_with_the_menu(ctl: AnalogController, goggles: FakeGoggles) -> None:
    assert ctl.install_bundle()[0]
    goggles.path(bundle.BOOT_HOOK).write_bytes(b"old hook\n")
    assert ctl.inspect().state == "same"
    put_current_menu(goggles)
    assert ctl.inspect().state == "older"


@pytest.mark.parametrize(
    ("version", "state"), [("99.0.0", "newer"), ("0.0.1", "older"), (bundle.__version__, "damaged")]
)
def test_a_newer_version_is_recognised(
    ctl: AnalogController, goggles: FakeGoggles, version: str, state: str
) -> None:
    put_old_install(goggles)
    (goggles.path(COMMON_HOME) / bundle.INFO_NAME).write_text(bundle.install_info_text(version))
    assert ctl.inspect().state == state


def test_unreadable_goggles_are_never_reported_as_empty(ctl: AnalogController, goggles: FakeGoggles) -> None:
    goggles.online = False
    with pytest.raises(RuntimeError, match="Could not read"):
        ctl.inspect()
    assert VENDOR_STAMP_NAME in MENU_FILES.values()


def test_read_gs_key_requires_exactly_64_bytes(tmp_path: Path) -> None:
    key = tmp_path / "gs.key"
    key.write_bytes(bytes(range(64)))
    assert bundle.read_gs_key(key) == bytes(range(64))
    key.write_bytes(b"short")
    with pytest.raises(ValueError, match="exactly 64 bytes"):
        bundle.read_gs_key(key)
    with pytest.raises(ValueError, match="Could not read"):
        bundle.read_gs_key(tmp_path / "missing.key")


def test_custom_gs_key_is_verified_and_not_marked_damaged(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    custom = bytes(range(64))
    assert bundle.stage_bundle(ctl.dev, components=("digital",), gs_key=custom)[0]
    assert bundle.verify_stage(ctl.dev, components=("digital",), gs_key=custom)[0]
    assert not bundle.verify_stage(ctl.dev, components=("digital",), gs_key=bytes(64))[0]
    assert ctl.swap_bundle(components=("digital",))[0]
    installed = goggles.path(f"{DIGITAL_HOME}/{bundle.GS_KEY_NAME}")
    assert installed.read_bytes() == custom
    if os.name != "nt":
        assert stat.S_IMODE(installed.stat().st_mode) == 0o600
    assert ctl.inspect().state == "same"


def test_install_gs_key_replaces_atomically_and_rejects_wrong_size(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    assert ctl.install_bundle()[0]
    installed = goggles.path(f"{DIGITAL_HOME}/{bundle.GS_KEY_NAME}")
    original = installed.read_bytes()
    custom = bytes(reversed(range(64)))
    ok, _msg = ctl.install_gs_key(custom)
    assert ok and installed.read_bytes() == custom
    if os.name != "nt":
        assert stat.S_IMODE(installed.stat().st_mode) == 0o600
    ok, msg = ctl.install_gs_key(b"too short")
    assert not ok and "64 bytes" in msg and installed.read_bytes() == custom
    assert original != custom


def test_installing_one_feature_leaves_the_other_feature_alone(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    ok, msg = ctl.install_bundle(components=("digital",))
    assert ok, msg
    found = ctl.inspect()
    assert (found.analog, found.digital, found.common, found.menu) == ("none", "same", "same", "none")
    assert not goggles.path(HOME).exists()
    assert (goggles.path(DIGITAL_HOME) / "n3_openipc_rx").is_file()

    ok, msg = ctl.install_bundle(components=("analog",))
    assert ok, msg
    found = ctl.inspect()
    assert (found.analog, found.digital, found.common, found.menu) == ("same", "same", "same", "none")
    assert (goggles.path(HOME) / "n3_analog_disp").is_file()
    assert (goggles.path(DIGITAL_HOME) / "n3_openipc_rx").is_file()


def test_component_versions_are_read_separately() -> None:
    text = bundle.install_info_text(
        version="0.4.0",
        analog=True,
        digital=True,
        analog_version="0.3.0",
        digital_version="0.5.0",
    )
    assert analog_mod._parse_install_versions(text) == {
        "analog": "0.3.0",
        "digital": "0.5.0",
    }


def test_an_explicit_empty_component_version_does_not_fall_back_to_the_old_one() -> None:
    text = bundle.install_info_text(
        version="0.4.0",
        analog=True,
        digital=True,
        analog_version="",
        digital_version="0.4.0",
    )
    assert analog_mod._parse_install_versions(text) == {
        "analog": "",
        "digital": "0.4.0",
    }


def test_component_version_helpers_do_not_borrow_the_sibling(
    ctl: AnalogController, goggles: FakeGoggles
) -> None:
    assert ctl.install_bundle()[0]
    info = goggles.path(f"{COMMON_HOME}/{bundle.INFO_NAME}")
    info.write_text(
        bundle.install_info_text(
            version="0.4.0",
            analog=True,
            digital=True,
            analog_version="0.4.0",
            digital_version="99.0.0",
        )
    )
    found = ctl.inspect()
    assert found.component_version("analog") == "0.4.0"
    assert found.component_version("digital") == "99.0.0"
    assert not found.component_newer("analog")
    assert found.component_newer("digital")
