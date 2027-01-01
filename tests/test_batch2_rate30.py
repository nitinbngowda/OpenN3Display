# SPDX-License-Identifier: GPL-3.0-or-later
"""30.72 MSPS (20 MHz): the CP kernels, the AP rate handling and ring choice, and the daemon's startup-only
bandwidth rule.

The kernel tests run the Thumb-2 text of s2_cp_hook_n3.c in a small interpreter,
so the checked instructions are the ones that get assembled. They prove the
arithmetic, not the timing: cycle cost and the rate the N3 really delivers at
bw=5 need the bench."""
from __future__ import annotations

import random
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"
M32 = 0xFFFFFFFF


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8").replace("\r\n", "\n")


Kernel = tuple[list[tuple[str, list[str]]], dict[str, list[int]]]


def _kernel(if_filter: bool = True) -> Kernel:
    """(instructions, label -> positions) of cp_demod_asm; if_filter=False is CP_NO_IF_LPF defined."""
    src = _read("s2_cp_hook_n3.c")
    step = re.search(r"#define CP_STEP64\(TMP\) \\\n((?:.*\\\n)*.*)\n", src).group(1)
    body = src[src.index('"push    {r4-r11, lr}'):src.index('"pop     {r4-r11, pc}')] + '"pop     {r4-r11, pc}\\n\\t"'
    assert "#else" not in body
    if not if_filter:
        body = re.sub(r"^#ifndef CP_NO_IF_LPF\n.*?^#endif\n", "", body, flags=re.M | re.S)
    body = re.sub(r"^#.*$", "", body, flags=re.M)
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    body = re.sub(r'CP_STEP64\("(r\d+)"\)', lambda m: step.replace("\\\n", "\n").replace('" TMP "', m.group(1)), body)
    text = "".join(re.findall(r'"([^"]*)"', body)).replace("\\t", " ").replace("\\n", "\n")
    code: list[tuple[str, list[str]]] = []
    labels: dict[str, list[int]] = {}
    for line in text.split("\n"):
        line = line.strip()
        if not line or line.startswith("."):      # assembler directives (.p2align) emit no executed work
            continue
        if re.fullmatch(r"\d+:", line):
            labels.setdefault(line[:-1], []).append(len(code))
            continue
        op, _, rest = line.partition(" ")
        code.append((op, [a.strip() for a in re.findall(r"\{[^}]*\}|\[[^\]]*\]|[^,\s][^,]*", rest)]))
    return code, labels


KERNEL = _kernel()
NO_FILTER = _kernel(if_filter=False)
LUT = [int(v) for v in re.findall(
    r"-?\d+", _read("s2_cp_hook_n3.c").split("g_lut64[4096] = {")[1].split("};")[0])]
REGS = {**{f"r{i}": i for i in range(13)}, "sp": 13, "lr": 14, "r14": 14, "pc": 15}


def s32(v: int) -> int:
    v &= M32
    return v - (1 << 32) if v >> 31 else v


def s16(v: int) -> int:
    v &= 0xFFFF
    return v - 0x10000 if v >> 15 else v


def lanes(v: int) -> tuple[int, int]:
    return s16(v), s16(v >> 16)


def pack(i: int, q: int) -> int:
    return (i & 0xFFFF) | ((q & 0xFFFF) << 16)


SRC, DST, STATE, LUTA, STACK = 0x1000, 0x400000, 0x800000, 0x900000, 0xA00000


def run_kernel(words: list[int], groups: int, state: list[int], mode: int,
               kernel: Kernel = KERNEL) -> tuple[bytes, list[int], int]:
    """Runs cp_demod_asm; returns (output bytes, state words, executed instructions)."""
    code, labels = kernel
    r = [0] * 16
    mem: dict[int, int] = {}
    out: dict[int, int] = {}

    def ld(a: int) -> int:
        if SRC <= a < SRC + 4 * len(words):
            return words[(a - SRC) >> 2]
        return mem[a]

    def st(a: int, v: int) -> None:
        mem[a] = v & M32

    for k, v in enumerate(state):
        st(STATE + 4 * k, v)
    r[0], r[1], r[2], r[3], r[13] = SRC, DST, groups, STATE, STACK
    st(STACK, LUTA)
    st(STACK + 4, mode)
    for k in range(4, 12):
        r[k] = 0xDEAD0000 + k
    lt = eq = False   # unsigned lower, equal
    it: list[bool] = []
    pc = steps = 0

    def val(args: list[str]) -> int:
        """Register or immediate with an optional shift."""
        a = args[0]
        v = int(a[1:], 0) if a[0] == "#" else r[REGS[a]]
        if len(args) > 1:
            kind, amt = args[1].split()
            n = int(amt[1:])
            v = (s32(v) >> n if kind == "asr" else v << n) & M32
        return v

    while True:
        op, a = code[pc]
        steps += 1
        assert steps < 20_000_000
        base = op[:-2] if op.endswith((".w", ".n")) else op
        here, pc = pc, pc + 1
        if base in ("it", "ite"):
            assert a == ["lo"]
            it = [lt] + ([not lt] if base == "ite" else [])
            continue
        run = it.pop(0) if it else True
        if base in ("addlo", "addhs", "ldrlo", "movlo"):
            base = base[:3]
        if not run:
            continue
        if base == "pld":
            assert re.fullmatch(r"\[r0, #\d+\]", a[0]), a   # a hint, and only ahead in the ring
        elif base == "push":
            r[13] -= 36
            for k, reg in enumerate([*range(4, 12), 14]):
                st(r[13] + 4 * k, r[reg])
        elif base == "pop":
            for k in range(4, 12):
                r[k] = ld(r[13] + 4 * (k - 4))
                assert r[k] == 0xDEAD0000 + k, f"r{k} not preserved"
            assert r[13] + 36 == STACK
            n = max(out) - DST + 1 if out else 0
            assert r[0] == DST + n, "cp_demod_asm returns the end of what it wrote"   # every mode, also n = 0
            return bytes(out[DST + k] for k in range(n)), [ld(STATE + 4 * k) for k in range(len(state))], steps
        elif base == "bl":
            r[14] = pc
            pos = labels[a[0][:-1]]
            pc = min(p for p in pos if p > here) if a[0][-1] == "f" else max(p for p in pos if p <= here)
        elif base in ("b", "beq", "bne", "bhi", "bls"):
            taken = {"b": True, "beq": eq, "bne": not eq, "bhi": not lt and not eq,
                     "bls": lt or eq}[base]
            if taken:
                pos = labels[a[0][:-1]]
                pc = min(p for p in pos if p > here) if a[0][-1] == "f" else max(p for p in pos if p <= here)
        elif base == "cmp":
            x, y = r[REGS[a[0]]], val(a[1:])
            lt, eq = x < y, x == y
        elif base in ("ldr", "str", "strh", "strb", "ldrb"):
            m = re.fullmatch(r"\[(\w+)(?:,\s*(#?\w+))?\]", a[1])
            off = 0 if not m[2] else int(m[2][1:]) if m[2][0] == "#" else r[REGS[m[2]]]
            addr = r[REGS[m[1]]] + off
            t = REGS[a[0]]
            if base == "ldr":
                v = ld(addr)
                if t == 15:
                    pc = v
                else:
                    r[t] = v
            elif base == "ldrb":
                r[t] = LUT[addr - LUTA] & 0xFF
            elif addr >= DST and addr < STATE:
                for k in range({"str": 4, "strh": 2, "strb": 1}[base]):
                    out[addr + k] = r[t] >> (8 * k) & 0xFF
            else:
                assert base == "str"
                st(addr, r[t])
            if len(a) > 2:
                r[REGS[m[1]]] += int(a[2][1:])
        elif base in ("ldrd", "strd"):
            m = re.fullmatch(r"\[(\w+)(?:,\s*#(-?\d+))?\]", a[2])
            addr = r[REGS[m[1]]] + (int(m[2]) if m[2] else 0)
            t, t2 = REGS[a[0]], REGS[a[1]]
            assert t != t2 and REGS[m[1]] not in (t, t2) and addr % 4 == 0
            if base == "ldrd":
                r[t], r[t2] = ld(addr), ld(addr + 4)
            else:
                st(addr, r[t])
                st(addr + 4, r[t2])
            if len(a) > 3:                                   # post-index
                r[REGS[m[1]]] += int(a[3][1:])
        elif base in ("ldmia", "stmia"):
            regs = [REGS[x.strip()] for x in a[1].strip("{}").split(",")]
            p = REGS[a[0].rstrip("!")]
            assert regs == sorted(regs) and p not in regs
            for k, reg in enumerate(regs):
                if base == "ldmia":
                    r[reg] = ld(r[p] + 4 * k)
                else:
                    st(r[p] + 4 * k, r[reg])
            if a[0].endswith("!"):
                r[p] += 4 * len(regs)
        elif base in ("shadd16", "shsub16"):
            x, y = lanes(r[REGS[a[1]]]), lanes(r[REGS[a[2]]])
            g = 1 if base == "shadd16" else -1
            r[REGS[a[0]]] = pack((x[0] + g * y[0]) >> 1, (x[1] + g * y[1]) >> 1)
        elif base == "shsub8":
            x, y = r[REGS[a[1]]], r[REGS[a[2]]]
            outw = 0
            for sh in (0, 8, 16, 24):
                bx = ((x >> sh) & 0xFF) - (256 if (x >> sh) & 0x80 else 0)
                by = ((y >> sh) & 0xFF) - (256 if (y >> sh) & 0x80 else 0)
                outw |= (((bx - by) >> 1) & 0xFF) << sh
            r[REGS[a[0]]] = outw
        elif base == "sxtb16":
            v = r[REGS[a[1]]]
            if len(a) > 2:
                _, amt = a[2].split()
                n = int(amt[1:])
                v = ((v >> n) | (v << (32 - n))) & M32
            b0 = (v & 0xFF) - (256 if v & 0x80 else 0)
            b2 = ((v >> 16) & 0xFF) - (256 if (v >> 16) & 0x80 else 0)
            r[REGS[a[0]]] = pack(b0, b2)
        elif base == "sxtab16":
            # Rd = Rn + sign-extended bytes 0 and 2 of (Rm ror n), per 16-bit lane, modulo 2^16
            v = r[REGS[a[2]]]
            if len(a) > 3:
                kind, amt = a[3].split()
                assert kind == "ror" and amt in ("#8", "#16", "#24")
                n = int(amt[1:])
                v = ((v >> n) | (v << (32 - n))) & M32
            b0 = (v & 0xFF) - (256 if v & 0x80 else 0)
            b2 = ((v >> 16) & 0xFF) - (256 if (v >> 16) & 0x80 else 0)
            lo, hi = lanes(r[REGS[a[1]]])
            r[REGS[a[0]]] = pack(lo + b0, hi + b2)
        elif base in ("smuad", "smusdx", "smlad", "smlsdx", "smusd", "smlsd"):
            x, y = lanes(r[REGS[a[1]]]), lanes(r[REGS[a[2]]])
            if base in ("smuad", "smlad"):
                v = x[0] * y[0] + x[1] * y[1]
            elif base in ("smusd", "smlsd"):
                v = x[0] * y[0] - x[1] * y[1]
            else:
                v = x[0] * y[1] - x[1] * y[0]
            r[REGS[a[0]]] = (v + (r[REGS[a[3]]] if len(a) > 3 else 0)) & M32
        elif base == "bfi":
            lsb, w = int(a[2][1:]), int(a[3][1:])
            mask = ((1 << w) - 1) << lsb
            r[REGS[a[0]]] = r[REGS[a[0]]] & ~mask | (r[REGS[a[1]]] << lsb) & mask
        elif base == "clz":
            r[REGS[a[0]]] = 32 - r[REGS[a[1]]].bit_length()
        elif base == "mov":
            r[REGS[a[0]]] = val(a[1:])
        elif base in ("asr", "asrs") and a[2][0] != "#":
            n = r[REGS[a[2]]] & 0xFF                      # ASR by register: bottom byte, >= 32 fills with the sign
            r[REGS[a[0]]] = (s32(r[REGS[a[1]]]) >> min(n, 31)) & M32
        elif base == "asrs":
            r[REGS[a[0]]] = (s32(r[REGS[a[1]]]) >> int(a[2][1:])) & M32
        elif base == "sxth":
            assert len(a) == 2
            r[REGS[a[0]]] = s16(r[REGS[a[1]]]) & M32
        elif base == "ssat":
            bits = int(a[1][1:])
            v = s32(r[REGS[a[2]]])
            if len(a) > 3:
                kind, amt = a[3].split()
                assert kind == "asr"
                v >>= int(amt[1:])
            lim = 1 << (bits - 1)
            r[REGS[a[0]]] = max(-lim, min(lim - 1, v)) & M32
        elif base == "subs":
            x, y = r[REGS[a[1]]], val(a[2:])
            r[REGS[a[0]]] = (x - y) & M32
            lt, eq = x < y, x == y
        else:
            x, y = r[REGS[a[1]]], val(a[2:])
            r[REGS[a[0]]] = {"add": x + y, "adds": x + y, "sub": x - y, "rsb": y - x, "lsl": x << (y & 31),
                             "eor": x ^ y, "orr": x | y, "and": x & y}[base] & M32


