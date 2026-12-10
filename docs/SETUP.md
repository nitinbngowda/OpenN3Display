# Setup & Installation Guide

This guide walks through everything required to stream your Windows desktop to **DJI Goggles N3 (`e3t_zv300`)** at **`25–30 ms`** glass-to-glass latency — with **zero `/vendor` writes** using our native C++ **DXGI → D3D11 NVENC** sender (`n3_dxgi_nvenc.exe`) + direct **`VIDEO0 Zero-Copy`** receiver (`n3_video0_rx`) with native on-goggles **`gfx0` hardware OSD**.

---

## 1. Option A — Self-Contained Portable Package (Recommended)

Download or build `OpenN3Display-Portable-Windows-x64.zip` and unzip it anywhere on your Windows 10/11 PC. **Everything is bundled inside** (`OpenN3Display.exe`, `bin/n3_dxgi_nvenc.exe`, `bin/ffmpeg.exe`, `bin/adb.exe` + DLLs, `bin/zadig-2.9.exe`, `device/prebuilt/n3_video0_rx`, `device/prebuilt/mod_pc_display_exp.so`, and MIT `opendji/` DUML helpers):

- **No Python install needed**
- **No FFmpeg install needed**
- **No ADB install needed**
- **No `/vendor` modification needed** (default `video0` backend runs purely from `/data/local/tmp/odji/`)

### Only Remaining Prerequisites on a Fresh Windows PC
1. **DJI Goggles N3 (`e3t_zv300`) on firmware `01.00.0900`** *(do NOT update to `01.00.1000+`, which patches the session-ADB trigger)*.
2. **USB Driver (`MI_04` WinUSB):**
   - If you already installed **Persistent Root** (1-click in the **Device** tab), **no Zadig or extra driver is needed on any new PC** — Windows loads inbox ADB + RNDIS automatically.
   - On a fresh PC with 100% stock goggles, click **`USB Driver (MI_04)`** in the **Device** tab to verify `MI_04` or launch the bundled **Zadig 2.9** (select **only `Interface 4` / `MI_04`** → **`WinUSB`**; never touch `MI_00` RNDIS or `MI_08` ADB).
3. **NVIDIA GPU (recommended for `25–30 ms` `dxgi-nvenc`, works on both Optimus laptops and desktops);** Intel QSV (`qsv-zc`) and AMD AMF (`amf-d3d11`) are auto-detected automatically.

---

## 2. First-Time Connection Steps

1. Boot your Goggles N3 first (ensure **Settings → About → OTG Wired Connection** is **OFF**), then plug in the USB cable and launch `OpenN3Display.exe`.
2. Follow the live **First-Time Setup Checklist** right on the **Stream** tab (an animated blue top bar + spinner shows while background checks or commands run):
   - **Step 1 — Connect Goggles & USB Driver (`MI_04`):** On a fresh PC with stock goggles, click **`Install Driver`** to launch the bundled Zadig 2.9 and bind `WinUSB` to `Interface 4` (`MI_04`) only.
   - **Step 2 — Unlock ADB Session:** Click **`Enable ADB`** (session-only) — or just click **`▶ Start Streaming`** with *Auto-enable ADB* checked.
   - **Step 3 — Network Link:** Click **`Setup RNDIS`** (one-time; auto-detects the DJI RNDIS adapter and assigns `192.168.60.1/24` for fastest **25–30 ms**), or switch **Connection** to **`USB Plug-and-Play (No IP Setup)`** for zero network setup.
   - **Step 4 (Optional) — Persistent Root:** Click **`Install`** to install self-rearming `/cache/upgrade_test/persist.sh` (zero `/vendor` writes, 1-click uninstall in **Device** tab) so ADB stays active after every reboot and no Zadig is ever needed on other PCs.
3. Once all 3 required steps are green, the checklist auto-collapses to **`✓ All set`** and you're ready to fly:
   - Defaults are ready: **`RNDIS USB (Fastest, 25-30 ms)`**, **`12M`**, **`Monitor 0`**, **`Encoder: auto`** (auto-selects `dxgi-nvenc`), and **native on-goggles Battery % & SoC Temp OSD** enabled (invisible on your PC monitor, works in exclusive fullscreen).
   - Click **`▶ Start Streaming`** (or press **`Ctrl+Alt+S`** from inside any fullscreen FPV sim).
4. Click **`■ Stop & Restore`** (or press **`Ctrl+Alt+S`**) when finished. OpenN3Display stops the stream cleanly, verifies `n3_video0_rx` exited, and restores stock goggle UI (`dji.glasses_service=1`, `init.svc.dji_glasses=running`).
   *(Full diagnostics, device logs, and Persistent Root uninstall are available anytime in the **Device** and **Logs** tabs.)*

---

## 3. Optional: Legacy OMX `/vendor` Backend (CLI Only)

Because `VIDEO0 Zero-Copy` (`n3_video0_rx`) beats the `/vendor` OMX mod on both latency (`25–30 ms`) and safety (zero `/vendor` writes), the GUI intentionally exposes only `VIDEO0`. Researchers or advanced users who still want to test `/vendor/mod_pc_display_exp.so` can use the CLI (`openn3display stream --backend omx`, `openn3display backup-vendor`, `openn3display verify-backups`) after reading [docs/SAFETY.md](SAFETY.md).

---

## 4. Headless CLI Usage

```powershell
# Enable session-only root ADB on freshly booted N3 (01.00.0900)
openn3display enable-adb

# Optional: install / check / uninstall untethered /cache/upgrade_test persistent root (zero /vendor writes)
openn3display install-persist
openn3display persist-status
openn3display uninstall-persist

# Auto-detect available hardware GPU encoders (DXGI-NVENC, NVENC, QSV, AMF)
openn3display probe-gpu

# Check goggles ADB, RNDIS, UI, battery, and /vendor MD5s
openn3display status

# Start streaming with default VIDEO0 zero-copy + auto GPU (25-30 ms over RNDIS, zero /vendor writes)
openn3display stream --bitrate 12M --fps 60

# Or driverless USB Plug-and-Play (no static IP required)
openn3display stream --transport usb-adb --bitrate 12M --fps 60

# Or explicitly select legacy OMX backend
openn3display stream --backend omx --bitrate 12M --fps 60

# Force restore stock UI if needed
openn3display restore

# Read-only backup of /vendor and /vendor_2 with SHA-256 manifest
openn3display backup-vendor --backup-dir C:\n3-backup

# Verify partition backup SHA-256 checksums
openn3display verify-backups --backup-dir C:\n3-backup
```

---

## 5. Building from Source & Packaging

```powershell
python -m pip install -r requirements.txt
python -m pip install -e .
pytest -v

# Standalone single-file exe (requires FFmpeg/ADB on target PC):
.\build_exe.ps1

# Fully self-contained portable folder + ZIP (bundles n3_dxgi_nvenc.exe, FFmpeg, ADB, Zadig 2.9, OpenDJI helpers, n3_video0_rx, mod_pc_display_exp.so):
.\build_exe.ps1 -Portable
# Output: dist\OpenN3Display-Portable-Windows-x64.zip
```
