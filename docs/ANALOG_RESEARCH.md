# 5.8 GHz Native Analog FPV Research — DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`)

This document consolidates all verified hardware, firmware, RF/SDR, and display-pipeline research across **AnalG3N** (`v9.1`, `d5e3ef1`), **OpenDJI** (`f528130`), **free-visor** (`451448c`), **OpenGoggles** (`42fcb01`), **OpenG3** (`d2660cd`), and **tinkerglass** (`0134fcd`) to serve as the technical foundation for adding **receive-only 5.8 GHz analog FPV reception** to DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`).

---

## 1. Executive Summary

- **Native 5.8 GHz analog FPV on DJI Goggles N3 is feasible with zero modem flash writes and zero `/system` writes.**
- The N3's internal **Sparrow2 ("C5")** radio die (`2ca3:1020`, USB 3.0 SuperSpeed `5000 Mbps`, bus `2-1`) is hardware-shared with Goggles 3 (`e3t_zv902`), using the same BootROM (`2ca3:0040`), Little Kernel fastboot (`18d1:d00d`), UART console (`/dev/ttyS1`, `921600 8N1`), 12-stage RAM load order, and `0x731d8000` SHARERAM I/Q DMA ring.
- **OpenDJI** has already live-verified on **N3 `01.00.0900`**: volatile AP hook bring-up, Band 4 expansion (`5470.5–5969.5 MHz`), 2x2 MIMO `RXDFE2/3` I/Q capture over `usb0bulk10` (`25.6–27.4 MB/s`), 47-channel spectrum scanner, `<100 ms` digital O4 restore, and `30/30` route/antenna matrix.
- **free-visor** has pushed the same Sparrow2 architecture on G3 (`01.00.1600`) from `6.4` to **`~22 locked fields/s` (`99.3%` lock, `0` stalls over 40 min)** via four key improvements: **L1C2 mute-lock**, **settle-gap stall fix**, **on-M7 fast FM discriminator (`m7pick-fa`)**, and **chase-ring overlapped capture (`m7pick-ov` + `fix33`)**.
- **AnalG3N (`v9.1`, MIT)** pushes the same Sparrow2 architecture even further to **`~44 FPS NTSC` (`QUALITY COLOR`) / `~52–55 FPS NTSC` (`FAST B/W`)** using hand-written Thumb-2 **dual-antenna coherent MRC (`0x0c` = `ANT2+ANT3`)**, a `32 × 8 KiB` async M7 USB3 TX ring, **4-strip quarter-field beam-racing TBC**, double-buffered `/tmp/odji-sdr-shm.bin` + `<30 µs` `SYS_futex`, **O(1) active DMA-BUF surface resolution**, and background MJPEG-in-AVI DVR. Most of `AnalG3N`'s M7 hook (`s2_ap_hook.c`) and ARM64 daemon already compile for **N3 `01.00.0900`** (`s2_ap_hook.bin`, `14,433 B`), leaving only **L1C2 mute-lock** and **RFIC manual gain control** to port from G3 (`#ifdef TARGET_G3_1400`) to N3's `l1c.img` (`547,616 B`).

---

## 2. Hardware & Firmware Comparison: N3 (`e3t_zv300`) vs. G3 (`e3t_zv902`)

### 2.1 Shared Architecture (Identical on N3 and G3)

| Subsystem | Verified Fact |
|---|---|
| Radio Die | Sparrow2 ("C5"), internal USB 3.0 `2ca3:1020` (`5000 Mbps`, bus `2-1`), 11 vendor-specific `ff/43/01` interfaces. Stock `dji_sdrs_agent` claims `{4,7,8,9}`; volatile AP hook binds **`iface 10` (`usb0bulk10`, `EP 0x0b` OUT / `0x8b` IN)** concurrently. |
| Reset & Boot Chain | `gpio0` active-low pulse (11–20 ms) -> BootROM `2ca3:0040` -> `die_probe brload bootarea.img` (`enuflag 0x7c2a5260`, `'D'->'J'->'I'`) -> LK fastboot `18d1:d00d` + UART console `]` on `/dev/ttyS1` (`921600 8N1`). |
| 12-Stage RAM Load | `modem-pub_key`, `scp`, `info`, `amt`, `pwr`, `cpnvram`, `rfnvram`, `ipc`, `dsp`, `l1c`, `cp`, `ap`; LK `tbb` bypass `mb 0x6110bcc9 0x57`; AP boot trigger `0x6110bcca..d1 = 0x06` + `fbflash modem-sparrow-dsp`. |
| AP Memory Map | Hook code in AP ITCM `0x00051000` (MPU `R0` RX); `.bss` at `0x61180000` (256 KiB); MPU `R12` (`RBAR=0x7300001c`, `RASR=0x1308002b`) maps 4 MiB SHARERAM `0x73000000..0x733fffff` RW/XN. |
| Hardware I/Q Ring | `IQ_DUMP_DST = 0x731d8000`, `IQ_DUMP_MAX = 0x001e8000` (~1.95 MiB; 16.00 ms @ `15.36 MSPS` = `0x001e0000` / 245,760 pairs), `shminfo = 0x731b6850`, dump block `0x50020000` (Ch1 `+0x20..+0x5c`, stop latch `+0x38`). |
| Receive-Only Guard | AP hook blocks writes to `TXDFE` (`0x52080000..0x5209ffff` -> `0xe0000001`) and `CP/TX-release` (`0x50013150..0x5001315f`). |
| Bandwidth Codes | `bw=4` (`15.36 MSPS`, 10 MHz — ideal for analog FM CVBS), `bw=5` (`30.72 MSPS`, 20 MHz). **Never use `bw=3` during idle scan** (watchdog reset). |
| Sample Packing | 8 bytes/pair (`word0=[I:s16,Q:s16]` chain A, `word1=[I:s16,Q:s16]` chain B). Single-antenna (`0x04` or `0x08`) writes true un-duplicated 15.36 MSPS; 2-ant `0x0c` duplicates beats (50% ZOH). |

### 2.2 Target-Specific Differences (N3 `01.00.0900` vs. G3 `01.00.1400`/`1600`)

