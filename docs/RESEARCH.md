# Research, Architecture & Empirical Benchmark Findings

This document records the complete engineering investigation conducted on **DJI Goggles N3 (`e3t_zv300`, firmware `01.00.0900`)** and a **Windows 11 Optimus laptop (Intel Graphics + NVIDIA GeForce RTX 5050 Laptop GPU, 2560×1440 @ 144 Hz)** that reduced glass-to-glass streaming latency from **`95–100 ms`** down to **`38–52 ms`**.

---

## 1. Measurement Methodology

- **Ground Truth (Glass-to-Glass):** A full-screen high-precision millisecond clock displayed on the PC screen filmed simultaneously with the goggles display at high frame rate (120/240 fps phone camera). Latency is read directly as `T_pc_clock - T_goggles_clock` across multiple frames.
- **Why host CSV timestamps alone were misleading:** Early `ffmpeg` runs with default CFR pacing duplicated ~80 frames during NVENC initialization and burst-dropped ~15 frames during capture catch-up (`890` output AUs vs `810` `showinfo` captures), creating an artificial ~250 ms index skew in naive CSV pairing even when true camera-measured latency was `95–100 ms`. Host CSVs were therefore used strictly for `send_dur_ms`, AU byte sizes, FPS pacing, and IDR/P ratios, while all latency claims come from camera measurements.

---

## 2. Complete A–I Benchmark Matrix

| Variant | Host Pipeline | Device Receiver Config | Measured Glass-to-Glass | Key Device Log / Observation |
|---|---|---|---|---|
| **A (Stock)** | `ddagrab → hwdownload → CPU scale + yuv420p` (CFR, `6M`) | Stock `/vendor/mod_pc_display.so` (`in=16`, `main=7`, `ts+=16666`) | **`95–100 ms`** | `send_dur_ms` med `0.13 ms`; `frames=600 sent=601 empty=600` |
| **B (Control)** | Same | `mod_pc_display_exp.so`, all toggles OFF | **`95–100 ms`** | `dec in_buf want=16 min=3 actual=16 use=16` (`nBufferCountMin = 3` proven) |
| **C** | Same | `ODJI_PC_DISABLE_REORDER=1` (`0x7f000036`) | **`95–100 ms`** (negligible diff) | `disable vdec reorder ret=0` (`OMX_ErrorNone`); NVENC ULL Baseline already had 0 B-frames |
| **D** | Same | `C + TCP_NODELAY=1 + IN_BUF=4` | **`95–100 ms`** | `tcp_nodelay ret=0`, `dec in_buf want=4 min=3 actual=4 use=4` |
| **E** | Same | `D + SKIP_SUB=1` (skip per-frame sub-layer `memset` + `EmptyThisBuffer`) | **`95–100 ms`** | `ready: in=4 sub=7 skip_sub=1`, `frames=870 sent=871 empty=870` (zero decoder input queue) |
| **E + `d3d11-nvenc`** | **`ddagrab → hwdownload(bgra) → hwupload_cuda,scale_cuda(nv12) → h264_nvenc ULL`** (`-delay 0 -bf 0 -fps_mode vfr -flush_packets 1`) | Variant E | **`50–60 ms`** (**−40 to −45 ms**) | `806` frames, `60.14 fps`, `send_med=0.10 ms`; eliminated CPU scale/CSC & CFR buffering |
| **F + `d3d11-nvenc`** | Same GPU NVENC ULL + VFR | **`E + MAIN_BUF=4 + TS_MODE=real`** | **`38–52 ms`** (**−10 to −15 ms**) | `tunnel_buf want=4 dec_min=3 dec_act=4 sink_min=3 sink_act=4` |
| **G + `d3d11-nvenc`** | Same GPU NVENC ULL + VFR | **`E + MAIN_BUF=4 + TS_MODE=zero`** | **`38–52 ms`** | Equivalent to `F` |
| **H (`liveview`)** | N/A (device-only load test) | `ODJI_PC_SINK_LIVEVIEW=1` (`OMX.dji.iv_renderer.yuv.liveview`) | **Failed load** | Aborted inside `setDisplayConfig:1059` with `!!! ASSERT:mCompositor` |
| **I + `120 fps`** | Same GPU NVENC ULL @ `120 fps` | `MAIN_BUF=3`, `IN_BUF=3`, `TS_MODE=real` | **`~38–52 ms`** (plateau) | `dec in_buf use=3`, `sink_act=3`, `dec_act=4`; hit display/pipeline floor |
| **F + `qsv-zc`** | `ddagrab → hwmap=derive_device=qsv → vpp_qsv → h264_qsv` (`-async_depth 1 -bf 0`) | Variant F | **`120+ ms`** | Zero-copy on Intel iGPU, but Intel QSV MFX buffers ~4–5 frames internally |

