# Changelog

All notable changes to **OpenN3Display** are documented in this file.

## [0.2.1] — Cold-Boot PC Streaming & Analog Menu Coexistence Fix

### Fixed
- Fixed `Timed out after 15s waiting for init.svc.dji_glasses==stopped` when starting PC Streaming after a cold boot with the persistent `Settings → Analog` menu active (`n3_menu_supervisor.sh` now handles `glasses_stop`/`glasses_start` directly in cold-boot mode, and `DeviceController.stop_stock_ui()` escalates cleanly via `dji_services` if a custom `dji_glasses` still holds `0x1c00`).

---

## [0.2.0] — Native 5.8 GHz Sparrow2 Analog FPV, DJI `Settings → Analog` Menu & Architecture Hardening

### Added
- **Native 5.8 GHz Sparrow2 Analog FPV (`44–46 FPS`):**
  - Discovered and live-verified **N3 `01.00.0900` 2-word L1C2 Mute-Lock** (`0x73029d94` / `0x73029db0`), achieving 10/10 dual-antenna captures with 0% mute windows and instant clean restore to Digital O4.
  - Direct 1080p `/dev/dji_display` renderer (`device/analog-sdr/n3_analog_disp.c`) with 7.5 KiB L1-cached row-buffer 3× upscale (`59.0 FPS` synthetic, `44.6–45.8 FPS` live SDR) and a built-in **2-Button On-Screen Analog Settings Menu** (`OK` = open/change/select, `Back` = next row, `Hold Back 1.2s` = exit to Digital O4) that works reliably on N3's hardware `gpio_keys` while `dji_glasses` is stopped.
  - Full **Analog** tab in the GUI with 4 live KPI status cards (`ANALOG STATUS`, `CHANNEL`, `SPARROW2 RF`, `NATIVE MENU` showing `Persistent ✓` vs `Session Only`), guided **Analog Setup Checklist**, smart Install/Remove button states, plus `analog-*` CLI subcommands.
- **Clean-Room MIT Native DJI `Settings → Analog` Menu (`device/analog-sdr/mod_n3_menu.c`):**
  - Injects a native DJI-styled **`Analog`** submenu below `About` in DJI Settings with **`Analog Mode`** (`Off (Digital O4)` / `Launch Analog` / `Test Color Bars (6s)`), **`Band`** (`R/F/E/B/A`), and **`Channel`** (`Ch 1–8` with live MHz).
  - Stages 4 flat helper binaries (`/vendor/odji_*`, ~395 KB, `vendor_file` SELinux label) alongside `/vendor/mod_n3_menu.so` (16 KB) so cold-boot untethered `u:r:start_dji_system:s0` launches Analog cleanly with zero PC connected, with 1-click full removal.
  - Graceful `setprop 0 → SIGTERM` lifecycle, stale-PID auto-fallback to stock UI, `no_menu` kill switch, and 3-restart crash guard.
- **Architecture & Reliability Hardening:**
  - Central **`AppState` Finite-State Machine** + unified **`DeviceTaskRunner`** (`src/openn3display/state.py`) replacing scattered GUI lifecycle booleans and ad-hoc threads.
  - Single-packet **`WSASend()` scatter-gather** + 5s non-blocking TCP `connect()` / `SO_SNDTIMEO` timeouts + strict numeric CLI bounds in `n3_dxgi_nvenc.cpp`.
  - Fail-closed VIDEO0 `SHA256SUMS.txt` verification, bounded non-blocking GUI queues, 64 KiB FFmpeg read buffer, and **57/57 unit tests passing**.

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