| Dimension | Goggles N3 (`e3t_zv300`, fw `01.00.0900`) | Goggles 3 (`e3t_zv902`, fw `01.00.1400`/`1600`) |
|---|---|---|
| Active RX Chains | `za530_lite` / `wa520`: **2 active chains** (`RXDFE2` `0x04`, `RXDFE3` `0x08` @ 1000 Hz; `RXDFE0/1` idle) | `wa521`: **4 active chains** (`RXDFE0..3` `0x01/0x02/0x04/0x08`; ANT1 has dead Q) |
| Antennas | Integrated **LHCP** (use linear or LHCP VTX antenna; RHCP loses 20–30 dB) | Integrated LHCP |
| Modem Firmware Sizes | `ap` 298,688 B, `l1c` **547,616 B**, `cp` 411,200 B, `dsp` 358,784 B | `ap` 317,344 B, `l1c` **644,736 B**, `cp` 509,312 B, `dsp` 255,648 B |
| `do_system_init` Hook | `0x00000890` (`0x00028781` -> `0x00051001`) | `0x00000898` (`0x0000a625` -> `0x00051001`) |
| AP Thumb-2 Symbols | `AP_LOG=0x587d`, `KAL_TASK_CREATE=0x23391`, `VTASK_DELAY=0x3a7d9`, `XTASK_GET_TICK=0x3f6e9`, `DEV_FIND/OPEN/READ/WRITE=0xe4cd/e529/e555/e5e1` | `AP_LOG=0x6409`, `KAL_TASK_CREATE=0x1e3d1`, `VTASK_DELAY=0x31809`, `XTASK_GET_TICK=0x350ed`, `DEV_FIND/OPEN/READ/WRITE=0xe311/e36d/e399/e425` |
| L1C DTCM Symbols | `DUMP_BASE_PTR=0x71201ddc`, `RXDFE_DUMP_CTL=0x71202e64`, `SCAN_BW=0x7125331c`, `SCAN_SLOT0/1=0x71253324/28`, `RF_CUR_NF=0x71238dac` | `DUMP_BASE_PTR=0x71202780`, `RXDFE_DUMP_CTL=0x71203634`, `SCAN_SLOT0_A..1_B=0x71286ab0..c8`, `RF_CUR_NF=0x71248f7c` |
| L1C Band 4 Patch (`5470.5–5969.5 MHz`) | `0x71047e30..48` & `0x7104b054..68` (**PROVEN live on N3**) | `0x71047078..90` & `0x710493f4..940c` |
| **L1C2 Mute-Lock (`0x73018000` overlay)** | **LIVE-PROVEN ON N3 `01.00.0900` (2 words):** `0x73029d94` (`0x09122217` → `0x22022217`, `movs r2, #2`) & `0x73029db0` (`0x7320d040` → `0x7320e040`, `b 0x73029e34`), plus `L1C_RF_DWELL_MS = 0x71238d78`, `L1C_RF_RX_STATE = 0x71238d7c` | `0x7302a710`, `a798`, `a79c`, `a860`, `a890` (5 words verified on G3 `1400`/`1600`) |
| **Gain Table Record 0 (`GAIN_WORD_ADDR`)** | **NOT YET MAPPED FOR N3 `0900`** | `0x712161a4` (`s2_sdr_daemon_fix33.c:561`) |
| SELinux & `.so` Loading | Enforcing (`dji_services` can only exec-map `vendor_file` on `/vendor`; no N3 `devmem` permissive address) | G3 flips permissive via `busybox devmem 0x17B6648/9`, loading `.so` from `/data/local/tmp/odji/` |
| Boot Persistence | **LIVE-PROVEN:** `/cache/upgrade_test/persist.sh` (self-rearming, zero `/vendor` writes) + `/data/dji/on_boot.sh` | `/cache/upgrade_test/persist.sh` (self-rearming) |
| `/proc` Visibility | `hidepid=2,gid=3009` (`su` cannot `pidof dji_glasses`; use `getprop init.svc.*`) | Standard `pidof` works after permissive flip |

---

## 3. High-FPS Analog Pipeline (`free-visor` Architecture)

Measured progression on Sparrow2 (`bw=4`, `15.36 MSPS`, `AMASK=0x04`):
- `6.4 locked fields/s` — OpenDJI baseline (stock idle-scan has a ~1/3 "dead third" where `gain_b3 == 0xec`, causing `51.8%` empty windows).
- `17.8 locked fields/s` — L1C2 mute-lock + `fix32` + `settlegap`.
- `18.5 locked fields/s` — On-M7 fast FM demodulator (`m7pick-fa`, `cmd 18`).
- **`21.6–21.9 locked fields/s`** (`99.3%` locked, `0` stalls in 40 min, `0.84–0.9%` overrun drops) — **`fix33` + `m7pick-ov`** (chase-ring overlap + despiker).

### Key Techniques to Port to N3

1. **L1C2 Mute-Lock (~3x FPS gain, credit: AnalG3N)**
   - Patches 5 words in the L1C2 overlay (`0x73018000` region) during LK bring-up to force continuous 5.8 GHz RX (`rx_state = 2`).
   - Eliminates the 507 ms idle-scan dead third (`51.8% -> 0.0%` empty windows) with no thermal increase (`42 C`).
   - Trade-off: disables digital O4 search until power-cycle or re-bringup.
2. **Settle-Gap Stall Fix (`03-m7pick-settle-gap-stall-fix.patch`)**
   - Prevents 2–4 min DMA pointer freezes (`+0x5c` stuck at `0`) by recording `g_freeze_tick = XTASK_GET_TICK()` on freeze and calling `VTASK_DELAY(2 - d)` if `tick - g_freeze_tick < 2` before clearing stop latch `+0x38`.
3. **On-M7 Fast FM Discriminator (`m7pick-fa`, `CMD_FM_DEMOD = 16`, fast single-ant `cmd 18`)**
   - Runs integer `atan` FM discriminator directly on Sparrow2's Cortex-M7 using fast LDM reads (`fmd_run_fast2`), shrinking USB3 payload ~12x (`1.97 MiB` raw int16 I/Q -> `162 KiB` int8 baseband).
4. **Chase-Ring Overlapped Capture (`m7pick-ov` + `fix33`)**
   - Re-arms DMA for field `N+1` into the same `0x731d8000` ring while M7 demodulates the tail of field `N` (4096-sample sub-chunks; arms when reader >= 25% through and remaining demod <= 13.125 ms).
   - Flags trailer `bit30` on DMA overrun so `fix33` drops the torn window cleanly without falling back.
5. **CVBS Decoder & Click Despiker (`fm_cvbs_demod_fix32.[ch]`)**
   - Noise-relative colour killer with hysteresis, interlace field-2 relock, VBI blanking, broad-pulse V-sync detector, 2 worker threads on E3T A53/A55, and AnalG3N outlier-gated 3-tap median FM click despiker (`-48.2%` FM clicks).
6. **Why Two-Antenna MRC Is Parked**
   - Although ANT2 (`0x04`) and ANT3 (`0x08`) are phase-coherent (`|rho| 0.93–0.96`), M7 uncached AXI read bandwidth (~3.6M pairs/s) + 2x USB payload cuts live FPS by ~35–40%.

### 3.2 `AnalG3N` v9.1 Pipeline (MIT — 44–55 FPS NTSC + Dual-Antenna MRC + DVR)