def avg(a: int, b: int) -> int:
    (ai, aq), (bi, bq) = lanes(a), lanes(b)
    return pack((ai + bi) >> 1, (aq + bq) >> 1)


def ring(samples: list[int]) -> list[int]:
    """One-antenna DMA layout: [IQ, 0] per 8 B beat."""
    return [w for s in samples for w in (s, 0)]


# prev_za, prev_zb, prev_ang, dc_a, dc_b, click_thr, raw_prev_a, raw_prev_b
RESET = [1, 1, 0, 0, 0, 0, 0, 0]


def fm_signal(n: int, amp: int, seed: int) -> list[int]:
    import math
    rng, ph, res = random.Random(seed), 0.0, []
    for k in range(n):
        ph += 0.25 * math.sin(k / 37) + 0.1 * math.sin(k / 5)
        res.append(pack(int(amp * math.cos(ph)) + rng.randint(-9, 9) + 40,
                        int(amp * math.sin(ph)) + rng.randint(-9, 9) - 25))
    return res


def _loop(label: str) -> list[tuple[str, list[str]]]:
    code, labels = KERNEL
    start = labels[label][0]
    return code[start:next(k for k in range(start, len(code)) if code[k][0] in ("bne.w", "bne.n", "bne")) + 1]


def test_10mhz_loop_preloads_one_line_per_turn_four_turns_ahead() -> None:
    """Mode 0 and 1 share this loop: 32 B of the cached ring per turn, so one preload per turn."""
    loop = _loop("20")
    preloads = [(k, a[0]) for k, (op, a) in enumerate(loop) if op == "pld"]
    assert preloads == [(0, "[r0, #128]")]           # before the burst moves r0 on
    assert loop[1][0] == "ldmia" and loop[1][1][0] == "r0!" and loop[1][1][1].count(",") == 7
    # The loops nobody measured stay without one.
    assert not [op for label in ("30", "40", "50") for op, _ in _loop(label) if op == "pld"]


def test_preload_changes_no_result() -> None:
    """A preload is a hint: without it every mode must give the same bytes and the same state."""
    code, labels = KERNEL
    keep = [k for k, (op, _) in enumerate(code) if op != "pld"]
    plain = ([code[k] for k in keep], {name: [sum(k < p for k in keep) for p in pos] for name, pos in labels.items()})
    raw = fm_signal(512, 1200, 11)
    two = [w for k, s in enumerate(raw) for w in (s, raw[k - 3])]        # two antennas, 8 B per sample
    state = list(RESET)
    state[3], state[4], state[5] = pack(40, -25), pack(38, -20), 2000
    quad = i8x4_words(quad_signal(256, *QUAD_CASES["bench_dc"], 4))
    for mode, groups in ((0, 64), (1, 64), (7, 128)):
        words = two if mode == 1 else quad if mode == 7 else ring(raw)
        got, want = run_kernel(words, groups, state, mode), run_kernel(words, groups, state, mode, plain)
        assert got[:2] == want[:2] and len(got[0]) == 256


def test_kernel_modes_below_6_still_dispatch() -> None:
    words = ring(fm_signal(64, 900, 2))
    for mode, groups, nbytes in ((0, 16, 64), (1, 16, 64), (2, 8, 32), (3, 16, 32), (4, 16, 32), (5, 8, 16)):
        assert len(run_kernel(words, groups, RESET, mode)[0]) == nbytes, mode


def test_20_mhz_fm_kernel_is_gone() -> None:
    """Mode 6 (op 5, lag-2 FM) gave its ITCM to the 4-chain 20 MHz kernel: 20 MHz is I/Q only."""
    code, labels = KERNEL
    assert "60" not in labels and "61" not in labels and "CP_STEP64R" not in _read("s2_cp_hook_n3.c")
    fn = _read("s2_ap_hook.c")
    assert "CP_OP_DEMOD_30M" not in fn[fn.rindex("void run_iq_field_fm("):].replace("CP_OP_DEMOD_30M_", "")


# ---- 20 MHz one antenna as I/Q (CP_OP_IQ_30M_PAIR): cp_demod_asm mode 8 ----

def pair_state(dc: int, ma: int) -> list[int]:
    """cp_dsp_state_t words 0..14 for mode 8: dc_a (+0x0c) and ma_a (+0x30) are read; the rest is junk that
    must come back unchanged."""
    return [0x11110001, 0x22220002, 0x33, dc & M32, 0x44440004, 0x55550005, 0x66660006, 0x77770007,
            0x100, 0x200, 0x300, 0x400, ma & M32, 0x500, 1]


def pair_shift(ma: int) -> int:
    """sh = floor(log2(ma_a + 32)) - 5."""
    return (ma + 32).bit_length() - 1 - 5


def pair_reference(words: list[int], n_out: int, dc: int, ma: int) -> bytes:
    """What mode 8 means, per lane: p = ((z[2k] + z[2k+1]) / 2 - dc) / 2, each division a floor; out = sat8(p >> sh).
    z[2k] is word 0 of the even 8 B slot, z[2k+1] word 0 of the odd one (4 words per output)."""
    sh = pair_shift(ma)
    dci, dcq = lanes(dc)
    res = bytearray()
    for k in range(n_out):
        (ei, eq_), (oi, oq) = lanes(words[4 * k]), lanes(words[4 * k + 2])
        for x, y, d in ((ei, oi, dci), (eq_, oq, dcq)):
            p = (((x + y) >> 1) - d) >> 1
            res.append(max(-128, min(127, p >> sh)) & 0xFF)
    return bytes(res)


def pair_ring(samples: list[int], junk: int = 0) -> list[int]:
    """30.72 MSPS one-antenna DMA layout: [IQ, junk] per 8 B slot."""
    return [w for s in samples for w in (s, junk)]


@pytest.mark.parametrize("ma", [0, 31, 32, 63, 64, 200, 300, 850, 1200, 2047, 4095, 65535])
def test_pair_mode8_is_bit_exact(ma: int) -> None:
    """Assembled mode 8 against the reference on random and extreme int16 words (no lane can overflow: both
    steps halve), with several DC words; the state comes back unchanged and every turn is one output."""
    rng = random.Random(ma)
    extremes = [-32768, -32767, -1, 0, 1, 32766, 32767]
    for dc in (0, pack(40, -25), pack(-32768, 32767), pack(rng.randint(-2000, 2000), rng.randint(-2000, 2000))):
        samples = [pack(rng.choice(extremes) if rng.random() < 0.2 else rng.randint(-32768, 32767),
                        rng.choice(extremes) if rng.random() < 0.2 else rng.randint(-32768, 32767))
                   for _ in range(128)]
        words = pair_ring(samples)
        st = pair_state(dc, ma)
        out, st_out, steps = run_kernel(words, 32, st, 8)
        assert out == pair_reference(words, 64, dc, ma), (ma, dc)
        assert st_out == st
        assert steps / 64 <= 16 + 30 / 64                       # 15 a turn plus the entry and exit


def test_pair_mode8_reads_only_word_0_of_each_slot() -> None:
    samples = fm_signal(64, 1500, 9)
    st = pair_state(pack(40, -25), 900)
    a = run_kernel(pair_ring(samples, 0), 16, st, 8)[0]
    b = run_kernel(pair_ring(samples, 0xA5A5C3C3), 16, st, 8)[0]
    assert a == b and len(a) == 64
    # 2 bytes per output, (I, Q) interleaved: the length follows the group count
    for groups in (2, 4, 6):
        assert len(run_kernel(pair_ring(samples[:4 * groups]), groups, st, 8)[0]) == 4 * groups


def _tone(n: int, f_mhz: float, amp: int, dc: tuple[int, int] = (0, 0)) -> list[int]:
    import math
    w = 2 * math.pi * f_mhz / 30.72
    return [pack(round(amp * math.cos(w * k)) + dc[0], round(amp * math.sin(w * k)) + dc[1]) for k in range(n)]


def _power(iq: bytes) -> float:
    v = [s8(b) for b in iq]
    return sum(x * x for x in v) / (len(v) / 2)


def test_pair_mode8_is_the_anti_alias_filter_lag2_lacks() -> None:
    """The pair average is H(f) = cos(pi f / 30.72 MHz) on the I/Q before the 2:1 decimation, measured against
    taking the even samples alone: 15.36 MHz is an exact zero, a 12 MHz interferer
    (it folds to -3.36 MHz, inside the video band) loses >= 9 dB, and offsets up to 4.43 MHz lose < 1 dB
    (0.05 dB at 1 MHz, 0.6 dB at 3.58, 0.92 dB at 4.43; linear phase, a constant half-sample delay)."""
    import math
    ma, dc = 1000, (40, -25)
    st = pair_state(pack(*dc), ma)
    # 15.36 MHz: alternating samples cancel exactly, DC and all
    nyq = [pack(2000 * (-1) ** k + dc[0], -2000 * (-1) ** k + dc[1]) for k in range(256)]
    assert set(run_kernel(pair_ring(nyq), 64, st, 8)[0]) == {0}
    sh = pair_shift(ma)

    def even_only(samples: list[int]) -> bytes:   # the same scale, no pair average
        res = bytearray()
        for s in samples[::2]:
            for x, d in zip(lanes(s), dc):
                res.append(max(-128, min(127, ((x - d) >> 1) >> sh)) & 0xFF)
        return bytes(res)

    for f, lo, hi in ((12.0, 9.0, None), (1.0, None, 0.1), (3.58, None, 0.7), (4.43, None, 1.0)):
        tone = _tone(1024, f, 2500, dc)
        got = _power(run_kernel(pair_ring(tone), 256, st, 8)[0])
        ref = _power(even_only(tone))
        loss = 10 * math.log10(ref / got)
        assert abs(loss - (-20 * math.log10(math.cos(math.pi * f / 30.72)))) < 0.35, (f, loss)
        if lo is not None:
            assert loss >= lo, (f, loss)
        if hi is not None:
            assert loss < hi, (f, loss)


@pytest.mark.parametrize("amp", [120, 300, 600, 1300, 1900])
def test_pair_mode8_auto_scale_keeps_the_level_in_int8(amp: int) -> None:
    """With ma_a as the AP's chord fit measures it (mean of (|I| + |Q|) / 2 around the DC), an FM carrier from a
    weak 120 to near the ADC limit lands at a mean |I|, |Q| of 12..32 codes: enough resolution for the A55
    discriminator, and never clipped (no +127 / -128)."""
    rng = random.Random(amp)
    dc = (37, -61)
    samples = [pack(v[0] + rng.randint(-8, 8), v[1] + rng.randint(-8, 8))
               for v in (lanes(s) for s in fm_signal(1024, amp, amp))]
    zs = [(lanes(s)[0] - 40 - dc[0], lanes(s)[1] + 25 - dc[1]) for s in samples]   # fm_signal adds (40, -25)
    ma = sum(abs(i) + abs(q) for i, q in zs) // (2 * len(zs))
    out = run_kernel(pair_ring(samples), 256, pair_state(pack(40 + dc[0], -25 + dc[1]), ma), 8)[0]
    v = [s8(b) for b in out]
    level = sum(abs(x) for x in v) / len(v)
    assert 12 <= level <= 32, (amp, ma, level)
    assert max(v) < 127 and min(v) > -128


def _c_func(src: str, sig: str) -> str:
    body = src[src.index(sig):]
    return body[:body.index("\n}\n")]


def test_cp_hook_advertises_30m_before_ready() -> None:
    hook = _read("s2_cp_hook_n3.c")
    idle = hook[hook.index("void cp_hook_idle(void)"):]
    assert "for (uint32_t i = 0u; i < 13u; i++) z[i] = 0u;" in idle         # done_seq .. bench[7]
    assert (idle.index("z[i] = 0u") < idle.index("c->bench[CP_CAPS_WORD] = CP_CAPS_30M")
            < idle.index("c->cp_ready        = CP_READY_MAGIC"))
    assert "#ifdef CP_WITH_BENCH" in hook
    assert "CP_WITH_BENCH" not in _read("build_hooks.ps1")


