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

> Why `25–30 ms` (~5–15 ms spread)? Two unsynchronized 60 Hz display scanouts (PC + goggles) naturally beat in and out of phase by up to 1 frame (`16.67 ms`), on top of `~1.5–2.1 ms` NVENC encode + `~0.1 ms` RNDIS TCP + `~2–5 ms` VDEC hardware decode. For comparison, DJI's native O4 radio link is ~24–32 ms.

---

## Architecture (Default Zero-`/vendor`-Write Pipeline)

```mermaid
flowchart LR
    A["Windows Desktop (DXGI OutputDuplication + HW Cursor)"] --> B["Native C++ Sender (n3_dxgi_nvenc.exe)"]
    B --> C["D3D11 VideoProcessor (sRGB -> BT.709 NV12) + NVENC ULL (1.5-2.1 ms)"]
    C -->|"USB RNDIS TCP 192.168.60.2:5572 (or usb-adb)"| D["n3_video0_rx (/data/local/tmp/odji)"]
    D --> E["/dev/vdec0 HW H.264 Decode (2-5 ms, ION DMA-BUF)"]
    E --> F["/dev/dji_display plane 4 (VIDEO0) + plane 5 (gfx0 Battery/Temp OSD)"]
    F --> G["N3 1080p60 Display (25-30 ms glass-to-glass)"]
```

---

## Features

- **Sleek Minimalistic Windows GUI (`OpenN3Display.exe`)** — 4 focused tabs (`Stream · Analog · Device · Logs`), obsidian dark theme, 83 FPS zero-jitter native Win32 resize:
  - **Interactive First-Time Setup Checklist & Animated Activity Loader:** Auto-scans USB/MI_04 driver, ADB, RNDIS/Plug-and-Play, and Persistent Root on launch with inline 1-click action buttons, auto-collapses once ready, and displays a live animated top progress bar + spinner whenever background commands are running.
  - **Stream:** One-click Start / Stop (`Ctrl+Alt+S` global hotkey works from inside fullscreen sims), `RNDIS USB (25–30 ms)` or `USB Plug-and-Play (No IP Setup)`, bitrate, monitor index, auto-detected GPU encoder (`dxgi-nvenc`, `d3d11-nvenc`, `qsv-zc`, `amf-d3d11`), native on-goggles **Battery % & SoC Temp `gfx0` OSD** (invisible on PC monitor), and live FPS / Mbps / TCP send cards.
  - **Analog (Upgraded in v0.3.3 — Broadcast-Clean `60 FPS` Full Color, `0` Steady-State Seizes, `0%` Concealed, `0` Stripes, Instant Retune, 624 MHz CP `15.36 MSPS` + 44 dB HW RFIC AGC):**
    - Guided **Analog Setup Checklist** + 4 live KPI cards (**ANALOG STATUS**, **CHANNEL**, **SPARROW2 RF**, **NATIVE MENU**: `Persistent ✓` / `Session Only` / `Not Installed`) with smart Install/Remove button states.
    - Volatile RAM-only Sparrow2 bring-up with **N3 `01.00.0900` 624 MHz CP `15.36 MSPS` DSP offload** (`s2_cp_hook_n3.bin`, L1D-cached SHARERAM), **2-word L1C2 Mute-Lock** (`0x73029d94`/`0x73029db0`), **48-byte zero-seize + SHARERAM ring-isolation stub** (`0x73052e1e → 0x73068000`, DTCM gate `0x7124fff0`, zeroes `0xc44b [r0+0x17]` → `0%` concealed, `640/640` lines, instant retune), **zero-collision `0x73240000..0x7330bfff` DMA ring** (`0` horizontal stripes), **24 KiB USB TX pool**, **44 dB hardware RFIC AGC**, and 3-line adaptive comb-filter color decoder (`sdr/cvbs/`, FP16 NEON, `640×480` weave default).
    - Direct 1080p `/dev/dji_display` SHM v3 renderer (`n3_analog_disp`) with **1-pass AArch64 NEON scaler**, `SCHED_FIFO` core pinning, persistent `/data/dji/analog/analog.conf`, bottom-left OSD (zero Betaflight top-OSD overlap), and an 11-row **2-Button On-Screen Analog Settings Menu** (`Tap OK` = open / cycle `Band`, `Channel`, `Standard: AUTO/NTSC/PAL`, `Video Mode: Quality Color / Fast B/W`, `Antenna: AUTO/ANT2/ANT3/DUAL`, `NTSC V-Sign: -1/+1`, `Aspect: 4:3/16:9`, `Auto-Scan`, `OSD`, `Exit`; `Tap Back` = next row; `Hold Back 1.2s` = exit to Digital O4), live Raceband R1–R8 spectrum scanner, and 1080p60 synthetic color-bars test.
    - Optional 1-click **Native DJI `Settings → Analog` Menu** (`mod_n3_menu.so` + 4 flat `/vendor/odji_*` helper binaries totaling ~420 KB for 100% untethered cold-boot standalone launch with Persistent Root), with `Analog Mode` (`Off` / `Launch Analog` / `Test Color Bars (6s)`), `Band` (`R/F/E/B/A`), `Channel` (`Ch 1–8` with live MHz), and 1-click removal.
  - **Auto-Saved Rotating Logs & 1-Click Support Bundle (NEW in v0.3.0):** All session logs auto-save to `~/.openn3display/openn3display.log` (2 MiB rotating), and the **Logs** tab provides **`Export Support Bundle (.zip)`** to collect PC + goggles logs into a single ZIP for troubleshooting.
  - **1-Click Untethered Persistent Root (Zero `/vendor` Writes):** Installs self-rearming `/cache/upgrade_test/persist.sh` (`u:r:start_dji_system:s0`) so N3 (`01.00.0900`) boots with root ADB + `/data/dji/on_boot.sh` automatically — no Zadig needed on any other PC once installed, and 1-click uninstall back to 100% stock.
  - **1-Click `USB Driver (MI_04)` & `Auto-Setup RNDIS`:** Verifies `MI_04` WinUSB status (launches bundled official Zadig 2.9 only if needed) and auto-detects the DJI RNDIS adapter name.
  - **Safe Auto-Restore:** Stopping the stream, cancelling startup, closing the window, or hitting any error automatically restores the stock goggle UI (`setprop dji.glasses_service 1`) and verifies `init.svc.dji_glasses == running` + `@/duss/mb/0x1c00`.
