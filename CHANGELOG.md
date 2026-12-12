# Changelog

All notable changes to **OpenN3Display** are documented in this file.

## [0.3.3] — Crystal-Clear N3 Analog FPV (`0` Steady-State Seizes, `0%` Concealed, `0` Stripes, Instant Retune, 44 dB HW RFIC AGC, 24 KiB USB TX, `640×480` Weave)

### Hardware & Firmware Breakthroughs (DJI Goggles N3 `e3t_zv300`, fw `01.00.0900`)
- **Zero-Seize + SHARERAM Ring-Isolation Stub & Instant Live Retuning (`device/analog-sdr/s2_rf_switch.sh` + `device/analog-sdr/s2_ap_hook.c` + `s2_ap_hook.ld` → `device/prebuilt/analog/s2_ap_hook.bin` `23,728 B`):**
  - Disassembled N3 L1C2's `0x730528ba` IPC builder (`0x712866fc`) and proved stock `0xc44b` (`to DSP RSCH`) messages carry byte `[r0+0x17]=2` (triggering 32–60 Eagle DSP 6–7 ms RXDMA seizes/sec at `-35 dBm`) and four RXDFE DMA pointers (`0x7320f000..0x73269000`), while Eagle DSP enforces a strict monotonic SFN sequence on `0xc44b`.
  - Installed a 48-byte (12-word) volatile SHARERAM stub at `0x73068000` (`0x73052e1e → 0x73068000`, `250 ms` retry-guarded `dw` pre-checks) gated by uncached L1C DTCM `0x7124fff0` (`0x2004fff0`): always forwards every `0xc44b` IPC to `0x7305bbf8` while zeroing **`[r0+0x17]`** (eliminating all steady-state Eagle DSP seizes!) and redirecting `[r0+0x1c..+0x28]` to `0x73200000` during Analog RX.
  - Pinned `g_diag` at exact `0x61180000` (`KEEP(*(.bss.odji_diag))` in `s2_ap_hook.ld`) for accurate `stalllog` diagnostics, enabled `cp_idle_hint()` in `stop_warm_dma_if_active()` for N3 `ENABLE_CP_OFFLOAD`, added `VTASK_DELAY(2)` in N3 `set_bw_code()`, and updated `s2_sdr_daemon` (stripped via `llvm-strip` to `322,248 B`) to run `pipe_drain()` + `set_bw4_clean()` on live channel retunes.
  - Verified live on N3 `01.00.0900` at `-35 dBm` with **`ZERO_USB_ERRORS`** across 5 channel retunes (`R5 → A1 → A2 → A1 → R5 → A1`) and `ANT2 → ANT3` switching: **`events=1`** across 47 s (`0` steady-state stalls), **`conc%=0%`**, **`late=0`**, **`err=640,0,0,0,0,0,0,0`**, **`60 FPS`**, **`ovr=0`**, **`dup=0`**, **`clk=0`**, `0x712866fc` verified (`byte[0x17]=0x00`, `73200000 × 5`), and `0x7124fff0..0x7124ffff` DTCM untouched.
- **Eliminated Periodic Horizontal Stripes via Zero-Collision SHARERAM DMA Ring (`0x73240000..0x7330bfff`):**
  - Forensics (`readmem 0x731d8000 0x1e8000`) proved N3's stock RXDFE buffer at `0x73202000..0x7323bfff` was overwriting our old `0x731d8000..0x7330cfff` ring once every `10.30 ms` wrap.
  - Relocated N3's DMA ring to **`0x73240000..0x7330bfff`** (`0x000cc000` = `835,584 B`), 100% clear of both `0x73202000..0x7323bfff` below and `0x7330d000+` above while staying 100% inside CP MPU R10 L1 D-cache.
