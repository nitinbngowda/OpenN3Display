# SPDX-License-Identifier: GPL-3.0-or-later
"""PC streaming polish (2026-12-14 audit P1-10): latest-frame mailbox, frame-rate
cap, on-demand IDR back-channel, receiver/sender reconnect, reproducible sender."""

from __future__ import annotations

import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
from unittest.mock import patch

import pytest

from openn3display import cli
from openn3display.config import StreamConfig, load_settings, save_settings
from openn3display.streamer import StreamWorker, build_native_sender_cmd

REPO = Path(__file__).resolve().parents[1]
RX_DIR = REPO / "device" / "video0-rx"
RX_SRC = (RX_DIR / "n3_video0_rx.c").read_text(encoding="utf-8")
LINK_H = (RX_DIR / "v0_link.h").read_text(encoding="utf-8")
SERVE_H = (RX_DIR / "v0_rx_serve.h").read_text(encoding="utf-8")
SENDER_DIR = REPO / "host" / "dxgi-nvenc-sender"
SENDER_SRC = (SENDER_DIR / "n3_dxgi_nvenc.cpp").read_text(encoding="utf-8")


def _arg(cmd: list[str], flag: str) -> str:
    return cmd[cmd.index(flag) + 1]


# --------------------------------------------------------------- sender argv


def test_sender_cmd_defaults_cap_at_fps_and_reconnect() -> None:
    cfg = StreamConfig()
    cmd = build_native_sender_cmd(cfg, "sender.exe")
    assert cmd[0] == "sender.exe"
    assert _arg(cmd, "--fps") == "60"
    assert _arg(cmd, "--max-fps") == "60"  # 144 Hz desktops are capped at the stream rate
    assert _arg(cmd, "--reconnect-sec") == "10"
    assert _arg(cmd, "--gop") == "120"  # legacy periodic-IDR fallback only
    assert _arg(cmd, "--host") == cfg.host
    assert _arg(cmd, "--bitrate") == "12000000"
    assert "--dry-run" not in cmd and "--duration" not in cmd


def test_sender_cmd_explicit_cap_transport_and_dry_run() -> None:
    cfg = StreamConfig(fps=120, max_fps=90, reconnect_sec=2.5, transport_mode="usb-adb", duration_sec=3)
    cmd = build_native_sender_cmd(cfg, "s.exe", dry_run=True)
    assert _arg(cmd, "--fps") == "120"
    assert _arg(cmd, "--max-fps") == "90"
    assert _arg(cmd, "--reconnect-sec") == "2.5"
    assert _arg(cmd, "--host") == "127.0.0.1"
    assert _arg(cmd, "--duration") == "3.000"
    assert cmd[-1] == "--dry-run"
    # Every value flag is one the sender actually parses.
    for flag in (a for a in cmd if a.startswith("--") and a != "--dry-run"):
        assert f'a == "{flag}"' in SENDER_SRC, flag


def test_sender_cmd_reconnect_zero_keeps_legacy_exit() -> None:
    cmd = build_native_sender_cmd(StreamConfig(reconnect_sec=0), "s.exe")
    assert _arg(cmd, "--reconnect-sec") == "0"


@pytest.mark.parametrize(
    "field,value",
    [("max_fps", 5), ("max_fps", 241), ("max_fps", -1), ("max_fps", True), ("reconnect_sec", -1),
     ("reconnect_sec", 121), ("reconnect_sec", float("nan")), ("reconnect_sec", "5")],
)
def test_config_rejects_bad_stream_options(field: str, value: object) -> None:
    cfg = StreamConfig(**{field: value})  # type: ignore[arg-type]
    with pytest.raises(ValueError):
        cfg.validate()


