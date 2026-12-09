# Setup & Installation Guide

This guide walks through everything required to stream your Windows desktop to **DJI Goggles N3 (`e3t_zv300`)** at **~38–55 ms** glass-to-glass latency — with **zero `/vendor` writes** using the default `VIDEO0 Zero-Copy` backend.

---

## 1. Option A — Self-Contained Portable Package (Recommended)

Download or build `OpenN3Display-Portable-Windows-x64.zip` and unzip it anywhere on your Windows 10/11 PC. **Everything is bundled inside** (`OpenN3Display.exe`, `bin/ffmpeg.exe`, `bin/adb.exe` + DLLs, `device/prebuilt/n3_video0_rx`, `device/prebuilt/mod_pc_display_exp.so`, and MIT `opendji/` DUML helpers):

- **No Python install needed**
- **No FFmpeg install needed**
- **No ADB install needed**
- **No `/vendor` modification needed** (default `video0` backend runs purely from `/data/local/tmp/odji/`)

### Only Remaining Prerequisites on a Fresh Windows PC
1. **DJI Goggles N3 (`e3t_zv300`) on firmware `01.00.0900`** *(do NOT update to `01.00.1000+`, which patches the session-ADB trigger)*.
2. **Windows USB Drivers for DJI `2ca3:0020`:** Windows auto-installs the RNDIS network adapter; ADB/WinUSB drivers are required for the ADB & DUML bulk interfaces (e.g., via DJI Assistant 2 / Google USB Driver / Zadig).
3. **NVIDIA GPU driver** (for `d3d11-nvenc`, recommended; Intel QSV `qsv-zc` fallback is also available).

---

## 2. First-Time Connection Steps

1. Launch `OpenN3Display.exe` and plug in your powered-on Goggles N3 over USB-C.
2. Open the **Device & Diagnostics** tab:
   - Click **Enable ADB Session** (one-click, session-only — resets to stock on reboot).
   - Click **Assign RNDIS IP (192.168.60.1)** (one-time; elevates via UAC to assign `192.168.60.1/24` to the goggles RNDIS adapter).
   - Click **Refresh Status** and confirm **ADB Connected: YES** and **RNDIS (192.168.60.2): PING OK**.
3. Open the **Stream Control** tab:
   - Default preset **`FPV Sim Low-Latency (VIDEO0 Zero-Copy, No /vendor Writes)`** is pre-selected (`backend=video0`, `d3d11-nvenc`, `60 fps`, `12M` CBR, `400K` VBV, `VIDEO0 Max FIFO Queue = 3`).
   - Click **Start Streaming**. OpenN3Display pushes `n3_video0_rx` to `/data/local/tmp/odji/` (SHA-256 verified), cleanly stops the stock UI, launches `n3_video0_rx`, and starts streaming.
4. Click **Stop & Restore UI** when finished. OpenN3Display stops the stream cleanly, verifies `n3_video0_rx` exited, and restores stock goggle UI (`dji.glasses_service=1`, `init.svc.dji_glasses=running`).

---

## 3. Optional: Legacy OMX `/vendor` Backend

If you want to use the optional `omx` backend (`/vendor/mod_pc_display_exp.so`) instead of `video0`:
1. Read [docs/SAFETY.md](SAFETY.md) first and verify goggle battery is `>= 40%`.
2. Open the **Mod Manager (/vendor)** tab.
3. Click **Backup `/vendor`** (streams `/dev/block/by-name/vendor` and `vendor_2` read-only via `adb exec-out` with SHA-256 verification and writes `manifest.json`).
4. Click **Run Pre-Flight Check**, then **Install / Verify Mod** (automatically skips writing `/vendor` if the exact same MD5 is already installed).
5. Switch **Receiver Backend** to `omx` on the **Stream Control** tab.

---

## 4. Headless CLI Usage

```powershell
# Enable session-only root ADB on freshly booted N3 (01.00.0900)
openn3display enable-adb

# Check goggles ADB, RNDIS, UI, battery, and /vendor MD5s
openn3display status

# Start streaming with default VIDEO0 zero-copy backend (zero /vendor writes)
openn3display stream --bitrate 12M --fps 60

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

# Fully self-contained portable folder + ZIP (bundles FFmpeg, ADB, OpenDJI helpers, n3_video0_rx, mod_pc_display_exp.so):
.\build_exe.ps1 -Portable
# Output: dist\OpenN3Display-Portable-Windows-x64.zip
```