def test_ap_hook_uses_the_bandwidth_ring_everywhere() -> None:
    hook = _read("s2_ap_hook.c")
    assert "#define IQ_BW5_DST         0x73280000u" in hook and "#define IQ_BW5_MAX         0x0008a000u" in hook
    assert "#define IQ_BW5X4_DST       0x732f4000u" in hook and "#define IQ_BW5X4_MAX       0x000b4000u" in hook
    # Only the G3 paths, the selectors and READ_MEM's length cap may name the fixed 10 MHz ring.
    for m in re.finditer(r"\bIQ_DUMP_(DST|MAX)\b", hook):
        line = hook[hook.rindex("\n", 0, m.start()) + 1:hook.index("\n", m.start())]
        guard = [g for g in re.findall(r"^#(?:ifdef TARGET_G3_1400|ifndef TARGET_G3_1400|else|endif).*$",
                                       hook[:m.start()], flags=re.M)]
        ok = ("#define" in line or "return l > 1u ? IQ_BW5X4_" in line or "if (len > IQ_DUMP_MAX) len = IQ_DUMP_MAX;" in line
              or line == "    const int      short_ring = wide && ring_len != IQ_DUMP_MAX;"
              or guard[-1] == "#ifdef TARGET_G3_1400")
        assert ok, line


def test_ap_hook_classifies_the_rate_before_streaming() -> None:
    hook = _read("s2_ap_hook.c")
    fn = hook[hook.rindex("void run_iq_field_fm("):]
    fn = fn[:fn.index("\n}\n")]
    arm, probe = fn.index("rxdfe_arm_dma_wait("), fn.index("iq_probe_rate(")
    refuse = fn.index("0xe0000006u")
    assert arm < probe < refuse < fn.index("CP_OP_RESET_STATE") < fn.index("CMD_IQ_FIELD_FM;")
    gate = fn[probe:refuse]
    # 30.72 MSPS and 20 MHz I/Q need each other, and 4 chains must not be the ring with every beat twice
    assert "const int iq5 = bw5 && iq_out;" in gate
    assert "rate_bad = cls == 0u || x2 != iq5 || (iq5 && !(hook_caps() & ODJI_CAP_BW5)) ||" in gate
    assert "(x2 && quad_mrc && quad_ring_dup(" in gate
    assert "rxdfe_stop_dma(base);" in gate and "n3_set_seize_suppress(0);" in gate
    # The meter publishes the unfiltered reading and can no longer clamp on 2x nominal.
    assert "g_diag[7] = meas;" in fn and "rate_nom_q20 << 1" not in fn
    assert "!rate_changed" in fn


def test_daemon_bandwidth_is_startup_only() -> None:
    d = _read("s2_sdr_daemon_n3.c")
    setbw = d[d.index('starts_with(line, "set-bw ")'):]
    setbw = setbw[:setbw.index("} else if (starts_with")]
    assert "n3_tune_and_clock" not in setbw and "CMD_SET_BW" not in setbw and "g_rf_bw =" not in setbw
    pick = _c_func(d, "static void pick_startup_bw(void)")
    assert "bw5_allowed(request)" in pick and "g_hook_caps & ODJI_CAP_BW5" in pick and "g_bw5_refused" in pick
    # set-bw only records the choice for the next start
    assert "g_bw_next = (parse_dec(line + 7) == 5) ? 5u : 4u;" in setbw
    # Chosen on a fresh Analog entry only, before the first bandwidth write.
    entry = d[d.index('starts_with(line, "set-mode analog")'):]
    assert (entry.index("ensure_analog_rf(&fd)") < entry.index("if (!was_analog) {\n                                pick_startup_bw();")
            < entry.index("CMD_SET_BW, g_rf_bw"))
    # The scan no longer forces another bandwidth under a running session.
    scan = _c_func(d, "static u32 run_live_scan(")
    assert "CMD_SET_BW, g_rf_bw" in scan and "CMD_SET_BW, 4u" not in scan
    # A hook that cannot decode the delivered rate: back to 10 MHz through a full reset, and the bandwidth changes
    # only once that reset has run (test_bw20_antennas.py runs the whole sequence).
    err = d[d.index("if (bw5 != BW5_NONE) {"):]
    err = err[:err.index("} else if (quad_rate == 1) {")]
    assert "g_bw5_drop = 1;" in err and "recov_fast_tries = 2u" in err
    assert "g_rf_bw = " not in err and "CMD_SET_BW" not in err
    assert "g_bw5_refused = 1;" in _c_func(d, "static void radio_started_over(void)")
    assert len(re.findall(r"\bg_rf_bw = ", d)) == 4   # its start value, the pick (10, 20) and the end of 20 MHz


def test_capability_bit_matches_in_hook_and_daemon() -> None:
    bits = []
    for cap in ("ODJI_CAP_BW5", "ODJI_CAP_DCFIT", "ODJI_CAP_GAIN_V2", "ODJI_CAP_QUAD"):
        pat = rf"#define {cap}\s+\((1u << \d+)\)"
        bits.append(re.search(pat, _read("sdr/s2_cp_offload.h"))[1])
        assert bits[-1] == re.search(pat, _read("s2_sdr_daemon_n3.c"))[1]
    assert len(set(bits)) == 4
    # bit 8, 20 MHz with 2 or 4 antennas: its own bit in the header; a daemon that knows it must use the same one
    every = re.findall(r"#define (ODJI_CAP_\w+)\s+\((1u << \d+)\)", _read("sdr/s2_cp_offload.h"))
    assert dict(every)["ODJI_CAP_MRC4_30M"] == "1u << 8" and len({b for _, b in every}) == len(every)
    told = re.search(r"#define ODJI_CAP_MRC4_30M\s+\((1u << \d+)\)", _read("s2_sdr_daemon_n3.c"))
    assert told is None or told[1] == "1u << 8"
    hook = _read("s2_ap_hook.c")
    # Each bit means one thing: "not 0" no longer says that 20 MHz works.
    assert "hook_caps() == 0u" not in hook and "hook_caps() != 0u" not in hook
    assert "send_rsp(opened, CMD_PING, hook_caps(), info" in hook


# ---- QUAD (mode 7): 4 chains of int8 I/Q, 8 B per sample (RXDFE_CFG_I8X4, all chains in one path mode) ----

def s8(v: int) -> int:
    v &= 0xFF
    return v - 0x100 if v & 0x80 else v


QW = 2   # ring words per QUAD sample: 8 B, 4 x int8 I/Q


def i8x4_words(samples: list[list[tuple[int, int]]]) -> list[int]:
    """samples[n][c] = (I, Q) of chain c (RX0, RX1, ANT2, ANT3) -> the ring, 8 B a sample with nothing between:
    word 0 = [I0 Q0 I1 Q1], word 1 = [I2 Q2 I3 Q3]."""
    out = []
    for chains in samples:
        b = [x & 0xFF for i, q in chains for x in (i, q)]
        out += [b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24, b[4] | b[5] << 8 | b[6] << 16 | b[7] << 24]
    return out


def neg_dc_words(dc: list[tuple[int, int]]) -> list[int]:
    """quad_dc_probe's out_dc for per-chain DC (dcI, dcQ): -(I0, I1), -(Q0, Q1), -(I2, I3), -(Q2, Q3) as int16 lanes."""
    return [pack(-dc[0][0], -dc[1][0]), pack(-dc[0][1], -dc[1][1]), pack(-dc[2][0], -dc[3][0]), pack(-dc[2][1], -dc[3][1])]


