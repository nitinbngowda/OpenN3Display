# SPDX-License-Identifier: GPL-3.0-or-later
"""Headless CLI for OpenN3Display (scripting, automation, and diagnostics)."""

from __future__ import annotations

import argparse
from dataclasses import replace
import subprocess
import sys

from . import __version__
from .analog import AnalogController
from .config import VALID_ENCODER_MODES, VALID_TRANSPORT_MODES, StreamConfig, load_settings
from .device import DeviceController
from .gpu_probe import detect_best_encoder
from .install import Installer, steps
from .mod_manager import ModManager, verify_vendor_backups
from .platforms import get_platform
from .stream_checks import CHECKS
from .streamer import StreamWorker


def _analog_version(cfg: StreamConfig, *, update: bool, reinstall: bool) -> int:
    titles: dict[str, str] = {}

    def on_step(key: str, state: str, text: str) -> None:
        print(f"{titles.get(key, key)}..." if state == "run" else f"  {state}: {text}")

    inst = Installer(cfg, on_log=print, on_step=on_step)
    ok, msg = inst.dev.enable_adb_session() if cfg.auto_enable_adb else (True, "")
    if not ok:
        print(f"FAILED: {msg}")
        return 1
    try:
        g = inst.read()
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        print(f"FAILED: {exc}")
        return 1
    print(f"On the goggles    : {g.version or 'not installed'}{' (this PC only)' if g.pc_only else ''}")
    print(f"This app          : {__version__}")
    print(f"Persistent Root   : {g.persist}")
    print(f"Next step         : {g.action}")
    if not update:
        return 0
    titles.update({s.key: s.title for s in steps(g, reinstall=reinstall)})
    out = inst.run(reinstall=reinstall)
    print(("OK: " if out.ok else "FAILED: ") + out.message)
    return 0 if out.ok else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="openn3display", description="DJI Goggles N3 host app: Analog setup, DVR and Windows PC streaming.")
    ap.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_stream = sub.add_parser("stream", help="Start streaming desktop to DJI Goggles N3")
    p_stream.add_argument("--host", default=None)
    p_stream.add_argument("--port", type=int, default=None)
    p_stream.add_argument("--transport", choices=VALID_TRANSPORT_MODES, default=None, help="Transport: usb-adb (driverless USB bulk, no static IP) or rndis-tcp")
    p_stream.add_argument("--mode", choices=VALID_ENCODER_MODES, default=None, help="Encoder pipeline (default: saved setting or auto)")
    p_stream.add_argument("--backend", choices=("video0", "omx"), default=None, help="Goggles receiver backend (video0=zero /vendor writes, omx=/vendor mod; defaults to saved setting)")
    p_stream.add_argument("--fps", type=int, default=None, help="Target FPS (default: saved setting)")
    p_stream.add_argument("--max-fps", type=int, default=None,
                          help="Native sender encode-rate cap for 144 Hz+ desktops (0 = same as --fps; default: saved setting)")
    p_stream.add_argument("--reconnect-sec", type=float, default=None,
                          help="Native sender reconnect window after a link drop (0 = stop at once; default: saved setting)")
    p_stream.add_argument("--output", type=int, default=None, help="Monitor index to capture (0=primary, 1=secondary, ...)")
    p_stream.add_argument("--bitrate", default=None, help="Target bitrate e.g. 12M (default: saved setting)")
    p_stream.add_argument("--bufsize", default=None, help="VBV buffer size e.g. 400K (default: saved setting)")
    p_stream.add_argument("--duration", type=float, default=None, help="Seconds (0 = until Ctrl+C; default: saved setting)")
    p_stream.add_argument("--no-device-launch", action="store_true", help="Connect to already-listening port 5572")
    p_stream.add_argument("--no-auto-adb", action="store_true", help="Do not auto-trigger boot-adb.sh if ADB is absent")
    p_stream.add_argument("--dry-run-enc", action="store_true", help="Encode locally without opening TCP socket")
    p_stream.add_argument("--csv", default="", help="Optional CSV output path")

    sub.add_parser("status", help="Query goggles ADB, RNDIS, battery, /vendor, and UI status")
    sub.add_parser("probe-gpu", help="Auto-detect available hardware H.264 encoders (DXGI-NVENC, NVENC, QSV, AMF)")
    sub.add_parser("enable-adb", help="Enable session-only root ADB on freshly booted N3 (01.00.0900)")
    sub.add_parser("install-persist", help="Install self-rearming /cache/upgrade_test persistent root ADB + /data/dji/on_boot.sh hook (zero /vendor writes)")
    sub.add_parser("uninstall-persist", help="Remove /cache/upgrade_test persistence so goggles boot 100%% stock")
    sub.add_parser("persist-status", help="Check whether /cache/upgrade_test persistent root is armed")
    sub.add_parser("restore", help="Restore stock goggle UI (setprop dji.glasses_service 1)")

    p_vb = sub.add_parser("verify-backups", help="Verify vendor.img and vendor_2.img against manifest.json")
    p_vb.add_argument("--backup-dir", default=None, help="Default: the folder in the settings")

    p_bv = sub.add_parser("backup-vendor", help="Read-only backup of /dev/block/by-name/vendor and vendor_2 with SHA-256 manifest")
    p_bv.add_argument("--backup-dir", default=None, help="Default: the folder in the settings")

    sub.add_parser("analog-status", help="Compare the Analog version on the goggles with this one")
    p_au = sub.add_parser("analog-update", help="Install, update or repair Analog, Settings > Analog and Persistent Root")
    p_au.add_argument("--reinstall", action="store_true", help="Copy every file again, even if it is up to date")
    sub.add_parser("analog-install", help="Install zero-/vendor-write 5.8 GHz Sparrow2 Analog bundle to /data/dji/analog")
    sub.add_parser("analog-uninstall", help="Remove /data/dji/analog and restore stock Digital O4")
    sub.add_parser("analog-install-menu", help="Install native DJI Settings > Analog menu (/vendor/mod_n3_menu.so + supervisor)")
    sub.add_parser("analog-remove-menu", help="Remove /vendor/mod_n3_menu.so and restore 100%% stock DJI UI")
    sub.add_parser("analog-uninstall-all", help="Auto-detect and remove all OpenN3Display files so goggles boot 100%% stock")
    p_as = sub.add_parser("analog-start", help="Start live 5.8 GHz Sparrow2 Analog FPV on goggles")
    p_as.add_argument("--band", default="R")
    p_as.add_argument("--ch", type=int, default=5)
    sub.add_parser("analog-stop", help="Stop Analog FPV and restore stock Digital O4 UI")
    p_at = sub.add_parser("analog-tune", help="Tune live Analog FPV channel")
    p_at.add_argument("--band", default="R")
    p_at.add_argument("--ch", type=int, default=5)
    sub.add_parser("analog-scan", help="Scan 5.8 GHz Raceband R1-R8 RSSI on Sparrow2 ANT2+ANT3")
    p_asy = sub.add_parser("analog-synth", help="Run 1080p60 synthetic color-bars test on goggles")
    p_asy.add_argument("--duration", type=int, default=6)
    p_advr = sub.add_parser("analog-dvr", help="Control or pull on-goggles AVI, MP4 or MOV DVR recordings")
    p_advr.add_argument("action", choices=["start", "stop", "toggle", "list", "pull"])
    p_advr.add_argument("--out-dir", default=None)
    p_advr.add_argument("--clip", help="Remote path reported by analog-dvr list")
    p_advr.add_argument("--format", choices=["auto", "avi", "mp4", "mp4-osd"], default="auto",
                        help="auto records MP4, then AVI if MP4 fails. Every format needs an SD card in the goggles")

    args = ap.parse_args(argv)
    if args.cmd in ("stream", "probe-gpu") and not get_platform().capabilities.pc_streaming:
        print("PC streaming is Windows-only in this build. Analog setup, status and DVR commands work on this PC.", file=sys.stderr)
        return 2
    cfg = load_settings()

    if args.cmd == "status":
        st = DeviceController(cfg).query_status()
        print(f"ADB connected     : {st.adb_ok}")
        print(f"RNDIS pingable    : {st.rndis_ok} ({cfg.host})")
        print(f"Stock UI up       : {st.stock_ui_up} (prop={st.glasses_service_prop}, svc={st.init_svc_state}, 0x1c00={st.mailbox_0x1c00})")
        print(f"Port {cfg.port} LISTEN : {st.port_5572_listening}")
        print(f"Battery           : {f'{st.battery_percent}%' if st.battery_percent is not None else 'unknown (check OSD)'}")
        print(f"/vendor mount     : {st.vendor_mount or 'unknown'} (ro={st.vendor_is_ro})")
        print(f"exp mod md5       : {st.exp_mod_md5 or 'not installed'}")
        print(f"stock mod md5     : {st.stock_mod_md5 or 'missing'}")
        print(f"hook mod md5      : {st.hook_mod_md5 or 'missing'}")
        if st.error:
            print(f"Error             : {st.error}", file=sys.stderr)
        return 0 if st.adb_ok else 1

    if args.cmd == "probe-gpu":
        res = detect_best_encoder(cfg.ffmpeg_path)
        print(res.summary())
        for k, v in res.details.items():
            print(f"  {k:12s}: {v}")
        return 0

    if args.cmd == "enable-adb":
        ok, msg = DeviceController(cfg, on_log=print).enable_adb_session()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "install-persist":
        ok, msg = DeviceController(cfg, on_log=print).install_persistent_root()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "uninstall-persist":
        ok, msg = DeviceController(cfg, on_log=print).uninstall_persistent_root()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "persist-status":
        armed, msg = DeviceController(cfg, on_log=print).check_persistent_root()
        print(f"Persistent Root: {msg}")
        return 0 if armed else 1

    if args.cmd == "restore":
        ok, msg = DeviceController(cfg, on_log=print).restore_stock_ui()
        print(msg)
        return 0 if ok else 1

    if args.cmd == "verify-backups":
        ok, msg = verify_vendor_backups(args.backup_dir or cfg.backup_dir)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "backup-vendor":
        ok, msg = ModManager(cfg, on_log=print).backup_vendor_partitions(args.backup_dir or cfg.backup_dir)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd in ("analog-status", "analog-update"):
        return _analog_version(cfg, update=args.cmd == "analog-update", reinstall=getattr(args, "reinstall", False))

    if args.cmd == "analog-install":
        ok, msg = AnalogController(cfg, on_log=print).install_bundle()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-uninstall":
        ok, msg = AnalogController(cfg, on_log=print).uninstall_bundle()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-install-menu":
        ok, msg = AnalogController(cfg, on_log=print).install_native_menu()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-remove-menu":
        ok, msg = AnalogController(cfg, on_log=print).remove_native_menu()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-uninstall-all":
        ok, msg = AnalogController(cfg, on_log=print).uninstall_everything()
        print(("OK: " if ok else "FAILED: ") + msg)
        # The PC side too: the fixed address Fast network gave the goggles' USB adapter.
        net_ok, net_msg = DeviceController(cfg, on_log=print).restore_windows_rndis_dhcp()
        if net_msg:
            print(("" if net_ok else "WARNING: ") + net_msg)
        return 0 if ok else 1

    if args.cmd == "analog-start":
        ok, msg = AnalogController(cfg, on_log=print).start_analog(band=args.band, ch=args.ch)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-stop":
        ok, msg = AnalogController(cfg, on_log=print).stop_analog()
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-tune":
        ok, msg = AnalogController(cfg, on_log=print).tune(args.band, args.ch)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-scan":
        ok, rows, msg = AnalogController(cfg, on_log=print).scan_raceband()
        if not ok:
            print("FAILED: " + msg)
            return 1
        for row in rows:
            print(f"{row['channel']} ({row['freq_mhz']} MHz) ANT2={row['rms2']:.1f} (pk={row['pk2']}) ANT3={row['rms3']:.1f} (pk={row['pk3']})")
        return 0

    if args.cmd == "analog-synth":
        ok, msg = AnalogController(cfg, on_log=print).run_synth_test(duration_sec=args.duration)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "analog-dvr":
        ctl = AnalogController(cfg, on_log=print)
        if args.action == "list":
            ok, clips, msg = ctl.list_dvr_clips()
            print(("OK: " if ok else "FAILED: ") + msg)
            for c in clips:
                print(f"  {c['path']} ({int(c['size_bytes']) / (1024 * 1024):.2f} MiB)")
            return 0 if ok else 1
        if args.action == "pull":
            from pathlib import Path
            out_dir = Path(args.out_dir) if args.out_dir else None
            ok, dest, msg = ctl.pull_dvr_clip(args.clip, local_dir=out_dir)
            print(("OK: " if ok else "FAILED: ") + msg)
            return 0 if ok else 1
        ok, msg = ctl.set_dvr(args.action, args.format)
        print(("OK: " if ok else "FAILED: ") + msg)
        return 0 if ok else 1

    if args.cmd == "stream":
        if args.host is not None:
            cfg.host = args.host
        if args.port is not None:
            cfg.port = args.port
        if args.transport is not None:
            cfg.transport_mode = args.transport
        if args.mode is not None:
            cfg.encoder_mode = args.mode
        if args.backend is not None:
            cfg.receiver_backend = args.backend
        if args.fps is not None:
            cfg.fps = args.fps
        if args.max_fps is not None:
            cfg.max_fps = args.max_fps
        if args.reconnect_sec is not None:
            cfg.reconnect_sec = args.reconnect_sec
        if args.output is not None:
            cfg.output_idx = args.output
        if args.bitrate is not None:
            cfg.bitrate = args.bitrate
        if args.bufsize is not None:
            cfg.bufsize = args.bufsize
        if args.duration is not None:
            cfg.duration_sec = args.duration
        cfg.csv_log_path = args.csv
        cfg.auto_start_device = not args.no_device_launch
        cfg.auto_enable_adb = not args.no_auto_adb
        try:
            cfg.validate()
        except ValueError as exc:
            print(f"ERROR: invalid configuration: {exc}", file=sys.stderr)
            return 2

        dev = DeviceController(cfg, on_log=print)
        started_device = False
        if cfg.auto_start_device and not args.dry_run_enc:
            titles = dict(CHECKS)
            ok, msg = dev.start_receiver(
                on_check=lambda key, state, _text: print(f"{titles[key]}...") if state == "run" else None
            )
            if not ok:
                print(f"ERROR: {msg}", file=sys.stderr)
                return 1
            started_device = True
            cfg = replace(cfg, encoder_mode=dev.encoder or cfg.encoder_mode)  # type: ignore[arg-type]

        worker: StreamWorker | None = None
        screen_back = True
        try:
            worker = StreamWorker(
                cfg,
                on_log=print,
                on_stats=lambda s: print(
                    f"[{s.elapsed_sec:5.1f}s] frames={s.frames} fps={s.fps:5.1f} "
                    f"bitrate={s.bitrate_mbps:4.1f} Mbps send={s.last_send_ms:.2f}ms",
                    flush=True,
                ),
                dry_run_enc=args.dry_run_enc,
            )
            stats = worker.run()
        except KeyboardInterrupt:
            if worker is not None:
                worker.stop()
            stats = None
        except Exception as exc:
            print(f"ERROR: stream failed: {exc}", file=sys.stderr)
            return 1
        finally:
            if started_device:
                try:
                    screen_back, why = dev.restore_stock_ui()
                except (OSError, subprocess.SubprocessError) as exc:
                    screen_back, why = False, str(exc)
                if not screen_back:
                    print(f"ERROR: the DJI screen didn't come back: {why}", file=sys.stderr)

        return 0 if screen_back and (stats is None or stats.frames > 0) else 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
