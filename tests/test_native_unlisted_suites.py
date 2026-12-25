# SPDX-License-Identifier: GPL-3.0-or-later
"""C test programs that no other pytest file compiled, so neither the local run nor CI ever ran them.

sdr/test_n3_freeze.c   which picture pauses count as a freeze, and what they are blamed on (n3_freeze.h)
sdr/test_n3_field_clock.c when a field ended, by the sample clock (n3_field_clock.h)
sdr/test_n3_log_ring.c log lines handed from the real-time thread to the background writer (n3_log_ring.h)

test_every_c_test_program_is_run_by_pytest keeps the list complete: a new test_*.c that no pytest file
names fails here instead of being silently forgotten.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess

import pytest

REPO = Path(__file__).resolve().parents[1]
SDR = REPO / "device" / "analog-sdr" / "sdr"
SUITES = {
    "n3_field_clock": ([SDR / "test_n3_field_clock.c"], []),
    "n3_freeze": ([SDR / "test_n3_freeze.c"], []),
    "n3_log_ring": ([SDR / "test_n3_log_ring.c"], ["-lpthread"]),
}
# Run by device/pc-display/test_host.sh and test_pc_omx.sh in CI (the c-unit-tests job), not by pytest.
RUN_BY_CI_SCRIPTS = {"test_pc_display.c", "test_pc_omx.c"}


@pytest.mark.parametrize("suite", sorted(SUITES))
def test_native_suite(tmp_path: Path, suite: str) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    sources, libs = SUITES[suite]
    exe = tmp_path / f"test_{suite}.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()  # CI adds ASan + UBSan here
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", *extra, *sources, *libs, "-o", exe], check=True, timeout=90)
    run = subprocess.run([exe], cwd=tmp_path, capture_output=True, text=True, timeout=300 if extra else 120)
    assert run.returncode == 0 and "ALL PASS" in run.stdout, run.stdout + run.stderr


def test_every_c_test_program_is_run_by_pytest() -> None:
    tests_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in (REPO / "tests").glob("*.py"))
    programs = sorted(p for top in ("device", "host") for p in (REPO / top).rglob("test_*.c"))
    assert programs, "no C test programs found"
    forgotten = [p.relative_to(REPO).as_posix() for p in programs
                 if p.name not in RUN_BY_CI_SCRIPTS and p.stem not in tests_text]
    assert forgotten == []
