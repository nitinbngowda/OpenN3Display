"""Unit tests for Annex-B AU framing, NAL analysis, and FFmpeg command generation."""

from __future__ import annotations

from openn3display.config import StreamConfig
from openn3display.streamer import AUD, analyze_au, build_ffmpeg_cmd, split_aus


def test_split_aus_preserves_trailing_partial():
    au1 = AUD + b"\x10\x00\x00\x00\x01\x65\xaa\xbb"
    au2 = AUD + b"\x10\x00\x00\x00\x01\x41\xcc"
    partial = AUD + b"\x10\x00\x00"
    buf = bytearray(b"junk" + au1 + au2 + partial)

    out = split_aus(buf)
    assert out == [au1, au2]
    assert bytes(buf) == partial


def test_split_aus_bounds_junk_and_flushes_final_au():
    junk = bytearray(b"X" * 10000)
    assert split_aus(junk) == []
    assert len(junk) == 4  # bounded to potential split start-code tail

    final_au = AUD + b"\x10\x00\x00\x00\x01\x41\xde\xad"
    buf = bytearray(final_au)
    assert split_aus(buf, flush=False) == []
    assert split_aus(buf, flush=True) == [final_au]
    assert len(buf) == 0


def test_analyze_au_idr_and_p_frame():
    idr = AUD + b"\x10" + b"\x00\x00\x00\x01\x67\x42" + b"\x00\x00\x00\x01\x68\xce" + b"\x00\x00\x00\x01\x65\x88"
    p_frame = AUD + b"\x10" + b"\x00\x00\x00\x01\x41\x9a"
    assert analyze_au(idr) == (5, 1)
    assert analyze_au(p_frame) == (1, 0)


def test_build_ffmpeg_cmd_modes():
    for mode, expected_token in (
        ("d3d11-nvenc", "scale_cuda=1920:1080:format=nv12"),
        ("nvenc-cpu", "yuv420p"),
        ("qsv-zc", "hwmap=derive_device=qsv:extra_hw_frames=16"),
        ("testsrc2", "testsrc2=size=1920x1080:rate=60,format=nv12"),
    ):
        cfg = StreamConfig(encoder_mode=mode)  # type: ignore[arg-type]
        cmd = build_ffmpeg_cmd(cfg, ffmpeg_exe="ffmpeg")
        assert cmd[0] == "ffmpeg"
        assert "-fps_mode" in cmd and "vfr" in cmd
        assert any(expected_token in arg for arg in cmd), f"{expected_token} missing in {cmd}"