---

## 3. Key Technical Discoveries

### 3.1 On-Device OMX Pipeline (`vc8000d → extra_blending`)
- **Components:** `OMX.dji.video_decoder.avc.vc8000d` (port `0` AVC in, port `1` NV12 out) tunneled via `OMX_SetupTunnel` to `OMX.dji.iv_renderer.yuv.extra_blending` (port `0` main `1920×1080` NV12, port `1` sub `640×360` NV12).
- **Real buffer minimums (proven from `OMX_GetParameter` logs):**
  - `vc8000d` input port: `nBufferCountMin = 3`
  - `vc8000d` output port: `nBufferCountMin = 3` (allocates `dec_act = 4` even when requesting `3`)
  - `extra_blending` main port: `nBufferCountMin = 3` (accepts `sink_act = 3` or `4`, down from stock `7`)
- **Disable Reorder (`0x7f000036`):** `OMX_SetParameter(dec, 0x7f000036, &OMX_CONFIG_BOOLEANTYPE{bEnabled=OMX_TRUE})` returns `0` (`OMX_ErrorNone`).
- **Why `OMX.dji.iv_renderer.yuv.liveview` cannot replace `extra_blending` after `release`:** `liveview` opens cleanly (`sink liveview=0`), then aborts during `sink_set_url()` (`setDisplayConfig:1059`) with `!!! ASSERT:mCompositor` because the parent `dji_glasses` UI compositor was intentionally killed to release the display plane.
- **Why shrinking `MAIN_BUF` (7 → 4) + real/zero timestamps saved ~10–15 ms:** Stock `pc_omx.c` allocated 7 tunnel buffers and stamped synthetic `o->ts += 16666` µs timestamps regardless of actual frame arrival times. Switching to `MAIN_BUF=4` + real monotonic µs (or `0`) dropped latency from `50–60 ms` to `38–52 ms`.

### 3.2 SELinux, `/vendor`, and `hidepid=2` Constraints on N3
- **`u:r:dji_services:s0` vs `u:r:su:s0`:**
  - `dji_glasses` runs in `u:r:dji_services:s0`. Preloading a `.so` from `/data/local/tmp/odji/` (`shell_data_file`) fails with `CANNOT LINK EXECUTABLE "nohup": couldn't map ".../mod_pc_display_exp.so" segment 2: Permission denied` because `dji_services` may only exec-map `vendor_file` (on `/vendor`), not `shell_data_file`.
  - Conversely, `adb shell` (`u:r:su:s0`) is blocked by SELinux `neverallow` from writing `vendor_file`, while `dji_blackbox` (`u:r:dji_services:s0`) can write flat files into `/vendor` once `su` remounts `/vendor` read-write — hence OpenDJI's two-domain atomic `vendor_push.py` protocol.
- **`/proc` `hidepid=2`:** `/proc` is mounted with `hidepid=2,gid=3009`, so `ps` and `killall` from `adb shell` (`su`) cannot enumerate `dji_services` processes. Reliable UI liveness checks therefore use `getprop dji.glasses_service`, `getprop init.svc.dji_glasses`, and `/proc/net/unix` (`@/duss/mb/0x1c00`).
- **Battery visibility:** `/sys/class/power_supply` is empty (`total 0`) and `dumpsys battery` is absent on N3; battery percentage and charge status are reported by `IntegratedBatteryManager` in `/blackbox/system/system.log` (`batteryPercent`, `voltage`, `charge_state`).
- **Untethered `/cache/upgrade_test` Boot Persistence on N3 `01.00.0900` (PROVEN LIVE — Boot `225`):**
  - **Correction to earlier hypothesis:** Although `/vendor/etc/fstab.e3t` lists `force_format` on `/cache` (as well as `/data`), `fs_mgr` only formats on mount failure — `/cache` **does survive cold reboots** (`/cache/recovery/last_kmsg.2` dated 2 months prior). Earlier `adb shell ls /cache/upgrade_test/upgrade_info` failed only because `u:r:su:s0` is denied `cache_file` by Enforcing SELinux, whereas `dji_services` has full read/write access to `/cache/upgrade_test/`.
  - **Proven mechanism:** `/system/bin/product_config.sh:239` runs `start_upgrade_test.sh -r &` → `upgrade_test load_cmd &` on every boot. Writing `/cache/upgrade_test/persist.sh`, `UP_INFO_BLK_UP_TEST_SAVED_CMD` (`60 B`: `/system/bin/sh /cache/upgrade_test/persist.sh # upgrade_test`), and `upgrade_info` (`upgrade_tag:client_saved_cmd_size\nvalue:0x3c\n`) via `dji_services` executes `persist.sh` in **`u:r:start_dji_system:s0`** on every untethered cold reboot.
  - **Live proof (untethered USB-disconnected cold reboot `224 → 225`):** `persist_ran_boot_225 ctx=u:r:start_dji_system:s0` → `adb_enabled_boot_225 cfg=rndis,mass_storage,bulk,acm,adb` → `rearmed_boot_225 len=60` (self-rearmed 8 s later after `upgrade_test` deleted the consumed block file). Plain `adb shell id` returned `uid=0(root)` immediately on plug-in with **zero `/vendor` writes, zero `/system` writes, zero `devmem`, and instant 1-click uninstall** (`openn3display install-persist` / `uninstall-persist`).