def test_old_settings_file_gets_new_defaults(tmp_path: Path) -> None:
    p = tmp_path / "settings.json"
    p.write_text('{"fps": 90, "gop": 120}', encoding="utf-8")
    cfg = load_settings(p)
    assert cfg.fps == 90 and cfg.max_fps == 0 and cfg.reconnect_sec == 10.0
    assert cfg.effective_max_fps() == 90
    cfg.max_fps = 60
    cfg.reconnect_sec = 4.0
    save_settings(cfg, p)
    again = load_settings(p)
    assert again.max_fps == 60 and again.reconnect_sec == 4.0 and again.effective_max_fps() == 60


def test_cli_plumbs_max_fps_and_reconnect() -> None:
    seen: dict[str, StreamConfig] = {}

    class FakeWorker:
        def __init__(self, cfg: StreamConfig, **_kw: object) -> None:
            seen["cfg"] = cfg

        def run(self):  # noqa: ANN201
            from openn3display.streamer import StreamStats

            return StreamStats(frames=1)

    with patch.object(cli, "load_settings", return_value=StreamConfig()), patch.object(cli, "StreamWorker", FakeWorker):
        rc = cli.main(["stream", "--no-device-launch", "--max-fps", "75", "--reconnect-sec", "3"])
    assert rc == 0
    assert seen["cfg"].max_fps == 75 and seen["cfg"].reconnect_sec == 3.0
    with patch.object(cli, "load_settings", return_value=StreamConfig()), patch.object(cli, "StreamWorker", FakeWorker):
        assert cli.main(["stream", "--no-device-launch", "--max-fps", "5"]) == 2


class _FakeProc:
    def __init__(self, lines: list[str], rc: int = 0) -> None:
        self.stdout = io.StringIO("".join(lines))
        self.stderr = None
        self.returncode = rc

    def poll(self) -> int:
        return self.returncode

    def wait(self, timeout: float | None = None) -> int:
        return self.returncode

    def terminate(self) -> None:
        pass

    def kill(self) -> None:
        pass


def test_native_worker_logs_link_events_and_parses_extended_stats() -> None:
    lines = [
        "STATS frames=1 idr=1 fps=0.0 mbps=0.00 send_ms=0.10 au=629 reconnects=0 idr_req=0\n",
        "LINK backchannel=1\n",
        "LINK state=reconnecting window_s=10.0\n",
        "LINK state=connected attempts=2\n",
        "STATS frames=90 idr=2 fps=60.0 mbps=11.50 send_ms=0.40 au=20000 reconnects=1 idr_req=1\n",
    ]
    logs: list[str] = []
    stats = []
    proc = _FakeProc(lines)
    with patch("openn3display.streamer.find_dxgi_nvenc", return_value="fake.exe"), patch(
        "openn3display.streamer.subprocess.Popen", return_value=proc
    ) as popen:
        w = StreamWorker(StreamConfig(encoder_mode="dxgi-nvenc"), on_stats=stats.append, on_log=logs.append)
        out = w.run()
    argv = popen.call_args.args[0]
    assert "--max-fps" in argv and "--reconnect-sec" in argv
    assert out.frames == 90 and out.idr_frames == 2 and out.last_au_bytes == 20000
    assert any("LINK state=reconnecting" in m for m in logs)
    assert any("LINK backchannel=1" in m for m in logs)


def test_native_worker_reports_failure_after_reconnect_window() -> None:
    proc = _FakeProc(["LINK state=reconnecting window_s=10.0\n"], rc=7)
    with patch("openn3display.streamer.find_dxgi_nvenc", return_value="fake.exe"), patch(
        "openn3display.streamer.subprocess.Popen", return_value=proc
    ):
        with pytest.raises(RuntimeError, match="code 7"):
            StreamWorker(StreamConfig(encoder_mode="dxgi-nvenc")).run()


