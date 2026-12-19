# SPDX-License-Identifier: GPL-3.0-or-later
"""Decode a passive copy of pre-log N3 head-tracking frames."""

from dataclasses import dataclass
from struct import Struct
from time import monotonic_ns
from typing import BinaryIO, Iterator


_FRAME = Struct("<BhhB")


@dataclass(frozen=True)
class HeadTrackingSample:
    yaw_raw: int
    pitch_raw: int
    mode: int
    received_monotonic_ns: int


def iter_samples(source: BinaryIO) -> Iterator[HeadTrackingSample]:
    """Read frame-aligned copies of imu_ctrl_msgq messages.

    The producer must supply intact messages without any transport headers.
    The timestamp measures host receipt, including any upstream buffering.
    """
    while True:
        record = source.read(_FRAME.size)
        if not record:
            return
        while len(record) < _FRAME.size:
            chunk = source.read(_FRAME.size - len(record))
            if not chunk:
                raise ValueError("truncated head-tracking frame")
            record += chunk
        received_ns = monotonic_ns()
        marker, yaw, pitch, mode = _FRAME.unpack(record)
        if marker != 0xFF:
            raise ValueError("expected 0xFF at the head-tracking frame boundary")
        yield HeadTrackingSample(yaw, pitch, mode, received_ns)