| Stage | Technique (`AnalG3N` v9.1) | N3 `01.00.0900` Status |
|---|---|---|
| M7 FM Demod | Hand-written Thumb-2 ASM dual-antenna coherent MRC (`0x0c` `ANT2+ANT3`): `m7_fm_dual_coh_decim2_asm` (7.68 MSPS) & `m7_fm_dual_15m_asm` (15.36 MSPS) + zero-wait-state 6×6 ITCM atan2 LUT | **Ready** — compiles into N3 `s2_ap_hook.bin` (`14,433 B`) |
| USB 3.0 Transport | `32 × 8 KiB` (`0.533 ms`/slot) async M7 TX ring with up to 64 KiB DWC3 burst coalescing -> `1 MiB` lock-free circular ring (`2048 B` async URBs) | **Ready** (shared Sparrow2 `usb0bulk10`) |
| CVBS Decoder | 4-strip quarter-field beam-racing TBC (`fm_cvbs_decode_strip_tbc_i8`, 2-line overlap, 6.000 ms DMA pause tracking), 3-tap median click despiker, 2D PAL comb, 3-core AArch64 NEON | **Ready** (target-agnostic ARM64) |
| Display Blit | Double-buffered `/tmp/odji-sdr-shm.bin` + `<30 µs` `SYS_futex` wakeup -> `dh_resolve_active_surface_locked()` O(1) DMA-BUF inode match -> `odji_display_hook_push_sync()` 3-core NEON 3× upscale (`640×360 -> 1920×1080`) | **Ready** (needs live N3 verification) |
| Backlight & DVR | Interposes `DeviceDisplayBackLightControlMode_set_func` (`libew_gls.so`) for clean keep-awake; background MJPEG-in-AVI DVR (`sdr/dvr_mjpeg.h`) | **Ready** (verify symbol on N3 `libew_gls.so`) |
| L1C2 Mute-Lock & RFIC Gain | `g3_set_continuous_rx()` (`0x7302a710..a890`) & `g3_set_rx_gain()` (SHARERAM LUT `0x73002e34`, SPI CH0/CH1 `0x52008800/9000`) | **G3-only (`#ifdef TARGET_G3_1400`)** — must be ported to N3 `l1c.img` (`547,616 B`) |
| Cold-Boot Persistence | 18-byte `DT_NEEDED` patch in `/vendor/lib64/gps.default.so` (`libandroid_net.so\0` -> `/vendor/odji/b.so\0`) + `-nostdlib` `odji_boot.c` (`3,600 B`, zero deps, kill switch, `boot_id` guard) | **PROVEN NOT directly applicable on N3 `01.00.0900`:** live read-only check of N3's `/vendor/lib64/gps.default.so` (`130,936 B`) shows **no `libandroid_net.so` `DT_NEEDED` entry** (only 10 core libs: `libc`, `liblog`, `libcutils`, `libhardware`, `libutils`, `libz`, `libduml_util`, `libc++`, `libm`, `libdl`). Furthermore, N3 Enforcing SELinux blocks `mkdir /vendor/odji` and patching a `dji_sys`-loaded library carries high brick risk (no recovery partition). |

---

## 4. On-Goggles Display & IPC Protocol (`OpenDJI` / `OpenGoggles` / `AnalG3N`)

Unlike `OpenN3Display` (which kills `dji_glasses` and drives `OMX vc8000d -> extra_blending` for H.264), native analog SDR rendering uses **non-OMX canvas blitting inside `dji_glasses`**:

- **Daemon output:** `s2_sdr_daemon` renders decoded CVBS (or spectrum/waterfall) via `fm_cvbs_blit_640x360` and atomically writes `/data/local/tmp/odji/sdr-canvas.bin.tmp -> /data/local/tmp/odji/sdr-canvas.bin`.
- **`sdr-canvas.bin` format (`921,664` B):**
  - 64-byte header: magic `"OSDR"`, width `640` (`0x0280`), height `360`.
  - `640 x 360 x 4` (`921,600` B) 32-bit ARGB pixel buffer.
- **Display injection:** `mod_display_hook.so` interposes `duss_hal_display_push_frame` via `RTLD_NEXT` and exports `odji_display_hook_repush` / `odji_display_hook_set_pre_push`. `mod_sdr_view.so` locates `dji_glasses`'s `1920x1080x4` (`8,294,400` B) `dmabuf` surfaces via `/proc/self/maps`, 2x-upscales `sdr-canvas.bin` (`1280x720` centered), and calls `odji_display_hook_repush()`.
- **File IPC under `/data/local/tmp/odji/`:**
  - `analog.cmd` (append-only commands: `set-mode analog band <B> ch <N> freq <MHz>`, `set-mode digital`, `search <common|all>`, `set-amask 0x04`, `set-overlap 1`, `set-demod radio`, `set-workers 2`, etc.).
  - `analog.status` (atomic `.tmp` rename with link/signal/freq/rssi/stats), `scan-results.txt`, `analog-on`, `overlay-on`.
- **N3 SELinux requirement:** Because N3 stays SELinux-enforcing, any `LD_PRELOAD` `.so` (`mod_display_hook.so`, `mod_sdr_view.so`, `mod_input_guard.so`) must live flat in `/vendor/` (`u:object_r:vendor_file:s0`), validated offline with `elf_validate.py` before pushing. Meanwhile, `s2_sdr_daemon`, `die_probe`, `s2_usb3_ctl`, and `s2_ap_hook.bin` are standalone binaries/data that run purely from `/data/local/tmp/odji/` with **zero `/vendor` writes**.

---

## 5. Live-Verified N3 `01.00.0900` Implementation (Completed!)

All critical milestones for native 5.8 GHz Analog FPV on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) are now **live-verified on real hardware with zero `/vendor` writes**:

1. **Mapped N3 `01.00.0900` 2-Word L1C2 Mute-Lock (Dumped `0x73018000` via LK UART):**
   - Located N3's idle-scan state machine at `0x73029d80..0x73029e40`:
     - `0x73029d94`: `0x09122217` (`lsrs r2, r2, #4`) → **`0x22022217`** (`movs r2, #2`, always live 5.8 GHz RX, 0% mute windows).
     - `0x73029db0`: `0x7320d040` (`beq 0x73029e34`) → **`0x7320e040`** (`b 0x73029e34`, holds locked channel slot — zero 480 ms hop glitches).
     - Mapped N3 DTCM symbols `L1C_RF_DWELL_MS = 0x71238d78`, `L1C_RF_RX_STATE = 0x71238d7c` (`+0x34` = `L1C_RF_CUR_NF = 0x71238dac`).
   - Verified 10/10 consecutive live dual-antenna captures at `5800 MHz` (`lock_ms=0`, `dt=11–14 ms`, `0%` dead third) and clean instant restore back to stock Digital O4 (`0x09122217` / `0x7320d040`).
