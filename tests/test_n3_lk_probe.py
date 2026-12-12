"""Tests for device/analog-sdr/n3_lk_probe.py (offline N3 LK dump analyzer)."""

from __future__ import annotations

import importlib.util
import struct
from pathlib import Path

import pytest

_PROBE_PATH = Path(__file__).resolve().parents[1] / "device" / "analog-sdr" / "n3_lk_probe.py"
_SPEC = importlib.util.spec_from_file_location("n3_lk_probe", _PROBE_PATH)
assert _SPEC is not None and _SPEC.loader is not None
n3_lk_probe = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(n3_lk_probe)


def test_thumb2_bw_roundtrip_forward_and_backward() -> None:
    for src, dst in [
        (0x70001000, 0x70016500),
        (0x70000120, 0x70016000),
        (0x70016500, 0x70001000),
        (0x70004000, 0x70004000),
    ]:
        word = n3_lk_probe.encode_thumb2_bw(src, dst)
        assert n3_lk_probe.decode_thumb2_bw(src, word) == dst


def test_analyze_n3_cp_dump_and_lk_text_parser(tmp_path: Path) -> None:
    # Build a synthetic 96 KiB CP ITCM image with code up to 0x15000 and zeros after.
    buf = bytearray(96 * 1024)
    # Non-zero code filler up to 0x14800
    for i in range(0, 0x14800, 4):
        struct.pack_into("<I", buf, i, 0x46C046C0)  # nop; nop
    # Unique wfi; b .-2 at offset 0x1234 -> 0x70001234
    idle_off = 0x1234
    buf[idle_off : idle_off + 4] = bytes.fromhex("30bffde7")

    res = n3_lk_probe.analyze_n3_cp_dump(bytes(buf), base=0x70000000)
    assert res["cp_idle_wfi"] == 0x70001234
    assert res["cp_hook_load"] % 32 == 0
    assert res["free_tail_bytes"] >= 6912
    assert (
        n3_lk_probe.decode_thumb2_bw(res["cp_idle_wfi"], res["cp_hook_branch_word"])
        == res["cp_hook_load"]
    )
    assert "CP_IDLE_WFI=0x70001234" in res["conf"]
    assert f"CP_HOOK_LOAD=0x{res['cp_hook_load']:08x}" in res["conf"]

    # Also verify CLI with a raw .bin file
    dump_file = tmp_path / "cp.bin"
    out_conf = tmp_path / "n3_cp_offsets.conf"
    dump_file.write_bytes(buf)
    rc = n3_lk_probe.main(["--cp-dump", str(dump_file), "--out-cp", str(out_conf)])
    assert rc == 0
    assert out_conf.read_text(encoding="utf-8") == res["conf"]


def test_analyze_n3_cp_dump_rejects_ambiguous_idle() -> None:
    buf = bytearray(32 * 1024)
    buf[0x100:0x104] = bytes.fromhex("30bffde7")
    buf[0x200:0x204] = bytes.fromhex("30bffde7")
    with pytest.raises(ValueError, match="unique"):
        n3_lk_probe.analyze_n3_cp_dump(bytes(buf))


def test_analyze_n3_l1c_bllk_seize_aligned_and_unaligned() -> None:
    # Case 1: beq.n at 4-byte aligned offset (0x19e8)
    buf = bytearray(0x4000)
    buf[0x19E0:0x19E8] = bytes.fromhex("9bf80000f040c007")
    struct.pack_into("<HH", buf, 0x19E8, 0xD07D, 0x4601)  # beq.n +0x7d; mov r1, r0

    res = n3_lk_probe.analyze_n3_l1c_bllk_seize(bytes(buf), base=0x71040000)
    assert res["beq_addr"] == 0x710419E8
    assert res["seize_addr"] == 0x710419E8
    assert res["seize_orig"] == "4601d07d"
    assert res["seize_patch"] == 0x4601E07D
    assert "SEIZE_ADDR=0x710419e8" in res["conf"]
    assert "SEIZE_ORIG=4601d07d" in res["conf"]
    assert "SEIZE_PATCH=0x4601e07d" in res["conf"]

    # Case 2: beq.n at 2-byte offset (0x19ea) -> patches high halfword of 0x19e8
    buf2 = bytearray(0x4000)
    buf2[0x19E2:0x19EA] = bytes.fromhex("9bf80000f040c007")
    struct.pack_into("<H", buf2, 0x19EA, 0xD065)
    res2 = n3_lk_probe.analyze_n3_l1c_bllk_seize(bytes(buf2), base=0x71040000)
    assert res2["beq_addr"] == 0x710419EA
    assert res2["seize_addr"] == 0x710419E8
    assert res2["seize_orig"] == "d06507c0"
    assert res2["seize_patch"] == 0xE06507C0


def test_parse_lk_dw_text() -> None:
    text = (
        "lk> dw 0x710419e0 4\n"
        "710419e0: 0000f89b 07c040f0 4601d07d 00000000\n"
    )
    base, raw = n3_lk_probe.parse_lk_dw_text(text)
    assert base == 0x710419E0
    res = n3_lk_probe.analyze_n3_l1c_bllk_seize(raw, base=base)
    assert res["seize_addr"] == 0x710419E8
    assert res["seize_patch"] == 0x4601E07D