@pytest.mark.parametrize(
    "extra,expect",
    [({}, []), ({"csv_log_path": "f.csv"}, ["--csv"]), ({"bufsize": "800K"}, ["--bufsize"]),
     ({"csv_log_path": "f.csv", "bufsize": "800K"}, ["--csv", "--bufsize"])],
)
def test_native_worker_warns_about_ffmpeg_only_options(extra: dict, expect: list[str], tmp_path: Path) -> None:
    """Issue #29 #13: --csv and --bufsize do nothing in dxgi-nvenc mode; say so instead of dropping them."""
    logs: list[str] = []
    if "csv_log_path" in extra:
        extra = {**extra, "csv_log_path": str(tmp_path / "f.csv")}
    with patch("openn3display.streamer.find_dxgi_nvenc", return_value="fake.exe"), patch(
        "openn3display.streamer.subprocess.Popen", return_value=_FakeProc([])
    ):
        StreamWorker(StreamConfig(encoder_mode="dxgi-nvenc", **extra), on_log=logs.append).run()
    warned = [m for m in logs if "ignored in dxgi-nvenc mode" in m]
    assert [flag for flag in ("--csv", "--bufsize") if any(flag in m for m in warned)] == expect
    assert len(warned) == len(expect)
    assert not (tmp_path / "f.csv").exists()  # the native path never opens it


# ------------------------------------------------------- sender source checks


def test_sender_is_reproducible_and_has_no_build_timestamp() -> None:
    assert "__DATE__" not in SENDER_SRC and "__TIME__" not in SENDER_SRC
    assert re.search(r'#define N3_SENDER_VERSION "\d+\.\d+\.\d+"', SENDER_SRC)
    build = (SENDER_DIR / "build.ps1").read_text(encoding="utf-8")
    assert "--no-insert-timestamp" in build
    exe = SENDER_DIR / "n3_dxgi_nvenc.exe"
    want = (SENDER_DIR / "SHA256SUMS.txt").read_text(encoding="utf-8").split()[0]
    assert hashlib.sha256(exe.read_bytes()).hexdigest() == want


def test_sender_uses_shared_link_logic() -> None:
    assert '#include "../../device/video0-rx/v0_link.h"' in SENDER_SRC
    # Infinite GOP; every IDR is forced by the policy (connect, request, legacy cadence).
    assert "enc_cfg.gopLength = NVENC_INFINITE_GOPLENGTH" in SENDER_SRC
    assert "idrPeriod = NVENC_INFINITE_GOPLENGTH" in SENDER_SRC
    assert "v0_idr_should_force(&idr)" in SENDER_SRC and "v0_idr_on_connect(&idr)" in SENDER_SRC
    assert "v0_pace_ready(&pace" in SENDER_SRC and "v0_pace_mark(&pace" in SENDER_SRC
    assert "poll_backchannel(sock, bc, idr)" in SENDER_SRC
    # A send failure reconnects instead of exiting; access loss no longer gives up at 2.5 s.
    loop = SENDER_SRC[SENDER_SRC.index("if (!send_ok) {"):]
    assert loop.index("link_down = true") < loop.index("continue;")
    assert "attempt < 25" not in SENDER_SRC
    assert "access_lost_sec = 30.0" in SENDER_SRC


# ----------------------------------------------------- receiver source checks


def test_receiver_mailbox_replaces_drop_newest() -> None:
    frame_full = RX_SRC[RX_SRC.index("static int cb_frame_full("):RX_SRC.index("static int cb_vdec_error(")]
    assert "present_frame(c, idx)" in frame_full
    assert "in_flight >= c->max_queued" not in RX_SRC
    assert "v0_mbox_put(&c->mbox, idx)" in RX_SRC
    # on_disp_pop never pushes (it can run inside disp_push); the return worker drains.
    pop = RX_SRC[RX_SRC.index("static int on_disp_pop("):RX_SRC.index("static int cb_strm_empty(")]
    assert "c->sym.disp_push(" not in pop and "drain_pending = 1" in pop


def test_receiver_waits_are_all_bounded() -> None:
    assert "pthread_cond_wait(" not in RX_SRC
    assert RX_SRC.count("pthread_cond_timedwait(") == 1
    for src in (RX_SRC, SERVE_H):
        for call in re.findall(r"poll\(([^;]*)\);", src):
            assert "-1" not in call, call
    assert "#define POLL_CAP_MS" in RX_SRC
    assert "io.poll_cap_ms = POLL_CAP_MS" in RX_SRC