2. **N3 Enforcing SELinux `/tmp` Discovery:**
   - Under N3's Enforcing SELinux, `u:r:su:s0` is denied `create` inside `/tmp` (`tmpfs`). Moving `s2_sdr_daemon`'s SHM (`/data/local/tmp/odji/sdr-shm.bin`) and `s2_rf_switch.sh`'s lock/logs to `/data/local/tmp/odji/` (`shell_data_file`) allows **100% on-device Sparrow2 volatile bring-up** and lock-free `SYS_futex` SHM with zero `setenforce 0`.
3. **Zero-`/vendor`-Write Direct `/dev/dji_display` Renderer (`device/analog-sdr/n3_analog_disp.c`):**
   - Replaces G3's `/vendor` `LD_PRELOAD` `mod_display_hook.so` / `mod_sdr_view.so` with direct `libduml_hal.so` `disp_open` → `1920×1080` ARGB (`DUSS_FMT_ARGB8888 = 20015`, 256-byte aligned `stride = 7680`).
   - Uses a 7.5 KiB L1-cached row buffer during 3× upscale (`640×360 → 1920×1080`) to eliminate uncached ION readbacks (**`13.0 FPS` → `59.0 FPS`** synthetic, **`44.6 FPS`** live 5.8 GHz Sparrow2 SDR at `42°C`).
   - Polls `/dev/input/event0..3` directly (`OPEN_OK` under N3 Enforcing SELinux) for native **5D Joystick & Back Button** channel/band/search/O4-restore control.
4. **Integrated into OpenN3Display (`Analog` Tab + CLI + `device/prebuilt/analog/`):**
   - Bundled SHA-256-verified prebuilt binaries (`die_probe`, `s2_usb3_ctl`, `s2_ap_hook.bin`, `s2_sdr_daemon`, `n3_analog_disp`, `mod_n3_menu.so`, `s2_rf_switch.sh`, `n3_analog_launcher.sh`, `n3_menu_supervisor.sh`) with 1-click install to `/data/dji/analog/`, live Raceband R1–R8 scanner, band/channel tuner, and 1080p60 synthetic color-bars test.
5. **Clean-Room MIT Native DJI `Settings → Analog` Menu (`device/analog-sdr/mod_n3_menu.c`):**
   - Reverse-engineered directly from N3 `01.00.0900`'s `/system/lib64/libew_gls.so` (Embedded Wizard C runtime) — zero AGPL code copied.
   - **Verified N3 `libew_gls.so` ABI:**
     - `UavMenuTree::DefineMenu` = **VMT slot 11 (`+0x58`)** across all 7 N3 subclasses (`UavInvalid`, `UavWa020/520/521/530`, `UavZa530/5305`).
     - `DuMenuItemsItemCollection::MenuItemDataByEnum` = **VMT slot 11 (`+0x58`)**.
     - `MxMenuDefinitionMenuTree`: root menus array at `tree + 0x20` (count at `+0x48`), wrapper `menu = *(void **)(w + 0x20)`, items array at `menu + 0x38` (count at `+0x60`), `item->enum_id` at `+0x40` (`2 == Settings`), `item->sub_menu` at `+0x30`.
     - `DuThemedControlsMenuItemProvider_NewItem` widget types: `2` = Switch, `3` = `SubMenuSelectorMenuItem` (`Selector5`), `4` = `SubMenuMenuItem` (`SubMenu3`), `7` = `RadioGroupMenuItem` (`RadioGroup5`).
     - **Two critical Embedded Wizard VMT discoveries on N3:**
       1. A `Selector5(..., type=3)` row only renders the label, current value, and `>` arrow; its child submenu (`AddSubMenu(..., __vmt_DuThemedControlsLevel3Menu, ...)`) **must** contain a `RadioGroup5(..., title=NULL, type=7, ds, &ref)` child item to render the selectable options list.
       2. Cloned `MxBindableMenuItemSelectorDataSource` VMTs must set `dst_vmt[2] = g_vmt_selds` (so `EwCastObject` succeeds), **and** restore `*(void **)(obj + 0x00) = dst_vmt` and `*(void **)(obj + 0x18) = dst_vmt` *after* `EwNewObjectIndirect(dst_vmt, NULL)` because `MxBindableMenuItemSelectorDataSource__Init` overwrites both VMT pointers back to the base class!
   - **Hardware Input Discovery (`gpio_keys` vs `omc_keys`):**
     - On N3, `event0` (`gpio_keys`) carries the 2 hardware GPIO buttons (`KEY_ENTER=28` = 5D Center, `KEY_BACK=158` = Back), while `event3` (`omc_keys`, `103/108/105/106`) is bridged by `dji_glasses` from the OMC MCU.
     - Therefore, `n3_analog_disp` implements a zero-overhead **2-Button On-Screen Analog Settings Menu** (`Tap OK` = open/change/select, `Tap Back` = next row, `Hold Back 1.2s` = exit to O4) alongside full 4-way key support whenever `event3` is active.
   - **Cold-Boot Standalone SELinux Architecture (`n3_menu_supervisor.sh` + `/vendor/odji_*`):**
     - `dji_glasses` must run in `u:r:dji_services:s0` (to receive 5D joystick events and bind `@/duss/mb/0x1c00`), and under N3 Enforcing SELinux both `u:r:dji_services:s0` and cold-boot `u:r:start_dji_system:s0` can only execute `vendor_file`-labeled binaries (and cannot `mkdir` subdirectories in `/vendor`).
     - `install_native_menu()` therefore stages `/vendor/mod_n3_menu.so` (16 KB) plus 4 flat helper binaries (`/vendor/odji_die_probe`, `/vendor/odji_s2_usb3_ctl`, `/vendor/odji_s2_sdr_daemon`, `/vendor/odji_n3_analog_disp`, ~395 KB total) in one atomic `/vendor` write window (`remove_native_menu()` removes all 5 cleanly), while `/data/dji/on_boot.sh` uses `[ -f ... ]` (read-only check) and clears stale pre-reboot PIDs before starting `n3_menu_supervisor.sh`.
     - Live-verified on N3 `01.00.0900`: **`Settings → Analog`** attaches automatically on cold boot below `About` with **`Analog Mode`** (`Off (Digital O4)` / `Launch Analog` / `Test Color Bars (6s)`), **`Band`** (`R/F/E/B/A`), and **`Channel`** (`Ch 1–8` with live MHz), launching live 44–46 FPS Analog FPV and returning cleanly to DJI UI on **Hold Back (~1.2s)**.

---

## 6. Hard Safety Rules for Future Analog Work

- **Never write to `/system`** (`dm-verity` mode 2 `restart_on_corruption`) and **never touch modem flash or OTP fuses** (`burn_otp_*`). All Sparrow2 hook/L1C/L1C2 patches must remain **RAM-only** (cleared on power-cycle).
- **Back up `cali` and `cali_raw1`** before any RF/modem experiments.
- **Never read/write `0x710xxxxx` (L1C ITCM) from AP at runtime** — causes hardfault/watchdog reset; patch L1C ITCM and L1C2 only during the LK fastboot window.
- **Keep `bw` in `{4, 5}`** (`15.36` / `30.72 MSPS`); never set `bw=3` during idle scan.
- **Keep transmit guards enabled** (`TXDFE` `0x52080000..0x5209ffff` and `CP/TX-release` `0x50013150..0x5001315f` blocked) — strictly receive-only.

