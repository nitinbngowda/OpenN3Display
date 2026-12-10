# OpenN3Display

**Low-latency Windows desktop-to-DJI Goggles N3 (`ZV300`) display streamer for FPV simulator practice**, packaged as a self-contained portable Windows GUI (`OpenN3Display-Portable-Windows-x64.zip`) with **zero `/vendor` writes** by default via our clean-room MIT **`VIDEO0 Zero-Copy`** receiver (`n3_video0_rx`), plus an optional MIT OpenMAX IL receiver (`mod_pc_display_exp.so`).

Measured end-to-end (**glass-to-glass**, filmed with a high-speed camera against a millisecond clock): **`25–30 ms`** at `1920×1080 @ 60 fps` using our native C++ **DXGI → D3D11 NVENC** sender (`n3_dxgi_nvenc.exe`) + direct **`VIDEO0` zero-copy** receiver (`n3_video0_rx`) with native on-goggles **`gfx0` hardware OSD** over direct USB RNDIS (`192.168.60.1 → 192.168.60.2:5572`), with **zero `/vendor` writes**.

---

## Measured Latency Progression

Every optimization in this project was measured empirically with a phone camera filming a millisecond clock next to the goggles display:

| Stage / Variant | Host Pipeline | Device OMX Receiver | Glass-to-Glass Latency |
|---|---|---|---|
| **Baseline (A–B)** | `ddagrab → hwdownload → CPU scale + yuv420p` + CFR | Stock `/vendor/mod_pc_display.so` (`in=16`, `main=7`, `ts+=16666`) | `95–100 ms` |
| **OMX Toggles Only (C–E)** | Same CPU filter + CFR | `DISABLE_REORDER=1`, `TCP_NODELAY=1`, `IN_BUF=4`, `SKIP_SUB=1` | `95–100 ms` |
| **Step 1 — GPU Host (E + `d3d11-nvenc`)** | `ddagrab → hwupload_cuda,scale_cuda(nv12) → h264_nvenc ULL` (`-delay 0 -bf 0 -fps_mode vfr`) | Same Variant E | **`50–60 ms`** |
| **Step 2 — OMX Tunnel & TS (F/G + `d3d11-nvenc`)** | Same GPU NVENC ULL + VFR | **`MAIN_BUF=4`, `IN_BUF=4`, `TS_MODE=real` (or `zero`)** | **`38–52 ms`** |
| **VIDEO0 Zero-Copy + FFmpeg** | Same GPU NVENC ULL + VFR | **`n3_video0_rx` (`/dev/vdec0 → /dev/dji_display` plane 4, ZERO `/vendor` writes)** | **`40–55 ms`** (`60.26 fps`, `2–5 ms` decode) |
| **Native DXGI→NVENC + VIDEO0 (Default)** | **`n3_dxgi_nvenc.exe` (native C++ DXGI → D3D11 VP → 1.5–2.1 ms NVENC → Winsock2 TCP)** | **`n3_video0_rx` (ZERO `/vendor` writes, native `gfx0` OSD, RNDIS TCP)** | **`25–30 ms`** (buttery smooth, hardware cursor) |
| **Driverless USB Bulk (`usb-adb`)** | `n3_dxgi_nvenc.exe` or FFmpeg via `adb forward` (`127.0.0.1:5572`) | `n3_video0_rx` (no static IP, no admin) | **`~+10 ms`** vs RNDIS TCP |
| **Ultra-Low Buffer (I + `120 fps`)** | Same GPU NVENC ULL @ `120 fps` | `MAIN_BUF=3`, `IN_BUF=3`, `TS_MODE=real` | `~38–52 ms` (floor) |
| **Intel QSV Zero-Copy (`qsv-zc`)** | `ddagrab → hwmap=qsv → vpp_qsv → h264_qsv` (`-async_depth 1 -bf 0`) | Variant F | `120+ ms` (internal QSV buffering) |

> Why `38–52 ms` (~14 ms spread)? Two unsynchronized 60 Hz display scanouts (laptop + goggles) naturally beat in and out of phase by up to 1 frame (`16.67 ms`). For comparison, DJI's native O4 radio link is ~24–32 ms.

---

## Architecture

```mermaid
flowchart LR
    A["Windows Desktop (DXGI ddagrab)"] --> B["RTX GPU (hwupload_cuda + scale_cuda NV12)"]
    B --> C["h264_nvenc ULL (-delay 0 -bf 0 -fps_mode vfr)"]
    C --> D["Annex-B AUD Framer ([u32 LE len][AU])"]
    D -->|"USB RNDIS TCP 192.168.60.2:5572 (0.10 ms write)"| E["mod_pc_display_exp.so (dji_services)"]
    E --> F["OMX.dji.video_decoder.avc.vc8000d (in=4, reorder=off)"]
    F -->|"OMX Tunnel (main_buf=4, real/zero TS)"| G["OMX.dji.iv_renderer.yuv.extra_blending"]
    G --> H["N3 1080p60 Display"]
```