def test_receiver_reconnect_and_idr_backchannel() -> None:
    assert "--reconnect-grace-ms" in RX_SRC
    serve = RX_SRC[RX_SRC.index("static int serve_tcp("):RX_SRC.index("static void spawn_stock_ui_restore(")]
    # The listening socket stays open across clients (no close right after accept).
    assert serve.index("accept(lfd") < serve.rindex("close(lfd)")
    assert serve.count("close(lfd)") == 2  # bind failure + final teardown only
    assert "v0_sess_on_client_gone" in serve and "v0_sess_next" in serve
    client = RX_SRC[RX_SRC.index("static int serve_client("):RX_SRC.index("static int serve_tcp(")]
    # The framing loop is the shared, socket-tested one (test_video0_rx_framing.c).
    assert "v0_rx_serve_client(&io, &sink, &c->link, cfd, lfd) == V0_W_HANDOVER" in client
    loop = SERVE_H[SERVE_H.index("static inline int v0_rx_serve_client("):]
    assert "v0_rx_send_bc(st, cfd, V0_BC_HELLO, V0_BC_VERSION)" in loop
    assert "sink->codec ? v0_au_kind_hevc(buf, len) : v0_au_kind(buf, len)" in loop
    assert "v0_gate_admit(&gate, kind)" in loop
    assert "v0_gate_on_loss(&gate, V0_IDR_REASON_DROP" in loop
    # Self-restore never runs after a stop signal (the host drives that teardown).
    main = RX_SRC[RX_SRC.index("int main("):]
    assert "const int restore = serve_tcp(c, port, grace_ms, restore_ui);" in main
    assert "} else if (restore && !g_stop_by_signal) {" in main
    assert "int codec = 0;" in main and "int openipc_menu = 0;" in main


def test_link_protocol_constants() -> None:
    for name, val in (("V0_BC_MAGIC0", "0x4E"), ("V0_BC_MAGIC1", "0x33"), ("V0_BC_HELLO", "0x48"),
                      ("V0_BC_IDR", "0x49"), ("V0_BC_LEN", "4")):
        assert re.search(rf"#define {name}\s+{val}\b", LINK_H), name
    # Host-testable: no platform headers in the shared logic.
    for hdr in ("<pthread.h>", "<sys/", "<windows.h>", "<winsock2.h>", "<linux/"):
        assert hdr not in LINK_H
    # Downstream framing is unchanged: [u32 LE len][AU].
    assert "uint32_t len = v0_rx_le32(hdr);" in SERVE_H
    # The framing loop never pulls in Android, ION, vdec or threading headers.
    for hdr in ("<pthread.h>", "<dlfcn.h>", "<linux/"):
        assert not re.search(rf"#\s*include {re.escape(hdr)}", SERVE_H), hdr


# ------------------------------------------ Issue #29 #1/#10: AU size limits


def test_au_size_limit_is_shared_by_receiver_and_sender() -> None:
    assert re.search(r"#define V0_MAX_AU_BYTES\s+\(1024u \* 1024u\)", LINK_H)
    assert re.search(r"#define V0_HARD_CAP_AU_BYTES\s+\(16u \* 1024u \* 1024u\)", LINK_H)
    assert re.search(r"V0_IDR_REASON_OVERSIZE\s*=\s*5\b", LINK_H)
    # Receiver: one stream buffer is exactly the shared limit; no private copy.
    assert re.search(r"#define STRM_BUF_BYTES\s+V0_MAX_AU_BYTES", RX_SRC)
    assert "MAX_AU_BYTES       STRM_BUF_BYTES" not in RX_SRC
    assert '#include "v0_rx_serve.h"' in RX_SRC
    # Sender: checks every AU against the same constant before it touches TCP.
    assert "v0_oversize_check(&oversize, au_len" in SENDER_SRC
    send = SENDER_SRC[SENDER_SRC.index("v0_oversize_check(&oversize, au_len"):]
    assert send.index("v0_oversize_check") < send.index("send_frame(sock, hdr")
    assert "V0_MAX_AU_BYTES" in SENDER_SRC