- **Why G3 `gps.default.so` `DT_NEEDED` persistence (`AnalG3N`) does not apply directly to N3 `01.00.0900` (PROVEN):** Live read-only inspection of N3's `/vendor/lib64/gps.default.so` (`130,936 B`) shows **no unused `libandroid_net.so` `DT_NEEDED` entry** (only 10 core libs: `libc`, `liblog`, `libcutils`, `libhardware`, `libutils`, `libz`, `libduml_util`, `libc++`, `libm`, `libdl`), and Enforcing SELinux blocks `mkdir /vendor/odji`. Patching a `dji_sys`-loaded library also carries high brick risk on N3 (no recovery partition).

### 3.3 Startup Sequencing & `pc-display.lock` Race Fix
- `pc_display.c`'s `acquire_lock()` uses `open("/data/local/tmp/odji/pc-display.lock", O_CREAT | O_EXCL | O_WRONLY, 0666)` — checking file existence only (no `flock()`, no PID check) and unlinking only in `mod_exit()`.
- `/system/etc/init/dji_glasses.rc` defines `service dji_glasses` without `oneshot`, so `init` auto-restarts it while `dji.glasses_service == 1`.
- Replacing the fixed `sleep 1` with:
  1. `setprop dji.glasses_service 0`
  2. Poll `getprop init.svc.dji_glasses` until `"stopped"` (15 s timeout)
  3. `sleep 1`, remove `pc-display.lock` & `pc-display-arm`, then launch
  4. Restore with `setprop dji.glasses_service 1` + `init.svc.dji_glasses == running` + stability check
  completely eliminated `another instance owns pc-display.lock` startup races across all subsequent runs.

### 3.4 Windows Optimus GPU Topology & FFmpeg Findings
- Probing `IDXGIFactory1::EnumAdapters1` on the test laptop revealed:
  - `Adapter 0: Intel(R) Graphics (0x8086)` — **`outputs=1`** (owns the `2560×1440 @ 144 Hz` panel)
  - `Adapter 1: NVIDIA GeForce RTX 5050 Laptop GPU (0x10de)` — **`outputs=0`**
- `scale_d3d11=1920:1080:format=nv12` fails on this D3D11 driver with `Could not create the texture (80070057)`.
- Passing global `-init_hw_device cuda=cu -filter_hw_device cu` conflicts with `ddagrab`'s internal D3D11 device; omitting those global flags lets `ddagrab → hwdownload,format=bgra` feed `-vf hwupload_cuda,scale_cuda=1920:1080:format=nv12` cleanly.
- `-fps_mode passthrough` triggered non-monotonic DTS muxer warnings on raw H.264 output; `-fps_mode vfr` eliminates warnings with zero CFR buffering.
- Although `qsv-zc` (`ddagrab → hwmap=derive_device=qsv → vpp_qsv → h264_qsv`) runs 100% zero-copy on Adapter 0, `h264_qsv` introduced ~70 ms of extra internal latency (`120+ ms` total) compared to NVIDIA `h264_nvenc` ULL (`38–52 ms` total).

