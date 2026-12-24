# SPDX-License-Identifier: GPL-3.0-or-later
"""I/Q out (ODJI_CAP_IQ_MRC, FM flag FM_FLG_IQ_OUT): 10 MHz QUAD as coherent 4-antenna MRC and 20 MHz one antenna
pair-averaged, demodulated on the A55. Mostly the daemon side.

The hook side (CP kernel, AP parameters, read loop) is in test_batch2_rate30.py. Here: the bits agree in the
header, hook and daemon; the opt-out file; which antenna setting runs where; the stream request; and the A55
stage that turns the I/Q stream back into the int8 FM bytes the ring has always carried (compiled verbatim from
s2_sdr_daemon_n3.c). Offline only: rates, CPU load and picture quality need the bench."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

ROOT = Path(__file__).resolve().parents[1] / "device" / "analog-sdr"


def _read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8").replace("\r\n", "\n")


DAEMON, HOOK, HDR = _read("s2_sdr_daemon_n3.c"), _read("s2_ap_hook.c"), _read("sdr/s2_cp_offload.h")


def _between(src: str, start: str, end: str) -> str:
    a = src.index(start)
    return src[a:src.index(end, a)]


def _run(tmp_path: Path, code: str) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    src, exe = tmp_path / "t.c", tmp_path / "t.exe"
    src.write_text(code, encoding="utf-8")
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-function", "-Werror",
                    "-I", ROOT / "sdr", src, "-lm", "-o", exe], check=True, timeout=90)
    return subprocess.run([exe], check=True, timeout=60, capture_output=True, text=True).stdout


def test_bits_agree_in_header_hook_and_daemon() -> None:
    cap = r"#define ODJI_CAP_IQ_MRC\s+\((1u << \d+)\)"
    assert re.search(cap, HDR)[1] == re.search(cap, DAEMON)[1] == "1u << 6"
    pair = r"#define ODJI_CAP_IQ_PAIR\s+\((1u << \d+)\)"
    assert re.search(pair, HDR)[1] == re.search(pair, DAEMON)[1] == "1u << 7"
    # the AP hook reports both bits together, and only for a CP hook with the 1-antenna op 9 ('CIQ2')
    assert "quad |= ODJI_CAP_IQ_MRC | ODJI_CAP_IQ_PAIR;" in HOOK
    # bit 7 is free: no other cap of either side uses it
    for src in (HDR, DAEMON):
        assert len(re.findall(r"#define ODJI_CAP_\w+\s+\(1u << 7\)", src)) == 1
    flag = r"#define FM_FLG_IQ_OUT\s+\((1u << \d+)\)"
    assert re.search(flag, HOOK)[1] == re.search(flag, DAEMON)[1] == "1u << 17"
    # 0x20000 is free: the other FM flags of either side stay below it
    for src in (HOOK, DAEMON):
        for v in re.findall(r"#define FM_FLAG_\w+\s+(\d+)u", src):
            assert int(v) < 0x20000
        for v in re.findall(r"#define FM_FLAG_\w+\s+0x([0-9a-f]+)u", src):
            assert int(v, 16) < 0x20000


def test_demodulator_lives_in_the_daemon_only() -> None:
    assert DAEMON.count('#include "n3_iq_demod.h"') == 1
    assert "n3_iq_demod_init(&g_iq_dem);" in DAEMON
    for p in [*ROOT.glob("*.c"), *ROOT.glob("*.h"), *(ROOT.parent / "video0-rx").glob("*.c")]:
        if p.name == "s2_sdr_daemon_n3.c":
            continue
        assert "n3_iq_demod.h" not in p.read_text(encoding="utf-8", errors="replace"), p.name
    hdr = _read("sdr/n3_iq_demod.h")
    assert hdr.startswith("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    # the daemon is -ffreestanding -nostdlib: no libc header or call
    assert "<string.h>" not in hdr and "memset(" not in hdr and "memcpy(" not in hdr


def test_opt_out_file_masks_the_cap_at_every_connect() -> None:
    assert '#define PATH_NO_IQ_MRC        ODJI_DIR "/no_iq_mrc"' in DAEMON
    probe = _between(DAEMON, "static int probe_hook_live(int *fdp)", "\n}\n")
    a = probe.index("g_hook_caps = rsp.status;")
    assert a < probe.index("if ((g_hook_caps & ODJI_CAP_IQ_MRC) && path_exists(PATH_NO_IQ_MRC)) {") \
        < probe.index("g_hook_caps &= ~ODJI_CAP_IQ_MRC;")
    # nothing else reads the file: everything goes through the masked cap
    assert DAEMON.count("PATH_NO_IQ_MRC") == 3


ANT = r'''
#include <stdio.h>
typedef unsigned int u32;
#define ODJI_CAP_QUAD   (1u << 5)
#define ODJI_CAP_IQ_MRC (1u << 6)
static int g_dual_fallback, g_video_mode, g_quad_pa_fallback;
static u32 g_rf_bw, g_hook_caps, g_cp_ready;
'''


def test_quad_and_dual_never_run_at_20_mhz(tmp_path: Path) -> None:
    """20 MHz is always one antenna (AUTO): QUAD i8x4 at 30.72 MSPS is 491.52 MB/s and laps the 2.3 ms ring."""
    defines = "\n".join(re.findall(r"^#define ANT_\w+.*$", DAEMON, re.M))
    use = _between(DAEMON, "static u32 ant_in_use(u32 ant)", "\n}\n") + "\n}\n"
    out = _run(tmp_path, ANT + defines + "\n" + use + r'''
int main(void)
{
    const u32 caps[3] = { 0u, ODJI_CAP_QUAD, ODJI_CAP_QUAD | ODJI_CAP_IQ_MRC };
    for (u32 bw = 4; bw <= 5; bw++)
    for (int c = 0; c < 3; c++)
    for (int vm = 0; vm <= 1; vm++)
    for (u32 cp = 0; cp <= 1; cp++)
    for (int fb = 0; fb <= 1; fb++) {
        g_rf_bw = bw; g_hook_caps = caps[c]; g_video_mode = vm; g_cp_ready = cp; g_dual_fallback = fb;
        printf("%u %d %d %u %d %u %u\n", bw, c, vm, cp, fb, ant_in_use(ANT_QUAD), ant_in_use(ANT_DUAL));
    }
    return 0;
}''')
    rows = [list(map(int, ln.split())) for ln in out.splitlines()]
    assert len(rows) == 48
    for bw, c, vm, cp, fb, quad, dual in rows:
        assert dual == (0 if (fb or bw == 5) else 5)                       # DUAL as before
        runnable = c >= 1 and vm == 0 and cp == 1
        if fb:
            assert quad == 0
        elif bw == 4:
            assert quad == (6 if runnable else 5)                         # 10 MHz: unchanged
        else:
            assert quad == 0                                              # 20 MHz: AUTO, whatever the caps


def test_stream_request_asks_for_iq_for_quad_and_for_20_mhz() -> None:
    loop = _between(DAEMON, "            u32 fm_flags = is_probe ? 0u : (4u | 8u);", "if (is_probe && now_us() < g_div_stale_until_us)")
    # 10 MHz QUAD (coherent MRC) and 20 MHz one antenna (pair average); never a diversity probe, never B/W FAST
    # (20 MHz only from a hook that reports ODJI_CAP_IQ_PAIR: an older one refuses it and costs a radio reset)
    assert ("if (!is_probe && cp_on && cur_vmode != 1 &&\n"
            "                (sel_ant == ANT_QUAD || (g_rf_bw == 5u && (g_hook_caps & ODJI_CAP_IQ_PAIR))) &&\n"
            "                (g_hook_caps & ODJI_CAP_IQ_MRC))\n"
            "                fm_flags |= FM_FLG_IQ_OUT;") in loop
    assert "const u32 req_bytes = (fm_flags & FM_FLG_IQ_OUT) ? (epoch_bytes << 1) : epoch_bytes;" in loop
    # the pipelined request and the one sent compare equal: both carry the I/Q byte count
    assert "struct odji_req want = { ODJI_MAGIC, CMD_IQ_FIELD_FM, req_bytes, asel, gain_word(), fm_flags };" in DAEMON
    assert "s2_cmd_stream_to_ring(fd, CMD_IQ_FIELD_FM, req_bytes, asel, gain_word(), fm_flags," in DAEMON
    # every epoch read knows its format, from the request it answers
    assert "bb_read_epoch(fd, rsp->len, a3, tmo, &req)" in _between(DAEMON, "static int s2_cmd_stream_to_ring(", "\n}\n")
    assert "bb_read_epoch(fd, rsp.len, g_spec_req.a3, tmo, NULL)" in _between(DAEMON, "static int spec_consume(int fd, u32 tmo)\n{", "\n}\n")
    # the largest epoch fits the hook's 8 MiB request cap as I/Q
    epoch = max(int(v) for v in re.findall(r"#define FM_EPOCH_\w+\s+(\d+)u", DAEMON))
    assert 2 * epoch <= 0x00800000 and (2 * epoch) % 2048 == 0
    sig = _between(DAEMON, "static void bb_signal_epoch(int reset_demod)", "\n}\n")
    assert "g_iq_restart = 1;" in sig


STAGE_MAIN = r'''
#include <stdio.h>
#include <stdlib.h>
typedef unsigned char u8; typedef signed char s8; typedef unsigned int u32; typedef unsigned long long u64;
#include "n3_iq_demod.h"
static u8 *g_out; static u32 g_out_n;
static void bb_ring_put(const u8 *src, u32 n) { for (u32 k = 0; k < n; k++) g_out[g_out_n++] = src[k]; }
static void out_str(const char *s) { (void)s; }
@STAGE@
#define N 40000u
static u8 iq[2 * N];
static u8 a[N], b[N];
static u32 rng = 1u;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static void push_split(const u8 *p, u32 n, u8 *dst, int odd)
{
    g_out = dst; g_out_n = 0u; g_iq_restart = 1; g_stream_iq = 1;
    u32 off = 0u;
    while (off < n) {
        u32 len = odd ? (rnd() % 5000u) + 1u : ((rnd() % 2500u) + 1u) * 2u;
        if (len > n - off) len = n - off;
        bb_ring_push(p + off, len);
        off += len;
    }
}
int main(void)
{
    n3_iq_demod_init(&g_iq_dem);
    /* a tone with noise, one marker run (6 ms seize stand-in) and one short (+127, -128) run that is signal */
    for (u32 k = 0; k < N; k++) {
        int i = (int)(60.0 * __builtin_cos(0.7 * k)) + (int)(rnd() % 7u) - 3;
        int q = (int)(60.0 * __builtin_sin(0.7 * k)) + (int)(rnd() % 7u) - 3;
        iq[2 * k] = (u8)(s8)i; iq[2 * k + 1] = (u8)(s8)q;
    }
    for (u32 k = 10000u; k < 12000u; k++) { iq[2 * k] = 0x7f; iq[2 * k + 1] = 0x80; }   /* fill words */
    for (u32 k = 20000u; k < 20010u; k++) { iq[2 * k] = 0x7f; iq[2 * k + 1] = 0x80; }   /* 10 samples: signal */
    for (u32 k = N - 300u; k < N; k++)    { iq[2 * k] = 0x7f; iq[2 * k + 1] = 0x80; }   /* run at the end */
    g_out = a; g_out_n = 0u; g_iq_restart = 1; g_stream_iq = 1;
    bb_ring_push(iq, 2u * N);
    u32 na = g_out_n;
    int marks_ok = 1, sig_ok = 1;
    for (u32 k = 10000u; k < 12000u; k++) marks_ok &= (a[k] == ((k & 1u) ? 0x80 : 0x7f)) || (a[k] == ((k & 1u) ? 0x7f : 0x80));
    for (u32 k = 10001u; k < 12000u; k++) marks_ok &= ((a[k] ^ a[k - 1u]) == 0xff);
    for (u32 k = N - 300u; k < N; k++) marks_ok &= (a[k] == 0x7f || a[k] == 0x80);
    for (u32 k = 20000u; k < 20010u; k++) sig_ok &= !(a[k] == 0x7f || a[k] == 0x80) || a[k + 1] != (a[k] ^ 0xff);
    /* the filter restarts after the run: what follows is what a fresh demodulator makes of it */
    static u8 fresh[N];
    g_out = fresh; g_out_n = 0u; g_iq_restart = 1;
    bb_ring_push(iq + 2u * 12000u, 2u * 8000u);
    int restart_ok = 1;
    for (u32 k = 0; k < 8000u; k++) restart_ok &= (fresh[k] == a[12000u + k]);
    /* tone: 0.7 rad a sample = 0.7 * 128 / pi = 28.5 codes */
    long s = 0; for (u32 k = 1000u; k < 9000u; k++) s += (s8)a[k];
    /* The click blanker's threshold follows a per-call envelope average, so it depends on where USB splits the
     * stream (fixed per framing mode on the goggles). The filter and the detector do not: exact with it off. */
    int splits_ok = 1;
    u32 click_diff = 0u;
    for (int t = 0; t < 20; t++) {
        push_split(iq, 2u * N, b, t & 1);
        splits_ok &= (g_out_n == na);
        for (u32 k = 0; k < na; k++) click_diff += (a[k] != b[k]);
    }
    g_iq_dem.use_click = 0;
    g_out = a; g_out_n = 0u; g_iq_restart = 1;
    bb_ring_push(iq, 2u * N);
    for (int t = 0; t < 20; t++) {
        push_split(iq, 2u * N, b, t & 1);
        splits_ok &= (g_out_n == na);
        for (u32 k = 0; k < na; k++) splits_ok &= (a[k] == b[k]);
    }
    printf("%u %d %d %d %ld %d %u\n", na, marks_ok, sig_ok, restart_ok, s / 8000, splits_ok, click_diff / 20u);
    return 0;
}
'''


def test_iq_stage_makes_one_fm_byte_a_sample_and_keeps_the_markers(tmp_path: Path) -> None:
    stage = _between(DAEMON, "#define FM_FLG_IQ_OUT    (1u << 17)", "/* Read one epoch's samples")
    out = _run(tmp_path, STAGE_MAIN.replace("@STAGE@", stage)).split()
    n, marks, sig, restart, tone, splits, click_diff = (int(v) for v in out)
    assert n == 40000                           # one FM byte per I/Q sample, marker runs included
    assert marks == 1                           # FM_FILL_WORD runs -> FM marker bytes (bb_hole_scan's pattern)
    assert sig == 1                             # a short (+127, -128) run is demodulated as signal
    assert restart == 1                         # IF filter + detector start over behind a marker run
    assert 26 <= tone <= 31                     # 0.7 rad/sample = 28.5 codes
    assert splits == 1                          # any USB split, odd lengths too: the same bytes (blanker off)
    assert click_diff <= 400, click_diff        # blanker on: the threshold moves a little with the split (< 1 %)


def test_stream_thread_reads_through_the_stage() -> None:
    put = _between(DAEMON, "static void bb_ring_put(const u8 *src, u32 n)", "\n}\n")
    assert "bb_hole_scan(src, n, wr, hpa, hpb)" in put           # holes are found on the FM bytes
    push = _between(DAEMON, "static void bb_ring_push(const u8 *src, u32 n)", "\n}\n")
    assert "if (g_stream_iq) iq_ring_push(src, n);" in push and "else             bb_ring_put(src, n);" in push
    epoch = _between(DAEMON, "static int bb_read_epoch(", "\n}\n")
    assert "if (rc != 0) g_iq_restart = 1;" in epoch


def _pipeline_digest(tmp_path: Path, name: str, extra: list[str]) -> str:
    gcc = shutil.which("gcc") or shutil.which("cc")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    exe = tmp_path / f"{name}.exe"
    subprocess.run([gcc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", *extra,
                    ROOT / "sdr" / "test_n3_iq_pipeline.c", "-lm", "-o", exe], check=True, timeout=90)
    out = subprocess.run([exe], check=True, timeout=120, capture_output=True, text=True).stdout
    assert "ALL PASS" in out, out
    return re.search(r"digest=([0-9a-f]{8})", out)[1]


def test_neon_demodulator_computes_the_scalar_bytes(tmp_path: Path) -> None:
    # No aarch64 runner on the host: the NEON path is built against test_neon_emul.h (plain-C lane model of the
    # intrinsics) and must give the scalar path's bytes and end state for LPF on/off x click on/off, odd splits.
    scalar = _pipeline_digest(tmp_path, "scalar", [])
    neon = _pipeline_digest(tmp_path, "neon", ["-DN3_IQ_NEON", "-include", str(ROOT / "sdr" / "test_neon_emul.h")])
    assert scalar == neon
    # ...and the bytes of v0.6.3's demodulator (before the n3_iq_lut_hold fast path, ANALOG_RESEARCH §40.1)
    assert scalar == "bf25f7a9"


def test_lut_hold_fast_path_wiring() -> None:
    hdr = _read("sdr/n3_iq_demod.h")
    blk = _between(hdr, "static inline void n3_iq_demod_block(", "\n}\n")
    # step 4 ORs the blank bits on both paths; step 5 is the kernel that test_n3_iq_pipeline.c checks (case 5b)
    assert "vblank = vorrq_u16(vblank, v);" in blk and "any_blank |= x;" in blk
    assert "pang = n3_iq_lut_hold(st->lut64, ix, len, any_blank, pang, dst_fm + off);" in blk
    hold = _between(hdr, "static inline int8_t n3_iq_lut_hold(", "\n}\n")
    assert "if (!(any_blank & N3_IQ_BLANK)) {" in hold and "return out[len - 1u];" in hold
    assert "LUT hold kernel" in _read("sdr/test_n3_iq_pipeline.c")


def test_demodulator_has_no_whole_block_envelope_pass() -> None:
    hdr = _read("sdr/n3_iq_demod.h")
    blk = _between(hdr, "static inline void n3_iq_demod_block(", "\n}\n")
    # one read of the input (the deinterleave); the envelope comes from the FIR outputs of each tile
    assert blk.count("src_iq") == 2 and "src_iq + 2u * off" in blk
    assert "#define N3_IQ_TILE     256u" in hdr
    assert "vpadalq_u16(vacc" in blk and "n3_iq_disc4(re_lo, im_lo, vthr)" in blk


def test_mrc4_weights_read_each_probe_once() -> None:
    hdr = _read("sdr/n3_mrc4_iq.h")
    assert "#define N3_MRC4_PROBES 24u" in hdr
    fn = _between(hdr, "static inline void n3_mrc4_update_weights(", "\n}\n")
    # the only access to the (uncached SHARERAM) slots: one copy loop into the stack, both passes read the copy
    assert len(re.findall(r"\bsrc\s*[+\[]", fn)) == 1 and "const uint32_t *s = src + (k * step) * 2u;" in fn
    assert fn.count("n3_mrc4_probe(pw + 2u * k, nd, v);") == 2


MRC_TICK_MAIN = r"""
static unsigned g_updates;
static void counting_update(n3_mrc4_state_t *st, const uint32_t *src, uint32_t n, const uint32_t dc[4], int cold)
{
    g_updates++;
    n3_mrc4_update_weights(st, src, n, dc, cold);
}
#define n3_mrc4_update_weights counting_update
@FN@
int main(void)
{
    static uint32_t w[2048 * 2];   /* 8 B a slot */
    for (unsigned k = 0; k < 2048u * 2u; k++) w[k] = 0x10203040u * (k + 1u);
    const uint32_t dc[4] = { 0, 0, 0, 0 };
    unsigned seq[12];
    for (int i = 0; i < 12; i++) {   /* chunk 0 unseeded, chunk 6 a cold seed */
        mrc4_iq_weights(w, 2048u, dc, i == 6);
        seq[i] = g_updates;
    }
    for (int i = 0; i < 12; i++) printf("%u ", seq[i]);
    printf("\n");
    return 0;
}
"""


def test_hook_updates_mrc4_weights_on_seed_and_every_4th_chunk(tmp_path: Path) -> None:
    a = HOOK.index("static n3_mrc4_state_t g_mrc4;")
    fn = HOOK[a:HOOK.index("\n}\n", a) + 3]
    code = "#include <stdint.h>\n#include <stdio.h>\n#include \"n3_mrc4_iq.h\"\n" + MRC_TICK_MAIN.replace("@FN@", fn)
    seq = [int(v) for v in _run(tmp_path, code).split()]
    # chunk 0: first seed; 4: 4th chunk; 6: cold seed (does not advance the count); 9: next 4th chunk
    assert seq == [1, 1, 1, 1, 2, 2, 3, 3, 3, 4, 4, 4]


MRC4_STRIDE_MAIN = r"""
int main(void)
{
    /* 48 slots of 8 B, no padding: chain c of slot k = (k + 10 c, -(k + 10 c)). */
    static uint32_t w[48 * 2];
    int8_t *b = (int8_t *)w;
    for (int k = 0; k < 48; k++)
        for (int c = 0; c < 4; c++) {
            b[8 * k + 2 * c]     = (int8_t)(k + 10 * c);
            b[8 * k + 2 * c + 1] = (int8_t)-(k + 10 * c);
        }
    const uint32_t dc[4] = { 0, 0, 0, 0 };
    n3_mrc4_state_t st;
    int8_t iq[2 * 48];
    for (int c = 0; c < 4; c++) {   /* weight 1.0 on one chain: that chain, sample by sample */
        n3_mrc4_reset(&st);
        st.wr[0] = 0u;
        st.wr[c >> 1] = 256u << (16 * (c & 1));
        n3_mrc4_combine_15m_ref(&st, w, iq, 48u, dc);
        int bad = 0;
        for (int k = 0; k < 48; k++) bad += iq[2 * k] != k + 10 * c || iq[2 * k + 1] != -(k + 10 * c);
        printf("%d ", bad);
    }
    /* the weight probes: slots 0, 2, .. 46 of 48, each 8 B apart */
    n3_mrc4_reset(&st);
    n3_mrc4_update_weights(&st, w, 48u, dc, 1);
    int bad = 0;
    for (int c = 0; c < 4; c++) {
        int32_t p = 0;
        for (int k = 0; k < 48; k += 2) p += 2 * (k + 10 * c) * (k + 10 * c);
        bad += st.pwr[c] != p;
    }
    printf("%d\n", bad);
    return 0;
}
"""


def test_mrc4_reference_steps_8_bytes_a_sample(tmp_path: Path) -> None:
    """n3_mrc4_iq.h on a packed 4-chain ring: combiner and weight probes take every chain of every 8 B slot."""
    code = '#include <stdint.h>\n#include <stdio.h>\n#include "n3_mrc4_iq.h"\n' + MRC4_STRIDE_MAIN
    assert _run(tmp_path, code).split() == ["0"] * 5


# --- 10 MHz QUAD4R cold-start rate check: 15.36 MSPS at 8 B a sample, or the start is refused --------------------

def _cold_rate_gate() -> str:
    fn = HOOK[HOOK.rindex("void run_iq_field_fm("):]
    fn = fn[:fn.index("\n}\n")]
    return _between(fn, "        int rate_bad = 0;", "        if (use_cp) {")


def test_ap_hook_probes_the_ring_rate_for_10_mhz_quad_too() -> None:
    gate = _cold_rate_gate()
    # the probe runs on cold arms at bw=5 and for QUAD at any bandwidth, after the arm (warm resumes skip it)
    fn = HOOK[HOOK.rindex("void run_iq_field_fm("):]
    cold = fn[fn.index("    if (!warm_ok) {"):]
    assert cold.index("rxdfe_arm_dma_wait(") < cold.index("if (bw5 || quad_mrc) {") < cold.index("iq_probe_rate(")
    assert "if (bw5) {\n            /* Only a rate" not in HOOK
    # QUAD is 8 B a sample, classified as measured like one chain; it re-probes a class-0 reading like v2
    assert "cls  = rate_class(meas);" in gate and ">> quad_mrc" not in HOOK
    assert "} while ((v2_req || quad_mrc) && bw5v2_probe_again(cls, ++done));" in gate
    # 30.72 MSPS only at bw=5, and one refusal path that stops the DMA and the seize suppress first
    assert "x2 = (cls == 2u) ? 1 : 0;" in gate
    assert "rate_bad = cls == 0u || (x2 && (!bw5 || !use_cp || dual_mrc || decim2_bw" in gate
    refuse = gate[gate.index("if (rate_bad ||"):]
    assert (refuse.index("rxdfe_stop_dma(base);") < refuse.index("n3_set_seize_suppress(0);")
            < refuse.index("send_rsp(dev, CMD_IQ_FIELD_FM, 0xe0000006u, NULL, 0u);") < refuse.index("return;"))


def test_ap_hook_rate_gate_decisions(tmp_path: Path) -> None:
    """The probe loop and the refusal expression, compiled verbatim from s2_ap_hook.c, on scripted readings."""
    gate = _cold_rate_gate()
    loop = _between(gate, "            uint32_t meas, cls, done = 0u;", "            g_diag[7] = meas;")
    x2 = _between(gate, "            x2 = (cls == 2u) ? 1 : 0;", "\n        }\n")
    rate = _between(_read("sdr/s2_rate.h"), "#define RATE_NOM_Q20", "/* 1/8 moving average")
    bw5v2 = _read("s2_bw5_v2.h")
    again = re.search(r"#define BW5V2_PROBES.*$", bw5v2, re.M)[0] + "\n" + \
        _between(bw5v2, "static inline int bw5v2_probe_again(", "\n}\n") + "\n}\n"
    out = _run(tmp_path, r'''
#include <stdio.h>
#include <stdint.h>
#define ODJI_CAP_BW5 (1u << 0)
''' + rate + again + r'''
static uint32_t g_bw5v2_diag[4], g_seq[3], g_n, g_caps;
static uint32_t hook_caps(void) { return g_caps; }
static uint32_t iq_probe_rate(uint32_t b, uint32_t rb, uint32_t rl, uint32_t *w)
{ (void)b; (void)rb; (void)rl; (void)w; return g_seq[g_n < 2u ? g_n++ : (g_n++, 2u)]; }
static void run(const char *name, int bw5, int quad_mrc, int v2_req, int iq_out, uint32_t m0, uint32_t m1, uint32_t m2)
{
    const uint32_t base = 0u, ring_base = 0u, ring_len = 0u;
    const int use_cp = 1, dual_mrc = 0, decim2_bw = 0;
    uint32_t prev_wr = 0u;
    int x2 = 0, rate_bad = 0;
    g_seq[0] = m0; g_seq[1] = m1; g_seq[2] = m2; g_n = 0u; g_caps = ODJI_CAP_BW5;
    g_bw5v2_diag[0] = g_bw5v2_diag[1] = 0u;
''' + loop + x2 + r'''
    printf("%s %u %u %d %d %u %u\n", name, cls, g_n, x2, rate_bad, g_bw5v2_diag[0], g_bw5v2_diag[1]);
}
int main(void)
{
    const uint32_t N = RATE_NOM_Q20;
    run("q10_ok",       0, 1, 0, 0, 206489u, 0u, 0u);       /* 15.36 MSPS x 8 B, as measured live: starts at once */
    run("q10_iq",       0, 1, 0, 1, 206489u, 0u, 0u);       /* the same as I/Q (the shipped QUAD4R request) */
    run("q10_mixed",    0, 1, 0, 0, 412978u, 0u, 0u);       /* chains in mixed path modes, 16 B a sample: refused */
    run("q10_mixed_iq", 0, 1, 0, 1, 412978u, 0u, 0u);
    run("q10_half",     0, 1, 0, 0, 103244u, 103244u, 103244u);   /* 7.68 MSPS x 8 B: refused */
    run("q10_dead",     0, 1, 0, 1, 0u, 0u, 0u);            /* no flow: refused after three probes */
    run("q10_ramp",     0, 1, 0, 0, 0u, 103244u, 206489u);  /* still ramping: the third probe finds the rate */
    run("q20_x2",       1, 1, 0, 0, 2u * N, 0u, 0u);        /* QUAD at 20 MHz: x2 (refused by the QUAD rule) */
    run("one20_nov2",   1, 0, 0, 0, 0u, N, N);              /* single chain, no v2: one probe as before */
    run("one20_v2",     1, 0, 1, 0, 0u, 0u, 2u * N);        /* single chain, v2: re-probes as before */
    run("one20_15",     1, 0, 0, 0, N, 0u, 0u);             /* single chain FM, 20 MHz request at 15.36 MSPS */
    run("one20_iq",     1, 0, 0, 1, 2u * N, 0u, 0u);        /* single chain I/Q at 30.72 MSPS: op 9 starts */
    run("one20_iq15",   1, 0, 0, 1, N, 0u, 0u);             /* single chain I/Q at 15.36 MSPS: no kernel, refused */
    run("one20_iq_v2",  1, 0, 1, 1, 0u, 0u, 2u * N);        /* I/Q with v2: re-probes, then starts */
    return 0;
}''')
    rows = {r[0]: list(map(int, r[1:])) for r in (ln.split() for ln in out.splitlines())}
    #                      cls probes x2 bad diag0 diag1
    assert rows["q10_ok"]     == [1, 1, 0, 0, 0, 0]
    assert rows["q10_iq"]     == [1, 1, 0, 0, 0, 0]
    assert rows["q10_mixed"]  == rows["q10_mixed_iq"] == [2, 1, 1, 1, 0, 0]
    assert rows["q10_half"]   == rows["q10_dead"] == [0, 3, 0, 1, 2, 0]
    assert rows["q10_ramp"]   == [1, 3, 0, 0, 2, 1]
    assert rows["q20_x2"]     == [2, 1, 1, 0, 0, 0]
    assert rows["one20_nov2"] == [0, 1, 0, 1, 0, 0]
    assert rows["one20_v2"]   == [2, 3, 1, 0, 2, 1]
    assert rows["one20_15"]   == [1, 1, 0, 0, 0, 0]
    assert rows["one20_iq"]   == [2, 1, 1, 0, 0, 0]
    assert rows["one20_iq15"] == [1, 1, 0, 1, 0, 0]
    assert rows["one20_iq_v2"] == [2, 3, 1, 0, 2, 1]


def test_ap_hook_refusal_expression(tmp_path: Path) -> None:
    """The shared 0xe0000006 condition and iq_out, compiled verbatim, over every flag: QUAD is refused at 20 MHz
    (FM and I/Q alike), one-antenna I/Q only runs at 20 MHz, DUAL never as I/Q, and an I/Q request that cannot
    run as one is refused instead of being sent as FM."""
    fn = HOOK[HOOK.rindex("void run_iq_field_fm("):]
    iq = _between(fn, "    const int      iq_out         = (iq_req", ": 0;") + ": 0;"
    cond = _between(_cold_rate_gate(), "        if (rate_bad ||", ") {\n            rxdfe_stop_dma(base);")
    cond = cond[len("        if "):] + ")"
    out = _run(tmp_path, r'''
#include <stdio.h>
#include <stdint.h>
#define ODJI_CAP_QUAD   (1u << 5)
#define ODJI_CAP_IQ_MRC (1u << 6)
static uint32_t g_caps;
static uint32_t hook_caps(void) { return g_caps; }
int main(void)
{
    for (int bw5 = 0; bw5 <= 1; bw5++)
    for (int ants = 1; ants <= 4; ants *= 2)
    for (int iq_req = 0; iq_req <= 1; iq_req++)
    for (int use_cp = 0; use_cp <= 1; use_cp++)
    for (int decim2_bw = 0; decim2_bw <= 1; decim2_bw++)
    for (int caps = 0; caps <= 1; caps++) {
        const int dual_mrc = ants == 2, quad_mrc = ants == 4, rate_bad = 0;
        g_caps = caps ? (ODJI_CAP_QUAD | ODJI_CAP_IQ_MRC) : 0u;
''' + iq + r'''
        const int refused = ''' + cond + r''' ? 1 : 0;
        printf("%d %d %d %d %d %d %d %d\n", bw5, ants, iq_req, use_cp, decim2_bw, caps, iq_out, refused);
    }
    return 0;
}''')
    for ln in out.splitlines():
        bw5, ants, iq_req, use_cp, d2, caps, iq_out, refused = map(int, ln.split())
        assert iq_out == int(bool(iq_req and use_cp and not d2 and caps and (ants == 4 or (bw5 and ants == 1))))
        quad_bad = ants == 4 and (bw5 or not use_cp or d2 or not caps)
        assert refused == int(bool(quad_bad or iq_req != iq_out)), ln
        if ants == 4 and bw5:
            assert refused                                            # never QUAD at 20 MHz
        if bw5 and ants == 1 and use_cp and not d2 and caps:
            assert not refused                                        # 20 MHz AUTO runs, as I/Q or as lag-2 FM


def test_daemon_quad_rate_action(tmp_path: Path) -> None:
    defines = "\n".join(re.findall(r"^#define (?:ANT_|QUAD_RATE_)\w+.*$", DAEMON, re.M))
    fn = _between(DAEMON, "static int quad_rate_action(", "\n}\n") + "\n}\n"
    out = _run(tmp_path, "#include <stdio.h>\ntypedef unsigned int u32;\ntypedef long long s64;\n" + defines + "\n" + fn + r'''
int main(void)
{
    const u32 sites[2] = { 5u, 13u };
    const s64 rcs[2] = { (s64)0xe0000006u, (s64)0xe0000005u };
    for (int s = 0; s < 2; s++)
    for (int r = 0; r < 2; r++)
    for (u32 ant = 0u; ant <= ANT_QUAD; ant++)
    for (u32 bw = 4u; bw <= 5u; bw++)
    for (u32 t = 0u; t <= 3u; t++)
        printf("%u %d %u %u %u %d\n", sites[s], r, ant, bw, t, quad_rate_action(sites[s], rcs[r], ant, bw, t));
    return 0;
}''')
    rows = [list(map(int, ln.split())) for ln in out.splitlines()]
    assert len(rows) == 2 * 2 * 7 * 2 * 4
    for site, r, ant, bw, t, act in rows:
        if site == 5 and r == 0 and ant == 6 and bw == 4:
            assert act == (1 if t < 2 else 2)        # two retunes, then the single-antenna fallback
        else:
            assert act == 0


def test_daemon_retunes_a_10_mhz_quad_rate_refusal_before_falling_back() -> None:
    err = _between(DAEMON, "                    int site5 = (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000005u);",
                   "                    } else {\n                        if (g_stream_err_site == 5u) g_ant_probe_rem = 0u;")
    assert ("quad_rate_action(g_stream_err_site, g_stream_err_rc, sel_ant, g_rf_bw,\n"
            "                                                           quad_rate_tries);") in err
    # bw=5 keeps its own branch (back to 10 MHz); the QUAD branches come before the generic site=5 ones
    i_bw5, i_retune = err.index("0xe0000006u && g_rf_bw == 5u"), err.index("} else if (quad_rate == 1) {")
    i_fb, i_frozen = err.index("} else if (quad_rate == 2) {"), err.index("} else if (site5 && !site5_reclock && q_frozen != 0) {")
    assert i_bw5 < i_retune < i_fb < i_frozen
    retune, fallback = err[i_retune:i_fb], err[i_fb:i_frozen]
    assert "quad_rate_tries++;" in retune and "n3_tune_and_clock(fd, nf)" in retune
    assert "close_sparrow2_bulk10" not in retune and "run_rf_switch" not in retune   # no radio reset
    assert "pipe_pending_reset = 1;" in retune and "bb_pause_worker();" in retune
    assert "g_dual_fallback = 1;" in fallback and "quad_rate_tries = 0u;" in fallback
    assert "n3_tune_and_clock" not in fallback
    # Cold start (start_wait && g_start_tries < START_TRIES_MAX) resets Sparrow2 to recover QUAD4R;
    # mid-flight (else) falls back without resetting the radio.
    assert "if (start_wait && g_start_tries < START_TRIES_MAX) {" in fallback
    reset_br, mid_br = fallback.split("} else {", 1)
    assert "close_sparrow2_bulk10(fd);" in reset_br and "dead_streak = 1u;" in reset_br
    assert "close_sparrow2_bulk10" not in mid_br and "g_dual_fallback = 1;" in mid_br
    # the count is per run of failed cold starts: a good epoch clears it
    ok = _between(DAEMON, "                                          &rsp, 3000) == 0) {", "u64 usb_dt_ms")
    assert "quad_rate_tries = 0u;" in ok
    assert DAEMON.count("u32 quad_rate_tries = 0u;") == 1


# ---- QUAD path modes (sdr/n3_path_align.h PA_TABLE, byte 2 of word 0): chains in different modes run as DUAL ----

def _mode_word(mode: int) -> int:
    return (mode << 16) | 0x5a000000  # mode in byte 2; the other bytes are not read


def test_quad_path_modes_aligned(tmp_path: Path) -> None:
    """quad_path_modes_aligned, compiled verbatim from s2_sdr_daemon_n3.c. Index 0 RX0, 1 RX1, 2 ANT2, 3 ANT3."""
    fn = _between(DAEMON, "static int quad_path_modes_aligned(const u32 tab_w0[4])", "\n}\n") + "\n}\n"
    cases = {
        "all2": [2, 2, 2, 2],
        "all3": [3, 3, 3, 3],
        "rx0_mismatch": [3, 2, 2, 2],
        "rx1_mismatch": [2, 3, 2, 2],
        "ant3_mismatch": [2, 2, 2, 3],
        "uncal_all0": [0, 0, 0, 0],          # not calibrated: fail-open
        "uncal_rx0_0": [0, 3, 3, 3],         # one chain not calibrated: the rest agree
        "uncal_one_valid": [0, 0, 2, 0],     # fewer than two valid modes: not judged
        "unknown_mode": [7, 2, 3, 0xff],     # 7 and 0xff are no path mode; 2 vs 3 still differ
        "unknown_only": [7, 2, 0xff, 2],
    }
    rows = "\n".join("    {%s}," % ", ".join(f"0x{_mode_word(m):08x}u" for m in v) for v in cases.values())
    out = _run(tmp_path, "#include <stdio.h>\ntypedef unsigned int u32;\n" + fn + r'''
static const u32 T[][4] = {
''' + rows + r'''
};
int main(void)
{
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) printf("%d\n", quad_path_modes_aligned(T[i]));
    return 0;
}''')
    got = dict(zip(cases, map(int, out.split())))
    assert got == {"all2": 1, "all3": 1, "rx0_mismatch": 0, "rx1_mismatch": 0, "ant3_mismatch": 0,
                   "uncal_all0": 1, "uncal_rx0_0": 1, "uncal_one_valid": 1, "unknown_mode": 0, "unknown_only": 1}


def test_quad_path_mode_fallback_runs_quad_as_dual(tmp_path: Path) -> None:
    defines = "\n".join(re.findall(r"^#define ANT_\w+.*$", DAEMON, re.M))
    use = _between(DAEMON, "static u32 ant_in_use(u32 ant)", "\n}\n") + "\n}\n"
    out = _run(tmp_path, ANT + defines + "\n" + use + r'''
int main(void)
{
    g_hook_caps = ODJI_CAP_QUAD; g_cp_ready = 1u;
    for (u32 bw = 4; bw <= 5; bw++)
    for (int fb = 0; fb <= 1; fb++) {
        g_rf_bw = bw; g_quad_pa_fallback = fb;
        printf("%u %d %u %u\n", bw, fb, ant_in_use(ANT_QUAD), ant_in_use(ANT_DUAL));
    }
    return 0;
}''')
    assert out.splitlines() == ["4 0 6 5", "4 1 5 5", "5 0 0 0", "5 1 0 0"]


def test_quad_path_mode_check_wiring() -> None:
    """Zero hook bytes: the daemon reads PA_TABLE(0..3) word 0 itself, once a tune, before the QUAD request."""
    assert DAEMON.count('#include "n3_path_align.h"') == 1
    pa = _read("sdr/n3_path_align.h")
    assert "#define PA_TABLE(ant)   (0x731d1c04u + (ant) * 0x1cu)" in pa
    assert "(head[0] >> 16) & 0xffu" in pa  # the mode is byte 2 of word 0 on the hook side too
    chk = _between(DAEMON, "static void quad_path_mode_check(int fd)", "\n}\n")
    assert "s2_cmd(fd, CMD_R32, PA_TABLE(i), 1u, 0, 0, &rsp, &tab[i], 4u, 500) != 0 || rsp.len < 4u" in chk
    assert "g_quad_pa_checked = 1;" in chk
    # a failed read returns before the fallback is set (fail-open: QUAD4R stays)
    i_fail, i_fb = chk.index("keeping QUAD4R"), chk.index("g_quad_pa_fallback = 1;")
    assert chk.index("return;", i_fail) < i_fb
    assert chk.index("if (quad_path_modes_aligned(tab)) return;") < i_fb
    assert '"[quad] path mode mismatch (m0..m3="' in chk and '"), falling back to DUAL\\n"' in chk
    assert "CMD_W32" not in chk and "PA_WR" not in chk  # reads only
    # called before sel_ant is chosen, so the first request of the tune already runs as DUAL
    loop = _between(DAEMON, "            int is_probe = 0;\n            u32 asel;\n", "            if (sel_ant >= 1u && sel_ant <= 4u) {")
    assert "if (!g_quad_pa_checked && ant_in_use(cur_ant) == ANT_QUAD) quad_path_mode_check(fd);" in loop
    assert loop.index("quad_path_mode_check(fd)") < loop.index("const u32 sel_ant = ant_in_use(cur_ant);")
    # cleared by every tune (before the 4R request) and by set-antenna quad
    tune = _between(DAEMON, "static int n3_tune_and_clock(int fd, u32 nf)", "\n}\n")
    assert tune.index("g_quad_pa_fallback = 0;") < tune.index("const u32 ta1 =")
    assert "g_quad_pa_checked = 0;" in tune
    handler = _between(DAEMON, '} else if (starts_with(line, "set-antenna ")) {', "g_ant_set = cur_ant;")
    assert "if (cur_ant == ANT_QUAD) {" in handler
    assert "g_quad_pa_fallback = 0;" in handler and "g_quad_pa_checked = 0;" in handler
    # ant_in_use: QUAD -> DUAL only (never AUTO) on this fallback
    use = _between(DAEMON, "static u32 ant_in_use(u32 ant)", "\n}\n")
    assert "g_video_mode != 1 && !g_quad_pa_fallback &&" in use


def test_quad_pa_plan_one(tmp_path: Path) -> None:
    """quad_pa_plan_one, compiled verbatim from s2_sdr_daemon_n3.c, matches sdr/n3_path_align.h pa_plan."""
    fn = _between(DAEMON, "static u32 quad_pa_plan_one(const u32 old_w[PA_WORDS], u32 res_valid, u32 now_w[PA_WORDS])", "\n}\n") + "\n}\n"
    out = _run(tmp_path, '#include <stdio.h>\n#include <stdint.h>\n#include "n3_path_align.h"\n'
               'typedef uint32_t u32; typedef int32_t s32; typedef int16_t s16;\n' + fn + r'''
static void fill(u32 w[PA_WORDS], u32 mode, int a, int b, int c, int d)
{
    w[0] = (0x5au << 24) | (mode << 16);
    w[1] = pa_pack(a, b);
    w[2] = pa_pack(c, d);
    w[PA_TABLE_WORDS] = (0xa5u << 24) | mode;
    w[PA_TABLE_WORDS + 1u] = (u32)(s32)a;
    w[PA_TABLE_WORDS + 2u] = (u32)(s32)b;
    w[PA_TABLE_WORDS + 3u] = (u32)(s32)c;
    w[PA_TABLE_WORDS + 4u] = (u32)(s32)d;
}
int main(void)
{
    u32 old_w[PA_WORDS], now_w[PA_WORDS];
    /* 1. valid mode-3 shift with small negative d */
    fill(old_w, 3u, 10, 240, 20, -4);
    u32 r1 = quad_pa_plan_one(old_w, 1u, now_w);
    printf("ok %u %08x %08x %08x %08x %d %d %d %d\n", r1, now_w[0], now_w[1], now_w[2], now_w[3],
           (int)(s32)now_w[4], (int)(s32)now_w[5], (int)(s32)now_w[6], (int)(s32)now_w[7]);
    /* 2. wrong mode -> PA_BAD_ENTRY */
    fill(old_w, 2u, 10, 240, 20, 0);
    printf("bad_mode %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    /* 3. low 16 bits non-zero -> PA_BAD_ENTRY */
    fill(old_w, 3u, 10, 240, 20, 0); old_w[0] |= 1u;
    printf("bad_lo %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    /* 4. res_valid == 0 -> PA_BAD_COPY */
    fill(old_w, 3u, 10, 240, 20, 0);
    printf("bad_valid %u\n", quad_pa_plan_one(old_w, 0u, now_w));
    /* 5. result tap mismatch -> PA_BAD_COPY */
    fill(old_w, 3u, 10, 240, 20, 0); old_w[PA_TABLE_WORDS + 2u] = 999u;
    printf("bad_copy %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    /* 6. large d (|d|*32 > sum) -> PA_BAD_TAPS */
    fill(old_w, 3u, 10, 200, 30, 12);
    printf("bad_d %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    /* 7. c+d overflow (> 511) -> PA_BAD_TAPS */
    fill(old_w, 3u, 0, 10, 505, 10);
    printf("bad_ovf %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    /* 8. sum < 128 -> PA_BAD_TAPS */
    fill(old_w, 3u, 0, 100, 10, 0);
    printf("bad_sum %u\n", quad_pa_plan_one(old_w, 1u, now_w));
    return 0;
}''')
    lines = out.splitlines()
    # PA_MOVED=2, PA_BAD_ENTRY=3, PA_BAD_COPY=4, PA_BAD_TAPS=5
    assert lines[0] == "ok 2 5a020000 000a0000 001000f0 a5000002 0 10 240 16"
    assert lines[1:] == [
        "bad_mode 3", "bad_lo 3", "bad_valid 4", "bad_copy 4",
        "bad_d 5", "bad_ovf 5", "bad_sum 5",
    ]


def test_quad_path_align_wiring() -> None:
    """Daemon aligns 4-ant QUAD path modes before CMD_TUNE_5G and restores on revert (0 hook bytes)."""
    tune = _between(DAEMON, "static int n3_tune_and_clock(int fd, u32 nf)", "\n}\n")
    assert "int pa_recheck = (ta1 & ODJI_TUNE_QUAD4R) && quad_path_align(fd) == PA_ALIGN_UNSET;" in tune
    assert tune.index("quad_path_align(fd)") < tune.index("CMD_TUNE_5G")
    align = _between(DAEMON, "static int quad_path_align(int fd)\n{", "\n}\n")
    # Plans all mode-3 chains before writing any, verifies readback, and rolls back on failure
    assert align.index("quad_pa_plan_one") < align.index("quad_pa_write_words")
    assert "if (!quad_pa_holds(fd, i, now_w[i], 0u, PA_WORDS))" in align
    assert "rolled back" in align
    rev = _between(DAEMON, "static void revert_to_stock_digital(int *fdp)", "\n}\n")
    assert "quad_path_align_restore(*fdp);" in rev
    assert rev.index("quad_path_align_restore(*fdp);") < rev.index("close_sparrow2_bulk10(*fdp);")


# ---- issue 62: a radio whose PA_TABLE reads 4,4,4,4 until the first 10 MHz tune measures the chains ----

def test_quad_path_modes_populated(tmp_path: Path) -> None:
    """quad_path_modes_populated, compiled verbatim: at least two chains in mode 2 or 3."""
    fn = _between(DAEMON, "static int quad_path_modes_populated(const u32 tab_w0[4])", "\n}\n") + "\n}\n"
    cases = {
        "unset_4444": ([4, 4, 4, 4], 0),     # issue 62, before the first 10 MHz tune
        "zeros": ([0, 0, 0, 0], 0),
        "one_valid": ([4, 4, 2, 4], 0),
        "two_valid": ([4, 3, 2, 4], 1),
        "mixed_3323": ([3, 3, 2, 3], 1),     # issue 62, after the first tune
        "all2": ([2, 2, 2, 2], 1),
        "unknown": ([7, 0xff, 1, 3], 0),
    }
    rows = "\n".join("    {%s}," % ", ".join(f"0x{_mode_word(m):08x}u" for m in v) for v, _ in cases.values())
    out = _run(tmp_path, "#include <stdio.h>\ntypedef unsigned int u32;\n" + fn + r'''
static const u32 T[][4] = {
''' + rows + r'''
};
int main(void)
{
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) printf("%d\n", quad_path_modes_populated(T[i]));
    return 0;
}''')
    assert dict(zip(cases, map(int, out.split()))) == {k: want for k, (_, want) in cases.items()}


# A radio with path-mode tables. A tune to another channel is a slot switch: L1C takes PA_TABLE then (live), and
# the first QUAD4R switch measures the chains into a table that holds no modes yet (measure; 0x100 = result not
# valid, so that chain cannot be moved). Past DJI's start-up schedule, so first_tune_gate does not wait.
PA_RADIO = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef int16_t s16; typedef uint32_t u32; typedef int32_t s32;
typedef unsigned long long u64; typedef long long s64;
#include "n3_path_align.h"
@DEFINES@
struct odji_rsp { u32 magic, cmd, status, len; };
static int g_dual_fallback, g_video_mode;
static u32 g_rf_bw = 4u, g_hook_caps = ODJI_CAP_QUAD, g_cp_ready = 1u;
static u64 t_ms = 9000u;
static u32 hold = 0x7320e040u, cur_nf = 0x0a00u;
static u32 tab[4][7], res[4][9], measure[4], live[4];
static int switches, pa_writes;
static void sleep_ms(u32 ms) { t_ms += ms; }
static void log_write(int fd, const char *s, size_t n) { (void)fd; fwrite(s, 1, n, stdout); }
static void out_str(const char *s) { fputs(s, stdout); }
static void set_chain(u32 i, u32 m)
{
    static const s32 t[4] = { 10, 240, 20, -4 };       /* as mode 3, these taps move to mode 2 */
    tab[i][0] = 0x5a000000u | ((m & 0xffu) << 16);
    tab[i][1] = pa_pack(t[0], t[1]);
    tab[i][2] = pa_pack(t[2], t[3]);
    res[i][0] = 0xa5000000u | (m & 0xffu);
    for (u32 k = 0u; k < 4u; k++) res[i][1u + k] = (u32)t[k];
    res[i][8] = (m & 0x100u) ? 0u : 1u;
}
static u32 mode(u32 i) { return (tab[i][0] >> 16) & 0xffu; }
static u32 *pa_word(u32 a)
{
    for (u32 i = 0u; i < 4u; i++) {
        if (a >= PA_TABLE(i) && a < PA_TABLE(i) + 7u * 4u) return &tab[i][(a - PA_TABLE(i)) / 4u];
        if (a >= PA_RESULT(i) && a < PA_RESULT(i) + 9u * 4u) return &res[i][(a - PA_RESULT(i)) / 4u];
    }
    return NULL;
}
static u32 reg(u32 a)
{
    const u32 *p = pa_word(a);
    if (p) return *p;
    switch (a) {
    case 0x712070a0u: return (u32)(2u * t_ms) << 16;
    case 0x712070a4u: return (u32)(2u * t_ms - 3u) & 0xffffu;
    case 0x71238dacu: return 4u | (cur_nf << 16);
    case 0x73029db0u: return hold;
    }
    return 0u;
}
static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    (void)fd; (void)a2; (void)a3; (void)tmo;
    u32 *w = (u32 *)payload;
    t_ms += 1u;
    rsp->status = 0u; rsp->len = 0u;
    switch (cmd) {
    case CMD_PING: w[0] = (u32)t_ms; rsp->len = 32u; break;
    case CMD_R32:
        for (u32 i = 0u; i < a1 && i * 4u < max_len; i++) w[i] = reg(a0 + 4u * i);
        rsp->len = 4u * a1; break;
    case CMD_W32: {
        u32 *p = pa_word(a0);
        if (p) { *p = a1; pa_writes++; }
        if (a0 == 0x73029db0u) hold = a1;
        w[0] = a1; rsp->len = 4u; break;
    }
    case CMD_SET_BW: w[0] = a0 << 16; rsp->len = 4u; break;
    case CMD_TUNE_5G:
        printf("T %04x\n", a0);
        if (a0 == cur_nf) { w[0] = cur_nf; w[1] = 0u; rsp->len = 8u; break; }   /* the channel in use */
        if (hold != 0x7320d040u) { printf("SWITCH WITH HOLD SET\n"); }
        t_ms += 40u; cur_nf = a0; w[0] = a0; w[1] = 40u; switches++;
        u32 set = 0u;
        for (u32 i = 0u; i < 4u; i++) set += mode(i) == 2u || mode(i) == 3u;
        if ((a1 & ODJI_TUNE_QUAD4R) && set < 2u)
            for (u32 i = 0u; i < 4u; i++) set_chain(i, measure[i]);
        for (u32 i = 0u; i < 4u; i++) live[i] = mode(i);
        rsp->len = 8u; break;
    }
    return 0;
}
'''


def _pa_receiver() -> str:
    defines = "\n".join(re.findall(r"^#define (?:CMD_(?:PING|R32|W32|TUNE_5G|SET_BW)|ODJI_TUNE_\w+|ODJI_CAP_QUAD|ANT_\w+)\b.*$",
                                   DAEMON, re.M))
    helpers = _between(DAEMON, "static char *buf_str(char *p, const char *s)", "static u32 parse_hex(const char *s)")
    first = _between(DAEMON, "static const u32 k_phy_arg1_ms[]", "/* Release/re-apply the N3")
    quad = _between(DAEMON, "static u32 ant_in_use(u32 ant)", "/* 10 MHz QUAD4R refused at a cold start")
    return (PA_RADIO.replace("@DEFINES@", defines) + helpers
            + _between(DAEMON, "static int g_start_trace;", "\n") + "\n"
            + _between(DAEMON, "static void start_trace(int fd, const char *step)", "\n}\n") + "\n}\n"
            + _between(DAEMON, "static void trace_tune(int fd, u32 want, int trc, const u32 *tres)", "\n}\n") + "\n}\n"
            + _between(DAEMON, "static int l1c_c001_queue_frozen(int fd)\n{", "\n}\n") + "\n}\n"
            + first
            + _between(DAEMON, "static void n3_set_slot_hold(int fd, int hold)", "\n}\n") + "\n}\n"
            + _between(DAEMON, "static int n3_tune_and_clock(int fd, u32 nf)", "\n}\n") + "\n}\n"
            + quad)


def _pa_start(tmp_path: Path, boot: list[int], measure: list[int], first: int) -> dict[str, Any]:
    """One start: boot modes, n3_tune_and_clock, the stream loop's quad_path_mode_check and antenna, then the
    revert's quad_path_align_restore."""
    pragmas = ('#pragma GCC diagnostic ignored "-Wsign-compare"\n'
               '#if !defined(__clang__)\n#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"\n#endif\n')
    out = _run(tmp_path, pragmas + _pa_receiver() + r'''
static void modes(const char *tag, const u32 *m) { printf("%s %u,%u,%u,%u\n", tag, m[0], m[1], m[2], m[3]); }
int main(void)
{
    static const u32 boot[4] = { @BOOT@ }, meas[4] = { @MEASURE@ };
    for (u32 i = 0u; i < 4u; i++) { set_chain(i, boot[i]); measure[i] = meas[i]; }
    g_ant_set = ANT_QUAD;
    g_first_tune = @FIRST@u;
    int rc = n3_tune_and_clock(3, 0x0a3cu);
    g_first_tune = 0u;
    if (!g_quad_pa_checked && ant_in_use(g_ant_set) == ANT_QUAD) quad_path_mode_check(3);
    u32 tabm[4];
    for (u32 i = 0u; i < 4u; i++) tabm[i] = mode(i);
    printf("rc=%d switches=%d hold=%08x moved=%x fallback=%d ant=%u writes=%d\n",
           rc, switches, hold, g_quad_pa_moved_mask, g_quad_pa_fallback, ant_in_use(g_ant_set), pa_writes);
    modes("live", live); modes("table", tabm);
    quad_path_align_restore(3);
    for (u32 i = 0u; i < 4u; i++) tabm[i] = mode(i);
    modes("restored", tabm);
    printf("moved_after_restore=%x\n", g_quad_pa_moved_mask);
    return 0;
}'''.replace("@BOOT@", ", ".join(f"{m}u" for m in boot)).replace("@MEASURE@", ", ".join(f"{m}u" for m in measure))
        .replace("@FIRST@", str(first)))
    m = re.search(r"rc=(-?\d+) switches=(\d+) hold=(\w+) moved=(\w+) fallback=(\d+) ant=(\d+) writes=(\d+)", out)
    assert m and "SWITCH WITH HOLD SET" not in out, out
    grab = lambda tag: [int(x) for x in re.search(rf"^{tag} (\S+)$", out, re.M)[1].split(",")]
    return {"rc": int(m[1]), "switches": int(m[2]), "hold": int(m[3], 16), "moved": int(m[4], 16),
            "fallback": int(m[5]), "ant": int(m[6]), "writes": int(m[7]), "tuned": re.findall(r"^T (\w{4})$", out, re.M),
            "live": grab("live"), "table": grab("table"), "restored": grab("restored"),
            "moved_after_restore": int(re.search(r"moved_after_restore=(\w+)", out)[1], 16), "out": out}