def quad_reference(words: list[int], ndc: list[int], prev: list[int]) -> tuple[bytes, list[int]]:
    """What mode 7 means, written as complex arithmetic: y[n] = sum over the 4 chains of z_c[n] * conj(z_c[n-1]),
    z_c = (I - dcI) + j(Q - dcQ) exactly, then the shared CLZ normalization and g_lut64 (no click hold).
    prev / the returned state = the previous sample's DC-free lanes (pI01, pQ01, pI23, pQ23)."""
    dci = [-lanes(ndc[0])[0], -lanes(ndc[0])[1], -lanes(ndc[2])[0], -lanes(ndc[2])[1]]
    dcq = [-lanes(ndc[1])[0], -lanes(ndc[1])[1], -lanes(ndc[3])[0], -lanes(ndc[3])[1]]
    pi01, pq01, pi23, pq23 = (lanes(w) for w in prev)
    pz = [complex(pi01[0], pq01[0]), complex(pi01[1], pq01[1]), complex(pi23[0], pq23[0]), complex(pi23[1], pq23[1])]
    out = bytearray()
    for n in range(len(words) // QW):
        b = [s8(words[QW * n + (k >> 2)] >> (8 * (k & 3))) for k in range(8)]
        z = [complex(b[2 * c] - dci[c], b[2 * c + 1] - dcq[c]) for c in range(4)]
        y = sum((zc * pc.conjugate() for zc, pc in zip(z, pz)), 0j)
        re_v, im_v = int(y.real), int(y.imag)
        mag = (re_v ^ (re_v >> 31)) | (im_v ^ (im_v >> 31))
        sh = 27 - (32 - (mag | 16).bit_length())
        out.append(LUT[((re_v >> sh) & 63) | (((im_v >> sh) & 63) << 6)] & 0xFF)
        pz = z
    st = [pack(int(pz[0].real), int(pz[1].real)), pack(int(pz[0].imag), int(pz[1].imag)),
          pack(int(pz[2].real), int(pz[3].real)), pack(int(pz[2].imag), int(pz[3].imag))]
    return bytes(out), st


def quad_signal(n: int, amps: list[int], dc: list[tuple[int, int]], seed: int) -> list[list[tuple[int, int]]]:
    """One FM signal on four chains (own gain, carrier phase and DC each), noise, rounded and clipped to int8."""
    import math
    rng, ph, res = random.Random(seed), 0.0, []
    theta = [rng.uniform(-math.pi, math.pi) for _ in range(4)]

    def clip(v: float) -> int:
        return max(-128, min(127, int(round(v))))

    for k in range(n):
        ph += 0.25 * math.sin(k / 37) + 0.1 * math.sin(k / 5)
        res.append([(clip(a * math.cos(ph + t) + rng.gauss(0, 3) + d[0]), clip(a * math.sin(ph + t) + rng.gauss(0, 3) + d[1]))
                    if a else (clip(rng.gauss(0, 3) + d[0]) if d != (0, 0) else 0,
                               clip(rng.gauss(0, 3) + d[1]) if d != (0, 0) else 0)
                    for a, t, d in zip(amps, theta, dc)])
    return res


QUAD_CASES = {
    # the bench's chains (AR 37.5): RX1's Q sits at -73, so its samples clip at -128 and reach +127 - (-73) = 200
    "bench_dc": ([117, 90, 115, 121], [(-3, 3), (2, -73), (2, 4), (-1, -4)]),
    "dead_rx0_rx1": ([0, 0, 70, 56], [(0, 0), (0, 0), (2, 4), (-1, -4)]),   # stock 2R: lanes 0/1 all zero
    "full_scale": ([127, 127, 127, 127], [(0, 0), (-90, 90), (60, -60), (0, 0)]),
    "noise_only": ([0, 0, 0, 0], [(5, -5), (0, 0), (-9, 9), (1, 1)]),
}


@pytest.mark.parametrize("case", sorted(QUAD_CASES))
def test_quad_mode7_is_the_4_chain_differential_detector(case: str) -> None:
    """Bit-exact: the assembled mode 7 text against the complex-arithmetic reference, with the exact DC per chain."""
    amps, dc = QUAD_CASES[case]
    words = i8x4_words(quad_signal(256, amps, dc, len(case)))
    ndc = neg_dc_words(dc)
    st = [1, 1, 0, 0, *ndc]                       # RESET's prev words; [4..7] = the DC words the CP copies in
    want, want_prev = quad_reference(words, ndc, st[:4])
    got, got_st, steps = run_kernel(words, 256 // 2, st, 7)
    assert len(got) == 256 and got == want
    assert got_st[:4] == want_prev and got_st[4:] == ndc     # prev carried over, DC words untouched
    assert steps / 256 < 31.5                                 # 62 instructions per two samples, all four chains


def test_quad_mode7_dc_subtraction_is_exact_where_int8_would_wrap() -> None:
    """Q = +127 with DC -73 is +200: ssub8 would wrap it to -56 and qsub8 would clip it to +127, both a wrong angle."""
    import math
    dc = [(0, 0), (0, -73), (0, 0), (0, 0)]
    samples = [[(0, 0), (round(100 * math.cos(0.4 * k)), max(-128, min(127, round(200 * math.sin(0.4 * k)) - 73))),
                (0, 0), (0, 0)] for k in range(32)]
    words = i8x4_words(samples)
    ndc = neg_dc_words(dc)
    got, _, _ = run_kernel(words, len(samples) // 2, [1, 1, 0, 0, *ndc], 7)
    assert got == quad_reference(words, ndc, [1, 1, 0, 0])[0]
    assert any(q + 73 > 127 for ch in samples for i, q in ch[1:2])                     # the case really occurs
    wrapped = [[(i, s8(q + 73)) for i, q in ch] for ch in samples]                    # what ssub8 would leave
    assert got != quad_reference(i8x4_words(wrapped), neg_dc_words([(0, 0)] * 4), [1, 1, 0, 0])[0]


@pytest.mark.parametrize("chain", range(4))
def test_quad_mode7_lane_pairing(chain: int) -> None:
    """A tone on one chain alone comes out as its phase step: sxtab16 order (I0, I1) / ror 8 (Q0, Q1) is right."""
    import math
    for step in (0.3, -0.5):
        samples = [[(0, 0)] * 4 for _ in range(64)]
        for k, ch in enumerate(samples):
            ch[chain] = (round(100 * math.cos(step * k)), round(100 * math.sin(step * k)))
        out = run_kernel(i8x4_words(samples), 32, [1, 1, 0, 0, 0, 0, 0, 0], 7)[0]
        vals = [v - 256 if v > 127 else v for v in out[2:]]
        assert all(abs(v - step * 128 / math.pi) <= 2.5 for v in vals), (chain, step, vals[:6])
        # I and Q swapped (the wrong pairing) turns the step around
        swapped = [[(q, i) for i, q in ch] for ch in samples]
        sv = [v - 256 if v > 127 else v for v in run_kernel(i8x4_words(swapped), 32, [1, 1, 0, 0, 0, 0, 0, 0], 7)[0][2:]]
        assert all(abs(v + step * 128 / math.pi) <= 2.5 for v in sv)


def test_quad_mode7_state_is_continuous_across_jobs() -> None:
    amps, dc = QUAD_CASES["bench_dc"]
    words = i8x4_words(quad_signal(384, amps, dc, 9))
    st = [1, 1, 0, 0, *neg_dc_words(dc)]
    whole, st_whole, _ = run_kernel(words, 192, st, 7)
    a, mid, _ = run_kernel(words[:QW * 136], 68, st, 7)
    b, st_split, _ = run_kernel(words[QW * 136:], 124, mid, 7)
    assert a + b == whole and st_split == st_whole
    # the shortest job (4 samples, two turns) and a job that ends exactly at the end of the ring words:
    # run_kernel's memory raises on any read past the job, so neither reads ahead
    four, st4, _ = run_kernel(words[:QW * 4], 2, st, 7)
    assert four == whole[:4] and len(run_kernel(words[:QW * 4], 2, st, 7)[0]) == 4
    assert run_kernel(words[QW * 4:QW * 8], 2, st4, 7)[0] == whole[4:8]


def test_quad_mode7_loop_reads_every_8_byte_slot() -> None:
    """Two samples a turn: one ldrd per 8 B slot, one PLD a turn, no register copies."""
    loop = _loop("71")
    ops = [op for op, _ in loop]
    assert [a for op, a in loop if op == "pld"] == [["[r0, #256]"]]             # 32 samples ahead
    raw = [a for op, a in loop if op == "ldrd" and a[2] == "[r0]"]
    assert len(raw) == 2 and all(a[3] == "#8" for a in raw)                     # one slot, then the next
    code, labels = KERNEL                                                       # and it starts at byte 0
    assert not [a for op, a in code[labels["70"][0]:labels["71"][0]] if a and a[0] == "r0"]
    assert not any(op in ("ldr", "ldrb") and "[r0" in " ".join(a) for op, a in loop)   # the ring only via ldrd
    assert ops.count("sxtab16") == 8 and "sxtb16" not in ops and "shsub16" not in ops
    assert sum(op in ("smuad", "smlad") for op in ops) == 16 and ops.count("sub") == 2
    assert not any(op in ("ssub8", "qsub8", "smusdx", "smlsdx", "mov", "ldmia", "it") for op in ops)
    assert [op for op in ops if op.startswith("str")] == ["strb", "strb"]       # one byte per sample, nothing else
    assert ops[-1] == "bne.n" and ops.count("cmp") == 1


def test_cp_block_reads_quad_at_8_bytes_a_sample() -> None:
    blk = _c_func(_read("s2_cp_hook_n3.c"), "static __attribute__((noinline)) uint32_t cp_demod_block(")
    assert "const uint32_t word_stride = 2u << (dup2 | in30);" in blk             # 2 words for QUAD (op 6)
    assert "const int dup2      = (dual_mrc && (flags & CP_FLG_DUP2)) ? 1 : 0;" in blk   # no MRC pairing for QUAD
    assert "const uint32_t grp_shift   = 2u - (uint32_t)(in30 | is_quad);" in blk      # one output byte per sample
    assert ("const uint32_t mode        = is_quad ? 7u : (in30 ? 8u : "
            "(uint32_t)(dual_mrc + dup2 + 3 * bw_decim2));") in blk


BLOCK_MAP_MAIN = r"""
#include <stdio.h>
#include <stdint.h>
#include "s2_cp_offload.h"
static struct { int32_t seeded; } g_st;
static void row(uint32_t op, uint32_t flags)
{
@BODY@
    (void)do_click; (void)cold_seed; (void)b_off;
    printf("%u %u %d %d %u %u %u\n", op, flags, in30, dual_mrc, word_stride, grp_shift, mode);
}
int main(void)
{
    static const uint32_t ops[] = { CP_OP_DEMOD_15M, CP_OP_DEMOD_7M_BW, CP_OP_DEMOD_QUAD, CP_OP_IQ_30M_PAIR };
    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++)
        for (uint32_t f = 0; f < 4u; f++) row(ops[i], f);   /* CP_FLG_DUAL_MRC | CP_FLG_DUP2 */
    return 0;
}
"""


def test_cp_block_maps_every_op_to_its_stride_and_mode(tmp_path: Path) -> None:
    """The op -> (in30, stride, group shift, mode) arithmetic of cp_demod_block, compiled verbatim. Op 9 (20 MHz
    I/Q) reads the 30.72 MSPS ring (4 words per output, outputs / 2 groups) through mode 8; the 10 MHz ops map
    exactly as they did before."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    blk = _c_func(_read("s2_cp_hook_n3.c"), "static __attribute__((noinline)) uint32_t cp_demod_block(")
    body = blk[blk.index("    const int bw_decim2"):blk.index("    cp_mpu_r10_set(1);\n    cp_dcache_op((uintptr_t)src, n_samps * (word_stride")]
    src = tmp_path / "map.c"
    src.write_text(BLOCK_MAP_MAIN.replace("@BODY@", body), encoding="utf-8")
    exe = tmp_path / "map.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "sdr"), str(src), "-o", str(exe)],
                   check=True, timeout=90)
    rows = [list(map(int, ln.split())) for ln in
            subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout.splitlines()]
    got = {(op, fl): tuple(r) for op, fl, *r in rows}
    for fl in range(4):
        dual, dup = fl & 1, (fl & 1) and (fl >> 1) & 1
        assert got[(2, fl)] == (0, dual, 2 << dup, 2, dual + dup)        # 15.36 MSPS, modes 0..2
        assert got[(3, fl)] == (0, dual, 2 << dup, 2, 3 + dual + dup)    # 7.68 MSPS B/W, modes 3..5
        assert got[(6, fl)] == (0, 0, 2, 1, 7)                           # 10 MHz QUAD FM, 8 B a sample
        assert got[(9, fl)] == (1, 0, 4, 1, 8)                           # 20 MHz 1-antenna I/Q


QPROBE_MAIN = r"""
int main(int argc, char **argv)
{
    /* argv: n_samps, then cold (0/1) per call; (n_samps * 2) words per call on stdin */
    static uint32_t w[1 << 18];
    unsigned n = 0;
    while (n < (1u << 18) && scanf("%x", &w[n]) == 1) n++;
    const uint32_t ns = (uint32_t)strtoul(argv[1], 0, 0);
    for (int i = 2; i < argc; i++) {
        const uint32_t ma = quad_dc_probe(w + (uint32_t)(i - 2) * (ns * 2u), ns, (uint32_t)atoi(argv[i])), *dc = g_pi.w.par;
        printf("%08x %08x %08x %08x %u\n", dc[0], dc[1], dc[2], dc[3], ma);
    }
    return 0;
}
"""


def _quad_probe_harness(tmp_path: Path) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    a = hook.index("static struct {\n    int32_t  dc_q10[8];")
    fn = hook[a:hook.index("\n}\n", hook.index("uint32_t quad_dc_probe(", a)) + 3] + "#endif\n"
    src = tmp_path / "qprobe.c"
    src.write_text('#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include "s2_dcf.h"\n'
                   + fn + QPROBE_MAIN, encoding="utf-8")
    exe = tmp_path / "qprobe.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-attributes",
                    "-DODJI_QUAD_OLD_WEIGHTS",   # quad_dc_probe exists only there
                    "-Wno-unused-function", "-I", str(ROOT), "-I", str(ROOT / "sdr"), str(src), "-o", str(exe)],
                   check=True, timeout=90)
    return exe


def quad_probe_reference(calls: list[tuple[list[int], int]], n_samps: int) -> list[tuple[list[int], int]]:
    q10, gma, res = [0] * 8, 0, []
    for words, cold in calls:
        step = (n_samps >> 4) * QW or QW
        buf = [words[(k >> 1) * step + (k & 1)] for k in range(32)]
        v = [s8(buf[k >> 2] >> (8 * (k & 3))) for k in range(128)]
        dc = []
        ma = 0
        for c in range(8):
            m = sum(v[c::8]) >> 4
            q10[c] = m << 10 if cold else q10[c] + (((m << 10) - q10[c]) >> 4)
            dc_c = q10[c] >> 10
            dc.append(dc_c)
            es = sum(abs(v[k] - dc_c) for k in range(c, 128, 8))
            if es > ma:
                ma = es
        out = [pack(-dc[4 * (w >> 1) + (w & 1)], -dc[4 * (w >> 1) + (w & 1) + 2]) for w in range(4)]
        gma = ma if cold or gma == 0 else (gma * 7 + ma) >> 3
        res.append((out, gma))
    return res


def _probe(exe: Path, calls: list[tuple[list[int], int]], n_samps: int) -> list[tuple[list[int], int]]:
    stdin = "\n".join(f"{w:08x}" for words, _ in calls for w in words)
    out = subprocess.run([str(exe), str(n_samps), *[str(c) for _, c in calls]], input=stdin, capture_output=True,
                         text=True, check=True, timeout=60).stdout.split("\n")
    return [([int(x, 16) for x in line.split()[:4]], int(line.split()[4])) for line in out if line]


def test_ap_quad_dc_probe_reads_i8x4_and_scales_the_level_by_16(tmp_path: Path) -> None:
    """quad_dc_probe (s2_ap_hook.c, compiled for the host with s2_dcf.h): reads 8 B a sample, fits all 4
    chains' circle DC (including RX1 -73), packs negated DC in mode 7's lane order, and reports max-chain
    mean_abs on the 16x i16x2 scale."""
    exe = _quad_probe_harness(tmp_path)
    amps, dc = [60, 50, 70, 55], [(-3, 3), (2, -73), (2, 4), (-1, -4)]
    ns = 1024
    sig = quad_signal(ns * 4, amps, dc, 3)
    calls = [(i8x4_words(sig[ns * i:ns * (i + 1)]), cold) for i, cold in enumerate((1, 0, 0, 0))]
    got = _probe(exe, calls, ns)
    ndc, ma = got[-1]
    found = [(-lanes(ndc[0])[0], -lanes(ndc[1])[0]), (-lanes(ndc[0])[1], -lanes(ndc[1])[1]),
             (-lanes(ndc[2])[0], -lanes(ndc[3])[0]), (-lanes(ndc[2])[1], -lanes(ndc[3])[1])]
    assert all(abs(f[0] - d[0]) <= 3 and abs(f[1] - d[1]) <= 3 for f, d in zip(found, dc)), found
    assert 16 * 25 < ma < 16 * 80                        # max-chain int8 x 16 (i16x2 scale)
    # Dead RX0/RX1 (stock 2R) get DC 0 and do not poison ANT2/ANT3
    amps2, dc2 = QUAD_CASES["dead_rx0_rx1"]
    ndc2, ma2 = _probe(exe, [(i8x4_words(quad_signal(ns, amps2, dc2, 7)), 1)], ns)[0]
    assert ndc2[0] == 0 and ndc2[1] == 0 and 16 * 20 < ma2 < 16 * 90


def test_ap_quad_probe_into_mode7_end_to_end(tmp_path: Path) -> None:
    """The AP's DC words drive the CP kernel: same bytes as the reference fed with the probe's DC."""
    exe = _quad_probe_harness(tmp_path)
    amps, dc = QUAD_CASES["bench_dc"]
    words = i8x4_words(quad_signal(512, amps, dc, 21))
    ndc = _probe(exe, [(words, 1)], 512)[0][0]
    got = run_kernel(words, 256, [1, 1, 0, 0, *ndc], 7)[0]
    assert got == quad_reference(words, ndc, [1, 1, 0, 0])[0]


def test_ap_hook_streams_quad_as_i8x4_on_the_high_ring() -> None:
    hook = _read("s2_ap_hook.c")
    assert "#define RXDFE_CFG_I8X4     0x00103100u" in hook
    fn = hook[hook.rindex("void run_iq_field_fm("):]
    fn = fn[:fn.index("\n}\n")]
    assert "rxdfe_arm_dma_wait(base, ring_base, ring_len, quad_mrc ? RXDFE_CFG_I8X4 : 0x00103100u," in fn
    # 8 B a sample: QUAD never sets dup2, so the ring stride is that of AUTO and a clean DUAL
    quad = fn[fn.index("if (quad_mrc) {\n#if"):fn.index("} else if (dual_mrc) {")]
    assert "init_mean_abs = quad_pi_probe(psrc, 256u, (x2 ? QUAD_PI_COLD | QUAD_PI_X2 : QUAD_PI_COLD) |\n" in quad
    assert "else init_mean_abs = quad_dc_probe(psrc, 256u, 1u);" in quad and "dup2" not in quad
    # 256 outputs: 8 B each at 15.36 MSPS, 2 slots at 30.72; one antenna at 20 MHz still seeds from 2 KiB
    assert "dup2 = 1;" not in fn and "const uint32_t seed_bytes = (dual_mrc | (quad_mrc & x2)) ? 4096u : 2048u;" in fn
    # at 30.72 MSPS an output is two slots: the probe of the 20 MHz weights doubles its strides
    assert ("if (QUAD_USES_PI(x2)) {\n                        qma = quad_pi_probe(chunk_src, take, g_cp_need_reseed | "
            "(x2 ? QUAD_PI_X2 : 0u) |\n") in fn
    assert "qma = quad_dc_probe(chunk_src, take, g_cp_need_reseed);" in fn
    assert "if (iq_out) mrc4_iq_weights(chunk_src, take, qdc, 0);" in fn
    # at bw=5 QUAD runs as I/Q only
    assert ("if (rate_bad || (quad_mrc && ((bw5 && !iq_out) || !use_cp || decim2_bw || "
            "!(hook_caps() & ODJI_CAP_QUAD))) ||\n            iq_req != iq_out) {") in fn
    assert "const uint32_t ring_base = iq_ring_base();" in fn
    # 16 ring bytes per output only for DUAL dup2 and 30.72 MSPS
    assert "const int      wide           = dup2 | x2;" in fn


RING_LVL_MAIN = r"""
static uint32_t g_scan;
#define REG32(a) (g_scan)
#define L1C_SCAN_BW 0u
static uint8_t g_l1c_4r;
@RING@
int main(void)
{
    /* the request word per tune (q4 as CMD_TUNE_5G computes it) and the ring it gives, then leftovers */
    struct { uint32_t a1; } r, *req = &r;
    for (uint32_t bw = 4u; bw <= 5u; bw++)
        for (r.a1 = 0u; r.a1 <= 2u; r.a1 += 2u) {
            g_scan = bw << 16;
            @Q4@
            g_l1c_4r = (uint8_t)q4;
            printf("%u %u %u %x %x\n", bw, r.a1, q4, iq_ring_base(), iq_ring_max());
        }
    for (uint32_t l = 0u; l <= 3u; l++)
        for (uint32_t bw = 4u; bw <= 5u; bw++) {
            g_scan = bw << 16; g_l1c_4r = (uint8_t)l;
            printf("%u %u %x\n", l, bw, iq_ring_base());
        }
    return 0;
}
"""

# End of L1C's own RXDFE buffers from 0x73200000: they double with 4 chains and again with 20 MHz.
L1C_END = {(4, 0): 0x7323BFFF, (5, 0): 0x73277FFF, (4, 1): 0x73277FFF, (5, 1): 0x732EFFFF}


def test_ap_hook_ring_is_always_above_l1cs_buffers(tmp_path: Path) -> None:
    """iq_ring_base/max and the 4R request value, compiled verbatim: for every tune the ring starts above L1C's
    buffers of that mode, and a leftover 4R layout keeps the higher ring whatever the bandwidth word says."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    ring = "\n".join(re.findall(r"#define IQ_BW5(?:X4)?_(?:DST|MAX)\s+\w+", hook)) + \
        "\n#define IQ_DUMP_DST 0x73240000u\n#define IQ_DUMP_MAX 0x000cc000u\n" + \
        hook[hook.index("static int      iq_bw5(void)"):hook.index("/* q4: 0 = 2R")]
    q4 = re.search(r"const uint32_t q4 = .*;", hook)[0]
    src, exe = tmp_path / "ring.c", tmp_path / "ring.exe"
    src.write_text("#include <stdio.h>\n#include <stdint.h>\n#define ODJI_TUNE_QUAD4R (1u << 1)\n"
                   + RING_LVL_MAIN.replace("@RING@", ring).replace("@Q4@", q4), encoding="utf-8")
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True, timeout=90)
    rows = [ln.split() for ln in subprocess.run([str(exe)], capture_output=True, text=True, check=True,
                                                timeout=30).stdout.splitlines()]
    seen = {(int(bw), int(a1) >> 1): (int(q), int(base, 16), int(size, 16)) for bw, a1, q, base, size in rows[:4]}
    assert seen == {(4, 0): (0, 0x73240000, 0xCC000), (4, 1): (1, 0x73280000, 0x8A000),
                    (5, 0): (0, 0x73280000, 0x8A000), (5, 1): (2, 0x732F4000, 0xB4000)}
    for mode, (_, base, size) in seen.items():
        assert base > L1C_END[mode] and base + size <= 0x733C0000, mode     # the CP's cached window ends there
    left = {(int(l), int(bw)): int(base, 16) for l, bw, base in rows[4:]}
    for (l, bw), base in left.items():
        want = max(L1C_END[(bw, int(l > 0))], L1C_END[(5, 1)] if l >= 2 else 0)
        assert base > want, (l, bw)


def test_both_20_mhz_rings_fit_every_granule() -> None:
    """Ring lengths against the units the read loop steps in, and the limits s2_bw5_v2.h derives from them."""
    snap, v2 = _read("s2_ring_snap.h"), _read("s2_bw5_v2.h")
    align = int(re.search(r"#define RING_SNAP_ALIGN\s+(\d+)u", snap)[1])
    chunk = int(re.search(r"#define RING_SHORT_CHUNK (\d+)u", snap)[1]) * 16
    tick, low = 245760, int(re.search(r"#define BW5V2_YIELD_LOW\s+(\d+)u", v2)[1])
    assert (align, chunk, low) == (768, 65536, 16384)
    for base, size in ((0x73280000, 0x8A000), (0x732F4000, 0xB4000)):
        assert base % 32 == 0 and size % align == 0 and size % 4096 == 0        # cache lines, snaps, DMA
        assert size % 16 == 0                                                   # an output never crosses the wrap
        guard, late = size - tick - 2 * chunk, size - 2 * chunk
        assert low < guard < late and late - low - tick > 0.5 * tick            # room for the wake-up after a yield
        assert low + tick < late and guard + tick + 2 * chunk == size           # a yield from the guard cannot lap


def test_ap_hook_quad_uses_the_8_byte_snap_on_the_high_ring(tmp_path: Path) -> None:
    """Stride, short_ring and the snap threshold as compiled from run_iq_field_fm. 10 MHz QUAD (dup2 = x2 = 0) on the
    high ring holds 4.6 ms, so it takes the normal 2.1 ms lap margin and not the 20 MHz short-ring rules; at 16 B an
    output both high rings take them."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    fn = hook[hook.rindex("void run_iq_field_fm("):]
    a, b = fn.index("    const int      wide           ="), fn.index("    const int      short_ring =")
    stride = fn[a:fn.index("\n#if", a)]
    snap = fn[b:fn.index("    int            v2_due", b)]
    ring_max = "\n".join(re.findall(r"#define IQ_BW5(?:X4)?_MAX\s+\w+", hook)) + "\n#define IQ_DUMP_MAX 0x000cc000u"
    src = tmp_path / "snap.c"
    src.write_text('#include <stdio.h>\n#include <stdint.h>\n#include "s2_bw5_v2.h"\n' + ring_max + r'''
static void run(uint32_t ring_len, int dup2, int x2, int v2_req)
{
''' + stride + "\n" + snap + r'''
    printf("%u %d %d %u\n", samp_shift, short_ring, bw5v2, snap_at);
}
int main(void)
{
    run(IQ_BW5_MAX, 0, 0, 1); run(IQ_BW5_MAX, 0, 1, 1); run(IQ_BW5_MAX, 0, 1, 0);
    run(IQ_BW5X4_MAX, 0, 1, 1); run(IQ_BW5X4_MAX, 0, 1, 0); run(IQ_DUMP_MAX, 1, 0, 1);
    return 0;
}
''', encoding="utf-8")
    exe = tmp_path / "snap.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I", str(ROOT), str(src),
                    "-o", str(exe)], check=True, timeout=90)
    rows = [list(map(int, ln.split())) for ln in
            subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout.splitlines()]
    ring = 0x8A000
    assert rows[0] == [3, 0, 0, ring - (32768 << 3)]                  # QUAD: 8 B a sample, 2.1 ms left to a lap
    assert rows[1] == [4, 1, 1, ring - 2 * 65536]                     # 20 MHz with the v2 rules
    assert rows[2] == [4, 1, 0, ring - 65536 - 245760]                # 20 MHz without them, as before
    assert rows[3] == [4, 1, 1, 0xB4000 - 2 * 65536]                  # the 3 ms ring takes the same rules
    assert rows[4] == [4, 1, 0, 0xB4000 - 65536 - 245760]
    assert rows[5][:3] == [4, 0, 0]                                   # 10 MHz DUAL dup2 on its own ring, as before


def test_ap_hook_writes_the_4r_request_before_the_tune() -> None:
    hook = _read("s2_ap_hook.c")
    assert "#define N3_QUAD4R_FLAG_ADDR  0x7124fff4u" in hook
    tune = hook[hook.index("case CMD_TUNE_5G: {"):]
    tune = tune[:tune.index("case CMD_SET_BW: {")]
    order = ["const uint32_t q4 = (req->a1 & ODJI_TUNE_QUAD4R) ? 1u + (uint32_t)iq_bw5() : 0u;",
             "n3_request_4r(q4);", "tune_5g_sync(nf, &ms);", "if (cur == nf && ms > 0u) g_l1c_4r = (uint8_t)q4;"]
    pos = [tune.index(t) for t in order]
    assert pos == sorted(pos)
    req = _c_func(hook, "static inline void n3_request_4r(uint32_t q4)")
    assert req.index("REG32(N3_QUAD4R_FLAG_ADDR) = q4;") < req.index('"dsb sy') < req.index("g_l1c_4r |= (uint8_t)q4;")
    restore = _c_func(hook, "static void restore_digital_stock(void)")
    assert "n3_request_4r(0u);" in restore
    assert hook.count("REG32(N3_QUAD4R_FLAG_ADDR) =") == 1 and hook.count("n3_request_4r(") == 3
    assert "static uint8_t  g_l1c_4r;" in hook


def test_tune_flag_bit_matches_in_hook_header_and_daemon() -> None:
    pat = r"#define ODJI_TUNE_QUAD4R\s+\((1u << \d+)\)"
    assert re.search(pat, _read("sdr/s2_cp_offload.h"))[1] == re.search(pat, _read("s2_sdr_daemon_n3.c"))[1] == "1u << 1"


# ---- QUAD coherent I/Q (CP_OP_MRC4_IQ_15M / _30M): cp_mrc4_iq_asm, and the AP parameters that drive it ----

def _mrc4_kernel(name: str = "cp_mrc4_iq_asm") -> Kernel:
    """(instructions, labels) of a combiner kernel, parsed like _kernel()."""
    src = _read("s2_cp_hook_n3.c")
    fn = src[src.index(f"void {name}("):]
    two = re.search(r"#define CP_MRC30\(A0, A1, B0, B1\) \\\n((?:.*\\\n)*.*)\n", src).group(1).replace("\\\n", "\n")
    body = fn[fn.index('"push    {r4-r11, lr}'):fn.index('"pop     {r4-r11, pc}')] + '"pop     {r4-r11, pc}\\n\\t"'
    assert "#" not in re.sub(r'"[^"]*"', "", re.sub(r"/\*.*?\*/", "", body, flags=re.S))   # no preprocessor in it
    body = re.sub(r'CP_MRC30\("(\d+)", "(\d+)", "(\d+)", "(\d+)"\)', lambda m: re.sub(
        r'" ([AB][01]) "', lambda k: m.group(("A0", "A1", "B0", "B1").index(k[1]) + 1), two), body)
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    text = "".join(re.findall(r'"([^"]*)"', body)).replace("\\t", " ").replace("\\n", "\n")
    code: list[tuple[str, list[str]]] = []
    labels: dict[str, list[int]] = {}
    for line in text.split("\n"):
        line = line.strip()
        if not line or line.startswith("."):
            continue
        if re.fullmatch(r"\d+:", line):
            labels.setdefault(line[:-1], []).append(len(code))
            continue
        op, _, rest = line.partition(" ")
        code.append((op, [a.strip() for a in re.findall(r"\{[^}]*\}|\[[^\]]*\]|[^,\s][^,]*", rest)]))
    return code, labels


MRC4 = _mrc4_kernel()
MRC4_30M = _mrc4_kernel("cp_mrc4_iq30_asm")
MSTACK = 0xB00000


def run_mrc4(words: list[int], n_out: int, params: list[int], kernel: Kernel = MRC4) -> tuple[bytes, int]:
    """Runs kernel(src, dst, n_out, params); returns (dst bytes, executed instructions).
    Reads outside the ring words, the params or its own stack frame raise (KeyError): the caller's stack
    holds nothing, so a leftover read of a 5th argument fails too."""
    code, labels = kernel
    r = [0] * 16
    mem: dict[int, int] = {}
    out: dict[int, int] = {}
    ring = {SRC + 4 * k: w for k, w in enumerate(words)}

    def ld(a: int) -> int:
        return ring[a] if a in ring else mem[a]

    for k, v in enumerate(params):
        mem[STATE + 4 * k] = v & M32
    r[0], r[1], r[2], r[3], r[13] = SRC, DST, n_out, STATE, MSTACK
    for k in range(4, 12):
        r[k] = 0xDEAD0000 + k
    r[14] = 0xFEEDF00D
    eq = False
    pc = steps = 0

    def val(args: list[str]) -> int:
        a = args[0]
        v = int(a[1:], 0) if a[0] == "#" else r[REGS[a]]
        if len(args) > 1:
            kind, amt = args[1].split()
            n = int(amt[1:])
            v = (s32(v) >> n if kind == "asr" else v << n) & M32
        return v

    def branch(label: str, here: int) -> int:
        pos = labels[label[:-1]]
        return min(p for p in pos if p > here) if label[-1] == "f" else max(p for p in pos if p <= here)

    while True:
        op, a = code[pc]
        steps += 1
        assert steps < 2_000_000
        base = op[:-2] if op.endswith((".w", ".n")) else op
        here, pc = pc, pc + 1
        if base == "pld":
            assert re.fullmatch(r"\[r0, #\d+\]", a[0]), a
        elif base == "push":
            r[13] -= 36
            for k, reg in enumerate([*range(4, 12), 14]):
                mem[r[13] + 4 * k] = r[reg]
        elif base == "pop":
            for k in range(4, 12):
                assert mem[r[13] + 4 * (k - 4)] == 0xDEAD0000 + k, f"r{k} not preserved"
            assert mem[r[13] + 32] == 0xFEEDF00D and r[13] + 36 == MSTACK
            return bytes(out[DST + k] for k in range(2 * n_out)) if n_out else b"", steps
        elif base == "cbz":
            if r[REGS[a[0]]] == 0:
                pc = branch(a[1], here)
        elif base == "bne":
            if not eq:
                pc = branch(a[0], here)
        elif base == "cmp":
            eq = r[REGS[a[0]]] == val(a[1:])
        elif base in ("ldmia", "stmia"):
            regs = [REGS[x.strip()] for x in a[1].strip("{}").split(",")]
            p = REGS[a[0].rstrip("!")]
            assert regs == sorted(regs) and p not in regs
            for k, reg in enumerate(regs):
                if base == "ldmia":
                    r[reg] = ld(r[p] + 4 * k)
                else:
                    mem[r[p] + 4 * k] = r[reg]
            if a[0].endswith("!"):
                r[p] += 4 * len(regs)
        elif base == "ldrd":
            m = re.fullmatch(r"\[(\w+)(?:,\s*#(-?\d+))?\]", a[2])
            addr = r[REGS[m[1]]] + (int(m[2]) if m[2] else 0)
            t, t2 = REGS[a[0]], REGS[a[1]]
            assert t != t2 and REGS[m[1]] not in (t, t2) and addr % 4 == 0
            r[t], r[t2] = ld(addr), ld(addr + 4)
            if len(a) > 3:
                r[REGS[m[1]]] += int(a[3][1:])
        elif base == "ldr":
            m = re.fullmatch(r"\[(\w+)(?:,\s*#(\d+))?\]", a[1])
            r[REGS[a[0]]] = ld(r[REGS[m[1]]] + (int(m[2]) if m[2] else 0))
        elif base == "strh":
            m = re.fullmatch(r"\[(\w+)\]", a[1])
            addr = r[REGS[m[1]]]
            assert DST <= addr < STATE and addr % 2 == 0
            out[addr], out[addr + 1] = r[REGS[a[0]]] & 0xFF, (r[REGS[a[0]]] >> 8) & 0xFF
            r[REGS[m[1]]] += int(a[2][1:])
        elif base == "sxtab16":
            v = r[REGS[a[2]]]
            if len(a) > 3:
                kind, amt = a[3].split()
                assert kind == "ror"
                n = int(amt[1:])
                v = ((v >> n) | (v << (32 - n))) & M32
            lo, hi = lanes(r[REGS[a[1]]])
            r[REGS[a[0]]] = pack(lo + s8(v), hi + s8(v >> 16))
        elif base == "sxtb16":
            v = r[REGS[a[1]]]
            if len(a) > 2:
                assert a[2] == "ror #8"
                v = ((v >> 8) | (v << 24)) & M32
            r[REGS[a[0]]] = pack(s8(v), s8(v >> 16))
        elif base in ("smuad", "smlad"):
            x, y = lanes(r[REGS[a[1]]]), lanes(r[REGS[a[2]]])
            r[REGS[a[0]]] = (x[0] * y[0] + x[1] * y[1] + (r[REGS[a[3]]] if len(a) > 3 else 0)) & M32
        elif base == "ssat":
            assert a[1] == "#8" and a[3] in ("asr #8", "asr #9")
            r[REGS[a[0]]] = max(-128, min(127, s32(r[REGS[a[2]]]) >> int(a[3][5:]))) & M32
        elif base == "bfi":
            lsb, w = int(a[2][1:]), int(a[3][1:])
            mask = ((1 << w) - 1) << lsb
            r[REGS[a[0]]] = r[REGS[a[0]]] & ~mask | (r[REGS[a[1]]] << lsb) & mask
        else:
            a = a if len(a) > 2 else [a[0], *a]                  # "adds r0, #32"
            x, y = r[REGS[a[1]]], val(a[2:])
            r[REGS[a[0]]] = {"add": x + y, "adds": x + y, "sub": x - y}[base] & M32


def mrc4_reference(words: list[int], n_out: int, params: list[int]) -> bytes:
    """What the kernel means: per chain z = (I + ndI) + j(Q + ndQ) from each 8 B slot (16-bit lanes),
    y = sum W_c z_c with W_c = Wr_c + j Wi_c (Q8), each part >> 8 and saturated to int8."""
    nd_i = [*lanes(params[0]), *lanes(params[2])]
    nd_q = [*lanes(params[1]), *lanes(params[3])]
    w_r = [*lanes(params[4]), *lanes(params[6])]
    w_i = [*lanes(params[5]), *lanes(params[7])]
    res = bytearray()
    for n in range(n_out):
        zi, zq = list(nd_i), list(nd_q)
        b = [s8(words[QW * n + (k >> 2)] >> (8 * (k & 3))) for k in range(8)]
        for c in range(4):
            zi[c] += b[2 * c]
            zq[c] += b[2 * c + 1]
        zi, zq = [s16(v) for v in zi], [s16(v) for v in zq]      # the kernel's 16-bit lanes
        oi = sum(w_r[c] * zi[c] - w_i[c] * zq[c] for c in range(4))
        oq = sum(w_i[c] * zi[c] + w_r[c] * zq[c] for c in range(4))
        res += bytes([max(-128, min(127, oi >> 8)) & 0xFF, max(-128, min(127, oq >> 8)) & 0xFF])
    return bytes(res)


def _mrc4_params(rng: random.Random, dc: list[tuple[int, int]], wmax: int) -> list[int]:
    w = [(rng.randint(-wmax, wmax), rng.randint(-wmax, wmax)) for _ in range(4)]
    return [*neg_dc_words(dc), pack(w[0][0], w[1][0]), pack(w[0][1], w[1][1]),
            pack(w[2][0], w[3][0]), pack(w[2][1], w[3][1])]


@pytest.mark.parametrize("case", sorted(QUAD_CASES))
def test_mrc4_iq_kernel_is_the_coherent_combiner(case: str) -> None:
    """Bit-exact: the assembled cp_mrc4_iq_asm against the complex-weight reference, with random Q8 weights
    (also negative, and large enough to saturate) and the bench's per-chain DC (RX1 Q at -73)."""
    amps, dc = QUAD_CASES[case]
    rng = random.Random(len(case) * 7)
    n_out = 64
    words = i8x4_words(quad_signal(n_out, amps, dc, len(case)))
    for wmax in (64, 256, 700):
        params = _mrc4_params(rng, dc, wmax)
        got, steps = run_mrc4(words, n_out, params)
        assert got == mrc4_reference(words, n_out, params), (case, wmax)
        assert steps / n_out <= 27                               # one sample a turn, no calls, no 30M branch


def test_mrc4_iq_kernel_reads_exactly_its_slots_and_writes_2_bytes_a_sample() -> None:
    amps, dc = QUAD_CASES["bench_dc"]
    params = [*neg_dc_words(dc), pack(256, 0), 0, 0, 0]          # chain 0 alone, weight 1.0
    for n_out in (4, 8, 12):
        words = i8x4_words(quad_signal(n_out, amps, dc, n_out))  # run_mrc4 raises on any read past it
        got, _ = run_mrc4(words, n_out, params)
        assert len(got) == 2 * n_out
    # weight 1.0 on chain 0 at 15.36 MSPS: the DC-free RX0 sample itself
    words = i8x4_words(quad_signal(16, amps, dc, 5))
    got, _ = run_mrc4(words, 16, params)
    for n in range(16):
        b = [s8(words[QW * n] >> (8 * k)) for k in range(2)]
        want = [max(-128, min(127, b[0] - dc[0][0])), max(-128, min(127, b[1] - dc[0][1]))]
        assert [s8(got[2 * n]), s8(got[2 * n + 1])] == want


def test_cp_block_dispatches_mrc4_with_the_params_at_seg0() -> None:
    blk = _c_func(_read("s2_cp_hook_n3.c"), "static __attribute__((noinline)) uint32_t cp_demod_block(")
    mrc = blk[blk.index("    if ((op & ~2u) == CP_OP_MRC4_IQ_15M) {"):blk.index("goto done_clean;")]
    assert [op for op in range(1, 11) if (op & ~2) == 8] == [8, 10]
    assert "else         cp_mrc4_iq_asm(src, dst, n_samps, (const uint32_t *)&seg->seg[0][0]);" in mrc
    # op 10: weights from word 4 of seg (= seg[1][1]), 16 ring bytes an output
    assert "if (op & 2u) cp_mrc4_iq30_asm(src, dst, n_samps, (const uint32_t *)&seg->seg[1][1]);" in mrc
    assert "cp_dcache_op((uintptr_t)src, n_samps << ((op >> 1) & 1u) << 3, SCB_DCIMVAC);" in mrc
    assert "out_n = n_samps * 2u;" in mrc
    assert "in30" not in mrc
    hdr = _read("sdr/s2_cp_offload.h")
    assert re.search(r"#define CP_OP_MRC4_IQ_15M\s+8u", hdr) and re.search(r"#define CP_OP_IQ_30M_PAIR\s+9u", hdr)
    assert re.search(r"#define CP_OP_MRC4_IQ_30M\s+10u", hdr)
    idle = _read("s2_cp_hook_n3.c")
    idle = idle[idle.index("void cp_hook_idle(void)"):]
    assert idle.index("c->bench[CP_CAPS3_WORD] = CP_CAPS_IQ_MRC;") < idle.index("c->cp_ready        = CP_READY_MAGIC")
    assert "op >= CP_OP_DEMOD_15M && op <= CP_OP_MRC4_IQ_30M" in idle


def test_cp_caps_word_changed_with_the_20_mhz_ops() -> None:
    """'C30M' hooks run ops 5 and 9, 'C30Q' hooks ops 9 and 10. An AP and a CP hook of different age must not agree on
    20 MHz: the AP reports ODJI_CAP_BW5 only for the word it knows, so such a pair stays at 10 MHz."""
    hdr = _read("sdr/s2_cp_offload.h")
    word = int(re.search(r"#define CP_CAPS_30M\s+0x([0-9a-f]+)u", hdr)[1], 16)
    assert word.to_bytes(4, "little") == b"C30Q" and word != 0x4D303343
    assert "0x4d303343" not in _read("s2_ap_hook.c") and "0x4d303343" not in _read("s2_cp_hook_n3.c")


# ---- QUAD at 20 MHz (CP_OP_MRC4_IQ_30M): cp_mrc4_iq30_asm ----

def dc30_words(params: list[int]) -> list[int]:
    """n3_mrc4_dc30(): 2 x the weighted negated DC, I then Q."""
    d_i, d_q = [*lanes(params[0]), *lanes(params[2])], [*lanes(params[1]), *lanes(params[3])]
    w_r, w_i = [*lanes(params[4]), *lanes(params[6])], [*lanes(params[5]), *lanes(params[7])]
    return [2 * sum(w_r[c] * d_i[c] - w_i[c] * d_q[c] for c in range(4)) & M32,
            2 * sum(w_i[c] * d_i[c] + w_r[c] * d_q[c] for c in range(4)) & M32]


def mrc30_reference(words: list[int], n_out: int, params: list[int]) -> bytes:
    """What op 10 means: per chain z = z[2k] + z[2k+1] + 2 * nd exactly (no halving), y = sum W_c z_c, >> 9, int8."""
    nd_i, nd_q = [*lanes(params[0]), *lanes(params[2])], [*lanes(params[1]), *lanes(params[3])]
    w_r, w_i = [*lanes(params[4]), *lanes(params[6])], [*lanes(params[5]), *lanes(params[7])]
    res = bytearray()
    for n in range(n_out):
        b = [[s8(words[4 * n + 2 * s + (k >> 2)] >> (8 * (k & 3))) for k in range(8)] for s in range(2)]
        z = [(b[0][2 * c] + b[1][2 * c] + 2 * nd_i[c], b[0][2 * c + 1] + b[1][2 * c + 1] + 2 * nd_q[c]) for c in range(4)]
        oi = sum(w_r[c] * z[c][0] - w_i[c] * z[c][1] for c in range(4))
        oq = sum(w_i[c] * z[c][0] + w_r[c] * z[c][1] for c in range(4))
        res += bytes([max(-128, min(127, oi >> 9)) & 0xFF, max(-128, min(127, oq >> 9)) & 0xFF])
    return bytes(res)


@pytest.mark.parametrize("case", sorted(QUAD_CASES))
def test_mrc30_kernel_is_the_pair_sum_combiner(case: str) -> None:
    """Bit-exact against the reference: all chains or the stock 2-chain layout with RX0/RX1 zero, weights up to the
    1,024 of the fast-weights variant, per-chain DC up to the int8 limits."""
    amps, dc = QUAD_CASES[case]
    rng = random.Random(len(case) * 11)
    n_out = 64
    words = i8x4_words(quad_signal(2 * n_out, amps, dc, len(case) + 1))
    for wmax in (64, 256, 1024):
        params = _mrc4_params(rng, dc, wmax)
        got, steps = run_mrc4(words, n_out, params[4:] + dc30_words(params), MRC4_30M)
        assert got == mrc30_reference(words, n_out, params), (case, wmax)
        assert steps / n_out <= 29


def test_mrc30_kernel_extremes_cannot_overflow() -> None:
    """Every byte at an int8 limit, every weight at +/-1,024, every DC at its limit."""
    rng = random.Random(3)
    for _ in range(12):
        words = [sum(rng.choice((0x80, 0x7F)) << (8 * k) for k in range(4)) for _ in range(4 * 8)]
        params = [pack(rng.choice((-127, 128)), rng.choice((-127, 128))) for _ in range(4)] + \
                 [pack(rng.choice((-1024, 1024)), rng.choice((-1024, 1024))) for _ in range(4)]
        assert run_mrc4(words, 8, params[4:] + dc30_words(params), MRC4_30M)[0] == mrc30_reference(words, 8, params)


def test_mrc30_kernel_reads_exactly_its_slots() -> None:
    amps, dc = QUAD_CASES["bench_dc"]
    params = [*neg_dc_words(dc), pack(256, 0), 0, 0, 0]          # chain 0 alone, weight 1.0
    for n_out in (2, 4, 8):                                      # run_mrc4 raises on any read past the job
        words = i8x4_words(quad_signal(2 * n_out, amps, dc, n_out))
        got, _ = run_mrc4(words, n_out, params[4:] + dc30_words(params), MRC4_30M)
        assert len(got) == 2 * n_out
        for n in range(n_out):
            for q in range(2):
                pair = s8(words[4 * n] >> 8 * q) + s8(words[4 * n + 2] >> 8 * q) - 2 * dc[0][q]
                assert s8(got[2 * n + q]) == max(-128, min(127, pair >> 1))
    loop = MRC4_30M[0][MRC4_30M[1]["1"][0]:]
    assert [a for op, a in loop if op == "pld"] == [["[r0, #128]"]]        # one 32 B line a turn, four turns ahead


def test_cp_caps_word_changed_with_the_meaning_of_op_9() -> None:
    """An older CP hook reports 'CIQM' and runs a 4-antenna op 9; this AP hook sends op 9 for one antenna, so it
    must not see I/Q support there at all (it falls back to the FM detectors)."""
    hdr = _read("sdr/s2_cp_offload.h")
    word = int(re.search(r"#define CP_CAPS_IQ_MRC\s+0x([0-9a-f]+)u", hdr)[1], 16)
    assert word.to_bytes(4, "little") == b"CIQ2" and word != 0x4D514943
    assert "0x4d514943" not in _read("s2_ap_hook.c") and "0x4d514943" not in _read("s2_cp_hook_n3.c")


MRC_MAIN = r"""
static cp_ctrl_t g_cpc;
int main(int argc, char **argv)
{
    /* argv: n_slots; n_slots * 2 words on stdin. Prints params[0..7], then the header's reference I/Q. */
    static uint32_t w[1 << 16];
    static int8_t iq[1 << 15];
    unsigned n = 0;
    while (n < (1u << 16) && scanf("%x", &w[n]) == 1) n++;
    const uint32_t ns = (uint32_t)strtoul(argv[1], 0, 0);
    /* argv[2]: x2 = the shipped weights (s2_quad_pi.h) on the ring's 2 slots per output of 20 MHz, pi = on 1 slot as at
     * 10 MHz; without it the old 10 MHz weights of the comparison build */
    const int x2 = argc > 2 && argv[2][0] == 'x';
    uint32_t ma, *const dc = g_pi.w.par;
    if (argc > 2) {
        const uint32_t m = QUAD_PI_COLD | (x2 ? QUAD_PI_X2 : 0u);
        (void)quad_pi_probe(w, 256u, m);
        ma = quad_pi_probe(w, x2 ? ns / 2u : ns, m | QUAD_PI_IQ | QUAD_PI_SLOW);
        for (int i = 0; i < 2; i++) { g_mrc4.wr[i] = dc[4 + 2 * i]; g_mrc4.wi[i] = dc[5 + 2 * i]; }
    } else {
        ma = quad_dc_probe(w, ns, 1);
        mrc4_iq_weights(w, ns, dc, 1);
    }
    mrc4_iq_load(&g_cpc, dc, ma);
    const volatile uint32_t *p = &g_cpc.seg[0][0];
    for (int i = 0; i < 8; i++) printf("%08x ", p[i]);
    printf("%u %u\n", g_cpc.seg_ma, g_cpc.n_seg);
    n3_mrc4_combine_15m_ref(&g_mrc4, w, iq, ns, dc);
    for (uint32_t k = 0; k < ns * 2u; k++) printf("%02x", (unsigned)(uint8_t)iq[k]);
    printf("\n%08x %08x %08x %08x\n", g_mrc4.wr[0], g_mrc4.wi[0], g_mrc4.wr[1], g_mrc4.wi[1]);
    for (int i = 0; i < 4; i++) printf("%08x ", dc[i]);
    printf("\n%08x %08x\n", p[8], p[9]);
    n3_mrc4_combine_30m_ref(&g_mrc4, w, iq, ns / 2u, dc);
    for (uint32_t k = 0; k < ns; k++) printf("%02x", (unsigned)(uint8_t)iq[k]);
    printf("\n");
    return 0;
}
"""


def _mrc_harness(tmp_path: Path) -> Path:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    a = hook.index("static struct {\n    int32_t  dc_q10[8];")
    fn = hook[a:hook.index("\n}\n", hook.index("static __attribute__((noinline)) void mrc4_iq_load(", a)) + 3]
    src = tmp_path / "mrc.c"
    src.write_text('#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include "s2_dcf.h"\n'
                   '#include "s2_cp_offload.h"\n#include "n3_mrc4_iq.h"\n' + fn + MRC_MAIN, encoding="utf-8")
    exe = tmp_path / "mrc.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-attributes",
                    "-DODJI_QUAD_OLD_WEIGHTS",   # both sets of weights
                    "-Wno-unused-function", "-I", str(ROOT), "-I", str(ROOT / "sdr"), str(src), "-o", str(exe)],
                   check=True, timeout=90)
    return exe


