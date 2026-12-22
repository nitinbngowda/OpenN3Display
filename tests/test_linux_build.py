# SPDX-License-Identifier: GPL-3.0-or-later
"""The Linux build script and container follow the same contract as the PowerShell build."""

from __future__ import annotations

import re
from pathlib import Path

from openn3display.analog import MENU_BINARIES

REPO = Path(__file__).resolve().parents[1]
SH = REPO / "tools" / "build_analog_linux.sh"
PS = REPO / "device" / "analog-sdr" / "build_userspace.ps1"
CONTAINERFILE = REPO / "containers" / "linux-build" / "Containerfile"


def test_shell_build_has_spdx_and_lf() -> None:
    data = SH.read_bytes()
    assert data.startswith(b"#!/usr/bin/env bash\n# SPDX-License-Identifier: GPL-3.0-or-later\n")
    assert b"\r" not in data


def test_shell_build_stamp_lists_the_menu_binaries() -> None:
    text = SH.read_text()
    match = re.search(r"for name in ([^;]+); do\n(?:.*\n){0,3}\s+\[ -f \"\$out/\$name\" \] \|\| die \"missing", text)
    assert match, "analog.stamp loop not found in build_analog_linux.sh"
    assert match.group(1).split() == sorted(MENU_BINARIES)


def test_container_pins_the_powershell_ndk_version() -> None:
    ps = PS.read_text()
    sh = SH.read_text()
    container = CONTAINERFILE.read_text()
    version = re.search(r"ndk\\(\d+\.\d+\.\d+)", ps)
    assert version, "NDK version not found in build_userspace.ps1"
    want = version.group(1)
    assert f"ARG NDK_VERSION={want}" in container
    assert f"ndk/{want}" in sh
