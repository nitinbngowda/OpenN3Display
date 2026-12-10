# Changelog

All notable changes to **OpenN3Display** are documented in this file.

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