def _mrc_lines(exe: Path, words: list[int], n_slots: int, *x2: str) -> list[str]:
    return subprocess.run([str(exe), str(n_slots), *x2], input="\n".join(f"{w:08x}" for w in words),
                          capture_output=True, text=True, check=True, timeout=60).stdout.split("\n")


def _mrc_run(exe: Path, words: list[int], n_slots: int,
             *how: str) -> tuple[list[int], int, int, bytes, list[int], list[int]]:
    out = _mrc_lines(exe, words, n_slots, *how)
    f = out[0].split()
    return ([int(x, 16) for x in f[:8]], int(f[8]), int(f[9]), bytes.fromhex(out[1]),
            [int(x, 16) for x in out[2].split()], [int(x, 16) for x in out[3].split()])


def test_ap_mrc4_params_drive_the_cp_kernel(tmp_path: Path) -> None:
    """quad_dc_probe -> mrc4_iq_weights -> mrc4_iq_load (s2_ap_hook.c, host-compiled) -> cp_mrc4_iq_asm (interpreted),
    byte-identical to n3_mrc4_combine_15m_ref. QUAD runs at 15.36 MSPS only, so the params are the probe's negated
    DC and the weights word for word."""
    exe = _mrc_harness(tmp_path)
    amps, dc = QUAD_CASES["bench_dc"]
    words = i8x4_words(quad_signal(1024, amps, dc, 11))
    params, seg_ma, n_seg, ref, w, ndc = _mrc_run(exe, words, 1024)
    assert n_seg == 0 and seg_ma > 0
    assert params == [*ndc, *w]
    # the weights are a real coherent combiner: sum |W| ~ 256, the strongest chain is the reference (Wi = 0)
    mags = [abs(complex(lanes(w[0])[i], lanes(w[1])[i])) for i in range(2)] + \
           [abs(complex(lanes(w[2])[i], lanes(w[3])[i])) for i in range(2)]
    assert 200 < sum(mags) < 300
    got, _ = run_mrc4(words, 1024, params)
    assert got == ref
    found = [-lanes(params[0])[0], -lanes(params[1])[0]]
    assert abs(found[0] - dc[0][0]) <= 3 and abs(found[1] - dc[0][1]) <= 3


