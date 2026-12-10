"""Unit tests for the N3 5.8 GHz Sparrow2 Analog FPV module."""

from __future__ import annotations

import pytest

from openn3display.analog import FPV_BANDS, channel_freq_mhz, verify_analog_bundle


def test_channel_freq_mhz() -> None:
    assert channel_freq_mhz("R", 1) == 5658
    assert channel_freq_mhz("r", 5) == 5806
    assert channel_freq_mhz("F", 4) == 5800
    assert len(FPV_BANDS) == 5
    with pytest.raises(ValueError):
        channel_freq_mhz("Z", 1)
    with pytest.raises(ValueError):
        channel_freq_mhz("R", 9)


def test_verify_analog_bundle_sha256() -> None:
    ok, msg = verify_analog_bundle()
    assert ok, msg
    assert "verified" in msg