---

## Features

- **Sleek Minimalistic Windows GUI (`OpenN3Display.exe`)** — 3 focused tabs (`Stream · Device · Logs`), obsidian dark theme, 83 FPS zero-jitter native Win32 resize:
  - **Stream:** One-click Start / Stop (`Ctrl+Alt+S` global hotkey works from inside fullscreen sims), `RNDIS USB (25–30 ms)` or `USB Plug-and-Play (No IP Setup)`, bitrate, monitor index, auto-detected GPU encoder (`dxgi-nvenc`, `d3d11-nvenc`, `qsv-zc`, `amf-d3d11`), native on-goggles **Battery % & SoC Temp `gfx0` OSD** (invisible on PC monitor), and live FPS / Mbps / TCP send cards.
  - **1-Click Untethered Persistent Root (Zero `/vendor` Writes):** Installs self-rearming `/cache/upgrade_test/persist.sh` (`u:r:start_dji_system:s0`) so N3 (`01.00.0900`) boots with root ADB + `/data/dji/on_boot.sh` automatically — no Zadig needed on any other PC once installed, and 1-click uninstall back to 100% stock.
  - **1-Click `USB Driver (MI_04)` & `Auto-Setup RNDIS`:** Verifies `MI_04` WinUSB status (launches bundled official Zadig 2.9 only if needed) and auto-detects the DJI RNDIS adapter name.
  - **Safe Auto-Restore:** Stopping the stream, cancelling startup, closing the window, or hitting any error automatically restores the stock goggle UI (`setprop dji.glasses_service 1`) and verifies `init.svc.dji_glasses == running` + `@/duss/mb/0x1c00`.
- **Headless CLI** (`openn3display stream | status | probe-gpu | enable-adb | install-persist | uninstall-persist | persist-status | restore | backup-vendor | verify-backups`).
- **Complete On-Device & Host Source:** Clean-room MIT C++ `host/dxgi-nvenc-sender/`, MIT C `device/video0-rx/`, and legacy OMX `device/pc-display/`.

---

## Quick Start

### Option A — Download / Build the Windows `.exe`
1. Complete the one-time prerequisites in [docs/SETUP.md](docs/SETUP.md) (N3 on firmware `01.00.0900` with OpenDJI ADB/RNDIS, Windows RNDIS IP `192.168.60.1`, FFmpeg installed).
2. Run `OpenN3Display.exe` (or build it yourself with `.\build_exe.ps1`).
3. Verify **ADB Connected** and **RNDIS PING OK** in the **Device & Diagnostics** tab.
4. Click **Start Streaming** on the **Stream Control** tab. Click **Stop & Restore UI** when finished.

### Option B — Run from Source
```powershell
git clone https://github.com/<your-username>/OpenN3Display.git
cd OpenN3Display
python -m pip install -r requirements.txt
python -m pip install -e .
python -m openn3display
```

### Build the Standalone `.exe`
```powershell
.\build_exe.ps1
# Output: dist\OpenN3Display.exe
```

---

## Documentation

- [Setup & Installation Guide](docs/SETUP.md) — Portable self-contained ZIP quickstart, RNDIS setup, CLI, and building from source.
- [Research & Benchmark Notes](docs/RESEARCH.md) — Complete empirical findings, A–I test results, `VIDEO0 Zero-Copy` measurements, OMX behavior, SELinux/persistence proofs, and Optimus vs dedicated GPU findings.
- [Hardware Census & Head-Tracking Research](docs/HARDWARE_AND_HEADTRACKING.md) — Live read-only N3 hardware proofs (`/proc/display/plane`, DUSS HAL ABI, no Wi-Fi/speakers, FunctionFS bulk, and 9-DOF M7 IMU head-tracking probe).
- [5.8 GHz Native Analog FPV Research](docs/ANALOG_RESEARCH.md) — Deep technical dossier on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) Sparrow2 SDR hardware, `AnalG3N` v9.1 (44–55 FPS dual-antenna MRC) & `free-visor` pipelines, and porting roadmap.
- [Safety & Recovery](docs/SAFETY.md) — Zero-`/vendor`-write default, ELF64 validation, fail-closed active-mapping guard, atomic backups, and exact recovery commands.
- [References & Citations](docs/REFERENCES.md) — Full attribution and license matrix (`OpenDJI`, `AnalG3N`, `E420Z`, `tinkerglass`, `free-visor`, `OpenGoggles`, `OpenG3`, `toolya`, Khronos OpenMAX IL).

---

## License

MIT License — see [LICENSE](LICENSE).
