# SPDX-License-Identifier: GPL-3.0-or-later
"""Linux-port behaviour of the DUML/ADB and USB-network paths (device.py)."""

from __future__ import annotations

import subprocess
import sys
import types

import pytest

from openn3display.config import StreamConfig
from openn3display.device import RNDIS_HOST_IP, DeviceController


def _stub_duml(monkeypatch: pytest.MonkeyPatch, tmp_path) -> None:
    """Make run_in_dji_services reach the DUML call with stub USB/helper modules."""
    tools = tmp_path / "tools" / "root"
    tools.mkdir(parents=True)
    (tools / "vendor_push.py").write_text("# stub\n", encoding="utf-8")
    fake_vp = types.ModuleType("vendor_push")
    fake_vp.rce_cmd = lambda _cmd, timeout=45.0: (0, "", "")  # type: ignore[attr-defined]
    fake_libusb = types.ModuleType("libusb_package")
    fake_libusb.get_libusb1_backend = lambda: "stub"  # type: ignore[attr-defined]
    fake_usb = types.ModuleType("usb")
    fake_usb_core = types.ModuleType("usb.core")
    fake_usb_core.find = lambda *a, **kw: None  # type: ignore[attr-defined]
    fake_usb.core = fake_usb_core  # type: ignore[attr-defined]
    for name, mod in [("vendor_push", fake_vp), ("libusb_package", fake_libusb),
                      ("usb", fake_usb), ("usb.core", fake_usb_core)]:
        monkeypatch.setitem(sys.modules, name, mod)
    monkeypatch.setattr("openn3display.device.find_opendji_root", lambda _p="": tmp_path)
    from openn3display.package_check import REQUIRED
    for rel in REQUIRED:
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(b"# fixture")


def test_duml_does_not_cycle_adb_server_on_linux(monkeypatch: pytest.MonkeyPatch, tmp_path) -> None:
    """On Linux adb and DUML are separate USB interfaces: cycling the adb server wedges it offline."""
    monkeypatch.setattr("openn3display.device.sys.platform", "linux")
    _stub_duml(monkeypatch, tmp_path)
    dev = DeviceController(StreamConfig())
    calls: list[tuple[str, ...]] = []
    monkeypatch.setattr(dev, "adb", lambda *a, **k: calls.append(a) or  # type: ignore[method-assign]
                        subprocess.CompletedProcess(["adb"], 0, "device\n", ""))
    sleeps: list[float] = []
    monkeypatch.setattr("openn3display.device.time.sleep", lambda s: sleeps.append(s))

    rc, err = dev.run_in_dji_services("echo ok")
    assert (rc, err) == (0, "")
    assert ("kill-server",) not in calls and ("start-server",) not in calls
    from openn3display.device import _DUML_SETTLE_SEC
    assert _DUML_SETTLE_SEC in sleeps  # the settle that the adb-cycle used to supply


def test_wait_for_adb_ready_kicks_an_offline_transport(monkeypatch: pytest.MonkeyPatch) -> None:
    dev = DeviceController(StreamConfig())
    calls: list[tuple[str, ...]] = []
    states = iter(["", "device\n"])  # first poll: not answering; then ready

    def fake_adb(*args: str, timeout: float = 20.0):
        calls.append(args)
        out = next(states, "device\n") if args == ("get-state",) else ""
        return subprocess.CompletedProcess(["adb"], 0, out, "")

    monkeypatch.setattr(dev, "adb", fake_adb)  # type: ignore[method-assign]
    monkeypatch.setattr("openn3display.device.time.sleep", lambda *_: None)
    assert dev.wait_for_adb_ready(timeout=5.0)
    assert ("reconnect", "offline") in calls


def test_assign_static_ip_uses_nmcli_on_linux(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr("openn3display.device.sys.platform", "linux")
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "detect_windows_rndis_adapter", lambda: "enp0s20f0u5")
    monkeypatch.setattr(dev, "windows_rndis_has_static_ip", lambda name, ip=RNDIS_HOST_IP: True)
    seen: list[list[str]] = []
    monkeypatch.setattr(dev, "_run", lambda cmd, timeout=10.0:  # type: ignore[method-assign]
                        seen.append(list(cmd)) or subprocess.CompletedProcess(cmd, 0, "", ""))
    ok, msg = dev.assign_windows_rndis_ip()
    assert ok and "enp0s20f0u5" in msg
    assert all(c[0] == "nmcli" for c in seen)  # no sudo/ip-addr fallback needed
    assert any("add" in c and f"{RNDIS_HOST_IP}/24" in c for c in seen)  # creates the static profile
    assert any("up" in c for c in seen)  # and activates it (works even when the link is disconnected)


def test_goggles_on_usb_detects_presence_on_linux(monkeypatch: pytest.MonkeyPatch) -> None:
    from openn3display import usb_state

    monkeypatch.setattr("openn3display.usb_state.sys.platform", "linux")
    monkeypatch.setattr(usb_state, "_goggles_present_linux", lambda: True)
    assert usb_state.goggles_on_usb() == "ready"  # present => GUI offers "Turn on" ADB
    monkeypatch.setattr(usb_state, "_goggles_present_linux", lambda: False)
    assert usb_state.goggles_on_usb() == "absent"


def test_restore_dhcp_uses_nmcli_reapply_on_linux(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr("openn3display.device.sys.platform", "linux")
    dev = DeviceController(StreamConfig())
    monkeypatch.setattr(dev, "detect_windows_rndis_adapter", lambda: "enp0s20f0u5")
    monkeypatch.setattr(dev, "windows_rndis_has_static_ip", lambda name, ip=RNDIS_HOST_IP: True)
    seen: list[list[str]] = []
    monkeypatch.setattr(dev, "_run", lambda cmd, timeout=10.0:  # type: ignore[method-assign]
                        seen.append(list(cmd)) or subprocess.CompletedProcess(cmd, 0, "", ""))
    ok, _msg = dev.restore_windows_rndis_dhcp()
    assert ok and any(c[0] == "nmcli" and "delete" in c for c in seen)