def test_ap_shipped_weights_drive_the_10_mhz_kernel(tmp_path: Path) -> None:
    """quad_pi_probe -> mrc4_iq_load -> op 8, what 10 MHz QUAD runs: byte-identical to n3_mrc4_combine_15m_ref."""
    exe = _mrc_harness(tmp_path)
    for case, seed in (("bench_dc", 11), ("dead_rx0_rx1", 14)):
        words = i8x4_words(quad_signal(1024, *QUAD_CASES[case], seed))
        params, seg_ma, n_seg, ref, w, ndc = _mrc_run(exe, words, 1024, "pi")
        assert n_seg == 0 and seg_ma > 0 and params == [*ndc, *w] and any(w)
        assert run_mrc4(words, 1024, params)[0] == ref
        assert 80 <= max(abs(s8(b)) for b in ref) <= 127, case      # the weights fill int8
        if case == "dead_rx0_rx1":
            assert params[4:6] == [0, 0]


def test_ap_mrc30_params_drive_the_cp_kernel(tmp_path: Path) -> None:
    """quad_pi_probe with 30.72 MSPS strides -> mrc4_iq_load -> op 10: words 4..9 of seg[] (weights, then kI and kQ of
    n3_mrc4_dc30) make the assembled kernel byte-identical to n3_mrc4_combine_30m_ref, with four live chains and with
    the stock two."""
    exe = _mrc_harness(tmp_path)
    for case, seed in (("bench_dc", 12), ("dead_rx0_rx1", 13)):
        words = i8x4_words(quad_signal(1024, *QUAD_CASES[case], seed))
        out = _mrc_lines(exe, words, 1024, "x2")
        params = [int(x, 16) for x in out[0].split()[:8]]
        k = [int(x, 16) for x in out[4].split()]
        assert k == dc30_words(params)
        peak = max(abs(s8(b)) for b in bytes.fromhex(out[5]))
        assert 80 <= peak <= 127, (case, peak)                  # the weights fill int8, whatever the radio's level
        if case == "dead_rx0_rx1":
            assert params[4:6] == [0, 0]                        # and an empty chain gets none
        assert run_mrc4(words, 512, params[4:] + k, MRC4_30M)[0] == bytes.fromhex(out[5])