def test_receiver_drains_oversize_and_closes_only_above_hard_cap() -> None:
    loop = SERVE_H[SERVE_H.index("static inline int v0_rx_serve_client("):]
    hard = loop.index("if (len > V0_HARD_CAP_AU_BYTES)")
    over = loop.index("if (len > V0_MAX_AU_BYTES)")
    assert loop.index("if (len == 0)") < hard < over  # heartbeat, hard cap, then drain
    drain = loop[over:loop.index("continue;", over)]
    assert "v0_rx_discard_exact(io, cfd, lfd, len)" in drain
    assert "V0_IDR_REASON_OVERSIZE" in drain and "v0_rx_maybe_request_idr" in drain
    assert "v0_ratelog_ok(&warn" in drain  # rate-limited warning
    assert "r = V0_W_BAD_LEN" in loop[hard:over]


def test_sender_skips_oversize_au_and_recovers_with_smaller_idr() -> None:
    body = SENDER_SRC[SENDER_SRC.index("v0_oversize_check(&oversize, au_len"):]
    body = body[:body.index("frames++;")]
    assert "v0_idr_on_request(&idr)" in body  # the receiver missed a frame: IDR next
    assert "pipe.set_qp_floor(oversize.qp_floor)" in body
    assert "v0_ratelog_ok(&oversize_log" in body
    assert "nvEncReconfigureEncoder" in SENDER_SRC
    # The skipped AU's IDR bookkeeping runs before the forced re-request.
    assert body.index("v0_idr_on_encoded(&idr") < body.index("v0_idr_on_request(&idr)")


def _host_cc() -> str | None:
    return shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


def test_receiver_framing_loop_over_real_sockets(tmp_path: Path) -> None:
    """Issue #29 #1: v0_rx_read_exact / discard_exact / serve_client over a real
    loopback TCP connection (heartbeat, oversize drain + IDR request, hard cap,
    EOF mid-header and mid-AU, idle timeout, handover, stop, decoder stall)."""
    cc = _host_cc()
    if not cc:
        if os.environ.get("CI"):
            pytest.fail("CI runner has no host C compiler for the framing test")
        pytest.skip("Host C compiler unavailable")
    assert cc is not None
    exe = tmp_path / "test_video0_rx_framing.exe"
    extra = os.environ.get("N3_TEST_CFLAGS", "").split()
    libs = ["-lws2_32"] if os.name == "nt" else ["-pthread"]
    subprocess.run([cc, "-O2", "-Wall", "-Wextra", *extra, str(RX_DIR / "test_video0_rx_framing.c"),
                    "-o", str(exe), *libs], check=True, timeout=120)
    run = subprocess.run([str(exe)], cwd=tmp_path, capture_output=True, text=True, timeout=120)
    assert run.returncode == 0, run.stdout + run.stderr
    assert "test_video0_rx_framing: all checks passed" in run.stdout


# ------------------------------------------- Issue #29 #12: cursor staging


def test_single_gpu_cursor_staging_grows_instead_of_capping_at_128() -> None:
    conv = SENDER_SRC[SENDER_SRC.index("bool convert_to_enc_tex("):SENDER_SRC.index("if (vp_out_view && vdev")]
    assert "pw <= 128 && ph <= 128" not in conv
    assert "ensure_cursor_stage(" in conv
    grow = SENDER_SRC[SENDER_SRC.index("bool ensure_cursor_stage("):]
    grow = grow[:grow.index("\n    }\n")]
    # Recreated only when the patch outgrows it: no per-frame allocation.
    assert "if (cur_stage && w <= cur_stage_w && h <= cur_stage_h) return true;" in grow
    assert grow.index("safe_release(cur_stage)") < grow.index("CreateTexture2D")
    assert "kCursorStageMax" in SENDER_SRC