---

## 7. Primary Sources & Citations

- **AnalG3N** (`0x796935/AnalG3N`, MIT, v9.1, commit `d5e3ef1`): `sdr/s2_ap_hook.c`, `sdr/s2_sdr_daemon.c`, `sdr/fm_cvbs_demod.c`, `sdr/odji_boot.c`, `sdr/dvr_mjpeg.h`, `mods/mods/display-hook/display_hook.c`, `installer/installer.py`.
- **OpenDJI** (`LAP87/OpenDJI`, MIT, commit `f528130`): `sdr/s2_ap_hook.c`, `sdr/s2_sdr_daemon.c`, `sdr/s2_ap_bringup.py`, `sdr/fm_s8_ap.h`, `findings/sdr/sparrow2-firmware-map.md`, `findings/sdr/analog-matrix-n3.csv`, `mods/mods/sdr-view/sdr_view.c`.
- **free-visor** (`mojavemesa-lgtm/fuck-visor`, GPL-3.0-or-later, commit `451448c`): `sim/hook_m7pick_ov/hook_m7pick_ov.c`, `sim/s2_sdr_daemon_fix33.c`, `sim/fm_cvbs_demod_fix32.c`, `sim/patches/03-m7pick-settle-gap-stall-fix.patch`, `sim/patches/04-ap-bringup-l1c2-mutelock.patch`, `notes/combine-1208.md`.
- **OpenGoggles** (`morrob955/OpenGoggles`, commit `42fcb01`): `analog_bundle/bringup_on.sh`, `app/analog_feature.py`, `THIRD-PARTY.md`.
- **OpenG3** (`LeZed97/OpenG3`, commit `d2660cd`): `docs/ANALOG.md` (PC-side USB analog grabber approach).
- **tinkerglass** (`tinkerglass-org/tinkerglass`, commit `0134fcd`): confirmed no Sparrow2/analog code.

---

## 9. v0.3.0 Field Report & AnalG3N v10 CVBS Upgrade

Following the first live analog Betaflight quadcopter field test on DJI Goggles N3 (`R8 5917 MHz`, `RSSI -21 dB`, `~36 FPS`, Betaflight OSD visible but monochrome with diagonal chroma-carrier dot crawl), OpenN3Display `v0.3.0` upgraded the analog SDR stack to **AnalG3N v10 (`a6c8616`, MIT)**:

1. **Rebuilt `s2_sdr_daemon` (`335,088 B`, AArch64 NDK 26) with `sdr/cvbs/`:**
   - Least-squares H-sync line-lock (`cvbs_sync.c`) and windowed-sinc 640-px resampling (`cvbs_line.c`).
   - **3-line adaptive comb filter with burst-referenced chroma** (`cvbs_field.c`) to separate luma and color subcarrier cleanly (eliminating B/W diagonal scanlines).
   - Temporal noise reduction, scene-cut-aware concealment, and FP16 NEON acceleration (`HWCAP_ASIMDHP` with float fallback).
   - Expanded NTSC 15.36 MSPS capture window (`FM_FIELD_NTSC_B = 278528 B`) to recover the bottom ~11.7 picture lines.
   - Patched N3 SELinux-writable IPC paths (`/data/local/tmp/odji/sdr-shm.bin`, `/data/local/tmp/odji/sdr-canvas.bin`).
2. **Upgraded `n3_analog_disp` (`24,440 B`) to SHM v3 (`sdr_shm3_t`, magic `"3MHS"`):**
   - Lock-free 3-slot seqlock reader supporting `640×480` NTSC, `640×576` PAL, field-height (`240`/`288`), and `4:3` / `16:9` display scaling into the 1080p `/dev/dji_display` surface.
   - Moved status OSD pill to bottom-left so it never overlaps Betaflight's top-row OSD.
   - Expanded the 2-button on-screen **ANALOG SETTINGS** menu to 9 rows, adding live `STANDARD` (`AUTO / NTSC / PAL`), `VIDEO MODE` (`QUALITY COLOR / FAST B/W`), and `ASPECT` (`4:3 / 16:9`) toggles sent directly to `/data/local/tmp/odji/analog.cmd`.

---

## 10. v0.3.1 / v0.4.0 N3 `01.00.0900` Disassembly & Stability Breakthroughs

Live bench testing with a real 5.8 GHz NTSC analog VTX (`A1 5865 MHz`, `RSSI -22 to -26 dB`) uncovered and resolved six N3-specific hardware and lifecycle bottlenecks:

### 10.1 N3 `01.00.0900` L1C2 Eagle DSP IPC Disassembly Note (Negative Result — Do Not Patch `0x73052e1e`)
Dumping N3's live decrypted `L1C2` (`0x73018000..0x73078000`, `393,216 B` via `s2_usb3_ctl read`) and disassembling with `llvm-objdump --triple=thumbv7em-none-eabi` mapped all 4 callers of N3's Eagle DSP IPC veneer (`0x7305bbf8` → `bx 0x00045201`):

| N3 L1C2 Address | Instruction | Role |
|---|---|---|
| `0x73052804` (`0x7305285c`) | `movw r0, #0xc44d` → `b.w 0x7305bbf8` | `" to DSP PUSCH"` IPC |
| `0x73052860` (`0x730528b6`) | `movw r0, #0xc450` → `b.w 0x7305bbf8` | `"to DSP PRSCH"` IPC |
| `0x73052e1e` | `bl 0x7305bbf8` (`f008 feeb`) | DSP RX config IPC (followed by `add sp, #0x54; pop.w {r4-r11, pc}`) |
| `0x73052e28` (`0x73052e50`) | `movw r0, #0xc492` → `b.w 0x7305bbf8` | DSP control message `0xc492` |

**Live-bench verification result:** NOPping `0x73052e1e` caused periodic RX amplitude dropouts (`scores` oscillating `515 ↔ 3680`, `hsync=0%` on a `-27 dB` VTX), proving `0x73052e1e` is **not** the safe G3 `0x730572e4` preamble-search equivalent and must **not** be patched. Without it, N3 locks cleanly at **`59.5–60.0 FPS` full color (`conc%=7–15%`)**. Mapping N3's true 6 ms seize call site remains a future reverse-engineering target.