- **Headless CLI** (`openn3display stream | status | probe-gpu | enable-adb | install-persist | uninstall-persist | persist-status | restore | backup-vendor | verify-backups | analog-install | analog-start | analog-stop | analog-tune | analog-scan | analog-synth | analog-install-menu | analog-remove-menu`).
- **Complete On-Device & Host Source:** Clean-room MIT C++ `host/dxgi-nvenc-sender/`, MIT C `device/video0-rx/`, MIT C `device/analog-sdr/` (`n3_analog_disp.c`, `mod_n3_menu.c`, `n3_menu_supervisor.sh`, `n3_analog_launcher.sh`), and legacy OMX `device/pc-display/`.

---

## Quick Start

### Option A — Portable Self-Contained Package (Recommended)
1. Download or build `OpenN3Display-Portable-Windows-x64.zip` (`.\build_exe.ps1 -Portable`) and unzip it anywhere — **no Python, FFmpeg, or ADB install needed**.
2. Boot your Goggles N3 (`01.00.0900`, **OTG Wired Connection = OFF**), connect via USB-C, and run `OpenN3Display.exe`.
3. Follow the live **First-Time Setup Checklist** on the **Stream** tab (1-click `Install Driver` if first time on this PC, `Enable ADB`, `Setup RNDIS`, and optional `Install` Persistent Root).
4. Once green (`✓ All set`), click **`▶ Start Streaming`** (or press **`Ctrl+Alt+S`**). Click **`■ Stop & Restore`** when finished.

### Option B — Run from Source
```powershell
git clone https://github.com/nitinbngowda/OpenN3Display.git
cd OpenN3Display
python -m pip install -r requirements.txt
python -m pip install -e .
python -m openn3display
```

### Build the Portable ZIP / Standalone `.exe`
```powershell
# Recommended: self-contained portable folder + ZIP (bundles FFmpeg, ADB, n3_dxgi_nvenc, Zadig 2.9, OpenDJI helpers)
.\build_exe.ps1 -Portable
# Output: dist\OpenN3Display-Portable-Windows-x64.zip

# Lightweight single-file exe (uses system FFmpeg/ADB):
.\build_exe.ps1
# Output: dist\OpenN3Display.exe
```

### Upgrading from a Previous Version (e.g., `v0.1.x` / `v0.2.x` → `v0.3.0`)
1. **Replace the PC App:** Download and unzip the new `OpenN3Display-Portable-Windows-x64.zip` (your saved settings in `%USERPROFILE%\.openn3display\settings.json` are preserved automatically).
2. **Connect your Goggles N3** over USB-C and open the new `OpenN3Display.exe`:
   - **Persistent Root:** No action needed — stays intact across upgrades.
   - **PC Streaming (`VIDEO0 Zero-Copy`):** Auto-updates automatically the next time you click **`▶ Start Streaming`**.
   - **5.8 GHz Analog Bundle (Required for `v0.3.0` AnalG3N v10 Color CVBS upgrade):** Open the **Analog** tab → click **`Uninstall`** → then click **`Install Bundle`** to push the new `s2_sdr_daemon` (v10 comb filter) and `n3_analog_disp` (SHM v3 + 9-row menu) to `/data/dji/analog/`.
   - **Native DJI `Settings → Analog` Menu (if installed):** On the **Analog** tab → click **`Remove Menu`** → then click **`Install Settings Menu`** so `/vendor/odji_*` helper binaries match the new `v0.3.0` binaries for cold-boot standalone launch.
3. **Reboot the goggles** once after updating the Native Menu.