# ----------------------------------------------- NVENC API negotiation (#22, #24, #30)

NVENC_VER_H = SENDER_DIR / "nvenc_api_ver.h"


def test_sender_negotiates_the_nvenc_api_with_the_driver() -> None:
    """R580 drivers (GTX 900/1000, Quadro M) stop at API 13.0: a 13.1 apiVersion gets error 15."""
    init = SENDER_SRC[SENDER_SRC.index("bool init_nvenc("):SENDER_SRC.index("bool set_qp_floor(")]
    assert "NvEncodeAPIGetMaxSupportedVersion" in init
    assert init.index("NvEncodeAPIGetMaxSupportedVersion") < init.index("nvEncOpenEncodeSessionEx")
    assert "n3_nvenc_pick(" in init and "open_p.apiVersion = nv_api;" in init
    assert '#include "nvenc_api_ver.h"' in SENDER_SRC
    assert '"--nvenc-api"' in SENDER_SRC


def test_every_nvenc_struct_version_carries_the_negotiated_api() -> None:
    """A struct stamped with the header's 13.1 next to apiVersion 13.0 is refused just the same."""
    sets = re.findall(r"\.version\s*=\s*([^;]+);", SENDER_SRC)
    assert len(sets) >= 14, sets
    bad = [s for s in sets if not re.fullmatch(r"(pipe\.)?ver\((NV_ENC\w*_VER|NV_ENCODE_API_FUNCTION_LIST_VER)\)", s)]
    assert bad == []
    # The header's API appears only as the default and in the self-checks, never sent as is.
    uses = [ln.strip() for ln in SENDER_SRC.splitlines() if "NVENCAPI_VERSION" in ln]
    assert all(u.startswith(("static_assert", "uint32_t nv_api = NVENCAPI_VERSION;", "if (nv_api != ")) for u in uses), uses
    for name in ("NV_ENC_INITIALIZE_PARAMS_VER", "NV_ENC_CONFIG_VER", "NV_ENC_PIC_PARAMS_VER",
                 "NV_ENC_LOCK_BITSTREAM_VER", "NV_ENC_REGISTER_RESOURCE_VER", "NV_ENC_MAP_INPUT_RESOURCE_VER",
                 "NV_ENC_PRESET_CONFIG_VER", "NV_ENC_RECONFIGURE_PARAMS_VER", "NV_ENC_CREATE_BITSTREAM_BUFFER_VER",
                 "NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER", "NV_ENCODE_API_FUNCTION_LIST_VER"):
        assert f"ver({name})" in SENDER_SRC, name


def test_struct_revisions_are_the_ones_checked_for_12_2_to_13_1() -> None:
    """nvenc_api_ver.h relies on these revisions; a new header must be checked again."""
    header = (SENDER_DIR / "nvEncodeAPI.h").read_text(encoding="utf-8")
    want = {"NV_ENCODE_API_FUNCTION_LIST_VER": 2, "NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER": 1,
            "NV_ENC_PRESET_CONFIG_VER": 5, "NV_ENC_CONFIG_VER": 9, "NV_ENC_INITIALIZE_PARAMS_VER": 7,
            "NV_ENC_RECONFIGURE_PARAMS_VER": 2, "NV_ENC_REGISTER_RESOURCE_VER": 5,
            "NV_ENC_CREATE_BITSTREAM_BUFFER_VER": 1, "NV_ENC_MAP_INPUT_RESOURCE_VER": 4,
            "NV_ENC_PIC_PARAMS_VER": 7, "NV_ENC_LOCK_BITSTREAM_VER": 2}
    for name, rev in want.items():
        m = re.search(rf"^#define {name}\s+\(?NVENCAPI_STRUCT_VERSION\((\d+)\)", header, re.M)
        assert m and int(m[1]) == rev, name
        assert f"(({name} >> 16) & 0xFF) == {rev}" in SENDER_SRC, name  # also checked when it builds
    assert re.search(r"^#define NVENCAPI_MAJOR_VERSION 13$", header, re.M)
    assert re.search(r"^#define NVENCAPI_MINOR_VERSION 1$", header, re.M)