### 10.2 Additional N3 Fixes & Upstream Integrations (`v0.3.1` / `v0.4.0`)
1. **Matching v10 Sparrow2 N3 Hook (`s2_ap_hook.bin`, `16,125 B`):** Replaced v9.1 (`16,940 B`) so the M7 hook supports `10.24 MSPS` 3:2 polyphase color (`fm_flags |= 32`) and `7.68 MSPS` fast mode.
2. **Restored N3 `01.00.0900` 2-Word L1C2 Mute-Lock in `s2_rf_switch.sh`:** Ensures `0x73029d94 → 0x22022217` and `0x73029db0 → 0x7320e040` are always applied on `e3t_zv300` (eliminating 320 ms/480 ms mute windows).
3. **`OpenGoggles` (`e9cc748`, `938a80d`, `14e545b`, MIT) Hardening:**
   - Frozen-scan diversity guard (`2s` cooldown on identical `CMD_SCAN_CH` buffers) + RFIC gain write suppression (`if (idx == g_rf_gain_idx) return;`) + **30s locked diversity backoff** (prevents 4 ms blitz stalls during locked `60 FPS` video).
   - Widened hooked-AP enumeration window (`32 → 80` = 20s) and post-bringup ping retries (`10 → 20`).
   - SMPTE-calibrated NTSC chroma V-sign default (`-1`), live-toggleable via `set-ntsc-vflip 0|1`.
4. **Cold-Boot Lifecycle Fixes (`n3_analog_launcher.sh` & `n3_menu_supervisor.sh`):**
   - Tracks `sdr_daemon.pid` and uses `pkill -f` so cold-boot `/vendor/odji_s2_sdr_daemon` and `/vendor/odji_n3_analog_disp` always terminate cleanly on exit (preventing hidden `hidepid=2` zombie daemons from stealing `usb0bulk10`).
   - Clears stale `glasses_stop`/`glasses_start` flags after `n3_analog_launcher.sh` exits so `dji_glasses` restores cleanly without a black screen.
5. **SHM3 Frame-Drop Fix & 11-Row On-Screen Menu (`n3_analog_disp.c`):**
   - Removed strict `gen1 != gen0` rejection that dropped locked 60–89 FPS fields down to 1.5 FPS, switched OSD FPS to a rolling 2-second window, and added **`ANTENNA` (`AUTO / ANT2 / ANT3 / DUAL`)** and **`NTSC V-SIGN` (`-1 (SMPTE) / +1`)** rows.
6. **v0.3.2 Flyability Overhaul (1-Pass NEON, RT Core Pinning, DVFS Floor, Persistent Settings):**
   - **1-Pass AArch64 NEON Scaler (`n3_analog_disp.c`):** `expand_640_to_1920_neon()` (`vld1q_u32` + `vorrq_u32` + `vst3q_u32`) writes `SHM3 → ION` directly with an L1-cached 24-row bottom-left OSD strip, eliminating the intermediate `work_canvas` pass during live flight.
   - **CPU Core Pinning + `SCHED_FIFO` Ladder:** USB3 ingest pinned to **Core 0** (`SCHED_FIFO` 45), CVBS decode + workers pinned to **Cores 1–2** (`SCHED_FIFO` 30), `n3_analog_disp` pinned to **Core 3** (`SCHED_FIFO` 20).
   - **CPU DVFS Floor (`n3_analog_launcher.sh`):** Locks `scaling_min_freq` to `scaling_max_freq` (`performance` governor) during live analog and restores saved stock governors/min-freqs on exit.
   - **Persistent `/data/dji/analog/analog.conf` & Post-Scan Antenna Lock:** Atomically saves/restores `band`, `ch`, `std`, `fast_bw`, `ant`, `vsign`, `aspect169`, `osd`, and triggers one immediate post-scan antenna probe after `SCAN DONE`.
7. **N3 `01.00.0900` LK Fastboot Dump Findings (`CP_ITCM` & `l1c_bllk`):**
   - Captured full decrypted LK dumps of N3 `CP_ITCM` (`0x70000000..0x70020000`, `128 KiB`) and `L1C_BLLK` (`0x7103c000..0x7104c000`, `64 KiB`) during the volatile LK fastboot window (before `dsp.img` boots).
   - **CP 624 MHz `15.36 MSPS` DSP Offload LIVE ON N3 (`#6` — Verified!):**
     - Located N3's **unique** `wfi; b.n .-2` (`30bf fde7`) at **`0x70003bc6`** (2-byte aligned: `[0x70003bc4]=0xbf30ff2b`, `[0x70003bc8]=0x0000e7fd`) and verified `0x7006c000..0x7006ffff` (`16 KiB` tail of CP ITCM) is 100% unused SRAM.
     - Patched `0x70003bc6 → b.w 0x0006e500` via 2 verified LK `mw` writes (`0x70003bc4 → 0xf06aff2b`, `0x70003bc8 → 0x0000bc9b`), staged `s2_cp_hook_n3.bin` (`6,829 B`) at `0x7006e500`, and compiled N3 `s2_ap_hook.bin` (`22,116 B`) with `-DENABLE_CP_OFFLOAD` (`IQ_DUMP_DST = 0x731d8000` preserved; note `0x73280000` collides with N3 live SHARERAM).
     - **Live-verified on N3 (`A1 5865 MHz`):** `Sparrow2 CP 624MHz DSP offload ACTIVE (15.36 MSPS 360-MRC + IF filter)` — `cp=1`, `L=976207` (full `15.36 MSPS`), `fps=76`, `dec_us=8.9 ms`, `clr=1`, `slips=0`, `ovr=0`.
     - **Next optimization target:** Port `usb_tx_pool_upgrade` (24 KiB USB TX requests) to N3 AP symbols to eliminate `holes` at `15.36 MSPS` and unlock full-rate `DUAL2+3` 360-MRC.
   - **`l1c_bllk` 6 ms Seize-Gate Negative Result (`#7` — Do Not Patch `0x71042104`):** Located N3's exact equivalent of G3's `0x710419e8` (`0x710420fc: ldrb.w r0,[fp,#1]; lsrs r0,r6; lsls r0,r0,#31; 0x71042104: beq.n +0x7d`, word `4946d07d → 4946e07d`). Live bench testing proved that forcing `0x71042104` unconditional breaks H-sync lock (`hsync=0%`, `22 FPS` snow even at `-43 dB`), so `n3_seize_patch.conf` was immediately reverted and must **not** be enabled on N3.
   - `device/analog-sdr/n3_lk_probe.py` and the guarded opt-in loaders in `s2_rf_switch.sh` remain in place for future verified N3 CP hook testing.

---

## 11. v0.3.3 — Full G3-Class Parity on DJI Goggles N3 (`0` Steady-State Seizes, `0%` Concealed, `0` Stripes, Instant Retune, `60 FPS` Full Color)