- **Live-Verified 44 dB N3 Hardware RFIC AGC (`s2_ap_hook.bin` + `s2_sdr_daemon`):**
  - Mapped N3's 17-word SHARERAM 5.8 GHz RX gain LUT (`0x73002e34`), L1C DTCM LUT pointer (`0x71273d84`), and 26 DTCM SPI sequencer templates (`0x71266000..0x71273fc0`), with anti-hunting hysteresis (`up_thr=70, dn_thr=850`) + `2.5 s` cooldown — eliminating close-range ADC saturation (`CVBS_E_WEAK: 458 → 1`) and FM clicks (`clk: 84 → 0`).
- **CP L1 D-Cache (`MPU R10 + R11`) & 24 KiB USB TX Request Pool (`s2_cp_hook_n3.bin` `6,827 B` + `s2_ap_hook.bin`):**
  - Added dual MPU `R10 + R11` L1 D-cache regions in `s2_cp_hook_n3.c` and ported N3's 24 KiB USB TX pool upgrade (`USB_POOL_GET=0x000279df`, `USB_POOL_PUT=0x00027aaf`, `12×` fewer USB interrupts).
- **640×480 Weave Deinterlace Default, Widened Color-Killer, Long-Run V-Sync Lock Fix (`g_dcfit = 0`) & RT Scheduling (`s2_sdr_daemon`, stripped `322,696 B`):**
  - Defaulted `g_dcfit = 0` on N3 (eliminating `s2_dcf.h`'s ±6% radius-gate misfire on 27 us broad V-sync pulses at Sparrow2's 10 MHz filter skirt, which collapsed 92–100% of V-sync pulses into `0 ± 20` oscillation and caused `CVBS_E_NOVSYNC` snow lockups during long sessions; CP's mean DC tracker preserves 23–26/24 clean 417-sample broad V-sync pulses, raises `burst%` to `56–71%`, and halves `m7lag_us` to `500–750 us`).
  - Added a `bb_wait_for_wr()` 250 ms safety deadline + bogus future-`need` watchdog reset, bounded USB ZLP retries (`>16`), and fixed `conc_seen` unsigned underflow (`conc%=13981011`) on channel retunes.
  - Defaulted `g_deinterlace = 2` (`640×480 @ 60 FPS` weave, fixing 240p vertical bob jitter), widened CVBS color-killer hysteresis (`norm < 0.08f || coh < 0.22f`, fixing Color ↔ B/W flashing), and fixed 3-thread `SCHED_FIFO` decode core mask (`6u → 7u`, Cores 0–2, restoring `dec_us = 7.2–7.7 ms`).
- **Hardened Boot & Launcher Scripts (`s2_rf_switch.sh`, `n3_analog_launcher.sh`):**
  - Added retry + `350 ms` timeout on LK `dw` pre-checks so brief UART hiccups never skip Mute-Lock/CP staging, and guarded `cpufreq` sysfs writes with `[ -w ... ]` to suppress harmless SELinux stderr noise.

---

## [0.3.2] — N3 Analog Flyability Overhaul (1-Pass NEON Scaler, RT Core Pinning, DVFS Floor, Persistent Settings & LK Probe Scaffolding)

### Performance & Stutter Reduction
- **1-Pass AArch64 NEON Direct Scaler (`device/analog-sdr/n3_analog_disp.c`):** Added `expand_640_to_1920_neon()` (`vld1q_u32` + `vorrq_u32` + `vst3q_u32`) and `upscale_shm3_direct_1pass_neon()` to scale `SHM3 → ION` directly in one pass with an L1-cached 24-row bottom-left OSD strip, eliminating the intermediate `work_canvas` pass during live flight.
- **CPU Core Pinning + `SCHED_FIFO` Priority Ladder (`s2_sdr_daemon` & `n3_analog_disp`):**
  - USB3 bulk reaper pinned to **Core 0** (`SCHED_FIFO` prio 45).
  - CVBS demodulator + worker threads pinned to **Cores 1–2** (`SCHED_FIFO` prio 30).
  - `n3_analog_disp` pinned to **Core 3** (`SCHED_FIFO` prio 20).
- **CPU DVFS Floor & Clean Restore (`device/analog-sdr/n3_analog_launcher.sh`):** Saves original `scaling_governor` and `scaling_min_freq` per CPU policy, locks `scaling_min_freq` to `scaling_max_freq` (`performance` governor) during live analog flight to prevent frequency-dip frame drops, and restores stock DVFS settings on exit.

### Usability & Diversity
- **Persistent On-Goggles Analog Settings (`/data/dji/analog/analog.conf`):** `n3_analog_disp` now atomically persists and auto-restores `band`, `ch`, `std`, `fast_bw`, `ant`, `vsign`, `aspect169`, and `osd` across launches.
- **Instant Post-Scan Antenna Lock (`s2_sdr_daemon`):** Automatically triggers a single 4 ms antenna probe immediately after `SCAN DONE` to lock onto the stronger antenna without interrupting 60 FPS video.

### N3 624 MHz CP `15.36 MSPS` DSP Offload (#6 — Live-Verified on N3 `01.00.0900`!)
- **First 624 MHz CP `15.36 MSPS` Offload on DJI Goggles N3 (`device/prebuilt/analog/s2_ap_hook.bin`, `s2_cp_hook_n3.bin`, `n3_cp_offsets.conf`):**
  - Mapped N3's unique CP idle loop (`0x70003bc6`, `wfi; b.n .-2`) and verified `16 KiB` free CP ITCM tail (`0x7006c000..0x7006ffff`) via LK fastboot dump.
  - Built CP-offload-enabled N3 `s2_ap_hook.bin` (`22,116 B`), bundled `s2_cp_hook_n3.bin` (`6,829 B` → `0x7006e500`) + `n3_cp_offsets.conf` (`0x70003bc4`/`0x70003bc8` verified 2-word `b.w` patch), and updated `s2_rf_switch.sh` + `analog.py` (`Install Bundle` now installs all 11 assets automatically).
  - Live-verified on N3 (`A1 5865 MHz`): `cp=1`, `L=976207` (full `15.36 MSPS`, up from `10.24 MSPS`), `fps=76`, `dec_us=8.9 ms`, `clr=1`, `slips=0`, `ovr=0`.
- **Offline N3 LK Dump Analyzer (`device/analog-sdr/n3_lk_probe.py` + `tests/test_n3_lk_probe.py`):** Parses raw `.bin` or LK `dw` text dumps of N3's decrypted `CP` ITCM and `l1c_bllk` to generate verified `.conf` files.

---

## [0.3.1] — N3 Analog Stability, L1C2 Mute-Lock, OpenGoggles Guards & 11-Row Menu

### Fixed
- **Matching v10 Sparrow2 Hook (`device/prebuilt/analog/s2_ap_hook.bin`, `16,125 B`):** Updated from v9.1 (`16,940 B`) so the N3 AP hook matches `s2_sdr_daemon` v10's `10.24 MSPS` 3:2 polyphase & `7.68 MSPS` flags.
- **Restored N3 `01.00.0900` 2-Word L1C2 Mute-Lock in `s2_rf_switch.sh`:** Applies `0x73029d94 → 0x22022217` and `0x73029db0 → 0x7320e040` on `e3t_zv300` (eliminating 320 ms/480 ms mute windows), plus widened hooked-AP enumeration window (`8s → 20s`, `OpenGoggles 938a80d`) and post-bringup ping retries (`10 → 20`).
- **Fixed Cold-Boot Zombie Daemon (`n3_analog_launcher.sh`):** Tracks `sdr_daemon.pid` and uses `pkill -f` so `/vendor/odji_s2_sdr_daemon` and `/vendor/odji_n3_analog_disp` always terminate cleanly on exit (preventing `post-bringup ping failed` & USB contention on subsequent launches).
- **Fixed Cold-Boot Exit-to-Stock Black Screen (`n3_menu_supervisor.sh`):** Clears stale `glasses_stop`/`glasses_start` flags after `n3_analog_launcher.sh` returns so `dji_glasses` is never killed right after restoration.
- **Fixed SHM3 Frame-Drop Bug (`n3_analog_disp.c`):** Removed overly strict `gen1 != gen0` frame rejection that dropped locked 60–89 FPS fields down to 1.5 FPS, and switched OSD FPS readout to a rolling 2-second window.

### Added
- **`OpenGoggles` (`e9cc748`, `14e545b`, MIT) N3 SDR Hardening (`s2_sdr_daemon`):**
  - Frozen-scan guard (`2s` cooldown on identical `CMD_SCAN_CH` diversity buffers) + RFIC gain write suppression (`if (idx == g_rf_gain_idx) return;`) + 30s locked diversity backoff (prevents periodic 4 ms blitz stalls during locked 60 FPS video).
  - SMPTE-calibrated NTSC chroma V-sign default (`-1`), live-toggleable from the on-screen menu.
- **Expanded 11-Row 2-Button On-Screen Analog Settings Menu (`n3_analog_disp.c`):** Added **`ANTENNA`** (`AUTO / ANT2 / ANT3 / DUAL`) and **`NTSC V-SIGN`** (`-1 (SMPTE) / +1`) toggles.

---

## [0.3.0] — AnalG3N v10 Color CVBS Comb-Filter Upgrade, Expanded On-Screen Menu & Support Bundle Export

### Added & Upgraded
- **AnalG3N v10 (`a6c8616`, MIT) CVBS Decoder (`device/prebuilt/analog/s2_sdr_daemon`):**
  - Rebuilt `s2_sdr_daemon` with the new `sdr/cvbs/` pipeline: **3-line adaptive comb filter with burst-referenced chroma** (eliminating diagonal chroma-carrier scanlines on live NTSC/PAL Betaflight VTX feeds), least-squares H-sync line-lock, windowed-sinc 640-px resampling, temporal noise reduction, scene-cut-aware concealment, and FP16 NEON acceleration.
  - Expanded NTSC 15.36 MSPS decode window (`FM_FIELD_NTSC_B = 278528 B`) to recover the bottom ~11.7 picture lines.
  - Upgraded IPC to **SHM v3 (`sdr_shm3_t`, magic `"3MHS"`, 3 rotating slots)** in `device/analog-sdr/n3_analog_disp.c` with native `640×480` NTSC / `640×576` PAL / `4:3` vs `16:9` resampling and bottom-left OSD placement (no overlap with top Betaflight OSD).
- **Expanded 9-Row 2-Button On-Screen Analog Settings Menu (`n3_analog_disp.c`):**
  - Added live toggles for **`STANDARD`** (`AUTO / NTSC / PAL`), **`VIDEO MODE`** (`QUALITY COLOR / FAST B/W`), and **`ASPECT`** (`4:3 / 16:9`) alongside `BAND`, `CHANNEL`, `AUTO SCAN`, `OSD BANNER`, `EXIT TO O4`, and `CLOSE MENU`.
- **Auto-Saved Rotating PC Logs & 1-Click `Export Support Bundle (.zip)` (`src/openn3display/diagnostics.py`):**
  - Every GUI session log line is automatically appended to `~/.openn3display/openn3display.log` (size-rotated at 2 MiB to `.1`).
  - Added **`Export Support Bundle (.zip)`** and **`Open Log Folder`** buttons on the **Logs** tab — bundles PC logs, `settings.json`, system snapshot, and (if goggles are connected) all on-goggles `/data/local/tmp/odji/*.log` & `/data/dji/glasses_menu.log` into one ZIP for easy issue reporting.

### Fixed
- Fixed SELinux `Permission denied` on `/vendor/odji_die_probe` when launching Analog from the PC app (`u:r:su:s0` now runs `/data/dji/analog/*` while cold-boot `start_dji_system` / `dji_services` runs `/vendor/odji_*`).

---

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