DUP_MAIN = r"""
int main(void)
{
    static uint32_t w[QUAD_DUP_BYTES / 4u + 4u];
    unsigned n = 0;
    while (n < sizeof w / 4u && scanf("%x", &w[n]) == 1) n++;
    printf("%d\n", quad_ring_dup((const volatile uint16_t *)w));
    return 0;
}
"""


def test_ap_hook_tells_repeated_beats_from_30_msps(tmp_path: Path) -> None:
    """quad_ring_dup (compiled verbatim): a 15.36 MSPS ring with every beat twice is called repeated whichever slot
    each chain changes at, a 30.72 MSPS ring is not, with 4 live chains, 2, or a signal of 1 code; a ring where nothing
    moves is refused."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    fn = hook[hook.index("#define QUAD_DUP_PAIRS"):]
    src, exe = tmp_path / "dup.c", tmp_path / "dup.exe"
    src.write_text("#include <stdint.h>\n#include <stdio.h>\n" + fn[:fn.index("\n}\n") + 3] + DUP_MAIN, encoding="utf-8")
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-attributes", str(src), "-o", str(exe)],
                   check=True, timeout=90)

    def ask(slots: list[list[tuple[int, int]]]) -> int:
        words = i8x4_words(slots)
        assert len(words) * 4 >= 32768 + 16
        return int(subprocess.run([str(exe)], input="\n".join(f"{w:08x}" for w in words), capture_output=True, text=True,
                                  check=True, timeout=30).stdout)

    n = 4100
    for case in ("bench_dc", "dead_rx0_rx1", "noise_only"):
        amps, dc = QUAD_CASES[case]
        clean = quad_signal(n, amps, dc, 17)
        assert ask(clean) == 0, case
        for parity in ((0, 0, 0, 0), (0, 0, 1, 0), (1, 0, 0, 1)):      # captures: ANT2 and ANT3 change at different slots
            twice = [[clean[(k + parity[c]) >> 1][c] for c in range(4)] for k in range(n)]
            assert ask(twice) == 1, (case, parity)
    rng = random.Random(4)
    weak = [[(0, 0), (0, 0), (round(rng.gauss(0, 1)), round(rng.gauss(0, 1))), (0, 0)] for _ in range(n)]
    assert ask(weak) == 0 and ask([weak[k >> 1] for k in range(n)]) == 1
    assert ask([[(0, 0)] * 4] * n) == 1


def test_ap_hook_streams_iq_through_the_cp_ops() -> None:
    hook = _read("s2_ap_hook.c")
    fn = hook[hook.rindex("void run_iq_field_fm("):]
    fn = fn[:fn.index("\n}\n")]
    assert "#define FM_FLG_IQ_OUT  (1u << 17)" in hook
    # I/Q for QUAD (mask 0x0f) and for one antenna at 20 MHz, never for mask 0x0c, only through the CP at full rate
    assert ("const int      iq_out         = (iq_req && (quad_mrc || (bw5 && !dual_mrc)) && use_cp && !decim2_bw &&\n"
            "                                     (hook_caps() & ODJI_CAP_IQ_MRC)) ? 1 : 0;") in fn
    # weights between the probe and the flush (overlapping the CP), params only after the CP is done with seg[]
    q = fn[fn.index("qma = quad_pi_probe(chunk_src, take, g_cp_need_reseed"):]
    assert (q.index("qma = quad_dc_probe(chunk_src, take, g_cp_need_reseed);")
            < q.index("mrc4_iq_weights(chunk_src, take, qdc, 0);")
            < q.index("cp_pipe_flush(&cp_inflight, &cp_pub, &live_mean_abs)") < q.index("mrc4_iq_load(cpc, qdc, qma);"))
    # 2 output bytes a sample everywhere the CP path converts bytes <-> samples
    for t in ("use_cp ? (total_out_bytes >> osh)", "use_cp ? (rem_out >> osh)", "use_cp ? (slot_rem_out >> osh)",
              "use_cp ? (take << osh)", "use_cp ? (miss_s << osh)", "use_cp ? (92160u << osh)"):
        assert t in fn, t
    # 16 ring bytes per output at most (DUAL dup2 and 30.72 MSPS): two gap-filler rate classes
    assert "const uint32_t rsh            = (uint32_t)wide;" in fn
    assert "const uint32_t samp_shift     = 3u + rsh;" in fn
    assert "static uint32_t g_rate_q20[2];" in hook
    # QUAD i8x4 is 8 B a sample like one chain, so its rate is classified as measured
    assert "cls  = rate_class(meas);" in fn and "meas >> quad_mrc" not in fn
    assert "if (bw5 && !dual_mrc && !rate_in_band(meas, rate_nom_q20)) rate_changed = 1;" in fn
    # the 20 MHz DC fit probes the even 30.72 MSPS slots: 4 words per output, as dup2
    assert "const uint32_t ws = wide ? 4u : 2u, b_off = dup2 ? 3u : 1u;" in fn
    # warm resume only into the same output format
    assert "((uint32_t)iq_req << 27)" in fn
    # the next epoch takes the ring format over, and at 20 MHz a gap is timed with the cycle counter, not in ticks
    warm = fn[fn.index("g_warm_ctl == warm_key"):fn.index("    if (!warm_ok) {")]
    assert "x2      = (int)g_warm_x2;" in warm
    assert re.search(r"\(\(bw5 \|\| quad_mrc\)\s*\? rate_ring_lapped\(end_lag, rate_bytes\(DWT_CYCCNT_REG - g_warm_gf\[4\], "
                     r"g_warm_gf\[6\]\), ring_len\)", warm)
    assert "g_warm_x2        = (uint8_t)x2;" in fn[fn.index("g_warm_ctl       = warm_key;"):]
    # a timed-out I/Q job (op 8 or 9) is marked over its 2 bytes a sample
    flush = _c_func(hook, "static int cp_pipe_flush(")
    assert "else if (cp->op >= CP_OP_MRC4_IQ_15M) n <<= 1;" in flush


OP_SEL_MAIN = r"""
#include <stdio.h>
#include <stdint.h>
#include "s2_cp_offload.h"
int main(void)
{
    for (int iq_out = 0; iq_out <= 1; iq_out++)
    for (int quad_mrc = 0; quad_mrc <= 1; quad_mrc++)
    for (int decim2_bw = 0; decim2_bw <= 1; decim2_bw++)
    for (int x2 = 0; x2 <= 1; x2++)
    for (int flag = 0; flag <= 1; flag++) {
        if (x2 && !iq_out) continue;                    /* refused before: 30.72 MSPS runs as I/Q only */
        int dc_fit = flag;
@SEL@
        printf("%d %d %d %d %d %u %d\n", iq_out, quad_mrc, decim2_bw, x2, flag, cp_op, dc_fit);
    }
    return 0;
}
"""


def test_ap_hook_op_and_dc_fit_selection(tmp_path: Path) -> None:
    """cp_op and dc_fit as compiled from run_iq_field_fm: 20 MHz I/Q is op 9 for one antenna and op 10 for mask 0x0f,
    with the chord DC fit on whatever the daemon's dcfit flag says; everything at 15.36 MSPS as before."""
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("no host C compiler")
    hook = _read("s2_ap_hook.c")
    fn = hook[hook.rindex("void run_iq_field_fm("):]
    sel = fn[fn.index("    const uint32_t cp_op          ="):fn.index("#endif", fn.index("    const uint32_t cp_op          ="))]
    src = tmp_path / "sel.c"
    src.write_text(OP_SEL_MAIN.replace("@SEL@", sel), encoding="utf-8")
    exe = tmp_path / "sel.exe"
    subprocess.run([compiler, "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "sdr"), str(src), "-o", str(exe)],
                   check=True, timeout=90)
    for ln in subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=30).stdout.splitlines():
        iq, quad, d2, x2, flag, op, fit = map(int, ln.split())
        if iq:
            assert op == ((10 if x2 else 8) if quad else 9) and fit == 1
        elif quad:
            assert op == 6 and fit == 1
        else:
            assert op == (3 if d2 else 2)
            assert fit == flag