def test_quad_unset_modes_align_after_the_first_tune_and_retune_once(tmp_path: Path) -> None:
    """Issue 62: 4,4,4,4 before the first tune, 3,3,2,3 after it. Aligned 3 -> 2 after the tune, then two single
    hops (nf -> aux -> nf), so L1C runs all four chains in mode 2 and the stream starts as QUAD (no DUAL fallback,
    which would commit a frame and end start_wait). The stop restores the measured modes."""
    r = _pa_start(tmp_path, [4, 4, 4, 4], [3, 3, 2, 3], first=1)
    assert r["rc"] == 0 and r["hold"] == 0x7320E040
    assert r["tuned"] == ["0a3c", "0a3d", "0a3c"] and r["switches"] == 3
    assert r["live"] == [2, 2, 2, 2] and r["table"] == [2, 2, 2, 2]
    assert r["moved"] == 0xB and r["fallback"] == 0 and r["ant"] == 6
    assert "[quad] path modes not set yet (m0..m3=4,4,4,4)" in r["out"]
    assert "[quad] aligned path modes 3->2 (mask=0xb, was m0..m3=3,3,2,3)" in r["out"]
    assert "path mode mismatch" not in r["out"]
    assert r["restored"] == [3, 3, 2, 3] and r["moved_after_restore"] == 0


