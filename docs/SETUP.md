# Setup & Installation Guide

This guide walks through everything required to stream your Windows desktop to **DJI Goggles N3 (`ZV300`)** at **38–52 ms** glass-to-glass latency.

---

## 1. Hardware & Software Prerequisites

| Requirement | Details |
|---|---|
| **Goggles** | DJI Goggles N3 (`e3t_zv300`) on firmware `01.00.0900` with OpenDJI root ADB + `mod_display_hook.so` + verified partition backups (`C:\n3-backup\vendor.img`, `vendor_2.img`, `manifest.json`) |
| **USB Cable** | Reliable USB-A to USB-C (or USB-C data cable) connected in OTG/PC mode |
| **PC OS** | Windows 10 / 11 (64-bit) |
| **GPU** | NVIDIA GPU with NVENC (recommended, `38–52 ms`); Intel QSV fallback (`120+ ms`) |
| **FFmpeg** | Full build with `ddagrab`, `scale_cuda`, `h264_nvenc` (e.g. `winget install Gyan.FFmpeg`) |
| **ADB** | Android Platform Tools (`adb.exe` in `PATH` or `%LOCALAPPDATA%\Android\Sdk\platform-tools`) |
| **OpenDJI Repo** | Local checkout of `OpenDJI` (default `C:\Development\OpenDJI`) for `tools/root/vendor_push.py` |

---

## 2. Install FFmpeg on Windows

```powershell
winget install Gyan.FFmpeg
```
OpenN3Display automatically discovers `ffmpeg.exe` from `PATH` or WinGet's `Gyan.FFmpeg*` install folder. You can also set a custom path in the **Device & Diagnostics** tab.

---

## 3. Configure Direct USB RNDIS Networking (Skips `adb forward`)

Direct RNDIS TCP (`192.168.60.1 → 192.168.60.2:5572`) bypasses `adb` daemon tunneling and delivers `~0.10–0.13 ms` per-frame socket writes.

1. Connect the powered-on Goggles N3 via USB.
2. Identify the goggles RNDIS adapter in Windows (`Get-NetAdapter` — typically `Ethernet 4` / `Remote NDIS Compatible Device`).
3. Assign static IP `192.168.60.1/24` (from an **Administrator** PowerShell, or click **Assign RNDIS IP** in the GUI when launched as Administrator):
   ```powershell
   netsh interface ip set address name="Ethernet 4" static 192.168.60.1 255.255.255.0
   ```
4. Confirm connectivity:
   ```powershell
   ping -n 2 192.168.60.2
   ```

---

## 4. Install the Experimental Low-Latency Mod (One-Time)

> Read [docs/SAFETY.md](SAFETY.md) before writing to `/vendor`. Always verify `vendor.img` and `vendor_2.img` backups and ensure goggle battery is `>= 40%`.

1. Launch `OpenN3Display.exe` (or `python -m openn3display`).
2. Open the **Mod Manager (/vendor)** tab.
3. Click **Run Pre-Flight Check** and verify:
   - `Backups: OK` (`vendor.img=OK, vendor_2.img=OK`)
   - `/vendor ro: True`
   - `Battery >= 40%` (or verified on the goggles OSD)
4. Click **Install / Update Experimental Mod** and confirm the dialog.
   - This installs **only** `/vendor/mod_pc_display_exp.so` (verified against `device/prebuilt/SHA256SUMS.txt`), leaves stock `/vendor/mod_pc_display.so` and `/vendor/mod_display_hook.so` byte-identical, verifies `/vendor` returns to `ro`, and syncs `/data/local/tmp/odji/run_pcd_exp.sh`.

---

## 5. Start Streaming

1. Open the **Stream Control** tab.
2. Select preset **`FPV Sim Low-Latency (38-52 ms, Recommended)`**:
   - Encoder: `d3d11-nvenc` (`60 fps`, `12M` CBR, `400K` VBV, `GOP 120`)
   - OMX: `DISABLE_REORDER=1`, `TCP_NODELAY=1`, `IN_BUF=4`, `MAIN_BUF=4`, `SKIP_SUB=1`, `TS_MODE=real`
3. Click **Start Streaming**.
   - OpenN3Display cleanly stops the stock UI (`setprop dji.glasses_service 0` → waits for `init.svc.dji_glasses == stopped`), launches the receiver in `dji_services`, arms it, waits for port `5572` `LISTEN`, and begins streaming.
4. Click **Stop & Restore UI** when finished.
   - The TCP socket closes, the receiver restores the stock UI (`setprop dji.glasses_service 1`), and OpenN3Display verifies `init.svc.dji_glasses == running` + `@/duss/mb/0x1c00`.

---

## 6. Headless CLI Usage

```powershell
# Enable session-only root ADB on freshly booted N3 (01.00.0900)
openn3display enable-adb

# Check goggles ADB, RNDIS, UI, battery, and /vendor MD5s
openn3display status

# Start streaming indefinitely until Ctrl+C
openn3display stream --bitrate 12M --fps 60

# Force restore stock UI if needed
openn3display restore

# Verify partition backup SHA-256 checksums
openn3display verify-backups --backup-dir C:\n3-backup
```

---

## 7. Building from Source & Packaging `.exe`

```powershell
python -m pip install -r requirements.txt
python -m pip install -e .
pytest -v
.\build_exe.ps1
```
The standalone executable is written to `dist\OpenN3Display.exe`.