_NVENC_VER_TEST = r"""
#include <stdio.h>
#include "nvEncodeAPI.h"
#include "nvenc_api_ver.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    uint32_t ma = 0, mi = 0;
    /* Re-stamping with the header's own API changes nothing. */
    CHECK(n3_nvenc_api(NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION) == NVENCAPI_VERSION);
    CHECK(n3_nvenc_restamp(NV_ENC_CONFIG_VER, NVENCAPI_VERSION) == NV_ENC_CONFIG_VER);
    CHECK(n3_nvenc_restamp(NV_ENC_REGISTER_RESOURCE_VER, NVENCAPI_VERSION) == NV_ENC_REGISTER_RESOURCE_VER);
    /* SDK 13.0 / 12.2 values of the same struct revisions (bit 31 and revision kept). */
    CHECK(n3_nvenc_restamp(NV_ENC_CONFIG_VER, n3_nvenc_api(13, 0)) == (13u | (9u << 16) | (7u << 28) | (1u << 31)));
    CHECK(n3_nvenc_restamp(NV_ENC_PIC_PARAMS_VER, n3_nvenc_api(12, 2))
          == (12u | (2u << 24) | (7u << 16) | (7u << 28) | (1u << 31)));
    CHECK(n3_nvenc_restamp(NV_ENC_MAP_INPUT_RESOURCE_VER, n3_nvenc_api(13, 0)) == (13u | (4u << 16) | (7u << 28)));
    /* GTX 970 / 1080 Ti / Quadro M2200 on R580 (582.xx): driver maximum 13.0. */
    CHECK(n3_nvenc_pick((13u << 4) | 0u, 13, 1, &ma, &mi) == 1 && ma == 13 && mi == 0);
    /* RTX on a current driver: the header's 13.1, also when the driver knows more. */
    CHECK(n3_nvenc_pick((13u << 4) | 1u, 13, 1, &ma, &mi) == 1 && ma == 13 && mi == 1);
    CHECK(n3_nvenc_pick((14u << 4) | 0u, 13, 1, &ma, &mi) == 1 && ma == 13 && mi == 1);
    CHECK(n3_nvenc_pick((13u << 4) | 5u, 13, 1, &ma, &mi) == 1 && ma == 13 && mi == 1);
    /* R550: 12.2 is the oldest API with these layouts. */
    CHECK(n3_nvenc_pick((12u << 4) | 2u, 13, 1, &ma, &mi) == 1 && ma == 12 && mi == 2);
    /* Older layouts are refused, and the driver's version is given back for the message. */
    CHECK(n3_nvenc_pick((12u << 4) | 1u, 13, 1, &ma, &mi) == 0 && ma == 12 && mi == 1);
    CHECK(n3_nvenc_pick((12u << 4) | 0u, 13, 1, &ma, &mi) == 0);
    CHECK(n3_nvenc_pick((11u << 4) | 1u, 13, 1, &ma, &mi) == 0 && ma == 11 && mi == 1);
    CHECK(n3_nvenc_pick(0, 13, 1, &ma, &mi) == 0);
    if (!fails) printf("NVENC_VER_OK\n");
    return fails != 0;
}
"""


def test_nvenc_api_pick_and_restamp_in_c(tmp_path: Path) -> None:
    compiler = shutil.which("gcc") or shutil.which("cc")
    if not compiler:
        pytest.skip("Host C compiler unavailable")
    src = tmp_path / "t.c"
    src.write_text(_NVENC_VER_TEST, encoding="utf-8")
    exe = tmp_path / ("t.exe" if os.name == "nt" else "t")
    b = subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(SENDER_DIR), str(src),
                        "-o", str(exe)], capture_output=True, text=True, timeout=120)
    assert b.returncode == 0, b.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and "NVENC_VER_OK" in r.stdout, r.stdout + r.stderr