def test_quad_unset_modes_on_an_ordinary_retune_take_one_more_retune(tmp_path: Path) -> None:
    r = _pa_start(tmp_path, [4, 4, 4, 4], [3, 3, 2, 3], first=0)
    assert r["rc"] == 0 and r["tuned"] == ["0a3d", "0a3c", "0a3d", "0a3c"]
    assert r["live"] == [2, 2, 2, 2] and r["fallback"] == 0 and r["ant"] == 6
    assert r["restored"] == [3, 3, 2, 3]


def test_quad_modes_already_set_align_before_the_tune_with_no_extra_hop(tmp_path: Path) -> None:
    """A unit that boots with modes (3,2,3,3, live-verified 2026-12-21) behaves as before: aligned before the tune."""
    r = _pa_start(tmp_path, [3, 2, 3, 3], [3, 3, 2, 3], first=1)
    assert r["rc"] == 0 and r["tuned"] == ["0a3c"] and r["switches"] == 1
    assert r["live"] == [2, 2, 2, 2] and r["moved"] == 0xD and r["fallback"] == 0 and r["ant"] == 6
    assert "[quad] aligned path modes 3->2 (mask=0xd, was m0..m3=3,2,3,3)" in r["out"]
    assert "not set yet" not in r["out"] and "one more" not in r["out"]
    assert r["restored"] == [3, 2, 3, 3] and r["moved_after_restore"] == 0


