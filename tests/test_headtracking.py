# SPDX-License-Identifier: GPL-3.0-or-later
"""Host-side coverage of the pre-log decoder and export tool."""

import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

import pytest

from openn3display.headtracking import iter_samples


FRAME = struct.pack("<BhhB", 0xFF, -32768, 32767, 3)


class ShortReads(io.BytesIO):
    def read(self, size=-1):
        return super().read(min(size, 2))


@pytest.mark.parametrize("stream", [io.BytesIO, ShortReads])
def test_signed_frames_and_clean_eof(stream):
    samples = list(iter_samples(stream(FRAME * 2)))
    assert [(s.yaw_raw, s.pitch_raw, s.mode) for s in samples] == [(-32768, 32767, 3)] * 2
    assert 0 < samples[0].received_monotonic_ns <= samples[1].received_monotonic_ns


@pytest.mark.parametrize(("data", "error"), [
    (b"\x00" + FRAME[1:], "expected 0xFF"),
    (FRAME[:-1], "truncated head-tracking frame"),
])
def test_rejects_bad_frame(data, error):
    with pytest.raises(ValueError, match=error):
        list(iter_samples(ShortReads(data)))


def test_cli_jsonl_from_stdin():
    root = Path(__file__).resolve().parents[1]
    result = subprocess.run(
        [sys.executable, str(root / "tools/read_headtracking.py")],
        input=FRAME * 2, capture_output=True, check=True, timeout=10,
        env={**os.environ, "PYTHONPATH": str(root / "src")},
    )
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(rows) == 2
    for row in rows:
        assert row.pop("received_monotonic_ns") > 0
        assert row == {"yaw_raw": -32768, "pitch_raw": 32767, "mode": 3}