def test_ap_hook_caps_and_itcm_trade() -> None:
    hook = _read("s2_ap_hook.c")
    caps = _c_func(hook, "static uint32_t hook_caps(void)")
    assert ("if (quad && cp->bench[CP_CAPS3_WORD] == CP_CAPS_IQ_MRC)\n#ifndef ODJI_QUAD_OLD_WEIGHTS\n"
            "        quad |= ODJI_CAP_IQ_MRC | ODJI_CAP_IQ_PAIR | ODJI_CAP_CHAIN_DROP | HOOK_CAP_LSCMA;") in caps
    # CMD_IQ_STREAM_I8 (no shipped caller) is out of the N3 CP build: the ITCM it used now holds the I/Q path
    # and so is CMD_IQ_STREAM_RAW, for 20 MHz with 2 or 4 antennas
    assert "#if !defined(ENABLE_CP_OFFLOAD) || defined(TARGET_G3_1400)\n#define ODJI_IQ_STREAM_I8    1\n" in hook
    assert "#define ODJI_IQ_STREAM_RAW   1 " in hook and hook.count("#ifdef ODJI_IQ_STREAM_RAW") == 4
    assert hook.count("#ifdef ODJI_IQ_STREAM_I8") == 2
    assert "#if !defined(TARGET_G3_1400) && defined(ODJI_IQ_STREAM_I8)" in hook
    daemon = _read("s2_sdr_daemon_n3.c")
    assert "CMD_IQ_STREAM_I8, " not in daemon and "CMD_IQ_STREAM_I8," not in daemon
    assert "CMD_IQ_STREAM_RAW, " not in daemon and "CMD_IQ_STREAM_RAW," not in daemon