@pytest.mark.parametrize("measure, live", [
    ([2, 2, 2, 2], [2, 2, 2, 2]),        # the tune sets aligned modes: nothing to move
    ([4, 4, 4, 4], [4, 4, 4, 4]),        # still unset after the tune: not judged, and no loop
])
def test_quad_unset_modes_that_need_no_move_take_no_extra_hop(tmp_path: Path, measure: list[int], live: list[int]) -> None:
    r = _pa_start(tmp_path, [4, 4, 4, 4], measure, first=1)
    assert r["rc"] == 0 and r["tuned"] == ["0a3c"] and r["switches"] == 1
    assert r["live"] == live and r["moved"] == 0 and r["writes"] == 0
    assert r["fallback"] == 0 and r["ant"] == 6
    assert r["out"].count("[quad] path modes not set yet") == (2 if measure[0] == 4 else 1)
    assert "one more" not in r["out"]


def test_quad_unset_modes_that_cannot_move_still_fall_back_to_dual(tmp_path: Path) -> None:
    """A measured chain whose result is not valid is refused: no extra hop, nothing written, and
    quad_path_mode_check stays the safety net (DUAL), as before."""
    r = _pa_start(tmp_path, [4, 4, 4, 4], [3, 0x103, 2, 3], first=1)
    assert r["rc"] == 0 and r["tuned"] == ["0a3c"] and r["writes"] == 0 and r["moved"] == 0
    assert "[quad] path align refused ant=1 code=4" in r["out"]
    assert r["fallback"] == 1 and r["ant"] == 5