### 3.5 Direct DUSS HAL `VDEC → VIDEO0` Zero-Copy Receiver (`n3_video0_rx`, PROVEN)
- Clean-room MIT standalone AArch64 binary ([n3_video0_rx.c](file:///C:/Development/OpenN3Display/device/video0-rx/n3_video0_rx.c)) that bypasses OpenMAX IL `extra_blending` completely by driving `/dev/ion0`, `/dev/vdec0` (`no_reorder=1`, `stride_align=256`), and `/dev/dji_display` (`VOP 0`, `plane 4` `VIDEO0`) directly via `libduml_hal.so` and `libduml_vcodec.so`.
- **Live N3 Measurements:**
  - **Throughput & Stability:** `1,141 / 1,141` frames decoded and scanned out at **`60.26 fps`**, **`0` errors**, **`2–5 ms`** VC8000D hardware decode time per 1080p frame.
  - **FIFO Backlog Control (`--max-queued`):** With `--max-queued 2`, `v0.log` confirmed `push=643, pop=642` (**only 1 frame in flight**, 0 frames of extra display queue); default `--max-queued 3` maintains smooth 60 fps while capping startup bursts.
  - **Proven Latency Floor (`~38–55 ms` on both Optimus and dedicated RTX MUX):** With the goggles side now proven at its physical 60 Hz floor (**~10–22 ms**: `0.14 ms` TCP + `2–5 ms` VC8000D + `0–16.7 ms` 60 Hz scanout phase), the remaining `~25–35 ms` is entirely on the Windows FFmpeg host (`ddagrab` + `hwdownload`/`hwupload_cuda` + `h264_nvenc` + pipe). FFmpeg 9.1's `scale_d3d11` failed with both `:format=nv12` (`80070057`) and bare BGRA (`Unsupported pixel format: (null)`), and `hwmap=derive_device=cuda` returned `Function not implemented`, confirming `hwupload_cuda,scale_cuda` is the best FFmpeg pipeline.
  - **Key Architectural Advantage:** Runs purely from `/data/local/tmp/odji/n3_video0_rx` (`22 KB`) with **ZERO `/vendor` writes**, **ZERO `LD_PRELOAD`**, and **ZERO brick risk** — making it the default receiver backend in `OpenN3Display`.

### 3.6 Native C++ DXGI → D3D11 NVENC → TCP Sender (`n3_dxgi_nvenc.exe`, PROVEN: 25–30 ms)
- Clean-room MIT C++17 Windows sender ([n3_dxgi_nvenc.cpp](file:///C:/Development/OpenN3Display/host/dxgi-nvenc-sender/n3_dxgi_nvenc.cpp) + MIT [nvEncodeAPI.h](file:///C:/Development/OpenN3Display/host/dxgi-nvenc-sender/nvEncodeAPI.h), compiled statically via LLVM-MinGW UCRT) that completely replaces FFmpeg and Python frame piping.
- **Pipeline:** `IDXGIOutputDuplication` → `ID3D11VideoProcessor` (GPU BGRA→NV12 + 1080p scale) → `nvEncodeAPI64.dll` (`NV_ENC_PRESET_P1_GUID`, `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, `frameIntervalP=1` IPPP-only, `outputAUD=1`) → direct Winsock2 `TCP_NODELAY` (`[u32 LE len][AU]`).
- **Live Measurements (RTX 5050 Laptop GPU + DJI Goggles N3 `VIDEO0`):**
  - **Self-test GPU encode latency (`--self-test`):** `60/60` 1080p frames, **`1.49–2.02 ms`** average per frame (~500–660 FPS encode capacity).
  - **End-to-end glass-to-glass latency (`rndis-tcp` + `dxgi-nvenc` + `n3_video0_rx`):** **`25–30 ms`** — within ~5–8 ms of the physical 60 Hz scanout floor and matching DJI's native O4 radio link (`24–32 ms`), with **zero `/vendor` writes**.
- **Engineering Discoveries & Fixes:**
  1. **Optimus Dual-Adapter Support:** On hybrid laptops where the internal panel is wired to Intel iGPU (`Adapter 0`) while NVENC lives on NVIDIA dGPU (`Adapter 1`), opening `IDXGIOutputDuplication` on the output-owning adapter (`cap_dev`) and uploading via staging texture to the NVIDIA encode device (`dev`) still eliminates FFmpeg + stdout pipe and achieves `25–30 ms`. On dGPU-attached displays (`cap_luid == nv_luid`), it runs 100% zero-copy on a single D3D11 device.
  2. **DXGI Hardware Mouse Cursor:** Windows hardware cursors live on a separate overlay plane outside the duplicated desktop texture. Calling `GetFramePointerShape()` and compositing `COLOR`, `MASKED_COLOR`, and `MONOCHROME` cursor shapes onto a tiny clipped sub-rect (`UpdateSubresource` on ≤ 64×64 px, `< 0.05 ms`) renders the live cursor with zero full-frame copy overhead.
  3. **Dark-Screen 1–2 s Flashing (IDR Pumping) Root Cause & Fix:** Under 1-frame CBR (`vbvBufferSize = bitrate / fps`, `gop = 120` = 2.0 s, `lowDelayKeyFrameScale = 1`), NVENC drove P-frame QP down to `~0–4` on mostly black screens and then snapped QP up to `~30+` every 2 seconds on the forced IDR, causing a visible brightness/dither flash. Switching to bounded-QP VBR (`NV_ENC_PARAMS_RC_VBR`, `minQP=12`, `maxQP=34–36`, `2-frame VBV`, `lowDelayKeyFrameScale=2`, `averageBitRate = bitrate`) plus explicit sRGB (`0–255`) → BT.709 limited (`16–235`) VideoProcessor & H.264 VUI signaling eliminated the flashing with `< 0.2 ms` latency impact while keeping desktop text crisp.
  4. **Fullscreen Sim Auto-Recovery (`DXGI_ERROR_ACCESS_LOST`):** Automatically re-acquires `IDXGIOutputDuplication` and rebuilds the `ID3D11VideoProcessor` when a fullscreen FPV sim changes display mode, Alt+Tabs, or triggers UAC.
  5. **Driverless USB Bulk (`usb-adb`) vs RNDIS (`rndis-tcp`) Latency Delta (PROVEN):** `adb forward tcp:5572 tcp:5572` works with zero static IP and zero Administrator privileges, but adds **`~10 ms`** over `rndis-tcp` due to the two extra userspace proxy hops (`adb.exe` on Windows ↔ `adbd` on N3). Both modes are preserved: `rndis-tcp` as default for `25–30 ms`, `usb-adb` for zero-config plug-and-play.
  6. **Native On-Goggles Hardware `gfx0` OSD (`n3_video0_rx --hud`, PROVEN):** Opening a dedicated `osd_disp_inst` on VOP 0 acquires `plane 5` (`gfx0`, `PIXFMT_ARGB8_I32 = 20015`, `order = 2`, per-pixel alpha) above `VIDEO0`. **Stride rule (PROVEN):** ARGB8888 rows **must** be 256-byte aligned (`OSD_W = 384`, `stride = 1536 = 6 × 256`; `OSD_W = 336` / `1344 B` shears diagonally). A lightweight local thread reads `/sys/devices/platform/soc/f8100000.apb/f8046000.omc/temp0..4` and `dji_charger`'s `cur_vol`/`capacity` lines from `/blackbox/system/system.log` every 3 s and hardware-blends `N3 BAT ...% ...V  SOC ...C` in the bottom-right corner (`+1512+1018`) — invisible on the PC monitor, works in exclusive-fullscreen sims, `0 ms` video latency overhead.
  7. **Windows 11 GUI Resize Performance (PROVEN):** CustomTkinter's per-widget `tk.Canvas` hierarchy + Win32 DWM synchronous child-HWND reflow (`115 HWNDs`) caused `73.3 ms/resize` (`13.6 FPS` jitter). Switching to native dark Win32 `tk`/`ttk` widgets (with DWM dark titlebar `DwmSetWindowAttribute`) + debounced resize reflow dropped resize time to **`12.1 ms/resize` (`83 FPS`, 6× faster)** and removed the `customtkinter` dependency completely.
  8. **Windows `MI_04` USB Driver Discovery (PROVEN):** N3's `MI_04` (`VID_2CA3&PID_0020&MI_04`, `Class_ff&SubClass_43&Prot_01`) has no MS OS `WINUSB` descriptor, so stock goggles on a fresh Windows PC need `WinUSB` on `MI_04` once (automated via our `USB Driver (MI_04)` checker + bundled official Zadig 2.9). Once **Persistent Root** is installed on the goggles, **no Zadig is needed on any other PC** because Windows binds inbox ADB + RNDIS automatically.

---

## 4. Future Direction (Phase 2)

The PC-to-goggles streaming path is now at its **25–30 ms** 60 Hz floor with zero `/vendor` writes. Remaining Phase-2 exploration targets are documented in dedicated guides:
- **Analog FPV Input on N3:** [ANALOG_RESEARCH.md](file:///C:/Development/OpenN3Display/docs/ANALOG_RESEARCH.md)
- **Head-Tracking (9-DOF M7 IMU → PC OpenTrack UDP) & Hardware Census:** [HARDWARE_AND_HEADTRACKING.md](file:///C:/Development/OpenN3Display/docs/HARDWARE_AND_HEADTRACKING.md)
- **On-Goggles Live OSD Plane:** Rendering PC FPS / bitrate / battery % onto a secondary DUSS display plane above `VIDEO0`.
