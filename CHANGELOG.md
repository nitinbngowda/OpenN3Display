# Changelog

All notable changes to **OpenN3Display** are documented in this file.

## [0.2.0] — Native 5.8 GHz Sparrow2 Analog FPV & DJI `Settings → Analog` Menu

### Added
- **Native 5.8 GHz Sparrow2 Analog FPV (`44–46 FPS`, Zero `/vendor` Writes):**
  - Discovered and live-verified **N3 `01.00.0900` 2-word L1C2 Mute-Lock** (`0x73029d94` / `0x73029db0`), achieving 10/10 dual-antenna captures with 0% mute windows and instant clean restore to Digital O4.
  - Direct 1080p `/dev/dji_display` renderer (`device/analog-sdr/n3_analog_disp.c`) with 7.5 KiB L1-cached row-buffer 3× upscale (`59.0 FPS` synthetic, `44.6 FPS` live SDR) and native **5D Joystick & Back Button** controls (`Left/Right` channel, `Up/Down` band, `Center` scan, `Hold Back 1.2s` restore O4).
  - Full **Analog** tab in the GUI + `analog-*` CLI subcommands (`analog-install`, `analog-start`, `analog-stop`, `analog-tune`, `analog-scan`, `analog-synth`, `analog-install-menu`, `analog-remove-menu`).
- **Clean-Room MIT Native DJI `Settings → Analog` Menu (`device/analog-sdr/mod_n3_menu.c`):**
  - Injects a native DJI-styled **`Analog`** submenu below `About` in DJI Settings with **`Analog Mode`** (`Off (Digital O4)` / `Launch Analog` / `Test Color Bars (6s)`), **`Band`** (`R/F/E/B/A`), and **`Channel`** (`Ch 1–8` with live MHz).
  - Two-context SELinux-clean supervisor (`n3_menu_supervisor.sh`: `dji_services` helper + `su` launcher) with graceful `setprop 0 → SIGTERM` lifecycle, `no_menu` kill switch, 3-restart crash guard, and 1-click install/remove.

---

## [0.1.0] — Initial Public Release

### Highlights
- **25–30 ms Glass-to-Glass Latency** (`1920×1080 @ 60 fps`) on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) — comparable to DJI's native O4 radio link (~24–32 ms).
- **Zero `/vendor` Writes by Default:** Clean-room MIT `VIDEO0 Zero-Copy` receiver (`device/video0-rx/n3_video0_rx`) runs purely from `/data/local/tmp/odji/` via `/dev/vdec0 → /dev/dji_display` plane 4 (`ION` DMA-BUF zero-copy).
- **Native C++ Windows Sender (`host/dxgi-nvenc-sender/n3_dxgi_nvenc.exe`):**
  - Direct DXGI Desktop Duplication → D3D11 VideoProcessor (sRGB→BT.709 NV12) → NVENC ULL (`1.5–2.1 ms`) → Winsock2 TCP.
  - Works on both **Optimus dual-GPU laptops** and dedicated desktop GPUs.
  - Hardware mouse cursor compositing (`COLOR`, `MASKED_COLOR`, `MONOCHROME`).
  - Bounded-QP VBR (`minQP=12`, 2-frame VBV) eliminating dark-screen IDR flashing.
  - Automatic fullscreen `DXGI_ERROR_ACCESS_LOST` recovery.
- **Native On-Goggles `gfx0` Hardware OSD (`--hud`):** Draws Goggles Battery % and SoC Temperature directly on display plane 5 (`PIXFMT_ARGB8_I32`, 256-byte stride aligned) — invisible on your PC monitor, works in exclusive fullscreen sims, zero latency penalty.
- **1-Click Untethered Persistent Root (Zero `/vendor` Writes):** Self-rearming `/cache/upgrade_test/persist.sh` (`u:r:start_dji_system:s0`) auto-enables root ADB on every cold boot + `/data/dji/on_boot.sh` hook, with 1-click uninstall back to 100% stock.
- **Multi-GPU & Transport Support:** Auto-detects `dxgi-nvenc`, `d3d11-nvenc`, `qsv-zc` (Intel QSV), and `amf-d3d11` (AMD AMF); supports fastest `RNDIS USB` (`25–30 ms`) and driverless `USB Plug-and-Play` (`usb-adb`, no static IP).
- **Sleek Native Dark GUI (`OpenN3Display.exe`):**
  - Interactive **First-Time Setup Checklist** with inline 1-click actions (`Install Driver` / bundled Zadig 2.9 for `MI_04`, `Enable ADB`, `Setup RNDIS`, optional `Persistent Root`) that auto-collapses once ready.
  - Animated background activity loader bar + live spinner for all async commands.
  - Global `Ctrl+Alt+S` hotkey for toggling stream from inside fullscreen sims.
  - Safe automatic stock-UI restoration (`setprop dji.glasses_service 1`) on stop, cancel, close, or error.
- **Self-Contained Portable ZIP (`OpenN3Display-Portable-Windows-x64.zip`):** Bundles `OpenN3Display.exe`, `n3_dxgi_nvenc.exe`, `ffmpeg.exe`, `adb.exe` + DLLs, `zadig-2.9.exe`, and prebuilt AArch64 `n3_video0_rx`.
