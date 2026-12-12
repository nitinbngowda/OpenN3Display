#!/usr/bin/env python3
"""Offline analyzer & config generator for DJI Goggles N3 Sparrow2 LK dumps.

Parses raw binary or LK ``dw`` text dumps of Sparrow2's decrypted memory
regions (captured during the LK fastboot window before ``dsp.img`` boots):

1. **CP ITCM (``0x70000000``)** -> generates ``n3_cp_offsets.conf`` for the
   optional 624 MHz CP ``15.36 MSPS`` dual-antenna DSP offload hook:
   - Locates the unique ``wfi; b .-2`` idle loop (``30 bf fd e7``, LE word
     ``0xe7fdbf30``).
   - Finds a 32-byte aligned free ITCM tail region (>= 6912 bytes of ``0x00``
     or ``0xff``).
   - Encodes and round-trip verifies the Thumb-2 ``b.w`` branch word.

2. **L1C ``l1c_bllk`` (``0x71000000`` / ``0x71040000``)** -> generates
   ``n3_seize_patch.conf`` for the optional 1-halfword 6 ms seize-gate fix:
   - Locates ``ldrb.w r0,[fp]; lsrs r0,r6; lsls r0,r0,#31; beq.n <skip>``
     (bytes ``9b f8 00 00 f0 40 c0 07 <imm8> d0``).
   - Computes the 4-byte aligned ``mw`` address, expected ``dw`` word
     (``SEIZE_ORIG``), and patched word (``SEIZE_PATCH`` changing ``beq.n``
     ``0xd0xx`` -> unconditional ``b.n`` ``0xe0xx``).

Both generated ``.conf`` files are consumed by ``s2_rf_switch.sh`` only after
exact ``dw`` pre-verification in LK, so an address mismatch is always a safe
no-op.

License: MIT (OpenN3Display)
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from pathlib import Path
from typing import Any

# Little-endian Thumb-2 bytes for: wfi (0xbf30); b.n .-2 (0xe7fd)
CP_IDLE_WFI_PATTERN = bytes.fromhex("30bffde7")

# Little-endian Thumb-2 bytes for:
#   f89b 000x  ldrb.w r0, [fp, #imm]  (G3 uses #0 -> 9bf80000; N3 01.00.0900 uses #1 -> 9bf80100)
#   40f0       lsrs   r0, r6
#   07c0       lsls   r0, r0, #31
L1C_SEIZE_SUFFIX = bytes.fromhex("f040c007")
L1C_LDRB_FP_PREFIX = bytes.fromhex("9bf8")

_LK_DW_LINE_RE = re.compile(
    r"^\s*(?:0x)?([0-9a-fA-F]{8})\s*:\s*((?:[0-9a-fA-F]{8}\s*)+)"
)


def encode_thumb2_bw(src_addr: int, dst_addr: int) -> int:
    """Encode a Thumb-2 unconditional ``b.w`` (T4) from *src_addr* to *dst_addr*.

    Returns the 32-bit little-endian word suitable for LK ``mw <src> <word>``
    (``(hw2 << 16) | hw1``).
    """
    if (src_addr & 1) or (dst_addr & 1):
        raise ValueError("Thumb-2 addresses must be 2-byte aligned")
    offset = dst_addr - (src_addr + 4)
    if offset < -(1 << 24) or offset > ((1 << 24) - 2):
        raise ValueError(f"b.w target out of +/-16 MiB range: {offset:#x}")

    s = (offset >> 24) & 1
    i1 = (offset >> 23) & 1
    i2 = (offset >> 22) & 1
    j1 = (~(i1 ^ s)) & 1
    j2 = (~(i2 ^ s)) & 1
    imm10 = (offset >> 12) & 0x3FF
    imm11 = (offset >> 1) & 0x7FF

    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = 0x9000 | (j1 << 13) | (j2 << 11) | imm11
    return (hw2 << 16) | hw1


def decode_thumb2_bw(src_addr: int, word: int) -> int:
    """Decode a 32-bit little-endian Thumb-2 ``b.w`` (T4) word back to target."""
    hw1 = word & 0xFFFF
    hw2 = (word >> 16) & 0xFFFF
    if (hw1 & 0xF800) != 0xF000 or (hw2 & 0xD000) != 0x9000:
        raise ValueError(f"Not a Thumb-2 T4 b.w instruction: {word:#010x}")

    s = (hw1 >> 10) & 1
    imm10 = hw1 & 0x3FF
    j1 = (hw2 >> 13) & 1
    j2 = (hw2 >> 11) & 1
    imm11 = hw2 & 0x7FF

    i1 = (~(j1 ^ s)) & 1
    i2 = (~(j2 ^ s)) & 1
    imm25 = (s << 24) | (i1 << 23) | (i2 << 22) | (imm10 << 12) | (imm11 << 1)
    if s:
        imm25 -= 1 << 25
    return src_addr + 4 + imm25


MAX_LK_DUMP_SPAN_BYTES = 16 * 1024 * 1024  # 16 MiB cap (Sparrow2 CP ITCM is 512 KiB, L1C < 1 MiB)


def parse_lk_dw_text(text: str) -> tuple[int, bytes]:
    """Parse an LK ``dw <addr> <count>`` text dump into ``(base_addr, bytes)``."""
    words: dict[int, int] = {}
    for line in text.splitlines():
        m = _LK_DW_LINE_RE.match(line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        hex_words = m.group(2).split()
        for idx, hw in enumerate(hex_words):
            words[addr + idx * 4] = int(hw, 16)
    if not words:
        raise ValueError("No LK dw hex lines found in input text")

    base = min(words)
    end = max(words) + 4
    span = end - base
    if span <= 0 or span > MAX_LK_DUMP_SPAN_BYTES:
        raise ValueError(
            f"LK dump address span {span:#x} bytes exceeds safety limit "
            f"({MAX_LK_DUMP_SPAN_BYTES:#x} bytes; base={base:#010x}, end={end:#010x})"
        )
    buf = bytearray(span)
    for addr, val in words.items():
        struct.pack_into("<I", buf, addr - base, val)
    return base, bytes(buf)


def load_dump(path: Path, default_base: int) -> tuple[int, bytes]:
    """Load either a raw ``.bin`` dump or an LK ``dw`` text capture."""
    raw = path.read_bytes()
    # Heuristic: if the file looks like ASCII text containing LK dw lines, parse it.
    if b"\x00" not in raw[:512]:
        try:
            text = raw.decode("utf-8")
            return parse_lk_dw_text(text)
        except (UnicodeDecodeError, ValueError):
            pass
    return default_base, raw


def _find_free_tail(data: bytes, base: int, min_free_bytes: int, align: int = 32) -> tuple[int, int]:
    """Find a free zero/0xFF tail at the end of *data* (aligned up to *align*)."""
    # Walk backward from the end over 0x00 or 0xFF padding bytes.
    idx = len(data)
    while idx > 0 and data[idx - 1] in (0x00, 0xFF):
        idx -= 1
    # Leave a small 64-byte guard gap after the last non-zero byte.
    start_off = ((idx + 64 + align - 1) // align) * align
    avail = len(data) - start_off
    if avail < min_free_bytes:
        raise ValueError(
            f"Insufficient free CP ITCM tail: {avail} B available, need >= {min_free_bytes} B"
        )
    return base + start_off, avail


def analyze_n3_cp_dump(
    data: bytes,
    base: int = 0x70000000,
    min_free_bytes: int = 6912,
) -> dict[str, Any]:
    """Locate N3 CP ``wfi; b .-2`` idle loop and free ITCM hook load address."""
    matches: list[int] = []
    pos = 0
    while True:
        found = data.find(CP_IDLE_WFI_PATTERN, pos)
        if found < 0:
            break
        if (found & 3) == 0:
            matches.append(base + found)
        pos = found + 2

    if not matches:
        raise ValueError("CP idle loop pattern (30bffde7 / wfi; b .-2) not found")
    if len(matches) > 1:
        addrs = ", ".join(f"{a:#010x}" for a in matches)
        raise ValueError(f"Expected unique CP idle loop, found {len(matches)}: {addrs}")

    idle_addr = matches[0]
    hook_load, free_bytes = _find_free_tail(data, base, min_free_bytes=min_free_bytes)
    branch_word = encode_thumb2_bw(idle_addr, hook_load)
    if decode_thumb2_bw(idle_addr, branch_word) != hook_load:
        raise RuntimeError("Thumb-2 b.w round-trip verification failed")

    conf = (
        "# Generated by n3_lk_probe.py — verified against N3 CP ITCM dump\n"
        f"CP_IDLE_WFI=0x{idle_addr:08x}\n"
        f"CP_HOOK_LOAD=0x{hook_load:08x}\n"
        f"CP_HOOK_BRANCH_WORD=0x{branch_word:08x}\n"
    )
    return {
        "cp_idle_wfi": idle_addr,
        "cp_hook_load": hook_load,
        "cp_hook_branch_word": branch_word,
        "free_tail_bytes": free_bytes,
        "conf": conf,
    }


def analyze_n3_l1c_bllk_seize(
    data: bytes,
    base: int = 0x71000000,
) -> dict[str, Any]:
    """Locate the N3 ``l1c_bllk`` per-slot 6 ms seize-gate ``beq.n`` instruction."""
    hits: list[dict[str, Any]] = []
    pos = 0
    while True:
        found = data.find(L1C_SEIZE_SUFFIX, pos)
        if found < 0:
            break
        # Verify preceding 4 bytes are ldrb.w r0, [fp, #imm12] (9b f8 xx 00)
        if found >= 4 and data[found - 4 : found - 2] == L1C_LDRB_FP_PREFIX and data[found - 1] == 0x00:
            beq_off = found + len(L1C_SEIZE_SUFFIX)
            if beq_off + 2 <= len(data):
                beq_hw = struct.unpack_from("<H", data, beq_off)[0]
                if (beq_hw & 0xFF00) == 0xD000:
                    b_uncond_hw = (beq_hw & 0x00FF) | 0xE000
                    word_off = beq_off & ~3
                    if word_off + 4 <= len(data):
                        orig_word = struct.unpack_from("<I", data, word_off)[0]
                        if (beq_off & 3) == 0:
                            patch_word = (orig_word & 0xFFFF0000) | b_uncond_hw
                        else:
                            patch_word = (orig_word & 0x0000FFFF) | (b_uncond_hw << 16)
                        seize_addr = base + word_off
                        hits.append(
                            {
                                "beq_addr": base + beq_off,
                                "seize_addr": seize_addr,
                                "orig_hw": beq_hw,
                                "patch_hw": b_uncond_hw,
                                "seize_orig": f"{orig_word:08x}",
                                "seize_patch": patch_word,
                            }
                        )
        pos = found + 2

    if not hits:
        raise ValueError("l1c_bllk 6 ms seize-gate signature not found")
    if len(hits) > 1:
        addrs = ", ".join(f"{h['beq_addr']:#010x}" for h in hits)
        raise ValueError(f"Expected unique seize-gate signature, found {len(hits)}: {addrs}")

    hit = hits[0]
    hit["conf"] = (
        "# Generated by n3_lk_probe.py — verified against N3 l1c_bllk dump\n"
        f"SEIZE_ADDR=0x{hit['seize_addr']:08x}\n"
        f"SEIZE_ORIG={hit['seize_orig']}\n"
        f"SEIZE_PATCH=0x{hit['seize_patch']:08x}\n"
    )
    return hit


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Analyze DJI Goggles N3 Sparrow2 LK dumps and generate verified .conf files."
    )
    parser.add_argument("--cp-dump", type=Path, help="Path to CP ITCM raw .bin or LK dw text dump")
    parser.add_argument(
        "--cp-base",
        type=lambda s: int(s, 0),
        default=0x70000000,
        help="Base address for raw CP ITCM binary dump (default: 0x70000000)",
    )
    parser.add_argument("--out-cp", type=Path, help="Output path for n3_cp_offsets.conf")
    parser.add_argument("--l1c-dump", type=Path, help="Path to l1c_bllk raw .bin or LK dw text dump")
    parser.add_argument(
        "--l1c-base",
        type=lambda s: int(s, 0),
        default=0x71000000,
        help="Base address for raw l1c_bllk binary dump (default: 0x71000000)",
    )
    parser.add_argument("--out-seize", type=Path, help="Output path for n3_seize_patch.conf")
    args = parser.parse_args(argv)

    if not args.cp_dump and not args.l1c_dump:
        parser.error("Provide at least one of --cp-dump or --l1c-dump")

    if args.cp_dump:
        base, data = load_dump(args.cp_dump, args.cp_base)
        res = analyze_n3_cp_dump(data, base=base)
        print(
            f"[CP] CP_IDLE_WFI=0x{res['cp_idle_wfi']:08x}  "
            f"CP_HOOK_LOAD=0x{res['cp_hook_load']:08x}  "
            f"BRANCH=0x{res['cp_hook_branch_word']:08x}  "
            f"FREE={res['free_tail_bytes']}B"
        )
        if args.out_cp:
            args.out_cp.write_text(res["conf"], encoding="utf-8", newline="\n")
            print(f"[CP] Wrote {args.out_cp}")

    if args.l1c_dump:
        base, data = load_dump(args.l1c_dump, args.l1c_base)
        res = analyze_n3_l1c_bllk_seize(data, base=base)
        print(
            f"[L1C] BEQ=0x{res['beq_addr']:08x}  "
            f"SEIZE_ADDR=0x{res['seize_addr']:08x}  "
            f"ORIG={res['seize_orig']}  "
            f"PATCH=0x{res['seize_patch']:08x}"
        )
        if args.out_seize:
            args.out_seize.write_text(res["conf"], encoding="utf-8", newline="\n")
            print(f"[L1C] Wrote {args.out_seize}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