### Full Uninstall (Restore 100% Stock)
Connect goggles over USB-C and run in order:
1. **Analog tab → `Remove Menu`** (removes `/vendor/mod_n3_menu.so` & `/vendor/odji_*` and restores stock UI).
2. **Analog tab → `Uninstall`** (removes `/data/dji/analog/` & `/data/dji/on_boot.sh`).
3. **Device tab → Persistent Root → `Uninstall`** (removes `/cache/upgrade_test/persist.sh`).
4. Reboot goggles (optionally delete `%USERPROFILE%\.openn3display` on PC).

---

## Documentation

- [Setup & Installation Guide](docs/SETUP.md) — Portable self-contained ZIP quickstart, RNDIS setup, CLI, and building from source.
- [Research & Benchmark Notes](docs/RESEARCH.md) — Complete empirical findings, A–I test results, `VIDEO0 Zero-Copy` measurements, OMX behavior, SELinux/persistence proofs, and Optimus vs dedicated GPU findings.
- [Hardware Census & Head-Tracking Research](docs/HARDWARE_AND_HEADTRACKING.md) — Live read-only N3 hardware proofs (`/proc/display/plane`, DUSS HAL ABI, no Wi-Fi/speakers, FunctionFS bulk, and 9-DOF M7 IMU head-tracking probe).
- [5.8 GHz Native Analog FPV Research](docs/ANALOG_RESEARCH.md) — Deep technical dossier on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) Sparrow2 SDR hardware, `AnalG3N` v9.1 (44–55 FPS dual-antenna MRC) & `free-visor` pipelines, and porting roadmap.
- [Safety & Recovery](docs/SAFETY.md) — Zero-`/vendor`-write default, ELF64 validation, fail-closed active-mapping guard, atomic backups, and exact recovery commands.
- [References & Citations](docs/REFERENCES.md) — Full attribution and license matrix (`OpenDJI`, `AnalG3N`, `E420Z`, `tinkerglass`, `free-visor`, `OpenGoggles`, `OpenG3`, `toolya`, Khronos OpenMAX IL).

---

## Credits & Acknowledgments

OpenN3Display would not exist without the open DJI FPV goggles research community:

- **[OpenDJI](https://github.com/open-dji/OpenDJI) (MIT)** — Foundational N3 (`e3t_zv300`) root/ADB research, DUML v1 framing, `/cache/upgrade_test` discovery, atomic `/vendor` push workflow, offline ELF64 validator, and the MIT `pc-display` OMX receiver.
- **E420Z (`PC-TO-GOGGLES.md`, MIT docs)** — Public documentation of the TCP `5572` Annex-B framing and OpenMAX IL tunnel sequence.
- **OpenGoggles (MIT)** — Frozen-scan diversity guard, RFIC gain write suppression, widened hooked-AP enumeration window, and SMPTE NTSC chroma V-sign calibration.
- **AnalG3N (`yi5`, GPLv3)** — Upstream Sparrow2 SDR & CVBS comb-filter research and prebuilt SDR daemon/hook components (see [docs/REFERENCES.md](docs/REFERENCES.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
- **djAI / tinkerglass / fuck-visor / OpenG3 / toolya** — Public architectural research and prior art (cited in [docs/REFERENCES.md](docs/REFERENCES.md)).
- **[ArmasF31/dji-goggles-n3-pc-stream](https://github.com/ArmasF31/dji-goggles-n3-pc-stream)** — Inspiration for showing live Goggles Battery % and SoC temperature during PC streaming (implemented here natively on the goggles' `gfx0` hardware plane).
- **External Tools & SDKs:** [NVIDIA Video Codec SDK (`nvEncodeAPI.h`)](https://developer.nvidia.com/nvidia-video-codec-sdk) (MIT), [Khronos OpenMAX IL 1.1.2](https://www.khronos.org/openmax/), [FFmpeg](https://ffmpeg.org/), [Android Platform-Tools (ADB)](https://developer.android.com/tools/releases/platform-tools), [Zadig 2.9 (`pbatard/libwdi`)](https://github.com/pbatard/libwdi), [PyUSB](https://github.com/pyusb/pyusb) / [libusb](https://libusb.info/), and [PyInstaller](https://pyinstaller.org/).

See [docs/REFERENCES.md](docs/REFERENCES.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the complete attribution and license matrix.

---

## License

- **OpenN3Display original source code** (`src/openn3display/`, `host/dxgi-nvenc-sender/`, `device/video0-rx/`, `device/pc-display/`, `n3_analog_disp.c`, `mod_n3_menu.c`, `n3_lk_probe.py`) is licensed under the **MIT License** — see [LICENSE](LICENSE).
- **Bundled Analog SDR binaries** (`s2_sdr_daemon`, `s2_ap_hook.bin`, `s2_cp_hook_n3.bin`) and **Portable Windows ZIP third-party tools** (`ffmpeg.exe`, `zadig-2.9.exe`, `adb.exe`) remain governed by their respective **GPL-3.0 / LGPL / Apache-2.0** licenses — see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the complete binary-to-source correspondence table.