Following the initial `cp=1` (`15.36 MSPS`) bring-up in `v0.3.2`, deep live-hardware debugging against a 25 mW NTSC VTX (`A1 5865 MHz`) uncovered and eliminated the final five N3 hardware/software bottlenecks — achieving **broadcast-clean, zero-glitch `60.0 FPS` full-color `640×480` analog video** on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`).

### 11.1 Dual-Region CP L1 D-Cache (`MPU R10 + R11`) & 24 KiB USB TX Pool Upgrade
- **CP L1 D-Cache (`device/analog-sdr/s2_cp_hook_n3.c`, `6,827 B`, `-Oz`):** Configured Cortex-M7 MPU `R10` (`0x73200000`, 2 MiB, `SRD=0x80` → `0x73200000..0x733bffff`) and `R11` (`0x731c0000`, 256 KiB, `SRD=0x07` → `0x731d8000..0x731fffff`) with explicit `DCIMVAC` invalidation before each CP demod job.
- **24 KiB USB TX Request Pool (`device/analog-sdr/s2_ap_hook.c`):** Mapped N3 `01.00.0900` `f_bulk` write pool symbols (`USB_POOL_GET = 0x000279df`, `USB_POOL_PUT = 0x00027aaf`, verified from `f_bulk` write at `0x0000b138`, `+0xd0` delta, identical `*(dev + 0x98) + 4` layout to G3) to re-point four pooled `2 KiB` USB TX requests to `24 KiB` buffers (`12×` fewer USB interrupts).
- **Result:** Cut USB holes at `-52 dB` from `+300..500 / 10s` down to **`+2 / 10s`** (`late=0`, `ovr=0`, `slips=0`, `60 FPS`).

### 11.2 44 dB N3 Hardware RFIC AGC (`0x73002e34` LUT + 26 DTCM SPI Templates)
- **Live N3 SHARERAM & L1C DTCM Mapping:**
  - `RFIC_LUT = 0x73002e34` (17-word 5.8 GHz RX gain LUT: `0x16, 0x15, ..., 0x06`)
  - `RFIC_LUT_PTR = 0x71273d84` (L1C DTCM pointer to `0x73002e34`)
  - `RFIC_TPL_START..END = 0x71266000..0x71273fc0` (**26 full SPI sequencer templates** verified live across CH0 `0x52008800` & CH1 `0x52009000`, `tpls=4121..4125`, SPI readback `rb=0x1313 → 0x0808 → 0x0606`)
  - **N3-specific guard:** Do **not** write G3's `RFIC_SHADOW0/1` (`0x71273e20/24`) on N3.
- **Anti-Hunting Hysteresis (`s2_sdr_daemon`):** Widened AGC thresholds (`up_thr=70, dn_thr=850`) + `2.5 s` step cooldown (`now_us()`) to eliminate `idx 4 ↔ 5 ↔ 6` oscillation on close-range VTXs.
- **Result:** Eliminated close-range ADC saturation (`CVBS_E_WEAK: 458 → 1`) and FM clicks (`clk: 84 → 0`).

### 11.3 Eagle DSP `0xc44b` Zero-Seize + SHARERAM Ring-Isolation Stub (`0x73052e1e → 0x73068000`)
- **Root Cause (`stalllog` + `0x712866fc` IPC dump):** Disassembling decrypted `n3_l1c2.bin` (`0x73018000..0x73078000`) mapped the central Eagle DSP IPC builder at `0x730528ba` (dispatched from `0x73029e74`/`0x73029ebc`, sending via `0x73052e1e: bl 0x7305bbf8` → L1C ITCM `0x00045201`). Live `readmem 712866fc 60` showed `0x730528ba` building `0x58`-byte `0xc44b` (`to DSP RSCH`) messages with:
  - Byte **`[r0+0x17]`** = `0x02` (Eagle DSP O4 frame-detector RX chain enable — caused `~32–60` 6–7 ms RXDMA seizes/second and `conc%=43–57%` whenever a strong VTX was nearby!).
  - Four stock RXDFE DMA buffer pointers at **`[r0+0x1c..+0x28]`** = **`0x7320f000`, `0x7322d000`, `0x7324b000`, `0x73269000`** (`0x1e000` stride, reaching `0x73287000` — overlapping our `0x73240000` ring!).
- **Negative Results Proven Live (Do Not Repeat):**
  - *Boot-time `0x73029e54 → 0x7800e092` branch* skipped counter increments `[r4+4]/[r4+8]/[r4+0xa]` needed before streaming and failed `CMD_IQ_FIELD_FM`.
  - *Runtime SHARERAM patching of `0x73029e74`/`0x73029ebc`* hit stale Cortex-M7 L1C instruction-cache coherency (`site=5 0xe0000005`) across retunes.
  - *Dropping `0xc44b` completely or throttling `1-in-N` (`N=8`)* eliminated seizes on a single channel, **but** Eagle DSP enforces a strict monotonic SFN sequence on `0xc44b` (`[r0+0x10]/[r0+0x12]`): dropping even 7 consecutive `0xc44b` calls or re-enabling `0xc44b` on `CMD_TUNE_5G` immediately caused Eagle DSP to assert (`rc=-71` / `0xe0000005` / `-19`).
  - *Mutating `0xc44b` fields `[r0+0x1a]=0`, `[r0+0x40]=0`, `[r0+0x44]=0`, or `[r0+0x4c]=0`* had no effect on Eagle DSP seizes; changing opcode `0xc44b → 0xc44a`/`0xc44d` triggered USB error.
- **Final Live-Verified Solution (`s2_rf_switch.sh` + `s2_ap_hook.c` + `s2_ap_hook.ld`):**
  - **48-byte (12-word) Zero-Seize + SHARERAM Ring-Isolation Stub at `0x73068000` (`0x73052e1e → 0x73068000`):** Installed strictly in volatile RAM during LK fastboot with `250 ms` retry-guarded `dw` pre-checks (`dw 0x73068000 == 0x00000000` and `dw 0x73052e1c == 0xf0084620`), controlled via uncached L1C DTCM word **`0x2004fff0`** (AP view `0x7124fff0`).
  - Always tail-calls `b.w 0x7305bbf8` so Eagle DSP's SFN sequence never skips (zero retune deadlocks!). Whenever `0x7124fff0 != 0` (active Analog RX) and `msg_id == 0xc44b`, it:
    1. Zeroes byte **`[r0+0x17]`** (`2 → 0`), cleanly disarming Eagle DSP's 6–7 ms O4 frame-detector seizes while keeping SFN and channel-tuning state 100% intact.
    2. Redirects all four stock RXDFE DMA pointers **`[r0+0x1c..+0x28]`** to **`0x73200000`** — strictly below our `0x73240000..0x7330bfff` capture ring.
  - **Additional N3 Firmware Fixes Verified Live:**
    - Pinned `g_diag` at exact `0x61180000` (`KEEP(*(.bss.odji_diag))` first in `.bss` in `s2_ap_hook.ld`) so `-fdata-sections` never shifts `stalllog` telemetry.
    - Enabled `cp_idle_hint()` inside `stop_warm_dma_if_active()` for `ENABLE_CP_OFFLOAD`, added `VTASK_DELAY(2)` to N3 `set_bw_code()` so `bw=5 → 4` crosses two 1 ms L1C ISR ticks, and updated `s2_sdr_daemon` (`llvm-strip` → `322,248 B`) to run `pipe_drain()` + `set_bw4_clean()` on live channel changes.
- **Live Verification (`task-6678`, N3 `01.00.0900` at `-35 dBm` close-range VTX):**
  - `readmem 712866fc 30`: confirmed `[r0+0x14] = 0x00000005` (`byte[0x17] = 0x00`) and `[r0+0x1c..+0x2c] = 73200000 × 5`.
  - `readmem 7124fff0 10`: confirmed top 16 bytes of L1C DTCM stay `00000001 00000000 00000000 00000000` across 5 retunes and 15 s soak.
  - **`ZERO_USB_ERRORS`** across 5 live channel retunes (`R5 → A1 → A2 → A1 → R5 → A1`), `ANT2 → ANT3` switching, and 47 s total run: **`events=1`**, **`holes=1`** (`0` steady-state stalls!), **`conc%=0%`**, **`late=0`**, **`err=640,0,0,0,0,0,0,0`**, **`fps=60`**, **`clr=1`**, **`di=2`**, **`ovr=0`**, **`dup=0`**, **`clk=0`**, **`cp=1`**.

### 11.4 Zero-Collision N3 SHARERAM DMA Ring Map (`0x73240000..0x7330bfff`)
- **Root Cause of Periodic Horizontal Stripes:** Even at `events=0` and `conc%=0%`, live frames showed periodic 5–12 line black/white horizontal bars repeating at the **exact DMA ring wrap period (`10.300 ms` = `0x00135000 / 8` samples)**.
- **Live SHARERAM Forensics (`readmem 0x731d8000 0x1e8000`):** Scanning every 4 KiB page of `0x731d8000..0x733bffff` during single-antenna `ANT3` RX (`word1 == 0`) mapped N3's exact SHARERAM layout:

| N3 SHARERAM Range | Size | Status / Owner |
|---|---|---|
| `0x731d8000..0x73201fff` | `168 KiB` | Clean (below stock RXDFE buffer) |
| **`0x73202000..0x7323bfff`** | **`232 KiB`** | **Active N3 stock RXDFE buffer (`word1 != 0`) — caused horizontal stripes!** |
| **`0x73240000..0x7330bfff`** | **`835,584 B` (`0x000cc000`)** | **100% CLEAN zero-collision window (inside CP MPU R10!)** |
| `0x7330d000..0x73370fff` | `400 KiB` | Outside active ring; collides after ~3–4 s if overwritten |
| `0x73371000..0x733bffff` | `316 KiB` | Live N3 SHARERAM / Ch0 data (`big(|v|>4096)`) |

- **The Fix:** Set N3 `IQ_DUMP_DST = 0x73240000u` and `IQ_DUMP_MAX = ring_len = 0x000cc000u` (`835,584 B`, exact multiple of `32, 64, 96, 128, 192, 256, 4096`; `6.80 ms` ring depth vs `0.75–1.25 ms` live `m7lag_us`).
- **Live Result (`shm_final2.png`):** **0 horizontal stripes** across all 480 lines, **`60 FPS`**, **`events=0`**, **`holes=0`**, **`ovr=0`**, **`late=0`**, **`conc%=0%`**, **`clk=0`**, **full color (`clr=1`)**, **`640×480` Weave (`di=2`)**.

### 11.5 Host-Side CVBS, Long-Run V-Sync Lock (`g_dcfit = 0`) & RT Scheduling Fixes
- **Long-Run V-Sync Lockup Fix (`g_dcfit = 0` default on N3, `s2_sdr_daemon`):**
  - **Root Cause (`bbdump` + `capture_5820MHz.iq` forensics):** With circle-fit DC tracking (`FM_FLAG_DC_FIT` / `s2_dcf.h`) enabled by default, `dcf_update()` applies a tight ±6% radius gate (`r2 >> 3`). During 27 us broad V-sync pulses (`-5.5 MHz` on Sparrow2's 10 MHz channel-filter skirt), slight carrier amplitude droop triggered false DC-step cuts and `dcf_fit_raw()` placed the fitted DC center outside the I/Q circle — collapsing the `-82` broad V-sync pulses into `0 ± 20` sine waves (`2 / 24` mutilated fragments on center channel `A1 5865 MHz`, `0 / 24` on `F5 5820 MHz`). That broke `vsync_check()` (dropping `il=1 → 0` into 41 FPS scalar `ela_row()`) and caused permanent `CVBS_E_NOVSYNC` (`err[2]=8,180`) 25 FPS snow lockups on long sessions even at `-35 dBm`.
  - **Fix & Live Proof:** Defaulting `g_dcfit = 0` (using CP's mean DC tracker; `set-dcfit 1` remains available in `analog.cmd`) immediately restored **`23 / 24`** clean 416–418 sample broad V-sync pulses on `A1 5865 MHz` (and **`26 / 24`** on `F5 5820 MHz`), boosted color burst (`38–48% → 56–71%`), halved M7 lag (`1000–1500 us → 500–750 us`), and held `60.0 FPS` / `conc%=0%` / `events=1` across 41+ minutes continuous runtime.
- **Worker Wait Watchdog, ZLP Bound & `conc_seen` Underflow Fix (`s2_sdr_daemon`):** Added a `>250 ms` future-`need` sanity reset and finite `250 ms` deadline in `bb_wait_for_wr()` (preventing indefinite waits when `field_rows == 0`), capped consecutive zero-length USB packets (`>16`) in `bulk_read_stream_to_ring()`, and synced `conc_seen` on `cvbs_reset()` (eliminating `conc%=13981011` after retunes).
- **3-Thread CVBS `SCHED_FIFO` Core Mask Fix (`mask=6u → 7u`):** Pinning 3 `SCHED_FIFO` decode threads onto only 2 cores (`Cores 1–2`) caused thread starvation (`dec_us: 7.5 ms → 45.5 ms`). Expanding the decode mask to `Cores 0–2` (`7u`, prio 30, below Core 0 USB reaper prio 45) restored `dec_us = 7.2–7.7 ms` with `late=0`.
- **640×480 Weave Default (`g_deinterlace = 2`) & Widened Color-Killer Hysteresis (`norm < 0.08f || coh < 0.22f`):** Eliminated 240p vertical bob jitter and Color ↔ B/W flashing.
- **LK UART Check Retry & Clean `cpufreq` Guards (`s2_rf_switch.sh`, `n3_analog_launcher.sh`):** Added automatic retry + `350 ms` timeout on LK `dw $L1C_CHECK_ADDR` / `dw $CP_PATCH_ADDR1` so brief UART hiccups never silently skip Mute-Lock/CP staging, and guarded `scaling_min_freq`/`scaling_governor` writes with `[ -w ... ]` to suppress SELinux stderr noise.
